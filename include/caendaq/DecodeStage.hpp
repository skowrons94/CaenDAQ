#pragma once
//
// DecodeStage — the parallel decode tap.
//
// It runs on its own thread and consumes raw blocks from a bounded queue: the
// reader submits each block to BOTH the disk writer (must not drop) and here.
//
// By default the queue is best effort: if the decoder can't keep up, a block is
// dropped (counted) and spectra briefly lag, but the readout and the file are
// never slowed. When the board's HitTap is lossless (the hits are the only
// record of the run), submit() instead waits for room: the reader is held
// back and the board's own memory takes the load (dead time), nothing is
// dropped. The tap itself bounds that wait (HitTap stall timeout, close()).
//
#include <atomic>
#include <cstdint>
#include <thread>

#include "caendaq/AggregateDecoder.hpp"
#include "caendaq/BlockQueue.hpp"
#include "caendaq/BoardInfo.hpp"
#include "caendaq/HistogramStore.hpp"
#include "caendaq/HitTap.hpp"
#include "caendaq/RawBlock.hpp"

namespace caendaq {

class DecodeStage {
public:
    DecodeStage(const BoardInfo& info, HistogramStore& store, HitTap& hits,
                std::size_t queueCapacity = 1024);

    void start();
    // Best effort: drops (counted) if the decode queue is full, never blocks.
    // Lossless (hits.holdsReadout()): blocks until the queue takes the block.
    void submit(const BlockPtr& block);
    void stop();

    std::uint64_t eventsDecoded() const { return events_.load(); }
    // Blocks the decoder never saw: dropped while behind (best effort), or
    // refused because the decode thread had died (either mode).
    std::uint64_t blocksDropped() const { return queue_.dropped() + refused_.load(); }
    // Times submit() found the queue full in lossless mode and held the reader.
    std::uint64_t readerHolds() const { return holds_.load(); }
    std::size_t   queued() const { return queue_.size(); }
    std::uint64_t corruptAggregates() const { return decoder_.corruptCount(); }
    std::uint64_t boardFailures() const { return decoder_.boardFailCount(); }
    std::uint64_t incompleteEvents() const { return decoder_.incompleteCount(); }

private:
    void loop();

    AggregateDecoder decoder_;
    HistogramStore&  store_;
    HitTap&          hits_;
    std::vector<Hit> batch_;   // this block's hits, handed to hits_ in one go
    BlockQueue       queue_;
    const std::size_t queueCapacity_;
    std::thread      thread_;
    std::atomic<bool>          running_{false};
    std::atomic<std::uint64_t> events_{0};
    std::atomic<std::uint64_t> refused_{0};
    std::atomic<std::uint64_t> holds_{0};
};

} // namespace caendaq
