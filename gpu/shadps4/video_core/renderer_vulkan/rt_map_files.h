// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: parsers for the game's own map files. The MSB lists every placement and the loose
// FLVERs hold the meshes; both live under dvdroot_ps4/map/. No Vulkan here.
// tests/test_rt_map_files.cpp covers the formats with synthetic files.

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Vulkan::RtMapFiles {

/// Inflates a DCX (zlib in Bloodborne) into `out`; data without the magic is copied unchanged.
/// Returns false if truncated or corrupt.
bool Inflate(std::span<const uint8_t> data, std::vector<uint8_t>& out);

/// The first `most` bytes of what Inflate gives. `data` may be only the start of the file; the
/// result then ends where that input runs out. Returns false if malformed.
bool InflateHead(std::span<const uint8_t> data, size_t most, std::vector<uint8_t>& out);

/// One map-piece or object placement (MSBB PARTS_PARAM_ST, types 0 and 1). Rotation is Euler
/// degrees applied Z, then X, then Y; this matches the placements captured from the game.
struct Part {
    enum class Kind : uint8_t { MapPiece, Object };
    Kind kind = Kind::MapPiece;
    /// "m000010" -> map/<map>/<map>_000010.flver.dcx; "o240031" -> obj/o240031.objbnd.dcx
    std::string model;
    std::array<float, 3> position{}, rotation{}, scale{};
    /// The collision areas the game draws the piece from: bit k is the collision whose own
    /// group is k (h0000kk in the Hunter's Dream). Variants of one place differ only here, and
    /// the game draws one of them, never both.
    std::array<uint32_t, 8> draw_groups{};
    /// The handle event scripts use (objects only; -1: none). Events open, break, light and
    /// swap the objects they hold.
    int32_t entity_id = -1;
};

/// The map-piece and object placements of an MSBB. Returns false if not an MSB or malformed.
bool ParseMsbParts(std::span<const uint8_t> msb, std::vector<Part>& out);

/// Where an MSBB's items lie: the position of the part each treasure event (EVENT_PARAM_ST
/// type 4) is on, most of them corpses. Returns false if not an MSB or malformed.
bool ParseMsbTreasures(std::span<const uint8_t> msb, std::vector<std::array<float, 3>>& out);

/// One effect the map places by itself (EVENT_PARAM_ST type 2: fog banks, drips, torches,
/// bonfires): the effect's id and where it stands (its point's position, else its part's).
struct Effect {
    int32_t id = 0;
    std::array<float, 3> position{};
};

/// The effect events of an MSBB. Returns false if not an MSB or malformed.
bool ParseMsbEffects(std::span<const uint8_t> msb, std::vector<Effect>& out);

/// Where an MSBB places its map (EVENT_PARAM_ST type 9, the map offset; zero if none). The
/// map's light file (BTL) holds its lights relative to it. Its angle is 0 in every map of the
/// game and is not read. Returns false if not an MSB or malformed.
bool ParseMsbMapOffset(std::span<const uint8_t> msb, std::array<float, 3>& out);

/// One file of a BND4 binder (an .objbnd holds the object's FLVER, its broken variant
/// "<model>_1.flver", collision .hkx and animations .anibnd).
struct BinderFile {
    std::string name;              ///< basename, lower case ("o240031.flver")
    std::span<const uint8_t> data; ///< as stored (DCX if compressed; Inflate it)
};

/// The files of a little-endian BND4. Returns false if not one or malformed.
bool ParseBinder(std::span<const uint8_t> bnd, std::vector<BinderFile>& out);

/// One FLVER mesh's highest-detail face set as a triangle list over its own vertices.
struct Mesh {
    /// Model space. A rigid mesh's vertices are moved by the bind pose of the bone each names
    /// (an object's gate wings, a prop's parts); a skinned mesh's are stored that way already.
    std::vector<std::array<float, 3>> positions;
    std::vector<uint32_t> indices;               ///< LOD0 triangles (strips converted to lists)
    /// The index count of every face set as stored, most detailed first (LOD0, then the LODs
    /// by their flags). It equals the index count of the game's draw of the mesh at that
    /// detail; RtMovableObjects matches draws by it. A strip's count includes its restarts.
    std::vector<uint32_t> face_indices;
    std::string material;                        ///< FLVER material name
    std::string mtd;     ///< MTD basename, lower case ("m[arsn]_l.mtd"; "m_sky..." = skybox)
    std::string diffuse; ///< g_DiffuseTexture basename, lower case, no extension ("": none)
};

/// The meshes of a FLVER2 (version 0x20013/0x20014 in Bloodborne, little-endian). Returns false
/// if not a FLVER or malformed; a stub FLVER (the "..9" LOD models) gives no meshes and true.
bool ParseFlverMeshes(std::span<const uint8_t> flver, std::vector<Mesh>& out);

/// A dummy point of a model: where the game attaches effects (a lantern's glow, a candle's
/// flame), told apart by its reference id. Model space, its bone's bind pose applied.
struct Dummy {
    int16_t reference = 0;
    std::array<float, 3> position{};
};

/// The dummy points of a FLVER2. The file may end after its bones (FlverHeadSize). Returns
/// false if not a FLVER or cut short of its dummy points.
bool ParseFlverDummies(std::span<const uint8_t> flver, std::vector<Dummy>& out);

/// The size of a FLVER2 up to the end of its bones, read from its first 0x20 bytes; 0 if not
/// a FLVER.
size_t FlverHeadSize(std::span<const uint8_t> flver);

/// One placed point light of a BTL, in the units of the game's lamp records (position, radius
/// and colour match the lamps the game draws).
struct Light {
    std::array<float, 3> position{};
    float radius = 0.0f;              ///< where the light ends (k = 1 / radius^2)
    std::array<float, 3> colour{};    ///< diffuse: (rgb / 255)^2 * power
    std::string name;                 ///< the map editor's name ("" for many)
    uint32_t entry = 0;               ///< index in the file (spot and directional lights counted)
};

/// The point lights of a Bloodborne BTL (version 2). Spot and directional lights are left out
/// (the RT lamps are points; the directional one is the moon). Returns false if not a BTL or
/// malformed.
bool ParseBtl(std::span<const uint8_t> btl, std::vector<Light>& out);

/// Applies the part's transform to `local`: scale, rotation (Z, X, Y), translation.
std::array<float, 3> ToWorld(const Part& part, const std::array<float, 3>& local);

} // namespace Vulkan::RtMapFiles
