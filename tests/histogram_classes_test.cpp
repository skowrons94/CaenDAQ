// The spectra are kept apart by event class (clean, pile-up, saturated, both),
// and a read sums the classes asked for: leaving pile-up or saturated events
// out applies to everything already counted, and the default read is the
// spectrum of every event, as before the split.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "caendaq/HistogramStore.hpp"

using namespace caendaq;

// Not assert(): the default build is Release, where NDEBUG would make every
// check here a no-op and the test pass whatever the store does.
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,      \
                         __LINE__, #cond);                                   \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

namespace {

std::uint64_t total(const std::vector<std::uint32_t>& v) {
    std::uint64_t n = 0;
    for (auto c : v) n += c;
    return n;
}

DecodedEvent event(std::uint16_t energy, std::uint16_t qs, std::uint16_t ql, bool pu, bool sa) {
    DecodedEvent e;
    e.channel = 2;
    e.energy = energy;
    e.qshort = qs;
    e.qlong = ql;
    e.pileup = pu;
    e.satu = sa;
    return e;
}

} // namespace

int main() {
    // 1. PHA: 5 clean at 100, 3 pile-up at 200, 2 saturated at 300, 1 both at 400.
    {
        HistogramStore h;
        for (int i = 0; i < 5; ++i) h.fill(event(100, 0, 0, false, false));
        for (int i = 0; i < 3; ++i) h.fill(event(200, 0, 0, true, false));
        for (int i = 0; i < 2; ++i) h.fill(event(300, 0, 0, false, true));
        h.fill(event(400, 0, 0, true, true));

        const auto all = h.energy(0, 2);
        CHECK(all.size() == HistogramStore::kEnergyBins);
        CHECK(all[100] == 5 && all[200] == 3 && all[300] == 2 && all[400] == 1);
        CHECK(total(all) == 11);
        CHECK(total(h.energy(0, 2, true, true)) == 11);

        const auto noPileup = h.energy(0, 2, false, true);
        CHECK(noPileup[100] == 5 && noPileup[200] == 0 && noPileup[300] == 2 && noPileup[400] == 0);
        CHECK(total(noPileup) == 7);

        const auto noSatu = h.energy(0, 2, true, false);
        CHECK(noSatu[100] == 5 && noSatu[200] == 3 && noSatu[300] == 0 && noSatu[400] == 0);
        CHECK(total(noSatu) == 8);

        const auto clean = h.energy(0, 2, false, false);
        CHECK(clean.size() == HistogramStore::kEnergyBins);
        CHECK(clean[100] == 5 && total(clean) == 5);

        // No charge events: those spectra stay empty, whatever is asked.
        CHECK(h.qlong(0, 2).empty() && h.psd(0, 2, false, false).empty());
        // The counters are not affected by the split.
        const auto c = h.counts(0, 2);
        CHECK(c.events == 11 && c.pileup == 4 && c.satu == 3);
        printf("energy: all=%llu no-pileup=%llu no-saturated=%llu clean=%llu\n",
               (unsigned long long)total(all), (unsigned long long)total(noPileup),
               (unsigned long long)total(noSatu), (unsigned long long)total(clean));
    }
    // 2. Only pile-up events so far: the clean read is a full-length array of
    //    zeros (the channel has data, none of it asked for), an unseen channel
    //    is still empty.
    {
        HistogramStore h;
        h.fill(event(50, 0, 0, true, false));
        const auto clean = h.energy(0, 2, false, true);
        CHECK(clean.size() == HistogramStore::kEnergyBins && total(clean) == 0);
        CHECK(h.energy(0, 3, false, false).empty());
    }
    // 3. PSD: qshort, qlong and the 2D map follow the same split.
    {
        HistogramStore h;
        h.fill(event(0, 100, 1000, false, false));
        h.fill(event(0, 100, 1000, false, false));
        h.fill(event(0, 500, 2000, true, false));
        h.fill(event(0, 900, 65535, false, true));
        CHECK(h.qlong(0, 2)[1000] == 2 && h.qlong(0, 2)[2000] == 1 && h.qlong(0, 2)[65535] == 1);
        CHECK(total(h.qlong(0, 2)) == 4 && total(h.qshort(0, 2)) == 4 && total(h.psd(0, 2)) == 4);
        CHECK(total(h.qlong(0, 2, false, true)) == 3 && h.qlong(0, 2, false, true)[2000] == 0);
        CHECK(total(h.qshort(0, 2, true, false)) == 3 && h.qshort(0, 2, true, false)[900] == 0);
        const auto psdClean = h.psd(0, 2, false, false);
        CHECK(psdClean.size() == HistogramStore::kPsdXBins * HistogramStore::kPsdYBins);
        CHECK(total(psdClean) == 2);
        CHECK(total(h.psd(0, 2, true, false)) == 3);
        // A charge event has no energy: no energy spectrum appears.
        CHECK(h.energy(0, 2).empty());
        printf("psd: all=%llu clean=%llu\n", (unsigned long long)total(h.psd(0, 2)),
               (unsigned long long)total(psdClean));
    }
    // 3b. A V1725 DPP-PHA event that saturated the input comes with energy 0
    //     (the manual says full scale): it is counted in bin 0, so clipping
    //     shows in the spectrum, and leaving saturated events out removes it.
    {
        HistogramStore h;
        h.fill(event(0, 0, 0, false, true));
        h.fill(event(0, 0, 0, false, true));
        h.fill(event(700, 0, 0, false, false));
        CHECK(h.energy(0, 2)[0] == 2 && total(h.energy(0, 2)) == 3);
        CHECK(h.energy(0, 2, true, false)[0] == 0 && total(h.energy(0, 2, true, false)) == 1);
    }
    // 4. reset() clears every class.
    {
        HistogramStore h;
        h.fill(event(10, 0, 0, false, false));
        h.fill(event(20, 0, 0, true, true));
        h.fill(event(0, 10, 100, true, false));
        h.reset();
        CHECK(h.energy(0, 2).empty() && h.energy(0, 2, false, false).empty());
        CHECK(h.qlong(0, 2).empty() && h.psd(0, 2).empty());
        CHECK(h.channels().empty());
        h.fill(event(30, 0, 0, true, false));
        CHECK(total(h.energy(0, 2)) == 1 && h.energy(0, 2)[20] == 0);
    }
    printf("histogram_classes_test: OK\n");
    return 0;
}
