#include "caendaq/HistogramStore.hpp"

#include <cmath>

namespace caendaq {

void HistogramStore::fill(const DecodedEvent& e) {
    std::lock_guard<std::mutex> lk(mtx_);
    Channel& c = ch_[key(e.board, e.channel)];

    const std::size_t cls = (e.pileup ? 1u : 0u) | (e.satu ? 2u : 0u);
    // Energy 0 is counted too: a V1725 DPP-PHA event that saturated the input
    // comes with energy 0, and skipping it hid clipping. A charge event (DPP-PSD)
    // has no energy.
    if (e.energy || !(e.qshort || e.qlong)) {
        auto& h = c.energy[cls];
        if (h.empty()) h.assign(kEnergyBins, 0);
        if (e.energy < kEnergyBins) ++h[e.energy];
    }
    if (e.qshort || e.qlong) {
        auto& qs = c.qshort[cls];
        auto& ql = c.qlong[cls];
        if (qs.empty()) qs.assign(kQShortBins, 0);
        if (ql.empty()) ql.assign(kQLongBins, 0);
        if (e.qshort < kQShortBins) ++qs[e.qshort];
        ++ql[e.qlong]; // qlong is 16-bit, always within kQLongBins

        // 2D DPP-PSD histogram: x = qlong (charge), y = PSD ratio 1 - qs/ql.
        if (e.qlong > 0) {
            auto& p = c.psd[cls];
            if (p.empty()) p.assign(kPsdXBins * kPsdYBins, 0);
            std::size_t xb = (static_cast<std::uint64_t>(e.qlong) * kPsdXBins) / kQLongMax;
            if (xb >= kPsdXBins) xb = kPsdXBins - 1;
            double ratio = 1.0 - static_cast<double>(e.qshort) / static_cast<double>(e.qlong);
            if (ratio < 0.0) ratio = 0.0;
            if (ratio > 1.0) ratio = 1.0;
            std::size_t yb = static_cast<std::size_t>(ratio * kPsdYBins);
            if (yb >= kPsdYBins) yb = kPsdYBins - 1;
            ++p[xb * kPsdYBins + yb];
        }
    }
    if (e.timed) {
        // Channels are read out in time order, so this is the previous hit; a
        // rare straggler (dt <= 0) is skipped rather than allowed to move time back.
        if (c.lastTimePs >= 0 && e.timePs > c.lastTimePs) {
            const double ns = static_cast<double>(e.timePs - c.lastTimePs) * 1e-3;
            long bin = static_cast<long>(std::floor(std::log10(ns) * kIntervalBinsPerDecade));
            if (bin < 0) bin = 0;
            if (bin >= static_cast<long>(kIntervalBins)) bin = kIntervalBins - 1;
            if (c.interval.empty()) c.interval.assign(kIntervalBins, 0);
            ++c.interval[static_cast<std::size_t>(bin)];
        }
        if (e.timePs > c.lastTimePs) c.lastTimePs = e.timePs;
    }
    if (e.wave.samples && e.wave.length) {
        c.lastWave.assign(e.wave.samples, e.wave.samples + e.wave.length);
        if (e.wave2.samples) c.lastWave2.assign(e.wave2.samples, e.wave2.samples + e.wave2.length);
        else c.lastWave2.clear();
        if (e.dp1.samples) c.lastDp1.assign(e.dp1.samples, e.dp1.samples + e.dp1.length);
        else c.lastDp1.clear();
        if (e.dp2.samples) c.lastDp2.assign(e.dp2.samples, e.dp2.samples + e.dp2.length);
        else c.lastDp2.clear();
        // A saturated pile-up event belongs to both kinds.
        if (e.pileup) c.lastWavePileup.assign(e.wave.samples, e.wave.samples + e.wave.length);
        if (e.satu)   c.lastWaveSatu.assign(e.wave.samples, e.wave.samples + e.wave.length);
        if (!e.pileup && !e.satu)
            c.lastWaveGood.assign(e.wave.samples, e.wave.samples + e.wave.length);
    }
    ++c.counts.events;
    if (e.pileup) ++c.counts.pileup;
    if (e.lost)   ++c.counts.lost;
    if (e.satu)   ++c.counts.satu;
}

const HistogramStore::Channel* HistogramStore::find(std::uint16_t board, std::uint16_t ch) const {
    auto it = ch_.find(key(board, ch));
    return it == ch_.end() ? nullptr : &it->second;
}

std::vector<std::uint32_t> HistogramStore::sum(const Split& h, std::size_t bins,
                                                bool pileup, bool saturated) {
    bool seen = false;
    for (const auto& v : h) seen = seen || !v.empty();
    if (!seen) return {};
    std::vector<std::uint32_t> out(bins, 0);
    for (std::size_t cls = 0; cls < kClasses; ++cls) {
        if (((cls & 1u) && !pileup) || ((cls & 2u) && !saturated)) continue;
        const auto& v = h[cls];
        for (std::size_t i = 0; i < v.size() && i < bins; ++i) out[i] += v[i];
    }
    return out;
}

std::vector<std::uint32_t> HistogramStore::read(Split Channel::*which, std::size_t bins,
                                                std::uint16_t board, std::uint16_t ch,
                                                bool pileup, bool saturated) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    return c ? sum(c->*which, bins, pileup, saturated) : std::vector<std::uint32_t>{};
}

std::vector<std::uint32_t> HistogramStore::energy(std::uint16_t board, std::uint16_t ch,
                                                  bool pileup, bool saturated) const {
    return read(&Channel::energy, kEnergyBins, board, ch, pileup, saturated);
}

std::vector<std::uint32_t> HistogramStore::qshort(std::uint16_t board, std::uint16_t ch,
                                                  bool pileup, bool saturated) const {
    return read(&Channel::qshort, kQShortBins, board, ch, pileup, saturated);
}

std::vector<std::uint32_t> HistogramStore::qlong(std::uint16_t board, std::uint16_t ch,
                                                 bool pileup, bool saturated) const {
    return read(&Channel::qlong, kQLongBins, board, ch, pileup, saturated);
}

std::vector<std::uint32_t> HistogramStore::psd(std::uint16_t board, std::uint16_t ch,
                                               bool pileup, bool saturated) const {
    return read(&Channel::psd, kPsdXBins * kPsdYBins, board, ch, pileup, saturated);
}

std::vector<std::uint32_t> HistogramStore::interval(std::uint16_t board, std::uint16_t ch) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    return c ? c->interval : std::vector<std::uint32_t>{};
}

std::vector<std::int16_t> HistogramStore::waveform(std::uint16_t board, std::uint16_t ch) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    return c ? c->lastWave : std::vector<std::int16_t>{};
}

std::vector<std::int16_t> HistogramStore::waveform(std::uint16_t board, std::uint16_t ch,
                                                   WaveKind kind) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    if (!c) return {};
    switch (kind) {
        case WaveKind::Good:      return c->lastWaveGood;
        case WaveKind::Pileup:    return c->lastWavePileup;
        case WaveKind::Saturated: return c->lastWaveSatu;
        default:                  return c->lastWave;
    }
}

std::uint64_t HistogramStore::events(std::uint16_t board, std::uint16_t ch) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    return c ? c->counts.events : 0;
}

HistogramStore::Counts HistogramStore::counts(std::uint16_t board, std::uint16_t ch) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    return c ? c->counts : Counts{};
}

std::vector<std::pair<std::uint16_t, std::uint16_t>> HistogramStore::channels() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<std::pair<std::uint16_t, std::uint16_t>> out;
    out.reserve(ch_.size());
    for (const auto& kv : ch_)
        out.emplace_back(static_cast<std::uint16_t>(kv.first >> 16),
                         static_cast<std::uint16_t>(kv.first & 0xFFFF));
    return out;
}

void HistogramStore::reset() {
    std::lock_guard<std::mutex> lk(mtx_);
    ch_.clear();
}

std::vector<std::int16_t> HistogramStore::waveform2(std::uint16_t board, std::uint16_t ch) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    return c ? c->lastWave2 : std::vector<std::int16_t>{};
}

std::vector<std::int16_t> HistogramStore::digitalProbe(std::uint16_t board, std::uint16_t ch, int which) const {
    std::lock_guard<std::mutex> lk(mtx_);
    const Channel* c = find(board, ch);
    if (!c) return {};
    return which == 2 ? c->lastDp2 : c->lastDp1;
}

} // namespace caendaq
