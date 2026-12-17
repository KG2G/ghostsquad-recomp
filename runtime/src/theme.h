#pragma once
// The launcher's and the pause menu's colors: Ghost Squad green (from the game's logo) on dark olive, with the
// emblem's red for the frame, the section lines and the selected tab's edge.
#include <imgui.h>

namespace vc3::theme {
inline const ImVec4 kAccent{0.45f, 0.85f, 0.30f, 1.0f};  // the logo's green (titles, check marks)
inline const ImVec4 kPlay{0.24f, 0.52f, 0.14f, 1.0f};    // the PLAY button
inline const ImVec4 kPlayHover{0.32f, 0.66f, 0.19f, 1.0f};
inline const ImVec4 kRed{0.78f, 0.14f, 0.12f, 1.0f};  // the emblem's red

inline void colors(ImGuiStyle& s) {
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.05f, 0.07f, 0.05f, 1.0f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.07f, 0.09f, 0.07f, 1.0f);
    c[ImGuiCol_Border] = kRed;
    c[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.15f, 0.11f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.17f, 0.24f, 0.16f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.22f, 0.32f, 0.20f, 1.0f);
    c[ImGuiCol_Header] = ImVec4(0.30f, 0.60f, 0.18f, 0.55f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.38f, 0.74f, 0.24f, 0.75f);
    c[ImGuiCol_HeaderActive] = ImVec4(0.38f, 0.74f, 0.24f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.13f, 0.18f, 0.13f, 1.0f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.20f, 0.29f, 0.19f, 1.0f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.28f, 0.40f, 0.24f, 1.0f);
    c[ImGuiCol_Tab] = ImVec4(0.12f, 0.19f, 0.12f, 1.0f);
    c[ImGuiCol_TabHovered] = ImVec4(0.36f, 0.70f, 0.22f, 0.85f);
    c[ImGuiCol_TabSelected] = ImVec4(0.27f, 0.54f, 0.16f, 1.0f);
    c[ImGuiCol_TabSelectedOverline] = kRed;
    c[ImGuiCol_TabDimmed] = ImVec4(0.10f, 0.14f, 0.10f, 1.0f);
    c[ImGuiCol_TabDimmedSelected] = ImVec4(0.20f, 0.38f, 0.13f, 1.0f);
    c[ImGuiCol_CheckMark] = kAccent;
    c[ImGuiCol_SliderGrab] = ImVec4(0.38f, 0.74f, 0.24f, 1.0f);
    c[ImGuiCol_SliderGrabActive] = kAccent;
    c[ImGuiCol_Separator] = ImVec4(0.62f, 0.13f, 0.12f, 1.0f);
    c[ImGuiCol_SeparatorHovered] = ImVec4(0.78f, 0.14f, 0.12f, 0.8f);
    c[ImGuiCol_SeparatorActive] = kRed;
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.22f, 0.32f, 0.20f, 1.0f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.30f, 0.45f, 0.26f, 1.0f);
    c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.38f, 0.58f, 0.30f, 1.0f);
    c[ImGuiCol_ResizeGrip] = ImVec4(0.30f, 0.60f, 0.18f, 0.25f);
    c[ImGuiCol_TextSelectedBg] = ImVec4(0.38f, 0.74f, 0.24f, 0.35f);
    c[ImGuiCol_PlotHistogram] = kRed;  // (progress bars)
    c[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.75f, 0.20f, 1.0f);  // (amber: easy to find on the green)
}
}  // namespace vc3::theme
