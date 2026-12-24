// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_map_files.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <numbers>

#include <miniz.h>

namespace Vulkan::RtMapFiles {

namespace {

/// Bounds-checked little-endian reads: a malformed file fails the parse, never overruns.
struct Reader {
    std::span<const uint8_t> data;

    bool Has(size_t offset, size_t size) const {
        return offset <= data.size() && size <= data.size() - offset;
    }
    template <class T>
    bool Read(size_t offset, T& out) const {
        if (!Has(offset, sizeof(T))) {
            return false;
        }
        std::memcpy(&out, data.data() + offset, sizeof(T));
        return true;
    }
    /// UTF-16LE string at `offset`, ASCII characters kept, until a NUL or the end.
    bool String(size_t offset, std::string& out) const {
        out.clear();
        for (; Has(offset, 2); offset += 2) {
            const uint16_t c = uint16_t(data[offset]) | uint16_t(data[offset + 1]) << 8;
            if (!c) {
                return true;
            }
            out.push_back(c < 0x80 ? char(c) : '?');
        }
        return false;
    }
};

uint32_t BigEndian(std::span<const uint8_t> data, size_t offset) {
    return uint32_t(data[offset]) << 24 | uint32_t(data[offset + 1]) << 16 |
           uint32_t(data[offset + 2]) << 8 | uint32_t(data[offset + 3]);
}

} // namespace

bool Inflate(std::span<const uint8_t> data, std::vector<uint8_t>& out) {
    if (data.size() < 4 || std::memcmp(data.data(), "DCX\0", 4) != 0) {
        out.assign(data.begin(), data.end());
        return true;
    }
    // DCX: big-endian; "DCS" holds the sizes, the zlib stream follows the "DCA" header.
    size_t dcs = 0, dca = 0;
    for (size_t i = 4; i + 8 <= data.size() && (!dcs || !dca); i += 4) {
        if (!std::memcmp(data.data() + i, "DCS\0", 4)) {
            dcs = i;
        } else if (!std::memcmp(data.data() + i, "DCA\0", 4)) {
            dca = i;
        }
    }
    if (!dcs || !dca || dcs + 12 > data.size() || dca + 8 > data.size()) {
        return false;
    }
    const uint64_t uncompressed = BigEndian(data, dcs + 4);
    const uint64_t compressed = BigEndian(data, dcs + 8);
    const uint64_t start = dca + BigEndian(data, dca + 4);
    if (start > data.size() || compressed > data.size() - start ||
        uncompressed > (1ull << 31)) {
        return false;
    }
    out.resize(uncompressed);
    mz_ulong out_size = mz_ulong(uncompressed);
    if (mz_uncompress(out.data(), &out_size, data.data() + start, mz_ulong(compressed)) !=
            MZ_OK ||
        out_size != uncompressed) {
        return false;
    }
    return true;
}

bool InflateHead(std::span<const uint8_t> data, size_t most, std::vector<uint8_t>& out) {
    if (data.size() < 4 || std::memcmp(data.data(), "DCX\0", 4) != 0) {
        out.assign(data.begin(), data.begin() + std::min(most, data.size()));
        return true;
    }
    size_t dcs = 0, dca = 0;
    for (size_t i = 4; i + 8 <= data.size() && (!dcs || !dca); i += 4) {
        if (!std::memcmp(data.data() + i, "DCS\0", 4)) {
            dcs = i;
        } else if (!std::memcmp(data.data() + i, "DCA\0", 4)) {
            dca = i;
        }
    }
    if (!dcs || !dca || dcs + 12 > data.size() || dca + 8 > data.size()) {
        return false;
    }
    const size_t uncompressed = BigEndian(data, dcs + 4);
    const size_t start = dca + BigEndian(data, dca + 4);
    if (start > data.size()) {
        return false;
    }
    out.resize(std::min(most, uncompressed));
    size_t in_size = data.size() - start, out_size = out.size();
    tinfl_decompressor inflator;
    tinfl_init(&inflator);
    // More input may follow `data`: running out of it is no error here.
    const tinfl_status status = tinfl_decompress(
        &inflator, data.data() + start, &in_size, out.data(), out.data(), &out_size,
        TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF |
            TINFL_FLAG_HAS_MORE_INPUT);
    if (status < TINFL_STATUS_DONE) {
        return false;
    }
    out.resize(out_size);
    return true;
}

// MSBB: a 16-byte header, then sections of i32 version, i32 offset count,
// i64 name offset, count-1 i64 entry offsets, i64 next section (0: the last). A part entry:
// +0x08 i64 name offset, +0x14 i32 type (0 = map piece, 1 = object), +0x1c i32 model index,
// +0x28 float3 position, +0x34 rotation (degrees), +0x40 scale, +0x4c u32[8] draw groups,
// +0xb0 i64 entity data offset (from the entry; its +0x00 is the i32 entity id). A model
// entry: +0x00 i64 name offset.
bool ParseMsbParts(std::span<const uint8_t> msb, std::vector<Part>& out) {
    const Reader r{msb};
    out.clear();
    if (msb.size() < 0x20 || std::memcmp(msb.data(), "MSB ", 4) != 0) {
        return false;
    }
    std::vector<std::string> models;
    uint64_t pos = 0x10;
    for (int section = 0; section < 64; ++section) {
        int32_t version = 0, count = 0;
        int64_t name_offset = 0;
        if (!r.Read(pos, version) || !r.Read(pos + 4, count) || !r.Read(pos + 8, name_offset) ||
            count < 1 || !r.Has(pos + 16, size_t(count) * 8)) {
            return false;
        }
        std::string name;
        if (!r.String(size_t(name_offset), name)) {
            return false;
        }
        int64_t next = 0;
        if (!r.Read(pos + 16 + size_t(count - 1) * 8, next)) {
            return false;
        }
        for (int i = 0; i + 1 < count; ++i) {
            int64_t entry = 0;
            if (!r.Read(pos + 16 + size_t(i) * 8, entry) || entry < 0) {
                return false;
            }
            const size_t at = size_t(entry);
            if (name == "MODEL_PARAM_ST") {
                int64_t model_name = 0;
                std::string model;
                if (!r.Read(at, model_name) || !r.String(at + size_t(model_name), model)) {
                    return false;
                }
                models.push_back(std::move(model));
            } else if (name == "PARTS_PARAM_ST") {
                int32_t type = 0, model_index = 0;
                Part part;
                if (!r.Read(at + 0x14, type) || !r.Read(at + 0x1c, model_index) ||
                    !r.Read(at + 0x28, part.position) || !r.Read(at + 0x34, part.rotation) ||
                    !r.Read(at + 0x40, part.scale) || !r.Read(at + 0x4c, part.draw_groups)) {
                    return false;
                }
                if (type != 0 && type != 1) {
                    continue; // enemies, players, collisions, navmeshes: left to the capture
                }
                if (model_index < 0 || size_t(model_index) >= models.size()) {
                    continue;
                }
                if (type == 1) {
                    part.kind = Part::Kind::Object;
                    int64_t entity = 0;
                    if (!r.Read(at + 0xb0, entity) || entity <= 0 ||
                        !r.Read(at + size_t(entity), part.entity_id)) {
                        return false;
                    }
                }
                part.model = models[size_t(model_index)];
                out.push_back(std::move(part));
            }
        }
        if (!next) {
            return true;
        }
        pos = uint64_t(next);
    }
    return false;
}

bool ParseMsbTreasures(std::span<const uint8_t> msb, std::vector<std::array<float, 3>>& out) {
    constexpr int32_t TreasureEvent = 4;
    const Reader r{msb};
    out.clear();
    if (msb.size() < 0x20 || std::memcmp(msb.data(), "MSB ", 4) != 0) {
        return false;
    }
    std::vector<std::array<float, 3>> parts;
    std::vector<int32_t> treasure_parts;
    uint64_t pos = 0x10;
    for (int section = 0; section < 64; ++section) {
        int32_t version = 0, count = 0;
        int64_t name_offset = 0, next = 0;
        std::string name;
        if (!r.Read(pos, version) || !r.Read(pos + 4, count) || !r.Read(pos + 8, name_offset) ||
            count < 1 || !r.Has(pos + 16, size_t(count) * 8) ||
            !r.String(size_t(name_offset), name) ||
            !r.Read(pos + 16 + size_t(count - 1) * 8, next)) {
            return false;
        }
        for (int i = 0; i + 1 < count; ++i) {
            int64_t entry = 0;
            if (!r.Read(pos + 16 + size_t(i) * 8, entry) || entry < 0) {
                return false;
            }
            const size_t at = size_t(entry);
            if (name == "PARTS_PARAM_ST") {
                if (!r.Read(at + 0x28, parts.emplace_back())) {
                    return false;
                }
            } else if (name == "EVENT_PARAM_ST") {
                int32_t type = 0, part = -1;
                int64_t data = 0;
                if (!r.Read(at + 0xc, type) || !r.Read(at + 0x20, data)) {
                    return false;
                }
                // The treasure's data: two zero words, then the part it lies on.
                if (type == TreasureEvent && data > 0 && r.Read(at + size_t(data) + 8, part)) {
                    treasure_parts.push_back(part);
                }
            }
        }
        if (!next) {
            for (const int32_t part : treasure_parts) {
                if (part >= 0 && size_t(part) < parts.size()) {
                    out.push_back(parts[size_t(part)]);
                }
            }
            return true;
        }
        pos = uint64_t(next);
    }
    return false;
}

// A point entry (POINT_PARAM_ST): +0x14 float3 position. An event entry: +0x0c i32 type,
// +0x18 i64 base data offset (its +0x00 the i32 part index, +0x04 the i32 point index), +0x20
// i64 type data offset (an effect's +0x00 is the i32 effect id).
bool ParseMsbEffects(std::span<const uint8_t> msb, std::vector<Effect>& out) {
    constexpr int32_t EffectEvent = 2;
    const Reader r{msb};
    out.clear();
    if (msb.size() < 0x20 || std::memcmp(msb.data(), "MSB ", 4) != 0) {
        return false;
    }
    struct Event {
        int32_t id, part, point;
    };
    std::vector<std::array<float, 3>> parts, points;
    std::vector<Event> events;
    uint64_t pos = 0x10;
    for (int section = 0; section < 64; ++section) {
        int32_t version = 0, count = 0;
        int64_t name_offset = 0, next = 0;
        std::string name;
        if (!r.Read(pos, version) || !r.Read(pos + 4, count) || !r.Read(pos + 8, name_offset) ||
            count < 1 || !r.Has(pos + 16, size_t(count) * 8) ||
            !r.String(size_t(name_offset), name) ||
            !r.Read(pos + 16 + size_t(count - 1) * 8, next)) {
            return false;
        }
        for (int i = 0; i + 1 < count; ++i) {
            int64_t entry = 0;
            if (!r.Read(pos + 16 + size_t(i) * 8, entry) || entry < 0) {
                return false;
            }
            const size_t at = size_t(entry);
            if (name == "PARTS_PARAM_ST") {
                if (!r.Read(at + 0x28, parts.emplace_back())) {
                    return false;
                }
            } else if (name == "POINT_PARAM_ST") {
                if (!r.Read(at + 0x14, points.emplace_back())) {
                    return false;
                }
            } else if (name == "EVENT_PARAM_ST") {
                int32_t type = 0;
                int64_t base = 0, data = 0;
                if (!r.Read(at + 0xc, type) || !r.Read(at + 0x18, base) ||
                    !r.Read(at + 0x20, data)) {
                    return false;
                }
                Event event{};
                if (type == EffectEvent && base > 0 && data > 0 &&
                    r.Read(at + size_t(base), event.part) &&
                    r.Read(at + size_t(base) + 4, event.point) &&
                    r.Read(at + size_t(data), event.id)) {
                    events.push_back(event);
                }
            }
        }
        if (!next) {
            for (const Event& event : events) {
                if (event.point >= 0 && size_t(event.point) < points.size()) {
                    out.push_back({event.id, points[size_t(event.point)]});
                } else if (event.part >= 0 && size_t(event.part) < parts.size()) {
                    out.push_back({event.id, parts[size_t(event.part)]});
                }
            }
            return true;
        }
        pos = uint64_t(next);
    }
    return false;
}

// A map offset event's type data: +0x00 float3 position, +0x0c float angle (degrees).
bool ParseMsbMapOffset(std::span<const uint8_t> msb, std::array<float, 3>& out) {
    constexpr int32_t MapOffsetEvent = 9;
    const Reader r{msb};
    out = {};
    if (msb.size() < 0x20 || std::memcmp(msb.data(), "MSB ", 4) != 0) {
        return false;
    }
    uint64_t pos = 0x10;
    for (int section = 0; section < 64; ++section) {
        int32_t version = 0, count = 0;
        int64_t name_offset = 0, next = 0;
        std::string name;
        if (!r.Read(pos, version) || !r.Read(pos + 4, count) || !r.Read(pos + 8, name_offset) ||
            count < 1 || !r.Has(pos + 16, size_t(count) * 8) ||
            !r.String(size_t(name_offset), name) ||
            !r.Read(pos + 16 + size_t(count - 1) * 8, next)) {
            return false;
        }
        for (int i = 0; name == "EVENT_PARAM_ST" && i + 1 < count; ++i) {
            int64_t entry = 0, data = 0;
            int32_t type = 0;
            if (!r.Read(pos + 16 + size_t(i) * 8, entry) || entry < 0 ||
                !r.Read(size_t(entry) + 0xc, type) || !r.Read(size_t(entry) + 0x20, data)) {
                return false;
            }
            if (type == MapOffsetEvent && data > 0) {
                std::array<float, 3> offset{};
                if (!r.Read(size_t(entry) + size_t(data), offset) ||
                    !std::ranges::all_of(offset, [](float v) { return std::isfinite(v); })) {
                    return false;
                }
                out = offset;
                return true;
            }
        }
        if (!next) {
            return true;
        }
        pos = uint64_t(next);
    }
    return false;
}

namespace {

/// The file name of a game path, lower case ("N:\SPRJ\...\O240031.flver" -> "o240031.flver").
std::string Basename(std::string path) {
    const size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) {
        path.erase(0, slash + 1);
    }
    for (char& c : path) {
        c = char(std::tolower(static_cast<unsigned char>(c)));
    }
    return path;
}

std::string DiffuseBasename(std::string path) {
    path = Basename(std::move(path));
    const size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) {
        path.erase(dot);
    }
    return path;
}

} // namespace

// BND4 (SoulsFormats' layout, checked against the game's .objbnd files): "BND4", +0x09 u8 big
// endian, +0x0a u8 bit order, +0x0c i32 file count, +0x20 i64 entry size, +0x30 u8 unicode
// names, +0x31 u8 format; entries from +0x40. The format's bits are stored reversed unless
// the bit order byte is 0 (or the raw byte reads as already in order); in order: 0x02 ids,
// 0x0c names, 0x10 64-bit offsets, 0x20 compression (an uncompressed size follows the size).
// An entry: u8 flags, 3 pad, i32 -1, i64 size, [i64 uncompressed size], u32/i64 data offset,
// [i32 id], [i32 name offset].
bool ParseBinder(std::span<const uint8_t> bnd, std::vector<BinderFile>& out) {
    const Reader r{bnd};
    out.clear();
    if (bnd.size() < 0x40 || std::memcmp(bnd.data(), "BND4", 4) != 0 || bnd[0x09] != 0) {
        return false;
    }
    int32_t count = 0;
    int64_t entry_size = 0;
    if (!r.Read(0x0c, count) || !r.Read(0x20, entry_size) || count < 0 || entry_size <= 0) {
        return false;
    }
    const bool unicode = bnd[0x30] != 0;
    uint8_t format = bnd[0x31];
    const bool in_order = bnd[0x0a] == 0 || ((format & 0x01) && !(format & 0x80));
    if (!in_order) {
        uint8_t reversed = 0;
        for (int bit = 0; bit < 8; ++bit) {
            reversed |= uint8_t(((format >> bit) & 1) << (7 - bit));
        }
        format = reversed;
    }
    const size_t fields = 8 + 8 + ((format & 0x20) ? 8 : 0) + ((format & 0x10) ? 8 : 4) +
                          ((format & 0x02) ? 4 : 0) + ((format & 0x0c) ? 4 : 0);
    if (size_t(entry_size) < fields || !r.Has(0x40, size_t(count) * size_t(entry_size))) {
        return false;
    }
    out.reserve(size_t(count));
    for (int32_t i = 0; i < count; ++i) {
        size_t at = 0x40 + size_t(i) * size_t(entry_size) + 8;
        int64_t size = 0;
        if (!r.Read(at, size) || size < 0) {
            return false;
        }
        at += (format & 0x20) ? 16 : 8;
        uint64_t offset = 0;
        if (format & 0x10) {
            if (!r.Read(at, offset)) {
                return false;
            }
            at += 8;
        } else {
            uint32_t offset32 = 0;
            if (!r.Read(at, offset32)) {
                return false;
            }
            offset = offset32;
            at += 4;
        }
        if (format & 0x02) {
            at += 4;
        }
        BinderFile file;
        if (format & 0x0c) {
            int32_t name_offset = 0;
            if (!r.Read(at, name_offset) || name_offset < 0) {
                return false;
            }
            if (unicode) {
                if (!r.String(size_t(name_offset), file.name)) {
                    return false;
                }
            } else {
                for (size_t c = size_t(name_offset);; ++c) {
                    if (c >= bnd.size()) {
                        return false;
                    }
                    if (!bnd[c]) {
                        break;
                    }
                    file.name.push_back(char(bnd[c]));
                }
            }
            file.name = Basename(std::move(file.name));
        }
        if (!r.Has(size_t(offset), size_t(size))) {
            return false;
        }
        file.data = bnd.subspan(size_t(offset), size_t(size));
        out.push_back(std::move(file));
    }
    return true;
}

namespace {

/// A bone's pose in model space.
struct Affine {
    double m[3][4];
    std::array<float, 3> Apply(const std::array<float, 3>& v) const {
        std::array<float, 3> out;
        for (int i = 0; i < 3; ++i) {
            out[size_t(i)] =
                float(m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3]);
        }
        return out;
    }
};

/// The bind poses of the `count` FLVER bones at `pos` (0x80 each): +0x00 float3 translation,
/// +0x10 rotation (radians), +0x1c i16 parent, +0x20 scale. A bone's pose: scale, then
/// rotation X, Z, Y, then translation, then its parent's; this order reproduces the bounding
/// boxes in the FLVER headers. Map pieces' bones are identity. Returns false if malformed.
bool BonePoses(const Reader& r, size_t pos, size_t count, std::vector<Affine>& bones) {
    bones.assign(count, {});
    std::vector<Affine> local(bones.size());
    std::vector<int16_t> parents(bones.size());
    for (size_t b = 0; b < bones.size(); ++b, pos += 0x80) {
        std::array<float, 3> t, rot, s;
        if (!r.Read(pos, t) || !r.Read(pos + 0x10, rot) || !r.Read(pos + 0x1c, parents[b]) ||
            !r.Read(pos + 0x20, s)) {
            return false;
        }
        const double cx = std::cos(rot[0]), sx = std::sin(rot[0]);
        const double cy = std::cos(rot[1]), sy = std::sin(rot[1]);
        const double cz = std::cos(rot[2]), sz = std::sin(rot[2]);
        const double rx[3][3] = {{1, 0, 0}, {0, cx, -sx}, {0, sx, cx}};
        const double ry[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
        const double rz[3][3] = {{cz, -sz, 0}, {sz, cz, 0}, {0, 0, 1}};
        double zx[3][3], yzx[3][3];
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                zx[i][j] = rz[i][0] * rx[0][j] + rz[i][1] * rx[1][j] + rz[i][2] * rx[2][j];
            }
        }
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                yzx[i][j] = ry[i][0] * zx[0][j] + ry[i][1] * zx[1][j] + ry[i][2] * zx[2][j];
            }
        }
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j) {
                local[b].m[i][j] = yzx[i][j] * s[size_t(j)];
            }
            local[b].m[i][3] = t[size_t(i)];
        }
    }
    // World = parent's world after local; a parent chain longer than the bone count is a
    // cycle (malformed).
    for (size_t b = 0; b < bones.size(); ++b) {
        Affine world = local[b];
        int16_t parent = parents[b];
        for (size_t depth = 0; parent >= 0; ++depth) {
            if (size_t(parent) >= bones.size() || depth > bones.size()) {
                return false;
            }
            const Affine& p = local[size_t(parent)];
            Affine next;
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 4; ++j) {
                    next.m[i][j] = p.m[i][0] * world.m[0][j] + p.m[i][1] * world.m[1][j] +
                                   p.m[i][2] * world.m[2][j] + (j == 3 ? p.m[i][3] : 0.0);
                }
            }
            world = next;
            parent = parents[size_t(parent)];
        }
        bones[b] = world;
    }
    return true;
}

} // namespace

// FLVER2: counts at +0x08, sections after +0x80 in order (dummies 0x40,
// materials 0x20, bones 0x80, meshes 0x30, face sets 0x20, vertex buffers 0x20, layouts 0x10 +
// members 0x14, textures 0x20); data offsets relative to the header's data offset.
bool ParseFlverMeshes(std::span<const uint8_t> flver, std::vector<Mesh>& out) {
    const Reader r{flver};
    out.clear();
    if (flver.size() < 0x80 || std::memcmp(flver.data(), "FLVER\0L\0", 8) != 0) {
        return false;
    }
    struct Header {
        int32_t version, data_offset, data_length, dummies, materials, bones, meshes,
            vertex_buffers;
    } h{};
    if (!r.Read(8, h) || h.meshes < 0 || h.materials < 0 || h.bones < 0 || h.dummies < 0 ||
        h.vertex_buffers < 0 || h.data_offset < 0) {
        return false;
    }
    uint8_t default_index_size = 0;
    int32_t face_sets = 0, layouts = 0, textures = 0;
    if (!r.Read(0x48, default_index_size) || !r.Read(0x50, face_sets) ||
        !r.Read(0x54, layouts) || !r.Read(0x58, textures) || face_sets < 0 || layouts < 0 ||
        textures < 0) {
        return false;
    }
    size_t pos = 0x80 + size_t(h.dummies) * 0x40;

    struct Material {
        std::string name, mtd;
        int32_t texture_count, texture_index;
    };
    std::vector<Material> materials(static_cast<size_t>(h.materials));
    for (auto& material : materials) {
        // i32 name offset, i32 MTD offset, i32 texture count, i32 first texture (FLVER2
        // offsets are 32-bit; only the MSB's are 64-bit).
        int32_t name_offset = 0, mtd_offset = 0;
        if (!r.Read(pos, name_offset) || name_offset < 0 ||
            !r.String(size_t(name_offset), material.name) || !r.Read(pos + 4, mtd_offset) ||
            mtd_offset < 0 || !r.String(size_t(mtd_offset), material.mtd)) {
            return false;
        }
        material.mtd = DiffuseBasename(std::move(material.mtd)) +
                       ".mtd"; // basename, lower case, extension restored
        if (!r.Read(pos + 8, material.texture_count) ||
            !r.Read(pos + 12, material.texture_index)) {
            return false;
        }
        pos += 0x20;
    }

    std::vector<Affine> bones;
    if (!BonePoses(r, pos, size_t(h.bones), bones)) {
        return false;
    }
    pos += size_t(h.bones) * 0x80;

    struct FlverMesh {
        uint8_t dynamic; ///< skinned: vertices already in model space
        int32_t material, face_set_count, face_set_offset, buffer_count, buffer_offset;
    };
    std::vector<FlverMesh> meshes(static_cast<size_t>(h.meshes));
    for (auto& mesh : meshes) {
        if (!r.Read(pos, mesh.dynamic) || !r.Read(pos + 0x04, mesh.material) ||
            !r.Read(pos + 0x20, mesh.face_set_count) ||
            !r.Read(pos + 0x24, mesh.face_set_offset) || !r.Read(pos + 0x28, mesh.buffer_count) ||
            !r.Read(pos + 0x2c, mesh.buffer_offset)) {
            return false;
        }
        pos += 0x30;
    }

    struct FaceSet {
        uint32_t flags;
        uint8_t strip;
        int32_t count, offset, index_size;
    };
    std::vector<FaceSet> sets(static_cast<size_t>(face_sets));
    for (auto& set : sets) {
        if (!r.Read(pos, set.flags) || !r.Read(pos + 4, set.strip) ||
            !r.Read(pos + 8, set.count) || !r.Read(pos + 12, set.offset) ||
            !r.Read(pos + 24, set.index_size) || set.count < 0) {
            return false;
        }
        if (!set.index_size) {
            set.index_size = default_index_size;
        }
        if (set.index_size != 16 && set.index_size != 32) {
            return false;
        }
        pos += 0x20;
    }

    struct Buffer {
        int32_t layout, vertex_size, count, offset;
    };
    std::vector<Buffer> buffers(static_cast<size_t>(h.vertex_buffers));
    for (auto& buffer : buffers) {
        if (!r.Read(pos + 4, buffer.layout) || !r.Read(pos + 8, buffer.vertex_size) ||
            !r.Read(pos + 12, buffer.count) || !r.Read(pos + 28, buffer.offset) ||
            buffer.count < 0 || buffer.vertex_size < 12) {
            return false;
        }
        pos += 0x20;
    }

    /// Per layout: the position member's byte offset, or -1; the byte holding a rigid
    /// vertex's bone (the normal's 4th byte), or -1.
    std::vector<int32_t> position_offsets(size_t(layouts), -1);
    std::vector<int32_t> bone_byte_offsets(size_t(layouts), -1);
    for (size_t l = 0; l < position_offsets.size(); ++l) {
        int32_t member_count = 0, members = 0;
        if (!r.Read(pos, member_count) || !r.Read(pos + 12, members) || member_count < 0) {
            return false;
        }
        for (int32_t m = 0; m < member_count; ++m) {
            const size_t at = size_t(members) + size_t(m) * 0x14;
            int32_t struct_offset = 0, type = 0, semantic = 0;
            if (!r.Read(at + 4, struct_offset) || !r.Read(at + 8, type) ||
                !r.Read(at + 12, semantic)) {
                return false;
            }
            if (semantic == 0) { // position (float3)
                position_offsets[l] = struct_offset;
            }
            // A normal stored as 4 bytes (types 0x10, 0x11, 0x13, 0x2f; objects and map pieces
            // use 0x11) holds the vertex's bone in its W byte.
            if (semantic == 3 && (type == 0x10 || type == 0x11 || type == 0x13 || type == 0x2f)) {
                bone_byte_offsets[l] = struct_offset + 3;
            }
        }
        pos += 0x10;
    }

    std::vector<std::pair<std::string, std::string>> texture_list(static_cast<size_t>(textures));
    for (auto& [path, type] : texture_list) {
        int32_t path_offset = 0, type_offset = 0;
        if (!r.Read(pos, path_offset) || !r.Read(pos + 4, type_offset) || path_offset < 0 ||
            type_offset < 0 || !r.String(size_t(path_offset), path) ||
            !r.String(size_t(type_offset), type)) {
            return false;
        }
        pos += 0x20;
    }

    for (const auto& mesh : meshes) {
        // The highest-detail face set: flags 0 (0x01000000/0x02000000 are the LODs).
        const FaceSet* best = nullptr;
        std::vector<std::pair<uint32_t, uint32_t>> face_sets; // flags, index count
        for (int32_t i = 0; i < mesh.face_set_count; ++i) {
            int32_t set_index = 0;
            if (!r.Read(size_t(mesh.face_set_offset) + size_t(i) * 4, set_index) ||
                set_index < 0 || size_t(set_index) >= sets.size()) {
                return false;
            }
            const FaceSet& set = sets[size_t(set_index)];
            if (!best || set.flags < best->flags) {
                best = &set;
            }
            face_sets.emplace_back(set.flags, uint32_t(set.count));
        }
        std::ranges::sort(face_sets);
        // The vertex buffer that carries positions.
        const Buffer* vertices = nullptr;
        int32_t position_offset = -1, bone_byte_offset = -1;
        for (int32_t i = 0; i < mesh.buffer_count; ++i) {
            int32_t buffer_index = 0;
            if (!r.Read(size_t(mesh.buffer_offset) + size_t(i) * 4, buffer_index) ||
                buffer_index < 0 || size_t(buffer_index) >= buffers.size()) {
                return false;
            }
            const Buffer& buffer = buffers[size_t(buffer_index)];
            if (buffer.layout >= 0 && size_t(buffer.layout) < position_offsets.size() &&
                position_offsets[size_t(buffer.layout)] >= 0) {
                vertices = &buffer;
                position_offset = position_offsets[size_t(buffer.layout)];
                bone_byte_offset = bone_byte_offsets[size_t(buffer.layout)];
                break;
            }
        }
        if (!best || !vertices || best->count < 3) {
            continue;
        }

        Mesh result;
        for (const auto& [flags, count] : face_sets) {
            result.face_indices.push_back(count);
        }
        result.positions.resize(size_t(vertices->count));
        const size_t base = size_t(h.data_offset) + size_t(vertices->offset);
        if (!r.Has(base, size_t(vertices->count) * size_t(vertices->vertex_size))) {
            return false;
        }
        const bool rigid = !mesh.dynamic && bone_byte_offset >= 0 && !bones.empty();
        for (int32_t v = 0; v < vertices->count; ++v) {
            const size_t vertex = base + size_t(v) * size_t(vertices->vertex_size);
            auto& position = result.positions[size_t(v)];
            if (!r.Read(vertex + size_t(position_offset), position)) {
                return false;
            }
            uint8_t bone = 0;
            if (rigid && r.Read(vertex + size_t(bone_byte_offset), bone) && bone < bones.size()) {
                position = bones[bone].Apply(position);
            }
        }

        const size_t indices_at = size_t(h.data_offset) + size_t(best->offset);
        const size_t index_bytes = size_t(best->index_size) / 8;
        if (!r.Has(indices_at, size_t(best->count) * index_bytes)) {
            return false;
        }
        const auto index = [&](int32_t i) {
            uint32_t value = 0;
            std::memcpy(&value, flver.data() + indices_at + size_t(i) * index_bytes,
                        index_bytes);
            return value;
        };
        const uint32_t vertex_count = uint32_t(vertices->count);
        if (!best->strip) {
            result.indices.reserve(size_t(best->count));
            for (int32_t i = 0; i + 2 < best->count; i += 3) {
                const uint32_t a = index(i), b = index(i + 1), c = index(i + 2);
                if (a < vertex_count && b < vertex_count && c < vertex_count) {
                    result.indices.insert(result.indices.end(), {a, b, c});
                }
            }
        } else {
            const uint32_t restart = best->index_size == 16 ? 0xffffu : 0xffffffffu;
            bool flip = false;
            for (int32_t i = 0; i + 2 < best->count; ++i) {
                const uint32_t a = index(i), b = index(i + 1), c = index(i + 2);
                if (a == restart || b == restart || c == restart) {
                    flip = c == restart ? flip : false;
                    continue;
                }
                if (a != b && b != c && a != c && a < vertex_count && b < vertex_count &&
                    c < vertex_count) {
                    if (flip) {
                        result.indices.insert(result.indices.end(), {a, c, b});
                    } else {
                        result.indices.insert(result.indices.end(), {a, b, c});
                    }
                }
                flip = !flip;
            }
        }
        if (result.indices.empty()) {
            continue;
        }

        if (mesh.material >= 0 && size_t(mesh.material) < materials.size()) {
            const Material& material = materials[size_t(mesh.material)];
            result.material = material.name;
            result.mtd = material.mtd;
            for (int32_t t = 0; t < material.texture_count; ++t) {
                const size_t at = size_t(material.texture_index) + size_t(t);
                if (at < texture_list.size() && texture_list[at].second == "g_DiffuseTexture") {
                    result.diffuse = DiffuseBasename(texture_list[at].first);
                    break;
                }
            }
        }
        out.push_back(std::move(result));
    }
    return true;
}

// A dummy point (0x40): +0x00 float3 position (in its parent bone's frame), +0x1c i16 reference
// id, +0x1e i16 parent bone.
bool ParseFlverDummies(std::span<const uint8_t> flver, std::vector<Dummy>& out) {
    const Reader r{flver};
    out.clear();
    if (flver.size() < 0x80 || std::memcmp(flver.data(), "FLVER\0L\0", 8) != 0) {
        return false;
    }
    int32_t dummies = 0, materials = 0, bone_count = 0;
    if (!r.Read(0x14, dummies) || !r.Read(0x18, materials) || !r.Read(0x1c, bone_count) ||
        dummies < 0 || materials < 0 || bone_count < 0 ||
        !r.Has(0x80, size_t(dummies) * 0x40)) {
        return false;
    }
    bool posed = false;
    std::vector<Affine> bones;
    for (size_t d = 0; d < size_t(dummies); ++d) {
        const size_t at = 0x80 + d * 0x40;
        Dummy dummy;
        int16_t parent = -1;
        r.Read(at, dummy.position);
        r.Read(at + 0x1c, dummy.reference);
        r.Read(at + 0x1e, parent);
        if (parent >= 0) {
            if (!posed) {
                posed = true;
                // A file cut short of its bones leaves the points in their bones' frames.
                if (!BonePoses(r, 0x80 + size_t(dummies) * 0x40 + size_t(materials) * 0x20,
                               size_t(bone_count), bones)) {
                    bones.clear();
                }
            }
            if (size_t(parent) < bones.size()) {
                dummy.position = bones[size_t(parent)].Apply(dummy.position);
            }
        }
        out.push_back(dummy);
    }
    return true;
}

size_t FlverHeadSize(std::span<const uint8_t> flver) {
    const Reader r{flver};
    int32_t dummies = 0, materials = 0, bones = 0;
    if (flver.size() < 0x20 || std::memcmp(flver.data(), "FLVER\0L\0", 8) != 0 ||
        !r.Read(0x14, dummies) || !r.Read(0x18, materials) || !r.Read(0x1c, bones) ||
        dummies < 0 || materials < 0 || bones < 0) {
        return 0;
    }
    return 0x80 + size_t(dummies) * 0x40 + size_t(materials) * 0x20 + size_t(bones) * 0x80;
}

// BTL v2: +0x00 i32 version 2, +0x08 i32 light count, +0x0c i32 names
// size, +0x14 i32 entry size (0xc8); UTF-16 names from +0x3c, then the entries. An entry:
// +0x18 i32 type (0 point, 1 spot, 2 directional), +0x1d u8[3] diffuse rgb, +0x20 power,
// (+0x24 specular rgb, +0x27 casts shadows, +0x28 specular power: unused), +0x38 float3
// position, +0x58 radius (the far one; +0x54 is a near radius the lamp records do not carry).
bool ParseBtl(std::span<const uint8_t> btl, std::vector<Light>& out) {
    const Reader r{btl};
    out.clear();
    int32_t version = 0, count = 0, names_size = 0, entry_size = 0;
    if (!r.Read(0x00, version) || !r.Read(0x08, count) || !r.Read(0x0c, names_size) ||
        !r.Read(0x14, entry_size) || version != 2 || count < 0 || names_size < 0 ||
        entry_size < 0x5c) {
        return false;
    }
    const size_t base = 0x3c + size_t(names_size);
    if (!r.Has(base, size_t(count) * size_t(entry_size))) {
        return false;
    }
    size_t name_at = 0x3c;
    for (int32_t i = 0; i < count; ++i) {
        std::string name;
        if (name_at < base && r.String(name_at, name)) {
            name_at += 2 * (name.size() + 1);
        }
        const size_t at = base + size_t(i) * size_t(entry_size);
        int32_t type = 0;
        std::array<uint8_t, 3> diffuse{};
        float power = 0.0f;
        Light light;
        if (!r.Read(at + 0x18, type) || !r.Read(at + 0x1d, diffuse) || !r.Read(at + 0x20, power) ||
            !r.Read(at + 0x38, light.position) || !r.Read(at + 0x58, light.radius)) {
            return false;
        }
        if (type != 0 || !(light.radius > 0.0f) || !std::isfinite(light.radius) ||
            !std::isfinite(power) ||
            !std::ranges::all_of(light.position, [](float v) { return std::isfinite(v); })) {
            continue;
        }
        for (size_t c = 0; c < 3; ++c) {
            const float d = diffuse[c] / 255.0f;
            light.colour[c] = d * d * power;
        }
        light.name = std::move(name);
        light.entry = uint32_t(i);
        out.push_back(std::move(light));
    }
    return true;
}

std::array<float, 3> ToWorld(const Part& part, const std::array<float, 3>& local) {
    constexpr double to_radians = std::numbers::pi / 180.0;
    const double rx = part.rotation[0] * to_radians;
    const double ry = part.rotation[1] * to_radians;
    const double rz = part.rotation[2] * to_radians;
    double x = local[0] * part.scale[0];
    double y = local[1] * part.scale[1];
    double z = local[2] * part.scale[2];
    // Z, then X, then Y (matches the placements captured from the game).
    {
        const double c = std::cos(rz), s = std::sin(rz);
        const double nx = c * x - s * y, ny = s * x + c * y;
        x = nx;
        y = ny;
    }
    {
        const double c = std::cos(rx), s = std::sin(rx);
        const double ny = c * y - s * z, nz = s * y + c * z;
        y = ny;
        z = nz;
    }
    {
        const double c = std::cos(ry), s = std::sin(ry);
        const double nx = c * x + s * z, nz = -s * x + c * z;
        x = nx;
        z = nz;
    }
    return {float(x + part.position[0]), float(y + part.position[1]),
            float(z + part.position[2])};
}

} // namespace Vulkan::RtMapFiles
