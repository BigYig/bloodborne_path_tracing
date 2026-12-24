// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// bbport: sprite textures marked in the menu (docs/RT_SHADOWS.md, "Sprite marks"). The game
// draws its mist, smoke, dust, flames and glows with the same few particle shaders; only the
// sprite image they sample tells them apart. A mark names a texture by a fingerprint of its
// contents (Rasterizer::SpriteTextureOf, stable across sessions) and says what every sprite
// drawn with it is. An unmarked sprite stays as drawn, or takes the light around it when it
// covers what is behind it (RtBounce::Options::light_sprites, ParticleLightMode).
// - Mist: the volumetric fog stands in for the sprite. Fog forms where it floats, by its alpha
//   times the mark's fog amount, and the sprite is left out of the picture.
// - Relit: the sprite keeps its shape and is multiplied by the path-traced light around it
//   (smoke the fog cannot stand in for, such as a thin column). It can leave fog of its own
//   and the wind is measured from it.
// - Lit: the sprite is multiplied by the light around it and nothing else (hit smoke, splashes).
// - Kept: the sprite stays as the game draws it, also where unmarked ones are lit.
// - Hint: the sprite's height tells the fog where mist belongs there (RtMistLevels; "Mist at
//   the sprites' level"). It is hidden while that mist runs and drawn as unmarked otherwise.
// Separately from its kind, a texture may be marked Bursts (RtSpriteBursts): its bursts, such as
// the dust of a heavy attack, punch the fog. That mark leaves the sprite's drawing unchanged.
// A light source mark (Lights; RtSpriteLights) makes a texture's sprites emit light; the sprite
// is drawn unchanged. A texture has either a kind or light source marks, not both. A light
// source mark covers every sprite of the texture or only those at one place in one area; a
// place mark overrides the texture-wide mark there.
// Marks made with the older fingerprint (a hash of 64 KB at the texture's address) are re-keyed
// the first time their texture is drawn (Adopt). The marks are saved in rt_sprite_marks.txt next
// to the settings; the particle shaders act on the kinds through Shader::ParticleLight's draw
// mode (RtBounce::ParticleLightMode).

#include <array>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtSpriteMarks {
public:
    /// What a texture is marked (BbSettings' rt_sprite_probe_kind carries the numbers).
    /// 4 is the menu's light source (BbSettings::SpriteLight), which is not a kind.
    enum class Kind : int { None = 0, Mist = 1, Relit = 2, Hint = 3, Lit = 5, Kept = 6 };
    struct Entry {
        u64 key = 0; ///< Rasterizer::SpriteTextureOf's fingerprint
        u32 width = 0, height = 0;
        /// Mist: how much of a fragment's alpha feeds the fog (the sheets are drawn thin, so
        /// this runs above 1). Other kinds: unused.
        float amount = DefaultAmount;
    };
    /// The most marks of a kind: the particle header's amount table holds this many mist
    /// marks (Shader::ParticleLight::MistSlots), and the menu lists as many of each. Lit and
    /// Kept have no such table and may hold more.
    static constexpr u32 Most = 16, MostPlain = 64;
    [[nodiscard]] static constexpr u32 MostOf(Kind kind) noexcept {
        return kind == Kind::Lit || kind == Kind::Kept ? MostPlain : Most;
    }
    static constexpr float DefaultAmount = 3.0f, MaxAmount = 8.0f;

    /// A light source mark.
    struct Light {
        u32 id = 0; ///< unique within the session; the menu refers to marks by it
        u64 key = 0;
        u32 width = 0, height = 0;
        /// True: only sprites within `within` metres of `at` in `area` (the game's map
        /// number). False: every sprite of the texture.
        bool place = false;
        u32 area = 0;
        std::array<float, 3> at{};
        float within = PlaceWithin;
        float intensity = DefaultIntensity; ///< 1 = one of the game's candle lamps
        float reach = DefaultReach;         ///< metres
        std::array<float, 3> colour = DefaultColour; ///< strongest channel 1
        /// Fire size (metres) that intensity and reach apply to. Larger or smaller fires
        /// are scaled from it. 0: no scaling.
        float size = 0.0f;
    };
    static constexpr u32 MostLights = 32;
    static constexpr float DefaultIntensity = 2.0f, MaxIntensity = 64.0f;
    static constexpr float DefaultReach = 6.0f, MaxReach = 40.0f;
    static constexpr float PlaceWithin = 1.0f, MaxSize = 20.0f;
    /// The tint of the game's own candle lamps.
    static constexpr std::array<float, 3> DefaultColour{1.0f, 0.56f, 0.36f};

    RtSpriteMarks();

    [[nodiscard]] Kind KindOf(u64 key) const noexcept;
    /// A mist mark's place in Mists() (its slot in the particle header's amount table), -1
    /// when the texture is not marked mist.
    [[nodiscard]] int MistSlot(u64 key) const noexcept;
    /// Marks a texture (replacing any mark it had); Kind::None unmarks it. Saved, and
    /// published to the menu.
    void Mark(Kind kind, u64 key, u32 width, u32 height);
    /// A mist mark's fog amount (live; saved when asked).
    void SetAmount(u64 key, float amount, bool save);
    /// The texture's bursts punch the fog.
    [[nodiscard]] bool Bursts(u64 key) const noexcept;
    /// Marks a texture's bursts as punching the fog, or (`on` false) takes that mark away.
    /// Saved, and published to the menu.
    void MarkBursts(u64 key, bool on, u32 width, u32 height);
    /// Visibility is independent of how a sprite contributes to lighting and fog.
    [[nodiscard]] bool Hidden(u64 key) const noexcept;
    void MarkHidden(u64 key, bool on, u32 width, u32 height);
    [[nodiscard]] const std::vector<Light>& Lights() const noexcept {
        return lights;
    }
    /// Whether the texture has any light source mark.
    [[nodiscard]] bool LightTexture(u64 key) const noexcept;
    /// The texture-wide light source mark, or null.
    [[nodiscard]] const Light* LightEverywhere(u64 key) const noexcept;
    /// The number of place marks the texture has.
    [[nodiscard]] u32 LightPlaces(u64 key) const noexcept;
    /// The mark that applies to a fire at `at` in `area`: the nearest place mark covering
    /// it, else the texture-wide mark, else null.
    [[nodiscard]] const Light* LightFor(u64 key, u32 area,
                                        const std::array<float, 3>& at) const noexcept;
    /// Adds a light source mark, replacing the texture-wide mark or the place mark at the
    /// same spot, and removes any kind the texture had. Saves. Returns the mark's id, or 0
    /// if the list is full.
    u32 MarkLight(Light mark);
    /// Removes a light source mark by id. Saves.
    void RemoveLight(u32 id);
    /// Updates a light source mark. Saves when `save` is set.
    void SetLight(u32 id, float intensity, float reach, const std::array<float, 3>& colour,
                  float size, bool save);
    /// Moves every mark keyed `old_key` to `key`. Saves if anything moved.
    void Adopt(u64 old_key, u64 key);
    /// The mist marks, in slot order.
    [[nodiscard]] const std::vector<Entry>& Mists() const noexcept {
        return mists;
    }
    [[nodiscard]] const std::vector<Entry>& Relits() const noexcept {
        return relits;
    }

private:
    [[nodiscard]] std::vector<Entry>& List(Kind kind) noexcept {
        switch (kind) {
        case Kind::Mist:
            return mists;
        case Kind::Hint:
            return hints;
        case Kind::Lit:
            return lits;
        case Kind::Kept:
            return kepts;
        default:
            return relits;
        }
    }
    /// Removes the texture's kind, returning whether it had one.
    bool Remove(u64 key);
    void Load();
    void Save() const;
    /// The marks into BbSettings for the menu's lists.
    void Publish() const;

    std::vector<Entry> mists, relits, hints, lits, kepts;
    std::vector<Entry> bursts; ///< the textures whose bursts punch the fog, whatever their kind
    std::vector<Entry> hidden;
    std::vector<Light> lights; ///< in the order they were made
    u32 next_light_id = 1;
};

} // namespace Vulkan
