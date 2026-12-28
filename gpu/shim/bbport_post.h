// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>

namespace BbSettings {

// Snapshot the look and its comparison flags together. A zero blend skips the correction.
struct PostGrade {
    static constexpr int Split = 1, StrongRealism = 2; // rt_exposure.comp control.z
    std::array<float, 4> grade{}; // blend, contrast, highlight compression, saturation
    std::array<float, 4> tint{};  // warmth in shadows, midtones and highlights, warm hue protection
    int flags{};
    constexpr bool Active() const { return grade[0] > 0.0f; }
};

#ifndef BB_PT_PUBLIC
inline constexpr const char* PostStyleNames[] = {
    "Original", "Realism", "Gothic", "Cinematic", "Moonlit"};
inline constexpr const char* PostToneNames[] = {
    "Preset", "Unchanged", "Neutral", "Filmic", "High contrast"};

struct PostSettings {
    std::atomic<int> style{0}, tone{0};
    std::array<std::atomic<int>, std::size(PostStyleNames)> strength{100, 100, 100, 100, 100};
    std::atomic<int> sharpness{0}; // Optional post-tone RCAS, as a percentage.
    std::atomic<bool> sharpened{false}; // Renderer status for the last completed frame.
    std::atomic<bool> compare{false}; // Held in the menu. Never saved.
    std::atomic<bool> split{false};   // Session-only comparison, original on the left.
    std::atomic<bool> strong_realism{false}; // Session-only Realism contrast comparison.
    std::atomic<bool> graded{false};  // Last frame recorded the grade dispatch.
};

// Curves adjust scene contrast around the existing exposure key. The game still maps the
// resulting HDR scene to the display, so even the strongest shoulder must retain bright lights.
constexpr PostGrade MakePostGrade(int style, int strength, int tone) {
    constexpr PostGrade styles[] = {
        {},
        {{1, 1.03f, 0.16f, 0.96f}, { 0.00f,  0.00f, 0.00f, 0.70f}}, // Realism
        {{1, 1.08f, 0.22f, 0.93f}, {-0.12f, -0.03f, 0.06f, 0.85f}}, // Gothic
        {{1, 0.97f, 0.30f, 0.88f}, {-0.05f,  0.06f, 0.03f, 0.55f}}, // Cinematic
        {{1, 1.02f, 0.14f, 0.90f}, {-0.08f, -0.14f, 0.00f, 0.95f}}, // Moonlit
    };
    constexpr struct { float contrast, shoulder; } curves[] = {
        {}, {1.0f, 0.0f}, {1.0f, 0.14f}, {1.04f, 0.32f}, {1.10f, 0.20f}};
    static_assert(std::size(styles) == std::size(PostStyleNames));
    static_assert(std::size(curves) == std::size(PostToneNames));
    if (style <= 0 || style >= int(std::size(styles)) || strength <= 0) return {};

    PostGrade result = styles[style];
    result.grade[0] = float(std::min(strength, 100)) / 100.0f;
    if (tone > 0 && tone < int(std::size(curves))) {
        result.grade[1] = curves[tone].contrast;
        result.grade[2] = curves[tone].shoulder;
    }
    return result;
}
#endif

} // namespace BbSettings
