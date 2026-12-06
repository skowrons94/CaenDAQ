#include "caendaq/DecodeStage.hpp"

#include <chrono>

#include "caendaq/Log.hpp"

namespace caendaq {

DecodeStage::DecodeStage(const BoardInfo& info, HistogramStore& store, HitTap& hits,
                         std::size_t queueCapacity)
    : store_(store), hits_(hits), queue_(queueCapacity),
      queueCapacity_(queueCapacity ? queueCapacity : 1) {
    decoder_.registerBoard(info);
}

void DecodeStage::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread([this] { loop(); });
}

void DecodeStage::submit(const BlockPtr& block) {
    if (hits_.holdsReadout()) {
        // Lossless: the hits are the only record, so hold the reader until the
        // decoder takes the block. Refused only if the decode thread is gone.
        if (queue_.size() >= queueCapacity_) holds_.fetch_add(1, std::memory_order_relaxed);
        if (!queue_.pushWait(block)) refused_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Zero wait: if the decoder is behind, drop immediately (counted) rather than
    // back-pressuring the reader. Data is still safe on disk via the writer path.
    if (!queue_.push(block, std::chrono::milliseconds(0)) && queue_.closed())
        refused_.fetch_add(1, std::memory_order_relaxed);
}

void DecodeStage::stop() {
    if (!running_.exchange(false)) return;
    queue_.close();
    if (thread_.joinable()) thread_.join();
}

void DecodeStage::loop() {
    try {
        while (auto block = queue_.pop()) {
            const BlockPtr& b = *block;
            if (!b) continue;
            const bool tapping = hits_.enabled();
            batch_.clear();
            std::uint64_t untimed = 0;
            const std::size_t n =
                decoder_.decode(b->data(), b->size(), [&](const DecodedEvent& e) {
                    store_.fill(e);
                    if (!tapping) return;
                    // A hit without a time (no time stamp recorded, or a
                    // board whose clock is unknown) cannot be in coincidence.
                    if (e.timePs > 0) batch_.push_back(HitTap::fromEvent(e));
                    else ++untimed;
                });
            if (tapping) {
                hits_.addUntimed(untimed);
                hits_.append(batch_);
            }
            events_.fetch_add(n, std::memory_order_relaxed);
        }
    } catch (const std::exception& e) {
        LOG_ERROR("DecodeStage: exception: " << e.what());
    } catch (...) {
        LOG_ERROR("DecodeStage: unknown exception");
    }
    // Nobody pops any more: refuse further blocks rather than let a lossless
    // submit() wait forever on a queue that never empties. After a normal
    // stop the queue is already closed and drained; after an exception what
    // it still holds is counted, never silently lost.
    queue_.close();
    std::size_t left = 0;
    while (queue_.size() > 0) { bool t = false; if (queue_.popFor(std::chrono::milliseconds(0), t)) ++left; }
    refused_.fetch_add(left, std::memory_order_relaxed);
}

} // namespace caendaq
