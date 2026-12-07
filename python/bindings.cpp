//
// pybind11 bindings — exposes the CaenDAQ orchestrator as an in-process Python
// instance. Histograms/waveforms come back as numpy arrays; no ROOT, no socket.
//
//   import caendaq
//   daq = caendaq.DAQ("data/run42", run=42, max_file_bytes=1_000_000_000)
//   daq.add_board("V1730A", conn_type=5, config="V1730_PSD.json", decode=True)
//   daq.start()
//   ...
//   e = daq.energy(0, 3)     # numpy uint32 spectrum for board 0, channel 3
//   daq.stop()
//
#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>

#include <chrono>
#include <cstring>

#include "caendaq/AggregateDecoder.hpp"
#include "caendaq/Daq.hpp"
#include "caendaq/RunFileDecoder.hpp"
#include <filesystem>

namespace py = pybind11;
using namespace caendaq;

namespace {

template <typename T>
py::array_t<T> toArray(const std::vector<T>& v) {
    py::array_t<T> a(static_cast<py::ssize_t>(v.size()));
    if (!v.empty()) std::memcpy(a.mutable_data(), v.data(), v.size() * sizeof(T));
    return a;
}

// Start/Stop Mode (0x8100[1:0]) in the same words the manuals and the dashboard use.
std::string startModeName(std::uint32_t mode) {
    switch (mode) {
        case kStartModeSW:        return "SW controlled";
        case kStartModeSInGpi:    return "S-IN/GPI controlled";
        case kStartModeFirstTrig: return "First trigger controlled";
        case kStartModeLVDS:      return "LVDS controlled";
        default:                  return "unknown";
    }
}

// Firmware name as it appears in WebDAQ's board configuration ("DPP-PHA"...).
std::string dppName(DppType t) {
    switch (t) {
        case DppType::Std: return "Standard";
        case DppType::PHA: return "DPP-PHA";
        case DppType::PSD: return "DPP-PSD";
        case DppType::CI:  return "DPP-CI";
        case DppType::ZLE: return "DPP-ZLE";
        case DppType::QDC: return "DPP-QDC";
        case DppType::DAW: return "DPP-DAW";
        default:           return "unknown";
    }
}

// One record of decode_file(): mirrors FILE_HIT_DTYPE (packed).
#pragma pack(push, 1)
struct FileHit {
    std::uint8_t  board;
    std::int64_t  timePs;
    std::uint16_t energy;
    std::uint8_t  channel;
    std::uint8_t  flags;
    std::uint16_t qshort;
};
#pragma pack(pop)
static_assert(sizeof(FileHit) == 15, "FileHit mirrors FILE_HIT_DTYPE");

DppType dppFrom(const py::dict& d, DppType fallback) {
    if (d.contains("dpp_code")) return static_cast<DppType>(d["dpp_code"].cast<std::uint32_t>());
    if (d.contains("dpp_type")) {
        const auto t = d["dpp_type"].cast<std::string>();
        if (t.find("PSD") != std::string::npos) return DppType::PSD;
        if (t.find("PHA") != std::string::npos) return DppType::PHA;
        throw py::value_error("decode_file: unsupported dpp_type '" + t + "'");
    }
    return fallback;
}

py::array decodeFile(py::object pathsObj, py::object boardsObj) {
    std::vector<std::string> paths;
    py::module_ os = py::module_::import("os");
    if (py::isinstance<py::str>(pathsObj) || py::hasattr(pathsObj, "__fspath__")) {
        paths.push_back(os.attr("fspath")(pathsObj).cast<std::string>());
    } else {
        for (auto p : pathsObj) paths.push_back(os.attr("fspath")(p).cast<std::string>());
    }
    if (paths.empty()) throw py::value_error("decode_file: no file given");

    bool hasHeader = false;
    std::vector<BoardInfo> infos;
    {
        py::gil_scoped_release release;
        const std::string runDir = std::filesystem::path(paths.front()).parent_path().string();
        for (const auto& d : RunFileDecoder::readHeader(paths.front(), &hasHeader))
            infos.push_back(RunFileDecoder::boardInfoFromDef(d, runDir));
    }
    if (!boardsObj.is_none()) {
        const auto list = boardsObj.cast<py::list>();
        if (list.size() > infos.size()) infos.resize(list.size());
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i].is_none()) continue;
            const auto d = list[i].cast<py::dict>();
            BoardInfo& bi = infos[i];
            if (d.contains("model_name"))    bi.modelName   = d["model_name"].cast<std::string>();
            if (d.contains("board_reg_id"))  bi.boardRegId  = d["board_reg_id"].cast<std::uint32_t>();
            if (d.contains("ns_per_sample")) bi.nsPerSample = static_cast<std::uint8_t>(d["ns_per_sample"].cast<unsigned>());
            bi.dppType = dppFrom(d, bi.dppType);
        }
    }
    if (infos.empty())
        throw py::value_error("decode_file: " + paths.front() +
                              " has no header; pass boards=[{...}] describing each board");

    RunFileDecoder dec(infos);
    std::string error;
    bool ok = false;
    {
        py::gil_scoped_release release;
        ok = dec.decode(paths, &error);
    }
    if (!ok) throw py::value_error("decode_file: " + error);

    const auto& hits = dec.hits();
    const auto& boards = dec.boards();
    py::module_ m = py::module_::import("caendaq");
    py::array a(py::dtype(m.attr("FILE_HIT_DTYPE")), static_cast<py::ssize_t>(hits.size()));
    auto* out = static_cast<FileHit*>(a.mutable_data());
    for (std::size_t i = 0; i < hits.size(); ++i) {
        FileHit r;
        r.board   = boards[i];
        r.timePs  = hits[i].timePs;
        r.energy  = hits[i].energy;
        r.channel = hits[i].channel;
        r.flags   = hits[i].flags;
        r.qshort  = hits[i].qshort;
        std::memcpy(out + i, &r, sizeof r);
    }
    return a;
}

} // namespace

PYBIND11_MODULE(caendaq, m) {
    m.doc() = "CaenDAQ — portable CAEN digitizer DAQ (acquisition, .caendat writing, online decode)";

    // Provenance, recorded in the run metadata alongside the board info.
#ifdef CAENDAQ_VERSION
    m.attr("__version__") = CAENDAQ_VERSION;
#else
    m.attr("__version__") = "unknown";
#endif
    // Whether this build can talk to real hardware (vs mock-only).
#ifdef CAENDAQ_WITH_CAEN
    m.attr("HAS_CAEN") = true;
#else
    m.attr("HAS_CAEN") = false;
#endif

    // The spectra take pileup= / saturated= (since 1.3.0): a caller can tell
    // without parsing the version.
    m.attr("HISTOGRAM_CLASSES") = true;
    // 2D PSD histogram geometry (x = qlong over [0, QLONG_MAX), y = PSD ratio [0,1]).
    m.attr("PSD_XBINS") = static_cast<int>(HistogramStore::kPsdXBins);
    m.attr("PSD_YBINS") = static_cast<int>(HistogramStore::kPsdYBins);
    m.attr("QLONG_MAX") = static_cast<int>(HistogramStore::kQLongMax);
    // Time-between-hits histogram: INTERVAL_BINS log bins from 1 ns, so bin i
    // starts at 10**(i / INTERVAL_BINS_PER_DECADE) ns.
    m.attr("INTERVAL_BINS") = static_cast<int>(HistogramStore::kIntervalBins);
    m.attr("INTERVAL_BINS_PER_DECADE") = static_cast<int>(HistogramStore::kIntervalBinsPerDecade);
    // numpy dtype of the records take_hits() returns (mirrors caendaq::Hit).
    {
        py::list fields;
        fields.append(py::make_tuple("time_ps", "<i8"));
        fields.append(py::make_tuple("energy", "<u2"));
        fields.append(py::make_tuple("channel", "u1"));
        fields.append(py::make_tuple("flags", "u1"));
        fields.append(py::make_tuple("qshort", "<u2"));
        fields.append(py::make_tuple("reserved", "<u2"));
        m.attr("HIT_DTYPE") = py::module_::import("numpy").attr("dtype")(fields);
    }
    // numpy dtype of the records decode_file() returns: a hit plus the index
    // of its board (DAQ add order, as in the file header). Packed, 15 bytes.
    {
        py::list fields;
        fields.append(py::make_tuple("board", "u1"));
        fields.append(py::make_tuple("time_ps", "<i8"));
        fields.append(py::make_tuple("energy", "<u2"));
        fields.append(py::make_tuple("channel", "u1"));
        fields.append(py::make_tuple("flags", "u1"));
        fields.append(py::make_tuple("qshort", "<u2"));
        m.attr("FILE_HIT_DTYPE") = py::module_::import("numpy").attr("dtype")(fields);
    }

    m.def("decode_file", &decodeFile, py::arg("paths"), py::arg("boards") = py::none(),
          "Decode one run's .caendat part files (a path or a list, in part order) "
          "into a FILE_HIT_DTYPE array of every timed hit, with the decoder the "
          "online path uses: for the same data the records equal what "
          "take_hits() delivered, board by board and in the same order.\n\n"
          "The board table comes from the first file's header, the model from "
          "ns per sample (10: V1724, 4: V1725, 2: V1730). `boards` overrides it: "
          "a list with one dict per board index (or None), keys as in "
          "DAQ.board_info(): model_name, dpp_code or dpp_type, board_reg_id, "
          "ns_per_sample. Needed for a V1720, or for a file without a header.");

    m.def("board_fail_meaning", []() {
        return std::string(
            "A board-FAIL aggregate means the digitizer set the FAIL bit (bit 26) "
            "in a board-aggregate header: it could not sustain the readout for that "
            "block — typically an internal/memory (buffer-full) error or a lost link. "
            "The affected board's data from that point may be incomplete; the run "
            "should be checked and usually restarted. Count resets at the start of "
            "each run.");
    }, "Human-readable meaning of the board-failure counter.");

    py::class_<Daq>(m, "DAQ")
        .def(py::init([](const std::string& output_dir, std::uint32_t run,
                         std::uint64_t max_file_bytes, bool write_header,
                         const std::string& graphite_host, int graphite_port,
                         const std::string& graphite_prefix,
                         int stats_interval_ms, int stats_first_interval_ms) {
                 Daq::Options o;
                 o.maxFileBytes    = max_file_bytes;
                 o.writeHeader     = write_header;
                 o.graphiteHost    = graphite_host;
                 o.graphitePort    = graphite_port;
                 if (!graphite_prefix.empty()) o.graphitePrefix = graphite_prefix;
                 o.statsIntervalMs      = stats_interval_ms;
                 o.statsFirstIntervalMs = stats_first_interval_ms;
                 return std::make_unique<Daq>(output_dir, run, o);
             }),
             py::arg("output_dir"), py::arg("run") = 0,
             py::arg("max_file_bytes") = 0, py::arg("write_header") = true,
             py::arg("graphite_host") = "", py::arg("graphite_port") = 2003,
             py::arg("graphite_prefix") = "ancillary.rates",
             py::arg("stats_interval_ms") = 1000,
             py::arg("stats_first_interval_ms") = 2000,
             "Create a DAQ writing .caendat files into output_dir for run `run`. "
             "Set graphite_host to also push rates to a Carbon server, under "
             "graphite_prefix — one subtree per experiment, e.g. "
             "'ancillary.rates.12c12c'. Boards appear below it as bo_<VME board "
             "id>, so the prefix never has to name a board.\n\n"
             "Synchronisation is NOT configured here: it comes from each board's "
             "own Acquisition Control register (0x8100). A board whose start mode "
             "is not 'SW controlled' is armed instead of started, and once every "
             "board is armed the master (board register id 0) fires a software "
             "trigger that propagates down the TRG-OUT -> TRG-IN chain.")

        .def("add_board",
             [](Daq& d, const std::string& name, int conn_type, int link, int node,
                std::uint32_t base, const std::string& config, bool mock, bool decode,
                bool write, std::uint32_t mock_rate, bool mock_waveforms,
                std::uint32_t mock_fail_every, const std::string& mock_dpp,
                std::uint32_t mock_start_mode, bool mock_dual_trace) {
                 BoardSpec s;
                 s.params.name       = name;
                 s.params.connType   = conn_type;
                 s.params.linkNum    = link;
                 s.params.node       = node;
                 s.params.vmeBase    = base;
                 s.params.configPath = config;
                 s.mock     = mock;
                 s.decode   = decode;
                 s.write    = write;
                 s.mockRate = mock_rate;
                 s.mockWaveforms = mock_waveforms;
                 s.mockFailEvery = mock_fail_every;
                 // Mock firmware to emulate (PHA fills energy, PSD fills q).
                 // Accept the WebDAQ "DPP-PHA"/"DPP-PSD" spelling and bare names.
                 s.mockDpp = (mock_dpp == "DPP-PHA" || mock_dpp == "PHA" || mock_dpp == "pha")
                                 ? DppType::PHA : DppType::PSD;
                 s.mockStartMode = mock_start_mode;
                 s.mockDualTrace = mock_dual_trace;
                 return d.addBoard(s);
             },
             py::arg("name"), py::arg("conn_type") = 0, py::arg("link") = 0,
             py::arg("node") = 0, py::arg("base") = 0, py::arg("config") = "",
             py::arg("mock") = false, py::arg("decode") = true, py::arg("write") = true,
             py::arg("mock_rate") = 200, py::arg("mock_waveforms") = false,
             py::arg("mock_fail_every") = 0, py::arg("mock_dpp") = "DPP-PSD",
             py::arg("mock_start_mode") = 0, py::arg("mock_dual_trace") = false,
             "Add a board (conn_type: 0=USB, 1=Optical, 5=A4818; write=False for "
             "decode-only; mock_dpp 'DPP-PHA'/'DPP-PSD' picks the mock firmware; "
             "mock_start_mode mirrors the board's 0x8100[1:0] so a mock run "
             "reproduces the configured chain). Returns its index.")

        // Lifecycle — release the GIL, these block on I/O / thread joins.
        .def("prepare", &Daq::prepare, py::call_guard<py::gil_scoped_release>())
        .def("start",   &Daq::start,   py::call_guard<py::gil_scoped_release>())
        .def("stop",    &Daq::stop,    py::call_guard<py::gil_scoped_release>())
        .def("writer_failed", &Daq::writerFailed,
             "True when the data file could not be written (full disk, size limit, I/O "
             "error): the writer and every board's reader stopped, the run takes no more data.")
        .def("writer_failed_at_ms", &Daq::writerFailedAtMs,
             "When the data file could not be written, in ms since the epoch (0 = it did not).")

        .def("set_graphite", &Daq::setGraphite, py::arg("host"), py::arg("port") = 2003,
             py::arg("prefix") = "",
             "Change the Graphite/Carbon target of the running stats collector "
             "(empty host disables it) and, optionally, the metric prefix — the "
             "experiment's subtree, e.g. 'ancillary.rates.12c12c'. An empty prefix "
             "leaves the current one alone.")

        .def("set_stats_interval", &Daq::setStatsInterval, py::arg("ms"),
             "Change the statistics sampling period (ms) while a run is live.\n\n"
             "This is one knob for three things, because one tick does all of "
             "them: how often rates are evaluated, the window they are averaged "
             "over, and how often they are pushed to Graphite. Shortening it "
             "takes effect immediately — the tick in flight is cut short — so the "
             "rate page speeds up straight away. Clamped to [100 ms, 600000 ms].")
        .def("stats_interval", &Daq::statsIntervalMs,
             "Current statistics sampling period in ms.")

        .def("write_register", &Daq::writeRegister,
             py::arg("board"), py::arg("address"), py::arg("value"),
             py::call_guard<py::gil_scoped_release>(),
             "Write a register on an open board, including during a run — this is "
             "what online tuning uses to move a threshold and see the effect "
             "immediately. The access is serialised against the board's reader "
             "thread. Returns False if the board is out of range, not open, or the "
             "write failed.\n\n"
             "CaenDAQ does not decide which registers may be changed while data is "
             "being taken; the caller owns that policy.")
        .def("read_register",
             [](Daq& d, int board, std::uint32_t address) -> py::object {
                 std::uint32_t value = 0;
                 bool ok = false;
                 {
                     py::gil_scoped_release release;
                     ok = d.readRegister(board, address, &value);
                 }
                 if (!ok) return py::none();
                 return py::int_(value);
             },
             py::arg("board"), py::arg("address"),
             "Read a register back from an open board, or None if it could not be "
             "read. Use it after write_register to confirm what the board took.")

        .def_property_readonly("n_boards", &Daq::boardCount)
        .def_property_readonly("running",  &Daq::running)
        .def("board_name", &Daq::boardName, py::arg("board"))

        // Everything the CAEN API knows about a board, plus the acquisition
        // registers read back after configuration. Meant to be stored verbatim
        // in the run metadata so a run is reproducible from the record alone.
        .def("board_info", [](const Daq& d, int board) {
            const BoardInfo bi = d.boardInfo(board);
            py::dict o;
            o["model_name"]     = bi.modelName;
            o["model"]          = bi.model;
            o["family_code"]    = bi.familyCode;
            o["form_factor"]    = bi.formFactor;
            o["channels"]       = bi.channels;
            o["adc_bits"]       = bi.adcNBits;
            o["serial_number"]  = bi.serialNumber;
            o["pcb_revision"]   = bi.pcbRevision;
            o["board_reg_id"]   = bi.boardRegId;
            o["dpp_type"]       = dppName(bi.dppType);
            o["dpp_code"]       = static_cast<std::uint32_t>(bi.dppType);
            o["ns_per_sample"]  = bi.nsPerSample;
            o["ns_per_timetag"] = bi.nsPerTimetag;
            o["roc_firmware"]   = bi.rocFirmware;
            o["amc_firmware"]   = bi.amcFirmware;
            o["license"]        = bi.license;
            o["channel_enable_mask"]   = bi.channelEnableMask;
            o["acquisition_control"]   = bi.acquisitionControl;
            o["board_configuration"]   = bi.boardConfiguration;
            o["front_panel_io_control"] = bi.frontPanelIOControl;
            o["global_trigger_mask"]   = bi.globalTriggerMask;
            o["trg_out_enable_mask"]   = bi.trgOutEnableMask;
            o["run_delay"]             = bi.runDelay;
            // Start/Stop Mode (0x8100[1:0]) — what decides whether this board is
            // armed for a synchronised start or started by software.
            o["start_mode"]            = bi.acquisitionControl & 0x3u;
            o["start_mode_name"]       = startModeName(bi.acquisitionControl & 0x3u);
            o["sync_role"]             = std::string(toString(bi.syncRole));
            // Period of the time-stamp counter, what timestamps are counted in.
            o["ps_per_tick"]    = AggregateDecoder::timeStampPs(bi);
            o["conn_type"]      = bi.connType;
            o["link_num"]       = bi.linkNum;
            o["node"]           = bi.node;
            o["vme_base"]       = bi.vmeBase;
            return o;
        }, py::arg("board"),
           "Full board identity, firmware and acquisition registers as read back "
           "from the hardware. Valid after prepare()/start().")

        // Spectra / waveform snapshots as numpy arrays.
        // pileup / saturated: count events with that flag (an event with both
        // only when both are). The spectra are kept apart by event class from
        // the first event, so the choice applies to the whole run so far.
        .def("energy",  [](Daq& d, int b, int ch, bool pu, bool sa) {
                 return toArray(d.histograms(b).energy(b, ch, pu, sa)); },
             py::arg("board"), py::arg("channel"), py::arg("pileup") = true,
             py::arg("saturated") = true, "Energy spectrum (DPP-PHA), uint32 bins.")
        .def("qshort",  [](Daq& d, int b, int ch, bool pu, bool sa) {
                 return toArray(d.histograms(b).qshort(b, ch, pu, sa)); },
             py::arg("board"), py::arg("channel"), py::arg("pileup") = true,
             py::arg("saturated") = true, "Short-gate charge spectrum (DPP-PSD).")
        .def("qlong",   [](Daq& d, int b, int ch, bool pu, bool sa) {
                 return toArray(d.histograms(b).qlong(b, ch, pu, sa)); },
             py::arg("board"), py::arg("channel"), py::arg("pileup") = true,
             py::arg("saturated") = true, "Long-gate charge spectrum (DPP-PSD).")
        .def("psd", [](Daq& d, int b, int ch, bool pu, bool sa) {
                 auto flat = d.histograms(b).psd(b, ch, pu, sa);
                 const auto nx = static_cast<py::ssize_t>(HistogramStore::kPsdXBins);
                 const auto ny = static_cast<py::ssize_t>(HistogramStore::kPsdYBins);
                 if (flat.empty()) return py::array_t<std::uint32_t>(std::vector<py::ssize_t>{0, 0});
                 py::array_t<std::uint32_t> a(std::vector<py::ssize_t>{nx, ny});
                 std::memcpy(a.mutable_data(), flat.data(), flat.size() * sizeof(std::uint32_t));
                 return a;
             }, py::arg("board"), py::arg("channel"), py::arg("pileup") = true,
             py::arg("saturated") = true,
             "2D DPP-PSD histogram (uint32, shape [PSD_XBINS, PSD_YBINS]); empty until a PSD event.")
        .def("interval", [](Daq& d, int b, int ch) { return toArray(d.histograms(b).interval(b, ch)); },
             py::arg("board"), py::arg("channel"),
             "Time between consecutive hits of a channel: INTERVAL_BINS log bins "
             "from 1 ns to 10 s (uint32). Empty until two timed hits are seen.")

        // ── Hits for online coincidences ───────────────────────────────────
        .def("enable_hits",
             [](Daq& d, int b, bool on, std::size_t capacity, bool lossless, double stallTimeoutS) {
                 HitTap& t = d.hits(b);
                 py::gil_scoped_release release;
                 if (capacity) t.setCapacity(capacity);
                 t.setStallTimeout(std::chrono::milliseconds(
                     static_cast<long long>(stallTimeoutS * 1000.0)));
                 t.setLossless(lossless);
                 t.setEnabled(on);
             },
             py::arg("board"), py::arg("on") = true, py::arg("capacity") = 0,
             py::arg("lossless") = false, py::arg("stall_timeout_s") = 30.0,
             "Start (or stop) keeping this board's hits for take_hits(). At most "
             "`capacity` hits are held between takes (0 keeps the default, about "
             "a million = 16 MB).\n\n"
             "Best effort (lossless=False): beyond the capacity new hits are "
             "dropped and counted (hits_dropped), and the decoder drops raw blocks "
             "while behind (decode_dropped); the raw file has them.\n\n"
             "lossless=True, for runs where the hits are the only record: when "
             "full, the decoder waits for take_hits() and holds the board's reader "
             "(dead time at the board, decode_holds), nothing is dropped. A wait "
             "longer than stall_timeout_s gives up: hits that do not fit are "
             "dropped and counted by hits_stalled, without further waiting, until "
             "the next take_hits(). stop() never waits for a consumer: from the "
             "stop on the hits are kept past the capacity, to be taken after it.")
        .def("take_hits",
             [](Daq& d, int b) {
                 std::vector<Hit> v;
                 {
                     py::gil_scoped_release release;
                     v = d.hits(b).take();
                 }
                 py::module_ m = py::module_::import("caendaq");
                 py::array a(py::dtype(m.attr("HIT_DTYPE")), static_cast<py::ssize_t>(v.size()));
                 if (!v.empty()) std::memcpy(a.mutable_data(), v.data(), v.size() * sizeof(Hit));
                 return a;
             },
             py::arg("board"),
             "Every hit of the board since the last call, as a HIT_DTYPE array in "
             "decode order (time-ordered per channel, not across channels).")
        .def("hits_dropped", [](Daq& d, int b) { return d.hits(b).dropped(); }, py::arg("board"),
             "Hits not kept because take_hits() was not called often enough (best effort).")
        .def("hits_stalled", [](Daq& d, int b) { return d.hits(b).stalledDropped(); }, py::arg("board"),
             "Lossless mode: hits dropped because take_hits() was not called within "
             "stall_timeout_s (the consumer stalled or died).")
        .def("hits_untimed", [](Daq& d, int b) { return d.hits(b).untimed(); }, py::arg("board"),
             "Hits not kept because they have no time stamp, or the board's clock "
             "is unknown.")
        .def("hits_waits", [](Daq& d, int b) { return d.hits(b).waits(); }, py::arg("board"),
             "Lossless mode: times the decoder waited for take_hits() to make room "
             "(the consumer held the readout). Dead time, not lost data.")
        .def("decode_holds", &Daq::decodeHolds, py::arg("board"),
             "Lossless mode: times the board's reader was held because the decoder "
             "was behind. Each is dead time at the board, not lost data.")
        .def("decode_dropped", &Daq::decodeDropped, py::arg("board"),
             "Raw blocks the online decoder skipped while behind: missing from the "
             "spectra and hits, present in the file.")

        .def("incomplete_events", &Daq::incompleteEvents, py::arg("board"),
             "Events the board sent without a time stamp or an energy/charge word: "
             "Board Configuration (0x8000) has time stamp or energy recording "
             "(bits 18/19, which the manual says must be 1) switched off. Their "
             "energy and time are 0, not decoded from other words.")
        .def("waveform",[](Daq& d, int b, int ch) { return toArray(d.histograms(b).waveform(b, ch)); },
             py::arg("board"), py::arg("channel"), "Latest waveform (int16 samples).")
        .def("waveform2",[](Daq& d, int b, int ch) { return toArray(d.histograms(b).waveform2(b, ch)); },
             py::arg("board"), py::arg("channel"),
             "Trace 2 of the latest event with a trace (empty unless the board records dual trace).")
        .def("digital_probe",[](Daq& d, int b, int ch, int which) { return toArray(d.histograms(b).digitalProbe(b, ch, which)); },
             py::arg("board"), py::arg("channel"), py::arg("which"),
             "Digital probe 1 or 2 of the latest event with a trace: 0/1 per sample of the trace.")
        .def("waveform_of",
             [](Daq& d, int b, int ch, const std::string& kind) {
                 using K = HistogramStore::WaveKind;
                 K k = kind == "good" ? K::Good : kind == "pileup" ? K::Pileup
                     : kind == "saturated" ? K::Saturated : K::Any;
                 return toArray(d.histograms(b).waveform(b, ch, k));
             },
             py::arg("board"), py::arg("channel"), py::arg("kind"),
             "Latest waveform of one kind of event: 'any', 'good' (no pile-up, not "
             "saturated), 'pileup' or 'saturated'. Empty until such an event arrives.")
        .def("channel_events",
             [](Daq& d, int b, int ch) { return d.histograms(b).events(b, ch); },
             py::arg("board"), py::arg("channel"), "Number of events seen on (board, channel).")
        .def("active_channels",
             [](Daq& d, int b) { return d.histograms(b).channels(); }, py::arg("board"),
             "List of (board, channel) pairs that have received events.")

        // Live counters.
        .def("buffers_read",   &Daq::buffersRead,   py::arg("board"))
        .def("bytes_read",     &Daq::bytesRead,     py::arg("board"))
        .def("bytes_written",  &Daq::bytesWritten,  py::arg("board"))
        .def("blocks_dropped", &Daq::blocksDropped, py::arg("board"))
        .def("comm_errors",    &Daq::commErrors,    py::arg("board"))
        .def("events_decoded", &Daq::eventsDecoded, py::arg("board"))
        .def("board_failures", &Daq::boardFailures, py::arg("board"),
             "Cumulative board-FAIL aggregates this run (0 = healthy). Resets each run.")

        // Latest per-board/per-channel rates (events/pileup/lost/satu per second
        // + file write rate). Returns a list of dicts, one per board.
        .def("stats", [](const Daq& d) {
            py::list boards;
            for (const auto& b : d.stats()) {
                py::dict bd;
                bd["name"] = b.name;
                bd["board_id"] = b.boardRegId;   // VME board id — the 'bo_' in metric paths
                bd["write_rate"] = b.writeRate;
                bd["board_failures"] = b.boardFail;   // cumulative this run
                bd["failed"] = (b.boardFail > 0);
                py::list chans;
                for (const auto& c : b.channels) {
                    py::dict cd;
                    cd["board"]  = c.board;
                    cd["channel"] = c.ch;
                    cd["event_rate"]  = c.events;
                    cd["pileup_rate"] = c.pileup;
                    cd["lost_rate"]   = c.lost;
                    cd["satu_rate"]   = c.satu;
                    chans.append(cd);
                }
                bd["channels"] = chans;
                boards.append(bd);
            }
            return boards;
        }, "Latest per-board/per-channel rates as a list of dicts.");
}
