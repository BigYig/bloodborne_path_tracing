// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: on-screen markers for the lamps path tracing lights the scene with (menu Path
// tracing > Debug > "Show lamps"; docs/RT_SHADOWS.md, "Floating lights"). RtBounce writes them
// every traced frame while the setting is on; the overlay draws them.

#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

namespace BbLampMarkers {

enum State : std::uint8_t {
    Drawn = 0,   ///< the game drew it this frame; traced with its live colour
    Kept = 1,    ///< not drawn by the game now, still traced with its average colour
    Fading = 2,  ///< a carried light the game stopped drawing, fading out
    Dropped = 3, ///< forgotten (not traced) until the game draws it again
    Marked = 4,  ///< a lamp of meshes marked Point light (RtMeshMarks) or a placed light
                 ///< (RtAreaLights), not the game's
};

struct Marker {
    float u = 0.0f, v = 0.0f;  ///< the lamp's position on screen (0-1)
    std::uint32_t slot = 0;    ///< its slot in the lamp table ("lamp N" in the lamp life log)
    std::uint32_t id = 0;      ///< its "id" in the lamp life log
    State state = Drawn;
    bool placed = false;       ///< a light from the map's light files, else an effect's light
    float radius = 0.0f;       ///< m
    float distance = 0.0f;     ///< m from the camera
    float brightness = 0.0f;   ///< the traced colour's strongest channel
    std::uint32_t unseen = 0;  ///< frames since the game last drew it
    std::uint32_t members = 0; ///< Marked: the marked meshes merged into it
    bool user_placed = false;  ///< Marked: a light placed in the menu (Placed lights), not a mark
    std::int32_t placed_id = -1; ///< user_placed: the placed light's menu id (RtAreaLights)
    bool distant = false;      ///< user_placed: a long distance light
    /// user_placed: an area light wholly in front of the camera. [0-3] are its rectangle's
    /// corners on screen, in order round it; [4] is the tip of a stroke out of its lit face.
    bool panel = false;
    float panel_u[5]{}, panel_v[5]{};
    bool beam = false;         ///< user_placed: a beam; it has a window light's slot, not a lamp's
    bool game = false;         ///< one of the game's lamps (not Marked); a right-click picks it
    bool edited = false;       ///< game: a lamp edit applies to it (RtLampMarks)
    bool fill = false;         ///< game: a fill light (by the rule or its edit)
    bool selected = false;     ///< game: the menu's selected lamp (its sliders edit it)
};

struct Shared {
    std::mutex mutex;
    std::vector<Marker> markers;
    std::uint32_t traced = 0, drawn = 0, placed_lights = 0;
    std::uint32_t marked = 0; ///< traced lamps of meshes marked Point light
};

inline Shared& Get() {
    static Shared shared;
    return shared;
}

} // namespace BbLampMarkers
