#pragma once
#include <array>
#include <string>
#include <vector>
#include <cstdint>

// Reference table of IC204 cluster display-configuration presets at 0x1D0.
//
// These are NOT secrets or keys — they are display/gauge configuration byte
// patterns. The analyzer compares the live 9 bytes against them, and this table
// is also the complete list of values the coding write will accept: a value
// that is neither cleared nor listed here can never reach the bus.
//
// 0xFF across the field means the configuration is cleared/off. Eight-byte
// presets are padded with 0xFF to a 9-byte compare window.
namespace variants {

struct Preset {
    std::string            label;
    std::array<uint8_t, 9> bytes;   // compare window at 0x1D0
    bool                   full9;   // true if all 9 bytes are significant
};

inline std::array<uint8_t, 9> p8(uint8_t b0, uint8_t b1) {
    return {b0, b1, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
}
inline std::array<uint8_t, 9> p9(uint8_t a, uint8_t b, uint8_t c, uint8_t d,
                                 uint8_t e, uint8_t f, uint8_t g, uint8_t h, uint8_t i) {
    return {a, b, c, d, e, f, g, h, i};
}

inline const std::vector<Preset>& table() {
    static const std::vector<Preset> t = {
        {"MONO_FULL_V1",            p8(0x10, 0x20), false},
        {"MONO_FULL_V2",            p8(0xFC, 0xFF), false},
        {"MONO_FULL_V3",            p8(0x60, 0xFF), false},
        {"MONO_MINI",               p8(0x40, 0xFF), false},
        {"MONO_MINI_AIR",           p8(0x20, 0xFF), false},
        {"COLOR_5POT_V1",           p8(0x60, 0xFF), false},
        {"COLOR_5POT_V2",           p8(0x10, 0x20), false},
        {"COLOR_5POT_AIR1",         p8(0x20, 0x10), false},
        {"COLOR_5POT_AIR2",         p8(0x20, 0x30), false},
        {"COLOR_5POT_AIR3",         p8(0x20, 0x40), false},
        {"COLOR_5POT_AIR4",         p8(0x20, 0x60), false},
        {"COLOR_3POT",              p9(0x60,0xE3,0x0A,0x64,0x78,0x40,0xA0,0xE0,0x00), true},
        {"COLOR_3POT_AIR",          p9(0x40,0xE3,0x0A,0x64,0x78,0x40,0xA0,0xE0,0x00), true},
    };
    return t;
}

inline bool isAllFF(const std::array<uint8_t, 9>& b) {
    for (uint8_t x : b) if (x != 0xFF) return false;
    return true;
}

// Exact match against a preset's significant window. Some presets share the
// same bytes (e.g. MONO_FULL_V3 / COLOR_5POT_V1), so every match is returned.
inline std::vector<const Preset*> matchAll(const std::array<uint8_t, 9>& read9) {
    std::vector<const Preset*> out;
    for (const auto& p : table()) {
        size_t n = p.full9 ? 9 : 8;
        bool ok = true;
        if (!p.full9 && read9[8] != 0xFF) ok = false;
        for (size_t i = 0; ok && i < n; ++i) if (read9[i] != p.bytes[i]) ok = false;
        if (ok) out.push_back(&p);
    }
    return out;
}

// The only 9-byte values this tool will overwrite, or write.
inline bool isRecognized(const std::array<uint8_t, 9>& b) {
    return isAllFF(b) || !matchAll(b).empty();
}

inline const Preset* match(const std::array<uint8_t, 9>& read9) {
    auto all = matchAll(read9);
    return all.empty() ? nullptr : all.front();
}

inline const Preset* byLabel(const std::string& label) {
    for (const auto& p : table()) if (p.label == label) return &p;
    return nullptr;
}

} // namespace variants
