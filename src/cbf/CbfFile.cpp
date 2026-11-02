#include "cbf/CbfFile.h"
#include "util/Log.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <cctype>
#include <algorithm>
#include <unordered_set>

static constexpr std::uintmax_t kMaxBytes = 256u * 1024 * 1024;

static bool isPrintable(uint8_t c) { return c >= 0x20 && c < 0x7F; }

// Extract NUL/terminator-delimited ASCII runs of a minimum length.
static std::vector<std::string> extractStrings(const std::vector<uint8_t>& buf, size_t minLen) {
    std::vector<std::string> out;
    std::string cur;
    for (uint8_t c : buf) {
        if (isPrintable(c)) {
            cur.push_back(static_cast<char>(c));
        } else {
            if (cur.size() >= minLen) out.push_back(cur);
            cur.clear();
        }
    }
    if (cur.size() >= minLen) out.push_back(cur);
    return out;
}

// Mercedes SW part numbers are 10 decimal digits (e.g. 2049022903). Pull any
// 10-digit run out of the extracted strings.
static std::vector<std::string> extractPartNumbers(const std::vector<std::string>& strings) {
    std::unordered_set<std::string> seen;
    std::vector<std::string> out;
    for (const auto& s : strings) {
        std::string run;
        auto flush = [&]() {
            if (run.size() == 10 && seen.insert(run).second) out.push_back(run);
            run.clear();
        };
        for (char c : s) {
            if (std::isdigit((unsigned char)c)) {
                run.push_back(c);
                if (run.size() > 10) run.erase(run.begin()); // slide window
            } else {
                if (run.size() == 10) flush(); else run.clear();
            }
        }
        if (run.size() == 10) flush();
    }
    return out;
}

// The text of the first <tag>...</tag> in s, or "" if there is none.
static std::string xmlValue(const std::string& s, const std::string& tag) {
    size_t at = s.find("<" + tag + ">");
    if (at == std::string::npos) return {};
    at += tag.size() + 2;
    size_t end = s.find('<', at);
    return end == std::string::npos ? std::string() : s.substr(at, end - at);
}

bool CbfFile::load(const std::string& path) {
    info_ = Info{};
    info_.path = path;

    // Loaded on the UI thread, so a wrong pick mustn't exhaust memory.
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kMaxBytes) {
        Log::instance().error("CBF: cannot open " + path + " (missing, or over 256 MB).");
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        Log::instance().error("CBF: cannot open " + path);
        return false;
    }
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)),
                              std::istreambuf_iterator<char>());
    info_.sizeBytes = buf.size();
    if (buf.empty()) {
        Log::instance().error("CBF: file is empty.");
        return false;
    }

    // Heuristic signature: Caesar CBF files are not a single fixed magic across
    // versions, but they are sizeable binaries carrying many ECU identifier
    // strings. We treat "has a plausible .cbf extension or carries CBF/ECU
    // identifier strings" as good enough for a read-only cross-check.
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c){ return std::tolower(c); });
    bool extOk = lower.size() > 4 && lower.substr(lower.size() - 4) == ".cbf";

    auto strings = extractStrings(buf, 4);
    info_.identifiers = extractPartNumbers(strings);

    // Keep a trimmed set of notable strings for the UI (ECU-ish identifiers).
    for (const auto& s : strings) {
        std::string up = s;
        std::transform(up.begin(), up.end(), up.begin(),
                       [](unsigned char c){ return std::toupper(c); });
        if (up.find("IC2") != std::string::npos || up.find("KOMBI") != std::string::npos ||
            up.find("CBF") != std::string::npos || up.find("CL204") != std::string::npos ||
            up.find("IPC") != std::string::npos) {
            if (info_.strings.size() < 64) info_.strings.push_back(s);
        }
        // The header carries an XML selection list; it names the ECU and variants.
        if (info_.cbfName.empty() && s.find("<EcuName>") != std::string::npos) {
            info_.cbfName = xmlValue(s, "EcuName");
            info_.version = xmlValue(s, "VersionName");
            const std::string tag = "<VariantName>";
            for (size_t at = s.find(tag); at != std::string::npos; at = s.find(tag, at + 1))
                ++info_.variantCount;
        }
    }

    info_.looksLikeCbf = extOk || !info_.identifiers.empty() || !info_.strings.empty();
    if (info_.cbfName.empty())
        info_.cbfName = std::filesystem::path(path).filename().string();

    char mb[32];
    std::snprintf(mb, sizeof(mb), "%.1f MB", info_.sizeBytes / (1024.0 * 1024.0));
    info_.summary = info_.cbfName;
    if (!info_.version.empty() && info_.version != info_.cbfName)
        info_.summary += " (" + info_.version + ")";
    info_.summary += std::string("  -  ") + mb;
    if (info_.variantCount) info_.summary += ", " + std::to_string(info_.variantCount) + " variants";
    size_t parts = info_.identifiers.size();
    info_.summary += ", " + std::to_string(parts) + (parts == 1 ? " part number" : " part numbers");

    Log::instance().good("CBF loaded: " + info_.summary);
    return info_.looksLikeCbf;
}

bool CbfFile::hasIdentifier(const std::string& sw) const {
    return std::find(info_.identifiers.begin(), info_.identifiers.end(), sw)
           != info_.identifiers.end();
}
