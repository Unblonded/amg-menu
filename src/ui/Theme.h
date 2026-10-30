#pragma once
#include "imgui.h"

// A compact, modern dark theme. Deep neutral background, a single amber accent
// (a nod to AMG), generous rounding and padding so the tool reads cleanly.
namespace theme {

inline ImVec4 rgb(int r, int g, int b, float a = 1.0f) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

// Accent used for headers/buttons/progress.
inline const ImVec4 kAccent     = rgb(0xE8, 0x9A, 0x1C);  // amber
inline const ImVec4 kAccentDim  = rgb(0xB4, 0x76, 0x12);
inline const ImVec4 kGood       = rgb(0x5B, 0xD6, 0x8A);
inline const ImVec4 kWarn       = rgb(0xE8, 0xC1, 0x4A);
inline const ImVec4 kError      = rgb(0xF0, 0x6A, 0x5D);
inline const ImVec4 kRx         = rgb(0x6F, 0xB7, 0xE8);
inline const ImVec4 kTx         = rgb(0x9A, 0x9A, 0xA6);
inline const ImVec4 kMuted      = rgb(0x8A, 0x8A, 0x96);

inline void apply() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding    = 8.0f;
    s.ChildRounding     = 8.0f;
    s.FrameRounding     = 6.0f;
    s.PopupRounding     = 6.0f;
    s.GrabRounding      = 6.0f;
    s.TabRounding       = 6.0f;
    s.ScrollbarRounding = 8.0f;
    s.WindowPadding     = ImVec2(14, 14);
    s.FramePadding      = ImVec2(10, 6);
    s.ItemSpacing       = ImVec2(10, 8);
    s.ItemInnerSpacing  = ImVec2(8, 6);
    s.ScrollbarSize     = 12.0f;
    s.GrabMinSize       = 10.0f;
    s.WindowBorderSize  = 0.0f;
    s.FrameBorderSize   = 0.0f;
    s.WindowTitleAlign  = ImVec2(0.0f, 0.5f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg]           = rgb(0x16, 0x17, 0x1B);
    c[ImGuiCol_ChildBg]            = rgb(0x1C, 0x1D, 0x22);
    c[ImGuiCol_PopupBg]            = rgb(0x1C, 0x1D, 0x22);
    c[ImGuiCol_Border]             = rgb(0x2A, 0x2B, 0x31);
    c[ImGuiCol_FrameBg]            = rgb(0x24, 0x25, 0x2B);
    c[ImGuiCol_FrameBgHovered]     = rgb(0x2E, 0x2F, 0x36);
    c[ImGuiCol_FrameBgActive]      = rgb(0x33, 0x34, 0x3C);
    c[ImGuiCol_TitleBg]            = rgb(0x16, 0x17, 0x1B);
    c[ImGuiCol_TitleBgActive]      = rgb(0x1C, 0x1D, 0x22);
    c[ImGuiCol_MenuBarBg]          = rgb(0x1C, 0x1D, 0x22);
    c[ImGuiCol_Header]             = rgb(0x2A, 0x2B, 0x31);
    c[ImGuiCol_HeaderHovered]      = rgb(0x33, 0x34, 0x3C);
    c[ImGuiCol_HeaderActive]       = rgb(0x3A, 0x3B, 0x44);
    c[ImGuiCol_Button]             = rgb(0x2A, 0x2B, 0x31);
    c[ImGuiCol_ButtonHovered]      = kAccentDim;
    c[ImGuiCol_ButtonActive]       = kAccent;
    c[ImGuiCol_CheckMark]          = kAccent;
    c[ImGuiCol_SliderGrab]         = kAccent;
    c[ImGuiCol_SliderGrabActive]   = kAccent;
    c[ImGuiCol_Separator]          = rgb(0x2A, 0x2B, 0x31);
    c[ImGuiCol_Tab]                = rgb(0x1C, 0x1D, 0x22);
    c[ImGuiCol_TabHovered]         = kAccentDim;
    c[ImGuiCol_TabActive]          = rgb(0x2A, 0x2B, 0x31);
    c[ImGuiCol_PlotHistogram]      = kAccent;
    c[ImGuiCol_Text]               = rgb(0xDD, 0xDD, 0xE4);
    c[ImGuiCol_TextDisabled]       = kMuted;
    c[ImGuiCol_FrameBg].w          = 1.0f;
}

} // namespace theme
