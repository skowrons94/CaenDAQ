#include "caendaq/MockDigitizer.hpp"

#include <thread>

#include "caendaq/Log.hpp"

namespace caendaq {

MockDigitizer::MockDigitizer(BoardParams params, Options opt)
    : params_(std::move(params)), opt_(opt) {
    if (opt_.maxBytes < opt_.minBytes) opt_.maxBytes = opt_.minBytes;
    // Always big enough for one fabricated aggregate (6 hdr + 2*63 event words).
    buffer_.resize(std::max<std::size_t>(opt_.maxBytes, 4096));

    // Plausible synthetic identity so the file header is exercised end-to-end.
    info_.modelName        = "MOCK-V1730";
    info_.model            = 730;
    info_.familyCode       = 0;
    info_.channels         = 16;
    info_.adcNBits         = 14;
    info_.serialNumber     = 4818;
    info_.boardRegId       = opt_.boardId & 0x1Fu;   // unique per board in the run
    info_.dppType          = opt_.dpp;               // PHA or PSD, from the board's config
    info_.nsPerSample      = 2;
    info_.nsPerTimetag     = 8;
    info_.rocFirmware      = "mock-roc";
    info_.amcFirmware      = "mock-amc";
    // Mirror the configured Start/Stop Mode into Acquisition Control (0x8100)
    // so board_info() reports the same chain a real board would.
    info_.acquisitionControl = opt_.startMode & 0x3u;
    info_.channelEnableMask = 0xFFFF;
    info_.connType         = params_.connType;
    info_.linkNum          = params_.linkNum;
    info_.node             = params_.node;
    info_.vmeBase          = params_.vmeBase;
}

std::uint32_t MockDigitizer::nextRand() {
    // xorshift32 — deterministic, no <random> dependency, good enough for filler.
    lfsr_ ^= lfsr_ << 13;
    lfsr_ ^= lfsr_ >> 17;
    lfsr_ ^= lfsr_ << 5;
    return lfsr_;
}

bool MockDigitizer::open() {
    open_ = true;
    LOG_INFO("MockDigitizer[" << params_.name << "]: open");
    return true;
}

bool MockDigitizer::configure() {
    LOG_INFO("MockDigitizer[" << params_.name << "]: configure ("
             << (params_.configPath.empty() ? "no file" : params_.configPath) << ")");
    return true;
}

bool MockDigitizer::arm() {
    // There is no cable and no external start signal here, so an armed mock
    // board simply begins producing straight away. The distinct entry point
    // still exercises Daq's arm-everything-then-trigger sequencing, and the log
    // line shows which boards a real system would have left waiting.
    LOG_INFO("MockDigitizer[" << params_.name << "]: armed (start mode "
             << startMode() << "; mock has no external start to wait for)");
    return start();
}

bool MockDigitizer::sendSWTrigger() {
    LOG_INFO("MockDigitizer[" << params_.name << "]: software trigger sent "
             "(would start the chain on real hardware)");
    return true;
}

bool MockDigitizer::start() {
    running_ = true;
    counter_ = 0;
    nextEmit_ = std::chrono::steady_clock::now();
    started_  = nextEmit_;
    LOG_INFO("MockDigitizer[" << params_.name << "]: start");
    return true;
}

bool MockDigitizer::read(const char** data, std::size_t* size) {
    *data = nullptr;
    *size = 0;
    if (!running_) return true;

    // Pace emission to the requested rate; return an empty (but valid) read when
    // it isn't time yet, exactly like a real board with no pending data.
    const auto now = std::chrono::steady_clock::now();
    if (now < nextEmit_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return true;
    }
    const auto period = std::chrono::nanoseconds(1'000'000'000ull /
                        (opt_.ratePerSec ? opt_.ratePerSec : 1));
    nextEmit_ += period;

    // Fabricate ONE valid V1730 (x730 family) board aggregate so the whole chain
    // (RUReader-readable file + online decoder) sees real events. The x730 event
    // framing is identical for DPP-PHA and DPP-PSD (TS word + one data word);
    // only the meaning of the data word and the decode path differ, so the same
    // aggregate serves both — see the per-event word below. When waveforms are
    // enabled the events also carry a synthetic trace (Trace flag + samples),
    // exactly as a real board configured for waveform recording would.
    //   couple 0 -> channels 0/1 (via the CH bit); energy | qshort/qlong ~ a soft peak.
    const bool          trace     = opt_.waveforms && opt_.traceSamples >= 2;
    // Dual trace (Board Configuration 0x8000, bit 11), as the board would be
    // set by its configuration or online tuning.
    bool dual = opt_.dualTrace;
    {
        std::lock_guard<std::mutex> guard(registersMutex_);
        auto it = registers_.find(0x8000);
        if (it != registers_.end()) dual = (it->second >> 11) & 1u;
    }
    const std::uint32_t nSamp     = trace ? (opt_.traceSamples & ~0xFu) : 0u; // multiple of 16
    const std::uint32_t nTraceW   = nSamp / 2;              // 2 samples / word
    const std::uint32_t evtSize   = 2 + nTraceW;            // TS + [trace] + charge
    const std::uint32_t nEvents   = 8 + (nextRand() % 24);  // 8..31 events
    const std::uint32_t coupleSize = 2 + nEvents * evtSize; // fmt(2) + events
    const std::uint32_t aggLen     = 4 + coupleSize;        // 4-word board-agg header

    // Grow the scratch buffer if this aggregate needs more room.
    if (buffer_.size() < static_cast<std::size_t>(aggLen) * sizeof(std::uint32_t))
        buffer_.resize(static_cast<std::size_t>(aggLen) * sizeof(std::uint32_t));

    auto* w = reinterpret_cast<std::uint32_t*>(buffer_.data());
    std::size_t k = 0;
    const std::uint32_t fail =
        (opt_.failEvery && (nextRand() % opt_.failEvery == 0u)) ? 1u : 0u; // board-FAIL (off by default)
    w[k++] = 0xA0000000u | (aggLen & 0x0FFFFFFFu);   // sync + length
    w[k++] = ((info_.boardRegId & 0x1Fu) << 27) | (fail << 26) | 0x01u; // board id, [FAIL], channelMask = couple 0
    w[k++] = static_cast<std::uint32_t>(counter_ & 0x7FFFFF); // aggregate counter
    w[k++] = static_cast<std::uint32_t>(counter_);            // aggregate time tag
    w[k++] = coupleSize;                             // couple-aggregate size
    // data format: Charge(30) + TS(29) [+ Trace(27) + NumSamples cfg in bits 0..15]
    std::uint32_t fmt = (1u << 30) | (1u << 29);
    if (trace) fmt |= (1u << 27) | ((nSamp / 8u) & 0xFFFFu); // NumSamples cfg = samples/8
    if (trace && dual) fmt |= (1u << 31);                    // DT: two traces interleaved
    w[k++] = fmt;

    // Time stamps follow the wall clock, as a board's do (in nsPerSample ticks;
    // the 31-bit counter wraps every few seconds, as on a board without the
    // extended time stamp). The aggregate covers the period just emitted:
    // channel 0 fires at even spacing, channel 1 between those, and one channel-1
    // hit in three comes 10 ticks after its channel-0 partner — a coincidence.
    const std::uint64_t tickNs   = info_.nsPerSample ? info_.nsPerSample : 1;
    const std::uint64_t nowTicks = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(nextEmit_ - started_).count()) / tickNs;
    const std::uint64_t spanTicks = static_cast<std::uint64_t>(period.count()) / tickNs;
    const std::uint64_t pairs     = (nEvents + 1) / 2;
    const std::uint64_t pairStep  = spanTicks / pairs ? spanTicks / pairs : 1;
    const std::uint64_t base      = nowTicks > spanTicks ? nowTicks - spanTicks : 0;

    for (std::uint32_t e = 0; e < nEvents; ++e) {
        const std::uint32_t chBit = e & 1u;          // alternate channel 0/1
        std::uint64_t t = base + (e / 2) * pairStep;
        if (chBit) t += (nextRand() % 3u == 0u) ? 10u : 1u + nextRand() % (pairStep / 2 + 1);
        const std::uint32_t ts = static_cast<std::uint32_t>(t & 0x7FFFFFFFu);
        w[k++] = (chBit << 31) | (ts & 0x7FFFFFFFu);              // time word (+CH bit)

        if (trace) {
            // Synthetic pulse: flat baseline, quick rise, linear decay (14-bit).
            for (std::uint32_t s = 0; s < nSamp; s += 2) {
                auto sample = [&](std::uint32_t idx) -> std::uint32_t {
                    int v = 1000; // baseline
                    if (idx >= 20 && idx < 30)      v = 1000 + (idx - 20) * 250;      // rise
                    else if (idx >= 30)             v = 3500 - static_cast<int>((idx - 30) * 30); // decay
                    if (v < 300)   v = 300;
                    if (v > 16383) v = 16383;
                    return static_cast<std::uint32_t>(v);
                };
                // Digital probes: probe 1 high while the pulse is above
                // baseline (a gate), probe 2 (the trigger) one sample at the edge.
                auto half = [&](std::uint32_t idx, std::uint32_t v) -> std::uint32_t {
                    const std::uint32_t dp1 = (idx >= 20 && idx < 90) ? 1u : 0u;
                    const std::uint32_t dp2 = (idx == 22) ? 1u : 0u;
                    return (v & 0x3FFFu) | (dp1 << 14) | (dp2 << 15);
                };
                if (dual) {
                    // One word per time: trace 1 (the input) and trace 2 (a
                    // trapezoid). DPP-PHA sends trace 1 in the high half, as a
                    // V1725SD does (DataLayout::dualSwap); PSD in the low half.
                    const std::uint32_t t = s;   // every other sample time
                    std::uint32_t trap = 0;
                    if (t >= 30 && t < 50)       trap = (t - 30) * 100;
                    else if (t >= 50 && t < 80)  trap = 2000;
                    else if (t >= 80 && t < 100) trap = 2000 - (t - 80) * 100;
                    const std::uint32_t input = half(t, sample(t)), second = half(t, trap);
                    w[k++] = info_.dppType == DppType::PHA ? (second | (input << 16)) : (input | (second << 16));
                } else {
                    w[k++] = half(s, sample(s)) | (half(s + 1, sample(s + 1)) << 16);
                }
            }
        }

        const std::uint32_t pileup = (nextRand() % 20u == 0u) ? 1u : 0u; // ~5% pile-up
        if (info_.dppType == DppType::PHA) {
            // PHA energy word: 15-bit energy peak (bits 0..14) + pile-up (bit 15).
            // The PHA extras/flag field (bits 16..20, read as satu/lost) stays 0.
            const std::uint32_t noise  = (nextRand() % 1600) + (nextRand() % 1600);
            const std::uint32_t energy = (8000u + noise) & 0x7FFFu; // soft peak ~8000-11000
            w[k++] = energy | (pileup << 15);                       // energy word (+PU bit)
        } else {
            // PSD charge word: qshort (bits 0..14) + pile-up (bit 15) + qlong (bits 16..31).
            // qlong ~ soft peak near 6000 (sum of uniforms ≈ Gaussian); qshort ≈ qlong/2.
            const std::uint32_t noise = (nextRand() % 800) + (nextRand() % 800) + (nextRand() % 800);
            const std::uint32_t qlong  = (4800u + noise) & 0xFFFFu;
            const std::uint32_t qshort = (qlong / 2) & 0x7FFFu;
            w[k++] = qshort | (pileup << 15) | (qlong << 16);       // charge word (+PU bit)
        }
    }
    ++counter_;

    *data = buffer_.data();
    *size = k * sizeof(std::uint32_t);
    return true;
}

bool MockDigitizer::writeRegister(std::uint32_t address, std::uint32_t value) {
    if (!open_) return false;
    {
        std::lock_guard<std::mutex> guard(registersMutex_);
        registers_[address] = value;
    }
    LOG_INFO("MockDigitizer[" << params_.name << "]: wrote 0x" << std::hex << value
             << " to register 0x" << address << std::dec);
    return true;
}

bool MockDigitizer::readRegister(std::uint32_t address, std::uint32_t* value) {
    if (!open_ || value == nullptr) return false;
    std::lock_guard<std::mutex> guard(registersMutex_);
    const auto it = registers_.find(address);
    // Never written online: report zero rather than failing, so a caller can
    // read any address back without special-casing the mock.
    *value = (it == registers_.end()) ? 0u : it->second;
    return true;
}

bool MockDigitizer::stop() {
    running_ = false;
    LOG_INFO("MockDigitizer[" << params_.name << "]: stop (" << counter_ << " buffers emitted)");
    return true;
}

void MockDigitizer::close() {
    if (!open_) return;
    open_ = false;
    LOG_INFO("MockDigitizer[" << params_.name << "]: close");
}

} // namespace caendaq
