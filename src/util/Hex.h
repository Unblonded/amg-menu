#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <optional>
#include <cctype>

// Small, allocation-light hex helpers shared across the transport / UDS layers.
namespace hexu {

inline char nib(int v) { return static_cast<char>(v < 10 ? '0' + v : 'A' + (v - 10)); }

// Bytes -> "AA BB CC" (spaced) or "AABBCC" (packed).
inline std::string toHex(const std::vector<uint8_t>& b, bool spaced = true) {
    std::string s;
    s.reserve(b.size() * (spaced ? 3 : 2));
    for (size_t i = 0; i < b.size(); ++i) {
        if (spaced && i) s.push_back(' ');
        s.push_back(nib((b[i] >> 4) & 0xF));
        s.push_back(nib(b[i] & 0xF));
    }
    return s;
}

inline std::string toHex(const uint8_t* b, size_t n, bool spaced = true) {
    return toHex(std::vector<uint8_t>(b, b + n), spaced);
}

inline std::optional<int> fromNib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return std::nullopt;
}

// Parse hex with or without spaces; ignores whitespace. Returns empty on malformed.
inline std::vector<uint8_t> fromHex(const std::string& in) {
    std::string clean;
    for (char c : in) if (!std::isspace(static_cast<unsigned char>(c))) clean.push_back(c);
    std::vector<uint8_t> out;
    if (clean.size() % 2 != 0) return out;
    out.reserve(clean.size() / 2);
    for (size_t i = 0; i < clean.size(); i += 2) {
        auto hi = fromNib(clean[i]);
        auto lo = fromNib(clean[i + 1]);
        if (!hi || !lo) return {};
        out.push_back(static_cast<uint8_t>((*hi << 4) | *lo));
    }
    return out;
}

// Parse an 11-bit CAN id typed by the operator ("60A"). Rejects empty/garbage
// text and anything outside 0x001..0x7FF, so a typo can't put frames on the bus
// with id 0x000 (the highest-priority id) or an id the adapter would truncate.
inline std::optional<int> parseCanId(const std::string& in) {
    if (in.empty() || in.size() > 3) return std::nullopt;
    int v = 0;
    for (char c : in) {
        auto n = fromNib(c);
        if (!n) return std::nullopt;
        v = (v << 4) | *n;
    }
    if (v < 0x001 || v > 0x7FF) return std::nullopt;
    return v;
}

} // namespace hexu
