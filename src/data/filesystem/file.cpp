#include "file.h"

#include <string.h>

#include <cstdio>
#include <limits>

#include "../../cerberus.h"
#include "../../core/cerberusutils.h"

#ifdef WINDOWS_SYSTEM
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#include <shlwapi.h>
#define fseeko _fseeki64
#define ftello _ftelli64
#define fdopen _fdopen
#define fileno _fileno
#define O_APPEND _O_APPEND
#define O_CREAT _O_CREAT
#define O_EXCL _O_EXCL
#define O_RDWR _O_RDWR
#define O_BINARY _O_BINARY
#define S_IREAD _S_IREAD
#define S_IWRITE _S_IWRITE
#else
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define MAXIMUM_COPY_BLOCKSIZE 4096u  // 4k block size

using namespace crb;

// All payload, hash buckets, queue links and free slots are allocated up front.
// Index-based intrusive lists avoid allocating nodes while filling the cache.
struct File::ReadCache
{
    static constexpr size_t none = std::numeric_limits<size_t>::max();
    struct Block
    {
        LSIZE offset = 0;
        size_t length = 0;
        size_t previous = none;
        size_t next = none;
        size_t hashNext = none;
        bool valid = false;
        bool protectedQueue = false;
    };
    struct Queue
    {
        size_t head = none;
        size_t tail = none;
        size_t size = 0;
    };

    std::vector<BYTE> data;
    size_t blockSize;
    std::vector<Block> blocks;
    std::vector<size_t> buckets;
    std::vector<size_t> freeSlots;
    size_t freeCount = 0;
    Queue probation;
    Queue protectedBlocks;
    LSIZE cursor = 0;
    LSIZE fileSize = 0;
    bool sizeKnown = false;
    bool eof = false;
    size_t lastSlot = none;

    explicit ReadCache(size_t capacity)
        : data(capacity, 0),
          blockSize(std::min<size_t>(4096, capacity)),
          blocks(capacity / blockSize),
          buckets(blocks.size(), none),
          freeSlots(blocks.size())
    {
        clear();
    }

    size_t bucket(LSIZE offset) const
    {
        // Mix block numbers so strided accesses do not all share one bucket.
        uint64_t value = offset / blockSize;
        value ^= value >> 30;
        value *= UINT64_C(0xbf58476d1ce4e5b9);
        value ^= value >> 27;
        value *= UINT64_C(0x94d049bb133111eb);
        value ^= value >> 31;
        return static_cast<size_t>(value % buckets.size());
    }

    size_t find(LSIZE offset) const
    {
        for (size_t i = buckets[bucket(offset)]; i != none; i = blocks[i].hashNext)
            if (blocks[i].offset == offset) return i;
        return none;
    }

    void unlink(size_t i)
    {
        Block& block = blocks[i];
        Queue& queue = block.protectedQueue ? protectedBlocks : probation;
        if (block.previous != none) blocks[block.previous].next = block.next;
        else queue.head = block.next;
        if (block.next != none) blocks[block.next].previous = block.previous;
        else queue.tail = block.previous;
        --queue.size;
    }

    void append(size_t i, bool protect)
    {
        Block& block = blocks[i];
        Queue& queue = protect ? protectedBlocks : probation;
        block.protectedQueue = protect;
        block.previous = queue.tail;
        block.next = none;
        if (queue.tail != none) blocks[queue.tail].next = i;
        else queue.head = i;
        queue.tail = i;
        ++queue.size;
    }

    void touch(size_t i)
    {
        unlink(i);
        append(i, true);
        const size_t protectedLimit = blocks.size() - (blocks.size() + 3) / 4;
        if (protectedBlocks.size > protectedLimit)
        {
            size_t oldest = protectedBlocks.head;
            unlink(oldest);
            append(oldest, false);
        }
    }

    void discard(size_t i)
    {
        Block& block = blocks[i];
        size_t* link = &buckets[bucket(block.offset)];
        while (*link != i) link = &blocks[*link].hashNext;
        *link = block.hashNext;
        unlink(i);
        block.valid = false;
        freeSlots[freeCount++] = i;
        if (lastSlot == i) lastSlot = none;
    }

    size_t acquire()
    {
        if (!freeCount)
            discard(probation.head != none ? probation.head : protectedBlocks.head);
        return freeSlots[--freeCount];
    }

    void admit(size_t i, LSIZE offset, size_t length)
    {
        Block& block = blocks[i];
        block.offset = offset;
        block.length = length;
        block.valid = true;
        size_t hash = bucket(offset);
        block.hashNext = buckets[hash];
        buckets[hash] = i;
        append(i, false);
    }

    void invalidate(LSIZE start, LSIZE span)
    {
        if (!span) return;
        const LSIZE last = start + std::min(span - 1, std::numeric_limits<LSIZE>::max() - start);
        const LSIZE firstBlock = start - start % blockSize;
        const LSIZE lastBlock = last - last % blockSize;
        if ((lastBlock - firstBlock) / blockSize < blocks.size())
        {
            // Small writes normally touch one or two blocks: use the index
            // instead of scanning the entire cache on every field update.
            for (LSIZE offset = firstBlock;; offset += blockSize)
            {
                size_t slot = find(offset);
                if (slot != none) discard(slot);
                if (offset == lastBlock) break;
            }
            return;
        }
        for (size_t i = 0; i < blocks.size(); ++i)
        {
            const Block& block = blocks[i];
            if (block.valid && (block.offset >= start ? block.offset - start < span
                                                      : start - block.offset < blockSize))
                discard(i);
        }
    }

    void invalidateFrom(LSIZE start)
    {
        const LSIZE firstBlock = start - start % blockSize;
        for (size_t i = 0; i < blocks.size(); ++i)
            if (blocks[i].valid && blocks[i].offset >= firstBlock) discard(i);
    }

    void clear()
    {
        std::fill(buckets.begin(), buckets.end(), none);
        for (size_t i = 0; i < blocks.size(); ++i)
        {
            blocks[i] = Block{};
            freeSlots[i] = blocks.size() - i - 1;
        }
        freeCount = blocks.size();
        probation = Queue{};
        protectedBlocks = Queue{};
        lastSlot = none;
        sizeKnown = false;
        eof = false;
    }
};

#ifdef WINDOWS_SYSTEM
namespace
{
DateTime fileTimeToDateTime(const FILETIME& ft)
{
    ULARGE_INTEGER value{};
    value.LowPart  = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;

    constexpr uint64_t windowsToUnixEpoch100ns = 116444736000000000ULL;
    if (value.QuadPart < windowsToUnixEpoch100ns) return DateTime();

    const uint64_t unix100ns = value.QuadPart - windowsToUnixEpoch100ns;
    DateTime ret;
    ret.fromTimespec(static_cast<int64_t>(unix100ns / 10000000ULL),
                     static_cast<int64_t>((unix100ns % 10000000ULL) * 100ULL));
    return ret;
}

FileMetadata fileMetadataFromWin32(const WIN32_FILE_ATTRIBUTE_DATA& stat_struct)
{
    FileMetadata metadata = {};
    metadata.type = (stat_struct.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? FT_DIR : FT_REG;

    metadata.linkrefs = 1;
    metadata.size     = (static_cast<LSIZE>(stat_struct.nFileSizeHigh) << 32) | stat_struct.nFileSizeLow;
    metadata.ownUID   = 0;
    metadata.ownGID   = 0;

    metadata.mode.user  = FP_READ;
    metadata.mode.group = FP_READ;
    metadata.mode.other = FP_READ;
    if (!(stat_struct.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
    {
        metadata.mode.user |= FP_WRITE;
        metadata.mode.group |= FP_WRITE;
        metadata.mode.other |= FP_WRITE;
    }

    metadata.accTime = fileTimeToDateTime(stat_struct.ftLastAccessTime);
    metadata.modTime = fileTimeToDateTime(stat_struct.ftLastWriteTime);
    metadata.chgTime = metadata.modTime;
    metadata.creTime = fileTimeToDateTime(stat_struct.ftCreationTime);
    return metadata;
}
}  // namespace
#endif

#if !defined(WINDOWS_SYSTEM)
namespace
{
#if defined(LINUX_SYSTEM)
FileMetadata fileMetadataFromStat(const struct statx& stat_struct)
{
    FileMetadata metadata = {};

    // time
    metadata.accTime.fromTimespec(stat_struct.stx_atime.tv_sec, stat_struct.stx_atime.tv_nsec);
    metadata.modTime.fromTimespec(stat_struct.stx_mtime.tv_sec, stat_struct.stx_mtime.tv_nsec);
    metadata.chgTime.fromTimespec(stat_struct.stx_ctime.tv_sec, stat_struct.stx_ctime.tv_nsec);
    metadata.creTime.fromTimespec(stat_struct.stx_btime.tv_sec, stat_struct.stx_btime.tv_nsec);

    // link refs
    metadata.linkrefs = stat_struct.stx_nlink;

    // mode
    metadata.mode.user  = 0;
    metadata.mode.group = 0;
    metadata.mode.other = 0;

    if (stat_struct.stx_mode & S_IRUSR) metadata.mode.user |= FP_READ;
    if (stat_struct.stx_mode & S_IWUSR) metadata.mode.user |= FP_WRITE;
    if (stat_struct.stx_mode & S_IXUSR) metadata.mode.user |= FP_EXEC;
    if (stat_struct.stx_mode & S_ISUID) metadata.mode.user |= FP_UID;

    if (stat_struct.stx_mode & S_IRGRP) metadata.mode.group |= FP_READ;
    if (stat_struct.stx_mode & S_IWGRP) metadata.mode.group |= FP_WRITE;
    if (stat_struct.stx_mode & S_IXGRP) metadata.mode.group |= FP_EXEC;
    if (stat_struct.stx_mode & S_ISGID) metadata.mode.user |= FP_GID;

    if (stat_struct.stx_mode & S_IROTH) metadata.mode.other |= FP_READ;
    if (stat_struct.stx_mode & S_IWOTH) metadata.mode.other |= FP_WRITE;
    if (stat_struct.stx_mode & S_IXOTH) metadata.mode.other |= FP_EXEC;
    if (stat_struct.stx_mode & S_ISVTX) metadata.mode.user |= FP_STICKY;

    // type
    if (stat_struct.stx_mode & S_IFBLK)
        metadata.type = FT_BLK;
    else if (stat_struct.stx_mode & S_IFCHR)
        metadata.type = FT_CHR;
    else if (stat_struct.stx_mode & S_IFDIR)
        metadata.type = FT_DIR;
    else if (stat_struct.stx_mode & S_IFIFO)
        metadata.type = FT_FIFO;
    else if (stat_struct.stx_mode & S_IFLNK)
        metadata.type = FT_LNK;
    else if (stat_struct.stx_mode & S_IFREG)
        metadata.type = FT_REG;
    else if (stat_struct.stx_mode & S_IFSOCK)
        metadata.type = FT_SOCK;

    // size
    metadata.size = stat_struct.stx_size;

    // UID, GID
    metadata.ownUID = stat_struct.stx_uid;
    metadata.ownGID = stat_struct.stx_gid;
    return metadata;
}
#elif defined(APPLE_SYSTEM)
FileMetadata fileMetadataFromStat(const struct stat& stat_struct)
{
    FileMetadata metadata = {};

    // time
    metadata.accTime.fromTimespec(stat_struct.st_atimespec.tv_sec, stat_struct.st_atimespec.tv_nsec);
    metadata.modTime.fromTimespec(stat_struct.st_mtimespec.tv_sec, stat_struct.st_mtimespec.tv_nsec);
    metadata.chgTime.fromTimespec(stat_struct.st_ctimespec.tv_sec, stat_struct.st_ctimespec.tv_nsec);
    metadata.creTime.fromTimespec(stat_struct.st_birthtimespec.tv_sec, stat_struct.st_birthtimespec.tv_nsec);

    // link refs
    metadata.linkrefs = stat_struct.st_nlink;

    // mode
    metadata.mode.user  = 0;
    metadata.mode.group = 0;
    metadata.mode.other = 0;

    if (stat_struct.st_mode & S_IRUSR) metadata.mode.user |= FP_READ;
    if (stat_struct.st_mode & S_IWUSR) metadata.mode.user |= FP_WRITE;
    if (stat_struct.st_mode & S_IXUSR) metadata.mode.user |= FP_EXEC;
    if (stat_struct.st_mode & S_ISUID) metadata.mode.user |= FP_UID;

    if (stat_struct.st_mode & S_IRGRP) metadata.mode.group |= FP_READ;
    if (stat_struct.st_mode & S_IWGRP) metadata.mode.group |= FP_WRITE;
    if (stat_struct.st_mode & S_IXGRP) metadata.mode.group |= FP_EXEC;
    if (stat_struct.st_mode & S_ISGID) metadata.mode.user |= FP_GID;

    if (stat_struct.st_mode & S_IROTH) metadata.mode.other |= FP_READ;
    if (stat_struct.st_mode & S_IWOTH) metadata.mode.other |= FP_WRITE;
    if (stat_struct.st_mode & S_IXOTH) metadata.mode.other |= FP_EXEC;
    if (stat_struct.st_mode & S_ISVTX) metadata.mode.user |= FP_STICKY;

    // type
    if (stat_struct.st_mode & S_IFBLK)
        metadata.type = FT_BLK;
    else if (stat_struct.st_mode & S_IFCHR)
        metadata.type = FT_CHR;
    else if (stat_struct.st_mode & S_IFDIR)
        metadata.type = FT_DIR;
    else if (stat_struct.st_mode & S_IFIFO)
        metadata.type = FT_FIFO;
    else if (stat_struct.st_mode & S_IFLNK)
        metadata.type = FT_LNK;
    else if (stat_struct.st_mode & S_IFREG)
        metadata.type = FT_REG;
    else if (stat_struct.st_mode & S_IFSOCK)
        metadata.type = FT_SOCK;

    // size
    metadata.size = stat_struct.st_size;

    // UID, GID
    metadata.ownUID = stat_struct.st_uid;
    metadata.ownGID = stat_struct.st_gid;
    return metadata;
}
#endif
}  // namespace
#endif

//=============================================================================
OpRes File::existsAsFile(const Path& path)
{
    if (path.empty())
    {
        return OR_WrongArgument;
    }

    const std::string pathStr = path.toStr();
#ifdef WINDOWS_SYSTEM
    DWORD attr = GetFileAttributesA(pathStr.c_str());

    if (attr != INVALID_FILE_ATTRIBUTES)
    {
        if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return OR_OK;

        return OR_InvalidPath;
    }

    if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return OR_NotFound;

    return OR_SystemFailure;
#else
    struct stat stat_struct;
    int ret = ::stat(pathStr.c_str(), &stat_struct);

    if (ret == 0)
    {
        if (S_ISREG(stat_struct.st_mode)) return OR_OK;

        return OR_InvalidPath;
    }
    else
    {
        if (errno == ENOENT) return OR_NotFound;

        return OR_SystemFailure;
    }

#endif
}
//=============================================================================
OpRes File::existsAsDirectory(const Path& path)
{
    const std::string pathStr = path.toStr();
#ifdef WINDOWS_SYSTEM
    DWORD attr = GetFileAttributesA(pathStr.c_str());

    if (attr != INVALID_FILE_ATTRIBUTES)
    {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) return OR_OK;

        return OR_InvalidPath;
    }

    if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return OR_NotFound;

    return OR_SystemFailure;
#else
    struct stat stat_struct;
    int ret = ::stat(pathStr.c_str(), &stat_struct);

    if (ret == 0)
    {
        if (S_ISDIR(stat_struct.st_mode)) return OR_OK;

        return OR_InvalidPath;
    }
    else
    {
        if (errno == ENOENT) return OR_NotFound;

        return OR_SystemFailure;
    }

#endif
}
//=============================================================================
OpRes File::createDirectory(const Path& path)
{
    const std::string pathStr = path.toStr();
#ifdef WINDOWS_SYSTEM

    if (CreateDirectoryA(pathStr.c_str(), NULL) == 0)
    {
        DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS) return OR_AlreadyPresent;
        if (err == ERROR_PATH_NOT_FOUND) return OR_InvalidPath;

        return OR_SystemFailure;
    }

#else
    int ret = mkdir(pathStr.c_str(), S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);

    if (ret == -1)
    {
        logError("mkdir error: %s", strerror(errno));
        return OR_SystemFailure;
    }

#endif
    return OR_OK;
}
//=============================================================================
OpRes File::remove(const Path& path)
{
    const std::string pathStr = path.toStr();
#ifdef WINDOWS_SYSTEM
    DWORD attr = GetFileAttributesA(pathStr.c_str());

    if (attr == INVALID_FILE_ATTRIBUTES)
    {
        if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return OR_NotFound;

        return OR_SystemFailure;
    }

    BOOL ok = (attr & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryA(pathStr.c_str()) : DeleteFileA(pathStr.c_str());
    if (ok == 0) return OR_SystemFailure;

    return OR_OK;
#else
    if (::remove(pathStr.c_str()) == -1) return {OR_Failure, strerror(errno)};

    return OR_OK;
#endif
}
//=============================================================================
OpRes File::move(const Path& oldPath, const Path& newPath)
{
    const std::string oldPathStr = oldPath.toStr();
    const std::string newPathStr = newPath.toStr();
#ifdef WINDOWS_SYSTEM
    if (MoveFileExA(oldPathStr.c_str(), newPathStr.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) == 0)
    {
        DWORD err = GetLastError();
        return {OR_SystemFailure,
                CerberusUtils::strPrint("MoveFileExA failed from '%s' to '%s' with error %lu",
                                        oldPathStr.c_str(), newPathStr.c_str(),
                                        static_cast<unsigned long>(err))};
    }

    return OR_OK;
#else
    if (::rename(oldPathStr.c_str(), newPathStr.c_str()) == -1)
    {
        if (errno != EXDEV) return {OR_Failure, strerror(errno)};

        File src(oldPath, FOM_Read);
        condret(src.open());

        File dst(newPath, FOM_ReadWriteTrunc);
        auto dstOpen = dst.open();
        if (dstOpen.fail())
        {
            src.close();
            return dstOpen;
        }

        auto copy = File::zeroCopy(src, dst);
        src.close();
        dst.close();

        if (copy.fail())
        {
            File::remove(newPath);
            return copy;
        }

        auto removeOld = File::remove(oldPath);
        if (removeOld.fail())
        {
            File::remove(newPath);
            return removeOld;
        }
    }

    return OR_OK;
#endif
}
//=============================================================================
OpRes File::isEmptyDirectory(const Path& path)
{
    const std::string pathStr = path.toStr();
#ifdef WINDOWS_SYSTEM

    OpRes dir = existsAsDirectory(path);
    if (dir.fail()) return dir;

    if (PathIsDirectoryEmptyA(pathStr.c_str()) == TRUE) return OR_OK;

    return OR_NotEmpty;

#else
    int n = 0;
    struct dirent* d;
    DIR* dir = opendir(pathStr.c_str());

    if (dir == NULL) return OR_InvalidPath;

    errno = 0;

    while (readdir(dir) != NULL)
    {
        if (++n > 2) break;
    }

    if (errno != 0)
    {
        logError("readdir error: %s", strerror(errno));
        closedir(dir);
        return OR_SystemFailure;
    }

    closedir(dir);

    if (n <= 2)
    {
        return OR_OK;
    }

    return OR_NotEmpty;
#endif
}
//=============================================================================
OpResData<FileMetadata> crb::File::stat(const Path& path)
{
    const std::string pathStr = path.toStr();
#if defined(WINDOWS_SYSTEM)
    WIN32_FILE_ATTRIBUTE_DATA stat_struct = {};

    if (GetFileAttributesExA(pathStr.c_str(), GetFileExInfoStandard, &stat_struct) == 0)
    {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return OR_NotFound;
        return OR_SystemFailure;
    }

    return fileMetadataFromWin32(stat_struct);

#else
#if defined(LINUX_SYSTEM)
    struct statx stat_struct = {};

    int flags = 0;
    if (path.empty()) flags |= AT_EMPTY_PATH;

    unsigned int mask = STATX_BASIC_STATS | STATX_BTIME;

    int ret = ::statx(AT_FDCWD, pathStr.c_str(), flags, mask, &stat_struct);

    if (ret == -1) return {OR_Failure, "statx error", strerror(errno)};

    if ((mask & stat_struct.stx_mask) != mask) return {OR_Failure, "incomplete data from statx"};

#elif defined(APPLE_SYSTEM)

    struct stat stat_struct = {};

    int ret = ::stat(pathStr.c_str(), &stat_struct);

    if (ret == -1) return {OR_Failure, "stat error", strerror(errno)};

#endif

    return fileMetadataFromStat(stat_struct);
#endif
}
//=============================================================================
File File::tmpFile(const Path& path, FileOpenMode openMode)
{
    Path pth = path;
#ifdef WINDOWS_SYSTEM
    char tempDir[MAX_PATH + 1] = {};
    if (pth.empty())
    {
        DWORD len = GetTempPathA(MAX_PATH, tempDir);
        if (len == 0 || len > MAX_PATH) throw cSystemExc("GetTempPathA error");
    }
    else
    {
        std::string dir = pth.toStr();
        DWORD len       = GetFullPathNameA(dir.c_str(), MAX_PATH, tempDir, nullptr);
        if (len == 0 || len > MAX_PATH) throw cSystemExc("GetFullPathNameA error");
    }

    char tempPath[MAX_PATH + 1] = {};
    if (GetTempFileNameA(tempDir, "crb", 0, tempPath) == 0) throw cSystemExc("GetTempFileNameA error");

    int flags = O_RDWR | O_BINARY;
    if (openMode == FOM_ReadWriteAppend) flags |= O_APPEND;

    int newfd = ::_open(tempPath, flags, S_IREAD | S_IWRITE);
    if (newfd == -1) throw cSystemExc("open temp file error: %s", strerror(errno));

    return std::move(File(newfd, Path(tempPath), openMode));
#else
    if (pth.empty()) pth.fromStr(P_tmpdir);

    pth.append("XXXXXX");
    std::string pstring(pth.toStr());

    // this will overwrite 'XXXXXX'
#ifdef APPLE_SYSTEM
    int newfd = ::mkstemp(pstring.data());
#else
    int newfd = ::mkostemp(pstring.data(), openMode == FOM_ReadWriteAppend ? O_APPEND : 0);
#endif

    if (newfd == -1) throw cSystemExc("mkstemp error: %s", strerror(errno));

    return std::move(File(newfd, Path(pstring), openMode));
#endif
}
//=============================================================================
OpRes File::_zeroCopy(File& src, File& dst, LSIZE len, bool eof)
{
    if (!src.isOpen() || !dst.isOpen()) return OR_BadConditions;
    if (!eof && len == 0) return OR_OK;

#if defined(LINUX_SYSTEM)
    LSIZE remaining = len;
    if (eof)
    {
        auto sz = src.size();
        condret_str(sz, "size() error");
        auto pos = src.getCursor();
        condret_str(pos, "getCursor() error");
        if (pos.value >= sz.value) return OR_OK;
        remaining = sz.value - pos.value;
    }

    // Cached copies use the portable path, which respects logical cursors and
    // routes destination modifications through write()'s invalidation.
    if (!src.m_cache && !dst.m_cache && dst.m_openMode != FOM_ReadWriteAppend)
    {
        auto srcPos = src.getCursor();
        condret_str(srcPos, "getCursor() error");
        auto dstPos = dst.getCursor();
        condret_str(dstPos, "getCursor() error");

        off_t srcOffset = static_cast<off_t>(srcPos.value);
        off_t dstOffset = static_cast<off_t>(dstPos.value);

        while (remaining > 0)
        {
            size_t chunk = remaining > MAXIMUM_COPY_BLOCKSIZE ? MAXIMUM_COPY_BLOCKSIZE : static_cast<size_t>(remaining);
            ssize_t ret = ::copy_file_range(src.m_fd, &srcOffset, dst.m_fd, &dstOffset, chunk, 0);
            if (ret > 0)
            {
                remaining -= static_cast<LSIZE>(ret);
                continue;
            }
            if (ret == 0)
            {
                condret(src.seek(static_cast<LSIZE>(srcOffset)));
                condret(dst.seek(static_cast<LSIZE>(dstOffset)));
                return OR_OK;
            }
            if (errno != EXDEV && errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP)
                return {OR_Failure, strerror(errno)};
            break;
        }

        condret(src.seek(static_cast<LSIZE>(srcOffset)));
        condret(dst.seek(static_cast<LSIZE>(dstOffset)));
        if (remaining == 0) return OR_OK;
    }

    if (!eof) len = remaining;
#endif

    LSIZE blocksize = MAXIMUM_COPY_BLOCKSIZE;
    if (len && len < blocksize) blocksize = len;
    ByteBuffer buf;

    while (true)
    {
        auto r = src.readChunk(buf, blocksize);
        if (r.fail() && r.res != OR_EOF) return r;

        if (r.res == OR_EOF) break;

        condret(dst.write(buf));

        if (eof) continue;
        if (!len) break;

        len -= buf.size();
        if (len < blocksize) blocksize = len;

        if (len == 0) break;
    }

    return OR_OK;
}
//=============================================================================
OpRes File::zeroCopy(File& src, File& dst, LSIZE len) { return _zeroCopy(src, dst, len, false); }
//=============================================================================
OpRes File::zeroCopy(File& src, File& dst) { return _zeroCopy(src, dst, 0, true); }
//=============================================================================
File::File(FileOpenMode openMode)
    : m_path(),
      m_openMode(openMode),
      m_file(nullptr),
      m_fd(-1)
{
}
//=============================================================================
File::File(const Path& path, FileOpenMode openMode)
    : m_path(path),
      m_openMode(openMode),
      m_file(nullptr),
      m_fd(-1)
{
}
//=============================================================================
File::File(const File& other)
    : m_path(other.m_path),
      m_openMode(other.m_openMode),
      m_file(nullptr),
      m_fd(-1)
{
    if (other.m_cache) m_cache = std::make_unique<ReadCache>(other.m_cache->data.size());
}
//=============================================================================
File::File(File&& other)
    : m_path(other.m_path),
      m_openMode(other.m_openMode),
      m_file(other.m_file),
      m_fd(other.m_fd),
      m_cache(std::move(other.m_cache))
{
    other.m_fd   = -1;
    other.m_file = nullptr;
}
//=============================================================================
File& File::operator=(const File& other)
{
    if (this == &other) return *this;
    File copy(other);
    close();
    m_path = std::move(copy.m_path);
    m_openMode = copy.m_openMode;
    m_cache = std::move(copy.m_cache);
    return *this;
}
//=============================================================================
File::~File()
{
    if (isOpen()) close();
}
//=============================================================================
OpResData<FileMetadata> File::stat()
{
    if (!isOpen()) return File::stat(m_path);

#if defined(WINDOWS_SYSTEM)
    return File::stat(m_path);

#else
#if defined(LINUX_SYSTEM)

    struct statx stat_struct = {};

    unsigned int mask = STATX_BASIC_STATS | STATX_BTIME;

    int ret = ::statx(m_fd, "", AT_EMPTY_PATH, mask, &stat_struct);

    if (ret == -1) return {OR_Failure, "statx error", strerror(errno)};

    if ((mask & stat_struct.stx_mask) != mask) return {OR_Failure, "incomplete data from statx"};

#elif defined(APPLE_SYSTEM)

    struct stat stat_struct = {};

    int ret = ::fstat(m_fd, &stat_struct);

    if (ret == -1) return {OR_Failure, "fstat error", strerror(errno)};

#endif

    return fileMetadataFromStat(stat_struct);
#endif
}
//=============================================================================
bool File::canWrite() const { return (m_openMode != FOM_Read); }
//=============================================================================
std::string File::name() const { return (m_path.empty() ? "" : m_path.back()); }
//=============================================================================
Path File::path() const { return m_path; }
//=============================================================================
Path File::completePath() const { return CerberusUtils::completePath(m_path.toStr()).value; }
//=============================================================================
Path File::directory() const
{
    auto path = completePath();
    path.pop_back();
    return path;
}
//=============================================================================
void File::setOpenMode(FileOpenMode openMode)
{
    if (isOpen()) throw cIllegalStateExc("cannot alter the open mode of an open file");
    m_openMode = openMode;
}
//=============================================================================
std::string File::getOpenModeString()
{
    std::string ret;

    switch (m_openMode)
    {
        case FOM_Read:
            ret = "r";
            break;
        case FOM_ReadWrite:
            ret = "r+";
            break;
        case FOM_ReadWriteTrunc:
            ret = "w+";
            break;
        case FOM_ReadWriteAppend:
            ret = "a+";
            break;
    }

    ret += "b";

    return ret;
}
//=============================================================================
OpRes File::_seek(LSIZE pos) const
{
    if (pos > static_cast<LSIZE>(std::numeric_limits<int64_t>::max())) return OR_WrongArgument;
    if (m_cache)
    {
        m_cache->cursor = pos;
        m_cache->eof = false;
        m_cache->lastSlot = ReadCache::none;
        return OR_OK;
    }
    if (fseeko(m_file, static_cast<int64_t>(pos), SEEK_SET) == -1)
        return {OR_Failure, CerberusUtils::strPrint("fseek fail: %s", strerror(errno))};

    return OR_OK;
}
//=============================================================================
OpRes File::_syncCursor() const
{
    if (m_cache && fseeko(m_file, static_cast<int64_t>(m_cache->cursor), SEEK_SET) == -1)
        return {OR_Failure, strerror(errno)};
    return OR_OK;
}
//=============================================================================
OpRes File::_read(ByteBuffer& buf, LSIZE start, LSIZE span) const
{
    if (!isOpen()) return OR_BadConditions;

    auto sz = size();
    condret_str(sz, "size() error");

    if (start >= sz.value) return {OR_WrongArgument, "start greater than file size"};

    // cap to EOF if span is too large or if span is zero
    if (!span || span > sz.value - start) span = sz.value - start;

    condret(seek(start));

    return _read_cursor(buf, span);
}
//=============================================================================
OpRes File::_read_cursor(ByteBuffer& buf, LSIZE span) const
{
    if (!isOpen()) return OR_BadConditions;
    if (m_cache)
    {
        if (m_cache->eof) return OR_EOF;
        auto sz = size();
        condret(sz);
        const LSIZE available = m_cache->cursor < sz.value ? sz.value - m_cache->cursor : 0;
        buf.resize(std::min(span, available));
        LSIZE count = 0;
        auto result = _read_cached(buf.data(), span, count);
        buf.resize(count);
        return result;
    }
    if (feof(m_file)) return OR_EOF;

    buf.resize(span);  // create room for at most span bytes

    clearerr(m_file);
    size_t ret = fread(buf.data(), 1, static_cast<size_t>(span), m_file);

    buf.resize(static_cast<LSIZE>(ret));  // re-adjust to actual read bytes count

    if (ferror(m_file)) return OR_Failure;

    if (feof(m_file))
    {
        if (ret)
            return OpRes(OR_OK).addOptional(OR_EOF);
        else
            return OR_EOF;
    }

    return OR_OK;
}
//=============================================================================
OpRes File::_read_cached(void* data, LSIZE span, LSIZE& count) const
{
    count = 0;
    ReadCache& cache = *m_cache;
    if (cache.eof) return OR_EOF;
    if (!span) return OR_OK;
    auto sz = size();
    condret(sz);
    BYTE* output = static_cast<BYTE*>(data);

    while (count < span && cache.cursor < cache.fileSize)
    {
        const LSIZE offset = cache.cursor - cache.cursor % cache.blockSize;
        size_t slot = cache.find(offset);
        if (slot != ReadCache::none)
        {
            // Continuing through the same block is one access, not repeated use.
            if (cache.lastSlot != slot) cache.touch(slot);
        }
        else
        {
            slot = cache.acquire();
            BYTE* target = cache.data.data() + slot * cache.blockSize;
            size_t loaded = 0;
            int error = 0;
#ifdef WINDOWS_SYSTEM
            const auto savedOffset = ::_telli64(m_fd);
            if (savedOffset < 0 || ::_lseeki64(m_fd, static_cast<int64_t>(offset), SEEK_SET) < 0)
                error = errno;
#endif
            while (!error && loaded < cache.blockSize)
            {
#ifdef WINDOWS_SYSTEM
                const auto result = ::_read(m_fd, target + loaded,
                                             static_cast<unsigned int>(cache.blockSize - loaded));
#else
                const auto result = ::pread(m_fd, target + loaded, cache.blockSize - loaded,
                                             static_cast<off_t>(offset + loaded));
#endif
                if (result < 0)
                {
                    if (errno == EINTR) continue;
                    error = errno;
                    break;
                }
                if (result == 0) break;
                loaded += static_cast<size_t>(result);
            }
#ifdef WINDOWS_SYSTEM
            if (savedOffset >= 0 && ::_lseeki64(m_fd, savedOffset, SEEK_SET) < 0 && !error) error = errno;
#endif
            if (error)
            {
                cache.freeSlots[cache.freeCount++] = slot;
                return {OR_Failure, strerror(error)};
            }
            cache.admit(slot, offset, loaded);
            if (loaded < cache.blockSize) cache.fileSize = offset + loaded;
        }
        cache.lastSlot = slot;
        const size_t within = static_cast<size_t>(cache.cursor - offset);
        if (within >= cache.blocks[slot].length) break;
        const size_t length = static_cast<size_t>(std::min<LSIZE>(
            span - count, cache.blocks[slot].length - within));
        memcpy(output + count, cache.data.data() + slot * cache.blockSize + within, length);
        cache.cursor += length;
        count += length;
    }

    if (count < span)
    {
        cache.eof = true;
        return count ? OpRes(OR_OK).addOptional(OR_EOF) : OpRes(OR_EOF);
    }
    return OR_OK;
}
//=============================================================================
File::File(int fd, const Path& path, FileOpenMode openMode)
    : m_path(path),
      m_openMode(openMode),
      m_file(NULL),
      m_fd(fd)
{
    m_file = ::fdopen(m_fd, getOpenModeString().c_str());

    if (m_file == NULL)
    {
        auto err = errno;
#ifdef WINDOWS_SYSTEM
        ::_close(m_fd);  // RAII
#else
        ::close(m_fd);  // RAII
#endif
        throw cSystemExc("fdopen error: %s", strerror(err));
    }

    resetCursor();  // fdopen does not set cursor to zero
}
//=============================================================================
void File::path(const Path& path) { m_path = path; }
//=============================================================================
bool File::isOpen() const { return m_file != NULL; }
//=============================================================================
OpRes File::open()
{
    if (isOpen()) return OR_BadConditions;
    if (m_path.empty()) return OR_InvalidPath;

    m_file = fopen(m_path.toStr().c_str(), getOpenModeString().c_str());

    if (!isOpen()) return {OR_Failure, strerror(errno)};

    m_fd = fileno(m_file);

    if (m_fd == -1) throw cSystemExc("stream is not associated with a file");

    if (m_cache)
    {
        m_cache->clear();
        m_cache->cursor = 0;
    }

    return OR_OK;
}
//=============================================================================
void File::close()
{
    if (m_cache)
    {
        m_cache->clear();
        m_cache->cursor = 0;
    }
    if (!isOpen()) return;

    if (fclose(m_file) != 0) logError("fclose error: %s", strerror(errno));

    m_file = nullptr;
    m_fd   = -1;
}
//=============================================================================
OpRes File::reopen()
{
    File::close();
    return File::open();
}
//=============================================================================
OpRes File::enableCache(LSIZE cacheSize)
{
    if (!cacheSize || cacheSize > std::numeric_limits<size_t>::max()) return OR_WrongArgument;
    auto cache = std::make_unique<ReadCache>(static_cast<size_t>(cacheSize));
    if (isOpen())
    {
        auto cursor = getCursor();
        condret(cursor);
        cache->cursor = cursor.value;
        cache->eof = m_cache ? m_cache->eof : feof(m_file) != 0;
    }
    m_cache = std::move(cache);
    return OR_OK;
}
//=============================================================================
void File::clearCache()
{
    if (m_cache) m_cache->clear();
}
//=============================================================================
OpRes File::disableCache()
{
    if (m_cache && isOpen()) condret(_syncCursor());
    m_cache.reset();
    return OR_OK;
}
//=============================================================================
OpRes File::remove()
{
    if (isOpen()) close();

    return remove(m_path);
}
//=============================================================================
OpRes File::erase(LSIZE start, LSIZE span)
{
    return _replaceSpan(start, span, ByteBuffer());
}
//=============================================================================
OpRes File::_replaceSpan(LSIZE start, LSIZE span, const ByteBuffer& bytes)
{
    if (!isOpen() || !canWrite()) return OR_BadConditions;
    auto sz = size();
    condret(sz);
    if (start > sz.value) return OR_WrongArgument;
    span = std::min(span, sz.value - start);
    if (!span && bytes.isEmpty()) return OR_OK;
    if (bytes.size() > static_cast<LSIZE>(std::numeric_limits<int64_t>::max()) - (sz.value - span))
        return OR_WrongArgument;

    condret(_syncCursor());
    // Suspend the cache during the temporary copy. Scanning the original file
    // must not evict the cached prefix that remains valid after this edit.
    struct RestoreCache
    {
        File& file;
        std::unique_ptr<ReadCache> cache;
        ~RestoreCache()
        {
            if (cache)
            {
                const auto cursor = file.isOpen() ? ftello(file.m_file) : -1;
                if (cursor < 0) cache->clear();
                cache->cursor = cursor < 0 ? 0 : static_cast<LSIZE>(cursor);
                cache->sizeKnown = false;
                cache->eof = false;
                cache->lastSlot = ReadCache::none;
                file.m_cache = std::move(cache);
            }
        }
    } restore{*this, std::move(m_cache)};

    auto tmp = tmpFile(directory(), FOM_ReadWrite);
    struct RemoveTemporary
    {
        File& file;
        ~RemoveTemporary() { file.remove(); }
    } cleanup{tmp};

    condret(seek(0));
    condret(zeroCopy(*this, tmp, start));
    condret(tmp.write(bytes));
    const LSIZE tailStart = start + span;
    if (tailStart < sz.value)
    {
        condret(seek(tailStart));
        condret(zeroCopy(*this, tmp, sz.value - tailStart));
    }

    tmp.close();
    if (restore.cache) restore.cache->invalidateFrom(start);
    close();
    condret(File::move(tmp.path(), m_path));

    // Reopening an edited file must not apply the original truncation flag.
    const FileOpenMode originalMode = m_openMode;
    if (m_openMode == FOM_ReadWriteTrunc) m_openMode = FOM_ReadWrite;
    auto result = open();
    m_openMode = originalMode;
    return result;
}
//=============================================================================
OpRes File::move(const Path& newPath)
{
#ifdef WINDOWS_SYSTEM
    const bool wasOpen = isOpen();
    if (wasOpen) close();

    auto res = move(m_path, newPath);

    if (res.ok()) path(newPath);

    if (wasOpen)
    {
        auto reopenRes = open();
        if (res.fail()) return res;
        return reopenRes;
    }

    return res;
#else
    auto res = move(m_path, newPath);

    if (res.ok()) path(newPath);

    return res;
#endif
}
//=============================================================================
SizeOpRes File::size() const
{
    if (!isOpen())
    {
        auto st = File::stat(m_path);
        if (st.fail()) return st;

        return st.value.size;
    }

    if (m_cache)
    {
        if (!m_cache->sizeKnown)
        {
#ifdef WINDOWS_SYSTEM
            struct _stat64 metadata{};
            if (::_fstat64(m_fd, &metadata) != 0) return {OR_Failure, strerror(errno)};
#else
            struct ::stat metadata{};
            if (::fstat(m_fd, &metadata) != 0) return {OR_Failure, strerror(errno)};
#endif
            m_cache->fileSize = static_cast<LSIZE>(metadata.st_size);
            m_cache->sizeKnown = true;
        }
        return m_cache->fileSize;
    }

    auto backup = getCursor();
    condret_str(backup, "getCursor() error 1 in size()");
    condret(seekToEOF());
    auto size = getCursor();
    condret_str(size, "getCursor() error 2 in size()");
    condret(_seek(backup.value));
    return (LSIZE)size.value;
}
//=============================================================================
OpRes File::write(const ByteBuffer& bytes)
{
    if (!isOpen()) return OR_BadConditions;

    condret(_syncCursor());
    LSIZE start = 0;
    if (m_cache)
    {
        auto end = size();
        condret(end);
        start = m_openMode == FOM_ReadWriteAppend ? end.value : m_cache->cursor;
        // Invalidate before I/O: a failed write may still modify a prefix.
        m_cache->invalidate(start, bytes.size());
        // A sparse extension also grows a previously cached partial EOF block,
        // even when the actual write starts in a later block.
        if (!bytes.isEmpty() && start > end.value)
            m_cache->invalidate(end.value, start - end.value);
        m_cache->eof = false;
    }

    clearerr(m_file);
    const size_t expected = (size_t)bytes.size();
    const size_t written = fwrite(bytes.data(), 1, expected, m_file);
    const int writeError = errno;
    // In append mode ftello() may still describe the pre-flush position while
    // data is buffered. Capture the cursor after the actual append completes.
    const int flushResult = written == expected ? fflush(m_file) : 0;
    const int flushError = errno;
    int cursorError = 0;
    if (m_cache)
    {
        auto cursor = ftello(m_file);
        if (cursor >= 0) m_cache->cursor = static_cast<LSIZE>(cursor);
        else
        {
            m_cache->cursor = start + written;
            cursorError = errno;
        }
        m_cache->sizeKnown = false;
    }
    if (written != expected)
    {
        return {OR_SystemFailure,
                CerberusUtils::strPrint("fwrite failed (%zu/%zu): %s",
                                       written, expected, strerror(writeError))};
    }

    if (flushResult != 0)
        return {OR_SystemFailure, CerberusUtils::strPrint("fflush failed: %s", strerror(flushError))};
    if (cursorError) return {OR_SystemFailure, strerror(cursorError)};

    return OR_OK;
}
//=============================================================================
OpRes File::writeLine(const std::string& line)
{
    return write(CerberusUtils::strPrint("%s\n", line.c_str()).c_str());
}
//=============================================================================
OpRes File::writeExpand(const ByteBuffer& bytes)
{
    if (!isOpen()) return OR_BadConditions;
    if (m_openMode == FOM_ReadWriteAppend) return write(bytes);
    if (bytes.isEmpty()) return OR_OK;

    auto end = size();
    condret(end);
    File append(m_path, FOM_ReadWriteAppend);
    condret(append.open());
    if (m_cache)
    {
        m_cache->invalidate(end.value, bytes.size());
        m_cache->sizeKnown = false;
        m_cache->eof = false;
    }
    // A separate append handle preserves the original mode, cursor and cached
    // prefix, including when this instance was opened with truncation enabled.
    return append.write(bytes);
}
//=============================================================================
OpRes File::insert(const ByteBuffer& bytes)
{
    if (!isOpen()) return OR_BadConditions;
    auto cursor = getCursor();
    condret(cursor);
    return _replaceSpan(cursor.value, 0, bytes);
}
//=============================================================================
OpRes File::read(ByteBuffer& buf, LSIZE start) const { return _read(buf, start); }
//=============================================================================
OpRes File::read(ByteBuffer& buf, LSIZE start, LSIZE span) const { return _read(buf, start, span); }
//=============================================================================
OpRes File::readChunk(ByteBuffer& buf, LSIZE chunksize) const { return _read_cursor(buf, chunksize); }
//=============================================================================
OpResData<ByteBuffer> File::readUntil(const ByteBuffer& sequence) const
{
    auto backup = getCursor();
    condret(backup);

    auto seqpos = search(sequence);
    condret(seek(backup.value));

    condret(seqpos);

    // sequence found

    ByteBuffer buf;
    auto ret = readChunk(buf, seqpos.value - backup.value);
    condret(ret);

    return buf;
}
//=============================================================================
SizeOpRes File::search(const ByteBuffer& sequence) const
{
    if (sequence.isEmpty()) return OR_WrongArgument;
    if (!isOpen()) return OR_BadConditions;
    if (m_cache ? m_cache->eof : feof(m_file) != 0) return OR_EOF;

    clearerr(m_file);
    char c          = 0;
    LSIZE seqindex = 0;
    LSIZE seqlast  = sequence.size() - 1;
    LSIZE seqsize  = sequence.size();

    while (true)
    {
        if (m_cache)
        {
            LSIZE count = 0;
            auto result = _read_cached(&c, 1, count);
            if (result.res == OR_EOF) return OR_NotFound;
            condret(result);
        }
        else
        {
            fread(&c, 1, 1, m_file);
            if (ferror(m_file)) return OR_Failure;
            if (feof(m_file)) return OR_NotFound;
        }

        if (c == sequence[seqindex])
        {
            if (seqindex == seqlast) return getCursor().expect().value - seqsize;
            seqindex++;
        }
        else if (seqindex)
        {
            seekOffset(-1).expect();
            seqindex = 0;
        }
    }
}
//=============================================================================
StringOpRes File::readLine() const
{
    if (!isOpen()) return OR_BadConditions;
    if (m_cache)
    {
        std::string line;
        while (true)
        {
            char byte = 0;
            LSIZE count = 0;
            auto result = _read_cached(&byte, 1, count);
            if (result.res == OR_EOF)
            {
                if (line.empty()) return OR_EOF;
                break;
            }
            condret(result);
            if (byte == '\n') break;
            line += byte;
        }
        if (line.ends_with('\r')) line.pop_back();
        if (m_cache->cursor == m_cache->fileSize)
            return StringOpRes(line).addOptional(OR_EOF);
        return line;
    }
    if (feof(m_file)) return OR_EOF;

    clearerr(m_file);

    char temp[128];

    std::string line;

    while (true)
    {
        // read end (EOF, error or newline)
        if (fgets(temp, sizeof(temp), m_file) == nullptr) break;

        line += temp;

        if (line.ends_with('\n'))  // full line
        {
            line.pop_back();
            if (line.ends_with('\r')) line.pop_back();
            break;
        }

        if (getCursor().value == size().value) break;
    }

    if (ferror(m_file)) return {OR_Failure, strerror(errno)};

    if (line.empty() && feof(m_file)) return OR_EOF;

    if (line.ends_with('\r')) line.pop_back();

    if (getCursor().value == size().value) return StringOpRes(line).addOptional(OR_EOF);  // helper

    return line;
}
//=============================================================================
OpRes File::seek(crb::LSIZE pos) const
{
    if (!isOpen()) return OR_BadConditions;

    auto sz = size();
    condret_str(sz, "seek() error");

    if (pos >= sz.value) return seekToEOF();

    return _seek(pos);
}
//=============================================================================
OpRes File::seekOffset(OFFSET pos) const
{
    if (!isOpen()) return OR_BadConditions;

    if (m_cache)
    {
        const LSIZE cursor = m_cache->cursor;
        const LSIZE magnitude = pos < 0 ? static_cast<LSIZE>(-(pos + 1)) + 1 : static_cast<LSIZE>(pos);
        if (pos < 0)
        {
            if (magnitude > cursor) return OR_WrongArgument;
            return _seek(cursor - magnitude);
        }
        if (magnitude > static_cast<LSIZE>(std::numeric_limits<int64_t>::max()) - cursor)
            return OR_WrongArgument;
        return _seek(cursor + magnitude);
    }

    clearerr(m_file);

    if (fseeko(m_file, static_cast<int64_t>(pos), SEEK_CUR) == -1) return {OR_Failure, strerror(errno)};

    return OR_OK;
}
//=============================================================================
OpRes File::seekToEOF() const
{
    if (!isOpen()) return OR_BadConditions;

    if (m_cache)
    {
        auto end = size();
        condret(end);
        return _seek(end.value);
    }

    clearerr(m_file);

    if (fseeko(m_file, static_cast<int64_t>(0), SEEK_END) == -1) return {OR_Failure, strerror(errno)};

    return OR_OK;
}
//=============================================================================
void File::resetCursor() const
{
    if (!isOpen()) return;
    if (m_cache) _seek(0);
    else ::rewind(m_file);
}
//=============================================================================
SizeOpRes File::getCursor() const
{
    if (!isOpen()) return OR_BadConditions;
    if (m_cache) return m_cache->cursor;

    auto pos = ftello(m_file);
    if (pos == static_cast<decltype(pos)>(-1)) return {OR_Failure, strerror(errno)};
    return (LSIZE)pos;
}
//=============================================================================
BoolOpRes File::isEqual(File& other) const
{
    if (!isOpen() || !other.isOpen()) return OR_BadConditions;

    auto r1 = size();
    auto r2 = other.size();
    if (r1.fail()) return r1;
    if (r2.fail()) return r2;

    if (r1.value != r2.value) return false;

    auto c1 = getCursor();
    auto c2 = other.getCursor();
    if (c1.fail()) return c1;
    if (c2.fail()) return c2;

    resetCursor();
    other.resetCursor();

    ByteBuffer first;
    ByteBuffer second;
    bool equal = false;

    while (true)
    {
        auto read1 = readChunk(first, 50);
        auto read2 = other.readChunk(second, 50);

        if (read1.ok() && read2.ok())
        {
            if (first == second)
            {
                equal = true;
            }
            else
            {
                equal = false;
                break;
            }
        }
        else if (read1.res != read2.res)
        {
            equal = false;
            break;
        }
        else
        {
            break;
        }
    }

    seek(c1.value);
    other.seek(c2.value);

    return equal;
}
//=============================================================================
