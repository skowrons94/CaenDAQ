#pragma once
//
// RunFileDecoder — the hits of a written run, offline.
//
// Reads one run's .caendat part files in order (the XDAQ header in the first
// file only, split files start directly with an aggregate) and decodes them
// with the same AggregateDecoder and the same HitTap::fromEvent the online
// path uses. Each board keeps its own clock state, and a board's blocks reach
// the file in the order its reader read them, so the hits come out
// bit-identical to what take() delivered online for the same data — in the
// same per-board order.
//
// What the decoder needs per board is a BoardInfo (board register id, DPP
// firmware, model name, nsPerSample for the tick). The header carries all of
// it except the model name. That is taken from the board's configuration dump
// WebDAQ keeps in the run directory ("<model>_<id>.json") when there is one,
// else inferred from nsPerSample (10 ns: V1724, 4 ns: V1725, 2 ns: V1730). An
// x720 (also 4 ns) with no dump beside the data needs its BoardInfo passed in.
//
#include <cstdint>
#include <string>
#include <vector>

#include "caendaq/AggregateDecoder.hpp"
#include "caendaq/BoardInfo.hpp"
#include "caendaq/DataFileHeader.hpp"
#include "caendaq/HitTap.hpp"

namespace caendaq {

class RunFileDecoder {
public:
    // The board table of a run's first file. Empty when the file has no
    // header (or cannot be read); `hasHeader` tells which.
    static std::vector<XdaqBoardDef> readHeader(const std::string& path, bool* hasHeader = nullptr);
    // A BoardInfo good enough to decode with, from a header entry; with
    // `runDirectory`, the model saved there for that board wins.
    static BoardInfo boardInfoFromDef(const XdaqBoardDef& def, const std::string& runDirectory = "");
    // The model of board `id` from "<model>_<id>.json" in `directory`; empty
    // when there is none or more than one.
    static std::string modelFromRunDirectory(const std::string& directory, std::uint32_t id);

    // boards[i] describes board index i (DAQ add order, as in the header).
    explicit RunFileDecoder(std::vector<BoardInfo> boards);

    // Decode `paths` (one run, in part order) and append every timed hit.
    // False (with `error` set) if a file cannot be read.
    bool decode(const std::vector<std::string>& paths, std::string* error = nullptr);

    const std::vector<Hit>&          hits()   const { return hits_; }
    // Board index (into the BoardInfo list) of each hit; aggregates of a board
    // register id not in the list are skipped (counted in unknownAggregates()).
    const std::vector<std::uint8_t>& boards() const { return board_; }
    // Per board index: events without a time (not in hits(), as online).
    const std::vector<std::uint64_t>& untimed() const { return untimed_; }
    std::uint64_t corruptAggregates() const { return decoder_.corruptCount(); }
    std::uint64_t unknownAggregates() const { return unknown_; }

private:
    // Decode [data, data+n): only whole aggregates; returns the bytes used.
    std::size_t feed(const char* data, std::size_t n, bool last);

    std::vector<BoardInfo>     infos_;
    AggregateDecoder           decoder_;
    std::uint8_t               indexOfReg_[32];
    std::vector<Hit>           hits_;
    std::vector<std::uint8_t>  board_;
    std::vector<std::uint64_t> untimed_;
    std::uint64_t              unknown_ = 0;
};

} // namespace caendaq
