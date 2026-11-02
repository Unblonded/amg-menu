#pragma once
#include "imgui.h"
#include <cstdio>

// A compact, modern dark theme. Deep neutral background, a single amber accent
// (a nod to AMG), generous rounding and padding so the tool reads cleanly.
// Text is a real monospace face (SF Mono / Menlo / DejaVu Sans Mono) loaded at
// render time; it falls back to the built-in font if none are present.
namespace theme {

inline ImVec4 rgb(int r, int g, int b, float a = 1.0f) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

// Accent used for headers/buttons/progress.
inline const ImVec4 kAccent     = rgb(0xF0, 0xA8, 0x2A);  // amber
inline const ImVec4 kAccentDim  = rgb(0xB8, 0x79, 0x16);
inline const ImVec4 kGood       = rgb(0x62, 0xDB, 0x8F);
inline const ImVec4 kWarn       = rgb(0xEC, 0xC5, 0x55);
inline const ImVec4 kError      = rgb(0xF0, 0x6A, 0x5D);
inline const ImVec4 kRx         = rgb(0x74, 0xBD, 0xEE);
inline const ImVec4 kTx         = rgb(0x9A, 0x9A, 0xA6);
inline const ImVec4 kMuted      = rgb(0x86, 0x88, 0x95);

// Surface tones (also used by draw() for card backgrounds).
inline const ImVec4 kBg         = rgb(0x10, 0x11, 0x15);
inline const ImVec4 kCard       = rgb(0x18, 0x1A, 0x20);
inline const ImVec4 kCardHi     = rgb(0x1E, 0x20, 0x27);

// Load a monospace TTF from the platform's usual locations. Rasterised at 2x and
// drawn at 0.5 global scale, which keeps glyphs crisp on HiDPI/Retina. Returns
// the loaded font, or nullptr when it falls back to the built-in bitmap font.
inline ImFont* loadMonoFont(ImGuiIO& io, float basePx = 15.0f) {
    static const char* candidates[] = {
        "/System/Library/Fonts/SFNSMono.ttf",                               // macOS SF Mono
        "/System/Library/Fonts/Menlo.ttc",                                  // macOS Menlo
        "/System/Library/Fonts/Supplemental/Andale Mono.ttf",               // macOS
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",              // Debian/Ubuntu
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",                          // Arch
        "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",                       // Fedora
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",  // Liberation
        "/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf",
    };
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH  = false;
    for (const char* path : candidates) {
        if (FILE* f = std::fopen(path, "rb")) {
            std::fclose(f);
            ImFont* font = io.Fonts->AddFontFromFileTTF(path, basePx * 2.0f, &cfg);
            if (font) { io.FontGlobalScale = 0.5f; return font; }
        }
    }
    return nullptr; // built-in ProggyClean (still monospace)
}

inline void apply() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding    = 10.0f;
    s.ChildRounding     = 10.0f;
    s.FrameRounding     = 7.0f;
    s.PopupRounding     = 8.0f;
    s.GrabRounding      = 7.0f;
    s.TabRounding       = 7.0f;
    s.ScrollbarRounding = 9.0f;
    s.WindowPadding     = ImVec2(16, 16);
    s.FramePadding      = ImVec2(11, 7);
    s.ItemSpacing       = ImVec2(10, 10);
    s.ItemInnerSpacing  = ImVec2(8, 6);
    s.CellPadding       = ImVec2(8, 6);
    s.ScrollbarSize     = 12.0f;
    s.GrabMinSize       = 11.0f;
    s.WindowBorderSize  = 0.0f;
    s.ChildBorderSize   = 1.0f;
    s.FrameBorderSize   = 0.0f;
    s.PopupBorderSize   = 1.0f;
    s.SeparatorTextBorderSize = 2.0f;
    s.WindowTitleAlign  = ImVec2(0.0f, 0.5f);
    s.FrameBorderSize   = 0.0f;

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]           = kBg;
    c[ImGuiCol_ChildBg]            = kCard;
    c[ImGuiCol_PopupBg]            = rgb(0x1A, 0x1C, 0x22);
    c[ImGuiCol_Border]             = rgb(0x2C, 0x2E, 0x36);
    c[ImGuiCol_BorderShadow]       = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg]            = rgb(0x23, 0x25, 0x2D);
    c[ImGuiCol_FrameBgHovered]     = rgb(0x2E, 0x30, 0x39);
    c[ImGuiCol_FrameBgActive]      = rgb(0x35, 0x37, 0x41);
    c[ImGuiCol_TitleBg]            = kBg;
    c[ImGuiCol_TitleBgActive]      = kCard;
    c[ImGuiCol_MenuBarBg]          = kCard;
    c[ImGuiCol_Header]             = rgb(0x2A, 0x2C, 0x34);
    c[ImGuiCol_HeaderHovered]      = rgb(0x34, 0x36, 0x40);
    c[ImGuiCol_HeaderActive]       = rgb(0x3C, 0x3E, 0x49);
    c[ImGuiCol_Button]             = rgb(0x2C, 0x2E, 0x37);
    c[ImGuiCol_ButtonHovered]      = rgb(0x39, 0x3B, 0x45);
    c[ImGuiCol_ButtonActive]       = rgb(0x42, 0x44, 0x50);
    c[ImGuiCol_CheckMark]          = kAccent;
    c[ImGuiCol_SliderGrab]         = kAccent;
    c[ImGuiCol_SliderGrabActive]   = kAccent;
    c[ImGuiCol_Separator]          = rgb(0x2C, 0x2E, 0x36);
    c[ImGuiCol_SeparatorHovered]   = kAccentDim;
    c[ImGuiCol_SeparatorActive]    = kAccent;
    c[ImGuiCol_Tab]                = rgb(0x1C, 0x1E, 0x25);
    c[ImGuiCol_TabHovered]         = rgb(0x33, 0x35, 0x3F);
    c[ImGuiCol_TabActive]          = kCardHi;
    c[ImGuiCol_TabUnfocused]       = rgb(0x1C, 0x1E, 0x25);
    c[ImGuiCol_TabUnfocusedActive] = kCardHi;
    c[ImGuiCol_PlotHistogram]      = kAccent;
    c[ImGuiCol_PlotHistogramHovered] = kAccent;
    c[ImGuiCol_ScrollbarBg]        = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab]      = rgb(0x30, 0x32, 0x3B);
    c[ImGuiCol_ScrollbarGrabHovered] = rgb(0x3C, 0x3E, 0x48);
    c[ImGuiCol_ScrollbarGrabActive]  = kAccentDim;
    c[ImGuiCol_Text]               = rgb(0xE4, 0xE5, 0xEC);
    c[ImGuiCol_TextDisabled]       = rgb(0x5E, 0x60, 0x6B);
    c[ImGuiCol_TextSelectedBg]     = rgb(0xF0, 0xA8, 0x2A, 0.28f);
    c[ImGuiCol_FrameBg].w          = 1.0f;
}

} // namespace theme
