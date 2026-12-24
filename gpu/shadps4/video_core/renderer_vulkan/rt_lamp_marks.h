// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: edits to the game's own lamps (docs/RT_SHADOWS.md, "Game lamp edits"). A lamp picked
// by its marker ("Show lamps") takes an intensity, a reach and a tint in place of the game's.
// A lamp that stays put is keyed by its world position. A short effect light (a gunshot's
// flash, sparks) appears somewhere new each time and nothing from the game names it, so it is
// keyed by its shape: the colour's hue, its radius and the light shader family that draws it.
// An edit can also cover every lamp alike (one kind of light placed many times, such as item
// pickups): the same hue, radius and family and no brighter, wherever it stands. A carried
// light (a torch) can only be edited that way, having no fixed place. An edit can also
// override whether the lamp is a fill light (docs/RT_SHADOWS.md, "Fill lights") and make a
// sprite light in the lamp's place take the lamp's colour or use its intensity multiplier.
// Saved in rt_lamp_marks.txt next to the settings, like the mesh marks. RtBounce applies them
// when it writes the lamp table.

#pragma once

#include <array>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtLampMarks {
public:
    /// What an edit is kept by, so which lamps take it.
    enum class Key {
        Position, ///< the one lamp standing there
        Effect,   ///< every short effect light of its shape (hue, radius, family)
        Alike,    ///< every lamp of its look (hue, radius, family; no brighter), carried too
    };
    /// What the game draws a lamp with, as far as it tells one kind of lamp from another.
    struct Look {
        /// The colour divided by its strongest channel, and the brightest that channel has
        /// been. A pickup's light pulses and fades in, so its momentary and average colour
        /// wander by more than any band.
        std::array<float, 3> hue{};
        float brightness = 0.0f;
        float radius = 0.0f;   ///< m
        bool family_b = false; ///< the light shader family drawing it
    };
    /// Whether a lamp is a fill light: as the rule finds (RtPlacedLights::Light::fill), or
    /// forced either way.
    enum class Fill : int { Rule, Yes, No };
    struct Edit {
        Key key = Key::Position;
        std::array<float, 3> position{}; ///< Position: the game's lamp position (world m)
        /// Effect, Alike: the lamp's look when it was edited (Effect ignores the brightness,
        /// since a flash ramps).
        Look look;
        float intensity = 1.0f;          ///< times the game's colour (diffuse and specular)
        float reach = 0.0f;              ///< m, the lamp's radius in place of the game's; 0: the game's
        std::array<float, 3> tint{1.0f, 1.0f, 1.0f}; ///< times the game's colour per channel
        /// Alike: the game's dimming with distance is left out. The game lowers an item
        /// pickup's light as the player walks away (gone at about 22 m); every such lamp keeps
        /// the edited lamp's brightest (look.brightness) times the light's own pulse.
        bool steady = false;
        Fill fill = Fill::Rule; ///< Position, Alike
        /// Position, Alike: a sprite light that replaces the lamp shines in the lamp's colour
        /// (its hue times the tint), not its mark's.
        bool keep_colour = false;
        /// Position, Alike: apply the lamp edit's intensity multiplier to its replacing sprite light.
        bool keep_intensity = false;

        [[nodiscard]] float SpriteIntensity(float marked) const {
            return keep_intensity ? marked * intensity : marked;
        }
        // Seed a sprite mark with the multiplier only when it will not be applied live.
        [[nodiscard]] float MarkIntensityScale() const {
            return keep_intensity ? 1.0f : intensity;
        }
    };
    /// A lamp within this (m) of an edit's position takes it; matches the lamp table's own
    /// "same lamp" distance (RtBounce).
    static constexpr float Match = 0.3f;
    /// An effect light takes an edit of the same family whose hue is within this per channel
    /// and whose radius is within RadiusBand of its own. A flash keeps its hue while its
    /// brightness ramps, but its radius flickers.
    static constexpr float HueMatch = 0.1f;
    static constexpr float RadiusBand = 0.6f; ///< radius / edit's radius within [1 - x, 1 + x]
    /// A lamp is like an Alike edit's when its hue is within HueMatch, its radius within
    /// AlikeRadiusBand of the edit's and it has been no brighter than the edit's lamp by more
    /// than AlikeBrightnessLimit, drawn by the same family. There is no lower limit: a lamp
    /// fading in has not reached its brightest yet, and must take the edit from its first draw.
    static constexpr float AlikeRadiusBand = 0.1f;
    static constexpr float AlikeBrightnessLimit = 1.2f; ///< times the edit's brightness

    RtLampMarks();

    /// The hue of a colour: divided by its strongest channel (black stays black).
    static std::array<float, 3> Hue(const std::array<float, 3>& colour);
    /// Whether a light has an effect edit's shape / a lamp has an Alike edit's look.
    static bool SameShape(const Look& light, const Look& edited);
    static bool Alike(const Look& lamp, const Look& edited);
    /// The position edit for a lamp at this position (the nearest within Match), else -1.
    [[nodiscard]] int Find(const std::array<float, 3>& position) const;
    /// The effect edit for a light of this shape (the nearest hue), else -1.
    [[nodiscard]] int FindEffect(const Look& look) const {
        return FindByLook(Key::Effect, look);
    }
    /// The Alike edit for a lamp of this look (the nearest hue), else -1.
    [[nodiscard]] int FindAlike(const Look& look) const {
        return FindByLook(Key::Alike, look);
    }
    [[nodiscard]] const Edit& At(int index) const {
        return edits[size_t(index)];
    }
    /// The edit at this position / of this shape / of this look, made with the defaults when
    /// there is none (its index).
    int Ensure(const std::array<float, 3>& position);
    int EnsureEffect(const Look& look) {
        return EnsureByLook(Key::Effect, look);
    }
    int EnsureAlike(const Look& look) {
        return EnsureByLook(Key::Alike, look);
    }
    /// Changes the edit's values (live; Save writes the file).
    void Set(int index, float intensity, float reach, const std::array<float, 3>& tint,
             bool steady, Fill fill, bool keep_colour, bool keep_intensity);
    void Remove(int index);
    void Save() const;
    /// Changes whenever the table does (callers cache their lookups by it).
    [[nodiscard]] u32 Version() const noexcept {
        return version;
    }
    [[nodiscard]] size_t Size() const noexcept {
        return edits.size();
    }
    [[nodiscard]] bool AnyEffect() const noexcept {
        return Count(Key::Effect) > 0;
    }
    [[nodiscard]] bool AnyAlike() const noexcept {
        return Count(Key::Alike) > 0;
    }

private:
    void Load();
    [[nodiscard]] u32 Count(Key key) const noexcept {
        return counts[size_t(key)];
    }
    /// The edit of this key (Effect or Alike) nearest in hue to the look among those it
    /// matches (SameShape or Alike), else -1; Ensure makes it with the defaults when there is
    /// none.
    [[nodiscard]] int FindByLook(Key key, const Look& look) const;
    int EnsureByLook(Key key, const Look& look);
    int Add(const Edit& edit);

    std::vector<Edit> edits;
    u32 version = 1;
    std::array<u32, 3> counts{}; ///< edits of each Key
};

} // namespace Vulkan
