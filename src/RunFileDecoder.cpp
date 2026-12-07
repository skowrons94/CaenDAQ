#include "caendaq/RunFileDecoder.hpp"

#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace caendaq {

namespace {
constexpr std::uint32_t kAggHeaderWords = 4;
constexpr std::uint8_t  kNoBoard        = 0xFF;
constexpr std::size_t   kChunkBytes     = 8u << 20;

std::uint32_t word(const char* p) {
    std::uint32_t w;
    std::memcpy(&w, p, sizeof w);
    return w;
}
} // namespace

std::vector<XdaqBoardDef> RunFileDecoder::readHeader(const std::string& path, bool* hasHeader) {
    if (hasHeader) *hasHeader = false;
    std::vector<XdaqBoardDef> defs;
    std::ifstream f(path, std::ios::binary);
    std::uint32_t head[6] = {0};
    if (!f.read(reinterpret_cast<char*>(head), sizeof head)) return defs;
    if (head[1] != kXdaqKeyFrame || (head[0] >> 28) == 0xA) return defs;
    if (hasHeader) *hasHeader = true;
    const std::uint32_t nb = head[2];
    for (std::uint32_t i = 0; i < nb && i < 32; ++i) {
        std::uint32_t w = 0;
        if (!f.read(reinterpret_cast<char*>(&w), sizeof w)) break;
        XdaqBoardDef d;
        d.nsPerSample  = static_cast<std::uint8_t>(w & 0x3Fu);
        d.nsPerTimetag = static_cast<std::uint8_t>((w >> 6) & 0x3Fu);
        d.dppVersion   = static_cast<std::uint8_t>((w >> 12) & 0x0Fu);
        d.channels     = static_cast<std::uint8_t>((w >> 16) & 0xFFu);
        d.boardRegId   = static_cast<std::uint8_t>((w >> 24) & 0xFFu);
        defs.push_back(d);
    }
    return defs;
}

std::string RunFileDecoder::modelFromRunDirectory(const std::string& directory, std::uint32_t id) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (directory.empty() || !fs::is_directory(directory, ec)) return "";
    const std::string suffix = "_" + std::to_string(id) + ".json";
    std::string found;
    int matches = 0;
    for (const auto& entry : fs::directory_iterator(directory, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() <= suffix.size() ||
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        const std::string model = name.substr(0, name.size() - suffix.size());
        bool fourDigits = false;   // a CAEN model: V1725S, DT5730SB, VX1724, N6725
        for (std::size_t i = 0; i + 4 <= model.size(); ++i)
            if (std::isdigit(static_cast<unsigned char>(model[i])) && std::isdigit(static_cast<unsigned char>(model[i + 1])) &&
                std::isdigit(static_cast<unsigned char>(model[i + 2])) && std::isdigit(static_cast<unsigned char>(model[i + 3])))
                fourDigits = true;
        if (!fourDigits) continue;
        found = model;
        ++matches;
    }
    return matches == 1 ? found : "";
}

BoardInfo RunFileDecoder::boardInfoFromDef(const XdaqBoardDef& def, const std::string& runDirectory) {
    BoardInfo bi;
    bi.boardRegId   = def.boardRegId;
    bi.dppType      = def.dppVersion == 1 ? DppType::PSD : DppType::PHA;
    bi.nsPerSample  = def.nsPerSample;
    bi.nsPerTimetag = def.nsPerTimetag;
    bi.channels     = def.channels;
    switch (def.nsPerSample) {
        case 10: bi.modelName = "V1724"; bi.model = 724; break;
        case 4:  bi.modelName = "V1725"; bi.model = 725; break;   // a V1720 must be passed in
        case 2:  bi.modelName = "V1730"; bi.model = 730; break;
        default: break;
    }
    // The header cannot tell an x720 from a V1725 (both 4 ns): the model saved
    // with the run decides when it is there.
    const std::string saved = modelFromRunDirectory(runDirectory, def.boardRegId);
    if (!saved.empty()) {
        bi.modelName = saved;
        for (unsigned m : {720u, 724u, 725u, 730u, 781u, 782u})
            if (saved.find(std::to_string(m)) != std::string::npos) bi.model = m;
    }
    return bi;
}

RunFileDecoder::RunFileDecoder(std::vector<BoardInfo> boards) : infos_(std::move(boards)) {
    std::memset(indexOfReg_, kNoBoard, sizeof indexOfReg_);
    untimed_.assign(infos_.size(), 0);
    for (std::size_t i = 0; i < infos_.size() && i < kNoBoard; ++i) {
        const std::uint32_t reg = infos_[i].boardRegId & 0x1Fu;   // 5 bits in an aggregate
        if (indexOfReg_[reg] != kNoBoard) continue;              // first one wins
        indexOfReg_[reg] = static_cast<std::uint8_t>(i);
        decoder_.registerBoard(infos_[i]);
    }
}

std::size_t RunFileDecoder::feed(const char* data, std::size_t n, bool last) {
    // Walk the aggregates as AggregateDecoder::decode does, to find where the
    // last whole one ends: an aggregate cut by the chunk boundary waits for
    // the next chunk, as it never straddles two blocks online.
    const std::size_t nwords = n / 4;
    std::size_t off = 0;
    while (off + kAggHeaderWords <= nwords) {
        const std::uint32_t w0 = word(data + 4 * off);
        if ((w0 >> 28) != 0xA) { ++off; continue; }
        const std::uint32_t len = w0 & 0x0FFFFFFFu;
        if (len < kAggHeaderWords) { ++off; continue; }
        if (off + len > nwords) break;
        const std::uint32_t reg = (word(data + 4 * (off + 1)) & 0xF8000000u) >> 27;
        if (indexOfReg_[reg] == kNoBoard) ++unknown_;
        off += len;
    }
    const std::size_t used = last ? n : 4 * off;
    decoder_.decode(data, used, [this](const DecodedEvent& e) {
        const std::uint8_t idx = indexOfReg_[e.board & 0x1Fu];
        if (idx == kNoBoard) return;
        if (e.timed) {
            hits_.push_back(HitTap::fromEvent(e));
            board_.push_back(idx);
        } else {
            ++untimed_[idx];
        }
    });
    return used;
}

bool RunFileDecoder::decode(const std::vector<std::string>& paths, std::string* error) {
    std::vector<char> buf;
    std::size_t have = 0;   // bytes in buf not yet decoded
    for (std::size_t p = 0; p < paths.size(); ++p) {
        std::ifstream f(paths[p], std::ios::binary);
        if (!f) {
            if (error) *error = "cannot open " + paths[p];
            return false;
        }
        if (p == 0) {
            bool hasHeader = false;
            readHeader(paths[p], &hasHeader);
            if (hasHeader) {
                std::uint32_t hSize = 0;
                f.read(reinterpret_cast<char*>(&hSize), sizeof hSize);
                f.seekg(static_cast<std::streamoff>(hSize) * 4, std::ios::beg);
            }
        }
        for (;;) {
            if (buf.size() < have + kChunkBytes) buf.resize(have + kChunkBytes);
            f.read(buf.data() + have, static_cast<std::streamsize>(kChunkBytes));
            const std::size_t got = static_cast<std::size_t>(f.gcount());
            if (got == 0) break;
            have += got;
            const std::size_t used = feed(buf.data(), have, false);
            if (used) {
                std::memmove(buf.data(), buf.data() + used, have - used);
                have -= used;
            }
        }
        if (f.bad()) {
            if (error) *error = "read error in " + paths[p];
            return false;
        }
    }
    if (have) feed(buf.data(), have, true);
    return true;
}

} // namespace caendaq
