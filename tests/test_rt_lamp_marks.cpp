// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "video_core/renderer_vulkan/rt_lamp_marks.h"

namespace {

using Marks = Vulkan::RtLampMarks;
namespace fs = std::filesystem;

constexpr std::array<float, 3> Position{1.f, 2.f, 3.f};
constexpr std::array<float, 3> Tint{0.5f, 1.f, 1.f};
constexpr Marks::Look Look{{1.f, 0.5f, 0.f}, 1.f, 2.f, true};

bool PointConfigAt(const fs::path& dir) {
    const auto config = (dir / "bbport.ini").string();
#ifdef _WIN32
    return _putenv_s("BB_CONFIG", config.c_str()) == 0;
#else
    return setenv("BB_CONFIG", config.c_str(), 1) == 0;
#endif
}

void CheckIntensity() {
    constexpr float marked = 4.f;
    for (float intensity : {0.f, 0.5f, 1.f, 2.f}) {
        for (bool keep : {false, true}) {
            const Marks::Edit edit{.look = {}, .intensity = intensity, .keep_intensity = keep};
            assert(edit.SpriteIntensity(marked) == (keep ? marked * intensity : marked));
            const float seeded = marked * edit.MarkIntensityScale();
            assert(edit.SpriteIntensity(seeded) == marked * intensity);
        }
    }
}

void CheckRoundTrip(const fs::path& file) {
    {
        std::ofstream old(file);
        old << "lamp 1 2 3 0.5 0 0.5 1 1 fill keeps-colour\n"
            << "alike 1 0.5 0 1 2 B 2 0 0.5 1 1 steady fixture\n"
            << "effect 1 0.5 0 2 B 1 0 0.5 1 1 keeps-intensity\n";
        old.close();
        assert(old);
    }
    Marks marks;
    assert(marks.Size() == 3);
    const int position = marks.Find(Position);
    const int alike = marks.FindAlike(Look);
    const int effect = marks.FindEffect(Look);
    assert(position >= 0 && alike >= 0 && effect >= 0);
    assert(marks.At(position).keep_colour && !marks.At(position).keep_intensity);
    assert(!marks.At(alike).keep_colour && !marks.At(alike).keep_intensity);
    assert(!marks.At(effect).keep_intensity);

    for (bool keep_intensity : {true, false}) {
        marks.Set(position, 0.5f, 0.f, Tint, false, Marks::Fill::Yes, false, keep_intensity);
        marks.Set(alike, 2.f, 0.f, Tint, true, Marks::Fill::No, true, keep_intensity);
        marks.Set(effect, 1.f, 0.f, Tint, true, Marks::Fill::Yes, true, true);
        assert(!marks.At(effect).keep_intensity);
        marks.Save();

        const Marks saved;
        assert(saved.Size() == 3);
        const int saved_position = saved.Find(Position);
        const int saved_alike = saved.FindAlike(Look);
        const int saved_effect = saved.FindEffect(Look);
        assert(saved_position >= 0 && saved_alike >= 0 && saved_effect >= 0);
        const auto& lamp = saved.At(saved_position);
        const auto& similar = saved.At(saved_alike);
        const auto& flash = saved.At(saved_effect);
        assert(lamp.keep_intensity == keep_intensity && !lamp.keep_colour);
        assert(similar.keep_intensity == keep_intensity && similar.keep_colour);
        assert(lamp.intensity == 0.5f && lamp.tint == Tint && lamp.fill == Marks::Fill::Yes);
        assert(similar.intensity == 2.f && similar.steady && similar.fill == Marks::Fill::No);
        assert(!flash.keep_intensity && !flash.keep_colour && !flash.steady &&
               flash.fill == Marks::Fill::Rule);
    }
}

} // namespace

int main() {
    std::error_code error;
    const auto cwd = fs::current_path(error);
    if (error) {
        std::fputs("Cannot find the lamp marks test working directory.\n", stderr);
        return 1;
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto scratch = cwd / ("rt-lamp-marks-test-" + std::to_string(stamp));
    // Only use a directory this process created, even when tests run concurrently.
    if (!fs::create_directory(scratch, error)) {
        std::fputs("Cannot create a fresh lamp marks test directory.\n", stderr);
        return 1;
    }
    if (!PointConfigAt(scratch)) {
        std::fputs("Cannot set BB_CONFIG for the lamp marks test.\n", stderr);
        fs::remove(scratch, error);
        return 1;
    }

    const auto file = scratch / "rt_lamp_marks.txt";
    CheckIntensity();
    CheckRoundTrip(file);
    if (!fs::remove(file, error) || !fs::remove(scratch, error)) {
        std::fputs("Cannot remove lamp marks test scratch files.\n", stderr);
        return 1;
    }
}
