#pragma once
//
// HitTap — the hits of one board, for whoever builds coincidences from them.
//
// A coincidence needs every hit of every channel involved, in time, across
// boards; the spectra in HistogramStore have long forgotten when anything
// happened. The decode thread therefore appends a compact record per hit here
// (16 bytes), and the consumer (WebDAQ's coincidence builder) takes the whole
// batch every few hundred milliseconds.
//
// Off unless enabled, so a run without coincidences pays nothing. Two modes:
//
//  * Best effort (default): past `capacity` hits the newest are dropped and
//    counted (dropped()) rather than growing memory — a consumer that stopped
//    taking cannot take the DAQ with it. Fine while the raw file keeps
//    everything.
//
//  * Lossless (setLossless(true)): for runs where the hits are the only record.
//    A batch that does not fit makes the decode thread WAIT until take() makes
//    room; the decode queue then fills and DecodeStage holds the reader (see
//    DecodeStage::submit), so the back-pressure ends at the boards, whose own
//    memory fills — board dead time, not a silent software drop.
//
//    Two exits keep a run from hanging on a consumer that died:
//     - a wait longer than the stall timeout (30 s by default) gives up: what
//       does not fit is dropped and counted in stalledDropped(), and the tap
//       stays "stalled" — later batches that do not fit are dropped and counted
//       at once, without waiting — until the next take() shows the consumer is
//       back. So a dead consumer costs one timeout, not one per block.
//     - close(), called by Daq::stop() / BoardRunner::stop() BEFORE the reader
//       and the decoder are stopped: from then on append() never waits and
//       ignores the capacity, so the decoder drains everything still queued or
//       left in the boards into the tap without depending on anybody taking.
//       Memory past the capacity is bounded by what the decode queue and the
//       post-stop board readout hold. Hits are kept, not dropped: the consumer
//       takes them after stop() returns. take() keeps working after close().
//    Hence the stop never deadlocks, and every hit is either delivered or
//    counted (dropped / stalledDropped; untimed() for hits without a time).
//
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

#include "caendaq/DecodedEvent.hpp"

namespace caendaq {

struct Hit {
    std::int64_t  timePs;   // DecodedEvent::timePs
    std::uint16_t energy;   // PHA energy, or PSD qlong
    std::uint8_t  channel;
    std::uint8_t  flags;    // bit0 pile-up, bit1 saturated, bit2 lost
    std::uint16_t qshort;   // PSD short-gate charge; 0 for PHA
    std::uint16_t reserved; // keeps the record 16 bytes, numpy-friendly
};
static_assert(sizeof(Hit) == 16, "Hit must stay 16 bytes: the Python dtype mirrors it");

class HitTap {
public:
    static constexpr std::size_t kDefaultCapacity = 1u << 20;   // ~16 MB
    static constexpr std::chrono::milliseconds kDefaultStallTimeout{30000};

    void setEnabled(bool on) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            enabled_ = on;
            if (!on) hits_.clear();
        }
        room_.notify_all();
    }
    bool enabled() const { std::lock_guard<std::mutex> lk(mtx_); return enabled_; }
    void setCapacity(std::size_t n) {
        { std::lock_guard<std::mutex> lk(mtx_); capacity_ = n ? n : 1; }
        room_.notify_all();
    }
    std::size_t capacity() const { std::lock_guard<std::mutex> lk(mtx_); return capacity_; }

    // Lossless: append() waits for room instead of dropping (see above).
    void setLossless(bool on) {
        { std::lock_guard<std::mutex> lk(mtx_); lossless_ = on; stalled_ = false; }
        room_.notify_all();
    }
    bool lossless() const { std::lock_guard<std::mutex> lk(mtx_); return lossless_; }
    // True when enabled and lossless: the decode stage then holds the reader
    // rather than drop a block (DecodeStage::submit).
    bool holdsReadout() const { std::lock_guard<std::mutex> lk(mtx_); return enabled_ && lossless_; }

    void setStallTimeout(std::chrono::milliseconds t) {
        { std::lock_guard<std::mutex> lk(mtx_); stallTimeout_ = t.count() > 0 ? t : std::chrono::milliseconds(1); }
        room_.notify_all();
    }
    std::chrono::milliseconds stallTimeout() const { std::lock_guard<std::mutex> lk(mtx_); return stallTimeout_; }

    // End of the run: wake any waiter; from now on append() neither waits nor
    // drops for capacity in lossless mode (see above). open() undoes it.
    void close() {
        { std::lock_guard<std::mutex> lk(mtx_); closed_ = true; }
        room_.notify_all();
    }
    void open() { std::lock_guard<std::mutex> lk(mtx_); closed_ = false; stalled_ = false; }
    bool closed() const { std::lock_guard<std::mutex> lk(mtx_); return closed_; }

    // Decode thread: append one block's worth at once (one lock per block).
    void append(const std::vector<Hit>& batch) {
        if (batch.empty()) return;
        std::unique_lock<std::mutex> lk(mtx_);
        if (!enabled_) return;
        if (lossless_) {
            // A batch larger than the capacity goes into an empty tap whole,
            // or it could never fit.
            auto fits = [&] { return hits_.empty() || hits_.size() + batch.size() <= capacity_; };
            if (!closed_ && !stalled_ && !fits()) {
                ++waits_;
                const bool ok = room_.wait_for(lk, stallTimeout_, [&] {
                    return !enabled_ || !lossless_ || closed_ || fits();
                });
                if (!enabled_) return;
                if (!ok) stalled_ = true;   // consumer gone: stop waiting until it takes
            }
            if (lossless_) {
                if (closed_ || fits()) {
                    hits_.insert(hits_.end(), batch.begin(), batch.end());
                    return;
                }
                // Stalled (now or earlier): keep what fits, count the rest.
                const std::size_t n = room();
                hits_.insert(hits_.end(), batch.begin(), batch.begin() + static_cast<long>(n));
                stalledDropped_ += batch.size() - n;
                return;
            }
            // Lossless switched off while waiting: fall through to best effort.
        }
        const std::size_t n = batch.size() < room() ? batch.size() : room();
        hits_.insert(hits_.end(), batch.begin(), batch.begin() + static_cast<long>(n));
        dropped_ += batch.size() - n;
    }

    // Hits without a time (DecodedEvent::timePs <= 0) cannot be in coincidence
    // and are not tapped; the decode thread counts them here.
    void addUntimed(std::uint64_t n) {
        if (!n) return;
        std::lock_guard<std::mutex> lk(mtx_);
        if (enabled_) untimed_ += n;
    }

    // Consumer: everything since the last take, in decode order. Wakes a
    // decode thread waiting for room and ends a stall.
    std::vector<Hit> take() {
        std::vector<Hit> out;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            out.swap(hits_);
            stalled_ = false;
        }
        room_.notify_all();
        return out;
    }

    std::uint64_t dropped() const { std::lock_guard<std::mutex> lk(mtx_); return dropped_; }
    std::uint64_t stalledDropped() const { std::lock_guard<std::mutex> lk(mtx_); return stalledDropped_; }
    std::uint64_t untimed() const { std::lock_guard<std::mutex> lk(mtx_); return untimed_; }
    // Times append() had to wait for room (lossless only): how often the
    // consumer held the readout.
    std::uint64_t waits() const { std::lock_guard<std::mutex> lk(mtx_); return waits_; }
    bool          stalled() const { std::lock_guard<std::mutex> lk(mtx_); return stalled_; }
    std::size_t   pending() const { std::lock_guard<std::mutex> lk(mtx_); return hits_.size(); }

    static Hit fromEvent(const DecodedEvent& e) {
        Hit h{};
        h.timePs  = e.timePs;
        h.energy  = e.energy ? e.energy : e.qlong;
        h.channel = static_cast<std::uint8_t>(e.channel);
        h.flags   = static_cast<std::uint8_t>((e.pileup ? 1 : 0) | (e.satu ? 2 : 0) | (e.lost ? 4 : 0));
        h.qshort  = e.qshort;
        return h;
    }

private:
    std::size_t room() const { return capacity_ > hits_.size() ? capacity_ - hits_.size() : 0; }

    mutable std::mutex        mtx_;
    std::condition_variable   room_;
    bool                      enabled_  = false;
    bool                      lossless_ = false;
    bool                      closed_   = false;
    bool                      stalled_  = false;
    std::size_t               capacity_ = kDefaultCapacity;
    std::chrono::milliseconds stallTimeout_ = kDefaultStallTimeout;
    std::vector<Hit>          hits_;
    std::uint64_t             dropped_        = 0;
    std::uint64_t             stalledDropped_ = 0;
    std::uint64_t             untimed_        = 0;
    std::uint64_t             waits_          = 0;
};

} // namespace caendaq
