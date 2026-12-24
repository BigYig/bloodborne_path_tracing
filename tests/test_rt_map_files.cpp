// SPDX-License-Identifier: GPL-2.0-or-later
// Map file parsers (gpu/shadps4/video_core/renderer_vulkan/rt_map_files.h): synthetic MSB and
// FLVER files exercise the layouts found in the game's files, plus the transform and the
// malformed-file guards.
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <miniz.h>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_map_files.h"

using namespace Vulkan::RtMapFiles;

namespace {

struct Builder {
    std::vector<uint8_t> bytes;

    size_t Size() const {
        return bytes.size();
    }
    template <class T>
    void Put(T value) {
        const size_t at = bytes.size();
        bytes.resize(at + sizeof(T));
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
    template <class T>
    void PutAt(size_t at, T value) {
        assert(at + sizeof(T) <= bytes.size());
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
    void Utf16(const std::string& text) {
        for (const char c : text) {
            Put(uint16_t(c));
        }
        Put(uint16_t(0));
    }
    void Pad(size_t to) {
        assert(bytes.size() <= to);
        bytes.resize(to);
    }
};

// A one-model, two-part MSBB: MODEL_PARAM_ST, then PARTS_PARAM_ST with a map piece and an
// object (type 1). The part layout matches the probe: name +0x08, type +0x14, model +0x1c,
// position/rotation/scale +0x28/+0x34/+0x40, draw groups +0x4c (0x00000306 in the first
// word, 0x80000000 in the last), entity data offset +0xb0 (the data at +0xc0: entity id
// 2101200 for the object).
std::vector<uint8_t> BuildMsb(const std::array<float, 3>& pos, const std::array<float, 3>& rot,
                              const std::array<float, 3>& scale) {
    Builder b;
    b.Put<uint32_t>(0x2042534du); // "MSB "
    b.Put<uint32_t>(1);
    b.Put<uint64_t>(0x10);

    b.Put<int32_t>(3);
    b.Put<int32_t>(2); // name + 1 entry
    const size_t model_header = b.Size();
    b.Pad(model_header + 3 * 8); // name offset, entry offset, next section

    b.PutAt(model_header, uint64_t(b.Size()));
    b.Utf16("MODEL_PARAM_ST");
    const size_t model_entry = b.Size();
    b.Put<uint64_t>(0); // name offset, patched below
    b.PutAt(model_entry, uint64_t(b.Size() - model_entry));
    b.Utf16("m000010");
    b.PutAt(model_header + 8, uint64_t(model_entry));

    const size_t parts = b.Size();
    b.PutAt(model_header + 16, uint64_t(parts)); // next section
    b.Put<int32_t>(3);
    b.Put<int32_t>(3); // name + 2 entries
    const size_t parts_header = b.Size();
    b.Pad(parts_header + 4 * 8);
    b.PutAt(parts_header, uint64_t(b.Size()));
    b.Utf16("PARTS_PARAM_ST");
    for (int part = 0; part < 2; ++part) {
        const size_t entry = b.Size();
        b.PutAt(parts_header + 8 + size_t(part) * 8, uint64_t(entry));
        b.Pad(entry + 0xd0);
        b.PutAt(entry + 0x00, uint64_t(0xd0)); // description offset (empty)
        b.PutAt(entry + 0x08, uint64_t(0xd0)); // name offset
        b.PutAt(entry + 0x14, int32_t(part));  // 0: map piece, 1: object
        b.PutAt(entry + 0x18, int32_t(part));
        b.PutAt(entry + 0x1c, int32_t(0));
        b.PutAt(entry + 0x28, pos);
        b.PutAt(entry + 0x34, rot);
        b.PutAt(entry + 0x40, scale);
        b.PutAt(entry + 0x4c, uint32_t(0x306));
        b.PutAt(entry + 0x4c + 7 * 4, uint32_t(0x80000000u));
        b.PutAt(entry + 0xb0, uint64_t(0xc0));
        b.PutAt(entry + 0xc0, int32_t(part ? 2101200 : -1));
        b.Utf16("m000010_0000");
    }
    b.PutAt(parts_header + 24, uint64_t(0)); // the last section
    return b.bytes;
}

// An MSBB of one section, EVENT_PARAM_ST: an effect event (type 2), then, with `offset`, a
// map offset event (type 9). The event layout: type +0x0c, base data offset +0x18 (the part
// and point indices), type data offset +0x20 (an effect's id; a map offset's position, then
// its angle).
std::vector<uint8_t> BuildMsbEvents(const std::array<float, 3>* offset) {
    Builder b;
    b.Put<uint32_t>(0x2042534du); // "MSB "
    b.Put<uint32_t>(1);
    b.Put<uint64_t>(0x10);

    const size_t events = offset ? 2 : 1;
    b.Put<int32_t>(3);
    b.Put<int32_t>(int32_t(events + 1)); // name + the entries
    const size_t header = b.Size();
    b.Pad(header + (events + 2) * 8); // name offset, entry offsets, next section (none)
    b.PutAt(header, uint64_t(b.Size()));
    b.Utf16("EVENT_PARAM_ST");
    for (size_t event = 0; event < events; ++event) {
        const size_t entry = b.Size();
        b.PutAt(header + 8 + event * 8, uint64_t(entry));
        b.Pad(entry + 0x40);
        b.PutAt(entry + 0x0c, int32_t(event ? 9 : 2));
        b.PutAt(entry + 0x18, uint64_t(0x28));
        b.PutAt(entry + 0x20, uint64_t(0x30));
        b.PutAt(entry + 0x28, int32_t(-1)); // no part
        b.PutAt(entry + 0x2c, int32_t(-1)); // no point
        if (event) {
            b.PutAt(entry + 0x30, *offset);
            b.PutAt(entry + 0x3c, 0.0f); // the angle
        } else {
            b.PutAt(entry + 0x30, int32_t(120)); // the effect's id
        }
    }
    return b.bytes;
}

// A one-mesh FLVER2: two materials (the mesh uses the second), a triangle-strip face set with
// a restart and a degenerate, a 16-byte vertex (a 4-byte normal whose W byte names the bone,
// then the position), LOD sets to skip, one bone (scale 2, 90 degrees about Y, at x 10).
std::vector<uint8_t> BuildFlver() {
    Builder b;
    b.bytes.assign({'F', 'L', 'V', 'E', 'R', 0, 'L', 0});
    b.Put<int32_t>(0x20014);
    const size_t data_offset_at = b.Size();
    b.Put<int32_t>(0); // data offset, patched
    b.Put<int32_t>(0); // data length
    b.Put<int32_t>(1); // dummies
    b.Put<int32_t>(2); // materials
    b.Put<int32_t>(1); // bones
    b.Put<int32_t>(1); // meshes
    b.Put<int32_t>(1); // vertex buffers
    b.Pad(0x80);
    b.PutAt(0x48, uint8_t(16)); // default index size
    b.PutAt(0x50, int32_t(2));  // face sets
    b.PutAt(0x54, int32_t(1));  // layouts
    b.PutAt(0x58, int32_t(2));  // textures
    b.Pad(0x80 + 0x40); // one dummy

    const size_t materials = b.Size();
    b.Pad(materials + 2 * 0x20);
    const size_t bones = b.Size();
    b.Pad(bones + 0x80);
    b.PutAt(bones + 0x00, std::array<float, 3>{10.0f, 0.0f, 0.0f});
    b.PutAt(bones + 0x10, std::array<float, 3>{0.0f, 1.5707963f, 0.0f});
    b.PutAt(bones + 0x1c, int16_t(-1)); // a root
    b.PutAt(bones + 0x20, std::array<float, 3>{2.0f, 2.0f, 2.0f});

    const size_t mesh = b.Size();
    b.Pad(mesh + 0x30);
    const size_t face_sets = b.Size();
    b.Pad(face_sets + 2 * 0x20);
    const size_t buffers = b.Size();
    b.Pad(buffers + 0x20);
    const size_t layout = b.Size();
    b.Pad(layout + 0x10);
    const size_t textures = b.Size();
    b.Pad(textures + 2 * 0x20);
    // Member arrays and strings live after the sections, reached by offset.
    const size_t members = b.Size();
    b.Pad(members + 2 * 0x14);

    // Strings and index arrays.
    const size_t name0 = b.Size();
    b.Utf16("mat_a");
    const size_t name1 = b.Size();
    b.Utf16("mat_b");
    const size_t path0 = b.Size();
    b.Utf16("N:\\SPRJ\\tex\\m21_00_wall_001_n.tif");
    const size_t type0 = b.Size();
    b.Utf16("g_BumpmapTexture");
    const size_t path1 = b.Size();
    b.Utf16("N:\\SPRJ\\tex\\M21_00_Wall_001_A.tif");
    const size_t type1 = b.Size();
    b.Utf16("g_DiffuseTexture");
    const size_t mesh_sets = b.Size();
    b.Put<int32_t>(0); // face set indices
    b.Put<int32_t>(1);
    const size_t mesh_buffers = b.Size();
    b.Put<int32_t>(0);

    // Materials: the mesh's (index 1) carries both textures. FLVER2 string offsets are i32.
    b.PutAt(materials + 0x00, int32_t(name0));
    b.PutAt(materials + 0x08, int32_t(0));
    b.PutAt(materials + 0x0c, int32_t(0));
    b.PutAt(materials + 0x20, int32_t(name1));
    b.PutAt(materials + 0x28, int32_t(2)); // texture count
    b.PutAt(materials + 0x2c, int32_t(0)); // first texture
    b.PutAt(textures + 0x00, int32_t(path0));
    b.PutAt(textures + 0x04, int32_t(type0));
    b.PutAt(textures + 0x20, int32_t(path1));
    b.PutAt(textures + 0x24, int32_t(type1));

    b.PutAt(mesh + 0x04, int32_t(1)); // material
    b.PutAt(mesh + 0x20, int32_t(2)); // face set count
    b.PutAt(mesh + 0x24, int32_t(mesh_sets));
    b.PutAt(mesh + 0x28, int32_t(1)); // buffer count
    b.PutAt(mesh + 0x2c, int32_t(mesh_buffers));

    // Layout: the normal (4 bytes), then position.
    b.PutAt(layout + 0x00, int32_t(2));
    b.PutAt(layout + 0x0c, int32_t(members));
    b.PutAt(members + 0x04, int32_t(0));    // offset
    b.PutAt(members + 0x08, int32_t(0x11)); // 4 bytes
    b.PutAt(members + 0x0c, int32_t(3));    // normal: its W byte is the bone
    b.PutAt(members + 0x14 + 0x04, int32_t(4));
    b.PutAt(members + 0x14 + 0x08, int32_t(2)); // float3
    b.PutAt(members + 0x14 + 0x0c, int32_t(0)); // position

    // Data: 4 vertices of 16 bytes, a strip 0 1 2 restart 2 2 3 (one triangle each side of
    // the restart, the degenerate dropped), and an 8-index LOD set that must be ignored. The
    // last vertex names bone 5, which does not exist: left in place.
    const size_t data = b.Size();
    b.PutAt(data_offset_at, int32_t(data));
    const float vertices[4][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};
    for (const auto& v : vertices) {
        b.Put<uint32_t>(&v == &vertices[3] ? 0x05beefefu : 0x00beefefu); // normal, W = bone
        b.Put(v[0]);
        b.Put(v[1]);
        b.Put(v[2]);
    }
    const size_t strip = b.Size() - data;
    for (const uint16_t i : {0, 1, 2, 0xffff, 1, 2, 2, 3}) {
        b.Put<uint16_t>(i);
    }
    const size_t lod = b.Size() - data;
    for (const uint16_t i : {0, 1, 2, 0, 1, 2}) {
        b.Put<uint16_t>(i);
    }
    b.PutAt(face_sets + 0x00, uint32_t(0)); // LOD0
    b.PutAt(face_sets + 0x04, uint8_t(1));  // strip
    b.PutAt(face_sets + 0x08, int32_t(8));
    b.PutAt(face_sets + 0x0c, int32_t(strip));
    b.PutAt(face_sets + 0x18, int32_t(16));
    b.PutAt(face_sets + 0x20, uint32_t(0x01000000)); // LOD1: skipped
    b.PutAt(face_sets + 0x28, int32_t(6));
    b.PutAt(face_sets + 0x2c, int32_t(lod));
    b.PutAt(face_sets + 0x38, int32_t(16));

    b.PutAt(buffers + 0x04, int32_t(0));  // layout
    b.PutAt(buffers + 0x08, int32_t(16)); // vertex size
    b.PutAt(buffers + 0x0c, int32_t(4));  // count
    b.PutAt(buffers + 0x1c, int32_t(0));  // offset
    return b.bytes;
}

std::vector<uint8_t> Dcx(const std::vector<uint8_t>& raw) {
    mz_ulong bound = mz_compressBound(mz_ulong(raw.size()));
    std::vector<uint8_t> packed(bound);
    assert(mz_compress(packed.data(), &bound, raw.data(), mz_ulong(raw.size())) == MZ_OK);
    Builder b;
    const auto big = [&](uint32_t value) {
        b.Put<uint8_t>(uint8_t(value >> 24));
        b.Put<uint8_t>(uint8_t(value >> 16));
        b.Put<uint8_t>(uint8_t(value >> 8));
        b.Put<uint8_t>(uint8_t(value));
    };
    b.bytes.assign({'D', 'C', 'X', 0});
    big(0x10000);
    b.bytes.insert(b.bytes.end(), {'D', 'C', 'S', 0});
    big(uint32_t(raw.size()));
    big(uint32_t(bound));
    b.bytes.insert(b.bytes.end(), {'D', 'C', 'P', 0, 'D', 'F', 'L', 'T'});
    b.bytes.insert(b.bytes.end(), {'D', 'C', 'A', 0});
    big(8);
    b.bytes.insert(b.bytes.end(), packed.begin(), packed.begin() + bound);
    return b.bytes;
}

void TestMsb() {
    const auto msb = BuildMsb({10.0f, -5.0f, 2.0f}, {0.0f, 90.0f, 0.0f}, {1.0f, 2.0f, 1.0f});
    std::vector<Part> parts;
    assert(ParseMsbParts(msb, parts));
    assert(parts.size() == 2);
    assert(parts[0].kind == Part::Kind::MapPiece && parts[0].entity_id == -1);
    assert(parts[1].kind == Part::Kind::Object && parts[1].entity_id == 2101200);
    assert(parts[0].model == "m000010");
    assert(parts[0].position[0] == 10.0f && parts[0].scale[1] == 2.0f);
    assert(parts[0].draw_groups[0] == 0x306 && parts[0].draw_groups[7] == 0x80000000u);
    assert(parts[0].draw_groups[1] == 0);

    // Through the DCX round trip.
    std::vector<uint8_t> inflated;
    assert(Inflate(Dcx(msb), inflated));
    assert(inflated == msb);

    // Truncations never crash and fail cleanly.
    for (size_t size = 0; size < msb.size(); size += 7) {
        std::vector<Part> ignored;
        ParseMsbParts(std::span(msb.data(), size), ignored);
    }
    assert(!ParseMsbParts(std::span(msb.data(), 8), parts));
}

void TestMsbMapOffset() {
    // The Hunter's Nightmare's (m34_00_00_00).
    const std::array<float, 3> placed{-500.0f, 1500.0f, -500.0f};
    const auto msb = BuildMsbEvents(&placed);
    std::array<float, 3> offset{1.0f, 2.0f, 3.0f};
    assert(ParseMsbMapOffset(msb, offset));
    assert(offset == placed);

    // A map with no such event, and one with no events at all, lie where their files say.
    offset = {1.0f, 2.0f, 3.0f};
    assert(ParseMsbMapOffset(BuildMsbEvents(nullptr), offset));
    assert(offset == (std::array<float, 3>{}));
    offset = {1.0f, 2.0f, 3.0f};
    assert(ParseMsbMapOffset(BuildMsb({10.0f, -5.0f, 2.0f}, {}, {1.0f, 1.0f, 1.0f}), offset));
    assert(offset == (std::array<float, 3>{}));

    // An offset that is no number is refused, and moves nothing.
    const std::array<float, 3> broken{0.0f, std::nanf(""), 0.0f};
    offset = {1.0f, 2.0f, 3.0f};
    assert(!ParseMsbMapOffset(BuildMsbEvents(&broken), offset));
    assert(offset == (std::array<float, 3>{}));

    // Truncations never crash and fail cleanly.
    for (size_t size = 0; size < msb.size(); ++size) {
        std::array<float, 3> ignored;
        ParseMsbMapOffset(std::span(msb.data(), size), ignored);
    }
    assert(!ParseMsbMapOffset(std::span(msb.data(), 8), offset));
    assert(!ParseMsbMapOffset(std::span(msb.data(), msb.size() - 5), offset)); // in the position
    std::vector<uint8_t> other = msb;
    other[0] = 'X'; // not an MSB
    assert(!ParseMsbMapOffset(other, offset));
}

void TestFlver() {
    const auto flver = BuildFlver();
    std::vector<Mesh> meshes;
    assert(ParseFlverMeshes(flver, meshes));
    assert(meshes.size() == 1);
    const Mesh& mesh = meshes[0];
    // The strip destrips to 0 1 2 alone: the restart's windows are skipped and the windows
    // after it (1 2 2, 2 2 3) are degenerate.
    assert(mesh.positions.size() == 4);
    assert(mesh.indices.size() == 3);
    // The LOD0 strip as stored (its restart included), then the LOD1 set.
    assert((mesh.face_indices == std::vector<uint32_t>{8, 6}));
    assert(mesh.positions[3][0] == 1.0f && mesh.positions[3][1] == 1.0f);
    // Vertex 1 (1, 0, 0) under its bone: scaled to 2, turned to -z, moved to x 10.
    assert(std::abs(mesh.positions[1][0] - 10.0f) < 1e-4f);
    assert(std::abs(mesh.positions[1][1]) < 1e-4f);
    assert(std::abs(mesh.positions[1][2] + 2.0f) < 1e-4f);
    assert(mesh.positions[0][0] == 10.0f); // the origin lands on the bone
    assert(mesh.indices.size() % 3 == 0 && !mesh.indices.empty());
    assert(mesh.indices[0] == 0 && mesh.indices[1] == 1 && mesh.indices[2] == 2);
    assert(mesh.material == "mat_b");
    assert(mesh.diffuse == "m21_00_wall_001_a"); // lower case, no path, no extension

    for (size_t size = 0; size < flver.size(); size += 11) {
        std::vector<Mesh> ignored;
        ParseFlverMeshes(std::span(flver.data(), size), ignored);
    }
}

// A BND4 as the .objbnd files store it: format 0x74 (bits reversed: ids, names, compression
// sizes), 0x24-byte entries, UTF-16 paths.
std::vector<uint8_t> BuildBinder() {
    Builder b;
    b.bytes.assign({'B', 'N', 'D', '4', 0, 0, 0, 0, 0, 0, 1, 0});
    b.Put<int32_t>(2);    // files
    b.Put<int64_t>(0x40); // header size
    b.bytes.insert(b.bytes.end(), {'0', '7', 'D', '7', 'R', '6', 0, 0});
    b.Put<int64_t>(0x24); // entry size
    b.Put<int64_t>(0);    // data start, unused
    b.Put<uint8_t>(1);    // unicode
    b.Put<uint8_t>(0x74); // format
    b.Pad(0x40 + 2 * 0x24);
    const char* names[] = {"N:\\SPRJ\\obj\\O000001.flver", "N:\\SPRJ\\obj\\o000001.anibnd"};
    size_t name_at[2];
    for (int i = 0; i < 2; ++i) {
        name_at[i] = b.Size();
        b.Utf16(names[i]);
    }
    for (int i = 0; i < 2; ++i) {
        const size_t entry = 0x40 + size_t(i) * 0x24;
        const size_t data = b.Size();
        for (int byte = 0; byte < 5 + i; ++byte) {
            b.Put<uint8_t>(uint8_t(0xa0 + i));
        }
        b.PutAt(entry + 0x00, uint8_t(0x40));
        b.PutAt(entry + 0x04, int32_t(-1));
        b.PutAt(entry + 0x08, int64_t(5 + i)); // size
        b.PutAt(entry + 0x10, int64_t(5 + i)); // uncompressed size
        b.PutAt(entry + 0x18, uint32_t(data));
        b.PutAt(entry + 0x1c, int32_t(200 + i)); // id
        b.PutAt(entry + 0x20, int32_t(name_at[i]));
    }
    return b.bytes;
}

void TestBinder() {
    const auto bnd = BuildBinder();
    std::vector<BinderFile> files;
    assert(ParseBinder(bnd, files));
    assert(files.size() == 2);
    assert(files[0].name == "o000001.flver" && files[1].name == "o000001.anibnd");
    assert(files[0].data.size() == 5 && files[0].data[0] == 0xa0);
    assert(files[1].data.size() == 6 && files[1].data[5] == 0xa1);
    for (size_t size = 0; size < bnd.size(); size += 5) {
        std::vector<BinderFile> ignored;
        ParseBinder(std::span(bnd.data(), size), ignored);
    }
    assert(!ParseBinder(std::span(bnd.data(), 0x30), files));
}

// A BTL v2 with three lights: a point (a lamp of the Hunter's Dream), a spot (left out) and a
// nameless point.
std::vector<uint8_t> BuildBtl() {
    Builder b;
    b.Put<int32_t>(2);    // version
    b.Put<int32_t>(2);
    b.Put<int32_t>(3);    // lights
    const size_t names_size_at = b.Size();
    b.Put<int32_t>(0);    // names size, patched
    b.Put<int32_t>(0);
    b.Put<int32_t>(0xc8); // entry size
    b.Pad(0x3c);
    b.Utf16("lamp");
    b.Utf16("spot");
    b.Utf16("");
    b.PutAt(names_size_at, int32_t(b.Size() - 0x3c));
    const size_t base = b.Size();
    b.Pad(base + 3 * 0xc8);
    const auto light = [&](int i, int32_t type, std::array<uint8_t, 3> rgb, float power,
                           std::array<float, 3> position, float radius) {
        const size_t at = base + size_t(i) * 0xc8;
        b.PutAt(at + 0x18, type);
        b.PutAt(at + 0x1c, uint8_t(1));
        b.PutAt(at + 0x1d, rgb);
        b.PutAt(at + 0x20, power);
        b.PutAt(at + 0x38, position);
        b.PutAt(at + 0x54, 2.0f); // the near radius: not the light's
        b.PutAt(at + 0x58, radius);
    };
    light(0, 0, {255, 190, 140}, 2.0f, {-7.25f, -3.27f, -15.04f}, 6.0f);
    light(1, 1, {255, 255, 255}, 12.0f, {1.0f, 2.0f, 3.0f}, 40.0f);
    light(2, 0, {127, 219, 253}, 1.0f, {6.54f, -2.58f, -11.89f}, 5.0f);
    return b.bytes;
}

void TestBtl() {
    const auto btl = BuildBtl();
    std::vector<Light> lights;
    assert(ParseBtl(btl, lights));
    assert(lights.size() == 2); // the spot is left out
    // The game's drawn lamp record for this light: radius 6, colour (2.00 1.11 0.60).
    assert(lights[0].name == "lamp" && lights[0].radius == 6.0f);
    assert(lights[0].position[2] == -15.04f);
    assert(std::abs(lights[0].colour[0] - 2.0f) < 0.005f);
    assert(std::abs(lights[0].colour[1] - 1.11f) < 0.005f);
    assert(std::abs(lights[0].colour[2] - 0.60f) < 0.005f);
    // Its drawn record: colour (0.25 0.74 0.98), radius 5.
    assert(lights[1].name.empty() && lights[1].radius == 5.0f);
    assert(lights[0].entry == 0 && lights[1].entry == 2); // the file's numbering
    assert(std::abs(lights[1].colour[1] - 0.74f) < 0.005f);
    for (size_t size = 0; size < btl.size(); size += 9) {
        std::vector<Light> ignored;
        ParseBtl(std::span(btl.data(), size), ignored);
    }
    assert(!ParseBtl(std::span(btl.data(), 0x40), lights));
}

void TestToWorld() {
    // 90 degrees about Y takes +x to -z, as in the probe's math: x' = x cos + z sin,
    // z' = -x sin + z cos.
    Part part;
    part.position = {100.0f, 0.0f, 0.0f};
    part.rotation = {0.0f, 90.0f, 0.0f};
    part.scale = {2.0f, 1.0f, 1.0f};
    const auto world = ToWorld(part, {1.0f, 0.0f, 0.0f});
    assert(std::abs(world[0] - 100.0f) < 1e-4f);
    assert(std::abs(world[1]) < 1e-4f);
    assert(std::abs(world[2] + 2.0f) < 1e-4f);
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3) {
        // Manual check on the game's files: <msb.dcx> <flver.dcx> prints what the parsers
        // read from them.
        const auto read = [](const char* path) {
            std::vector<uint8_t> raw, out;
            if (FILE* file = std::fopen(path, "rb")) {
                uint8_t chunk[65536];
                for (size_t got; (got = std::fread(chunk, 1, sizeof(chunk), file)) > 0;) {
                    raw.insert(raw.end(), chunk, chunk + got);
                }
                std::fclose(file);
            }
            assert(Inflate(raw, out));
            return out;
        };
        std::vector<Part> parts;
        assert(ParseMsbParts(read(argv[1]), parts));
        const auto objects = std::ranges::count_if(
            parts, [](const Part& part) { return part.kind == Part::Kind::Object; });
        std::printf("%s: %zu map pieces, %zu objects\n", argv[1], parts.size() - size_t(objects),
                    size_t(objects));
        // A .btl.dcx: its point lights.
        std::vector<uint8_t> flver = read(argv[2]);
        if (std::string(argv[2]).find(".btl") != std::string::npos) {
            std::vector<Light> lights;
            assert(ParseBtl(flver, lights));
            std::printf("%s: %zu point lights\n", argv[2], lights.size());
            for (const auto& light : lights) {
                std::printf("  (%.2f %.2f %.2f) radius %.2f colour (%.2f %.2f %.2f) %s\n",
                            light.position[0], light.position[1], light.position[2],
                            light.radius, light.colour[0], light.colour[1], light.colour[2],
                            light.name.c_str());
            }
            return 0;
        }
        // An .objbnd.dcx: its first FLVER (the intact object), placed by its bones.
        std::vector<BinderFile> files;
        if (ParseBinder(flver, files)) {
            const auto main = std::ranges::find_if(
                files, [](const BinderFile& file) { return file.name.ends_with(".flver"); });
            assert(main != files.end());
            std::vector<uint8_t> inner;
            assert(Inflate(main->data, inner));
            flver = std::move(inner);
        }
        std::vector<Mesh> meshes;
        assert(ParseFlverMeshes(flver, meshes));
        std::array<float, 3> lo{3e38f, 3e38f, 3e38f}, hi{-3e38f, -3e38f, -3e38f};
        std::printf("%s: %zu meshes:", argv[2], meshes.size());
        for (const auto& mesh : meshes) {
            std::printf(" %zu tris / %zu verts (%s)", mesh.indices.size() / 3,
                        mesh.positions.size(), mesh.diffuse.c_str());
            for (const uint32_t index : mesh.indices) {
                for (size_t i = 0; i < 3; ++i) {
                    lo[i] = std::min(lo[i], mesh.positions[index][i]);
                    hi[i] = std::max(hi[i], mesh.positions[index][i]);
                }
            }
        }
        std::printf("\n  box (%.2f %.2f %.2f)-(%.2f %.2f %.2f)\n", lo[0], lo[1], lo[2], hi[0],
                    hi[1], hi[2]);
        return 0;
    }
    TestMsb();
    TestMsbMapOffset();
    TestFlver();
    TestBinder();
    TestBtl();
    TestToWorld();
    std::printf("rt-map-files-test: ok\n");
    return 0;
}
