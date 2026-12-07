#pragma once
//
// HistogramStore — thread-safe online spectra + latest waveform per channel.
//
// The decode thread calls fill() for every event; the consumer (later the
// pybind11 layer / a monitor) takes snapshots under the same lock. Histograms
// are plain integer-bin arrays — no ROOT — so the Python side can wrap them in a
// TH1 (or anything else) itself.
//
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "caendaq/DecodedEvent.hpp"

namespace caendaq {

class HistogramStore {
public:
    // Bin counts. Energy/qshort are 15-bit (0x8000), qlong is 16-bit.
    static constexpr std::size_t kEnergyBins = 32768;
    static constexpr std::size_t kQShortBins = 32768;
    static constexpr std::size_t kQLongBins  = 65536;
    // 2D DPP-PSD plot: x = qlong (charge), y = PSD ratio 1 - qshort/qlong in [0,1].
    static constexpr std::size_t kPsdXBins   = 2048;
    static constexpr std::size_t kPsdYBins   = 256;
    static constexpr std::uint32_t kQLongMax = 65536; // x-axis range
    // Time between consecutive hits of a channel, on a log axis: kIntervalBins
    // bins from 1 ns to 10 s, kIntervalBinsPerDecade per decade. A random source
    // gives one smooth bump at 1/rate; dead time is the cut at its left edge,
    // double triggering or ringing a spike at small intervals, a pulser or
    // periodic noise a sharp line.
    static constexpr std::size_t kIntervalBinsPerDecade = 100;
    static constexpr std::size_t kIntervalDecades       = 10;
    static constexpr std::size_t kIntervalBins = kIntervalBinsPerDecade * kIntervalDecades;

    // Cumulative per-channel counters, for rate computation downstream.
    struct Counts {
        std::uint64_t events = 0;
        std::uint64_t pileup = 0;
        std::uint64_t lost   = 0;
        std::uint64_t satu   = 0;
    };

    // The energy, charge and PSD spectra are kept apart by event class, so a
    // viewer can leave pile-up or saturated events out of a spectrum after the
    // fact, for the whole run so far: class = (pile-up ? 1 : 0) | (saturated ? 2 : 0).
    // A class's arrays are allocated on its first event, so a channel that
    // never sees pile-up or saturation costs what it did before the split.
    static constexpr std::size_t kClasses = 4;

    void fill(const DecodedEvent& e);

    // Snapshots (copied under the lock). Empty vector if the channel is unseen.
    // pileup / saturated: whether events with that flag are counted (an event
    // with both flags only when both are). The defaults give every event.
    // A channel with events, none of them of the classes asked for, gives a
    // full-length array of zeros rather than an empty one.
    std::vector<std::uint32_t> energy(std::uint16_t board, std::uint16_t ch,
                                      bool pileup = true, bool saturated = true) const;
    std::vector<std::uint32_t> qshort(std::uint16_t board, std::uint16_t ch,
                                      bool pileup = true, bool saturated = true) const;
    std::vector<std::uint32_t> qlong (std::uint16_t board, std::uint16_t ch,
                                      bool pileup = true, bool saturated = true) const;
    // Flattened 2D PSD histogram (row-major, kPsdXBins rows × kPsdYBins cols).
    // Empty until the channel receives a PSD event.
    std::vector<std::uint32_t> psd(std::uint16_t board, std::uint16_t ch,
                                   bool pileup = true, bool saturated = true) const;
    // Time between consecutive hits (see kIntervalBins). Empty until two hits
    // with a known time have been seen.
    std::vector<std::uint32_t> interval(std::uint16_t board, std::uint16_t ch) const;
    std::vector<std::int16_t>  waveform(std::uint16_t board, std::uint16_t ch) const;
    // Latest waveform of one kind of event, so a viewer can show a pile-up
    // trace, or a clean one, rather than whichever came last.
    enum class WaveKind { Any = 0, Good = 1, Pileup = 2, Saturated = 3 };
    std::vector<std::int16_t>  waveform(std::uint16_t board, std::uint16_t ch, WaveKind kind) const;
    // Trace 2 of the latest event (empty unless dual trace), and its digital
    // probes (which = 1 or 2; 0/1 per sample).
    std::vector<std::int16_t>  waveform2(std::uint16_t board, std::uint16_t ch) const;
    std::vector<std::int16_t>  digitalProbe(std::uint16_t board, std::uint16_t ch, int which) const;
    std::uint64_t              events(std::uint16_t board, std::uint16_t ch) const;
    Counts                     counts(std::uint16_t board, std::uint16_t ch) const;

    // (board,channel) pairs that have received at least one event.
    std::vector<std::pair<std::uint16_t, std::uint16_t>> channels() const;

    void reset();

private:
    // One spectrum per event class, each empty until that class is filled.
    using Split = std::array<std::vector<std::uint32_t>, kClasses>;

    struct Channel {
        Split energy;
        Split qshort;
        Split qlong;
        Split psd;                           // flattened kPsdXBins × kPsdYBins
        std::vector<std::uint32_t> interval; // kIntervalBins, log axis
        std::int64_t               lastTimePs = -1;
        std::vector<std::int16_t>  lastWave;
        std::vector<std::int16_t>  lastWaveGood;    // neither pile-up nor saturated
        std::vector<std::int16_t>  lastWavePileup;
        std::vector<std::int16_t>  lastWaveSatu;
        // Of the latest event with a trace: trace 2 (dual trace) and the two
        // digital probes, sample by sample with lastWave.
        std::vector<std::int16_t>  lastWave2;
        std::vector<std::int16_t>  lastDp1;
        std::vector<std::int16_t>  lastDp2;
        Counts                     counts;
    };

    static std::uint32_t key(std::uint16_t board, std::uint16_t ch) {
        return (static_cast<std::uint32_t>(board) << 16) | ch;
    }
    const Channel* find(std::uint16_t board, std::uint16_t ch) const; // caller holds lock
    // Sum of the classes asked for; empty when no class has been filled.
    static std::vector<std::uint32_t> sum(const Split& h, std::size_t bins,
                                          bool pileup, bool saturated);
    std::vector<std::uint32_t> read(Split Channel::*which, std::size_t bins,
                                    std::uint16_t board, std::uint16_t ch,
                                    bool pileup, bool saturated) const;

    mutable std::mutex          mtx_;
    std::map<std::uint32_t, Channel> ch_;
};

} // namespace caendaq
