// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's moving objects - doors, gates, lifts, swinging cages - named by its own
// map files (docs/RT_SHADOWS.md, "Doors and gates from the game's files"). An MSB object
// placement whose .objbnd holds animations can move; its FLVER meshes' sizes (the face set's
// index count, the vertex count) identify its draws. The geometry cache keeps such a mesh
// cached (traced while the game culls it) and refits it every frame the game draws it, so a
// door follows its swing at once instead of waiting for a re-capture to notice.

#pragma once

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/types.h"

namespace Vulkan {

class RtMovableObjects {
public:
    RtMovableObjects() = default;
    ~RtMovableObjects();

    /// Once a frame: follows the loaded maps (runtime_loaded_maps). A changed set is parsed
    /// again on a worker thread; the old table answers until the new one is ready. `wanted`
    /// false empties the table. Returns true if the table changed in this call.
    bool Pump(bool wanted);

    /// One mesh of an animated object.
    struct Mesh {
        u32 vertices{};    ///< the FLVER mesh's vertex count
        std::string model; ///< "o240104"
        u32 index{};       ///< the mesh's number in the model's FLVER
        u32 lod{};         ///< the face set's detail level (0: the most detailed)
        u32 placements{};  ///< the model's placements in the loaded maps
        bool event{};      ///< a placement has an entity id: events move it (doors, gates, lifts)
        u32 model_id{};    ///< index of the model's placement list (Placed)
    };
    /// The animated object mesh that a draw of `index_count` indices referencing `vertices`
    /// vertices (one instance) belongs to, else null. The draw's referenced range can miss a
    /// few vertices the faces never use; a LOD's faces use fewer.
    [[nodiscard]] const Mesh* Find(u32 index_count, u32 vertices) const;
    /// Face sets this small are left out: a few triangles matter little, and their sizes are
    /// common. A far LOD (1, 2) needs MinFarLodIndices: a small far LOD matches many static map
    /// props near its placements (the vertical lift slack lets a lot through in stacked areas),
    /// each then rebuilt every frame it is drawn. A door that far off moves too little to show,
    /// and the re-check still notices it.
    static constexpr u32 MinIndices = 36, MinFarLodIndices = 192;
    /// Whether a box (a captured mesh's) lies where the map files place `mesh`'s model: within
    /// its reach (its farthest vertex from its origin) of a placement's origin, plus PlacedSlack
    /// across and LiftTravel up or down (a lift rides away from where it is placed). The sizes
    /// alone also match unrelated meshes, such as small props of a map batch.
    [[nodiscard]] bool Placed(const Mesh& mesh, const std::array<float, 3>& min,
                              const std::array<float, 3>& max) const;
    static constexpr float PlacedSlack = 1.0f, LiftTravel = 30.0f;
    [[nodiscard]] bool Empty() const noexcept {
        return table.empty();
    }
    /// A game file by guest path, DCX inflated (also RtPlacedLights). False: missing or corrupt.
    static bool ReadGameFile(const std::string& guest, std::vector<u8>& out);

private:
    struct Placement {
        std::array<float, 3> origin; ///< the MSB part's position
        float reach;                 ///< m: the model's farthest vertex, scaled
    };
    struct Table {
        std::unordered_map<u32, std::vector<Mesh>> meshes; ///< by face set index count
        std::vector<std::vector<Placement>> models;       ///< by Mesh::model_id
        [[nodiscard]] bool empty() const noexcept {
            return meshes.empty();
        }
    };

    void Worker(std::stop_token stop, std::vector<std::string> maps);

    std::jthread worker;
    std::mutex mutex;
    std::optional<Table> parsed; ///< the worker's result, taken by Pump
    Table table;
    std::vector<std::string> current_maps;
};

/// Which of the maps the game holds the camera stands in (docs/RT_SHADOWS.md, "The area
/// follows where the camera stands"). The game's file opens say which maps a load brought in,
/// not where the player is: a warp to a lamp inside Central Yharnam opens only the Forbidden
/// Woods' file (the neighbour to stream in; Yharnam is still in memory). A map's objects (its
/// MSB's placements: lamps, doors, crates, corpses) lie all around a player who is in it and
/// far from one who is not.
class RtStandingMap {
public:
    /// Once a frame: learns the maps the game opens and reads a new one's placements on a
    /// worker thread. runtime_loaded_maps lists only this load's maps, so a map still in
    /// memory from an earlier load is remembered here (the last KnownMaps of them).
    void Pump();
    /// The map (2401 for m24_01) whose objects surround `at`: the one with the most within
    /// Reach, but `current` while it has at least half as many (no flip-flop at a border);
    /// 0 when no known map has MinObjects there.
    [[nodiscard]] u32 At(const std::array<float, 3>& at, u32 current) const;

    static constexpr size_t KnownMaps = 8;
    static constexpr float Reach = 25.0f; ///< m
    static constexpr u32 MinObjects = 6;

private:
    struct Map {
        std::string name; ///< "m24_01_00_01"
        u32 id{};         ///< 2401
        std::vector<std::array<float, 3>> points; ///< its object placements
    };
    std::vector<Map> maps;            ///< known, the least recently opened first
    std::vector<std::string> pending; ///< opened, not read yet
    std::mutex mutex;
    std::optional<Map> parsed; ///< the worker's result, taken by Pump
    bool reading = false;
    std::jthread worker;
};

} // namespace Vulkan
