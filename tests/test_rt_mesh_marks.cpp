// SPDX-License-Identifier: GPL-2.0-or-later
// Mesh marks file (gpu/shadps4/video_core/renderer_vulkan/rt_mesh_marks_file.cpp): an older
// file's marks, the values a placed mesh's mark keeps over its model's, and the file written
// and read back.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_mesh_marks.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_forward_pane.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_glass_coverage.h"

using Vulkan::RtMeshMarks;
using namespace BbSettings;

namespace {

constexpr const char* Window = "at 4efb29f6 2390c887 66 -6160 30846 -16553 -6145 30942 -16516";
constexpr const char* WindowModel = "model 4efb29f6 2390c887 66 108";
constexpr const char* Wall = "at 9da6aacb bb10e440 1751 873 746 6218 1356 904 7095";
constexpr const char* WallModel = "model 9da6aacb bb10e440 1751 2039";
constexpr const char* Candle = "at 11111111 22222222 40 1 2 3 4 5 6";
// The same model under another vertex shader.
constexpr const char* CandleModel = "model 33333333 22222222 40 52";
constexpr const char* Curtain = "at 97f2d384 0f54e5f9 618 -6872 31873 -16872 -6802 31927 -16839";
constexpr const char* CurtainModel = "model 97f2d384 0f54e5f9 618 358";

constexpr u32 Bit(int value) {
    return 1u << value;
}

void Read(RtMeshMarks::MarkMap& marks, const std::string& line, bool older) {
    assert(RtMeshMarks::ReadMark(line.c_str(), older, marks) != nullptr);
}

RtMeshMarks::MarkMap OlderFile() {
    RtMeshMarks::MarkMap marks;
    const std::string shine = "tinted-window 0.10 0.00 shine 1 10.00 100.0 0.517 0.958 1.000 ";
    Read(marks, shine + "285.0 50.0 8.0 1 " + Window + "\n", true);
    Read(marks, shine + "250.0 50.0 20.0 1 " + WindowModel + "\n", true);
    Read(marks, std::string("tinted-window 2.85 0.44 ") + Wall + "\n", true);
    Read(marks, std::string("tinted-window 2.44 0.00 ") + WallModel + "\n", true);
    Read(marks, std::string("point-light 1.00 2.00 ") + Candle + "\n", true);
    Read(marks, std::string("point-light 1.00 3.50 1.00 0.50 0.25 ") + CandleModel + "\n", true);
    Read(marks, std::string("foliage ") + Wall + "\n", true);
    return marks;
}

void TestOlderFile() {
    auto marks = OlderFile();
    assert(marks.size() == 6);
    // A legacy placement states the old fields, with missing ones at their defaults.
    const u32 legacy_window_fields = RtMeshMarks::ValuesOfKind(RtMeshMarks::TintedWindow) &
                                     ~Bit(ShineForceDirection);
    const auto& wall = marks.at(Wall);
    assert(wall.bits == (RtMeshMarks::TintedWindow | RtMeshMarks::Foliage));
    assert(wall.stated == legacy_window_fields);
    assert(wall.values[MarkWindowLight] == 2.85f && wall.values[ShineOn] == 0.0f);
    assert(marks.at(Candle).values[MarkPointG] == MarkDefaults[MarkPointG]);
    assert(marks.at(Candle).stated == RtMeshMarks::ValuesOfKind(RtMeshMarks::PointLight));
    assert(marks.at(WallModel).stated == (Bit(MarkWindowLight) | Bit(MarkWindowDiffusion)));

    assert(RtMeshMarks::FollowModels(marks) == 3);
    assert(marks.at(Window).stated == (Bit(ShineHeading) | Bit(ShineSpread)));
    assert(marks.at(Window).values[ShineHeading] == 285.0f);
    assert(marks.at(Window).values[ShineIntensity] == MarkDefaults[ShineIntensity]);
    assert(marks.at(Wall).stated == (Bit(MarkWindowLight) | Bit(MarkWindowDiffusion)));
    // Its intensity is its model's; a colour that differs stays its own, all three channels.
    assert(marks.at(Candle).stated ==
           (Bit(MarkPointReach) | Bit(MarkPointR) | Bit(MarkPointG) | Bit(MarkPointB)));
    // The models keep all of theirs.
    assert(marks.at(WindowModel).stated == legacy_window_fields);
    assert(RtMeshMarks::Resolve(marks, nullptr, WindowModel, Window).values[ShineForceDirection] ==
           0.0f);
}

void TestWrittenAndReadBack() {
    auto marks = OlderFile();
    RtMeshMarks::FollowModels(marks);
    Read(marks, std::string("cloth 0.45 0.60 ") + CurtainModel + "\n", false);
    Read(marks, std::string("cloth - ") + Curtain + "\n", false);
    Read(marks, std::string("not-metal ") + WallModel + "\n", false);
    Read(marks, std::string("hidden ") + WallModel + "\n", false);
    Read(marks, std::string("hidden ") + Window + "\n", false);
    const char* path = "rt_mesh_marks_test.tmp";
    std::FILE* file = std::fopen(path, "w");
    assert(file != nullptr);
    RtMeshMarks::WriteMarks(file, marks);
    std::fclose(file);

    RtMeshMarks::MarkMap back;
    bool format = false, window = false, hidden_model = false, hidden_placement = false;
    file = std::fopen(path, "r");
    assert(file != nullptr);
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        if (line[0] == '#') {
            continue;
        }
        if (std::strncmp(line, "format ", 7) == 0) {
            format = true;
            continue;
        }
        assert(format);
        hidden_model = hidden_model || std::string(line) == std::string("hidden ") + WallModel + "\n";
        hidden_placement =
            hidden_placement || std::string(line) == std::string("hidden ") + Window + "\n";
        window = window || std::string(line) == std::string("tinted-window - - shine - - - - - "
                                                            "- 285.0 - 8.0 - ") +
                                                    Window + "\n";
        assert(RtMeshMarks::ReadMark(line, false, back) != nullptr);
    }
    std::fclose(file);
    std::remove(path);
    assert(window && hidden_model && hidden_placement);
    assert((back.at(WallModel).bits & (RtMeshMarks::NotMetal | RtMeshMarks::Hidden)) ==
           (RtMeshMarks::NotMetal | RtMeshMarks::Hidden));
    assert(back.at(Window).bits == (RtMeshMarks::TintedWindow | RtMeshMarks::Hidden));
    assert(back.size() == marks.size());
    for (const auto& [key, mark] : marks) {
        const auto& read = back.at(key);
        assert(read.bits == mark.bits && read.stated == mark.stated);
        assert(read.values == mark.values);
    }
}

void TestLines() {
    RtMeshMarks::MarkMap marks;
    // A copy marked with nothing of its own.
    Read(marks, std::string("tinted-window - - ") + Window + "\n", false);
    assert(marks.at(Window).bits == RtMeshMarks::TintedWindow && marks.at(Window).stated == 0);
    // A beam going up: a negative number is not "-".
    Read(marks, std::string("tinted-window - 0.50 shine 1 - - - - - 90.0 -10.0 - 4 ") +
                    WindowModel + "\n",
         false);
    const auto& model = marks.at(WindowModel);
    assert(model.stated == (Bit(MarkWindowDiffusion) | Bit(ShineOn) | Bit(ShineHeading) |
                            Bit(ShineTilt) | Bit(ShineSides)));
    assert(model.values[ShineTilt] == -10.0f && model.values[ShineSides] == 4.0f);
    // Out of its slider's range: kept within it.
    Read(marks, std::string("tinted-window 1.00 7.00 shine 1 4.00 30.0 1 1 1 0 0 0 3 ") + Wall +
                    "\n",
         false);
    assert(marks.at(Wall).values[MarkWindowDiffusion] == 1.0f);
    assert(marks.at(Wall).values[ShineSides] == 2.0f);

    // A cloth: the light it lets through and its sheen, stated or its model's. A line without
    // the sheen states only the first.
    Read(marks, std::string("cloth 0.45 ") + CurtainModel + "\n", false);
    assert(marks.at(CurtainModel).bits == RtMeshMarks::Cloth);
    assert(marks.at(CurtainModel).stated == Bit(MarkClothThrough));
    assert(marks.at(CurtainModel).values[MarkClothThrough] == 0.45f);
    assert(marks.at(CurtainModel).values[MarkClothSheen] == MarkDefaults[MarkClothSheen]);
    Read(marks, std::string("cloth - 0.80 ") + Curtain + "\n", false);
    assert(marks.at(Curtain).bits == RtMeshMarks::Cloth);
    assert(marks.at(Curtain).stated == Bit(MarkClothSheen));
    assert(marks.at(Curtain).values[MarkClothSheen] == 0.8f);
    Read(marks, std::string("cloth 3.00 -1.00 ") + Candle + "\n", false);
    assert(marks.at(Candle).values[MarkClothThrough] == 1.0f);
    assert(marks.at(Candle).values[MarkClothSheen] == 0.0f);

    // A kind of the second word, beside one of the first; it carries no values.
    static_assert((RtMeshMarks::NotMetal & RtMeshMarks::FirstKinds) == 0);
    static_assert(RtMeshMarks::NotMetal >> RtMeshMarks::MoreShift == 1);
    static_assert(RtMeshMarks::Hidden >> RtMeshMarks::MoreShift == 2);
    const u32 wall_stated = marks.at(Wall).stated;
    Read(marks, std::string("not-metal ") + Wall + "\n", false);
    assert(marks.at(Wall).bits == (RtMeshMarks::TintedWindow | RtMeshMarks::NotMetal));
    assert(marks.at(Wall).stated == wall_stated);

    assert(RtMeshMarks::ReadMark("puddle at 1 2 3\n", false, marks) == nullptr);
    assert(RtMeshMarks::ReadMark("tinted-window 1.00 1.00 shine 1 4.00 at 1 2 3\n", false,
                                 marks) == nullptr);
    assert(marks.size() == 6);
}

void TestState() {
    RtMeshMarks::ValueArray under = MarkDefaults, from = MarkDefaults;
    under[ShineHeading] = 250.0f;
    from[ShineHeading] = 285.0f;
    from[ShineG] = 0.5f;
    RtMeshMarks::Mark mark;
    const u32 fields = RtMeshMarks::ValuesOfKind(RtMeshMarks::TintedWindow);
    RtMeshMarks::State(mark, fields, from, &under);
    assert(mark.stated == (Bit(ShineHeading) | Bit(ShineR) | Bit(ShineG) | Bit(ShineB)));
    // Back at its model's value: its model's again.
    from[ShineHeading] = 250.0f;
    RtMeshMarks::State(mark, Bit(ShineHeading), from, &under);
    assert(mark.stated == (Bit(ShineR) | Bit(ShineG) | Bit(ShineB)));
    assert(mark.values[ShineHeading] == MarkDefaults[ShineHeading]);
    // No model under it: every value is its own.
    RtMeshMarks::State(mark, fields, from, nullptr);
    assert(mark.stated == fields);
}

void TestScopedFile() {
    RtMeshMarks::MarkMap shared;
    RtMeshMarks::ScopedMarks scoped;
    const auto read = [&](const std::string& line, bool older = false) {
        return RtMeshMarks::ReadScopedMark(line.c_str(), older, shared, scoped);
    };
    assert(read(std::string("cloth 0.30 ") + Curtain, true));
    assert(shared.at(Curtain).stated == RtMeshMarks::ClothValues);
    assert(read(std::string("area 2500 time 10 hidden ") + Curtain));
    assert(read(std::string("area 2500 time 0 hidden ") + Curtain));
    assert(read(std::string("area 2500 time 0 cloth - 0.50 ") + Curtain, true));
    assert(read(std::string("area 2401 time 3 not-foliage ") + WallModel));
    assert(scoped.at({2500, 0}).at(Curtain).stated == Bit(MarkClothSheen));
    for (const char* prefix : {"area 0 time 0 ", "area -1 time 0 ", "area 2500 time -1 ",
                               "area 2500 time unknown ", "area 2500 time 2147483648 ",
                               "area 4294967296 time 0 ", "area 2500 skipped 0 ",
                               "area 2500 time ", "area 2500 time 0x2 ",
                               "area 2500time 0 "}) {
        assert(!read(std::string(prefix) + "hidden " + Window));
    }
    assert(!read("area 2500 time 1"));
    assert(!read("area 2500 time 1 hidden at 1234"));
    assert(!read("area 2500 time 1 water"));
    assert(shared.size() == 1 && scoped.size() == 3);

    const char* path = "rt_mesh_marks_scoped_test.tmp";
    auto* file = std::fopen(path, "w+");
    assert(file != nullptr);
    RtMeshMarks::WriteMarks(file, shared, scoped);
    std::rewind(file);
    RtMeshMarks::MarkMap shared_back;
    RtMeshMarks::ScopedMarks scoped_back;
    std::vector<std::string> rows;
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        if (line[0] == '#' || std::strncmp(line, "format ", 7) == 0) {
            continue;
        }
        assert(RtMeshMarks::ReadScopedMark(line, false, shared_back, scoped_back));
        rows.emplace_back(line);
    }
    std::fclose(file);
    std::remove(path);
    assert(rows.size() == 5);
    assert(rows[0].starts_with("cloth "));
    assert(rows[1].starts_with("area 2401 time 3 not-foliage "));
    assert(rows[2].starts_with("area 2500 time 0 cloth - 0.50 "));
    assert(rows[3].starts_with("area 2500 time 0 hidden "));
    assert(rows[4].starts_with("area 2500 time 10 hidden "));
    const auto check = [](const auto& source, const auto& back) {
        assert(source.size() == back.size());
        for (const auto& [key, mark] : source) {
            const auto& other = back.at(key);
            assert(mark.bits == other.bits && mark.stated == other.stated);
            assert(mark.values == other.values);
        }
    };
    check(shared, shared_back);
    assert(scoped.size() == scoped_back.size());
    for (const auto& [scope, layer] : scoped) {
        check(layer, scoped_back.at(scope));
    }
}

void TestResolve() {
    using Marks = RtMeshMarks;
    const std::string alias = "model 00000001 2390c887 66 108";
    const std::string other = "model 00000002 2390c887 66 108";
    Marks::MarkMap shared, local;
    Read(shared, "tinted-window 7.00 0.70 " + other, false);
    Read(shared, "tinted-window 2.00 0.20 " + alias, false);
    Read(shared, "glass " + other, false);
    Read(shared, "point-light 3.00 4.00 1.00 0.50 0.25 " + other, false);
    Read(shared, std::string("foliage ") + Window, false);
    Read(shared, std::string("tinted-window 5.00 - ") + Window, false);
    assert(Marks::FindModel(shared, WindowModel, Marks::TintedWindow) == alias);
    auto mark = Marks::Resolve(shared, nullptr, WindowModel, Window);
    const u32 shared_bits = Marks::TintedWindow | Marks::Foliage | Marks::Glass | Marks::PointLight;
    assert(mark.bits == shared_bits);
    assert(mark.values[MarkWindowLight] == 5.0f && mark.values[MarkWindowDiffusion] == 0.2f);
    assert(mark.values[MarkPointIntensity] == 3.0f);

    Read(local, "tinted-window 4.00 0.90 " + alias, false);
    Read(local, std::string("tinted-window 3.00 - ") + WindowModel, false);
    Read(local, std::string("tinted-window - - shine 1 - - - - - - - - - ") + Window, false);
    Read(local, std::string("hidden ") + WindowModel, false);
    Read(local, std::string("not-foliage ") + WindowModel, false);
    Read(local, std::string("mirror ") + Window, false);
    assert(Marks::FindModel(local, WindowModel, Marks::TintedWindow) == WindowModel);
    mark = Marks::Resolve(shared, &local, WindowModel, Window);
    assert(mark.bits == (Marks::TintedWindow | Marks::NotFoliage | Marks::Mirror | Marks::PointLight |
                         Marks::Hidden));
    assert(mark.values[MarkWindowLight] == 3.0f && mark.values[MarkWindowDiffusion] == 0.2f);
    assert(mark.values[MarkPointIntensity] == 3.0f && mark.values[ShineOn] == 1.0f);
    assert(mark.stated ==
           (Bit(MarkWindowLight) | Bit(MarkWindowDiffusion) | Marks::PointValues | Bit(ShineOn)));
    assert((Marks::Resolve(shared, &local, {}, Window).bits & Marks::Hidden) == 0);
    assert((Marks::Resolve(shared, &local, WindowModel, {}).bits & Marks::Hidden) != 0);
    assert(Marks::Resolve(shared, &local, {}, {}).bits == 0);

    Read(local, std::string("not-glass ") + WindowModel, false);
    mark = Marks::Resolve(shared, &local, WindowModel, Window);
    // A local placement can be a mirror even when the local model says not glass.
    assert((mark.bits & (Marks::Mirror | Marks::NotGlass)) == Marks::Mirror);
    assert((mark.bits & Marks::Glass) == 0);
    local.erase(WindowModel);
    local.erase(Window);
    local.erase(alias);
    mark = Marks::Resolve(shared, &local, WindowModel, Window);
    assert(mark.bits == shared_bits && mark.values[MarkWindowLight] == 5.0f);
    assert(mark.values[ShineOn] == MarkDefaults[ShineOn]);
}

void TestForceBeamDirection() {
    using M = RtMeshMarks;
    M::MarkMap shared;
    M::ScopedMarks scoped;
    const M::Scope day{2500, 0};
    const std::string beam = "tinted-window 1.00 0.50 shine 1 4 30 1 1 1 90 20 3 2 ";
    const std::string direction_only = "tinted-window - - shine - - - - - - - - - - ";
    const auto read = [&](const std::string& line) {
        return M::ReadScopedMark(line.c_str(), false, shared, scoped);
    };
    assert(read(beam + "force-direction 1 " + WindowModel));
    assert(read(std::string("tinted-window - - shine - - - - - - 45 - - - ") + Window));
    assert(read("area 2500 time 0 " + direction_only + "force-direction 0 " + Window));
    assert(read(std::string("point-light 3 4 1 0.5 0.25 ") + Window));

    // A scoped placement can turn off the shared model setting and keep its other values.
    const auto inherited = M::Resolve(shared, nullptr, WindowModel, Window);
    const auto local = M::Resolve(shared, &scoped.at(day), WindowModel, Window);
    assert(shared.at(Window).stated == (Bit(ShineHeading) | M::PointValues));
    assert(scoped.at(day).at(Window).stated == Bit(ShineForceDirection));
    assert(inherited.values[ShineForceDirection] == 1.0f);
    assert(local.values[ShineForceDirection] == 0.0f);
    auto values = inherited.values;
    values[ShineForceDirection] = 0.0f;
    assert(local.values == values);
    assert(values[ShineSides] == 2.0f && values[ShineHeading] == 45.0f);
    assert(values[MarkPointIntensity] == 3.0f);

    const char* path = "rt_mesh_marks_direction_test.tmp";
    auto* file = std::fopen(path, "w+");
    assert(file != nullptr);
    M::WriteMarks(file, shared, scoped);
    std::rewind(file);
    M::MarkMap shared_back;
    M::ScopedMarks scoped_back;
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        if (line[0] != '#' && std::strncmp(line, "format ", 7) != 0) {
            assert(M::ReadScopedMark(line, false, shared_back, scoped_back));
        }
    }
    std::fclose(file);
    std::remove(path);
    assert(shared_back.at(WindowModel).stated == shared.at(WindowModel).stated);
    assert(shared_back.at(Window).stated == shared.at(Window).stated);
    auto& day_back = scoped_back.at(day);
    assert(day_back.at(Window).stated == Bit(ShineForceDirection));
    assert(M::Resolve(shared_back, nullptr, WindowModel, Window).values == inherited.values);
    assert(M::Resolve(shared_back, &day_back, WindowModel, Window).values == values);

    // Removing the placement exposes the shared model. A new edit states only this field.
    assert(M::ChangeMark(shared_back, &day_back, WindowModel, Window, M::TintedWindow, false,
                         false, values));
    assert(day_back.empty());
    assert(M::Resolve(shared_back, &day_back, WindowModel, Window).values == inherited.values);
    assert(M::EditValues(shared_back, &day_back, WindowModel, Window, M::TintedWindow, false,
                         values) == Bit(ShineForceDirection));
    assert(day_back.at(Window).stated == Bit(ShineForceDirection));
    assert(M::Resolve(shared_back, &day_back, WindowModel, Window).values == values);
}

void TestScopedEditing() {
    using M = RtMeshMarks;
    M::MarkMap shared;
    M::ScopedMarks scopes;
    auto& day = scopes[{2500, 0}];
    auto& night = scopes[{2500, 1}];
    const auto read = [&](const M::MarkMap* local) {
        return M::Resolve(shared, local, WindowModel, Window);
    };
    Read(shared, std::string("tinted-window 1.00 0.50 shine 1 4 30 1 1 1 90 20 3 1 ") +
                     WindowModel, false);
    Read(shared, std::string("tinted-window - - shine - - - - - - 45 - - - ") + Window, false);

    // A local edit of one pane must not copy its other fields or edit another copy.
    auto values = read(nullptr).values;
    values[ShineIntensity] = 10.0f;
    assert(M::EditValues(shared, &day, WindowModel, Window, M::TintedWindow, false, values) ==
           Bit(ShineIntensity));
    assert(day.at(Window).stated == Bit(ShineIntensity));
    assert(read(&day).values[ShineIntensity] == 10.0f);
    assert(read(&day).values[ShineHeading] == 45.0f);
    assert(M::Resolve(shared, &day, WindowModel, {}).values[ShineIntensity] == 4.0f);
    assert(read(&night).values[ShineIntensity] == 4.0f);
    assert(read(nullptr).values[ShineIntensity] == 4.0f);

    // A shared edit behind the override affects only inherited settings there.
    values = read(nullptr).values;
    values[ShineIntensity] = 5.0f;
    values[ShineReach] = 60.0f;
    M::EditValues(shared, nullptr, WindowModel, Window, M::TintedWindow, true, values);
    assert(read(&day).values[ShineIntensity] == 10.0f);
    assert(read(&day).values[ShineReach] == 60.0f);
    assert(read(&night).values[ShineIntensity] == 5.0f);

    // A local model can override a shared placement. Removing either local scope
    // preserves the other and ultimately returns to the shared values.
    values = read(&day).values;
    values[ShineHeading] = 135.0f;
    assert(M::EditValues(shared, &day, WindowModel, Window, M::TintedWindow, true, values) ==
           Bit(ShineHeading));
    assert(read(&day).values[ShineHeading] == 135.0f);
    assert(M::ChangeMark(shared, &day, WindowModel, Window, M::TintedWindow, true, false, values));
    assert(read(&day).values[ShineHeading] == 45.0f);
    assert(read(&day).values[ShineIntensity] == 10.0f);
    assert(M::ChangeMark(shared, &day, WindowModel, Window, M::TintedWindow, false, false, values));
    assert(day.empty() && read(&day).values == read(nullptr).values);
    assert(!M::ChangeMark(shared, &day, WindowModel, Window, M::TintedWindow, false, false, values));

    // Explicitly adding an area mark copies the sliders including the window's own beam.
    values = read(nullptr).values;
    assert(M::ChangeMark(shared, &night, WindowModel, Window, M::TintedWindow, false, true, values));
    assert(night.at(Window).stated == M::ValuesOfKind(M::TintedWindow));
    assert(read(&night).values == values);
    assert(M::ChangeMark(shared, &night, WindowModel, Window, M::Hidden, false, true, values));
    assert((read(&night).bits & M::Hidden) && !(read(&day).bits & M::Hidden));
    assert(M::ChangeMark(shared, &night, WindowModel, Window, M::Hidden, false, false, values));
    assert(read(&night).bits == M::TintedWindow);

    // The marked model may be drawn with another vertex shader in the same scene.
    const std::string alias = "model 11111111 22222222 40 52";
    Read(shared, std::string("point-light 3 4 1 0.5 0.25 ") + CandleModel, false);
    auto point = M::Resolve(shared, &day, alias, Candle);
    point.values[MarkPointIntensity] = 2.0f;
    point.values[MarkPointG] = 0.25f;
    assert(M::EditValues(shared, &day, alias, Candle, M::PointLight, true, point.values) ==
           (Bit(MarkPointIntensity) | M::PointColour));
    assert(M::Resolve(shared, &day, CandleModel, {}).values[MarkPointIntensity] == 2.0f);
    assert(M::Resolve(shared, &night, alias, Candle).values[MarkPointIntensity] == 3.0f);
    assert(M::ChangeMark(shared, &day, CandleModel, Candle, M::PointLight, true, false, values));
    assert(day.empty() && shared.at(CandleModel).values[MarkPointIntensity] == 3.0f);

    // A new cloth mark in one area stays absent everywhere else.
    assert(M::ChangeMark(shared, &day, CurtainModel, Curtain, M::Cloth, true, true, MarkDefaults));
    assert(M::Resolve(shared, &day, CurtainModel, Curtain).bits == M::Cloth);
    assert(M::Resolve(shared, &night, CurtainModel, Curtain).bits == 0);
    assert(M::Resolve(shared, nullptr, CurtainModel, Curtain).bits == 0);
}

void TestGlassPlacements() {
    using M = RtMeshMarks;
    const std::string neighbour = "at 4efb29f6 2390c887 66 1 2 3 4 5 6";
    M::MarkMap shared, local;
    const auto bits = [&](const std::string& placement) {
        return M::Resolve(shared, &local, WindowModel, placement).bits;
    };
    Read(shared, std::string("glass ") + Window, false);
    assert(bits(Window) == M::Glass && bits(neighbour) == 0);
    Read(shared, std::string("glass ") + WindowModel, false);
    assert(bits(neighbour) == M::Glass);
    Read(shared, "not-glass " + neighbour, false);
    assert(bits(Window) == M::Glass && bits(neighbour) == M::NotGlass);
    Read(local, "mirror " + neighbour, false);
    assert(bits(Window) == M::Glass && bits(neighbour) == M::Mirror);
    Read(local, std::string("not-glass ") + Window, false);
    assert(bits(Window) == M::NotGlass);
    assert(M::ChangeMark(shared, nullptr, WindowModel, neighbour, M::Glass,
                         false, true, BbSettings::MarkDefaults));
    assert(M::Resolve(shared, nullptr, WindowModel, neighbour).bits == M::Glass);
}

void TestGlassCoverage() {
    using Vulkan::Rt::ForwardPaneMask;
    using Vulkan::Rt::GlassCoverage;
    constexpr std::array<float, 12> view{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    constexpr std::array<float, 2> size{1706, 960};
    constexpr std::array<float, 4> positive_z{1, 1, 1, -1}, negative_z{1, 1, 1, 1};
    constexpr GlassCoverage::Tiles empty{};
    const auto full = GlassCoverage::Full();
    GlassCoverage coverage;
    const auto project = [&](const auto& proj, std::array<float, 2> jitter = {}) {
        return coverage.Project(view, proj, size, jitter);
    };
    assert(project(positive_z) == empty);
    assert(coverage.MarkedInstances() == 0 && coverage.MaskGlassInstances() == 0);

    assert(coverage.Empty());
    // A marked pane remains a surface when light through glass is off.
    constexpr u32 GlassMask = 0x20u;
    coverage.AddMarkedInstance((ForwardPaneMask(false, true) & GlassMask) != 0, true,
                               {0.9f, 0.9f, 5}, {1.1f, 1.1f, 5});
    assert(!coverage.Empty());
    const auto marked = project(positive_z);
    assert(marked != full && (marked[6] & Bit(19)) != 0);
    assert(coverage.MarkedInstances() == 1 && coverage.MaskGlassInstances() == 0);
    coverage.AddMarkedInstance((ForwardPaneMask(true, false) & GlassMask) != 0, true,
                               {-1, -1, 5}, {-1, -1, 5});
    const auto both = project(positive_z);
    assert((both[6] & Bit(19)) != 0 && (both[9] & Bit(12)) != 0);
    assert(coverage.MarkedInstances() == 2 && coverage.MaskGlassInstances() == 1);

    coverage.Clear();
    assert(project(positive_z) == empty);
    assert(coverage.MarkedInstances() == 0 && coverage.MaskGlassInstances() == 0);
    coverage.AddMarkedInstance(true, true, {-1, -1, -5}, {-1, -1, -5});
    assert((project(negative_z)[6] & Bit(19)) != 0);
    assert(project(positive_z) == empty);
    coverage.AddMarkedInstance(true, true, {20, 10, 5}, {25, 15, 10});
    assert(project(positive_z) == empty);

    coverage.Clear();
    coverage.AddMarkedInstance(true, true, {-1, -1, -5}, {1, 1, 5});
    assert(project(positive_z) == full && project(negative_z) == full);
    coverage.Clear();
    coverage.AddMarkedInstance(true, false, {}, {});
    assert(project(positive_z) == full);
    coverage.Clear();
    coverage.AddMarkedInstance(true, true, {1, 0, 5}, {-1, 0, 5});
    assert(project(positive_z) == full);
    coverage.Clear();
    coverage.SetUncertain();
    assert(!coverage.Empty());
    assert(project(positive_z) == full);
    assert(coverage.MarkedInstances() == 0 && coverage.MaskGlassInstances() == 0);
    coverage.Clear();
    assert(project(positive_z) == empty);

    coverage.AddMarkedInstance(true, true, {0, 0, 5}, {0, 0, 5});
    const auto left = project(positive_z, {-8, 0});
    const auto right = project(positive_z, {8, 0});
    assert((left[8] & Bit(15)) != 0 && (left[8] & Bit(16)) == 0);
    assert((right[8] & Bit(16)) != 0 && (right[8] & Bit(15)) == 0);
}

} // namespace

int main() {
    TestOlderFile();
    TestWrittenAndReadBack();
    TestLines();
    TestState();
    TestScopedFile();
    TestResolve();
    TestForceBeamDirection();
    TestScopedEditing();
    TestGlassPlacements();
    TestGlassCoverage();
    std::puts("rt mesh marks: ok");
    return 0;
}
