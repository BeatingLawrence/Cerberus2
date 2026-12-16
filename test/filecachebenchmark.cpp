#include <data/filesystem/file.h>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>

using namespace crb;

namespace
{
using Clock = std::chrono::steady_clock;
constexpr LSIZE mib = 1024 * 1024;
constexpr LSIZE fileBytes = 4 * mib;
constexpr size_t passes = 10;  // first read from an empty File cache, then nine rereads
constexpr size_t randomReads = 16384;

struct Workload
{
    const char* name;
    LSIZE readBytes;
    bool sequential;
    std::vector<LSIZE> offsets;
    uint64_t expectedChecksum = 0;
};

struct Measurement
{
    double allocationMs = 0;
    double writeMs = 0;
    std::array<double, passes> readMs{};
};

struct TemporaryFile
{
    File file = File::tmpFile(".");
    ~TemporaryFile() { file.remove(); }
};

double millisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// A small data-dependent checksum keeps validation cheap in the timed loop.
// Full byte-for-byte correctness is covered by FileCacheTest.
uint64_t sample(const BYTE* bytes, LSIZE length)
{
    return static_cast<uint64_t>(bytes[0]) |
           (static_cast<uint64_t>(bytes[length / 2]) << 8) |
           (static_cast<uint64_t>(bytes[length - 1]) << 16);
}

Workload makeWorkload(const char* name, LSIZE readBytes, bool sequential,
                      bool hotSet, const ByteBuffer& payload)
{
    Workload workload{name, readBytes, sequential, {}};
    const size_t count = sequential ? static_cast<size_t>(fileBytes / readBytes) : randomReads;
    workload.offsets.reserve(count);
    std::mt19937_64 random(0xCE4BE4U);
    for (size_t i = 0; i < count; ++i)
    {
        LSIZE offset;
        if (sequential) offset = i * readBytes;
        else
        {
            // Both modes replay exactly the same precomputed offsets. The hot
            // workload directs 90% of reads into a 256 KiB working set.
            const LSIZE range = hotSet && random() % 10 != 0 ? 256 * 1024 : fileBytes;
            offset = random() % (range - readBytes + 1);
        }
        workload.offsets.push_back(offset);
        workload.expectedChecksum += sample(payload.data(offset), readBytes);
    }
    return workload;
}

OpRes measure(const Workload& workload, const ByteBuffer& payload,
              bool cached, LSIZE capacity, Measurement& measurement)
{
    TemporaryFile temporary;
    File& file = temporary.file;
    if (cached)
    {
        const auto start = Clock::now();
        condret(file.enableCache(capacity));
        measurement.allocationMs = millisecondsSince(start);
    }

    // Include fwrite + fflush in both modes. Writes do not populate File's
    // cache. File creation and input generation are outside the timed regions.
    const auto writeStart = Clock::now();
    auto written = file.write(payload);
    measurement.writeMs = millisecondsSince(writeStart);
    condret(written);

    ByteBuffer buffer(workload.readBytes);
    for (size_t pass = 0; pass < passes; ++pass)
    {
        if (workload.sequential) file.resetCursor();
        uint64_t checksum = 0;
        const auto readStart = Clock::now();
        for (LSIZE offset : workload.offsets)
        {
            auto result = workload.sequential ? file.readChunk(buffer, workload.readBytes)
                                              : file.read(buffer, offset, workload.readBytes);
            condret(result);
            if (buffer.size() != workload.readBytes)
                return {OR_Failure, "benchmark read returned an unexpected length"};
            checksum += sample(buffer.data(), workload.readBytes);
        }
        measurement.readMs[pass] = millisecondsSince(readStart);
        if (checksum != workload.expectedChecksum)
            return {OR_Failure, "benchmark read checksum mismatch"};
    }
    return OR_OK;
}

struct Summary
{
    double allocationMs;
    double writeMs;
    double firstReadMs;
    double meanReadMs;
    double meanRereadMs;
    double totalMs;
    double payloadMiBs;
};

Summary summarize(const Measurement& measurement, const Workload& workload)
{
    const double readMs = std::accumulate(measurement.readMs.begin(), measurement.readMs.end(), 0.0);
    const double payloadMiB = static_cast<double>(workload.offsets.size()) * workload.readBytes * passes / mib;
    return {measurement.allocationMs, measurement.writeMs, measurement.readMs[0], readMs / passes,
            (readMs - measurement.readMs[0]) / (passes - 1),
            measurement.allocationMs + measurement.writeMs + readMs, payloadMiB * 1000.0 / readMs};
}

void printSummary(std::ostream& output, const char* mode, const Summary& summary)
{
    output << std::left << std::setw(8) << mode << std::right
           << std::setw(11) << summary.allocationMs
           << std::setw(11) << summary.writeMs
           << std::setw(12) << summary.firstReadMs
           << std::setw(13) << summary.meanReadMs
           << std::setw(13) << summary.meanRereadMs
           << std::setw(12) << summary.totalMs
           << std::setw(16) << summary.payloadMiBs << '\n';
}

void printReadTimes(std::ostream& output, const std::array<Measurement, 2>& measurements)
{
    output << "read #      off ms       on ms   on running mean ms\n";
    double cachedSum = 0;
    for (size_t pass = 0; pass < passes; ++pass)
    {
        cachedSum += measurements[1].readMs[pass];
        output << std::setw(6) << pass + 1
               << std::setw(12) << measurements[0].readMs[pass]
               << std::setw(12) << measurements[1].readMs[pass]
               << std::setw(21) << cachedSum / (pass + 1) << '\n';
    }
}

// Run explicitly; timing is informational and never asserts a speedup:
// cerberus-test --gtest_also_run_disabled_tests --gtest_filter=FileCacheBenchmark.*
// Use a Release build for representative performance measurements.
TEST(FileCacheBenchmark, DISABLED_writeThenSequentialAndRandomReads)
{
    ByteBuffer payload(fileBytes);
    std::mt19937_64 dataRandom(0xF11ECAC4U);
    for (LSIZE offset = 0; offset < fileBytes; ++offset)
        payload.data()[offset] = static_cast<BYTE>(dataRandom());

    const std::array<Workload, 4> workloads{
        makeWorkload("sequential readChunk / 64 B", 64, true, false, payload),
        makeWorkload("sequential readChunk / 64 KiB", 64 * 1024, true, false, payload),
        makeWorkload("uniform random read / 64 B", 64, false, false, payload),
        makeWorkload("90% hot-set random read / 64 B", 64, false, true, payload),
    };

    std::ostringstream report;
    report << std::fixed << std::setprecision(3)
           << "\nFile cache benchmark: file=4 MiB, reads per mode=" << passes << ", seed=fixed.\n"
           << "Each sequential read is one complete scan of the same file.\n"
           << "Mean=arithmetic mean of all 10 reads, including the first; reread mean=reads 2-10.\n"
           << "Allocation/write are separate from read means; total=allocation+write+all reads.\n"
           << "The OS page cache remains active and is warm after writing; no fsync is requested.\n";
#ifdef NDEBUG
    report << "Build: Release (NDEBUG).\n";
#else
    report << "Build: Debug; use Release when comparing performance.\n";
#endif

    for (LSIZE capacity : {mib, fileBytes})
    {
        for (const auto& workload : workloads)
        {
            SCOPED_TRACE(::testing::Message() << workload.name << ", capacity=" << capacity);
            std::array<Measurement, 2> measurements{};
            // Exactly ten reads per mode, with no intervening write, close or
            // cache clear. Start uncached, then repeat the same workload cached.
            for (size_t mode = 0; mode < measurements.size(); ++mode)
            {
                auto result = measure(workload, payload, mode == 1, capacity, measurements[mode]);
                ASSERT_TRUE(result.ok()) << result.reason;
            }
            const auto uncached = summarize(measurements[0], workload);
            const auto cached = summarize(measurements[1], workload);
            report << "\n" << workload.name << "; cache capacity=" << capacity / mib
                   << " MiB; operations/read=" << workload.offsets.size() << '\n'
                   << "mode       alloc ms   write ms    first ms   mean 10 ms   mean 2-10 ms    total ms   payload MiB/s\n";
            printSummary(report, "off", uncached);
            printSummary(report, "on", cached);
            printReadTimes(report, measurements);
            if (cached.meanReadMs > 0)
                report << "Mean read speedup (off/on, all 10 reads): "
                       << uncached.meanReadMs / cached.meanReadMs << "x\n";
        }
    }
    std::cout << report.str() << std::flush;
    RecordProperty("benchmark_report", report.str());
}
}  // namespace
