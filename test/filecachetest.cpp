#include <data/filesystem/file.h>
#include <gtest/gtest.h>

#include <limits>
#include <random>
#include <cerrno>

#if defined(APPLE_SYSTEM) || defined(LINUX_SYSTEM)
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace crb;

namespace
{
constexpr LSIZE page = 4096;

class FileCacheTest : public ::testing::Test
{
   protected:
    File file = File::tmpFile(".");
    ByteBuffer content{page * 24 + 73};

    void SetUp() override
    {
        for (LSIZE i = 0; i < content.size(); ++i) content[i] = static_cast<BYTE>((i * 13 + i / page) % 251);
        ASSERT_TRUE(file.write(content).ok());
        file.resetCursor();
    }

    void TearDown() override { file.remove(); }

    void expectRead(LSIZE start, LSIZE length)
    {
        ByteBuffer actual;
        ASSERT_TRUE(file.read(actual, start, length).ok());
        EXPECT_EQ(actual, content.subBuffer(start, length));
        EXPECT_EQ(file.getCursor().value, start + std::min(length, content.size() - start));
    }

    void writeExternally(LSIZE offset, const ByteBuffer& bytes)
    {
        File writer(file.path(), FOM_ReadWrite);
        ASSERT_TRUE(writer.open().ok());
        ASSERT_TRUE(writer.seek(offset).ok());
        ASSERT_TRUE(writer.write(bytes).ok());
    }
};

TEST_F(FileCacheTest, overlappingReadsEvictionAndSmallCapacities)
{
    for (LSIZE capacity : {LSIZE(1), LSIZE(100), page, page * 4 + 17})
    {
        ASSERT_TRUE(file.enableCache(capacity).ok());
        expectRead(page - 7, 40);
        expectRead(page - 3, 10);
        expectRead(0, content.size());  // request larger than the entire cache
        std::mt19937 random(17);
        for (int i = 0; i < 80; ++i)
        {
            LSIZE start = random() % content.size();
            expectRead(start, std::min<LSIZE>(random() % 600 + 1, content.size() - start));
        }
    }
}

TEST_F(FileCacheTest, protectedBlocksSurviveSequentialScan)
{
    ASSERT_TRUE(file.enableCache(page * 4).ok());
    expectRead(0, 1);
    expectRead(0, 1);  // protect block zero
    expectRead(page, 1);  // leave block one in probation
    writeExternally(0, "Z");
    writeExternally(page, "Y");
    ASSERT_TRUE(file.seek(page * 2).ok());
    ByteBuffer scan;
    ASSERT_TRUE(file.readChunk(scan, content.size() - page * 2).ok());
    expectRead(0, 1);  // retained snapshot proves this was a cache hit
    ASSERT_TRUE(file.read(scan, page, 1).ok());
    EXPECT_EQ(scan.toString(), "Y");  // probationary block was evicted and reloaded
    file.clearCache();
    ByteBuffer refreshed;
    ASSERT_TRUE(file.read(refreshed, 0, 1).ok());
    EXPECT_EQ(refreshed.toString(), "Z");
}

TEST_F(FileCacheTest, clearResizeDisableAndCopyMovePreserveCursor)
{
    ASSERT_TRUE(file.seek(21).ok());
    ASSERT_TRUE(file.enableCache().ok());
    ByteBuffer value;
    ASSERT_TRUE(file.readChunk(value, 16).ok());
    EXPECT_EQ(value, content.subBuffer(21, 16));
    file.clearCache();
    EXPECT_EQ(file.getCursor().value, 37);
    ASSERT_EQ(file.enableCache(0).res, OR_WrongArgument);
    EXPECT_EQ(file.getCursor().value, 37);
    ASSERT_TRUE(file.enableCache(page).ok());
    EXPECT_EQ(file.getCursor().value, 37);

    File copy(file);
    EXPECT_FALSE(copy.isOpen());
    ASSERT_TRUE(copy.open().ok());
    ASSERT_TRUE(copy.readChunk(value, 5).ok());
    EXPECT_EQ(value, content.subBuffer(0, 5));

    File moved(std::move(file));
    EXPECT_FALSE(file.isOpen());
    EXPECT_EQ(moved.getCursor().value, 37);
    ASSERT_TRUE(moved.disableCache().ok());
    ASSERT_TRUE(moved.readChunk(value, 6).ok());
    EXPECT_EQ(value, content.subBuffer(37, 6));
    ASSERT_TRUE(moved.disableCache().ok());

    copy = moved;
    EXPECT_FALSE(copy.isOpen());
    ASSERT_TRUE(copy.open().ok());
    copy = copy;
    EXPECT_TRUE(copy.isOpen());
    moved.close();
    file = moved;  // keep the fixture's cleanup path
}

TEST_F(FileCacheTest, logicalCursorAndEofMatchUncachedReads)
{
    File reference(file.path());
    ASSERT_TRUE(reference.open().ok());
    ASSERT_TRUE(file.enableCache(page * 2).ok());
    for (LSIZE start : {LSIZE(0), page - 1, content.size() - 3, content.size()})
    {
        ASSERT_TRUE(reference.seek(start).ok());
        ASSERT_TRUE(file.seek(start).ok());
        for (LSIZE count : {LSIZE(0), LSIZE(3), LSIZE(5), LSIZE(1)})
        {
            ByteBuffer actual;
            ByteBuffer expected;
            auto a = file.readChunk(actual, count);
            auto b = reference.readChunk(expected, count);
            EXPECT_EQ(a.res, b.res);
            EXPECT_EQ(a.hasOptional(OR_EOF), b.hasOptional(OR_EOF));
            EXPECT_EQ(actual, expected);
            EXPECT_EQ(file.getCursor().value, reference.getCursor().value);
        }
    }
    ASSERT_TRUE(file.seek(10).ok());
    ASSERT_TRUE(file.seekOffset(-10).ok());
    EXPECT_EQ(file.getCursor().value, 0);
    EXPECT_TRUE(file.seekOffset(-1).fail());
    EXPECT_TRUE(file.seekOffset(std::numeric_limits<OFFSET>::min()).fail());
    ASSERT_TRUE(file.seekToEOF().ok());
    ASSERT_TRUE(file.seekOffset(5).ok());
    EXPECT_EQ(file.getCursor().value, content.size() + 5);
}

TEST_F(FileCacheTest, lineSearchAndReadUntilCrossBlockBoundaries)
{
    std::string text(page - 2, 'x');
    text += "TOKEN\r\n\nlast\r";
    file.close();
    file.setOpenMode(FOM_ReadWriteTrunc);
    ASSERT_TRUE(file.enableCache(page * 2).ok());
    ASSERT_TRUE(file.open().ok());
    ASSERT_TRUE(file.write(text).ok());
    file.resetCursor();
    EXPECT_EQ(file.readLine().value, std::string(page - 2, 'x') + "TOKEN");
    EXPECT_EQ(file.readLine().value, "");
    auto last = file.readLine();
    ASSERT_TRUE(last.ok());
    EXPECT_EQ(last.value, "last");
    EXPECT_TRUE(last.hasOptional(OR_EOF));
    EXPECT_EQ(file.readLine().res, OR_EOF);
    file.resetCursor();
    EXPECT_EQ(file.search("TOKEN").value, page - 2);
    EXPECT_EQ(file.getCursor().value, page + 3);
    file.resetCursor();
    auto prefix = file.readUntil("TOKEN");
    ASSERT_TRUE(prefix.ok());
    EXPECT_EQ(prefix.value.toString(), std::string(page - 2, 'x'));
    EXPECT_EQ(file.getCursor().value, page - 2);
    file.resetCursor();
    EXPECT_EQ(file.search("missing").res, OR_NotFound);
}

TEST_F(FileCacheTest, writesInvalidateOnlyOverlappingBlocksAndReachFilesystem)
{
    ASSERT_TRUE(file.enableCache(page * 4).ok());
    expectRead(0, page * 3);
    ASSERT_TRUE(file.seek(page - 2).ok());
    ASSERT_TRUE(file.write("ABCDE").ok());
    memcpy(content.data(page - 2), "ABCDE", 5);
    expectRead(page - 5, 16);
    File observer(file.path());
    ASSERT_TRUE(observer.open().ok());
    ByteBuffer observed;
    ASSERT_TRUE(observer.read(observed, page - 2, 5).ok());
    EXPECT_EQ(observed.toString(), "ABCDE");

    writeExternally(page * 2, "Z");
    expectRead(page * 2, 1);  // nonoverlapping cached block survived the write
    file.clearCache();
    ASSERT_TRUE(file.read(observed, page * 2, 1).ok());
    EXPECT_EQ(observed.toString(), "Z");
}

TEST_F(FileCacheTest, writeUsesLogicalCursorAfterReadAhead)
{
    ASSERT_TRUE(file.enableCache(page * 2).ok());
    expectRead(15, 3);
    ASSERT_TRUE(file.write("new").ok());
    EXPECT_EQ(file.getCursor().value, 21);
    memcpy(content.data(18), "new", 3);
    expectRead(0, 30);
}

TEST_F(FileCacheTest, writeDoesNotPopulateCache)
{
    ASSERT_TRUE(file.enableCache(page * 2).ok());
    ASSERT_TRUE(file.seek(13).ok());
    ASSERT_TRUE(file.write("written").ok());
    writeExternally(13, "changed");
    ByteBuffer actual;
    ASSERT_TRUE(file.read(actual, 13, 7).ok());
    EXPECT_EQ(actual.toString(), "changed");
}

TEST_F(FileCacheTest, failedAllocationRetainsExistingCache)
{
    ASSERT_TRUE(file.enableCache(page).ok());
    expectRead(0, 1);
    writeExternally(0, "Z");
    EXPECT_ANY_THROW(file.enableCache(std::numeric_limits<size_t>::max()));
    expectRead(0, 1);
}

TEST_F(FileCacheTest, disablingAfterUncachedReadDiscardsOldStdioBuffer)
{
    expectRead(0, 10);  // leave read-ahead data in stdio before enabling the cache
    ASSERT_TRUE(file.enableCache(page).ok());
    writeExternally(1, "Z");
    expectRead(0, 1);
    file.clearCache();
    ASSERT_TRUE(file.disableCache().ok());
    ByteBuffer actual;
    ASSERT_TRUE(file.readChunk(actual, 1).ok());
    EXPECT_EQ(actual.toString(), "Z");
}

TEST_F(FileCacheTest, appendInvalidatesPartialTailAndPreservesPrefix)
{
    ASSERT_TRUE(file.enableCache(page * 4).ok());
    expectRead(0, 1);
    expectRead(content.size() - 3, 3);
    ASSERT_TRUE(file.seek(25).ok());
    ASSERT_TRUE(file.writeExpand("tail").ok());
    EXPECT_EQ(file.getCursor().value, 25);
    content.append("tail");
    EXPECT_EQ(file.size().value, content.size());
    expectRead(content.size() - 7, 7);
    writeExternally(0, "Z");
    expectRead(0, 1);
}

TEST_F(FileCacheTest, insertAndErasePreservePrefixButInvalidateBoundaryAndSuffix)
{
    ASSERT_TRUE(file.enableCache(page * 4).ok());
    for (bool insert : {true, false})
    {
        file.clearCache();
        expectRead(0, page * 3);
        const LSIZE edit = page + 19;
        ASSERT_TRUE(file.seek(edit).ok());
        if (insert)
        {
            ASSERT_TRUE(file.insert("INSERT").ok());
            ByteBuffer updated = content.subBuffer(0, edit);
            updated.append("INSERT");
            updated.append(content.subBuffer(edit));
            content = std::move(updated);
        }
        else
        {
            ASSERT_TRUE(file.erase(edit, 11).ok());
            ByteBuffer updated = content.subBuffer(0, edit);
            updated.append(content.subBuffer(edit + 11));
            content = std::move(updated);
        }
        EXPECT_EQ(file.size().value, content.size());
        EXPECT_EQ(file.getCursor().value, 0);
        writeExternally(0, "Z");
        expectRead(0, 1);  // prefix remains resident across the temporary copy
        expectRead(page, 40);  // block straddling edit must be reloaded
        expectRead(page * 2, 20);
        file.clearCache();
        content[0] = 'Z';
        expectRead(0, content.size());
    }
}

TEST_F(FileCacheTest, editsWithTruncationModeAndEmptyEditsKeepData)
{
    file.close();
    file.setOpenMode(FOM_ReadWriteTrunc);
    ASSERT_TRUE(file.enableCache().ok());
    ASSERT_TRUE(file.open().ok());
    ASSERT_TRUE(file.write("abcdef").ok());
    ASSERT_TRUE(file.seek(3).ok());
    ASSERT_TRUE(file.insert("XX").ok());
    ASSERT_TRUE(file.erase(1, 2).ok());
    ASSERT_TRUE(file.writeExpand("!").ok());
    ByteBuffer value;
    ASSERT_TRUE(file.read(value).ok());
    EXPECT_EQ(value.toString(), "aXXdef!");
    auto cursor = file.getCursor().value;
    ASSERT_TRUE(file.insert(ByteBuffer()).ok());
    ASSERT_TRUE(file.erase(0, 0).ok());
    ASSERT_TRUE(file.erase(file.size().value, std::numeric_limits<LSIZE>::max()).ok());
    EXPECT_EQ(file.getCursor().value, cursor);
    EXPECT_EQ(file.size().value, 7);
}

TEST_F(FileCacheTest, zeroCopyHonorsLogicalCursorsAndInvalidatesDestination)
{
    auto destination = File::tmpFile(".");
    ASSERT_TRUE(destination.write(content).ok());
    ASSERT_TRUE(destination.enableCache(page * 2).ok());
    ASSERT_TRUE(file.enableCache(page * 2).ok());
    ByteBuffer value;
    ASSERT_TRUE(destination.read(value, 0, page).ok());
    ASSERT_TRUE(file.seek(17).ok());
    ASSERT_TRUE(destination.seek(9).ok());
    ASSERT_TRUE(File::zeroCopy(file, destination, page + 1).ok());
    EXPECT_EQ(file.getCursor().value, 17 + page + 1);
    EXPECT_EQ(destination.getCursor().value, 9 + page + 1);
    ASSERT_TRUE(destination.read(value, 9, page + 1).ok());
    EXPECT_EQ(value, content.subBuffer(17, page + 1));
    destination.remove();
}

TEST_F(FileCacheTest, reopenClearsOldDataAndCacheCanBeEnabledBeforeOpening)
{
    file.close();
    ASSERT_TRUE(file.enableCache().ok());
    ASSERT_TRUE(file.open().ok());
    expectRead(0, 2);
    writeExternally(0, "ZZ");
    ASSERT_TRUE(file.reopen().ok());
    ByteBuffer value;
    ASSERT_TRUE(file.read(value, 0, 2).ok());
    EXPECT_EQ(value.toString(), "ZZ");
    file.close();
    ASSERT_TRUE(file.disableCache().ok());
}

TEST_F(FileCacheTest, mixedEditsAgreeWithMemoryReference)
{
    ASSERT_TRUE(file.enableCache(page * 4).ok());
    std::mt19937 random(431);
    for (int i = 0; i < 80; ++i)
    {
        const LSIZE position = random() % content.size();
        const LSIZE length = std::min<LSIZE>(random() % 40 + 1, content.size() - position);
        ASSERT_TRUE(file.seek(position).ok());
        switch (random() % 3)
        {
            case 0:
            {
                ByteBuffer replacement(length, static_cast<BYTE>(random() % 256));
                ASSERT_TRUE(file.write(replacement).ok());
                memcpy(content.data(position), replacement.data(), static_cast<size_t>(length));
                break;
            }
            case 1:
            {
                ASSERT_TRUE(file.insert("added").ok());
                ByteBuffer updated = content.subBuffer(0, position);
                updated.append("added");
                updated.append(content.subBuffer(position));
                content = std::move(updated);
                break;
            }
            case 2:
            {
                ASSERT_TRUE(file.erase(position, length).ok());
                ByteBuffer updated = content.subBuffer(0, position);
                updated.append(content.subBuffer(position + length));
                content = std::move(updated);
                break;
            }
        }
        expectRead(0, content.size());
        if (position < content.size())
            expectRead(position, std::min<LSIZE>(37, content.size() - position));
    }
}

TEST_F(FileCacheTest, appendModeAndSparseWritesUseCorrectOffsets)
{
    file.close();
    file.setOpenMode(FOM_ReadWriteAppend);
    ASSERT_TRUE(file.enableCache(page * 4).ok());
    ASSERT_TRUE(file.open().ok());
    expectRead(content.size() - 3, 3);
    ASSERT_TRUE(file.seek(0).ok());
    ASSERT_TRUE(file.write("appended").ok());
    content.append("appended");
    EXPECT_EQ(file.getCursor().value, content.size());
    expectRead(content.size() - 11, 11);

    file.close();
    file.setOpenMode(FOM_ReadWrite);
    ASSERT_TRUE(file.open().ok());
    expectRead(content.size() - 3, 3);
    ASSERT_TRUE(file.seekToEOF().ok());
    ASSERT_TRUE(file.seekOffset(page + 5).ok());
    ASSERT_TRUE(file.write("end").ok());
    content.append(ByteBuffer(page + 5, 0));
    content.append("end");
    expectRead(content.size() - page - 12, page + 12);
}

#if defined(APPLE_SYSTEM) || defined(LINUX_SYSTEM)
TEST(FileWriteTest, reportsFlushFailure)
{
    // Restrict only a child process: fwrite can accept a buffered byte while
    // fflush fails with EFBIG. The parent's resource limits remain unchanged.
    auto temporary = File::tmpFile(".");
    int resultPipe[2];
    ASSERT_EQ(pipe(resultPipe), 0);
    auto child = fork();
    ASSERT_GE(child, 0);
    if (child == 0)
    {
        close(resultPipe[0]);
        signal(SIGXFSZ, SIG_IGN);
        struct rlimit limit{0, 0};
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) _exit(2);
        auto result = temporary.write("x");
        char success = result.res == OR_SystemFailure && result.reason.find("fflush") != std::string::npos;
        (void)::write(resultPipe[1], &success, 1);
        _exit(0);
    }
    close(resultPipe[1]);
    char success = 0;
    ssize_t received;
    do { received = ::read(resultPipe[0], &success, 1); } while (received < 0 && errno == EINTR);
    close(resultPipe[0]);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    // Cerberus' background signal handler may already have reaped this child.
    EXPECT_TRUE(waited == child || (waited < 0 && errno == ECHILD));
    EXPECT_EQ(received, 1);
    EXPECT_EQ(success, 1);
    temporary.remove();
}
#endif
}  // namespace
