// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_lamp_marks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <tuple>

namespace Vulkan {

namespace {

std::filesystem::path MarksPath() {
    const char* config = std::getenv("BB_CONFIG");
    const std::filesystem::path dir = config && config[0]
                                          ? std::filesystem::path(config).parent_path()
                                          : std::filesystem::path{};
    return dir / "rt_lamp_marks.txt";
}

/// value / reference within [1 - band, 1 + band].
bool WithinBand(float value, float reference, float band) {
    if (reference <= 0.0f) {
        return false;
    }
    const float ratio = value / reference;
    return ratio >= 1.0f - band && ratio <= 1.0f + band;
}

/// The hues' difference summed over the channels.
float HueDistance(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
}

bool SameHue(const std::array<float, 3>& a, const std::array<float, 3>& b) {
    for (size_t c = 0; c < 3; ++c) {
        if (std::abs(a[c] - b[c]) > RtLampMarks::HueMatch) {
            return false;
        }
    }
    return true;
}

bool IsFamilyB(const char* letter) {
    return letter[0] == 'B' || letter[0] == 'b';
}

char FamilyLetter(bool family_b) {
    return family_b ? 'B' : 'A';
}

/// A line's words after its numbers: "fill" or "fixture".
RtLampMarks::Fill FillOf(const char* rest) {
    return std::strstr(rest, "fixture") ? RtLampMarks::Fill::No
           : std::strstr(rest, "fill")  ? RtLampMarks::Fill::Yes
                                        : RtLampMarks::Fill::Rule;
}

const char* FillWord(RtLampMarks::Fill fill) {
    return fill == RtLampMarks::Fill::Yes  ? " fill"
           : fill == RtLampMarks::Fill::No ? " fixture"
                                           : "";
}

bool KeepsColour(const char* rest) {
    return std::strstr(rest, "keeps-colour") != nullptr;
}

const char* KeepsColourWord(bool keep_colour) {
    return keep_colour ? " keeps-colour" : "";
}

} // namespace

RtLampMarks::RtLampMarks() {
    Load();
}

std::array<float, 3> RtLampMarks::Hue(const std::array<float, 3>& colour) {
    const float peak = std::max({colour[0], colour[1], colour[2]});
    if (peak <= 1e-6f) {
        return {};
    }
    return {colour[0] / peak, colour[1] / peak, colour[2] / peak};
}

int RtLampMarks::Find(const std::array<float, 3>& position) const {
    int best = -1;
    float best_d2 = Match * Match;
    for (size_t i = 0; i < edits.size(); ++i) {
        if (edits[i].key != Key::Position) {
            continue;
        }
        float d2 = 0.0f;
        for (size_t c = 0; c < 3; ++c) {
            const float d = edits[i].position[c] - position[c];
            d2 += d * d;
        }
        if (d2 < best_d2) {
            best_d2 = d2;
            best = int(i);
        }
    }
    return best;
}

bool RtLampMarks::SameShape(const Look& light, const Look& edited) {
    return light.family_b == edited.family_b && SameHue(light.hue, edited.hue) &&
           WithinBand(light.radius, edited.radius, RadiusBand);
}

bool RtLampMarks::Alike(const Look& lamp, const Look& edited) {
    return lamp.family_b == edited.family_b && SameHue(lamp.hue, edited.hue) &&
           WithinBand(lamp.radius, edited.radius, AlikeRadiusBand) &&
           lamp.brightness <= edited.brightness * AlikeBrightnessLimit;
}

int RtLampMarks::FindByLook(Key key, const Look& look) const {
    if (Count(key) == 0) {
        return -1;
    }
    const auto same = key == Key::Effect ? &SameShape : &Alike;
    int best = -1;
    float best_distance = 0.0f;
    for (size_t i = 0; i < edits.size(); ++i) {
        const auto& edit = edits[i];
        if (edit.key != key || !same(look, edit.look)) {
            continue;
        }
        const float distance = HueDistance(look.hue, edit.look.hue);
        if (best < 0 || distance < best_distance) {
            best_distance = distance;
            best = int(i);
        }
    }
    return best;
}

int RtLampMarks::Add(const Edit& edit) {
    edits.push_back(edit);
    ++counts[size_t(edit.key)];
    ++version;
    return int(edits.size()) - 1;
}

int RtLampMarks::Ensure(const std::array<float, 3>& position) {
    if (const int found = Find(position); found >= 0) {
        return found;
    }
    Edit edit;
    edit.position = position;
    return Add(edit);
}

int RtLampMarks::EnsureByLook(Key key, const Look& look) {
    if (const int found = FindByLook(key, look); found >= 0) {
        return found;
    }
    Edit edit;
    edit.key = key;
    edit.look = look;
    edit.look.radius = std::max(look.radius, 0.05f);
    return Add(edit);
}

void RtLampMarks::Set(int index, float intensity, float reach, const std::array<float, 3>& tint,
                      bool steady, Fill fill, bool keep_colour, bool keep_intensity) {
    if (index < 0 || size_t(index) >= edits.size()) {
        return;
    }
    auto& edit = edits[size_t(index)];
    edit.intensity = std::clamp(intensity, 0.0f, 64.0f);
    edit.reach = reach > 0.0f ? std::clamp(reach, 0.25f, 100.0f) : 0.0f;
    for (size_t c = 0; c < 3; ++c) {
        edit.tint[c] = std::clamp(tint[c], 0.0f, 1.0f);
    }
    edit.steady = steady && edit.key == Key::Alike;
    edit.fill = edit.key == Key::Effect ? Fill::Rule : fill;
    edit.keep_colour = keep_colour && edit.key != Key::Effect;
    edit.keep_intensity = keep_intensity && edit.key != Key::Effect;
    ++version;
}

void RtLampMarks::Remove(int index) {
    if (index < 0 || size_t(index) >= edits.size()) {
        return;
    }
    --counts[size_t(edits[size_t(index)].key)];
    edits.erase(edits.begin() + index);
    ++version;
}

void RtLampMarks::Load() {
    const auto path = MarksPath();
    FILE* file = std::fopen(path.string().c_str(), "r");
    if (!file) {
        return;
    }
    char line[512];
    while (std::fgets(line, sizeof(line), file)) {
        Edit edit;
        Look& look = edit.look;
        char family[8] = {};
        int end = 0;
        if (std::sscanf(line, "lamp %f %f %f %f %f %f %f %f%n", &edit.position[0],
                        &edit.position[1], &edit.position[2], &edit.intensity, &edit.reach,
                        &edit.tint[0], &edit.tint[1], &edit.tint[2], &end) == 8) {
            edit.fill = FillOf(line + end);
            edit.keep_colour = KeepsColour(line + end);
            edit.keep_intensity = std::strstr(line + end, "keeps-intensity") != nullptr;
            Add(edit);
        } else if (std::sscanf(line, "effect %f %f %f %f %7s %f %f %f %f %f", &look.hue[0],
                               &look.hue[1], &look.hue[2], &look.radius, family,
                               &edit.intensity, &edit.reach, &edit.tint[0], &edit.tint[1],
                               &edit.tint[2]) == 10) {
            edit.key = Key::Effect;
            look.family_b = IsFamilyB(family);
            Add(edit);
        } else if (std::sscanf(line, "alike %f %f %f %f %f %7s %f %f %f %f %f%n", &look.hue[0],
                               &look.hue[1], &look.hue[2], &look.brightness, &look.radius,
                               family, &edit.intensity, &edit.reach, &edit.tint[0],
                               &edit.tint[1], &edit.tint[2], &end) == 11) {
            edit.key = Key::Alike;
            look.family_b = IsFamilyB(family);
            edit.steady = std::strstr(line + end, "steady") != nullptr;
            edit.fill = FillOf(line + end);
            edit.keep_colour = KeepsColour(line + end);
            edit.keep_intensity = std::strstr(line + end, "keeps-intensity") != nullptr;
            Add(edit);
        }
    }
    std::fclose(file);
    if (!edits.empty()) {
        std::printf("RT lamps: %zu game lamp edit%s (%u of effect lights, %u of lamps alike) "
                    "read from %s\n",
                    edits.size(), edits.size() == 1 ? "" : "s", Count(Key::Effect),
                    Count(Key::Alike), path.string().c_str());
    }
}

void RtLampMarks::Save() const {
    const auto path = MarksPath();
    FILE* file = std::fopen(path.string().c_str(), "w");
    if (!file) {
        std::printf("RT lamps: cannot write %s\n", path.string().c_str());
        return;
    }
    std::fprintf(file,
                 "# bbport game lamp edits (in-game menu: Path tracing > Game lamps; right-click "
                 "a lamp's\n"
                 "# marker with Show lamps on). One per line. A lamp that stays put, by its world "
                 "position:\n"
                 "# lamp <x y z> <intensity x the game's> <reach in m, 0 = the game's> <tint r g "
                 "b> [fill | fixture: a fill light or not, whatever the rule finds] "
                 "[keeps-colour: a sprite light in its place shines in the lamp's colour] "
                 "[keeps-intensity: the sprite light uses the lamp's intensity multiplier]\n"
                 "# a short effect light (a gunshot's flash), by its shape:\n"
                 "# effect <hue r g b> <radius m> <light shader family A|B> <intensity> <reach> "
                 "<tint r g b>\n"
                 "# every lamp alike (one kind of light placed many times, or carried: a torch), "
                 "by its look:\n"
                 "# alike <hue r g b> <brightness> <radius m> <light shader family A|B> "
                 "<intensity> <reach> <tint r g b> [steady: that brightness at any distance] "
                 "[fill | fixture] [keeps-colour] [keeps-intensity]\n");
    std::vector<const Edit*> sorted;
    for (const auto& edit : edits) {
        sorted.push_back(&edit);
    }
    // By kind, then by what each kind is kept by, so the file's order does not change between
    // saves.
    std::ranges::sort(sorted, [](const Edit* a, const Edit* b) {
        const auto order = [](const Edit* e) {
            return std::tie(e->key, e->position, e->look.hue, e->look.brightness,
                            e->look.radius, e->look.family_b);
        };
        return order(a) < order(b);
    });
    for (const Edit* edit : sorted) {
        const Look& look = edit->look;
        switch (edit->key) {
        case Key::Position:
            std::fprintf(file, "lamp %.3f %.3f %.3f %.3f %.2f %.3f %.3f %.3f%s%s%s\n",
                         edit->position[0], edit->position[1], edit->position[2],
                         edit->intensity, edit->reach, edit->tint[0], edit->tint[1],
                         edit->tint[2], FillWord(edit->fill),
                         KeepsColourWord(edit->keep_colour),
                         edit->keep_intensity ? " keeps-intensity" : "");
            break;
        case Key::Effect:
            std::fprintf(file, "effect %.3f %.3f %.3f %.2f %c %.3f %.2f %.3f %.3f %.3f\n",
                         look.hue[0], look.hue[1], look.hue[2], look.radius,
                         FamilyLetter(look.family_b), edit->intensity, edit->reach,
                         edit->tint[0], edit->tint[1], edit->tint[2]);
            break;
        case Key::Alike:
            std::fprintf(file,
                         "alike %.3f %.3f %.3f %.3f %.2f %c %.3f %.2f %.3f %.3f %.3f%s%s%s%s\n",
                         look.hue[0], look.hue[1], look.hue[2], look.brightness, look.radius,
                         FamilyLetter(look.family_b), edit->intensity, edit->reach,
                         edit->tint[0], edit->tint[1], edit->tint[2],
                         edit->steady ? " steady" : "", FillWord(edit->fill),
                         KeepsColourWord(edit->keep_colour),
                         edit->keep_intensity ? " keeps-intensity" : "");
            break;
        }
    }
    std::fclose(file);
}

} // namespace Vulkan
