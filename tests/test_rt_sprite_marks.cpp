// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <chrono>
#include <filesystem>
#include <string>

#include "bbport_settings.h"
#include "video_core/renderer_vulkan/rt_area_settings.h"
#include "video_core/renderer_vulkan/rt_circular_particles.h"
#include "video_core/renderer_vulkan/rt_sprite_marks.h"

namespace {

using Vulkan::RtCircularParticles::IsDraw;
using Vulkan::RtCircularParticles::IsTexture;
using Vulkan::RtCircularParticles::CellCentre;

// The same wrapped cell can refer to different world locations as the camera moves.
static_assert(CellCentre(0, {-1, -1, -1}) == std::array{0.5f, 0.5f, 0.5f});
static_assert(CellCentre(96 * 32 * 96 - 1, {-96, -32, -96}) ==
              std::array{-0.5f, -0.5f, -0.5f});
static_assert(CellCentre(7 + 96 * (5 + 32 * 17), {100, -40, -190}) ==
              std::array{103.5f, -26.5f, -174.5f});

constexpr u64 CircularVs = 0x16e3fa9f;
constexpr u64 CircularPs = Vulkan::RtCircularParticles::PixelShader;
static_assert(IsDraw(CircularVs, CircularPs, false, false, 1, true));
static_assert(!IsDraw(0, CircularPs, false, false, 1, true));
static_assert(!IsDraw(CircularVs, 0, false, false, 1, true));
static_assert(!IsDraw(CircularVs, CircularPs, true, false, 1, true));
static_assert(!IsDraw(CircularVs, CircularPs, false, true, 1, true));
static_assert(!IsDraw(CircularVs, CircularPs, false, false, 2, true));
static_assert(!IsDraw(CircularVs, CircularPs, false, false, 1, false));
static_assert(IsTexture(0x100, 64, 64, true, 1, false));
static_assert(!IsTexture(0x100, 128, 32, true, 1, false));
static_assert(!IsTexture(0x100, 64, 64, false, 1, false));
static_assert(!IsTexture(0, 64, 64, true, 1, false));
static_assert(!IsTexture(0x100, 64, 64, true, 0, false));
static_assert(!IsTexture(0x100, 64, 64, true, 2, false));
static_assert(!IsTexture(0x100, 64, 64, true, 1, true));

std::filesystem::path settings_directory;

class ScratchSettings {
public:
    ScratchSettings() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto parent = std::filesystem::temp_directory_path();
        for (unsigned i = 0;; ++i) {
            const auto candidate = parent / ("bb-sprite-marks-" + std::to_string(stamp) + "-" +
                                             std::to_string(i));
            if (std::filesystem::create_directory(candidate)) {
                settings_directory = candidate;
                break;
            }
        }
    }

    ~ScratchSettings() {
        std::error_code error;
        std::filesystem::remove(settings_directory / "rt_sprite_marks.txt", error);
        std::filesystem::remove(settings_directory, error);
    }
};

constexpr u64 Mist = 0xabc001;
constexpr u64 MistAfterAdoption = 0xdef001;
constexpr u64 Fire = 0xabc002;

void VisibilityPreservesOtherMarks() {
    using Vulkan::RtSpriteMarks;
    const auto& settings = BbSettings::Get();
    RtSpriteMarks marks;
    marks.Mark(RtSpriteMarks::Kind::Mist, Mist, 64, 32);
    marks.SetAmount(Mist, 2.5f, true);
    marks.MarkBursts(Mist, true, 64, 32);
    RtSpriteMarks::Light fire;
    fire.key = Fire;
    fire.width = fire.height = 128;
    fire.intensity = 4.0f;
    const auto light_id = marks.MarkLight(fire);
    assert(light_id != 0);
    marks.MarkHidden(0, true, 64, 32);
    assert(!marks.Hidden(0));
    marks.MarkHidden(Mist, true, 64, 32);
    marks.MarkHidden(Mist, true, 8, 8);
    marks.MarkHidden(Fire, true, 128, 128);
    assert(settings.rt_sprite_hidden_count.load() == 2);
    assert(settings.rt_sprite_hidden_dims[0].load() == ((64 << 16) | 32));
    assert(settings.rt_sprite_hidden_key[1].load() == Fire);

    // Migrate the texture's marks together, merging an existing visibility mark.
    marks.MarkHidden(MistAfterAdoption, true, 64, 32);
    marks.Adopt(Mist, MistAfterAdoption);
    assert(!marks.Hidden(Mist));
    assert(settings.rt_sprite_hidden_count.load() == 2);

    RtSpriteMarks reloaded;
    assert(reloaded.Hidden(MistAfterAdoption));
    assert(reloaded.Hidden(Fire));
    reloaded.MarkHidden(MistAfterAdoption, false, 0, 0);
    reloaded.MarkHidden(Fire, false, 0, 0);

    const RtSpriteMarks shown;
    assert(settings.rt_sprite_hidden_count.load() == 0);
    assert(!shown.Hidden(MistAfterAdoption));
    assert(!shown.Hidden(Fire));
    assert(shown.KindOf(MistAfterAdoption) == RtSpriteMarks::Kind::Mist);
    assert(shown.Mists().front().amount == 2.5f);
    assert(shown.Bursts(MistAfterAdoption));
    const auto* shown_fire = shown.LightEverywhere(Fire);
    assert(shown_fire && shown_fire->intensity == 4.0f);
}

void CircularParticleHintPersists() {
    using Vulkan::RtSpriteMarks;
    constexpr u64 Circular = 0xabc003;
    constexpr u64 OtherParticle = 0xabc004;
    auto& settings = BbSettings::Get();
    RtSpriteMarks marks;
    marks.Mark(RtSpriteMarks::Kind::Hint, Circular, 64, 64);
    marks.MarkHidden(Circular, true, 64, 64);

    RtSpriteMarks reloaded;
    assert(reloaded.KindOf(Circular) == RtSpriteMarks::Kind::Hint);
    assert(reloaded.Hidden(Circular));
    assert(settings.rt_sprite_hint_count.load() == 1);
    assert(settings.rt_sprite_hint_key[0].load() == Circular);
    assert(settings.rt_sprite_hint_dims[0].load() == ((64 << 16) | 64));
    // The 128x32 draw shares the shader but remains outside the circular particle controls.
    assert(!IsTexture(0x100, 128, 32, true, 1, false));
    assert(reloaded.KindOf(OtherParticle) == RtSpriteMarks::Kind::None);
    assert(!reloaded.Hidden(OtherParticle));

    reloaded.MarkHidden(Circular, false, 0, 0);
    const RtSpriteMarks shown;
    assert(!shown.Hidden(Circular));
    assert(shown.KindOf(Circular) == RtSpriteMarks::Kind::Hint);
}

void VisibilityLimit() {
    using Vulkan::RtSpriteMarks;
    RtSpriteMarks marks;
    for (u64 key = 1; key <= RtSpriteMarks::MostPlain; ++key) {
        marks.MarkHidden(key, true, 16, 16);
    }
    constexpr u64 Extra = RtSpriteMarks::MostPlain + 1;
    marks.MarkHidden(Extra, true, 16, 16);
    assert(!marks.Hidden(Extra));
    assert(BbSettings::Get().rt_sprite_hidden_count.load() == int(RtSpriteMarks::MostPlain));
    marks.MarkHidden(1, false, 0, 0);
    marks.MarkHidden(Extra, true, 16, 16);
    const RtSpriteMarks reloaded;
    for (u64 key = 2; key <= Extra; ++key) {
        assert(reloaded.Hidden(key));
    }
    assert(!reloaded.Hidden(1));
}

} // namespace

std::filesystem::path Vulkan::RtAreaSettings::SettingsDirectory() {
    assert(!settings_directory.empty());
    return settings_directory;
}

BbSettings::Values& BbSettings::Get() {
    static Values settings;
    return settings;
}

int main() {
    const ScratchSettings scratch;
    VisibilityPreservesOtherMarks();
    CircularParticleHintPersists();
    VisibilityLimit();
}
