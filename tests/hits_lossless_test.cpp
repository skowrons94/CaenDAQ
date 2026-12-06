// The lossless hit path, for runs where the hits are the only record:
//  1. a full tap makes append() wait, and a take() lets it through;
//  2. a consumer that never comes back costs one stall timeout, counted apart;
//  3. disabling the tap, and close(), wake a waiting append();
//  4. a slow consumer never makes the decode stage drop a block;
//  5. a full decode queue holds the reader instead of dropping;
//  6. a whole run with mock boards: every hit taken online (slow consumer,
//     still taking during the stop) equals, record for record, what
//     RunFileDecoder reads back from the file written alongside;
//  7. the stop of a run nobody takes from returns promptly and keeps every hit.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "caendaq/AggregateDecoder.hpp"
#include "caendaq/Daq.hpp"
#include "caendaq/DecodeStage.hpp"
#include "caendaq/HistogramStore.hpp"
#include "caendaq/HitTap.hpp"
#include "caendaq/MockDigitizer.hpp"
#include "caendaq/RunFileDecoder.hpp"

using namespace caendaq;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

// Not assert(): the default build is Release, where NDEBUG would make every
// check here a no-op.
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

namespace {

using Clock = std::chrono::steady_clock;

Hit hitAt(std::int64_t t) {
    DecodedEvent e;
    e.timePs = t; e.qlong = 100; e.qshort = 40; e.channel = 1;
    return HitTap::fromEvent(e);
}

std::vector<Hit> batchOf(std::size_t n, std::int64_t t0) {
    std::vector<Hit> v;
    for (std::size_t i = 0; i < n; ++i) v.push_back(hitAt(t0 + static_cast<std::int64_t>(i)));
    return v;
}

bool sameHits(const std::vector<Hit>& a, const std::vector<Hit>& b) {
    return a.size() == b.size() &&
           (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(Hit)) == 0);
}

// Raw blocks as a mock board reads them out.
std::vector<BlockPtr> mockBlocks(std::size_t n, const BoardInfo** info, MockDigitizer& m) {
    m.open(); m.configure(); m.start();
    std::vector<BlockPtr> out;
    while (out.size() < n) {
        const char* data = nullptr; std::size_t size = 0;
        if (m.read(&data, &size) && size) out.push_back(std::make_shared<const RawBlock>(data, size));
    }
    m.stop();
    static BoardInfo bi;
    bi = m.info();
    *info = &bi;
    return out;
}

// Timed / untimed event count of some blocks, decoded once on the side.
void countEvents(const BoardInfo& bi, const std::vector<BlockPtr>& blocks,
                 std::uint64_t& timed, std::uint64_t& untimed) {
    AggregateDecoder dec;
    dec.registerBoard(bi);
    timed = untimed = 0;
    for (const auto& b : blocks)
        dec.decode(b->data(), b->size(), [&](const DecodedEvent& e) { (e.timePs > 0 ? timed : untimed)++; });
}

std::vector<std::string> runFiles(const fs::path& dir) {
    std::vector<std::string> v;
    for (const auto& f : fs::directory_iterator(dir))
        if (f.path().extension() == ".caendat") v.push_back(f.path().string());
    std::sort(v.begin(), v.end());
    return v;
}

fs::path freshDir(const std::string& name) {
    const fs::path d = fs::temp_directory_path() / ("caendaq_hits_" + name + "_" +
                       std::to_string(static_cast<long long>(Clock::now().time_since_epoch().count())));
    fs::create_directories(d);
    return d;
}

// Online hits of every board against the file's, board by board.
void compareWithFile(const fs::path& dir, Daq& daq, const std::vector<std::vector<Hit>>& online) {
    const auto files = runFiles(dir);
    CHECK(!files.empty());
    bool hasHeader = false;
    std::vector<BoardInfo> infos;
    for (const auto& d : RunFileDecoder::readHeader(files.front(), &hasHeader))
        infos.push_back(RunFileDecoder::boardInfoFromDef(d));
    CHECK(hasHeader && infos.size() == online.size());
    RunFileDecoder dec(infos);
    std::string err;
    CHECK(dec.decode(files, &err));
    CHECK(dec.unknownAggregates() == 0 && dec.corruptAggregates() == 0);
    std::size_t total = 0;
    for (std::size_t b = 0; b < online.size(); ++b) {
        std::vector<Hit> offline;
        for (std::size_t i = 0; i < dec.hits().size(); ++i)
            if (dec.boards()[i] == b) offline.push_back(dec.hits()[i]);
        std::printf("  board %zu: online %zu hits, offline %zu (files %zu), untimed %llu/%llu\n",
                    b, online[b].size(), offline.size(), files.size(),
                    (unsigned long long)daq.hits(static_cast<int>(b)).untimed(),
                    (unsigned long long)dec.untimed()[b]);
        CHECK(!online[b].empty());
        CHECK(sameHits(online[b], offline));
        CHECK(daq.hits(static_cast<int>(b)).untimed() == dec.untimed()[b]);
        total += offline.size();
    }
    CHECK(total == dec.hits().size());
}

} // namespace

int main() {
    // 1. Lossless: a full tap holds append() until take() makes room.
    {
        HitTap t;
        t.setEnabled(true); t.setLossless(true); t.setCapacity(4);
        t.append(batchOf(4, 1));
        std::atomic<bool> done{false};
        std::thread w([&] { t.append(batchOf(2, 100)); done = true; });
        std::this_thread::sleep_for(150ms);
        CHECK(!done);                                  // waiting, not dropped
        const auto first = t.take();
        w.join();
        CHECK(done && first.size() == 4);
        const auto second = t.take();
        CHECK(sameHits(second, batchOf(2, 100)));
        CHECK(second[0].qshort == 40 && second[0].energy == 100);
        CHECK(t.dropped() == 0 && t.stalledDropped() == 0 && t.waits() == 1);
        // A batch larger than the capacity still goes into an empty tap.
        t.append(batchOf(9, 7));
        CHECK(t.pending() == 9);
        std::printf("1. lossless wait/resume ok\n");
    }
    // 2. Stall timeout: one wait, then the tap stops waiting until a take.
    {
        HitTap t;
        t.setEnabled(true); t.setLossless(true); t.setCapacity(4);
        t.setStallTimeout(200ms);
        t.append(batchOf(3, 1));
        auto t0 = Clock::now();
        t.append(batchOf(3, 10));                      // room for 1: waits, gives up
        const auto waited = Clock::now() - t0;
        CHECK(waited >= 190ms);
        CHECK(t.stalled() && t.pending() == 4 && t.stalledDropped() == 2 && t.dropped() == 0);
        t0 = Clock::now();
        t.append(batchOf(5, 20));                      // stalled: no second wait
        CHECK(Clock::now() - t0 < 100ms);
        CHECK(t.stalledDropped() == 7);
        CHECK(t.take().size() == 4 && !t.stalled());   // the consumer is back
        std::atomic<bool> done{false};
        t.append(batchOf(4, 30));
        std::thread w([&] { t.append(batchOf(1, 40)); done = true; });
        std::this_thread::sleep_for(100ms);
        CHECK(!done);                                  // waits again after the take
        t.take();
        w.join();
        CHECK(t.stalledDropped() == 7);
        std::printf("2. stall timeout ok (waited %lld ms)\n",
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(waited).count());
    }
    // 3. Disabling, and close(), wake a waiter; close() keeps the hits.
    {
        HitTap t;
        t.setEnabled(true); t.setLossless(true); t.setCapacity(2);
        t.append(batchOf(2, 1));
        std::thread w([&] { t.append(batchOf(2, 5)); });
        std::this_thread::sleep_for(100ms);
        const auto t0 = Clock::now();
        t.setEnabled(false);
        w.join();
        CHECK(Clock::now() - t0 < 1s);

        HitTap c;
        c.setEnabled(true); c.setLossless(true); c.setCapacity(2);
        c.append(batchOf(2, 1));
        std::thread w2([&] { c.append(batchOf(3, 5)); });
        std::this_thread::sleep_for(100ms);
        c.close();
        w2.join();
        c.append(batchOf(4, 50));                      // closed: no wait, nothing dropped
        CHECK(c.pending() == 9 && c.dropped() == 0 && c.stalledDropped() == 0);
        CHECK(c.take().size() == 9);
        std::printf("3. disable / close wake waiters ok\n");
    }
    // 4. Decode stage, lossless, slow consumer: nothing dropped, every hit taken.
    {
        MockDigitizer::Options mo; mo.ratePerSec = 1000000; mo.dpp = DppType::PSD;
        MockDigitizer m(BoardParams{}, mo);
        const BoardInfo* bi = nullptr;
        const auto blocks = mockBlocks(400, &bi, m);
        std::uint64_t timed = 0, untimed = 0;
        countEvents(*bi, blocks, timed, untimed);

        HistogramStore store; HitTap tap;
        tap.setEnabled(true); tap.setLossless(true); tap.setCapacity(64);
        DecodeStage stage(*bi, store, tap, 4);
        stage.start();
        std::atomic<bool> stop{false};
        std::vector<Hit> got;
        std::thread consumer([&] {
            while (!stop) { auto v = tap.take(); got.insert(got.end(), v.begin(), v.end());
                            std::this_thread::sleep_for(2ms); }
        });
        for (const auto& b : blocks) stage.submit(b);  // the "reader"
        stage.stop();
        stop = true; consumer.join();
        auto rest = tap.take(); got.insert(got.end(), rest.begin(), rest.end());
        std::printf("4. decode stage: %zu hits of %llu timed, untimed %llu, holds %llu, dropped %llu\n",
                    got.size(), (unsigned long long)timed, (unsigned long long)tap.untimed(),
                    (unsigned long long)stage.readerHolds(), (unsigned long long)stage.blocksDropped());
        CHECK(stage.blocksDropped() == 0 && tap.dropped() == 0 && tap.stalledDropped() == 0);
        CHECK(got.size() == timed && tap.untimed() == untimed);
        CHECK(stage.readerHolds() > 0 && tap.waits() > 0);  // the consumer really was the bottleneck
    }
    // 5. A full decode queue holds the reader (lossless) instead of dropping;
    //    the same load drops in best-effort mode.
    {
        MockDigitizer::Options mo; mo.ratePerSec = 1000000;
        MockDigitizer m(BoardParams{}, mo);
        const BoardInfo* bi = nullptr;
        const auto blocks = mockBlocks(20, &bi, m);

        HistogramStore store; HitTap tap;
        tap.setEnabled(true); tap.setLossless(true); tap.setCapacity(1);
        DecodeStage stage(*bi, store, tap, 2);
        stage.start();
        std::atomic<std::size_t> submitted{0};
        std::thread reader([&] { for (const auto& b : blocks) { stage.submit(b); ++submitted; } });
        std::this_thread::sleep_for(300ms);
        // Nobody takes: one block in the tap's wait, two queued, the reader held.
        const std::size_t held = submitted;
        CHECK(held < blocks.size());
        CHECK(stage.blocksDropped() == 0 && stage.readerHolds() >= 1);
        std::size_t taken = 0;
        while (submitted < blocks.size() || stage.queued() > 0) { taken += tap.take().size(); std::this_thread::sleep_for(1ms); }
        reader.join();
        tap.close();                                   // as BoardRunner::stop: no waiting on the consumer
        stage.stop();
        taken += tap.take().size();
        std::uint64_t timed = 0, untimed = 0;
        countEvents(*bi, blocks, timed, untimed);
        CHECK(taken == timed && stage.blocksDropped() == 0);

        HistogramStore store2; HitTap tap2;
        tap2.setEnabled(true); tap2.setCapacity(1);      // best effort
        DecodeStage stage2(*bi, store2, tap2, 2);
        stage2.start();
        for (int i = 0; i < 2000; ++i) stage2.submit(blocks[static_cast<std::size_t>(i) % blocks.size()]);
        stage2.stop();
        std::printf("5. reader held after %zu of %zu blocks; best effort dropped %llu blocks\n",
                    held, blocks.size(), (unsigned long long)stage2.blocksDropped());
        CHECK(stage2.blocksDropped() > 0 || tap2.dropped() > 0);
    }
    // 6. A whole run: online (lossless, slow consumer) == offline from the file.
    {
        const fs::path dir = freshDir("run");
        Daq::Options o; o.maxFileBytes = 300000;          // a few part files
        Daq daq(dir.string(), 7, o);
        for (int b = 0; b < 2; ++b) {
            BoardSpec s; s.mock = true; s.decode = true; s.write = true; s.mockRate = 3000;
            s.params.name = "mock" + std::to_string(b);
            s.mockDpp = b == 0 ? DppType::PSD : DppType::PHA;
            CHECK(daq.addBoard(s) == b);
        }
        CHECK(daq.prepare());
        for (int b = 0; b < 2; ++b) {
            daq.hits(b).setCapacity(500);
            daq.hits(b).setLossless(true);
            daq.hits(b).setEnabled(true);
        }
        std::vector<std::vector<Hit>> online(2);
        std::atomic<bool> consuming{true};
        std::thread consumer([&] {
            while (consuming) {
                for (int b = 0; b < 2; ++b) { auto v = daq.hits(b).take(); online[b].insert(online[b].end(), v.begin(), v.end()); }
                std::this_thread::sleep_for(30ms);   // deliberately slow
            }
        });
        CHECK(daq.start());
        std::this_thread::sleep_for(1500ms);
        daq.stop();                                   // the consumer still takes, as in WebDAQ
        consuming = false; consumer.join();
        for (int b = 0; b < 2; ++b) {
            auto v = daq.hits(b).take(); online[b].insert(online[b].end(), v.begin(), v.end());
            std::printf("6. board %d: decode holds %llu, tap waits %llu\n", b,
                        (unsigned long long)daq.decodeHolds(b), (unsigned long long)daq.hits(b).waits());
            CHECK(daq.decodeDropped(b) == 0 && daq.blocksDropped(b) == 0);
            CHECK(daq.hits(b).dropped() == 0 && daq.hits(b).stalledDropped() == 0);
        }
        CHECK(daq.hits(0).waits() + daq.hits(1).waits() > 0);   // the consumer held the readout
        compareWithFile(dir, daq, online);
        fs::remove_all(dir);
    }
    // 7. Nobody takes, long stall timeout: the stop still returns at once and
    //    every hit is kept for a take after it.
    {
        const fs::path dir = freshDir("stop");
        Daq daq(dir.string(), 8);
        BoardSpec s; s.mock = true; s.decode = true; s.mockRate = 6000; s.params.name = "mock";
        CHECK(daq.addBoard(s) == 0);
        CHECK(daq.prepare());
        daq.hits(0).setCapacity(100);
        daq.hits(0).setStallTimeout(std::chrono::milliseconds(600000));
        daq.hits(0).setLossless(true);
        daq.hits(0).setEnabled(true);
        CHECK(daq.start());
        // Past the decode queue (1024 blocks): the reader is held when the stop comes.
        const auto until = Clock::now() + 10s;
        while (daq.decodeHolds(0) == 0 && Clock::now() < until) std::this_thread::sleep_for(50ms);
        CHECK(daq.decodeHolds(0) > 0);
        std::this_thread::sleep_for(100ms);
        const auto t0 = Clock::now();
        daq.stop();
        const auto took = Clock::now() - t0;
        std::vector<std::vector<Hit>> online(1);
        online[0] = daq.hits(0).take();
        std::printf("7. stop without a consumer took %lld ms, kept %zu hits\n",
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(took).count(),
                    online[0].size());
        CHECK(took < 5s);
        CHECK(daq.decodeDropped(0) == 0 && daq.hits(0).dropped() == 0 && daq.hits(0).stalledDropped() == 0);
        compareWithFile(dir, daq, online);
        fs::remove_all(dir);
    }
    std::printf("hits_lossless_test: all passed\n");
    return 0;
}
