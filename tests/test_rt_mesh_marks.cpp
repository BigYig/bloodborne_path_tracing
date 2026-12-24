// SPDX-License-Identifier: GPL-2.0-or-later
// Mesh marks file (gpu/shadps4/video_core/renderer_vulkan/rt_mesh_marks_file.cpp): an older
// file's marks, the values a placed mesh's mark keeps over its model's, and the file written
// and read back.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_mesh_marks.h"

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
    // A placed mesh states every value, a missing one at its default; a model states what is
    // written.
    const auto& wall = marks.at(Wall);
    assert(wall.bits == (RtMeshMarks::TintedWindow | RtMeshMarks::Foliage));
    assert(wall.stated == RtMeshMarks::ValuesOfKind(RtMeshMarks::TintedWindow));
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
    assert(marks.at(WindowModel).stated == RtMeshMarks::ValuesOfKind(RtMeshMarks::TintedWindow));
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

} // namespace

int main() {
    TestOlderFile();
    TestWrittenAndReadBack();
    TestLines();
    TestState();
    std::puts("rt mesh marks: ok");
    return 0;
}
