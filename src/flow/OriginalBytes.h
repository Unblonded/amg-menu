#pragma once
#include "util/SafeFile.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

// The 0x1D0 bytes a cluster had before this app changed anything, kept in their
// own 9-byte file per SW so there's always a way back. Created once and never
// replaced: a later state must not pass for the original.
namespace original {

using Bytes = std::array<uint8_t, 9>;

inline std::string pathFor(const std::string& dir, const std::string& sw) {
    return dir + "/ic204_0x1D0_original_" + sw + ".bin";
}

inline std::optional<Bytes> readFile(const std::string& path) {
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) != 9 || ec) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    std::vector<char> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (buf.size() != 9) return std::nullopt;
    Bytes out{};
    for (int i = 0; i < 9; ++i) out[i] = static_cast<uint8_t>(buf[i]);
    return out;
}

// The earliest 0x1D0 backup on disk for this SW. Earlier than now means closer to
// the original, if the cluster was changed before this file existed.
inline std::optional<Bytes> oldestBackup(const std::string& dir, const std::string& sw) {
    std::string best, bestStamp;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        std::string name = e.path().filename().string();
        for (const char* kind : {"before", "saved"}) {
            std::string prefix = std::string("ic204_0x1D0_") + kind + "_" + sw + "_";
            if (name.rfind(prefix, 0) != 0 || name.size() < 4 ||
                name.compare(name.size() - 4, 4, ".bin") != 0)
                continue;
            std::string stamp = name.substr(prefix.size());
            if (best.empty() || stamp < bestStamp) { best = e.path().string(); bestStamp = stamp; }
        }
    }
    return best.empty() ? std::nullopt : readFile(best);
}

// The original bytes for this SW, recording them first if this is the first time
// it's been seen. nullopt if there's no valid file and one couldn't be written.
inline std::optional<Bytes> ensure(const std::string& dir, const std::string& sw,
                                   const Bytes& current) {
    if (auto saved = readFile(pathFor(dir, sw))) return saved;
    Bytes first = oldestBackup(dir, sw).value_or(current);
    if (!safefile::writeNew(pathFor(dir, sw), first.data(), first.size())) return std::nullopt;
    return first;
}

} // namespace original
