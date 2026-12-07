// A data file that can no longer be written (a full disk, a file size limit,
// an I/O error) must be reported: Daq::writerFailed() turns true, with the
// time it happened, so the program running the acquisition can say that the
// run stopped taking data instead of showing it as "running".
//
// The full disk is stood in for by RLIMIT_FSIZE: past it a write fails with
// EFBIG (SIGXFSZ ignored), exactly as a full disk makes it fail with ENOSPC.
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <thread>

#include <sys/resource.h>

#include "caendaq/Daq.hpp"

using namespace caendaq;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAILED: %s (line %d)\n", #x, __LINE__); std::exit(1); } } while (0)

int main() {
    const fs::path dir = fs::temp_directory_path() / "caendaq_writer_failure_test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    // 1. A healthy run: no failure reported.
    {
        Daq daq(dir.string(), 1);
        BoardSpec s; s.mock = true; s.write = true; s.mockRate = 2000; s.params.name = "mock";
        CHECK(daq.addBoard(s) == 0);
        CHECK(daq.prepare());
        CHECK(daq.start());
        std::this_thread::sleep_for(300ms);
        CHECK(!daq.writerFailed());
        CHECK(daq.writerFailedAtMs() == 0);
        daq.stop();
    }

    // 2. The file cannot grow past a limit: the failure is reported, with its time.
    std::signal(SIGXFSZ, SIG_IGN);
    struct rlimit limit{};
    getrlimit(RLIMIT_FSIZE, &limit);
    const rlimit before = limit;
    limit.rlim_cur = 200000;
    CHECK(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    {
        Daq daq(dir.string(), 2);
        BoardSpec s; s.mock = true; s.write = true; s.mockRate = 4000; s.params.name = "mock";
        CHECK(daq.addBoard(s) == 0);
        CHECK(daq.prepare());
        const auto t0 = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        CHECK(daq.start());
        const auto until = std::chrono::steady_clock::now() + 15s;
        while (!daq.writerFailed() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(50ms);
        CHECK(daq.writerFailed());
        CHECK(daq.writerFailedAtMs() >= t0);
        std::printf("writer failed %lld ms after the start\n", (long long)(daq.writerFailedAtMs() - t0));
        daq.stop();                         // still returns
    }
    setrlimit(RLIMIT_FSIZE, &before);
    fs::remove_all(dir);
    std::printf("writer_failure_test: OK\n");
    return 0;
}
