// The event formats of the CAEN register manuals, checked word by word:
//
//   x725/x730 DPP-PHA  UM5678 rev5 p.110  EXTRAS [26:16] with its own bit list
//   x724     DPP-PHA   UM6769 rev4 p.111  time-word bit 31 is RO/TT, EXTRAS [27:16]
//   x725/x730 DPP-PSD  UM4380 rev7 p.30   flags in EXTRAS modes 1 and 2
//   x720     DPP-PSD   UM4855 rev1 p.95   EXTRAS is the time stamp only with EET;
//                                         dual trace: low half baseline
//
// Each case builds one board aggregate by hand and decodes it.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "caendaq/AggregateDecoder.hpp"
#include "DataFrame.h"

using namespace caendaq;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

// One board aggregate (board 0, channel mask bit 0) holding one channel
// aggregate with `events` (each `evtSize` words) behind `format`.
std::vector<std::uint32_t> aggregate(std::uint32_t format, const std::vector<std::vector<std::uint32_t>>& events) {
    std::uint32_t payload = 0;
    for (const auto& e : events) payload += static_cast<std::uint32_t>(e.size());
    const std::uint32_t couple = 2 + payload;
    std::vector<std::uint32_t> buf{0xA0000000u | (4 + couple), 0x00000001u, 0, 0, couple, format};
    for (const auto& e : events) buf.insert(buf.end(), e.begin(), e.end());
    return buf;
}

std::vector<DecodedEvent> decode(const std::vector<std::uint32_t>& buf, DppType dpp, const char* model,
                                 AggregateDecoder& dec, std::vector<std::vector<std::int16_t>>* waves = nullptr) {
    dec.registerBoard(0, dpp, model);
    std::vector<DecodedEvent> out;
    dec.decode(reinterpret_cast<const char*>(buf.data()), buf.size() * 4, [&](const DecodedEvent& e) {
        out.push_back(e);
        if (waves && e.wave.samples) {
            waves->emplace_back(e.wave.samples, e.wave.samples + e.wave.length);
            if (e.wave2.samples) waves->emplace_back(e.wave2.samples, e.wave2.samples + e.wave2.length);
        }
    });
    return out;
}

void x730Pha() {
    // Format: Energy (30) + TS (29). Event: [time][energy].
    const std::uint32_t fmt = (1u << 30) | (1u << 29);
    auto energy = [](std::uint32_t e, std::uint32_t extras, bool pu) {
        return e | (pu ? 1u << 15 : 0u) | (extras << 16);
    };
    AggregateDecoder dec;
    const auto ev = decode(aggregate(fmt, {
        {10, energy(500, 1u << 7, false)},          // coincidence matched: not saturated
        {11, energy(501, 1u << 10, false)},         // trapezoid saturation (bit 10, beyond the old 5-bit field)
        {12, energy(502, 1u << 9, false)},          // pile-up flag
        {13, energy(0, (1u << 3) | (1u << 1), true)},   // fake roll-over event: not an event
        {14, energy(504, 1u << 5, false)},          // lost-trigger scaler
    }), DppType::PHA, "V1730", dec);
    check(ev.size() == 4, "x730 PHA: the fake roll-over event is not counted");
    check(dec.fakeCount() == 1, "x730 PHA: the fake event is counted as fake");
    check(ev.size() == 4 && !ev[0].satu && !ev[0].pileup, "x730 PHA: EXTRAS bit 7 (coincidence) is no saturation");
    check(ev.size() == 4 && ev[1].satu, "x730 PHA: EXTRAS bit 10 (trapezoid saturation) is saturation");
    check(ev.size() == 4 && ev[2].pileup, "x730 PHA: EXTRAS bit 9 is pile-up");
    check(ev.size() == 4 && ev[3].lost && ev[3].energy == 504, "x730 PHA: EXTRAS bit 5 is the lost-trigger tag");
}

void x730PhaTraces() {
    // As a V1725SD (AMC 139.137) sent them: Board Configuration 0x16FE905, dual
    // trace, analog probe 1 RC-CR2 (AP1 = 10), probe 2 baseline (AP2 = 11).
    // The low half of each word is probe 2 (baseline 366), the high half probe
    // 1 (RC-CR2 -17 as 14-bit two's complement, 0x3FEF).
    const std::uint32_t traceFmt = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 27) | 1u;   // 8 samples
    const std::uint32_t w = 366u | (0x3FEFu << 16);
    {
        AggregateDecoder dec;
        std::vector<std::vector<std::int16_t>> waves;
        const auto ev = decode(aggregate(traceFmt | (2u << 22) | (3u << 20), {{9u, w, w, w, w, 700u}}),
                               DppType::PHA, "V1725SD", dec, &waves);
        check(ev.size() == 1 && waves.size() == 2 && waves[0][0] == -17 && waves[1][0] == 366,
              "x725 PHA dual trace: trace 1 is probe 1 (high half), signed RC-CR2; trace 2 the baseline");
    }
    {
        // Single trace of RC-CR2 (AP1 = 10): every sample signed. Input (AP1 = 00): not.
        const std::uint32_t single = traceFmt & ~(1u << 31);
        AggregateDecoder dec;
        std::vector<std::vector<std::int16_t>> waves;
        decode(aggregate(single | (2u << 22), {{9u, 0x3FEFu | (0x3FEFu << 16), w, w, w, 700u}}),
               DppType::PHA, "V1730", dec, &waves);
        check(waves.size() == 1 && waves[0][0] == -17 && waves[0][1] == -17, "x730 PHA: a single RC-CR2 trace is signed");
        AggregateDecoder dec2;
        std::vector<std::vector<std::int16_t>> raw;
        decode(aggregate(single, {{9u, 0x3E80u | (0x3E80u << 16), w, w, w, 700u}}), DppType::PHA, "V1730", dec2, &raw);
        check(raw.size() == 1 && raw[0][0] == 16000, "x730 PHA: an input trace is not signed");
    }
}

void x724Pha() {
    // Format: Energy (29) + TS (28). No channel bit, no extras word.
    const std::uint32_t fmt = (1u << 29) | (1u << 28);
    auto energy = [](std::uint32_t e, std::uint32_t extras, bool pu) {
        return e | (pu ? 1u << 15 : 0u) | (extras << 16);
    };
    AggregateDecoder dec;
    const auto ev = decode(aggregate(fmt, {
        {(1u << 31) | 5u, energy(700, 0, false)},           // RO / TT in bit 31: a good event
        {6u, energy(701, 1u << 10, true)},                  // PILE_UP (bit 10) with PU
        {7u, energy(0x7FFF, 0, true)},                      // legacy saturation: PU + full scale
        {8u, energy(702, 1u << 4, true)},                   // INPUT SATURATION
    }), DppType::PHA, "V1724", dec);
    check(dec.uninitialisedCount() == 0, "x724 PHA: time-word bit 31 does not condemn the aggregate");
    check(ev.size() == 4, "x724 PHA: all four events decoded");
    check(ev.size() == 4 && ev[0].timestamp == 5 && !ev[0].pileup && !ev[0].satu, "x724 PHA: the time tag leaves bit 31 out");
    check(ev.size() == 4 && ev[1].pileup && !ev[1].satu, "x724 PHA: EXTRAS bit 10 is pile-up");
    check(ev.size() == 4 && ev[2].satu && !ev[2].pileup, "x724 PHA: PU with full-scale energy is saturation, not pile-up");
    check(ev.size() == 4 && ev[3].satu && !ev[3].pileup, "x724 PHA: EXTRAS bit 4 is saturation, not pile-up");
}

void x730PsdFlagsInMode2() {
    // Format: Charge (30) + TS (29) + Extras (28), extras option 010 in [26:24].
    const std::uint32_t fmt = (1u << 30) | (1u << 29) | (1u << 28) | (2u << 24);
    const std::uint32_t clipped = (3u << 16) | (1u << 14) | 0x155;   // ext TS 3, over-range, fine TS
    const std::uint32_t lostTag = (1u << 12);
    const std::uint32_t charge = 100u | (1u << 15) | (200u << 16);    // PUR set
    AggregateDecoder dec;
    const auto ev = decode(aggregate(fmt, {{20, clipped, charge}, {21, lostTag, 100u | (200u << 16)}}),
                           DppType::PSD, "V1730", dec);
    check(ev.size() == 2, "x730 PSD: both events decoded");
    check(ev.size() == 2 && ev[0].satu, "x730 PSD: over-range flag read in EXTRAS mode 2");
    check(ev.size() == 2 && !ev[0].pileup, "x730 PSD: PUR of a clipped pulse is not pile-up");
    check(ev.size() == 2 && ev[0].timestamp == ((3ull << 31) | 20u), "x730 PSD: extended time stamp in mode 2");
    check(ev.size() == 2 && ev[1].lost, "x730 PSD: bit 12 (every N lost triggers) read in mode 2");
}

void x720Psd() {
    // Format: Charge (30) + TS (29) + Extras (28); EET is bit 22.
    const std::uint32_t base = (1u << 30) | (1u << 29) | (1u << 28);
    const std::uint32_t charge = 50u | (60u << 16);
    {
        AggregateDecoder dec;
        // EET off: the extra word is the baseline (0xABC) and the memory-full flag.
        const auto ev = decode(aggregate(base, {{0xFFFFFFF0u, (1u << 15) | 0xABC, charge}}), DppType::PSD, "V1720", dec);
        check(ev.size() == 1 && ev[0].timestamp == 0xFFFFFFF0u,
              "x720 PSD: without EET the baseline is not read as time bits");
    }
    {
        AggregateDecoder dec;
        const auto ev = decode(aggregate(base | (1u << 22), {{7u, 0x0003u, charge}}), DppType::PSD, "V1720", dec);
        check(ev.size() == 1 && ev[0].timestamp == ((3ull << 32) | 7u),
              "x720 PSD: with EET the extra word is the 15-bit extended time stamp");
    }
    {
        // Dual trace (31) + trace (27), 8 samples (NUM SAMPLES/8 = 1): 4 words
        // whose low half is the baseline (100) and high half the input (200).
        const std::uint32_t fmt = (1u << 31) | (1u << 30) | (1u << 29) | (1u << 27) | 1u;
        const std::uint32_t w = 100u | (200u << 16);
        AggregateDecoder dec;
        std::vector<std::vector<std::int16_t>> waves;
        const auto ev = decode(aggregate(fmt, {{9u, w, w, w, w, charge}}), DppType::PSD, "V1720", dec, &waves);
        check(ev.size() == 1 && waves.size() == 2 && waves[0][0] == 200 && waves[1][0] == 100,
              "x720 PSD dual trace: trace 1 is the input (high half), trace 2 the baseline");
    }
}

void longRecords() {
    // x730 PSD record length 8200 x 8 samples = 65600 samples: past 16 bits.
    DataFrame frame(CAEN_DGTZ_DPPFirmware_PSD, "V1730");
    frame.Build();
    frame.SetDataFormat((1u << 30) | (1u << 29) | (1u << 27) | 8200u);
    check(frame.Layout().numSamples == 65600u, "a record of 65600 samples does not overflow");
    check(frame.Layout().evtSize == 2u + 65600u / 2u, "and its event size is right");
}

void sizes() {
    // x724: the channel aggregate size is [21:0].
    DataFrame frame(CAEN_DGTZ_DPPFirmware_PHA, "V1724");
    frame.Build();
    check(frame.SizeFormat().second == 21, "x724 PHA: aggregate size field is [21:0]");
    DataFrame dt(CAEN_DGTZ_DPPFirmware_PSD, "DT5790");
    dt.Build();
    check(dt.IsSupported(), "the DT5790 decodes as an x720");
}

} // namespace

int main() {
    x730Pha();
    x730PhaTraces();
    x724Pha();
    x730PsdFlagsInMode2();
    x720Psd();
    longRecords();
    sizes();
    if (failures) { std::printf("%d failed\n", failures); return EXIT_FAILURE; }
    std::printf("PASS: the manuals' event formats decode as written.\n");
    return EXIT_SUCCESS;
}
