// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/rt_area_fog.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace Vulkan {

namespace FogLook = BbSettings::FogLook;

RtAreaFog::RtAreaFog(RtAreaSettings& store_) : store{store_} {}

std::string RtAreaFog::Describe(const RtAreaSettings::Fog& fog) {
    std::string text;
    for (int k = 0; k < FogLook::Count; ++k) {
        const auto& field = FogLook::Fields[k];
        if (!field.key || !(fog.own & FogLook::Bit(k))) {
            continue;
        }
        text += (text.empty() ? "" : ", ") + std::string(field.key);
        for (int c = 0; c < field.components; ++c) {
            char number[32];
            std::snprintf(number, sizeof(number), field.whole ? " %.0f" : " %.4g",
                          fog.values[size_t(k + c)]);
            text += number;
        }
    }
    return text.empty() ? "nothing of its own" : text;
}

void RtAreaFog::Overlay(Values& look, const RtAreaSettings::Fog& fog) {
    for (int k = 0; k < FogLook::Count; ++k) {
        if (fog.own & FogLook::Bit(k)) {
            look[size_t(k)] = fog.values[size_t(k)];
        }
    }
}

RtAreaFog::Values RtAreaFog::Defaults(const Values& ini) const {
    Values defaults = ini;
    if (const auto* zero = store.Find(0)) {
        Overlay(defaults, zero->fog);
    }
    return defaults;
}

RtAreaFog::Values RtAreaFog::Apply(u32 map, int map_time, const Values& ini) {
    auto& settings = BbSettings::Get();
    constexpr int AnyTime = RtAreaSettings::AnyTime;
    if (map != 0) {
        area = map;
        time = map_time;
    }
    const int action = settings.rt_fog_action.exchange(0);
    const FogLook::Mask edit_mask = settings.rt_fog_edit_mask.exchange(0);
    const FogLook::Mask reset_mask = settings.rt_fog_reset_mask.exchange(0);
    // 1 applies the edit values of the keys in edit_mask to the area's time of day live, 2 does
    // the same and saves (to area 0, the defaults, before the first area is known); 3 removes
    // this time of day's own fog; 4 makes the look in use the defaults: every key but the
    // Placed ones goes into area 0 and the area's values stay, so a later change of the
    // defaults leaves the area as it is; 5 drops the keys in reset_mask from this time of
    // day's own; 6 drops the keys in reset_mask from the area's values for every time of day.
    if (action == 1 || action == 2) {
        // A place in the area is the same at every time of day: it goes to the area's record.
        for (const bool whole_area : {false, true}) {
            const FogLook::Mask keys =
                edit_mask & (whole_area ? FogLook::PlacedValues : ~FogLook::PlacedValues);
            if (keys == 0) {
                continue;
            }
            auto& fog = store.Ensure(area, whole_area ? AnyTime : time).fog;
            for (int k = 0; k < FogLook::Count; ++k) {
                if (keys & FogLook::Bit(k)) {
                    const auto& field = FogLook::Fields[k];
                    fog.values[size_t(k)] =
                        std::clamp(settings.rt_fog_edit[k].load(), field.min, field.max);
                    fog.own |= FogLook::Bit(k);
                }
            }
            if (auto* at_time = whole_area && time != AnyTime ? store.Find(area, time) : nullptr) {
                at_time->fog.own &= ~keys;
            }
        }
        if (action == 2) {
            if (auto* a = store.Find(area, time)) {
                std::printf("RT fog: %s saved: %s\n",
                            area ? (RtAreaSettings::Name(area, time) + "'s own fog").c_str()
                                 : "the defaults (area 0)",
                            Describe(a->fog).c_str());
            }
            store.Save();
        }
    } else if ((action == 3 || action == 5 || action == 6) && area != 0) {
        const int layer = action == 6 ? AnyTime : time;
        if (auto* a = store.Find(area, layer); a && a->fog.own != 0) {
            a->fog.own &= action == 3 ? FogLook::Mask(0) : ~reset_mask;
            std::printf("RT fog: %s's own fog %s: %s\n",
                        RtAreaSettings::Name(area, layer).c_str(),
                        action == 3 ? "removed" : "trimmed", Describe(a->fog).c_str());
            store.Save();
        }
    }
    const Values defaults = Defaults(ini);
    Values look = defaults;
    // Area 0's record is the defaults themselves.
    const RtAreaSettings::Area* every =
        area != 0 && time != AnyTime ? store.Find(area, AnyTime) : nullptr;
    const RtAreaSettings::Area* here = area != 0 ? store.Find(area, time) : nullptr;
    const FogLook::Mask own = here ? here->fog.own : FogLook::Mask(0);
    RtAreaSettings::Fog shared = every ? every->fog : RtAreaSettings::Fog{};
    if (every) {
        Overlay(look, every->fog);
    }
    if (here) {
        Overlay(look, here->fog);
    }
    shared.own &= ~own;
    if (action == 4 && area != 0) {
        auto& zero = store.Ensure(0).fog; // may move the records: `here` and `every` go stale
        for (int k = 0; k < FogLook::Count; ++k) {
            if (FogLook::Placed & FogLook::Bit(k)) {
                continue;
            }
            zero.values[size_t(k)] = look[size_t(k)];
            zero.own |= FogLook::Bit(k);
        }
        std::printf("RT fog: %s's look made the defaults (area 0): %s\n",
                    RtAreaSettings::Name(area, time).c_str(), Describe(zero).c_str());
        store.Save();
        return Apply(map, map_time, ini);
    }
    const RtAreaSettings::Area* zero = store.Find(0);
    LogChange(own != 0 ? &here->fog : nullptr, shared.own != 0 ? &shared : nullptr,
              zero && zero->fog.own != 0 ? &zero->fog : nullptr);
    int count = 0;
    for (const auto& each : store.Areas()) {
        count += each.map != 0 && each.fog.own != 0;
    }
    for (int k = 0; k < FogLook::Count; ++k) {
        settings.rt_fog_area[k] = look[size_t(k)];
        settings.rt_fog_default[k] = defaults[size_t(k)];
    }
    settings.rt_fog_area_map = int(area);
    settings.rt_fog_area_own = own;
    settings.rt_fog_area_shared = shared.own;
    settings.rt_fog_area_count = count;
    return look;
}

void RtAreaFog::LogChange(const RtAreaSettings::Fog* own, const RtAreaSettings::Fog* shared,
                          const RtAreaSettings::Fog* defaults) {
    if (log_lines >= 300) {
        return;
    }
    const FogLook::Mask default_own = defaults ? defaults->own : 0;
    if (default_own != logged_default_own) {
        logged_default_own = default_own;
        ++log_lines;
        if (defaults) {
            std::printf("RT fog: the defaults from rt_areas.txt (area 0): %s; bbport.ini for "
                        "the rest\n",
                        Describe(*defaults).c_str());
        } else {
            std::printf("RT fog: the defaults from bbport.ini (rt_areas.txt has no area 0 fog)\n");
        }
    }
    const FogLook::Mask own_mask = own ? own->own : 0, shared_mask = shared ? shared->own : 0;
    if (area == logged_area && time == logged_time && own_mask == logged_own &&
        shared_mask == logged_shared) {
        return;
    }
    logged_area = area;
    logged_time = time;
    logged_own = own_mask;
    logged_shared = shared_mask;
    ++log_lines;
    if (area == 0) {
        return;
    }
    std::string text;
    if (own) {
        text = "its own fog: " + Describe(*own);
    }
    if (shared) {
        text += (text.empty() ? "" : "; ") + std::string("the area's for every time of day: ") +
                Describe(*shared);
    }
    std::printf("RT fog: %s -> %s\n", RtAreaSettings::Name(area, time).c_str(),
                text.empty() ? "the default fog" : text.c_str());
}

} // namespace Vulkan
