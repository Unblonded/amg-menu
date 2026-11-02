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
//
// IMPORTANT — what these bytes do (and don't):
//  * The physical pod count (3-pot vs 5-pot) is the cluster HARDWARE. These
//    bytes do NOT change it — the same value renders in whatever pod layout the
//    cluster physically has. So the "5POT"/"3POT" in the labels below is only
//    how a value looked on one person's hardware; it is NOT a guarantee. Treat
//    the labels as nicknames, not promises.
//  * The bytes toggle FEATURES/MODES, not layout. byte0 = 0x20 turns on the
//    color + AIRMATIC feature set; the cluster then draws it in its own layout.
//    byte0 is a mode selector, not additive bits (air = 0x20, non-air mini =
//    0x40; 0x60 is a separate mode, NOT "0x40 + an air bit").
//  * Consequence: AIRMATIC shows only when byte0 = 0x20. The COLOR_3POT* values
//    (byte0 0x40/0x60) do not enable airmatic even though one is named "_AIR".
//    CONFIRMED on a W218 CLS (3-pot hardware): writing COLOR_5POT_AIR4
//    (20 60 ...) renders 3-pot dials WITH airmatic — i.e. you get both.
//
// Labels are intentionally left unchanged so remembered presets and the byte
// matcher keep working; the comments carry the real meaning.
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
        // Cleared coding: all 0xFF. Writing this turns the AMG display OFF and
        // returns the cluster to its stock, un-coded dials. Always selectable.
        // (All lookups here are by label, so its position in the list is free.)
        {"OFF",                     p8(0xFF, 0xFF), false},
        {"MONO_FULL_V1",            p8(0x10, 0x20), false},
        {"MONO_FULL_V2",            p8(0xFC, 0xFF), false},
        {"MONO_FULL_V3",            p8(0x60, 0xFF), false},
        {"MONO_MINI",               p8(0x40, 0xFF), false},
        {"MONO_MINI_AIR",           p8(0x20, 0xFF), false}, // byte0 0x20 = airmatic mode
        {"COLOR_5POT_V1",           p8(0x60, 0xFF), false},
        {"COLOR_5POT_V2",           p8(0x10, 0x20), false},
        // byte0 0x20 = color + AIRMATIC feature set on (pod layout stays hardware).
        {"COLOR_5POT_AIR1",         p8(0x20, 0x10), false},
        {"COLOR_5POT_AIR2",         p8(0x20, 0x30), false},
        {"COLOR_5POT_AIR3",         p8(0x20, 0x40), false},
        {"COLOR_5POT_AIR4",         p8(0x20, 0x60), false}, // CONFIRMED on W218 CLS: 3-pot dials + airmatic
        // byte0 0x40/0x60 = airmatic OFF. These show 3-pot but NO airmatic,
        // despite "_AIR" in the name. Keep the names; the comment is the truth.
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

// A friendly, human display name for a preset. DISPLAY ONLY — the stable `label`
// is still what remembered presets, config.txt and the byte matcher key on; this
// never feeds the write path. Falls back to the raw label when unmapped.
inline std::string friendlyName(const std::string& label) {
    struct Nice { const char* label; const char* nice; };
    static const Nice kNice[] = {
        {"OFF",             "cleared (all FF)"},     // stock, no AMG coding
        {"COLOR_5POT_AIR4", "AMG CLS W218"},        // confirmed good on the W218
        {"COLOR_5POT_AIR1", "AMG Color airmatic I"},
        {"COLOR_5POT_AIR2", "AMG Color airmatic II"},
        {"COLOR_5POT_AIR3", "AMG Color airmatic III"},
        {"COLOR_5POT_V1",   "AMG Color sport"},
        {"COLOR_5POT_V2",   "AMG Color basic"},
        {"COLOR_3POT",      "AMG 3-pot"},
        {"COLOR_3POT_AIR",  "AMG 3-pot plus"},
        {"MONO_MINI_AIR",   "AMG Mono airmatic"},
        {"MONO_MINI",       "AMG Mono sport"},
        {"MONO_FULL_V1",    "AMG Mono basic I"},
        {"MONO_FULL_V2",    "AMG Mono basic II"},
        {"MONO_FULL_V3",    "AMG Mono full"},
    };
    for (const auto& n : kNice) if (label == n.label) return n.nice;
    return label;
}

} // namespace variants
