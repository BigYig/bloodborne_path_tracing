// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_overlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <chrono>
#include <string>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <cwchar>
#include <thread>
#include <vector>
#endif

#include <SDL3/SDL.h>
#include "bbport_area_lights.h"
#include "bbport_lamp_markers.h"
#include "bbport_mesh_highlight.h"
#include "bbport_process_memory.h"
#include "bbport_settings.h"
#include "bbport_fsr41_ui.h"
#include <filesystem>
#include <cstring>
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/rt_area_lights.h"
#include "video_core/renderer_vulkan/rt_mesh_marks.h"
#include "video_core/renderer_vulkan/rt_tuning.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license).
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden bb_font_ttf\n"
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    ".hidden bb_font_ttf_end\n"
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    ".previous\n");
#endif
extern "C" const unsigned char bb_font_ttf[];
extern "C" const unsigned char bb_font_ttf_end[];

extern "C" void runtime_restart(void); // bb-probe (probe.c)

namespace BbOverlay {

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
bool l3_down = false, r3_down = false, back_down = false, start_down = false;

// What opens the menu (the launcher's Controls page): BB_MENU_KEY, a key's name ("Insert", the
// default, "F10", ...) or "none"; BB_MENU_PAD, "l3+r3" (the default), "back+start" or "off".
SDL_Keycode MenuKey() {
    static const SDL_Keycode key = [] {
        const char* name = std::getenv("BB_MENU_KEY");
        if (!name || !*name) return SDLK_INSERT;
        if (!SDL_strcasecmp(name, "none")) return SDLK_UNKNOWN;
        const SDL_Keycode found = SDL_GetKeyFromName(name);
        return found != SDLK_UNKNOWN ? found : SDLK_INSERT;
    }();
    return key;
}
enum class MenuPad { Off, L3R3, BackStart };
MenuPad MenuPadCombo() {
    static const MenuPad combo = [] {
        const char* name = std::getenv("BB_MENU_PAD");
        if (name && !SDL_strcasecmp(name, "off")) return MenuPad::Off;
        if (name && !SDL_strcasecmp(name, "back+start")) return MenuPad::BackStart;
        return MenuPad::L3R3;
    }();
    return combo;
}
// "Insert / L3+R3", as the window title and the log name it.
std::string MenuOpeners() {
    std::string text = MenuKey() != SDLK_UNKNOWN ? SDL_GetKeyName(MenuKey()) : "";
    const MenuPad pad = MenuPadCombo();
    if (pad != MenuPad::Off) {
        text += text.empty() ? "" : " / ";
        text += pad == MenuPad::L3R3 ? "L3+R3" : "Select+Start";
    }
    return text.empty() ? "the launcher only" : text;
}
// Settings changed and not yet on disk. SaveChanges writes bbport.ini once no widget is held,
// so a dragged slider saves when let go. Closing the menu saves too.
bool dirty = false;
// The game's text dialog (SetTextEntry), guarded by imgui_mutex.
bool text_entry_active = false;
#ifndef BB_PT_PUBLIC
/// The probe stays where the scene was right-clicked until the next right-click or "Follow the
/// cursor", so that moving the cursor to the menu's buttons does not pick other meshes.
bool probe_locked = false;
/// "Start sun mark": the left button held in the scene drags the area's sun mark (live, unsaved)
/// until Save mark or Cancel.
bool sun_marking = false;
#endif
std::string text_entry_prompt, text_entry_text;
// bbport: where its typed line was drawn last (TextEntryArea), guarded by imgui_mutex.
bool text_entry_drawn = false;
BbOverlay::TextArea text_entry_area{};
// Video memory warning (BbOverlay::Warn): text from the GPU thread, read by the present thread.
std::mutex warn_mutex;
std::string warn_headline;
std::string warn_detail;
float warn_fraction = -1.0f; ///< memory in use over the limit, or negative for no bar
std::chrono::steady_clock::time_point warn_until{};

// Video memory readout (SetVramUsage): written by the GPU thread's collector, read by the present
// thread.
std::atomic<u64> vram_used{0};
std::atomic<u64> vram_limit{0};
std::atomic<u64> vram_pressure{0};
std::atomic<u64> vram_critical{0};
std::atomic<u64> vram_card_free{0};

// CPU, GPU and RAM for the counter, sampled at a few Hz (the readings are syscalls, and none of
// the numbers moves between two frames). Negative: not known (yet, or not available).
struct SystemLoad {
    std::atomic<float> cpu{-1.0f}; ///< this process, % of the machine (all cores = 100 %)
    std::atomic<float> gpu{-1.0f}; ///< this process, % of the busiest 3D engine
    std::atomic<u64> ram{0};       ///< this process's working set
    std::atomic<u64> ram_free{0};  ///< the machine's available physical memory, 0: not known
};
// Leaked on purpose: the GPU sampler thread reads it while the process is shutting down.
SystemLoad& Load() {
    static SystemLoad* load = new SystemLoad;
    return *load;
}

#ifdef _WIN32
// This process's CPU time over wall time, as a share of the whole machine.
void SampleCpu() {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return;
    }
    const u64 ticks = (u64(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
                      (u64(user.dwHighDateTime) << 32 | user.dwLowDateTime);
    static u64 last_ticks = 0;
    static std::chrono::steady_clock::time_point last_time{};
    const auto now = std::chrono::steady_clock::now();
    if (last_ticks != 0 && now > last_time) {
        const double wall_us = std::chrono::duration<double, std::micro>(now - last_time).count();
        const double cpu_us = double(ticks - last_ticks) / 10.0; // FILETIME: 100 ns ticks
        const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
        Load().cpu.store(float(100.0 * cpu_us / (wall_us * cores)), std::memory_order_relaxed);
    }
    last_ticks = ticks;
    last_time = now;
}

// Windows' per-process GPU Engine counters (the number Task Manager shows), 3D engine only: the
// one a game loads. Opening the query and enumerating the instances is not free, so this runs on
// its own thread once a second, never on the present thread.
float QueryGpuLoad() {
    static PDH_HQUERY query{};
    static PDH_HCOUNTER counter{};
    static const bool ready = [&] {
        return PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS &&
               PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0,
                                     &counter) == ERROR_SUCCESS;
    }();
    if (!ready || PdhCollectQueryData(query) != ERROR_SUCCESS) {
        return -1.0f;
    }
    constexpr DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
    DWORD bytes = 0, count = 0;
    if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, nullptr) != PDH_MORE_DATA) {
        return -1.0f;
    }
    static std::vector<BYTE> buffer;
    buffer.resize(bytes);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
    if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, items) != ERROR_SUCCESS) {
        return -1.0f;
    }
    const std::wstring mine = L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_";
    double load = 0.0;
    for (DWORD i = 0; i < count; ++i) {
        if (!items[i].szName || !std::wcsstr(items[i].szName, L"engtype_3D") ||
            std::wcsncmp(items[i].szName, mine.c_str(), mine.size()) != 0) {
            continue;
        }
        load += items[i].FmtValue.doubleValue;
    }
    return float(std::min(load, 100.0));
}

// The machine's available physical memory: what Task Manager's "Available" shows (free plus
// standby). The RAM row's process figure alone reads as a leak.
u64 AvailableMemory() {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    return GlobalMemoryStatusEx(&status) ? status.ullAvailPhys : 0;
}

void StartGpuSampler() {
    static std::once_flag once;
    std::call_once(once, [] {
        // shortcut: runs until the process exits (nothing joins it), upgrade if the overlay ever
        // needs an orderly shutdown. Idle while the readout is switched off, so it costs nothing
        // for players who never enable it.
        std::thread([] {
            for (;;) {
                if (BbSettings::Get().show_gpu) {
                    Load().gpu.store(QueryGpuLoad(), std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }).detach();
    });
}
#else
void SampleCpu() {}
u64 AvailableMemory() {
    return 0;
}
void StartGpuSampler() {}
#endif

// The frame-time graph (NotePresent writes, FpsCounter reads, both on the present thread).
constexpr size_t FrameHistorySize = 240; ///< about four seconds at 60 Hz
std::array<float, FrameHistorySize> frame_history{};
size_t frame_history_count = 0;
size_t frame_history_next = 0;

// The counter's values in plain grey when the player turned its colours off (counter_colors=0).
constexpr ImVec4 PlainValue{0.80f, 0.80f, 0.80f, 1.0f};
bool PlainCounter() {
    return !BbSettings::Get().counter_colors.load(std::memory_order_relaxed);
}

// Green while the frame rate can keep up with a display, amber down to the game's 30 FPS floor,
// red below it. The numbers mean the same thing however the game is capped.
ImVec4 PaceColor(float frame_ms) {
    if (PlainCounter()) {
        return PlainValue;
    }
    if (frame_ms <= 20.0f) {
        return ImVec4(0.55f, 0.95f, 0.55f, 1.0f);
    }
    if (frame_ms <= 33.5f) {
        return ImVec4(1.00f, 0.82f, 0.45f, 1.0f);
    }
    return ImVec4(1.00f, 0.45f, 0.40f, 1.0f);
}

// A load in percent: amber from `amber`, red from `red`.
ImVec4 LoadColor(float percent, float amber, float red) {
    if (PlainCounter()) {
        return PlainValue;
    }
    if (percent >= red) {
        return ImVec4(1.00f, 0.45f, 0.40f, 1.0f);
    }
    if (percent >= amber) {
        return ImVec4(1.00f, 0.82f, 0.45f, 1.0f);
    }
    return ImVec4(0.55f, 0.95f, 0.55f, 1.0f);
}

// Video memory against the collector's own marks: the colours then mean what the collector does
// (green: room, amber: evicting, red: evicting aggressively).
ImVec4 VramColor(u64 used, u64 pressure, u64 critical) {
    if (PlainCounter()) {
        return PlainValue;
    }
    if (critical != 0 && used >= critical) {
        return ImVec4(1.00f, 0.45f, 0.40f, 1.0f);
    }
    if (pressure != 0 && used >= pressure) {
        return ImVec4(1.00f, 0.82f, 0.45f, 1.0f);
    }
    return ImVec4(0.55f, 0.95f, 0.55f, 1.0f);
}
float base_scale = 1.0f;

// The picture's rectangle in the window, in pixels (set in Render). The presenter fits the frame
// into the window and centres it. Marks, markers and clicks use the picture's 0-1 coordinates.
ImVec2 picture_from{0.0f, 0.0f}, picture_size{0.0f, 0.0f};

ImVec2 PictureAt(float u, float v) {
    return ImVec2(picture_from.x + u * picture_size.x, picture_from.y + v * picture_size.y);
}

// The picture coordinates of a window position, clamped to the picture.
ImVec2 PictureUv(ImVec2 at) {
    return ImVec2(std::clamp((at.x - picture_from.x) / picture_size.x, 0.0f, 1.0f),
                  std::clamp((at.y - picture_from.y) / picture_size.y, 0.0f, 1.0f));
}

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f, last_present_ms = 0.0f;

// A short line at the top of the screen after a shortcut (F10), shown until `notice_until`
// (steady_clock ticks; read by Visible() without the lock).
std::string notice;
std::atomic<std::chrono::steady_clock::rep> notice_until{0};

bool NoticeShown() {
    return std::chrono::steady_clock::now().time_since_epoch().count() < notice_until;
}

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
#ifndef BB_PT_PUBLIC
    BbMeshHighlight::Get().menu_open = value;
#endif
    if (!value) BbSettings::Get().post.compare = false;
    ImGui::GetIO().MouseDrawCursor = value;
    if (!value && dirty) {
        dirty = false;
        BbSettings::Save();
    }
}

// Called once a frame: writes changed settings to disk once nothing is being dragged or typed
// into. A change made with the menu closed (the path tracing hotkey) saves that frame.
void SaveChanges() {
    if (dirty && !ImGui::IsAnyItemActive()) {
        dirty = false;
        BbSettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }
}

// Diagnostics: logs what triggered a change.
void LogToggle(const char* label, bool value) {
    const ImGuiIO& io = ImGui::GetIO();
    std::printf("Menu: '%s' -> %s (imgui frame %d, mouse released %d, space %d, enter %d, "
                "pad A %d)\n",
                label, value ? "on" : "off", ImGui::GetFrameCount(), int(io.MouseReleased[0]),
                int(ImGui::IsKeyDown(ImGuiKey_Space)), int(ImGui::IsKeyDown(ImGuiKey_Enter)),
                int(ImGui::IsKeyDown(ImGuiKey_GamepadFaceDown)));
}

void Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value;
    const bool changed = ImGui::Checkbox(label, &v);
    if (changed) {
        LogToggle(label, v);
    }
    Store(value, v, changed);
}

void Slider(const char* label, std::atomic<float>& value, float lo, float hi,
            const char* format = "%.2f", ImGuiSliderFlags flags = 0) {
    float v = value;
    const float before = v;
    const bool changed = ImGui::SliderFloat(label, &v, lo, hi, format, flags);
    Store(value, v, changed);
    // Diagnostics: logs a change and the start and end of a drag.
    if (changed || ImGui::IsItemActivated() || ImGui::IsItemDeactivated()) {
        std::printf("Menu: slider '%s' %.3f -> %.3f stored %.3f (changed %d, activated %d, "
                    "deactivated %d, disabled %d, imgui frame %d)\n",
                    label, before, v, value.load(), int(changed), int(ImGui::IsItemActivated()),
                    int(ImGui::IsItemDeactivated()),
                    int((ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0),
                    ImGui::GetFrameCount());
    }
}

void SliderInt(const char* label, std::atomic<int>& value, int lo, int hi) {
    int v = value;
    const bool changed = ImGui::SliderInt(label, &v, lo, hi);
    if (changed) {
        std::printf("Menu: slider '%s' -> %d\n", label, v);
    }
    Store(value, v, changed);
}

void Hint(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

#ifndef BB_PT_PUBLIC
/// "Area 2401, time of day 0": the area and, once the game's light set for it is known, its
/// time of day. The per-area settings are kept by both.
std::string AreaText(int area) {
    char text[48];
    if (const int time = BbSettings::Get().rt_area_time; time >= 0) {
        std::snprintf(text, sizeof(text), "Area %d, time of day %d", area, time);
    } else {
        std::snprintf(text, sizeof(text), "Area %d", area);
    }
    return text;
}

// The volumetric fog's look per area (RtAreaFog; BbSettings::FogLook). Each widget shows the
// value in use where the player stands (rt_fog_area). A change becomes that key's value for the
// area's time of day: rt_fog_edit plus the key's bit, action 1 live, action 2 saved once no
// widget is held. Before the first area is known the look in use is the defaults (area 0 of
// rt_areas.txt over the ini), and a change edits those the same way.
namespace FogEdit {
using BbSettings::FogLook::Key;
bool pending = false; ///< an area edit since the last save request

bool AreaKnown() {
    return BbSettings::Get().rt_fog_area_map != 0;
}

float Value(Key key) {
    return BbSettings::Get().rt_fog_area[key].load();
}

void Set(Key key, float value) {
    auto& s = BbSettings::Get();
    s.rt_fog_edit[key] = value;
    s.rt_fog_edit_mask |= BbSettings::FogLook::Bit(key);
    s.rt_fog_action = 1;
    pending = true;
}

/// Save after the drag ends, including if the player leaves the tab or closes the menu.
void Finish() {
    if (pending && !ImGui::IsAnyItemActive()) {
        BbSettings::Get().rt_fog_action = 2;
        pending = false;
    }
}

/// The marker after a widget whose value is not the default; clicking it removes the value.
/// 'own': set for this area at this time of day. 'area': set for the area at every time of day.
void OwnMarker(Key key, int components = 1) {
    auto& s = BbSettings::Get();
    BbSettings::FogLook::Mask mask = 0;
    for (int c = 0; c < components; ++c) {
        mask |= BbSettings::FogLook::Bit(key + c);
    }
    const bool own = (s.rt_fog_area_own & mask) != 0;
    if (!AreaKnown() || (!own && (s.rt_fog_area_shared & mask) == 0)) {
        return;
    }
    ImGui::SameLine();
    ImGui::PushID(key);
    if (ImGui::SmallButton(own ? "own" : "area")) {
        std::printf("Menu: fog key %s: %s's %s value removed\n",
                    BbSettings::FogLook::Fields[key].key,
                    AreaText(s.rt_fog_area_map).c_str(), own ? "own" : "every-time-of-day");
        s.rt_fog_reset_mask |= mask;
        s.rt_fog_action = own ? 5 : 6;
    }
    if (ImGui::BeginItemTooltip()) {
        char defaults[64] = {};
        for (int c = 0; c < components; ++c) {
            char number[24];
            std::snprintf(number, sizeof(number), "%s%.4g", c ? " " : "",
                          s.rt_fog_default[key + c].load());
            std::strncat(defaults, number, sizeof(defaults) - std::strlen(defaults) - 1);
        }
        if (own) {
            ImGui::Text("This area's own value at this time of day (saved in rt_areas.txt). "
                        "The default is %s. Click to remove it.",
                        defaults);
        } else {
            ImGui::Text("This area's value for every time of day (saved in rt_areas.txt). The "
                        "default is %s. Moving the control gives this time of day its own "
                        "value. Click to remove it for every time of day.",
                        defaults);
        }
        ImGui::EndTooltip();
    }
    ImGui::PopID();
}

void LookSlider(const char* label, Key key, float lo, float hi, const char* format,
                const char* hint, ImGuiSliderFlags flags = 0) {
    float v = Value(key);
    if (ImGui::SliderFloat(label, &v, lo, hi, format, flags)) {
        std::printf("Menu: fog '%s' -> %.4f%s\n", label, v, AreaKnown() ? " (this area)" : "");
        Set(key, v);
    }
    Hint(hint);
    OwnMarker(key);
}

/// For a value with no natural range, such as a world height: dragged, `speed` a pixel.
void LookDrag(const char* label, Key key, float speed, const char* format, const char* hint) {
    const auto& field = BbSettings::FogLook::Fields[key];
    float v = Value(key);
    if (ImGui::DragFloat(label, &v, speed, field.min, field.max, format)) {
        std::printf("Menu: fog '%s' -> %.4f%s\n", label, v, AreaKnown() ? " (this area)" : "");
        Set(key, v);
    }
    Hint(hint);
    OwnMarker(key);
}

void LookCheckbox(const char* label, Key key, const char* hint) {
    bool v = Value(key) != 0.0f;
    if (ImGui::Checkbox(label, &v)) {
        LogToggle(label, v);
        Set(key, v ? 1.0f : 0.0f);
    }
    Hint(hint);
    OwnMarker(key);
}

void LookCombo(const char* label, Key key, const char* const* names, int count,
               const char* hint) {
    const int current = std::clamp(int(Value(key)), 0, count - 1);
    if (ImGui::BeginCombo(label, names[current])) {
        for (int i = 0; i < count; ++i) {
            if (ImGui::Selectable(names[i], i == current) && i != current) {
                std::printf("Menu: fog '%s' -> %s%s\n", label, names[i],
                            AreaKnown() ? " (this area)" : "");
                Set(key, float(i));
            }
        }
        ImGui::EndCombo();
    }
    Hint(hint);
    OwnMarker(key);
}

void LookColour(const char* label, Key key, const char* hint) {
    float colour[3] = {Value(key), Value(Key(key + 1)), Value(Key(key + 2))};
    if (ImGui::ColorEdit3(label, colour)) {
        for (int c = 0; c < 3; ++c) {
            Set(Key(key + c), colour[c]);
        }
    }
    Hint(hint);
    OwnMarker(key, 3);
}
} // namespace FogEdit

#endif
/// The presented frame rate; with frame generation adding frames also the game's own rate,
/// which is what the GPU's load (resolution, upscaler) changes. The total follows the game's
/// FPS cap times the multiplier while the GPU keeps up.
std::string FpsText() {
    const auto& s = BbSettings::Get();
    const float shown = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
    char text[96];
    const int generated = s.frame_gen != BbSettings::FrameGenOff ? s.frame_gen_now.load() : 0;
    if (generated > 0 && s.game_fps > 0.0f) {
        std::snprintf(text, sizeof(text), "%.0f FPS (game %.0f, frame gen %dx)", shown,
                      s.game_fps.load(), int(shown / s.game_fps + 0.5f));
    } else {
        std::snprintf(text, sizeof(text), "%.0f FPS", shown);
    }
    return text;
}

bool IsFsr41(int upscaler) {
    return upscaler == BbSettings::UpscalerFsr411 || upscaler == BbSettings::UpscalerFsr412;
}
// Windows groups 4.1.1 and 4.1.2 under one entry with a method popup; Linux lists both
// replays (fsr4_411, fsr4_412) as plain entries.
#ifdef _WIN32
constexpr bool kFsr41Family = true;
#else
constexpr bool kFsr41Family = false;
#endif
struct Fsr41Route { int version, backend; const char* title; const char* method; int hint; };
static constexpr Fsr41Route Fsr41Routes[] = {
    {BbSettings::UpscalerFsr412, 0, "FSR 4.1.2 - AMD Vulkan", "AMD Vulkan", Fsr41Ui::Hint412Vk},
    {BbSettings::UpscalerFsr412, 1, "FSR 4.1.2 - AMD DX12", "AMD DX12", Fsr41Ui::Hint412Dx},
    {BbSettings::UpscalerFsr411, 1, "FSR 4.1.1 - AMD DX12", "AMD DX12", Fsr41Ui::Hint411Dx},
    {BbSettings::UpscalerFsr411, 0, "FSR 4.1.1 - Vulkan (fsr4vk)", "Vulkan (fsr4vk)", Fsr41Ui::Hint411Vk},
};
bool AnyFsr41() {
    const auto& s=BbSettings::Get();
    for(const auto& route:Fsr41Routes) if(s.FsrMethodSupported(route.version,route.backend)) return true;
    return false;
}
void Fsr41Settings() {
    auto& s=BbSettings::Get();
    const float max_width=std::max(300.f, ImGui::GetMainViewport()->WorkSize.x-60.f*base_scale);
    ImGui::SetNextWindowSize(ImVec2(std::min(420.f*base_scale,max_width),0), ImGuiCond_Appearing);
    const std::string title=std::string(Fsr41Ui::Text(Fsr41Ui::Settings))+"###FSR41Settings";
    if(!ImGui::BeginPopupModal(title.c_str(),nullptr,ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoTitleBar)) return;
    ImGui::TextUnformatted(Fsr41Ui::Text(Fsr41Ui::Settings));
    ImGui::Spacing();
    if(ImGui::BeginTable("FSR41Methods",2,ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Method",ImGuiTableColumnFlags_WidthStretch,1.1f);
        ImGui::TableSetupColumn("Support",ImGuiTableColumnFlags_WidthStretch,1.f);
        for(const auto& route:Fsr41Routes) {
            if ((route.backend==0 && route.version==BbSettings::UpscalerFsr412) ||
                (route.backend==1 && route.version==BbSettings::UpscalerFsr411)) {
                ImGui::TableNextRow(); ImGui::TableSetColumnIndex(0);
                ImGui::TextDisabled("FSR %s",route.version==BbSettings::UpscalerFsr412 ? "4.1.2" : "4.1.1");
            }
            const bool ready=s.FsrMethodSupported(route.version,route.backend);
            const bool selected=s.upscaler==route.version && s.fsr411_backend==route.backend;
            int status=ready ? 0 : s.fsr41_status[route.version==BbSettings::UpscalerFsr412][route.backend].load();
            if(status<0 || status>9 || (!ready && status==0)) status=5;
            ImGui::TableNextRow(); ImGui::TableSetColumnIndex(0);
            if(selected) ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,IM_COL32(45,42,34,255));
            ImGui::BeginDisabled(!ready);
            const std::string label=std::string(route.method)+"###"+route.title;
            if(ImGui::RadioButton(label.c_str(),selected)) {
                Store(s.fsr41_version,route.version,true);
                Store(s.fsr411_backend,route.backend,true);
                Store(s.upscaler,route.version,true);
                BbSettings::SelectUpscaler(route.version);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::PushID(route.title);
            ImGui::SmallButton("(i)");
            if(ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) || ImGui::IsItemFocused()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize()*30.f);
                ImGui::TextUnformatted(Fsr41Ui::Text(route.hint));
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::PopID();
            ImGui::TableSetColumnIndex(1);
            const ImVec4 color=status==0 ? ImVec4(.47f,.74f,.57f,1) :
                status==1 ? ImVec4(.88f,.47f,.44f,1) :
                status==5 || status==6 || status==8 ? ImVec4(.54f,.55f,.56f,1) : ImVec4(.85f,.64f,.25f,1);
            ImGui::PushTextWrapPos();
            ImGui::TextColored(color,"%s",Fsr41Ui::Status(status));
            ImGui::PopTextWrapPos();
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if(ImGui::Button(Fsr41Ui::Text(Fsr41Ui::Close))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

#ifndef BB_PT_PUBLIC
/// The menu's "Wisps" controls: how much of the fog everywhere and of the marked mist is
/// drawn into smoke-like wisps (rt_bounce.comp FogSmoke), and their look, shared by both.
void WispSettings(bool reactive_mist) {
    FogEdit::LookSlider("Wisps in the fog##pt", FogEdit::Key::Detail, 0.0f, 1.0f, "%.2f",
                        "Gathers the fog everywhere into layers of smoke up to 16 m across "
                        "with clearer air between them. The total amount of fog stays the "
                        "same. 0: even fog.");
    const bool shaped_mist = Vulkan::RtTuning::FogShape && Vulkan::RtTuning::FogSource != 0;
    const bool hint_mist = FogEdit::Value(FogEdit::Key::LevelDensity) > 0.0f;
    const bool mist_available = reactive_mist && (shaped_mist || hint_mist);
    ImGui::BeginDisabled(!mist_available);
    FogEdit::LookSlider("Wisps in the mist##pt", FogEdit::Key::MistDetail, 0.0f, 1.0f, "%.2f",
                        "The same wisps inside the marked mist (when it is kept to the "
                        "sprites' shape) and the ground mist from mist hints. 0: even mist. "
                        "Relit smoke's fog gets no wisps.");
    ImGui::BeginDisabled(FogEdit::Value(FogEdit::Key::MistDetail) == 0.0f);
    FogEdit::LookSlider("Mist wisp size##pt", FogEdit::Key::MistDetailSize, 1.0f, 16.0f,
                        "%.1f m",
                        "Width of the largest wisps in the mist; the finer ones scale with "
                        "it. Small: many fine strands inside each bank of mist. Large: "
                        "whole banks thicken and thin. 16 m matches the fog everywhere.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(FogEdit::Value(FogEdit::Key::Detail) == 0.0f &&
                         (!mist_available || FogEdit::Value(FogEdit::Key::MistDetail) == 0.0f));
    static const char* const WispStyles[] = {"Soft", "Swirled", "Curled"};
    FogEdit::LookCombo(
        "Wisp style##pt", FogEdit::Key::WispStyle, WispStyles, 3,
        "How the wisps bend and change. Soft: gently bent layers that slide over each "
        "other as they drift. Swirled: drawn out into eddies 7-14 m across. Curled: sheets "
        "and strands that curl over at their ends and change shape in place, moving with a "
        "wind that walls and characters stop.");
    FogEdit::LookCheckbox("Billowy wisps##pt", FogEdit::Key::Worley,
                          "Shapes the wisps into round billows with sharp creases between "
                          "them, like smoke and clouds, in place of the finer detail. "
                          "Slower.");
    FogEdit::LookSlider("Stringy wisps##pt", FogEdit::Key::Stringy, 0.0f, 1.0f, "%.2f",
                        "Draws the wisps out into thin curving sheets with more clear air "
                        "between them. The total amount of fog stays the same. 0: rounded "
                        "bodies of smoke.");
    ImGui::EndDisabled();
}

void MarkedMistSettings() {
    FogEdit::LookSlider("Mist fog density##pt", FogEdit::Key::PuffDensity, 0.0f, 3.0f, "%.2f",
                        "How thick the fog is where the marked mist floats, per metre. Mist "
                        "sprites are small, so this runs far higher than the fog everywhere: "
                        "0.4 loses a third of the light over 1 m.");
    ImGui::BeginDisabled(!Vulkan::RtTuning::FogShape || Vulkan::RtTuning::FogSource == 0);
    FogEdit::LookSlider("Shape fill##pt", FogEdit::Key::ShapeFill, 0.01f, 100.0f, "%.2f",
                        "How readily the sprites become full fog. Low: only their dense "
                        "cores are thick and the faint edges stay thin (tighter, smaller "
                        "fog). High: their faint outline fills up too (bigger, more solid "
                        "fog).",
                        ImGuiSliderFlags_Logarithmic);
    FogEdit::LookSlider("Mist height##pt", FogEdit::Key::MistHeight, 0.0f, 8.0f, "%.2f m",
                        "Keeps the fog low: it thins to a third every this many metres "
                        "above the bottom of the mist, following slopes and steps. 0: no "
                        "limit, the sprites' own height.");
    ImGui::EndDisabled();
}

void MistHintSettings() {
    FogEdit::LookSlider("Hint mist density##pt", FogEdit::Key::LevelDensity, 0.0f, 1.0f,
                        "%.4f",
                        "How thick the ground mist is, per metre. 0: none. Sprites marked "
                        "mist hint feed mist to the ground under them, more the nearer the "
                        "ground they float. It behaves as a heavy fluid: it runs downhill "
                        "and gathers in pits, tunnels and other low places. It fills in "
                        "a few seconds after the sprites come into view. The wisps and the "
                        "fog's colour, lights and wind act on it.",
                        ImGuiSliderFlags_Logarithmic);
    ImGui::BeginDisabled(FogEdit::Value(FogEdit::Key::LevelDensity) == 0.0f);
    FogEdit::LookSlider("Hint mist reach##pt", FogEdit::Key::LevelReach, 0.0f, 64.0f,
                        "%.0f m",
                        "About how far the mist flows over flat ground from where it is "
                        "fed before it evaporates. Thin mist goes first; deep pools last "
                        "longest. Larger: it travels further and more of it reaches the "
                        "low places. Walls stop it.");
    FogEdit::LookSlider("Hint mist thickness##pt", FogEdit::Key::LevelHeight, 0.05f, 8.0f,
                        "%.2f m",
                        "How deep the mist lies on flat ground under the hint sprites, "
                        "and the highest it stands anywhere. On slopes it runs off and is "
                        "shallower. Where it gathers (pits, sewers, the low end of a "
                        "street) it gets denser instead of deeper.");
    FogEdit::LookSlider("Gathered mist is denser##pt", FogEdit::Key::LevelDense, 1.0f, 4.0f,
                        "%.2fx",
                        "Mist that gathers in low places never stands higher than its "
                        "thickness; it gets denser instead, up to this many times as dense "
                        "as on flat ground. 1: the same everywhere. What gathers beyond "
                        "this is lost.");
    FogEdit::LookSlider("Hint mist raise / lower##pt", FogEdit::Key::LevelOffset, -4.0f,
                        4.0f, "%.2f m",
                        "Moves the height the hint sprites count as floating at, up or "
                        "down from their centres. Sprites feed less mist the higher over "
                        "the ground they float. Lower it to count them as nearer the "
                        "ground; raise it to count fewer of them.");
    FogEdit::LookSlider("Wind pushes the mist##pt", FogEdit::Key::LevelWind, 0.0f, 2.0f,
                        "%.2fx",
                        "How hard the game's wind drags the mist along the ground. The "
                        "mist banks up against walls, kerbs and steps on the windward side "
                        "and lies thin just past them. 0: the wind leaves it alone. 1: the "
                        "mist moves at half the speed the fog drifts at.");
    ImGui::EndDisabled();
}

void LitSpriteSettings() {
    auto& s = BbSettings::Get();
    Checkbox("Light unmarked smoke, dust and splashes##pt", s.rt_light_sprites);
    Hint("Sprites that cover what is behind them (smoke, dust, water splashes, blood) take the "
         "light around them without a mark. Sprites that only add light (flames, sparks, glows) "
         "stay as the game draws them, and so do light sources. To light one of those too, mark "
         "it Lit; to leave a sprite out, mark it As the game draws it.");
    Slider("Sprite light colour##pt", s.rt_lit_sprite_tint, 0.0f, 1.0f, "%.2f");
    Hint("How much of the light's own colour a lit sprite or relit smoke takes. 0: only its "
         "brightness, so the sprite keeps its colour. 1: all of it, so brown dust turns grey in "
         "blue moonlight and smoke by a fire turns orange.");
}

void RelitSmokeSettings() {
    FogEdit::LookSlider("Relit smoke fog amount##pt", FogEdit::Key::SmokeAmount, 0.0f, 4.0f,
                        "%.2f",
                        "Relit smoke also leaves fog of its own where it floats, in the "
                        "smoke's shape, while still being drawn. 0: none. 1: about as "
                        "thick as the smoke itself. Higher: thicker. Wisps "
                        "and the Marked mist controls do not affect it.");
}

/// Copies the picked mesh's values of a kind (`fields`: a bit per BbSettings::MarkValue) into
/// the menu's sliders once RtMeshMarks has published them for that mesh and its current marks.
/// Show the picked mark's values or recall the next mark's presets for this kind.
void SeedMarkValues(BbSettings::Values& s, bool marked, int entry, int stamp, u32 fields) {
    static int seeded_entry = -1, seeded_stamp = -1;
    static u32 seeded_fields = 0;
    static bool seeded_marked = false;
    static auto presets = BbSettings::MarkDefaults;
    if (seeded_marked && marked && entry == seeded_entry && stamp == seeded_stamp &&
        fields == seeded_fields) {
        return;
    }
    if (seeded_fields != fields || seeded_marked != marked || marked) {
        for (u32 v = 0; v < u32(BbSettings::MarkValues); ++v) {
            if (!seeded_marked && (seeded_fields >> v & 1) != 0) {
                presets[v] = s.rt_mark_values[v];
            }
            if ((fields >> v & 1) != 0) {
                s.rt_mark_values[v] = marked ? s.rt_probe_entry_values[v].load() : presets[v];
            }
        }
    }
    seeded_entry = entry;
    seeded_stamp = stamp;
    seeded_fields = fields;
    seeded_marked = marked;
}

/// Says whose values the sliders of a kind show: the next mark's, the picked mesh's own mark's,
/// or its model's, naming the values the mesh sets itself.
void MarkValuesLine(const BbSettings::Values& s, bool marked, u32 kind, u32 fields) {
    static constexpr const char* Names[BbSettings::MarkValues] = {
        "Window light", "Window diffusion", "Shines by itself", "Shine intensity",
        "Shine reach",  "Shine colour",     nullptr,            nullptr,
        "Beam heading", "Beam tilt",        "Beam spread",      "Beam sides",
        "Force beam direction",
        "Light intensity", "Light reach",   "Light colour",     nullptr,
        nullptr, // a colour's three values share one name
        "Light through", "Sheen",
    };
    const ImVec4 blue(0.43f, 0.75f, 1.0f, 1.0f);
    if (!marked) {
        ImGui::TextDisabled("  The sliders set the next mark");
    } else if ((u32(s.rt_probe_entry_model_marks) & kind) == 0) {
        ImGui::TextColored(blue, "  The sliders edit this mesh's mark");
    } else if (const u32 own = u32(s.rt_probe_entry_own) & fields; own == 0) {
        ImGui::TextColored(blue, "  Marked by its model: all its values are its model's");
    } else {
        std::string names;
        int listed = 0, more = 0;
        for (u32 v = 0; v < u32(BbSettings::MarkValues); ++v) {
            if ((own >> v & 1) == 0 || Names[v] == nullptr) {
                continue;
            }
            if (listed == 4) {
                ++more;
                continue;
            }
            names += listed++ > 0 ? ", " : "";
            names += Names[v];
        }
        if (more > 0) {
            names += " and " + std::to_string(more) + " more";
        }
        ImGui::TextColored(blue, "  Its own: %s. The rest: its model's", names.c_str());
    }
}

/// Sends the sliders to the picked mesh's mark: live while one changes, saved once none is
/// held.
void SendMarkValues(BbSettings::Values& s, bool changed, int stamp) {
    static int dirty_stamp = -1;
    if (dirty_stamp != stamp) {
        dirty_stamp = -1;
    }
    if (changed) {
        s.rt_mark_request_stamp = stamp;
        s.rt_mark_values_action |= 1;
        dirty_stamp = stamp;
    }
    if (dirty_stamp >= 0 && !ImGui::IsAnyItemActive()) {
        s.rt_mark_request_stamp = dirty_stamp;
        s.rt_mark_values_action |= 2;
        dirty_stamp = -1;
    }
}

/// Controls for the Tinted window mark's own light (RtMeshMarks::Shine), enabled when the
/// sliders hold a marked window's values (`ready`). Returns true when one changed.
bool WindowShineControls(BbSettings::Values& s, bool ready) {
    using namespace BbSettings;
    Vulkan::RtMeshMarks::Shine shine;
    shine.on = s.rt_mark_values[ShineOn] > 0.5f;
    shine.intensity = s.rt_mark_values[ShineIntensity];
    shine.reach = s.rt_mark_values[ShineReach];
    shine.colour = {s.rt_mark_values[ShineR], s.rt_mark_values[ShineG],
                    s.rt_mark_values[ShineB]};
    shine.heading = s.rt_mark_values[ShineHeading];
    shine.tilt = s.rt_mark_values[ShineTilt];
    shine.spread = s.rt_mark_values[ShineSpread];
    const float sides = s.rt_mark_values[ShineSides];
    shine.sides = sides > 3.0f ? 4 : sides > 1.5f ? 2 : 1;
    shine.force_direction = s.rt_mark_values[ShineForceDirection] > 0.5f;
    // Aims the beam level out of the clicked surface, or through the clicked point at the camera.
    const auto aim = [&](bool at_camera) {
        if (at_camera && s.rt_probe_hit_valid == 0) {
            return;
        }
        std::array<float, 3> to{};
        for (size_t k = 0; k < 3; ++k) {
            to[k] = at_camera ? s.rt_camera_at[k] - s.rt_probe_hit[k] : float(s.rt_probe_normal[k]);
        }
        if (!at_camera) {
            to[1] = 0.0f;
        }
        const float tilt = shine.tilt;
        shine.Aim(to);
        if (!at_camera) {
            shine.tilt = tilt;
        }
    };
    ImGui::BeginDisabled(!ready);
    bool changed = false;
    if (ImGui::Checkbox("Shines by itself", &shine.on)) {
        LogToggle("Window shines by itself", shine.on);
        if (shine.on && shine == [&] {
                Vulkan::RtMeshMarks::Shine first;
                first.on = true;
                first.force_direction = shine.force_direction;
                return first;
            }()) {
            aim(false); // a window never set up aims its beam out of the glass
        }
        changed = true;
    }
    Hint("The window casts a beam of its own from its glass, whatever is outside it. The "
         "beam is shadowed by the frame and anything in front of it, and shows in the fog. "
         "It adds to the light the window lets in (Window light above). For a marked window. "
         "At most 32 beams shine at once, the nearest ones.");
    ImGui::BeginDisabled(!shine.on);
    changed |= ImGui::SliderFloat("Shine intensity", &shine.intensity, 0.05f, 256.0f, "%.2fx",
                                  ImGuiSliderFlags_Logarithmic);
    Hint("How bright the beam is where it lands, in multiples of one of the game's candle "
         "lamps up close. It does not dim with distance until near its reach.");
    changed |= ImGui::SliderFloat("Shine reach", &shine.reach, 1.0f, 200.0f, "%.1f m");
    Hint("How far from the glass the beam goes: it fades to nothing there.");
    changed |= ImGui::ColorEdit3("Shine colour", shine.colour.data());
    changed |= ImGui::SliderFloat("Beam heading", &shine.heading, 0.0f, 360.0f, "%.1f deg");
    Hint("The way the beam goes, turned about the vertical.");
    changed |= ImGui::SliderFloat("Beam tilt", &shine.tilt, -89.0f, 89.0f, "%.1f deg down");
    Hint("How steeply the beam goes down (negative: up).");
    if (ImGui::Button("Out of the glass##shine")) {
        aim(false);
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("At me##shine")) {
        aim(true);
        changed = true;
    }
    Hint("Out of the glass: aims the beam straight out of the surface you clicked, toward "
         "the side you clicked it from; the tilt stays. At me: aims it through the point you "
         "clicked at where the camera is now. Click the window, walk to where the light "
         "should land, then press it.");
    // Keep the window and placed-light beam sliders distinct when both are shown.
    changed |= ImGui::SliderFloat("Beam spread##shine", &shine.spread, 0.0f, 45.0f, "%.1f deg");
    Hint("How wide the beam opens. 0: sharp shafts with hard frame shadows. A few degrees: "
         "soft edges. Wide: a wash that dims with distance.");
    {
        const char* const choices[] = {"One way", "Two ways (opposite walls)",
                                       "Four ways (every quarter turn)"};
        int choice = shine.sides == 4 ? 2 : shine.sides == 2 ? 1 : 0;
        if (ImGui::Combo("Beam sides", &choice, choices, 3)) {
            shine.sides = choice == 2 ? 4 : choice == 1 ? 2 : 1;
            std::printf("Menu: window 'Beam sides' -> %s\n", choices[choice]);
            changed = true;
        }
        Hint("For a mesh that holds the windows of several walls of a room: the same beam "
             "also shines from the panes facing the opposite way, or every quarter turn. "
             "Each way costs its own ray.");
    }
    if (ImGui::Checkbox("Force beam direction", &shine.force_direction)) {
        LogToggle("Force beam direction", shine.force_direction);
        changed = true;
    }
    Hint("Skips the automatic room-side check for the panes grouped in this mesh. The beam "
         "keeps its shadows, selected direction and number of sides. Applies to surfaces "
         "and fog.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    const float values[] = {shine.on ? 1.0f : 0.0f, shine.intensity, shine.reach,
                            shine.colour[0],        shine.colour[1], shine.colour[2],
                            shine.heading,          shine.tilt,      shine.spread,
                            float(shine.sides),     shine.force_direction ? 1.0f : 0.0f};
    for (int k = 0; k < int(std::size(values)); ++k) {
        s.rt_mark_values[ShineOn + k] = values[k];
    }
    return changed;
}

#endif

void PtDenoiserControl(BbSettings::Values& s, bool pt_active) {
    using BbSettings::ActiveDenoiser;
    static constexpr const char* labels[] = {
        "Built-in", "DLSS Ray Reconstruction",
#if defined(BB_NRD) && !defined(BB_PT_PUBLIC)
        "NVIDIA NRD-SH (diffuse)",
#endif
    };
    const int initial = std::clamp(s.rt_path_denoiser.load(), 0, IM_ARRAYSIZE(labels) - 1);
    if (ImGui::BeginCombo("Denoiser", labels[initial])) {
        for (int i = 0; i < IM_ARRAYSIZE(labels); ++i) {
            const bool selected = i == initial;
            Store(s.rt_path_denoiser, i, ImGui::Selectable(labels[i], selected) && !selected);
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    const int choice = s.rt_path_denoiser.load();
    const char* hint = "Uses built-in denoising automatically when DLSS Ray Reconstruction is unavailable.";
#if defined(BB_NRD) && !defined(BB_PT_PUBLIC)
    if (choice == 2) {
        hint = "Filters indirect diffuse lighting and uses the selected upscaler. "
               "Uses built-in denoising when NRD-SH is unavailable.";
    }
#endif
    Hint(hint);

    // Only the renderer knows which denoiser ran on the last path-traced frame.
    const auto active = pt_active ? s.rt_active_denoiser.load() : ActiveDenoiser::Inactive;
    switch (active) {
    case ActiveDenoiser::Inactive:
        ImGui::TextDisabled("Denoiser inactive");
        break;
    case ActiveDenoiser::BuiltIn:
        ImGui::TextUnformatted("Active denoiser: Built-in");
        break;
    case ActiveDenoiser::RayReconstruction:
        ImGui::TextUnformatted("Active denoiser: DLSS Ray Reconstruction");
        break;
    case ActiveDenoiser::Nrd:
#ifndef BB_PT_PUBLIC
#ifdef BB_NRD
        if (s.rt_nrd_reflections_active) {
            ImGui::TextUnformatted("Active denoiser: NVIDIA NRD-SH (diffuse + reflections)");
            break;
        }
#endif
        ImGui::TextUnformatted("Active denoiser: NVIDIA NRD-SH (diffuse)");
#else
        ImGui::TextDisabled("Denoiser inactive");
#endif
        break;
    case ActiveDenoiser::Unfiltered:
        ImGui::TextUnformatted("Last path-traced frame was unfiltered.");
        break;
    }
    if (choice == 1 &&
        (active == ActiveDenoiser::BuiltIn || active == ActiveDenoiser::Unfiltered)) {
        if (const char* problem = s.rt_rr_problem.load()) {
            ImGui::TextWrapped("%s", problem);
        }
    }
#if defined(BB_NRD) && !defined(BB_PT_PUBLIC)
    if (choice == 2) {
        bool reflections = s.rt_debug_nrd_reflections;
        if (ImGui::Checkbox("NRD opaque reflections (debug)", &reflections)) {
            LogToggle("NRD opaque reflections", reflections);
            s.rt_debug_nrd_reflections = reflections;
        }
        Hint("Filters traced reflections on dry, opaque surfaces. Direct highlights, glass, "
             "wet ground and water keep their usual filters. Only applies during this session.");
        if (reflections && active == ActiveDenoiser::Nrd && !s.rt_nrd_reflections_active) {
            const char* reason = s.rt_nrd_problem.load();
            ImGui::TextWrapped("NRD reflections inactive: %s",
                               reason ? reason : "Requires an active reflection pass.");
        }
        bool detail = s.rt_debug_nrd_detail;
        if (ImGui::Checkbox("NRD directional detail and re-jitter (debug)", &detail)) {
            LogToggle("NRD directional detail and re-jitter", detail);
            s.rt_debug_nrd_detail = detail;
        }
        Hint("Uses light direction and nearby surface normals to bring out fine detail in "
             "bounced light. Keeps NRD history intact. Only applies during this session.");
        bool narrow = s.rt_debug_nrd_narrow;
        if (ImGui::Checkbox("Narrow NRD prepass (debug)", &narrow)) {
            LogToggle("Narrow NRD prepass", narrow);
            s.rt_debug_nrd_narrow = narrow;
        }
        Hint("Reduces the diffuse filter radius from 30 to 10 pixels. Edges may look sharper "
             "and flat areas grainier. Let the lighting settle after switching. Not saved.");
    }
    if (choice == 2 && active == ActiveDenoiser::BuiltIn) {
        if (const char* problem = s.rt_nrd_problem.load()) {
            ImGui::TextWrapped("NRD-SH unavailable: %s", problem);
        }
    }
#endif
}

void PtLightSamplingControl(BbSettings::Values& s, bool pt_active) {
    using BbSettings::ActiveDenoiser;
    using BbSettings::LightSampling;
    using BbSettings::LightSamplingName;
    const int denoiser = s.rt_path_denoiser.load();
    const bool builtin = denoiser == 0;
    const bool ray_reconstruction = denoiser == 1;
    const auto regular = BbSettings::RegularLightSampling();
#ifndef BB_PT_PUBLIC
    const auto initial = s.rt_light_sampling.load();
    const bool experimental = initial != LightSampling::Standard &&
                              initial != LightSampling::Probabilistic;
#else
    constexpr bool experimental = false;
#endif
    const char* sampling_problem = !ray_reconstruction
        ? "Select DLSS Ray Reconstruction to use Probabilistic light sampling."
        : !s.rt_reflect ? "Enable reflections to use Probabilistic light sampling." : nullptr;
    if (ImGui::BeginCombo("Light sampling", LightSamplingName(regular))) {
        for (const auto mode : {LightSampling::Standard, LightSampling::Probabilistic}) {
            const bool selected = mode == regular && !experimental;
            ImGui::BeginDisabled(mode == LightSampling::Probabilistic && sampling_problem);
            if (ImGui::Selectable(LightSamplingName(mode), selected) && !selected) {
                BbSettings::SelectLightSampling(mode);
                dirty = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    Hint("Probabilistic shares samples between bounced light and reflections on opaque surfaces, "
         "including glossy metal and wet ground. Suitable later bounces also sample diffuse or "
         "glossy light. This can improve performance and make the image noisier.");
    if (sampling_problem) {
        ImGui::TextWrapped("%s", sampling_problem);
    }
#ifndef BB_PT_PUBLIC
    if (experimental) {
        ImGui::TextDisabled("Debug sampling selected: %s", LightSamplingName(initial));
    }
    const auto requested = s.rt_light_sampling.load();
#else
    const auto requested = BbSettings::RegularLightSampling();
#endif
    // The chosen mode survives fallback. Only show a mode as active after a filtered frame.
    const auto active = pt_active ? s.rt_active_denoiser.load() : ActiveDenoiser::Inactive;
    if (builtin) {
        ImGui::TextDisabled("Built-in denoising always uses Standard sampling.");
    } else if (active == ActiveDenoiser::RayReconstruction
#ifndef BB_PT_PUBLIC
               || active == ActiveDenoiser::Nrd
#endif
    ) {
        auto sampling = s.rt_active_light_sampling.load();
#ifdef BB_PT_PUBLIC
        if (sampling != LightSampling::Probabilistic) sampling = LightSampling::Standard;
#endif
        ImGui::Text("Active light sampling: %s", LightSamplingName(sampling));
        if (sampling != requested &&
            (requested != LightSampling::Probabilistic || !sampling_problem)) {
            ImGui::TextDisabled("Selected light sampling is warming up or unavailable.");
        }
    } else if (active == ActiveDenoiser::BuiltIn) {
        ImGui::TextDisabled("Light sampling unavailable. Built-in fallback uses Standard.");
    } else {
        ImGui::TextDisabled("Light sampling inactive. Waiting for a filtered path-traced frame.");
    }
}

#ifndef BB_PT_PUBLIC
void DebugLightSamplingControls(BbSettings::Values& s, bool pt_active) {
    using BbSettings::LightSampling;
    using BbSettings::LightSamplingName;
    const int denoiser = s.rt_path_denoiser.load();
    const auto requested = s.rt_light_sampling.load();
    const bool regular = requested == LightSampling::Standard ||
                         requested == LightSampling::Probabilistic;
    ImGui::SeparatorText("Light sampling experiments");
    ImGui::BeginDisabled(denoiser == 0);
    if (ImGui::BeginCombo("Experimental light sampling",
                          regular ? "Use Path tracing choice" : LightSamplingName(requested))) {
        if (ImGui::Selectable("Use Path tracing choice", regular) && !regular) {
            BbSettings::RestoreRegularLightSampling();
        }
        for (const auto mode : {LightSampling::R2, LightSampling::Adaptive, LightSampling::RestirGi}) {
            if (ImGui::Selectable(LightSamplingName(mode), mode == requested)) {
                BbSettings::SelectLightSampling(mode);
            }
        }
        ImGui::EndCombo();
    }
    Hint("Experiments apply for this session. R2 spreads directions over time. Adaptive uses "
         "recent light to guide rays. ReSTIR GI reuses nearby samples and can flicker.");
    if ((denoiser == 1 || denoiser == 2) && requested == LightSampling::RestirGi) {
        float gain = s.rt_restir_sky_gain;
        if (ImGui::SliderFloat("ReSTIR skylight", &gain, 1.0f, 3.0f, "%.2fx",
                               ImGuiSliderFlags_AlwaysClamp)) {
            s.rt_restir_sky_gain = std::clamp(gain, 1.0f, 3.0f);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            std::printf("PT debug: ReSTIR skylight = %.2fx\n", s.rt_restir_sky_gain.load());
        }
        Hint("Boosts diffuse light from rays that reach open sky, including outdoors. "
             "The sky image, lamps and fog have separate controls. Use 1x as the baseline.");
    }
    ImGui::EndDisabled();

    const bool probabilistic_reflections =
        denoiser == 1 && requested == LightSampling::Probabilistic && s.rt_reflect;
    const bool sharp_priority = s.rt_prioritize_sharp_reflections;
    // Legacy pipeline comparisons use the narrower sampling only when sharp priority is off.
    const bool legacy_comparison = !sharp_priority &&
        ((s.rt_half_bounce && s.rt_debug_main_pipeline == 2) ||
         s.rt_debug_reflection_pipeline != 0);
    const bool expanded_available = probabilistic_reflections && !legacy_comparison;
    const bool later_bounces_available = expanded_available && s.rt_bounce_count > 1;
    auto sampling_experiment = [](const char* label, std::atomic<bool>& setting,
                                  bool available, const char* hint) {
        ImGui::BeginDisabled(!available);
        bool enabled = setting;
        if (ImGui::Checkbox(label, &enabled)) {
            setting = enabled;
        }
        Hint(hint);
        ImGui::EndDisabled();
    };
    sampling_experiment("End weak paths early", s.rt_debug_bounce_roulette,
                        later_bounces_available,
                        "Keeps direct light and weights the paths that continue. May add noise. "
                        "Requires at least two light bounces and is unavailable during legacy "
                        "pipeline comparisons. Applies for this session.");
    sampling_experiment("Reuse mixed-cell reflection rays", s.rt_debug_share_cell_ray,
                        expanded_available,
                        "Reuses one soft reflection sample in a mixed cell only with that cell's "
                        "top-left pixel. Unavailable during legacy pipeline comparisons. "
                        "Applies for this session.");

    const bool fast_trace_experiments_available = later_bounces_available && s.rt_half_bounce &&
        !s.rt_debug_solid_moon && !s.rt_debug_cutout_mask;
    sampling_experiment("Sample one foliage side", s.rt_debug_leaf_direct,
                        fast_trace_experiments_available && s.rt_foliage && s.rt_leaf_light,
                        "Samples one side of uncovered leaves for direct lighting. Weights the "
                        "sample to compensate, which may add noise. Requires half-rate "
                        "Probabilistic tracing with at least two light bounces and Light through "
                        "leaves. Unavailable during incompatible diagnostics. Applies for this "
                        "session.");
    sampling_experiment("Direct material evaluation", s.rt_debug_direct_materials,
                        fast_trace_experiments_available,
                        "Evaluates matched static material programs directly in the main light "
                        "trace. Other programs use the interpreter. Requires half-rate "
                        "Probabilistic tracing with at least two light bounces. Unavailable "
                        "during incompatible diagnostics. Applies for this session.");

    const bool reflection_materials_available = expanded_available &&
        !s.rt_debug_solid_moon && !s.rt_debug_cutout_mask && !s.rt_debug_share_cell_ray;
    sampling_experiment("Direct materials for regular reflections", s.rt_debug_direct_reflect,
                        reflection_materials_available,
                        "Evaluates matched static material programs directly in the regular "
                        "reflection pass. Requires Probabilistic reflections with surface "
                        "textures. Unavailable during incompatible diagnostics or mixed-cell "
                        "ray reuse. Applies for this session.");
    sampling_experiment("Direct materials for sharp reflections", s.rt_debug_direct_sharp,
                        reflection_materials_available,
                        "Evaluates matched static material programs directly in the final "
                        "reflection pass, including wet surfaces, water and glass. Requires "
                        "Probabilistic reflections with surface textures. Unavailable during "
                        "incompatible diagnostics or mixed-cell ray reuse. Applies for this "
                        "session.");
    sampling_experiment("Estimate color for rough reflections", s.rt_debug_rough_estimate,
                        reflection_materials_available && s.rt_debug_direct_reflect,
                        "Samples one coarse tinted texture layer on matched materials for "
                        "rough reflections from dry, nonmetal surfaces. Keeps screen-space "
                        "hits and sharp reflections. Requires Direct materials for regular "
                        "reflections. Applies for this session.");

    bool lean_fog = pt_active && s.rt_debug_lean_fog;
    if (ImGui::Checkbox("Reduce fog probe overhead", &lean_fog)) {
        LogToggle("Reduce fog probe overhead", lean_fog);
        s.rt_debug_lean_fog = lean_fog;
    }
    Hint("Skips probe calculations in volumetric fog whenever no probe is active. Fog probes "
         "remain available. Applies for this session.");

    const auto pipeline_combo = [](const char* label, const char* hint, const char* status,
                                   bool enabled, bool show_status, std::atomic<int>& requested_mode,
                                   const std::atomic<int>& active_mode) {
        constexpr const char* pipelines[] = {"Compute", "Ray generation", "Ray generation + SER"};
        const int last_pipeline = int(std::size(pipelines)) - 1;
        int requested_pipeline = std::clamp(requested_mode.load(), 0, last_pipeline);
        ImGui::BeginDisabled(!enabled);
        if (ImGui::BeginCombo(label, pipelines[requested_pipeline])) {
            for (int i = 0; i <= last_pipeline; ++i) {
                if (ImGui::Selectable(pipelines[i], i == requested_pipeline)) {
                    requested_mode = i;
                    requested_pipeline = i;
                }
            }
            ImGui::EndCombo();
        }
        Hint(hint);
        ImGui::EndDisabled();
        if (show_status || (enabled && requested_pipeline != 0)) {
            const int active = std::clamp(active_mode.load(), 0, last_pipeline);
            ImGui::TextDisabled("%s: %s", status, pipelines[active]);
        }
    };

    const bool can_select_main = probabilistic_reflections && s.rt_half_bounce;
    pipeline_combo("Half-rate main tracing pipeline",
                   "Ray generation shares lists of nearby lamps and is automatic at full rate. "
                   "Experimental SER uses legacy Probabilistic sampling. SER falls back to Compute "
                   "when Prioritize sharp reflections is enabled. Probes, incompatible settings "
                   "and unsupported devices use Compute. Applies for this session.",
                   "Main pipeline in use", can_select_main,
                   probabilistic_reflections || s.rt_debug_main_pipeline.load() != 0,
                   s.rt_debug_main_pipeline, s.rt_active_main_pipeline);

    const bool can_select_reflection = probabilistic_reflections && !sharp_priority;
    pipeline_combo("Reflection tracing pipeline",
                   "The ray generation comparisons use legacy Probabilistic sampling. "
                   "SER groups similar work and checks lights separately for each hit. "
                   "Prioritize sharp reflections, probes, other modes and unsupported devices "
                   "use Compute. Applies for this session.",
                   "Reflection pipeline in use", can_select_reflection,
                   probabilistic_reflections || s.rt_debug_reflection_pipeline.load() != 0,
                   s.rt_debug_reflection_pipeline, s.rt_active_reflection_pipeline);
}
#endif

void ExposureControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Exposure");
    Checkbox("Eye adaptation##pt", s.rt_gi_eye);
    Hint("Automatic exposure brightens dark views and dims bright ones as you look around.");
    ImGui::BeginDisabled(!s.rt_gi_eye);
    Slider("Exposure compensation##pt", s.rt_eye_bias, -3.0f, 3.0f, "%+.2f stops");
    Hint("Raises or lowers the target brightness within the exposure limits below.");
    Slider("Shadow recovery##pt", s.rt_eye_recovery, 0.0f, 1.0f);
    Hint("Lifts the deepest shadows in dim scenes while preserving highlights.");
    Slider("Highlight transition##pt", s.rt_eye_knee, 0.0f, 1.0f, "%.2f stops");
    Hint("Sets how gradually bright areas are protected as exposure increases.");
    Checkbox("Depth-aware local exposure", s.rt_eye_local);
    Hint("Lifts dark areas at different distances separately, within the upper gain limit.");
    ImGui::BeginDisabled(!s.rt_eye_local);
    Slider("Local exposure strength", s.rt_eye_local_strength, 0.0f, 2.5f, "%.2f",
           ImGuiSliderFlags_AlwaysClamp);
    Hint("Sets the strength of local exposure. At 1 it uses the standard strength.");
    ImGui::EndDisabled();
    Slider("Brightens up to##pt", s.rt_gi_eye_max, 1.0f, 16.0f);
    Hint("Limits how much exposure can brighten the image. Set to 1 to prevent brightening.");
    Slider("Dims down to##pt", s.rt_gi_eye_min, 0.25f, 1.0f);
    Hint("Limits how much exposure can dim the image. Set to 1 to prevent dimming.");
    ImGui::EndDisabled();
    Checkbox("Glare##pt", s.rt_glare);
    Hint("Adds a soft glow around bright parts of the picture, such as a sunlit doorway.");
}

// Presets tune sampling and fog work. The map's light, material and fog values stay intact.
void PtQualityControls(BbSettings::Values& s) {
    using BbSettings::PtQuality;
    static constexpr const char* labels[] = {"Low", "Med", "High", "Ultra", "Custom"};
    const auto preset = s.rt_quality.load();
    if (ImGui::BeginCombo("PT Quality", labels[int(preset)])) {
        for (int i = 0; i < IM_ARRAYSIZE(labels); ++i) {
            const bool selected = i == int(preset);
            if (ImGui::Selectable(labels[i], selected) && !selected) {
                BbSettings::SelectPtQuality(static_cast<PtQuality>(i));
                dirty = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    Hint("Changes lighting, reflection samples and fog. Select Custom to edit these settings "
         "and return to them later. Upscaling is independent.");
    if (s.rt_quality != PtQuality::Custom) {
        const char* fog = !s.rt_fog ? "off" : s.rt_fog_physics ? "dynamic" : "lit";
        const int reflection_rays = s.rt_reflect ? s.rt_reflect_rays.load() : 0;
        ImGui::TextDisabled("%d light bounce%s  /  %d reflection ray%s  /  Fog %s",
                            s.rt_bounce_count.load(), s.rt_bounce_count == 1 ? "" : "s",
                            reflection_rays, reflection_rays == 1 ? "" : "s", fog);
        return;
    }

    ImGui::SeparatorText("Lighting");
    Checkbox("Disable player light##pt", s.rt_player_light_off);
    Hint("Turns off the invisible lamp that lights the area around your character.");
    Checkbox("Disable fill lights##pt", s.rt_fill_lights_off);
    Hint("Turns off lights used to imitate sky light and bounced light throughout the game.");
    SliderInt("Light bounces##pt", s.rt_bounce_count, 1, 4);
    Hint("Limits how many times indirect light can bounce between surfaces.");
    ImGui::BeginDisabled(s.rt_bounce_count <= 1);
    Checkbox("Extra indirect light samples##pt", s.rt_extra_indirect);
#if defined(BB_SHARC) && !defined(BB_PT_PUBLIC)
    if (s.rt_active_sharc) {
        Hint("Doubles the number of screen samples that update SHaRC to reduce grain in shaded "
             "areas. Requires at least two light bounces.");
    } else
#endif
    {
        Hint("Samples bounced light twice per cache update to reduce grain in shaded areas. "
             "Requires at least two light bounces.");
    }
    ImGui::EndDisabled();
    Checkbox("Exact close bounces##pt", s.rt_close_bounces);
    Hint("Traces extra shadow rays for nearby hits to keep tight corners and creases shaded.");
    Checkbox("Bounced light at half rate##pt", s.rt_half_bounce);
    Hint("Traces indirect light on alternating pixels each frame. This saves work and can add grain.");
    static constexpr const char* lamp_modes[] = {
        "Every lamp in reach", "One sampled lamp",
#ifndef BB_PT_PUBLIC
        "None on visible surfaces (debug)",
#endif
    };
    int mode = std::clamp(s.rt_lamp_rays.load(), 0, IM_ARRAYSIZE(lamp_modes) - 1);
    if (ImGui::Combo("Lamp shadow rays##pt", &mode, lamp_modes, IM_ARRAYSIZE(lamp_modes))) {
        Store(s.rt_lamp_rays, mode, true);
    }
    Hint("Sampling one lamp per pixel costs less. Sampling every lamp reduces noise where lights overlap.");

    // These controls work with path tracing even when reflections and volumetric fog are off.
    ImGui::SeparatorText("Foliage");
    Checkbox("RT foliage", s.rt_foliage);
    Hint("Lets leaves and grass cast shadows while light passes through the gaps. "
         "Turning this off can make plants and the ground beneath them look brighter.");
    ImGui::BeginDisabled(!s.rt_foliage);
    static constexpr const char* foliage_modes[] = {"Automatic", "Marks only"};
    const bool marks_only = s.rt_manual_static_foliage;
    if (ImGui::BeginCombo("Foliage classification", foliage_modes[marks_only])) {
        for (int i = 0; i < IM_ARRAYSIZE(foliage_modes); ++i) {
            const bool selected = i == int(marks_only);
            if (ImGui::Selectable(foliage_modes[i], selected) && !selected) {
                Store(s.rt_manual_static_foliage, i == 1, true);
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    Hint("Automatic detects plants and respects saved marks. Marks only gives leaf lighting "
         "to plants marked as foliage, so unmarked plants may look darker. "
         "Swaying trees look the same in both modes.");
    Checkbox("Light through leaves##pt", s.rt_leaf_light);
    Hint("Lets leaves glow when lit from behind, so they look lighter in sunlight or lamplight.");
    Checkbox("Solid leaves for bounced light##pt", s.rt_foliage_solid);
    Hint("Stops light reflected from nearby surfaces from passing through gaps between leaves. "
         "This can improve performance and make shade under plants darker.");
    ImGui::EndDisabled();
}

void ReflectionControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Reflections");
    Checkbox("RT reflections", s.rt_reflect);
    Hint("Reflects nearby surfaces and lights in wet stone, polished metal and glass.");

    // Sharp metal highlights also affect direct lighting.
    Checkbox("Sharp metal highlights", s.rt_sharp_metal);
    Hint("Sharpens glints on metal surfaces such as weapons and railings.");

    ImGui::BeginDisabled(!s.rt_reflect);
    if (s.rt_light_sampling == BbSettings::LightSampling::Probabilistic) {
        ImGui::BeginDisabled(s.rt_path_denoiser != 1);
        Checkbox("Prioritize sharp reflections", s.rt_prioritize_sharp_reflections);
        Hint("Gives smoother opaque surfaces more reflection samples within the same sample "
             "budget. May increase diffuse noise. Requires DLSS Ray Reconstruction and RT "
             "reflections. Works at either bounce rate.");
        ImGui::EndDisabled();
    }
    Checkbox("Metal reflections", s.rt_metal_reflections);
    Hint("Lets metal surfaces reflect nearby objects and lights.");
    Checkbox("Light through glass", s.rt_glass_through);
    Hint("Lets light pass through glass panes and lamp covers marked as glass.");
    ImGui::BeginDisabled(!s.rt_glass_through);
    Checkbox("See-through glass", s.rt_glass_see_through);
    Hint("Shows the view behind glass along with reflections on the pane. "
         "Requires Light through glass.");
    ImGui::BeginDisabled(!s.rt_glass_see_through);
    Checkbox("Glass refraction", s.rt_glass_refraction_on);
    Hint("Slightly shifts the view through glass, as a real pane would. "
         "Requires See-through glass.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    Checkbox("Full-res mirror reflections", s.rt_reflect_sharp);
    Hint("Sharpens reflections in mirrors and glass. Turning it off can improve frame rate "
         "and soften reflections.");

    if (s.rt_quality == BbSettings::PtQuality::Custom) {
        SliderInt("Reflection rays", s.rt_reflect_rays, 1, BbSettings::ReflectRaysMax);
        const auto tiers = BbSettings::ReflectRaysByTier(s.rt_reflect_rays, s.rt_extra_rough);
        char hint[192];
        std::snprintf(hint, sizeof(hint),
                      "Rays per cell by surface finish. Glossy %d, medium %d, rough %d. "
                      "More rays reduce grain in wet stone, metal and glass.",
                      tiers.glossy, tiers.mid, tiers.rough);
        Hint(hint);
        ImGui::BeginDisabled(s.rt_reflect_rays <= 1);
        Checkbox("Extra rough reflection samples##pt", s.rt_extra_rough);
        Hint("Adds a ray on medium and rough surfaces to reduce grain, up to the glossy ray count. "
             "Requires at least two reflection rays.");
        ImGui::EndDisabled();
        SliderInt("Reflection bounces", s.rt_reflect_bounces, 1, 4);
        Hint("Sets how many surfaces a reflection can follow through glass or between mirrors.");

        Checkbox("Stabilize rough reflections", s.rt_stable_reflections);
        Hint("Smooths rough reflections across frames. With Probabilistic light sampling, "
             "it can cause bright flickering while moving.");
        Checkbox("PT Water##pt", s.rt_water);
        Hint("Traces water reflections and refraction. Requires RT reflections. Some water changes "
             "take full effect at the next game start.");
    }
    ImGui::EndDisabled();
}

void SharpeningControls(BbSettings::Values& s) {
    Checkbox("Sharpening (RCAS)", s.sharpen);
    ImGui::BeginDisabled(!s.sharpen);
    Slider("Sharpness", s.sharpness, 0.0f, 2.0f);
    Hint("Up to 1 uses the upscaler sharpening pass (RCAS). Values above 1 add another RCAS pass. Ctrl+click the slider to enter an exact value.");
    ImGui::EndDisabled();
}

void UpscalingControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Temporal upscaling");
    static const char* upscalers[] = {"Off", "FSR 3.1", "FSR 4 (INT8)", "FSR 4.1.1 (experimental)",
                                     "TAA (native anti-aliasing)", "DLSS (NVIDIA RTX)", "FSR 4.1.2 (experimental)"};
    static const char* later[] = {"XeSS"};
    int upscaler = s.upscaler;
    if (ImGui::BeginCombo("Upscaler", kFsr41Family && IsFsr41(upscaler) ? Fsr41Ui::Text(Fsr41Ui::Family)
                                                                       : upscalers[upscaler])) {
        static const int order[] = {BbSettings::UpscalerOff, BbSettings::UpscalerFsr3,
            BbSettings::UpscalerFsr4,
#ifndef _WIN32
            BbSettings::UpscalerFsr411,
#endif
            BbSettings::UpscalerFsr412,
            BbSettings::UpscalerTaa, BbSettings::UpscalerDlss};
        static_assert(sizeof(order) / sizeof(*order) == BbSettings::UpscalerCount - kFsr41Family);
        for (const int i : order) {
            const bool supported = i == BbSettings::UpscalerFsr4 ? s.fsr4_supported.load()
                : i == BbSettings::UpscalerFsr411 ? s.fsr411_supported.load()
                : i == BbSettings::UpscalerFsr412 ? (kFsr41Family ? AnyFsr41() : s.fsr412_replay_supported.load())
                : i == BbSettings::UpscalerDlss   ? s.dlss_supported.load() : true;
            ImGui::BeginDisabled(!supported);
            const bool family = kFsr41Family && i == BbSettings::UpscalerFsr412;
            if (ImGui::Selectable(family ? Fsr41Ui::Text(Fsr41Ui::Family) : upscalers[i],
                                  family ? IsFsr41(upscaler) : i == upscaler)) {
                if (family) {
                    if (!IsFsr41(upscaler)) {
                        bool restored=false;
                        if(s.FsrMethodSupported(s.fsr41_version,s.fsr411_backend)) {
                            Store(s.upscaler,s.fsr41_version.load(),true);
                            restored=true;
                        }
                        if(!restored) for (const auto& route : Fsr41Routes) {
                            if (!s.FsrMethodSupported(route.version, route.backend)) continue;
                            Store(s.fsr41_version, route.version, true);
                            Store(s.fsr411_backend, route.backend, true);
                            Store(s.upscaler, route.version, true);
                            break;
                        }
                    }
                } else Store(s.upscaler, i, true);
                BbSettings::SelectUpscaler(s.upscaler);
            }
            ImGui::EndDisabled();
            if (!supported) {
                ImGui::SameLine();
                if (family) {
                    ImGui::TextDisabled("- %s", Fsr41Ui::Text(Fsr41Ui::Unavailable));
                } else if (i == BbSettings::UpscalerFsr411 || i == BbSettings::UpscalerFsr412) {
                    ImGui::TextDisabled("- unavailable");
                    const char* problem = i == BbSettings::UpscalerFsr412 ? s.fsr412_problem.load()
                                                                          : s.fsr411_problem.load();
                    if (problem) Hint(problem);
                } else {
                    ImGui::TextDisabled("- unsupported by this GPU");
                }
            }
        }
        for (const char* name : later) {
            ImGui::BeginDisabled();
            ImGui::Selectable(name, false);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("- in development");
        }
        ImGui::EndCombo();
    }
#ifdef _WIN32
    const bool fsr411_selected = IsFsr41(s.upscaler);
    const std::string settings_button = std::string(Fsr41Ui::Text(Fsr41Ui::Settings))+"##FSR41SettingsButton";
    ImGui::BeginDisabled(!fsr411_selected);
    if (ImGui::Button(settings_button.c_str())) ImGui::OpenPopup("###FSR41Settings");
    ImGui::EndDisabled();
    if (fsr411_selected) {
        ImGui::SameLine();
        for (const auto& route : Fsr41Routes) if (route.version==s.upscaler && route.backend==s.fsr411_backend)
            ImGui::TextDisabled("%s: %s", Fsr41Ui::Text(Fsr41Ui::Selected), route.title);
    } else if (!AnyFsr41()) ImGui::TextDisabled("%s", Fsr41Ui::Text(Fsr41Ui::Unavailable));
    Fsr41Settings();
    if (const char* problem = s.fsr4_method_problem.load(); problem && fsr411_selected) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", problem);
        ImGui::PopTextWrapPos();
    }
#endif
    if (const char* problem = s.dlss_problem.load(); problem && upscaler == BbSettings::UpscalerDlss) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "DLSS: %s", problem);
    }
    if (const char* problem = s.fsr4_problem.load()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "FSR 4 unavailable: %s", problem);
        if (!BbSettings::IsFsr4(s.upscaler))
            ImGui::TextUnformatted("The selected mode is active. You can select FSR 4 again.");
        ImGui::PopTextWrapPos();
    }
    if (s.UpscalerFallbackActive()) {
        ImGui::TextWrapped("%s", Fsr41Ui::Text(Fsr41Ui::FallbackActive));
        if (ImGui::Button(Fsr41Ui::Text(Fsr41Ui::Retry))) {
            BbSettings::SelectUpscaler(s.upscaler);
        }
    }
    if (BbSettings::IsFsr4(s.upscaler)) {
        if (s.upscaler == BbSettings::UpscalerFsr412) {
#ifdef _WIN32
            Hint("FSR 4.1.2 uses AMD SDK 2.4 through Vulkan or the AMD DX12 bridge. Both FSR 4.1.1 methods remain available.");
#else
            Hint("FSR 4.1.2 replays the model passes recorded from AMD's SDK 2.4 DLL (folder fsr4_412), in the same way as FSR 4.1.1. To record a set: tools/fsr4cap with FSR_VERSION=4.1.2.");
#endif
        } else if (s.upscaler == BbSettings::UpscalerFsr411) {
#ifdef _WIN32
            Hint("FSR 4.1.1 temporal upscaling uses the method selected above. AMD DX12 is included in the Windows package; Vulkan assets can be downloaded in the launcher. Quality presets and sharpening apply to both methods.");
#else
            Hint("FSR 4.1.1 uses the Vulkan model passes. One model covers Native through Performance, with another for Ultra Performance. See tools/fsr4cap/build_assets.sh for asset preparation.");
#endif
        } else {
            Hint("FSR 4 INT8 uses the v07 model from the AMD FidelityFX SDK. Higher quality than FSR 3.1, with more GPU work. Changing presets rebuilds the model and may pause briefly. Assets: tools/fetch_fsr4_assets.sh.");
        }
        bool fixed_exposure = false;
#ifdef _WIN32
        fixed_exposure = BbSettings::WindowsAutoExposureFixed(s.upscaler, s.fsr411_backend);
#endif
        if (fixed_exposure) {
            // Show the active automatic behavior without overwriting the preference
            // retained for the providers where exposure remains configurable.
            bool automatic = true;
            ImGui::BeginDisabled();
            ImGui::Checkbox("FSR 4: auto exposure", &automatic);
            ImGui::EndDisabled();
            ImGui::TextDisabled("%s", Fsr41Ui::Text(Fsr41Ui::AutoExposureAutomatic));
        } else Checkbox("FSR 4: auto exposure", s.fsr4_auto_exposure);
        Checkbox("FSR 4: invert jitter", s.fsr4_invert_jitter);
        if (!fixed_exposure)
            Hint("Ghosting diagnostics: FSR 4 uses exposure to normalize color and decide when to discard history. These options apply immediately.");
    }
    const bool upscaler_on = s.upscaler != BbSettings::UpscalerOff;
    const bool taa = s.upscaler == BbSettings::UpscalerTaa;
    ImGui::BeginDisabled(!upscaler_on);
    ImGui::BeginDisabled(taa);
    int preset = taa ? BbSettings::NativeAA : s.preset.load();
    char preset_label[64];
    std::snprintf(preset_label, sizeof(preset_label), "%s (x%.1f)", BbSettings::PresetName(preset),
                  BbSettings::PresetScale(preset));
    if (ImGui::BeginCombo("Preset", preset_label)) {
        for (int i = 0; i < BbSettings::PresetCount; ++i) {
            char label[64];
            const float scale = BbSettings::PresetScale(i);
            const int output = s.output_res;
            std::snprintf(label, sizeof(label), "%s (x%.1f, render %dx%d)",
                          BbSettings::PresetName(i), scale,
                          int(std::lround(BbSettings::OutputWidths[output] / scale / 2) * 2),
                          int(std::lround(BbSettings::OutputHeights[output] / scale / 2) * 2));
            if (ImGui::Selectable(label, i == preset)) {
                Store(s.preset, i, true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (taa) {
        ImGui::TextWrapped("TAA smooths the scene at output resolution without FSR upscaling. The saved upscaling preset returns when you select an upscaler.");
    }
    ImGui::Text("Active scene resolution: %d x %d", s.active_render_width.load(),
                s.active_render_height.load());
    if (BbSettings::FixedRenderSession()) {
        ImGui::Text("Startup preset: %s", BbSettings::PresetName(s.startup_preset));
        if (const char* automatic = std::getenv("BB_AUTO_RENDER_RES");
            automatic && automatic[0] == '1') {
            Hint("At outputs other than 1080p, the scene resolution is patched at startup. Changes to the preset or output require a restart. This saves GPU work on older GPUs. Non-16:9 outputs always use this path to keep camera and HUD geometry synchronized.");
        } else {
            Hint("BB_RENDER_RES fixes the scene resolution at startup. Remove this explicit override to allow live resolution and preset changes. Changes to aspect ratio still require a restart.");
        }
    } else {
        Hint("Native AA uses the upscaler for anti-aliasing. Other presets reduce scene resolution relative to the output. The HUD is drawn at output resolution. Preset changes apply on the next frame in a live session.");
    }
    Checkbox("Subpixel jitter", s.jitter);
    Hint("The camera shifts by a fraction of a pixel each frame so the upscaler can recover detail across multiple frames. Without jitter, it only smooths using frame history.");

    ImGui::SeparatorText("Reactive mask");
    ImGui::BeginDisabled(taa);
    Checkbox("Enable mask", s.reactive);
    Hint("Marks transparent effects such as particles and fog so the upscaler relies less on history. Reduces trails, but can increase shimmer behind those effects.");
    ImGui::BeginDisabled(!s.reactive);
    Slider("Scale", s.reactive_scale, 0.0f, 4.0f);
    Slider("Threshold", s.reactive_threshold, 0.0f, 1.0f);
    Slider("Maximum", s.reactive_max, 0.0f, 1.0f);
    bool show_mask = s.debug_view == BbSettings::DebugReactive;
    if (ImGui::Checkbox("Show mask (debug)", &show_mask)) {
        s.debug_view = show_mask ? BbSettings::DebugReactive : BbSettings::DebugNone;
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    // Off on this GPU whatever the setting (vk_object_motion.cpp): greyed out, with the reason.
    const char* motion_unavailable = s.object_motion_unavailable.load();
    ImGui::BeginDisabled(motion_unavailable != nullptr);
    Checkbox("Object motion vectors", s.object_motion);
    ImGui::EndDisabled();
    if (motion_unavailable) {
        ImGui::TextDisabled("%s", motion_unavailable);
    }
    Hint("Accurate vectors for animated objects reduce breakup on clothing and weapons during movement. Static geometry receives no extra pass. Changes require a restart.");
#ifdef _WIN32
    const bool cache_available = !motion_unavailable && s.object_motion &&
        (s.upscaler == BbSettings::UpscalerFsr3 || BbSettings::IsFsr4(s.upscaler));
    ImGui::BeginDisabled(!cache_available);
    Checkbox(Fsr41Ui::Text(Fsr41Ui::MotionCacheLabel), s.object_motion_cache);
    ImGui::EndDisabled();
    Hint(Fsr41Ui::Text(Fsr41Ui::MotionCacheHelp));
    if (cache_available && BbSettings::FsrSettingsNeedRestart()) {
        const bool active = s.startup_object_motion_cache && s.startup_object_motion &&
            (s.startup_upscaler == BbSettings::UpscalerFsr3 || BbSettings::IsFsr4(s.startup_upscaler));
        ImGui::TextDisabled("Startup cache mode: %s; changes apply after restart", active ? "On" : "Off");
    }
#endif
    bool show_motion = s.debug_view == BbSettings::DebugMotion;
    if (ImGui::Checkbox("Show motion vectors (debug)", &show_motion)) {
        s.debug_view = show_motion ? BbSettings::DebugMotion : BbSettings::DebugNone;
    }
    Hint("Red/green: horizontal/vertical motion magnitude (8 render pixels per frame = full brightness). Blue: current-frame object-target coverage; depth validity is checked separately. White in the legacy view indicates a rejected object vector.");
    ImGui::EndDisabled(); // upscaler off

}

bool PathTracingRequested(const BbSettings::Values& s) {
    return s.rt_supported && s.rt_path && !s.rt_bounce_problem;
}

bool PathTracingActive(const BbSettings::Values& s) {
    return PathTracingRequested(s) && s.startup_rt_shadows;
}

#ifndef BB_PT_PUBLIC
void CancelSunMark(BbSettings::Values& s) {
    if (!sun_marking) return;
    s.rt_sun_action = 7;
    sun_marking = false;
}
#endif

void PathTracingControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Path tracing");
    const char* rt_problem = s.rt_problem.load();
    const char* bounce_problem = s.rt_bounce_problem;
    const bool rt_started = s.rt_supported && s.startup_rt_shadows;
    ImGui::BeginDisabled(!s.rt_supported);
    bool rt = s.rt_shadows;
    if (ImGui::Checkbox("Path tracing (RT)", &rt)) {
        Store(s.rt_shadows, rt, true);
        Store(s.rt_path, rt, true);
    }
    ImGui::EndDisabled();
    Hint("F10 toggles path tracing. The first time you enable it, restart the game to prepare "
         "the high-detail geometry. Switching it off restores the game's lighting.");
    if (rt_problem || bounce_problem) {
        ImGui::TextWrapped("%s", rt_problem ? rt_problem : bounce_problem);
    } else if (s.rt_path && !rt_started) {
        ImGui::TextDisabled("Restart the game to enable path tracing.");
    }
    // Allow these preferences to be set before the first path tracing restart.
    ImGui::BeginDisabled(!PathTracingRequested(s));
    ImGui::Indent();
    // Keep the sampler in place when the selected denoiser expands its own controls.
    PtLightSamplingControl(s, PathTracingActive(s));
    PtDenoiserControl(s, PathTracingActive(s));
    if (BbSettings::RrPriority()) {
        ImGui::TextWrapped("Ray Reconstruction turns on live resolution and turns off Sharp UI "
                           "and depth of field at startup.");
    }
    Checkbox("Precise ray origins", s.rt_precise_ray_origins);
    Hint("Starts the first bounced light rays closer to the visible surface to reduce light "
         "leaks. This can increase GPU cost.");
    ImGui::BeginDisabled(!s.rt_reflect);
    Checkbox("Precise reflection origins", s.rt_precise_reflection_origins);
    Hint("Starts ordinary reflection rays closer to the visible surface. "
         "This can increase GPU cost.");
    ImGui::EndDisabled();
    PtQualityControls(s);
    ReflectionControls(s);
    ImGui::Unindent();
    ImGui::EndDisabled();
}

#ifndef BB_PT_PUBLIC
void SpriteSubsection(const char* title, void (*controls)(), bool disabled = false) {
    if (ImGui::TreeNodeEx(title, ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::BeginDisabled(disabled);
        controls();
        ImGui::EndDisabled();
        ImGui::TreePop();
    }
}

void FogAppearanceControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Fog appearance");
    if (!s.rt_fog) {
        ImGui::TextDisabled("Enable volumetric fog to preview these settings.");
    }
    ImGui::BeginDisabled(!s.rt_fog);
    const bool keep_game_fog = s.rt_keep_game_fog;
    if (keep_game_fog) {
        ImGui::TextWrapped("Keep game's own fog overrides the game's fog strength and "
                           "turns off far haze. Turn it off in the Volumetric fog tab to edit those settings.");
    }
    // The fog per area (RtAreaFog): whose look is in use here, and buttons to undo it.
    {
        using BbSettings::FogLook::Bit;
        using BbSettings::FogLook::Key;
        const int area = s.rt_fog_area_map, areas = s.rt_fog_area_count;
        const BbSettings::FogLook::Mask own = s.rt_fog_area_own,
                                        shared = s.rt_fog_area_shared;
        // A colour's three keys count once.
        const BbSettings::FogLook::Mask colour_tails =
            Bit(Key::ColourG) | Bit(Key::ColourB) | Bit(Key::FarColourG) | Bit(Key::FarColourB);
        const int keys = std::popcount(own & ~colour_tails);
        const int shared_keys = std::popcount(shared & ~colour_tails);
        const std::string here = AreaText(area);
        if (area == 0) {
            ImGui::TextDisabled("Area not known yet: the fog values below are the defaults, "
                                "rt_areas.txt's area 0 (fog of their own: %d areas and "
                                "times of day)",
                                areas);
        } else if (own != 0 || shared != 0) {
            ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f),
                               "%s: %d fog value%s of its own, %d the area's for every time "
                               "of day",
                               here.c_str(), keys, keys == 1 ? "" : "s", shared_keys);
        } else {
            ImGui::TextDisabled("%s: the default fog", here.c_str());
        }
        ImGui::BeginDisabled(area == 0 || own == 0);
        if (ImGui::Button("Use the defaults here##fog")) {
            std::printf("Menu: %s's own fog removed\n", here.c_str());
            s.rt_fog_action = 3;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(area == 0 || (own == 0 && shared == 0));
        if (ImGui::Button("Make this area's fog the defaults##fog")) {
            // Writes the look in use to area 0 of rt_areas.txt (every key). This area keeps
            // its own values, so a later change of the defaults leaves it as it is.
            s.rt_fog_action = 4;
            std::printf("Menu: %s's fog made the defaults\n", here.c_str());
        }
        ImGui::EndDisabled();
        Hint("A fog value with a marker shows the value in use where you stand. Moving it "
             "makes it this area's own at this time of "
             "day, marked 'own' (saved in rt_areas.txt when you let go). A value marked "
             "'area' is kept by the area for every time of day. The other values follow the "
             "defaults: area 0 of rt_areas.txt, then bbport.ini. Click a marker to remove "
             "that value. Use the defaults here: removes this time of day's own fog values. "
             "Make this area's fog the defaults: writes the look here to area 0 for every "
             "area without its own. This area keeps its values.");
    }
    ImGui::BeginDisabled(keep_game_fog);
    {
        FogEdit::LookSlider("The game's own fog##pt", FogEdit::Key::GameFog, 0.0f, 1.0f, "%.2f",
                            "How much of the game's own distance and height fog stays "
                            "while the volumetric fog runs. 1: as the game draws it, under "
                            "the volumetric fog. 0: gone, and the game's backdrop pieces, "
                            "which it fogs less, fog like the rest. With the volumetric "
                            "fog off the game's fog is never touched.");
    }
    ImGui::EndDisabled();
    FogEdit::LookSlider("Fog density##pt", FogEdit::Key::Density, 0.0f, 0.1f, "%.4f",
                        "How thick the fog is at the ground everywhere, per metre. 0.015: "
                        "a tenth of the light is lost over 7 m.");
    FogEdit::LookSlider("Fog height##pt", FogEdit::Key::Height, 0.1f, 20.0f, "%.1f m",
                        "How high over the ground the fog reaches before it thins to a "
                        "third. The ground is taken as 1.7 m under the camera.");
    FogEdit::LookSlider("Fog wind##pt", FogEdit::Key::Wind, 0.0f, 5.0f, "%.2f m/s",
                        "How fast the fog's wisps drift when the game's wind is not "
                        "followed: with the slider below at 0, or before any marked "
                        "sprite in the area has shown the wind. The direction is the "
                        "fog's own, not the game's.");
    FogEdit::LookSlider("Fog follows the game's wind##pt", FogEdit::Key::WindFollow, 0.0f,
                        10.0f, "%.2fx",
                        "The fog drifts with the game's wind, turning, gusting and dying "
                        "down with its mist and smoke, at this multiple of their speed. "
                        "The wind is measured from the marked sprites in view; with none "
                        "in view the fog keeps the wind last measured in the area, and "
                        "before that it drifts by Fog wind. 0: Fog wind only.");
    ImGui::TextDisabled("The game's wind now: %.2f m/s, followed %d%% (%d sprites)",
                        std::hypot(s.rt_game_wind_x.load(), s.rt_game_wind_z.load()),
                        int(s.rt_game_wind_trust.load() * 100.0f + 0.5f),
                        s.rt_game_wind_sprites.load());
    FogEdit::LookSlider("Fog glow toward lights##pt", FogEdit::Key::Forward, 0.0f, 0.9f,
                        "%.2f",
                        "How much the fog glows when you look toward the moon or a lamp "
                        "through it (forward scattering). 0: the same from every side.");
    FogEdit::LookSlider("Share of the glow##pt", FogEdit::Key::ForwardShare, 0.0f, 1.0f,
                        "%.2f",
                        "How much of the fog's light takes part in that glow. The rest "
                        "spreads evenly, so a beam crossing the room still shows from the "
                        "side. 1: all of it glows toward the light.");
    FogEdit::LookSlider("Fog ambient light##pt", FogEdit::Key::Ambient, 0.0f, 4.0f, "%.2f",
                        "The fog's light from the bounced light around it (the same volume "
                        "that lights smoke and mist). 1: physical.");
    FogEdit::LookSlider("Fog moon light##pt", FogEdit::Key::Moon, 0.0f, 4.0f, "%.2f",
                        "The moon's light in the fog, shadowed by the scene (light shafts). "
                        "1: physical.");
    FogEdit::LookSlider("Fog lamp light##pt", FogEdit::Key::Lamps, 0.0f, 4.0f, "%.2f",
                        "The lamps' light in the fog, shadowed by the scene (a lamp's glow "
                        "and beams). 1: physical.");
    FogEdit::LookSlider("Fog window beam##pt", FogEdit::Key::WindowBeam, 0.25f, 32.0f,
                        "%.1fx",
                        "How bright window beams are in the fog, and only there: the beam "
                        "of a window that shines (its Window light) and the moon's beam "
                        "through a tinted window (Window diffusion below 1). Raise this to "
                        "make a shaft show, not the fog's density or the window's light: "
                        "surfaces and the rest of the fog stay as they are.");
    FogEdit::LookSlider("Dust in window beams##pt", FogEdit::Key::BeamDust, 0.0f, 0.1f,
                        "%.4f",
                        "Fine dust in the air that only window beams light, per metre. It "
                        "adds to the fog's density for them alone, so thin air shows a "
                        "shaft while mist that is already thick barely changes. Fog window "
                        "beam multiplies instead and makes mist in a beam glare. 0: none.");
    FogEdit::LookSlider("Fog distance##pt", FogEdit::Key::Distance, 8.0f, 200.0f, "%.0f m",
                        "How far from the camera this fog is worked out; the sky is fogged "
                        "to this distance. Shorter puts more of its detail near you. It "
                        "fades out over its last quarter; past it the Far haze below takes "
                        "over.");
    FogEdit::LookColour("Fog colour##pt", FogEdit::Key::ColourR,
                        "The colour of the fog's own glow (white: the light's colour).");
    ImGui::SeparatorText("Wisps");
    WispSettings(s.rt_reactive_mist);
    ImGui::SeparatorText("Far haze");
    ImGui::BeginDisabled(keep_game_fog);
    FogEdit::LookSlider("Far haze density##pt", FogEdit::Key::FarDensity, 0.0f, 0.1f, "%.4f",
                        "A second layer of fog for the distance, with its own thickness "
                        "per metre, so the fog above can suit the air near you and this "
                        "one far streets and rooftops. 0: none. 0.01: half of what lies "
                        "70 m into the haze is hidden.",
                        ImGuiSliderFlags_Logarithmic);
    {
        // The game's own distance fog here, in this layer's terms.
        const float amount = s.rt_fog_game_amount, start = s.rt_fog_game_start,
                    density = s.rt_fog_game_density;
        ImGui::BeginDisabled(amount <= 0.0f);
        if (ImGui::Button("Start from the game's fog##far")) {
            std::printf("Menu: far haze from the game's fog: density %.4f, start %.1f m, at "
                        "most %.2f\n",
                        density, start, amount);
            FogEdit::Set(FogEdit::Key::FarDensity, density);
            FogEdit::Set(FogEdit::Key::FarStart, start);
            FogEdit::Set(FogEdit::Key::FarMax, amount);
        }
        ImGui::EndDisabled();
        if (amount > 0.0f) {
            ImGui::SameLine();
            ImGui::TextDisabled("density %.4f from %.0f m, at most %.2f", density, start,
                                amount);
        }
        Hint("Copies the density, start and maximum of the game's own distance fog where "
             "you stand, now lit by the path-traced sky, moon and lights instead of one "
             "fixed colour. The game's fog stays on top until you turn The game's own fog "
             "down. Greyed: the game has no distance fog here, or it is not read yet.");
    }
    ImGui::BeginDisabled(FogEdit::Value(FogEdit::Key::FarDensity) <= 0.0f);
    FogEdit::LookSlider("Far haze start##pt", FogEdit::Key::FarStart, 0.0f, 500.0f, "%.0f m",
                        "How far from you the haze begins. Nearer than this there is none; "
                        "past it it builds up with distance.");
    {
        // The haze's floor is a height in this area's world, so it needs the area.
        ImGui::BeginDisabled(!FogEdit::AreaKnown());
        FogEdit::LookCheckbox(
            "Far haze has a floor##pt", FogEdit::Key::FarFloorOn,
            "On: the haze lies in the low ground. It is whole at the floor's height and "
            "below, thins above it (Far haze height) and stays where it is as you climb "
            "or look round, so a valley seen from above fills while the air up here "
            "clears. Off: it is whole at your eye level and below wherever you stand, "
            "which draws a line at the horizon when the height is small.");
        const float eye = s.rt_camera_at[1];
        const auto floor_at = [&](float height, const char* from) {
            std::printf("Menu: far haze floor at %.1f m (%s; the camera is at %.1f m)\n",
                        height, from, eye);
            FogEdit::Set(FogEdit::Key::FarFloor, height);
            FogEdit::Set(FogEdit::Key::FarFloorOn, 1.0f);
        };
        ImGui::BeginDisabled(s.rt_probe_hit_valid == 0);
        if (ImGui::Button("Floor at the picked point##far")) {
            floor_at(s.rt_probe_hit[1], "the picked point");
        }
        ImGui::EndDisabled();
        Hint("Right-click the lowest ground you can see from here, then press this: the "
             "floor goes to that point's height. Greyed: nothing is picked.");
        ImGui::SameLine();
        if (ImGui::Button("Floor at my eye level##far")) {
            floor_at(eye, "the camera's height");
        }
        Hint("Puts the floor at the height of your eyes. Press it in the lowest place of "
             "the area, or anywhere and drag the floor down from there.");
        {
            // The game's own height fog here, in this layer's terms.
            const float amount = s.rt_fog_game_floor_amount, under = s.rt_fog_game_floor_under,
                        span = s.rt_fog_game_floor_span;
            ImGui::BeginDisabled(amount <= 0.0f);
            if (ImGui::Button("Floor from the game's height fog##far")) {
                floor_at(eye - under, "the game's height fog");
                FogEdit::Set(FogEdit::Key::FarHeight, span / 3.0f);
            }
            ImGui::EndDisabled();
            if (amount > 0.0f) {
                ImGui::SameLine();
                ImGui::TextDisabled("%.0f m %s you, building up over %.0f m", std::abs(under),
                                    under >= 0.0f ? "under" : "over", span);
            }
            Hint("Puts the floor where the game's own height fog is whole in this area, "
                 "and sets Far haze height to a third of the height that fog builds up "
                 "over. Greyed: the game has no fog that thickens downward here, or it is "
                 "not read yet.");
        }
        ImGui::BeginDisabled(FogEdit::Value(FogEdit::Key::FarFloorOn) == 0.0f);
        FogEdit::LookDrag("Far haze floor##pt", FogEdit::Key::FarFloor, 0.25f, "%.1f m",
                          "The floor's height in the area's world. Drag it, or "
                          "Ctrl+click to type. The line below says where that is against "
                          "your eyes.");
        {
            const float under = eye - FogEdit::Value(FogEdit::Key::FarFloor);
            ImGui::TextDisabled("The floor is %.1f m %s your eyes", std::abs(under),
                                under >= 0.0f ? "under" : "over");
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
    }
    FogEdit::LookSlider("Far haze height##pt", FogEdit::Key::FarHeight, 0.0f, 500.0f,
                        "%.0f m",
                        "How high over its floor the haze reaches before it thins to a "
                        "third. With a floor, try half the depth of the valley. Without "
                        "one this is counted from your eye level: low gives only a band at "
                        "the horizon, high hazes the sky over. 0: no limit, the haze is as "
                        "thick at every height.");
    FogEdit::LookSlider("Far haze most##pt", FogEdit::Key::FarMax, 0.0f, 1.0f, "%.2f",
                        "The most of the picture the haze may hide, however far away: below "
                        "1 the far skyline and the sky still show through.");
    FogEdit::LookSlider("Far haze over the sky##pt", FogEdit::Key::FarOverSky, 0.0f, 1.0f,
                        "%.2f",
                        "How much of the haze is laid over the sky itself. The game's sky "
                        "has its own haze painted in, and this one is dimmer than it, so "
                        "at 1 a tall haze darkens the sky toward the horizon. 0: the sky "
                        "is left as drawn and only the scenery takes the haze.");
    FogEdit::LookSlider("Far haze sky light##pt", FogEdit::Key::FarSky, 0.0f, 4.0f, "%.2f",
                        "The haze's light from the sky toward the horizon, with the area's "
                        "sky colour and brightness. Dimmed where the haze lies under a "
                        "roof or underground.");
    FogEdit::LookSlider("Far haze moon light##pt", FogEdit::Key::FarSun, 0.0f, 4.0f, "%.2f",
                        "The moon's (or sun's) light in the haze, brighter looking toward "
                        "it (Fog glow toward lights). Shadowed only roughly: dark "
                        "underground, but no light shafts; those come from the fog above.");
    FogEdit::LookSlider("Far haze lights glow##pt", FogEdit::Key::FarLights, 0.0f, 4.0f,
                        "%.2f",
                        "The glow of the area's long distance lights (Placed lights) in the "
                        "haze around them, without shadows. 0: none.");
    FogEdit::LookColour("Far haze colour##pt", FogEdit::Key::FarColourR,
                        "The colour of the haze's own glow (white: the light's colour).");
    ImGui::EndDisabled(); // Far haze density
    ImGui::EndDisabled(); // Keep the separate mist controls available with the game's fog.
    ImGui::SeparatorText("Mist and smoke");
    SpriteSubsection("Marked mist##pt", MarkedMistSettings, !s.rt_reactive_mist);
    SpriteSubsection("Marked mist hint##pt", MistHintSettings, !s.rt_reactive_mist);
    SpriteSubsection("Relit smoke##pt", RelitSmokeSettings);
    ImGui::SeparatorText("Fog diagnostics");
    {
        static const char* const views[] = {"Shaded", "Fog only", "Density", "Transmittance",
                                            "Far haze only", "Air flow"};
        const int view = std::clamp(s.rt_fog_view.load(), 0, 5);
        if (ImGui::BeginCombo("Fog view (debug)##pt", views[view])) {
            for (int i = 0; i < 6; ++i) {
                if (ImGui::Selectable(views[i], i == view) && i != view) {
                    std::printf("Menu: Fog view -> %s\n", views[i]);
                    s.rt_fog_view = i;
                }
            }
            ImGui::EndCombo();
        }
        Hint("Diagnostics, not saved. Fog only: the fog's light alone. Density: how much "
             "fog lies along each pixel. Transmittance: how much of the scene gets through. "
             "Far haze only: the far haze's light alone. Air flow needs Fog physics and shows "
             "air movement in place of the fog. Green where the air moves (full at "
             "4 m/s), red where the fog is swept away, blue where a moving body grips the "
             "air or things shelter it from the wind, nothing where the air is still.");
    }
    ImGui::EndDisabled();
}

#endif

void VolumetricFogControls(BbSettings::Values& s) {
    // PT presets own the original fog preferences. Optimization choices apply to every preset.
    ImGui::SeparatorText("Volumetric fog");
    if (!PathTracingRequested(s)) {
        ImGui::TextDisabled("Enable path tracing to use volumetric fog.");
    }
    ImGui::BeginDisabled(!PathTracingRequested(s));
    if (s.rt_quality == BbSettings::PtQuality::Custom) {
        Checkbox("Volumetric fog##pt", s.rt_fog);
        Hint("Lets lamps and the sky light the fog, creating shadows and shafts of light.");
        ImGui::BeginDisabled(!s.rt_fog);
        Checkbox("Keep game's own fog##pt", s.rt_keep_game_fog);
        Hint("Keeps the game's original distant fog and adds nearby mist. Turn this off to use "
             "the fog designed for each area.");
        static constexpr const char* fog_levels[BbSettings::FogQualityCount] = {
            "Coarse (fast)", "Normal", "Fine", "Very fine (slow)", "Ultra (slowest)"};
        const int fog_quality =
            std::clamp(s.rt_fog_quality.load(), 0, BbSettings::FogQualityCount - 1);
        if (ImGui::BeginCombo("Fog quality##pt", fog_levels[fog_quality])) {
            for (int i = 0; i < BbSettings::FogQualityCount; ++i) {
                const bool selected = i == fog_quality;
                if (ImGui::Selectable(fog_levels[i], selected) && !selected) {
                    Store(s.rt_fog_quality, i, true);
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        Hint("Higher settings make wisps and shafts of light clearer, but can lower frame rate "
             "and use more video memory.");
        Checkbox("Reactive ground mist##pt", s.rt_reactive_mist);
        Hint("Replaces some of the game's flat mist effects with mist that flows along the ground. "
             "Turn this off to keep the original effects.");
        Checkbox("Fog physics##pt", s.rt_fog_physics);
        Hint("You, enemies and gunshots can push fog aside and leave trails.");
        ImGui::EndDisabled();
    } else {
        ImGui::TextDisabled("Fog is %s in this preset. Select Custom in Path tracing to edit it.",
                            s.rt_fog ? "on" : "off");
    }

    ImGui::SeparatorText("Fog optimization");
    ImGui::BeginDisabled(!s.rt_fog);
    ImGui::BeginDisabled(!s.rt_fog_physics);
    int area = s.rt_fog_physics_area;
    const bool area_changed = ImGui::SliderInt("Fog physics area", &area, BbSettings::FogPhysicsMin,
                                               BbSettings::FogPhysicsMax, "%d m", ImGuiSliderFlags_AlwaysClamp);
    Store(s.rt_fog_physics_area, area, area_changed);
    Hint("Sets how far fog reacts to movement. A 20 m area reaches about 10 m to each side "
         "of the camera. Smaller areas can improve frame rate without reducing nearby detail.");
    ImGui::EndDisabled();
    Checkbox("Update still fog every other frame", s.rt_fog_rest);
    Hint("Can improve frame rate by reusing the last sample in areas where the fog is still. "
         "Fast-moving fog and fog disturbed by gunshots still update every frame. "
         "Turn this off to update still fog every frame.");
    Checkbox("Update offscreen fog lighting less often", s.rt_fog_slow_offscreen);
    Hint("Saves work by updating lighting in settled fog outside your view every 16 frames "
         "instead of 4. Fog in view still updates at the usual speed.");
    Checkbox("Fewer nearby fog layers", s.rt_fog_pair_near_layers);
    Hint("Can improve frame rate by using less lighting detail within 4 m of the camera. "
         "Turn this off if nearby mist or light shafts look too soft.");
    Checkbox("Parallel fog filter", s.rt_fog_parallel_filter);
    Hint("Lets the graphics card process several fog layers at once. This can improve frame rate "
         "while keeping the same level of detail.");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
}

#ifndef BB_PT_PUBLIC
bool WorldEditorTab(BbSettings::Values& s, ImVec2 content_size) {
    const bool visible = ImGui::BeginChild("World Editor", content_size);
    if (visible) {
        ImGui::BeginDisabled(!PathTracingActive(s));
        ImGui::SeparatorText("Lights");
        Checkbox("Keep the map's hidden lights##pt", s.rt_keep_placed_lights);
        Hint("The game switches off many of the map's lights as you move, even in plain view. "
             "Path tracing shadows them, so once the game has shown such a light it stays lit. "
             "Off: it goes out a second after the game stops drawing it, as in the game. Each "
             "light kept near you costs shadow rays.");
        Checkbox("Characters shadow nearby lamps##pt", s.rt_lamp_core_characters);
        Hint("Arms, weapons and bodies within 30 cm of a lamp (your arm and gun by the hip "
             "lantern) cast its shadows; the lamp's own housing does not. Off: nothing of a "
             "character that close to a lamp shadows it.");
        Checkbox("Remove character camera light##pt", s.rt_gi_camera_light_off);
        Hint("Switches off the extra light the game puts on your character, which turns with "
             "the camera. The character is then lit only by the moon, the lamps and the "
             "bounced light.");
        Checkbox("Fire flicker##pt", s.rt_fire_flicker);
        Hint("Lets the light from marked fires flicker with the flames. Turn it off for steady "
             "lighting. The flames still move.");
        {
            bool hidden = s.rt_lamps_hidden;
            if (ImGui::Checkbox("Hide lamps##pt", &hidden)) {
                LogToggle("Hide game lamps", hidden);
                s.rt_lamps_hidden = hidden; // debug, not saved
            }
        }
        Hint("Leaves the lamps out, so only the moon and the sky light the scene. Not saved.");
        {
            bool show = s.rt_lamp_markers;
            if (ImGui::Checkbox("Show lamps##pt", &show)) {
                LogToggle("Show lamps", show);
                s.rt_lamp_markers = show; // debug, not saved
            }
            if (show) {
                auto& shared = BbLampMarkers::Get();
                std::scoped_lock lock{shared.mutex};
                ImGui::TextDisabled("  %u lamps traced (%u of marked point lights), %u drawn by "
                                    "the game now; %u placed lights in the map's light files",
                                    shared.traced, shared.marked, shared.drawn,
                                    shared.placed_lights);
            }
        }
        Hint("Marks every lamp path tracing lights the scene with, also with the menu closed. "
             "Green: the game draws the lamp now. Yellow: the game does not draw it now (off "
             "screen or hidden); it keeps its average light. Orange: a carried light (a torch) "
             "fading out after the game stopped drawing it. Red: dropped until the game draws "
             "it again. Blue: a light from Placed lights (labelled \"placed\") or from meshes "
             "marked Point light (labelled with how many meshes it holds). Violet: a long "
             "distance light of Placed lights. A violet ring: a fill light (Disable fill "
             "lights, above). A filled dot: a light from the map's light files; a ring alone: "
             "an effect's light, such as flames. The label shows the lamp's number, radius and "
             "brightness, and for a lamp the game does not draw, how many frames ago it last "
             "did. Not saved.");
        if (ImGui::Button("Log the game's light list##pt")) {
            std::printf("Menu: 'Log the game's light list'\n");
            s.rt_lamp_list_log = true;
        }
        Hint("Writes every light the game holds in memory to the log, with the lamp path "
             "tracing has at its place, if any. For finding out why a light is lit or dark.");

        // The area's sky (RtSkyMarks): edited live, saved for the area once no control is held.
        {
            static bool sky_dirty = false;
            const bool sky_area = s.rt_sky_map != 0;
            ImGui::BeginDisabled(!sky_area);
            float colour[3] = {s.rt_sky_r, s.rt_sky_g, s.rt_sky_b};
            float brightness = s.rt_sky_brightness, horizon = s.rt_sky_horizon,
                  overhead = s.rt_sky_overhead;
            const bool colour_was_set = s.rt_sky_colour_set != 0;
            bool colour_set = colour_was_set, changed = false;
            if (ImGui::ColorEdit3("Sky colour##pt", colour)) {
                colour_set = true;
                changed = true;
            }
            Hint("The colour of the light from the sky in this area. It starts at the colour of "
                 "the sky the game draws; a darker colour also dims the sky light. Reflections "
                 "keep the sky as it is drawn.");
            changed |= ImGui::SliderFloat("Area sky brightness##pt", &brightness, 0.0f, 4.0f,
                                          "%.2f");
            Hint("This area's sky light. 1: the same as everywhere.");
            changed |= ImGui::SliderFloat("Horizon##sky", &horizon, 0.0f, 4.0f, "%.2f");
            Hint("Scales the sky's light near the horizon. Wet stone and glossy floors mirror "
                 "this part of the sky, so it drives their shine; reflections get it too. 1: the "
                 "game's sky.");
            changed |= ImGui::SliderFloat("Overhead##sky", &overhead, 0.0f, 4.0f, "%.2f");
            Hint("Scales the sky's light from straight overhead; directions in between blend "
                 "with Horizon. It mostly lights floors and open ground. 1: the game's sky. For an "
                 "evening look: Horizon up, Overhead down.");
            if (changed) {
                s.rt_sky_edit_r = colour[0];
                s.rt_sky_edit_g = colour[1];
                s.rt_sky_edit_b = colour[2];
                s.rt_sky_edit_colour_set = colour_set;
                s.rt_sky_edit_brightness = brightness;
                s.rt_sky_edit_horizon = horizon;
                s.rt_sky_edit_overhead = overhead;
                s.rt_sky_action = 1;
                sky_dirty = true;
            }
            if (sky_dirty && !ImGui::IsAnyItemActive()) {
                s.rt_sky_action = 2;
                sky_dirty = false;
            }
            ImGui::BeginDisabled(!colour_was_set);
            if (ImGui::Button("Reset colour##sky")) {
                s.rt_sky_action = 3;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!s.rt_sky_marked);
            if (ImGui::Button("Use the game's sky##sky")) {
                s.rt_sky_action = 4;
            }
            ImGui::EndDisabled();
            Hint("Reset colour: the sky light takes the colour of the sky the game draws again. "
                 "Use the game's sky: removes this area's sky settings (colour, brightness, "
                 "Horizon, Overhead). Changes save for this area and time of day when you let "
                 "go, in rt_areas.txt.");
            ImGui::EndDisabled();
            if (!sky_area) {
                ImGui::TextDisabled("  area not known yet: the game's sky");
            } else if (s.rt_sky_marked) {
                ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f),
                                   "  %s: this area's own sky (%d saved)",
                                   AreaText(s.rt_sky_map).c_str(), int(s.rt_sky_count));
            } else {
                ImGui::TextDisabled("  %s: the game's sky (%d saved)",
                                    AreaText(s.rt_sky_map).c_str(), int(s.rt_sky_count));
            }
        }
        {
            bool debug = s.rt_albedo_debug;
            if (ImGui::Checkbox("Show hit albedo", &debug)) {
                LogToggle("Show hit albedo", debug);
                s.rt_albedo_debug = debug; // not saved
            }
        }
        Hint("Left half: the colour rays see on surfaces (their textures); "
             "right half: the game's. They should match. Not saved.");

        ImGui::SeparatorText("Game lamps");
        {
            // Edits of the game's own lamps (RtLampMarks; docs/RT_SHADOWS.md, "Game lamp
            // edits"). With Show lamps on, a right-click on a lamp's dot selects it; RtBounce
            // keeps the selection by position. The sliders change it live and save when let go.
            // They reseed when RtBounce reports that the selection or its edit changed outside
            // the menu (rt_lamp_sel_serial).
            static int seeded_serial = -1;
            static bool reach_pinned = false, lamp_dirty = false;
            const bool selected = s.rt_lamp_sel_valid != 0;
            const bool edited = s.rt_lamp_sel_edited != 0;
            const bool effect = s.rt_lamp_sel_effect != 0;
            const bool shared = s.rt_lamp_sel_alike != 0; // the edit of every lamp like it
            const bool carried = s.rt_lamp_sel_carried != 0;
            const int lamps_alike = s.rt_lamp_sel_lamps_alike;
            const float game_radius = s.rt_lamp_sel_radius;
            float intensity = s.rt_lamp_edit_intensity;
            float reach = s.rt_lamp_edit_reach;
            float tint[3] = {s.rt_lamp_edit_r, s.rt_lamp_edit_g, s.rt_lamp_edit_b};
            bool steady = s.rt_lamp_edit_steady;
            int fill = s.rt_lamp_edit_fill;
            bool keep_colour = s.rt_lamp_edit_keep_colour;
            bool keep_intensity = s.rt_lamp_edit_keep_intensity;
            if (const int serial = s.rt_lamp_sel_serial; serial != seeded_serial) {
                seeded_serial = serial;
                steady = s.rt_lamp_sel_steady != 0;
                fill = s.rt_lamp_sel_fill;
                keep_colour = s.rt_lamp_sel_keep_colour != 0;
                keep_intensity = s.rt_lamp_sel_keep_intensity != 0;
                intensity = s.rt_lamp_sel_intensity;
                reach_pinned = s.rt_lamp_sel_reach > 0.0f;
                reach = reach_pinned ? float(s.rt_lamp_sel_reach) : game_radius;
                tint[0] = s.rt_lamp_sel_r;
                tint[1] = s.rt_lamp_sel_g;
                tint[2] = s.rt_lamp_sel_b;
            }
            if (!reach_pinned && !ImGui::IsAnyItemActive()) {
                reach = game_radius; // follows the game's, which flickers with a flame
            }
            const ImVec4 blue(0.43f, 0.75f, 1.0f, 1.0f);
            if (!selected) {
                ImGui::TextDisabled("No lamp selected: turn on Show lamps (Lights, above) and "
                                    "right-click one of the game's lamps' dots");
            } else if (effect) {
                ImGui::TextColored(blue,
                                   "Effect light (id %d%s): hue %.2f %.2f %.2f, radius ~%.1f "
                                   "m, light shader family %s%s",
                                   int(s.rt_lamp_sel_id),
                                   s.rt_lamp_sel_slot < 0        ? ", gone"
                                   : s.rt_lamp_sel_drawn != 0 ? ", drawn now"
                                                              : ", not drawn now",
                                   float(s.rt_lamp_sel_hue_r), float(s.rt_lamp_sel_hue_g),
                                   float(s.rt_lamp_sel_hue_b), game_radius,
                                   s.rt_lamp_sel_family != 0 ? "B" : "A",
                                   edited ? ", edited" : "");
                ImGui::TextDisabled("  Keyed by its shape: every light of this hue, radius and "
                                    "family takes the edit, wherever it appears");
            } else if (carried) {
                ImGui::TextColored(blue,
                                   "Carried light (id %d%s): the game's radius %.1f m, "
                                   "brightness %.2f%s",
                                   int(s.rt_lamp_sel_id),
                                   s.rt_lamp_sel_slot < 0        ? ", gone"
                                   : s.rt_lamp_sel_drawn != 0 ? ", drawn now"
                                                              : ", not drawn now",
                                   game_radius, float(s.rt_lamp_sel_brightness),
                                   edited ? ", edited" : "");
                ImGui::TextDisabled("  Kept by its look: every lamp of this colour, radius and "
                                    "family takes the edit, carried or standing");
            } else if (s.rt_lamp_sel_slot >= 0) {
                ImGui::TextColored(blue,
                                   "Lamp %d (id %d)%s: the game's radius %.1f m, brightness "
                                   "%.2f%s",
                                   int(s.rt_lamp_sel_slot), int(s.rt_lamp_sel_id),
                                   s.rt_lamp_sel_drawn != 0 ? "" : ", not drawn now", game_radius,
                                   float(s.rt_lamp_sel_brightness), edited ? ", edited" : "");
            } else {
                ImGui::TextColored(blue,
                                   "Lamp id %d, not in the lamp table now: the game's radius "
                                   "%.1f m, brightness %.2f%s",
                                   int(s.rt_lamp_sel_id), game_radius,
                                   float(s.rt_lamp_sel_brightness), edited ? ", edited" : "");
            }
            if (selected && shared && !carried) {
                ImGui::TextDisabled("  Its edit is shared: every lamp like it takes it (%d in "
                                    "the lamp table now)",
                                    lamps_alike);
            }
            if (selected && s.rt_lamp_sel_replaced != 0) {
                ImGui::TextDisabled("  A sprite light shines in its place now");
            }
            ImGui::BeginDisabled(!selected);
            bool changed = ImGui::SliderFloat("Lamp intensity", &intensity, 0.05f, 64.0f, "%.2fx",
                                              ImGuiSliderFlags_Logarithmic);
            Hint("How bright this lamp is, in multiples of the game's brightness. 1 leaves it as "
                 "the game draws it, flicker included. Turn on Apply lamp intensity to sprite "
                 "light to also scale a sprite light that replaces it. Changes apply live and "
                 "save when you let go. Bounce light catches up over a second or two.");
            changed |= ImGui::ColorEdit3("Lamp tint", tint);
            Hint("Multiplies the game's colour per channel: white leaves it. Click the square "
                 "for a colour picker. A darker tint also dims the lamp.");
            ImGui::BeginDisabled(!shared || carried);
            changed |= ImGui::Checkbox("Same brightness at any distance", &steady);
            ImGui::EndDisabled();
            Hint("For an edit shared by every lamp like this one (the button below). The game "
                 "dims some lights as you walk away, such as an item pickup's glow. With this "
                 "on, every lamp of the kind is as bright far away as next to you, even where "
                 "the game has switched it off, and keeps its pulse. It goes out when the game "
                 "removes the light (the item is picked up). Lamp intensity scales it.");
            {
                const int rule = s.rt_lamp_sel_fill_rule;
                const char* by_rule = rule > 0    ? "By the rule (a fill light)"
                                      : rule == 0 ? "By the rule (not a fill light)"
                                                  : "By the rule (not a light of the map's files)";
                const char* const choices[] = {by_rule, "Yes", "No"};
                ImGui::BeginDisabled(effect || carried);
                if (ImGui::Combo("Fill light", &fill, choices, 3)) {
                    std::printf("Menu: lamp 'Fill light' -> %s\n", choices[fill]);
                    changed = true;
                }
                ImGui::EndDisabled();
                Hint("Whether this lamp counts as one of the map's fill lights, which "
                     "\"Disable fill lights\" (Custom quality) leaves out. By the rule: a light "
                     "of the map's files with no flame or lantern glow within 1.5 m, or not warm "
                     "in colour, is one. Yes or No overrides the rule for this lamp, and for "
                     "every lamp like it when the edit is shared.");
            }
            ImGui::BeginDisabled(effect);
            if (ImGui::Checkbox("Keeps its colour under a sprite light", &keep_colour)) {
                LogToggle("Lamp keeps its colour under a sprite light", keep_colour);
                changed = true;
            }
            ImGui::EndDisabled();
            Hint("For a lamp whose flame is a marked light source texture. The sprite light "
                 "that replaces it normally has the colour of the texture's mark. With this on "
                 "it takes this lamp's own colour (with Lamp tint). Sprite light intensity is "
                 "controlled separately. Applies to every lamp like it when the edit is shared.");
            ImGui::BeginDisabled(effect);
            if (ImGui::Checkbox("Apply lamp intensity to sprite light", &keep_intensity)) {
                LogToggle("Apply lamp intensity to sprite light", keep_intensity);
                changed = true;
            }
            ImGui::EndDisabled();
            Hint("Uses this lamp's Lamp intensity slider to scale the sprite light that replaces "
                 "it. 0.5x halves its brightness, 1x keeps it unchanged and 2x doubles it. "
                 "Works independently of colour. A shared edit applies to every lamp like it. "
                 "Use Edit this lamp on its own to change an individual lamp.");
            s.rt_lamp_edit_keep_colour = keep_colour && !effect;
            s.rt_lamp_edit_keep_intensity = keep_intensity && !effect;
            s.rt_lamp_edit_fill = fill;
            s.rt_lamp_edit_steady = steady && shared;
            s.rt_lamp_edit_intensity = intensity;
            s.rt_lamp_edit_reach = reach_pinned ? reach : 0.0f;
            s.rt_lamp_edit_r = tint[0];
            s.rt_lamp_edit_g = tint[1];
            s.rt_lamp_edit_b = tint[2];
            if (changed && selected) {
                s.rt_lamp_action |= BbSettings::LampActionLive;
                lamp_dirty = true;
            }
            if (lamp_dirty && !ImGui::IsAnyItemActive()) {
                s.rt_lamp_action |= BbSettings::LampActionSave;
                lamp_dirty = false;
            }
            if (carried) {
                // A carried light's edit is shared from the first slider move: nothing to choose.
            } else if (shared) {
                if (ImGui::Button("Edit this lamp on its own")) {
                    s.rt_lamp_action |= BbSettings::LampActionOwn;
                    lamp_dirty = false;
                }
                Hint("Takes this lamp out of the shared edit: it gets its own edit, starting "
                     "from the shared values, and the sliders change only it from then on. The "
                     "other lamps like it keep the shared edit.");
            } else {
                ImGui::BeginDisabled(effect || lamps_alike == 0);
                char label[96];
                std::snprintf(label, sizeof(label),
                              "Apply to all lamps like this one (%d in the lamp table "
                              "now)###lampalike",
                              lamps_alike);
                if (ImGui::Button(label)) {
                    s.rt_lamp_action |= BbSettings::LampActionAlike;
                    lamp_dirty = false;
                }
                ImGui::EndDisabled();
                Hint("Gives the sliders' values to every game lamp of this kind, anywhere: the "
                     "same colour, radius (within 10%) and light shader family, and never "
                     "brighter than this one, such as the lights at item pickups or a row of the "
                     "same lanterns. The sliders then change all of them at once. A lamp with "
                     "its own edit keeps it. Effect lights are always shared this way.");
            }
            ImGui::BeginDisabled(!edited);
            if (ImGui::Button("Back to the game's light")) {
                s.rt_lamp_action |= BbSettings::LampActionRemove;
                lamp_dirty = false;
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            Hint("Removes this lamp's edit, or the shared edit of every lamp like it: the game's "
                 "own intensity, radius and colour again.\n"
                 "Edits are saved in rt_lamp_marks.txt and come back next run. A lamp that "
                 "stays put is kept by its position. A short effect light (a gunshot's flash, "
                 "sparks) is kept by its shape: every flash of that hue, radius and shader "
                 "family takes the edit anywhere. Its dot stays a while, red, after it goes. A "
                 "carried lamp (a torch) is kept by its look: every lamp of that colour, radius "
                 "and shader family takes it, whoever carries it. Lights you placed yourself "
                 "have their own sliders under Placed lights, below.");
            ImGui::TextDisabled("  %d game lamp edit%s saved", int(s.rt_lamp_count),
                                s.rt_lamp_count == 1 ? "" : "s");
        }

        ImGui::SeparatorText("Placed lights");
        {
            // Lights placed by hand (RtAreaLights; docs/RT_SHADOWS.md, "Placed lights" and
            // "Lights per area"), at the right-clicked point and kept for the current area,
            // either with the clicked mesh or as a long distance light (a key light for far
            // geometry). The sliders edit the selected light (picked at the point, by its
            // marker or in the list below), else they hold the next light's values. An edit
            // applies live and saves once no control is held.
            using Lights = Vulkan::RtAreaLights;
            const int entry = s.rt_probe_entry;
            const int pin = int(s.rt_probe_pin);
            const int area = int(s.rt_pin_area);
            static int kind = 0; // 0 kept with the mesh, 1 long distance
            static int seeded_pin = -1, edited_pin = -1;
            static bool light_dirty = false;
            // The clipboard holds appearance and aim. The selected light provides placement.
            struct Properties {
                float intensity, reach;
                std::array<float, 3> colour;
                int panel;
                float width, height;
                std::array<float, 3> facing;
                float turn, beam_tilt, spread;
            };
            static std::optional<Properties> copied;
            // The next light's values of the kind not shown: intensity, reach, colour.
            static float stash[2][5] = {{1.0f, 2.0f, 1.0f, 0.56f, 0.36f},
                                        {4.0f, 150.0f, 1.0f, 0.9f, 0.8f}};
            float intensity = s.rt_light_intensity;
            float reach = s.rt_light_reach;
            float colour[3] = {s.rt_light_r, s.rt_light_g, s.rt_light_b};
            float offset[3] = {s.rt_light_x, s.rt_light_y, s.rt_light_z};
            // Area lights (docs/RT_SHADOWS.md, "Area lights"): the shape, its width and
            // height, and the direction its lit face points. Shape 2 is a beam ("Placed
            // beams"), with its own direction tilt and spread.
            int panel = s.rt_light_panel;
            float beam_tilt = s.rt_light_beam_tilt;
            float spread = s.rt_light_spread;
            float panel_size[2] = {s.rt_light_width, s.rt_light_height};
            float facing[3] = {s.rt_light_facing[0], s.rt_light_facing[1],
                               s.rt_light_facing[2]};
            float turn = s.rt_light_turn;
            if (pin >= 0 && pin != seeded_pin) {
                panel = s.rt_probe_pin_panel;
                beam_tilt = s.rt_probe_pin_beam_tilt;
                spread = s.rt_probe_pin_spread;
                panel_size[0] = s.rt_probe_pin_width;
                panel_size[1] = s.rt_probe_pin_height;
                for (int k = 0; k < 3; ++k) {
                    facing[k] = s.rt_probe_pin_facing[k];
                }
                turn = s.rt_probe_pin_turn;
                kind = s.rt_probe_pin_distant != 0 ? 1 : 0;
                intensity = s.rt_probe_pin_intensity;
                reach = s.rt_probe_pin_reach;
                colour[0] = s.rt_probe_pin_r;
                colour[1] = s.rt_probe_pin_g;
                colour[2] = s.rt_probe_pin_b;
                offset[0] = s.rt_probe_pin_x;
                offset[1] = s.rt_probe_pin_y;
                offset[2] = s.rt_probe_pin_z;
            }
            seeded_pin = pin;
            if (area != 0) {
                ImGui::TextDisabled("Area %d (m%02d_%02d): %d light%s kept for it, %d for every "
                                    "area (area 0)",
                                    area, area / 100, area % 100, int(s.rt_pin_here),
                                    s.rt_pin_here == 1 ? "" : "s", int(s.rt_pin_everywhere));
            } else {
                ImGui::TextDisabled("The area is not known yet: a new light is kept for every "
                                    "area (area 0)");
            }
            if (entry < 0) {
                ImGui::TextDisabled("Right-click a surface in the scene to pick a point");
            } else {
                ImGui::TextDisabled("Picked: a point on mesh %d (%d light%s placed on this mesh)",
                                    entry, int(s.rt_probe_pins), s.rt_probe_pins == 1 ? "" : "s");
            }
            // The kind: the selected light's, else the next light's.
            int shown = kind;
            ImGui::BeginDisabled(pin >= 0);
            ImGui::RadioButton("Kept with the mesh##lightkind", &shown, 0);
            ImGui::SameLine();
            ImGui::RadioButton("Long distance##lightkind", &shown, 1);
            ImGui::EndDisabled();
            Hint("What the next light is. Kept with the mesh: a small light (a candle's flame, a "
                 "lantern) that comes and goes with the mesh you clicked, like the game's own "
                 "lamps, and gives way to nearer lamps when more are in reach than can be "
                 "traced. Long distance: a big light placed far away to light distant "
                 "buildings. It shines whenever you are in its area and is always traced first, "
                 "however far it is. While a light is selected this shows its kind.");
            if (shown != kind && pin < 0) {
                const float now[5] = {intensity, reach, colour[0], colour[1], colour[2]};
                std::copy(std::begin(now), std::end(now), stash[kind]);
                kind = shown;
                intensity = stash[kind][0];
                reach = stash[kind][1];
                std::copy(stash[kind] + 2, stash[kind] + 5, colour);
            }
            const bool long_distance = kind == 1;
            const float intensity_max = long_distance ? 64.0f : 32.0f;
            const float panel_max = long_distance ? Lights::DistantPanelMax : Lights::PanelMax;
            constexpr float tilt_max = Vulkan::RtAreaSettings::BeamTiltMax;
            constexpr float spread_max = Vulkan::RtAreaSettings::BeamSpreadMax;
            const ImVec4 blue(0.43f, 0.75f, 1.0f, 1.0f);
            if (pin >= 0) {
                char kept[48];
                if (s.rt_probe_pin_area == 0) {
                    std::snprintf(kept, sizeof(kept), "every area (area 0)");
                } else {
                    std::snprintf(kept, sizeof(kept), "area %d", int(s.rt_probe_pin_area));
                }
                ImGui::TextColored(blue, "  The sliders edit light %d: %s, kept for %s", pin,
                                   long_distance ? "a long distance light" : "kept with its mesh",
                                   kept);
            } else {
                ImGui::TextDisabled("  The sliders set the next light placed");
            }
            ImGui::BeginDisabled(pin < 0);
            if (ImGui::Button("Copy properties##placedlight")) {
                copied = Properties{intensity, reach, {colour[0], colour[1], colour[2]},
                                    panel, panel_size[0], panel_size[1],
                                    {facing[0], facing[1], facing[2]}, turn, beam_tilt, spread};
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!copied.has_value());
            const bool pasted = ImGui::Button("Paste properties##placedlight");
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            Hint("Copy a selected light's intensity, reach, colour, shape, size, facing, turn, "
                 "beam tilt and spread. Select another placed light and paste to apply and save "
                 "those settings within its kind's limits. The destination keeps its position, "
                 "offset, mesh, distance kind and area. The copy stays available in this game "
                 "session.");
            if (pasted) {
                intensity = std::clamp(copied->intensity, 0.1f, intensity_max);
                reach = copied->reach;
                for (int k = 0; k < 3; ++k) {
                    colour[k] = std::clamp(copied->colour[k], 0.0f, 1.0f);
                    facing[k] = copied->facing[k];
                }
                panel = copied->panel;
                panel_size[0] = std::clamp(copied->width, Lights::PanelMin, panel_max);
                panel_size[1] = std::clamp(copied->height, Lights::PanelMin, panel_max);
                turn = copied->turn;
                beam_tilt = std::clamp(copied->beam_tilt, -tilt_max, tilt_max);
                spread = std::clamp(copied->spread, 0.0f, spread_max);
            }
            // A beam kept with a mesh can reach further than a lamp.
            const float reach_max = panel == 2 ? Lights::BeamReachMax : Lights::ReachMax;
            reach = long_distance
                        ? std::clamp(reach, Lights::DistantReachMin, Lights::DistantReachMax)
                        : std::clamp(reach, Lights::ReachMin, reach_max);
            bool changed = ImGui::SliderFloat("Light intensity", &intensity, 0.1f,
                                              intensity_max, "%.2fx",
                                              ImGuiSliderFlags_Logarithmic);
            Hint("How bright the light is. 1: the warm light of the game's own candle lamps. "
                 "Picking a placed light shows its value; moving the slider changes it live and "
                 "saves it when you let go.");
            if (long_distance) {
                changed |= ImGui::SliderFloat("Light reach", &reach, Lights::DistantReachMin,
                                              Lights::DistantReachMax, "%.0f m",
                                              ImGuiSliderFlags_Logarithmic);
            } else {
                changed |= ImGui::SliderFloat("Light reach", &reach, Lights::ReachMin, reach_max,
                                              "%.1f m");
            }
            Hint("How far the light goes. It fades smoothly to nothing at this distance, as the "
                 "game's lamps do; at half the reach a quarter of its brightness is left. A "
                 "longer reach is slower: every point it reaches traces a shadow ray toward it, "
                 "so a long distance light costs about as much as the moon wherever it shines.");
            changed |= ImGui::ColorEdit3("Light colour", colour);
            Hint("The light's colour. It starts at the game's candle colour (for a long distance "
                 "light, a soft warm white). Click the square for a colour picker. A darker "
                 "colour also dims the light.");
            // The shape: a point, or an area light (a lit rectangle). A selected light changes
            // live; one turned into an area light faces you.
            const auto face_camera = [&] {
                // Turns the selected light's lit face to the camera; false if the camera is on it.
                float to[3], length2 = 0.0f;
                for (int k = 0; k < 3; ++k) {
                    to[k] = s.rt_camera_at[k] - s.rt_probe_pin_at[k];
                    length2 += to[k] * to[k];
                }
                if (!(length2 > 1e-6f)) {
                    return false;
                }
                for (int k = 0; k < 3; ++k) {
                    facing[k] = to[k] / std::sqrt(length2);
                }
                return true;
            };
            {
                const int was = panel;
                ImGui::RadioButton("Point light##lightshape", &panel, 0);
                ImGui::SameLine();
                ImGui::RadioButton("Area light##lightshape", &panel, 1);
                ImGui::SameLine();
                ImGui::RadioButton("Beam##lightshape", &panel, 2);
                Hint("Point light: shines from one small spot, like a flame. Area light: a lit "
                     "rectangle (a bright window, a glowing doorway, a big soft panel) that "
                     "lights only the side it faces, from all of its surface, so its shadows "
                     "are soft and its highlights are rectangles. It costs the same as a point "
                     "light. Beam: a rectangle that shines like a tinted window set to shine, "
                     "with no window there. Its light leaves in the chosen direction, so what "
                     "stands in it casts sharp shadows and the fog shows its beams. Put one "
                     "behind an opening (a clock's holes, a doorway, a grating) facing in. A "
                     "new area light or beam kept with a mesh faces out of the surface you "
                     "clicked; a long distance one faces the point you clicked. With a light "
                     "picked, switching this changes that light.");
                if (panel != was) {
                    changed = true;
                    if (was == 0 && pin >= 0) {
                        face_camera(); // turned into a rectangle: it faces you to start with
                    }
                }
            }
            if (panel == 2) {
                changed |= ImGui::SliderFloat("Beam tilt##placedlight", &beam_tilt, -tilt_max,
                                              tilt_max, "%.1f deg", ImGuiSliderFlags_AlwaysClamp);
                Hint("Tilts the beam relative to the rectangle's facing along world vertical. "
                     "Positive angles aim down, negative angles aim up, and zero follows the "
                     "rectangle's normal. The direction stops at straight down or up. Tilt "
                     "keeps the rectangle's position and orientation.");
                changed |= ImGui::SliderFloat("Beam spread##placedlight", &spread, 0.0f,
                                              spread_max, "%.2f deg",
                                              ImGuiSliderFlags_Logarithmic);
                Hint("How far the beam fans out from its aimed direction (its half angle). "
                     "Small: sharp shadows and tight shafts, like the moon's. Larger: softer "
                     "edges, and the shafts widen with the distance. The light fades to nothing "
                     "at Light reach from the rectangle. In the fog the beam is as bright as "
                     "the area's Fog window beam and Dust in window beams make the windows' "
                     "(Fog appearance). Whatever stands between the rectangle and a point "
                     "shadows it, so keep the rectangle clear of walls on its lit side. The 32 "
                     "window lights and beams nearest the camera shine at once.");
            }
            if (panel != 0) {
                // "Area light width" or "Beam width": one control under either name.
                const auto named = [&](const char* what) {
                    return std::string(panel == 2 ? "Beam " : "Area light ") + what +
                           "###lightpanel" + what;
                };
                const float most = long_distance ? Lights::DistantPanelMax : Lights::PanelMax;
                panel_size[0] = std::clamp(panel_size[0], Lights::PanelMin, most);
                panel_size[1] = std::clamp(panel_size[1], Lights::PanelMin, most);
                changed |= ImGui::SliderFloat(named("width").c_str(), &panel_size[0],
                                              Lights::PanelMin, most, "%.2f m",
                                              ImGuiSliderFlags_Logarithmic);
                changed |= ImGui::SliderFloat(named("height").c_str(), &panel_size[1],
                                              Lights::PanelMin, most, "%.2f m",
                                              ImGuiSliderFlags_Logarithmic);
                if (panel == 2) {
                    Hint("The rectangle's size, centred where the light shines. The width runs "
                         "level across its face (along the world's X when it faces straight up "
                         "or down) unless it is turned (Beam turn, below); the height is at "
                         "right angles to it. Light leaves every point in the aimed direction. "
                         "Size the rectangle to cover the opening as seen along the beam. "
                         "The fog samples 128 steps across each dimension, so a rectangle no "
                         "bigger than needed gives the finest shafts. Ctrl+click to type a value.");
                } else {
                    Hint("The lit rectangle's size, centred where the light shines. The width "
                         "runs level across its face (along the world's X when it faces "
                         "straight up or down) unless the light is turned (Area light turn, "
                         "below); the height is at right angles to it. Its reach counts from "
                         "every point of it. From farther away than its size it lights as much "
                         "as a point light of the same intensity straight in front of it, less "
                         "to the sides and none behind. The bigger it is, the softer its "
                         "shadows. Ctrl+click to type a value.");
                }
                if (pin >= 0) {
                    changed |= ImGui::SliderFloat(named("facing X").c_str(), &facing[0],
                                                  -1.0f, 1.0f, "%.2f");
                    changed |= ImGui::SliderFloat(named("facing Y").c_str(), &facing[1],
                                                  -1.0f, 1.0f, "%.2f");
                    changed |= ImGui::SliderFloat(named("facing Z").c_str(), &facing[2],
                                                  -1.0f, 1.0f, "%.2f");
                    Hint(panel == 2
                             ? "The rectangle's normal on the world's axes (Y is up). The vector "
                               "sets the beam direction at zero tilt. Show lamps draws the "
                               "rectangle and a stroke in the aimed direction."
                             : "The lit face points along this vector on the world's axes (Y is "
                               "up). The light shines to that side. Show lamps draws the outline "
                               "and a stroke out of the lit face.");
                    if (ImGui::Button("Face me##lightfacing") && face_camera()) {
                        changed = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Straight down##lightfacing")) {
                        facing[0] = 0.0f;
                        facing[1] = -1.0f;
                        facing[2] = 0.0f;
                        changed = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Straight up##lightfacing")) {
                        facing[0] = 0.0f;
                        facing[1] = 1.0f;
                        facing[2] = 0.0f;
                        changed = true;
                    }
                    Hint("Face me: the lit face turns toward where the camera is now. Straight "
                         "down / up: a ceiling panel, a light in the floor.");
                    changed |= ImGui::SliderFloat(named("turn").c_str(), &turn, -180.0f,
                                                  180.0f, "%.0f deg");
                    Hint("Rotates the rectangle around its normal to line it up with a window, "
                         "a doorway or a slanted roof. At zero, the width runs level (along "
                         "the world's X when the rectangle faces straight up or down). "
                         "Ctrl+click to type a value.");
                    if (ImGui::Button("-15##lightturn")) {
                        turn -= 15.0f;
                        changed = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("+15##lightturn")) {
                        turn += 15.0f;
                        changed = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("+90##lightturn")) {
                        turn += 90.0f;
                        changed = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Level##lightturn")) {
                        turn = 0.0f;
                        changed = true;
                    }
                    turn -= 360.0f * std::round(turn / 360.0f);
                } else {
                    ImGui::TextDisabled("  A new area light or beam faces out of the clicked "
                                        "surface (long distance: toward the clicked point)");
                }
            }
            if (pin >= 0 && long_distance) {
                // A long distance light moves far, so it drags at 25 cm a pixel.
                constexpr float limit = Lights::DistantOffsetMax;
                changed |= ImGui::DragFloat("Light offset X", &offset[0], 0.25f, -limit, limit,
                                            "%.1f m", ImGuiSliderFlags_AlwaysClamp);
                changed |= ImGui::DragFloat("Light offset Y", &offset[1], 0.25f, -limit, limit,
                                            "%.1f m", ImGuiSliderFlags_AlwaysClamp);
                changed |= ImGui::DragFloat("Light offset Z", &offset[2], 0.25f, -limit, limit,
                                            "%.1f m", ImGuiSliderFlags_AlwaysClamp);
                Hint("Moves this light from the point it was placed at, along the world's axes "
                     "(Y is up). Drag left or right (Shift: faster, Alt: finer), or Ctrl+click "
                     "to type a value. It starts a quarter of its reach off the surface you "
                     "clicked, toward you. Show lamps shows where it is now.");
            } else if (pin >= 0) {
                // The placed light's offset from the point it was placed at (world axes).
                constexpr float limit = Lights::OffsetMax;
                changed |= ImGui::SliderFloat("Light offset X", &offset[0], -limit, limit,
                                              "%.2f m");
                changed |= ImGui::SliderFloat("Light offset Y", &offset[1], -limit, limit,
                                              "%.2f m");
                changed |= ImGui::SliderFloat("Light offset Z", &offset[2], -limit, limit,
                                              "%.2f m");
                Hint("Moves this light from the point it was placed at, along the world's "
                     "axes (Y is up). Right-clicking picks the light by its placed point, "
                     "not by where it shines now. Ctrl+click a slider to type a value; 0 0 0 "
                     "puts it back.");
            }
            s.rt_light_intensity = intensity;
            s.rt_light_reach = reach;
            s.rt_light_r = colour[0];
            s.rt_light_g = colour[1];
            s.rt_light_b = colour[2];
            s.rt_light_x = offset[0];
            s.rt_light_y = offset[1];
            s.rt_light_z = offset[2];
            s.rt_light_panel = panel;
            s.rt_light_beam_tilt = beam_tilt;
            s.rt_light_spread = spread;
            s.rt_light_width = panel_size[0];
            s.rt_light_height = panel_size[1];
            for (int k = 0; k < 3; ++k) {
                s.rt_light_facing[k] = facing[k];
            }
            s.rt_light_turn = turn;
            if (pasted) {
                // Apply and save together because a paste needs no slider release.
                s.rt_pin_target = pin;
                s.rt_pin_action |= 3;
                light_dirty = false;
                edited_pin = -1;
            } else if (changed && pin >= 0) {
                s.rt_pin_target = pin;
                s.rt_pin_action |= 1;
                edited_pin = pin;
                light_dirty = true;
            }
            if (light_dirty && !ImGui::IsAnyItemActive()) {
                if (edited_pin >= 0) {
                    s.rt_pin_target = edited_pin;
                    s.rt_pin_action |= 2;
                }
                light_dirty = false;
                edited_pin = -1;
            }
            const bool full = long_distance && s.rt_pin_distant >= int(Lights::DistantMax);
            ImGui::BeginDisabled(entry < 0 || s.rt_probe_hit_valid == 0 || full);
            if (ImGui::Button(long_distance ? "Place long distance light at the clicked point"
                                  : "Place light at the clicked point")) {
                s.rt_pin_action |= long_distance ? 16 : 4;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(pin < 0);
            if (ImGui::Button("Remove this light")) {
                s.rt_pin_target = pin;
                s.rt_pin_action |= 8;
            }
            ImGui::EndDisabled();
            Hint("Place light: puts a light with the sliders' values where you right-clicked, "
                 "kept for the area you are in (saved in rt_areas.txt). Kept with the mesh: "
                 "right-click a candle's flame or wick; the light sits 3 cm off the surface "
                 "toward you and belongs to that one mesh, not other copies of its model. Long "
                 "distance: right-click the far building it should light; the light starts a "
                 "quarter of its reach off that surface toward you. Right-click within 15 cm of "
                 "a light's placed point to pick it: the sliders then edit it, and Remove takes "
                 "it away. With Show lamps on (placed lights blue, long distance violet), "
                 "right-clicking a light's dot picks it wherever it shines.");
            if (pin >= 0 && s.rt_probe_pin_area == 0 && area != 0) {
                if (ImGui::Button("Keep this light for this area only")) {
                    s.rt_pin_target = pin;
                    s.rt_pin_action |= 32;
                }
                Hint("This light is kept for area 0, so it is looked for in every area. This "
                     "moves it to the area you are in now; it stays the same light in the same "
                     "place.");
            }
            // The area's long distance lights: far away and off every mesh, so listed.
            std::vector<BbAreaLights::Item> distant;
            {
                auto& shared = BbAreaLights::Get();
                std::scoped_lock lock{shared.mutex};
                distant = shared.distant;
            }
            ImGui::TextDisabled("Long distance lights here: %d of %d at most", int(distant.size()),
                                int(Lights::DistantMax));
            for (const auto& item : distant) {
                char label[200], shape[64] = "";
                if (item.panel) {
                    std::snprintf(shape, sizeof(shape), ", %s %.0f x %.0f m",
                                  item.beam ? "beam" : "area light", item.width, item.height);
                }
                std::snprintf(label, sizeof(label),
                              "Light %d: reach %.0f m, intensity %.2f%s, at %.0f %.0f %.0f%s##far%d",
                              item.id, item.reach, item.intensity, shape, item.position[0],
                              item.position[1], item.position[2],
                              item.area == 0 ? " (every area)" : "", item.id);
                if (ImGui::Selectable(label, item.id == pin)) {
                    s.rt_pin_pick = item.id;
                }
            }
            if (!distant.empty()) {
                Hint("Click a light to select it for the sliders. A right-click in the scene "
                     "selects by the clicked point again.");
            }
            ImGui::TextDisabled("%d placed light%s saved in all areas", int(s.rt_pin_count),
                                s.rt_pin_count == 1 ? "" : "s");
        }

        ImGui::SeparatorText("Sun per area");
        {
            // The sun path tracing lights from (RtSunMarks). In some areas the game's light
            // vector is not where its sky draws the sun.
            static bool show_disc = false;
            ImGui::Checkbox("Show the sun's disc", &show_disc);
            if ((show_disc || sun_marking) && s.rt_sun_disc_u >= 0.0f) {
                // Draws the disc path tracing samples (the mark's size, else the default) on
                // screen, to compare with the sun the sky draws.
                const ImVec2 c = PictureAt(s.rt_sun_disc_u, s.rt_sun_disc_v);
                const ImVec2 rim = PictureAt(s.rt_sun_rim_u, s.rt_sun_rim_v);
                const float arm = 6.0f * ImGui::GetFontSize() / 16.0f;
                const float radius =
                    s.rt_sun_rim_u >= 0.0f ? std::hypot(rim.x - c.x, rim.y - c.y) : 0.0f;
                auto* draw = ImGui::GetForegroundDrawList();
                for (const auto& [colour, width] :
                     {std::pair{IM_COL32(0, 0, 0, 200), 3.0f}, {IM_COL32(80, 255, 120, 255), 1.0f}}) {
                    draw->AddLine(ImVec2(c.x - arm, c.y), ImVec2(c.x + arm, c.y), colour, width);
                    draw->AddLine(ImVec2(c.x, c.y - arm), ImVec2(c.x, c.y + arm), colour, width);
                    if (radius >= 2.0f) {
                        draw->AddCircle(c, radius, colour, 64, width);
                    }
                }
            }
            ImGui::Text("%s: the game's sun at azimuth %.1f, elevation %.1f",
                        AreaText(s.rt_sun_map).c_str(), float(s.rt_sun_game_az),
                        float(s.rt_sun_game_el));
            const bool marked = s.rt_sun_marked != 0;
            if (marked && s.rt_sun_positioned) {
                ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f),
                                   "  marked: azimuth %.1f, elevation %.1f (a world point, "
                                   "%.0f m away)",
                                   float(s.rt_sun_az), float(s.rt_sun_el),
                                   float(s.rt_sun_distance));
            } else if (marked) {
                ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f),
                                   "  marked: azimuth %.1f, elevation %.1f (a fixed direction; "
                                   "%d spot%s so far, 2+ far apart pin its place)",
                                   float(s.rt_sun_az), float(s.rt_sun_el), int(s.rt_sun_readings),
                                   s.rt_sun_readings == 1 ? "" : "s");
            } else {
                ImGui::TextDisabled("  not marked: path tracing uses the game's sun");
            }
            if (sun_marking) {
                // The sky has parallax. Drags from two or more spots triangulate the disc's
                // place in the world; one drag keeps a fixed direction (RtSunMarks).
                ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f),
                                   "Marking: drag the sun's disc in the scene, then Save mark "
                                   "(%d spot%s with the saved ones; 2+ far apart pin its place)",
                                   int(s.rt_sun_readings), s.rt_sun_readings == 1 ? "" : "s");
            }
            if (!sun_marking) {
                if (ImGui::Button("Start sun mark")) {
                    std::printf("Menu: sun marking started\n");
                    sun_marking = true;
                }
            } else {
                if (ImGui::Button("Save mark")) {
                    s.rt_sun_action = 8;
                    sun_marking = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel##sun")) {
                    s.rt_sun_action = 7;
                    sun_marking = false;
                }
            }
            ImGui::SameLine();
            // Another area's mark serving here is not this area's to remove.
            ImGui::BeginDisabled(!marked || sun_marking || !s.rt_sun_mark_here);
            if (ImGui::Button("Remove##sun")) {
                s.rt_sun_action = 3;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!marked || sun_marking);
            if (ImGui::Button("Make this sun the defaults##sun")) {
                s.rt_sun_action = 11;
            }
            ImGui::EndDisabled();
            // While marking, the sliders change the mark live and Save mark saves it all;
            // otherwise each saves when released.
            ImGui::BeginDisabled(!marked);
            float azimuth = s.rt_sun_az, elevation = s.rt_sun_el;
            const bool az_changed = ImGui::SliderFloat("Sun azimuth", &azimuth, -180.0f, 180.0f,
                                                       "%.1f");
            const bool az_done = ImGui::IsItemDeactivatedAfterEdit() && !sun_marking;
            const bool el_changed = ImGui::SliderFloat("Sun elevation", &elevation, -10.0f, 90.0f,
                                                       "%.1f");
            const bool el_done = ImGui::IsItemDeactivatedAfterEdit() && !sun_marking;
            if (az_changed || el_changed || az_done || el_done) {
                s.rt_sun_edit_az = azimuth;
                s.rt_sun_edit_el = elevation;
                s.rt_sun_action = az_done || el_done ? 4 : 2;
            }
            float disc = s.rt_sun_size;
            const bool size_changed =
                ImGui::SliderFloat("Sun size (degrees)", &disc, 0.0f, 20.0f, "%.2f");
            const bool size_done = ImGui::IsItemDeactivatedAfterEdit() && !sun_marking;
            if (size_changed || size_done) {
                s.rt_sun_edit_size = disc;
                s.rt_sun_action = size_done ? 6 : 5;
            }
            ImGui::EndDisabled();
            // Brightness needs no dragged direction: without a mark it makes one at the game's.
            float sun_brightness = s.rt_sun_brightness;
            const bool brightness_changed =
                ImGui::SliderFloat("Sun brightness", &sun_brightness, 0.0f, 4.0f, "%.2f");
            const bool brightness_done = ImGui::IsItemDeactivatedAfterEdit() && !sun_marking;
            if (brightness_changed || brightness_done) {
                s.rt_sun_edit_brightness = sun_brightness;
                s.rt_sun_action = brightness_done ? 10 : 9;
            }
            Hint("Where path tracing's sun (or moon) stands in this area. In some areas the "
                 "game's light direction is not where its sky draws the sun, so shadows point "
                 "the wrong way. To fix it:\n"
                 "1. Press \"Start sun mark\". A circle shows path tracing's sun and its size.\n"
                 "2. Hold the left button in the scene (outside this menu) and drag the circle "
                 "onto the sun's disc.\n"
                 "3. Set Sun size until the circle covers the drawn sun.\n"
                 "4. Press \"Save mark\". Cancel, or closing the menu, puts back the saved "
                 "mark.\n"
                 "5. The sky is not infinitely far, so the disc slides as you walk. Walk to "
                 "another spot, the farther the better, and mark and save again. Once two or "
                 "more spots lie far enough apart, the mark is right from anywhere. A one-spot "
                 "mark is a fixed direction, right only near where it was dragged. Remove "
                 "forgets the spots.\n"
                 "Outside marking, the sliders save when released. Path tracing lights from the "
                 "whole disc, so a sun partly hidden behind a roof still lights by the part that "
                 "shows. \"Show the sun's disc\" draws the circle outside marking too. Sun "
                 "brightness scales this area's sun or moon light (1: the game's); without a "
                 "mark it makes one at the game's direction. Make this sun the defaults: writes "
                 "this sun's size and brightness to area 0 of rt_areas.txt, for marks without "
                 "them and for times of day without a mark. A mark is kept per area, time of "
                 "day and game light direction; one from another area that serves here is "
                 "copied when you change it (Remove is then off). Saved in rt_areas.txt.");
            ImGui::TextDisabled("%d sun marks saved", int(s.rt_sun_count));
        }

        ImGui::SeparatorText("Mesh marks");
        {
            Checkbox("Show hidden meshes", s.rt_show_hidden_meshes);
            Hint("Temporarily show meshes marked Hide mesh so you can pick and edit them.");
            // Marks for special handling in the RT passes (RtMeshMarks): right-click a mesh in
            // the scene to pick it.
            ImGui::TextDisabled(probe_locked ? "Picked with a right-click" : "Following the cursor");
            ImGui::SameLine();
            if (probe_locked) {
                if (ImGui::SmallButton("Follow the cursor")) {
                    probe_locked = false;
                }
            } else {
                ImGui::TextDisabled("(right-click a mesh in the scene to pick it)");
            }
            {
                static const char* targets[] = {"The surface at the click",
                                                "The nearest mesh on the ray (cut-outs solid)",
                                                "Effect textures only (keep picked mesh)"};
                int target = std::clamp(int(s.rt_pick_target), 0, 2);
                if (ImGui::Combo("Right-click picks", &target, targets, 3)) {
                    s.rt_pick_target = target;
                }
                Hint("What a right-click in the scene selects. The surface at the click: the "
                     "mesh the pixel shows; through a cut-out's hole or a flame's sprite that is "
                     "whatever lies behind. The nearest mesh on the ray: cut-outs count as "
                     "solid, so a lantern's cage is picked through its holes. Effect textures "
                     "only: right-clicks move the texture probe (The game's sprites and overlays, "
                     "below) and keep the picked mesh. Turn on Highlight the picked mesh to "
                     "show its outline while the menu is open.");
            }
            const int entry = s.rt_probe_entry;
            const int mark_stamp = s.rt_probe_entry_values_stamp;
            int kind =
                std::clamp(int(s.rt_mark_kind), 0, int(Vulkan::RtMeshMarks::Kinds.size()) - 1);
            // The foliage details show only with a foliage kind; they distract otherwise.
            const bool foliage_kind =
                (Vulkan::RtMeshMarks::Kinds[kind].bit &
                 (Vulkan::RtMeshMarks::Foliage | Vulkan::RtMeshMarks::NotFoliage)) != 0;
            const bool manual_foliage = s.rt_manual_static_foliage;
            // The picked mesh's lines (one to three) sit in a space of fixed height, so the
            // controls below stay put as meshes come and go under the cursor.
            const float picked_top = ImGui::GetCursorPosY();
            if (entry < 0) {
                ImGui::TextDisabled("Picked: no mesh");
            } else {
                ImGui::Text("Picked: mesh %d, %d triangles, %.1f m%s", entry,
                            int(s.rt_probe_entry_tris), float(s.rt_probe_entry_size),
                            !foliage_kind                ? ""
                            : s.rt_probe_entry_kind != 0 ? ", cut-out (leaf cards)"
                                                         : ", solid");
                std::string marked;
                const int bits = s.rt_probe_entry_active_marks;
                for (const auto& k : Vulkan::RtMeshMarks::Kinds) {
                    if (bits & int(k.bit)) {
                        marked += marked.empty() ? "" : " + ";
                        marked += k.label;
                    }
                }
                if (marked.empty()) {
                    ImGui::TextDisabled("  no active marks");
                } else {
                    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "  active marks: %s",
                                       marked.c_str());
                }
                if (foliage_kind && !manual_foliage && !s.rt_probe_entry_kind && bits == 0) {
                    ImGui::TextDisabled("  automatic foliage: %d of %d samples look like foliage",
                                        int(s.rt_probe_entry_votes),
                                        int(s.rt_probe_entry_samples));
                }
                // The leaf shape rule (RtGeometryCache::LeafShapeRule); a mark overrides it.
                if (foliage_kind && !manual_foliage && s.rt_probe_entry_kind &&
                    s.rt_probe_entry_shape != 0) {
                    ImGui::TextDisabled("  automatic: %s (typical triangle %.2f m^2)",
                                        s.rt_probe_entry_shape == 2
                                            ? "a sheet of big triangles, not a leaf"
                                            : "leaf-like",
                                        float(s.rt_probe_entry_triangle));
                }
            }
            if (foliage_kind && manual_foliage) {
                ImGui::TextDisabled("Choose Foliage and Every copy of its model to mark all matching plants.");
            }
            if (const float left = picked_top + ImGui::GetTextLineHeightWithSpacing() * 3.0f -
                                   ImGui::GetCursorPosY();
                left > 0.0f) {
                ImGui::Dummy(ImVec2(0.0f, left - ImGui::GetStyle().ItemSpacing.y));
            }
            const bool request_pending = s.rt_mark_action != 0 || (s.rt_mark_values_action & 1);
            bool target_changed = false;
            ImGui::BeginDisabled(request_pending);
            if (ImGui::BeginCombo("Mark", Vulkan::RtMeshMarks::Kinds[kind].label)) {
                for (int k = 0; k < int(Vulkan::RtMeshMarks::Kinds.size()); ++k) {
                    if (ImGui::Selectable(Vulkan::RtMeshMarks::Kinds[k].label, k == kind)) {
                        s.rt_mark_kind = k;
                        target_changed |= k != kind;
                        // A single model may be repeated throughout an area.
                        if (Vulkan::RtMeshMarks::Kinds[k].bit == Vulkan::RtMeshMarks::Hidden) {
                            s.rt_mark_scope = 0;
                        }
                    }
                }
                ImGui::EndCombo();
            }
            const int area = s.rt_mark_area;
            const int time = s.rt_mark_time;
            const bool context_known = area > 0 && time >= 0;
            const bool local = s.rt_mark_local;
            if (ImGui::RadioButton("Shared across all areas", !local) && local) {
                s.rt_mark_local = false;
                target_changed = true;
            }
            ImGui::BeginDisabled(!context_known);
            if (ImGui::RadioButton("Current area and time of day", local) && !local) {
                s.rt_mark_local = true;
                target_changed = true;
            }
            ImGui::EndDisabled();
            if (context_known) {
                ImGui::TextDisabled("  Area %d, time of day %d", area, time);
            } else if (area > 0) {
                ImGui::TextDisabled("  Area %d, waiting for time of day", area);
            } else {
                ImGui::TextDisabled("  Waiting for the current area and time of day");
            }
            const int old_scope = s.rt_mark_scope;
            int scope = old_scope;
            ImGui::RadioButton("Every copy of its model", &scope, 1);
            ImGui::SameLine();
            ImGui::RadioButton("This mesh only", &scope, 0);
            s.rt_mark_scope = scope;
            ImGui::EndDisabled();

            const u32 kind_bit = Vulkan::RtMeshMarks::Kinds[kind].bit;
            const u32 fields = Vulkan::RtMeshMarks::ValuesOfKind(kind_bit);
            const bool published = !target_changed && s.rt_probe_entry_local == local &&
                                   (!local || context_known) &&
                                   s.rt_probe_entry_values_of == entry &&
                                   s.rt_probe_entry_values_stamp == mark_stamp;
            const bool marked = entry >= 0 && (u32(s.rt_probe_entry_marks) & kind_bit) != 0;
            const bool active = entry >= 0 && (u32(s.rt_probe_entry_active_marks) & kind_bit) != 0;
            const u32 local_models = s.rt_probe_entry_local_models;
            const u32 local_placements = s.rt_probe_entry_local_placements;
            const bool has_local = ((local_models | local_placements) & kind_bit) != 0;
            if (published && entry >= 0) {
                if (has_local) {
                    const char* target = (local_models & local_placements & kind_bit)
                                             ? "model and this mesh"
                                         : (local_placements & kind_bit) ? "this mesh only"
                                                                        : "every copy of its model";
                    ImGui::TextDisabled("  Area and time override for %s", target);
                    if (!local && marked) {
                        ImGui::TextDisabled("  Editing shared values behind the override");
                    }
                } else if (local && marked) {
                    ImGui::TextDisabled("  Shared mark applied. Editing creates an override");
                } else if (marked && !active) {
                    ImGui::TextDisabled("  A different area and time mark takes precedence");
                } else if (marked) {
                    ImGui::TextDisabled("  Shared mark applied");
                }
            }
            const bool can_edit = published && scope == old_scope && s.rt_mark_action == 0;
            if (can_edit) {
                SeedMarkValues(s, marked, entry, mark_stamp, fields);
            }
            // A held slider must be released and picked up again after a target change.
            ImGui::PushID(mark_stamp);
            ImGui::PushID(scope);
            ImGui::BeginDisabled(!can_edit);
            bool values_changed = false;
            if (kind_bit == Vulkan::RtMeshMarks::TintedWindow) {
                // On a marked window the sliders edit its mark live (saved once none is held);
                // otherwise they hold the next mark's values.
                if (published) {
                    MarkValuesLine(s, marked, kind_bit, fields);
                }
                float light = s.rt_mark_values[BbSettings::MarkWindowLight];
                float diffusion = s.rt_mark_values[BbSettings::MarkWindowDiffusion];
                bool changed = ImGui::SliderFloat("Window light", &light, 0.1f, 8.0f, "%.2fx",
                                                  ImGuiSliderFlags_Logarithmic);
                Hint("How much light the tinted window lets into the room, stored with the "
                     "mark. Picking a marked window shows its value; moving the slider "
                     "changes that window live. On an unmarked mesh the value is taken when "
                     "the mark is added.");
                changed |= ImGui::SliderFloat("Window diffusion", &diffusion, 0.0f, 1.0f, "%.2f");
                Hint("How much the glass scatters that light. 1: all of it becomes a soft "
                     "glow with no window-frame shadows. 0: a sharp tinted beam, like plain "
                     "coloured glass. In between mixes the two.");
                s.rt_mark_values[BbSettings::MarkWindowLight] = light;
                s.rt_mark_values[BbSettings::MarkWindowDiffusion] = diffusion;
                changed |= WindowShineControls(s, can_edit && marked);
                values_changed = changed;
            }
            if (kind_bit == Vulkan::RtMeshMarks::PointLight) {
                // The Point light mark's sliders work the same way. A light at a clicked point
                // is under Placed lights, above.
                if (published) {
                    MarkValuesLine(s, marked, kind_bit, fields);
                }
                float intensity = s.rt_mark_values[BbSettings::MarkPointIntensity];
                float reach = s.rt_mark_values[BbSettings::MarkPointReach];
                float colour[3] = {s.rt_mark_values[BbSettings::MarkPointR],
                                   s.rt_mark_values[BbSettings::MarkPointG],
                                   s.rt_mark_values[BbSettings::MarkPointB]};
                bool changed = ImGui::SliderFloat("Light intensity##markpoint", &intensity, 0.1f,
                                                  32.0f, "%.2fx", ImGuiSliderFlags_Logarithmic);
                Hint("How bright the mark's light is. 1: the warm light of the game's own candle "
                     "lamps. Picking a marked mesh shows its value; moving the slider changes "
                     "it live and saves it when you let go.");
                changed |=
                    ImGui::SliderFloat("Light reach##markpoint", &reach, 0.5f, 30.0f, "%.1f m");
                Hint("How far the light goes; it fades smoothly to nothing at this distance, as "
                     "the game's lamps do. A longer reach is a little slower: every point it "
                     "reaches traces a shadow ray toward it.");
                changed |= ImGui::ColorEdit3("Light colour##markpoint", colour);
                Hint("The light's colour. It starts at the game's candle colour. Click the "
                     "square for a colour picker. A darker colour also dims the light.");
                s.rt_mark_values[BbSettings::MarkPointIntensity] = intensity;
                s.rt_mark_values[BbSettings::MarkPointReach] = reach;
                for (int k = 0; k < 3; ++k) {
                    s.rt_mark_values[BbSettings::MarkPointR + k] = colour[k];
                }
                values_changed = changed;
                ImGui::TextDisabled("  One light on top of the whole mesh. For a light at a "
                                    "clicked point: Placed lights, above.");
            }
            if (kind_bit == Vulkan::RtMeshMarks::Cloth) {
                if (published) {
                    MarkValuesLine(s, marked, kind_bit, fields);
                }
                float through = s.rt_mark_values[BbSettings::MarkClothThrough];
                const bool changed =
                    ImGui::SliderFloat("Light through##markcloth", &through, 0.0f, 1.0f, "%.2f");
                Hint("How much of the light falling on the cloth comes out of its other side, "
                     "tinted by the cloth's colour. 0: a heavy drape, solid. About 0.3: a "
                     "curtain or a bed sheet. Towards 1: thin gauze. A lamp or a window behind "
                     "the cloth makes it glow softly, and its shadow is no longer black. "
                     "Changes apply live and save when you let go. Needs 'Light through "
                     "leaves' on.");
                s.rt_mark_values[BbSettings::MarkClothThrough] = through;
                float cloth_sheen = s.rt_mark_values[BbSettings::MarkClothSheen];
                const bool sheen_changed =
                    ImGui::SliderFloat("Sheen##markcloth", &cloth_sheen, 0.0f, 1.0f, "%.2f");
                Hint("The soft rim of light a fabric shows along its folds and edges, where it "
                     "turns away from you, in the cloth's own colour. 0: none, flat matte cloth. "
                     "About 0.3: cotton or linen. Towards 1: velvet. It shows most on lit cloth "
                     "seen at a shallow angle. Needs 'Light through leaves' on.");
                s.rt_mark_values[BbSettings::MarkClothSheen] = cloth_sheen;
                values_changed = changed || sheen_changed;
                ImGui::TextDisabled("  For hanging cloth, solid or cut-out. Cloth marked Foliage "
                                    "lets far too much through.");
            }
            ImGui::EndDisabled();
            ImGui::PopID();
            ImGui::PopID();
            if (can_edit && s.rt_probe_entry_values_stamp == mark_stamp) {
                SendMarkValues(s, marked && values_changed, mark_stamp);
            }
            if (kind_bit == Vulkan::RtMeshMarks::Hidden) {
                ImGui::TextWrapped("Hides the entire mesh and its shadows while path tracing "
                                   "is on. To undo, enable Show hidden meshes, pick it again "
                                   "and remove the mark with the same scope.");
            }
            ImGui::BeginDisabled(entry < 0 || !can_edit || request_pending || values_changed ||
                                 s.rt_probe_entry_values_stamp != mark_stamp);
            const bool has_override = ((scope ? local_models : local_placements) & kind_bit) != 0;
            ImGui::BeginDisabled(local && has_override);
            if (ImGui::Button(local ? "Add area override" : "Add mark")) {
                s.rt_mark_request_stamp = mark_stamp;
                s.rt_mark_action = 1;
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(local && !has_override);
            if (ImGui::Button(local ? "Remove area override" : "Remove mark")) {
                s.rt_mark_request_stamp = mark_stamp;
                s.rt_mark_action = 2;
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            Hint("Marks meshes for special handling the game's data does not give. Right-click a "
                 "mesh in the scene (outside this menu) to pick it, choose the kind under Mark "
                 "and the scope, then Add mark or Add area override.\n"
                 "Foliage: lets light pass through meshes such as ivy as it does through "
                 "other leaves. Not "
                 "foliage: takes a wrongly treated mesh out. Glass: a see-through pane. Mirror: "
                 "it reflects. Not glass: never either. Water: a water surface (Path-traced "
                 "water reflects and refracts it). Tinted window: keeps its drawn look, lets "
                 "light through coloured by its texture and takes a small glass-like reflection "
                 "(stained glass, painted windows). Point light: a small soft light at the top "
                 "of the mesh, for lights the game bakes or leaves out, such as a standalone "
                 "candle. Marked copies closer than 0.75 m become one light, and a copy within "
                 "1 m of one of the game's own lights is left to it. Not metal: stone or "
                 "plaster that reflects as much as iron and so is taken for metal; Sharp "
                 "highlights and Metal reflections then leave it alone.\n"
                 "\"Shared across all areas\" applies wherever there is no area and time "
                 "override. In the current area and time, moving a slider overrides just that "
                 "setting. Add area override copies all settings. Remove area override restores the "
                 "inherited mark for the selected copy scope.\n"
                 "\"Every copy of its model\" marks all copies of the model within "
                 "the selected area scope. On a window or point light marked by its model, a "
                 "slider moved with \"This mesh only\" gives this copy its own value; its other "
                 "values follow the model. With \"Every copy of its model\" a slider changes the "
                 "model's value, unless the copy has its own (the line above the sliders names "
                 "them). Remove with \"This mesh only\" drops the copy's own values. Marks are "
                 "saved in rt_mesh_marks.txt. Glass already turned see-through is picked in "
                 "front of what shows through it.");
            ImGui::TextDisabled("%d mark%s saved", int(s.rt_mark_count),
                                s.rt_mark_count == 1 ? "" : "s");
            bool tint = s.rt_pick_tint;
            if (ImGui::Checkbox("Highlight the picked mesh##pt", &tint)) {
                LogToggle("Highlight the picked mesh", tint);
                s.rt_pick_tint = tint; // not saved
            }
            Hint("Shows a blue tint and outline without changing the selection. "
                 "Starts off each time you launch the game.");
        }

        // Area edits belong with the other world overrides. The fog tab only changes global settings.
        FogAppearanceControls(s);
        ImGui::BeginDisabled(!s.rt_fog);
        ImGui::SeparatorText("The game's sprites and overlays");
        // Sprite marks: the sprite textures under the probe (hovered with the menu open), each
        // with buttons to mark it, then the marks of each kind with their unmark buttons.
        {
            const auto request = [&](unsigned long long texture, int action) {
                s.rt_sprite_mark_target = texture;
                s.rt_sprite_mark_action = action;
            };
            // "Its bursts punch the fog" is independent of the sprite's kind.
            const auto bursts_marked = [&](unsigned long long texture) {
                const int count = std::min(s.rt_sprite_burst_count.load(), 16);
                for (int i = 0; i < count; ++i) {
                    if (s.rt_sprite_burst_key[i].load() == texture) {
                        return true;
                    }
                }
                return false;
            };
            const auto lit_marked = [&](unsigned long long texture) {
                const int count =
                    std::min(s.rt_sprite_lit_count.load(), BbSettings::SpritePlainMost);
                for (int i = 0; i < count; ++i) {
                    if (s.rt_sprite_lit_key[i].load() == texture) {
                        return true;
                    }
                }
                return false;
            };
            const auto bursts_button = [&](unsigned long long texture) {
                if (bursts_marked(texture)) {
                    if (ImGui::Button("Its bursts: stop punching the fog##pt")) {
                        request(texture, BbSettings::SpriteActionBurstsOff);
                    }
                } else if (ImGui::Button("Its bursts punch the fog##pt")) {
                    request(texture, BbSettings::SpriteActionBursts);
                }
            };
            const int probed_count =
                std::min(s.rt_sprite_probe_count.load(), BbSettings::ProbedSpritesMost);
            const int hidden_count =
                std::min(s.rt_sprite_hidden_count.load(), BbSettings::SpritePlainMost);
            ImGui::TextWrapped("Hide affects every use of this texture in the selected layer "
                               "while path tracing is on. Restore it under Hidden textures.");
            if (hidden_count == BbSettings::SpritePlainMost) {
                ImGui::TextDisabled("Hidden textures list is full. Show one to make room.");
            }
            // Scope of a new mark: the whole texture, or the fire under the cursor (light sources
            // only).
            static int scope = 0;
            ImGui::TextUnformatted("A mark covers:");
            ImGui::SameLine();
            ImGui::RadioButton("Every sprite with this texture##ptscope", &scope, 0);
            ImGui::SameLine();
            ImGui::RadioButton("Only the ones at this place##ptscope", &scope, 1);
            Hint("Every sprite with this texture: the mark applies to every sprite drawn with "
                 "that image, anywhere in the game. Only the ones at this place: the mark holds "
                 "for that image's sprites at the spot under the cursor, in this area: one fire, "
                 "not all fires that look like it. Only Light source can be marked at a place, "
                 "and only where the sprites stay put (a brazier, a candle); a carried torch "
                 "needs the mark on its texture. A place's mark overrides the texture's mark "
                 "there.");
            if (probed_count == 0) {
                ImGui::TextDisabled("Effect textures under the cursor: none (right-click "
                                    "pins the spot)");
            } else {
                ImGui::Text("Effect textures under the cursor: %d", probed_count);
            }
            // A fixed-height box, so the controls below it do not move as the list changes.
            ImGui::BeginChild("##ptprobed", ImVec2(0.0f, ImGui::GetFrameHeightWithSpacing() * 5.0f),
                              true);
            const int front = s.rt_sprite_probe_front.load();
            for (int i = 0; i < probed_count; ++i) {
                const unsigned long long probed = s.rt_sprite_probe_key[i].load();
                const int dims = s.rt_sprite_probe_dims[i].load();
                const int kind = std::clamp(s.rt_sprite_probe_kind[i].load(), 0, 6);
                const int places = s.rt_sprite_probe_places[i].load();
                const bool hidden = s.rt_sprite_probe_hidden[i].load();
                const bool overlay = s.rt_sprite_probe_overlay[i].load();
                const bool circular = s.rt_sprite_probe_indirect[i].load();
                // Circular particles provide a texture for marking, but no per-particle data
                // for light sources or bursts.
                const bool place_scope = scope == 1 && !circular;
                // Keyed by texture, so a click reaches the texture it was aimed at.
                ImGui::PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(probed)));
                ImGui::BeginDisabled(!hidden && hidden_count == BbSettings::SpritePlainMost);
                if (ImGui::SmallButton(hidden ? "Show##ptvisibility" : "Hide##ptvisibility")) {
                    request(probed, hidden ? BbSettings::SpriteActionShow
                                           : BbSettings::SpriteActionHide);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                const char* const texture_label =
                    circular ? "Circular particle" : (overlay ? "Additive overlay" : "Texture");
                ImGui::BulletText("%s %012llx, %d x %d%s", texture_label, probed >> 16,
                                  (dims >> 16) & 0xFFFF, dims & 0xFFFF,
                                  i == front ? " (in front)" : "");
                if (overlay && !circular) {
                    ImGui::PopID();
                    continue;
                }
                ImGui::SameLine();
                static const char* const kinds[] = {"Unmarked", "Mist", "Relit smoke", "Mist hint",
                                                    "Light source", "Lit",
                                                    "As the game draws it"};
                char preview[64];
                if (!circular && kind == BbSettings::SpriteUnmarked && places > 0) {
                    std::snprintf(preview, sizeof(preview), "Light source at %d place%s", places,
                                  places == 1 ? "" : "s");
                } else if (!circular && kind == BbSettings::SpriteLight && places > 0) {
                    std::snprintf(preview, sizeof(preview), "Light source (+%d place%s)", places,
                                  places == 1 ? "" : "s");
                } else {
                    std::snprintf(preview, sizeof(preview), "%s", kinds[kind]);
                }
                ImGui::SetNextItemWidth(ImGui::GetFontSize() * 13.0f);
                if (ImGui::BeginCombo("##ptkind", preview)) {
                    for (const int k : {0, 1, 2, 5, 3, 4, 6}) { // SpriteKind, in menu order
                        if (circular && k == BbSettings::SpriteLight) {
                            continue;
                        }
                        // Place scope offers only a light source or removing the place mark.
                        const bool offered = !place_scope || k == BbSettings::SpriteUnmarked ||
                                             k == BbSettings::SpriteLight;
                        const char* label = kinds[k];
                        if (place_scope && k == BbSettings::SpriteUnmarked) {
                            label = "Unmarked at this place";
                        } else if (place_scope && k == BbSettings::SpriteLight) {
                            label = "Light source at this place";
                        }
                        ImGui::BeginDisabled(!offered);
                        if (ImGui::Selectable(label, !place_scope && k == kind)) {
                            static constexpr int all[] = {
                                BbSettings::SpriteActionUnmark, BbSettings::SpriteActionMist,
                                BbSettings::SpriteActionRelit, BbSettings::SpriteActionHint,
                                BbSettings::SpriteActionLight, BbSettings::SpriteActionLit,
                                BbSettings::SpriteActionKept};
                            if (place_scope) {
                                request(probed, k == BbSettings::SpriteLight
                                                    ? BbSettings::SpriteActionLightPlace
                                                    : BbSettings::SpriteActionLightPlaceOff);
                            } else if (k != kind || (k == BbSettings::SpriteUnmarked && places > 0)) {
                                std::printf("Menu: sprite texture %016llx -> %s\n", probed, kinds[k]);
                                request(probed, all[k]);
                            }
                        }
                        ImGui::EndDisabled();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (circular) {
                    ImGui::TextDisabled("Texture only");
                    Hint("Mist hint uses visible particle locations to place ground mist. "
                         "These particles supply no wind measurement or light source tracking. "
                         "Hide is a separate texture setting.");
                } else {
                    bool bursts = bursts_marked(probed);
                    if (ImGui::Checkbox("Its bursts punch the fog##pt", &bursts)) {
                        request(probed, bursts ? BbSettings::SpriteActionBursts
                                               : BbSettings::SpriteActionBurstsOff);
                    }
                }
                ImGui::PopID();
            }
            ImGui::EndChild();
            if (hidden_count > 0 && ImGui::TreeNode("Hidden textures")) {
                for (int i = 0; i < hidden_count; ++i) {
                    const auto key = s.rt_sprite_hidden_key[i].load();
                    const int dims = s.rt_sprite_hidden_dims[i].load();
                    ImGui::PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(key)));
                    if (ImGui::SmallButton("Show##ptrestore")) {
                        request(key, BbSettings::SpriteActionShow);
                    }
                    ImGui::SameLine();
                    ImGui::BulletText("%s %012llx, %d x %d",
                                      key >> 63 ? "Texture" : "Additive overlay", key >> 16,
                                      (dims >> 16) & 0xFFFF, dims & 0xFFFF);
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            // Show the result of the last light source request for a few seconds.
            {
                static int told_serial = 0;
                static double told_until = 0.0;
                if (const int serial = s.rt_sprite_light_note_serial.load();
                    serial != told_serial) {
                    told_serial = serial;
                    told_until = ImGui::GetTime() + 5.0;
                }
                if (ImGui::GetTime() < told_until) {
                    static const char* const notes[] = {
                        "",
                        "Marked a light source (Light sources, below).",
                        "No place marked: none of that texture's sprites is being drawn in "
                        "front of you. Hover the fire while it burns.",
                        "No place marked: the area is not known here.",
                        "Not marked: the list of light sources is full (remove one).",
                        "The mark of this place is taken away.",
                        "No mark of a place there (the texture's own mark is under Every sprite "
                        "with this texture).",
                    };
                    ImGui::TextWrapped("%s", notes[std::clamp(s.rt_sprite_light_note.load(), 0, 6)]);
                }
            }
            {
                bool sprites_only = s.rt_pick_target == 2;
                if (ImGui::Checkbox("Right-click picks effect textures only (keep picked mesh)",
                                    &sprites_only)) {
                    s.rt_pick_target = sprites_only ? 2 : 0;
                }
            }
            Hint("The game draws its mist, smoke, dust, flames and glows the same way; only "
                 "their sprite image tells them apart. An unmarked sprite is lit if it covers "
                 "what is behind it (Light unmarked smoke, dust and splashes, below) and stays "
                 "as the game draws it otherwise.\n"
                 "1. Hover the sprite with the menu open. Every sprite texture under the "
                 "cursor is listed, so a sheet behind another can be marked too; the one drawn "
                 "last says in front. A right-click in the scene pins the spot.\n"
                 "2. Pick what it is from its dropdown.\n"
                 "Mist: reactive ground mist replaces these sprites within the fog's reach. Relit "
                 "smoke: the sprite keeps its shape and is lit by the light around it, darker "
                 "in shadow and brighter by a lamp. It can "
                 "leave fog of its own. Lit: the same light on the sprite and nothing else, for "
                 "hit smoke, splashes and the like. As the game draws it: never lit. Mist "
                 "hint: the sprite only tells the fog where ground mist belongs, and is left "
                 "out while that mist runs (Marked mist hint under Mist and smoke). Turning off "
                 "Reactive ground mist restores both kinds with path-traced lighting. Light source: "
                 "the sprite "
                 "is drawn as before and shines, such as a flame, embers or a lamp's glow. Its "
                 "bursts punch the fog: a separate mark, beside any of those (see Sprite bursts "
                 "lately). Marks are saved in rt_sprite_marks.txt, at most 16 of each kind, 64 "
                 "of Lit and As the game draws it, and 32 light sources.");
            // Bursts that came and went near the camera. Dust is gone before it can be
            // hovered, so its texture is marked from here after the fact.
            {
                const int lately_count =
                    std::min(s.rt_sprite_lately_count.load(), BbSettings::SpriteBurstsListed);
                if (lately_count == 0) {
                    ImGui::TextDisabled("Sprite bursts lately: none");
                } else {
                    ImGui::Text("Sprite bursts lately: %d textures (the widest burst first)",
                                lately_count);
                }
                ImGui::BeginChild("##ptlately",
                                  ImVec2(0.0f, ImGui::GetFrameHeightWithSpacing() * 5.0f), true);
                for (int i = 0; i < lately_count; ++i) {
                    const unsigned long long texture = s.rt_sprite_lately_key[i].load();
                    const int dims = s.rt_sprite_lately_dims[i].load();
                    ImGui::PushID(700 + i);
                    ImGui::BulletText(
                        "texture %012llx, %d x %d: %d sprites, radius %.1f m, %.1f s long, "
                        "%.0f m away, %.0f s ago",
                        texture >> 16, dims >> 16, dims & 0xFFFF,
                        s.rt_sprite_lately_sprites[i].load(), s.rt_sprite_lately_radius[i].load(),
                        s.rt_sprite_lately_lasted[i].load(), s.rt_sprite_lately_away[i].load(),
                        s.rt_sprite_lately_ago[i].load());
                    ImGui::SameLine();
                    bursts_button(texture);
                    ImGui::SameLine();
                    const bool lit = lit_marked(texture);
                    if (ImGui::Button(lit ? "Unmark lit##pt" : "Mark lit##pt")) {
                        request(texture, lit ? BbSettings::SpriteActionUnmark
                                             : BbSettings::SpriteActionLit);
                    }
                    ImGui::PopID();
                }
                ImGui::EndChild();
                Hint("Sprites that appeared within 24 m of you and were gone within a few "
                     "seconds (the dust of a slam, sparks, blood), one line a texture for its "
                     "latest burst, kept two minutes. To make a boss's dust punch the fog:\n"
                     "1. Let it slam, then open the menu.\n"
                     "2. Press Its bursts punch the fog on the line that fits: the widest, a "
                     "second or two long, as long ago as the slam.\n"
                     "With Fog physics on, bursts of that texture push the fog. If the fog jumps "
                     "where something else bursts, use the same button to undo the mark.\n"
                     "Mark lit: the light around it falls on the sprite (Lit, in the dropdown "
                     "above), for hit smoke and splashes gone before they can be hovered. It "
                     "replaces another mark of the texture, except Its bursts punch the fog.");
            }
            // A kind's marks: each texture, its fog amount (mist), an unmark button.
            const auto list = [&](const char* title, const char* hint, int count, int id_base,
                                  const std::atomic<unsigned long long>* keys,
                                  const std::atomic<int>* sizes,
                                  const std::atomic<float>* amounts,
                                  int unmark = BbSettings::SpriteActionUnmark) {
                if (count <= 0) {
                    return;
                }
                ImGui::Text("%s: %d", title, count);
                Hint(hint);
                for (int i = 0; i < count; ++i) {
                    const unsigned long long key = keys[i].load();
                    const int dims = sizes[i].load();
                    ImGui::PushID(id_base + i);
                    ImGui::BulletText("texture %012llx, %d x %d", key >> 16, dims >> 16,
                                      dims & 0xFFFF);
                    if (amounts) {
                        ImGui::SameLine();
                        ImGui::BeginDisabled(!s.rt_reactive_mist);
                        float amount = amounts[i];
                        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
                        const bool changed =
                            ImGui::SliderFloat("fog amount##ptsprite", &amount, 0.0f, 8.0f, "%.2f");
                        const bool done = ImGui::IsItemDeactivatedAfterEdit();
                        if (changed || done) {
                            s.rt_sprite_mark_amount = amount;
                            request(key, done ? BbSettings::SpriteActionAmountSave
                                              : BbSettings::SpriteActionAmount);
                        }
                        ImGui::EndDisabled();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Unmark##ptsprite")) {
                        request(key, unmark);
                    }
                    ImGui::PopID();
                }
            };
            list("Marked mist textures",
                 "Each mark's fog amount: how much of the sprite's own thickness feeds the fog "
                 "where it floats. Mist sheets are drawn thin, so this runs above 1; lower it "
                 "when the fog piles up where the sheets were. Saved with the mark when you let "
                 "go.",
                 s.rt_sprite_mist_count.load(), 0, s.rt_sprite_mist_key, s.rt_sprite_mist_dims,
                 s.rt_sprite_mist_amount);
            list("Relit smoke textures",
                 "Sprite textures drawn as the game draws them, in their own shape, but lit by "
                 "the path-traced light around them.",
                 s.rt_sprite_relit_count.load(), 200, s.rt_sprite_relit_key,
                 s.rt_sprite_relit_dims, nullptr);
            list("Lit textures",
                 "Sprite textures lit by the light around them, with no fog of their own.",
                 std::min(s.rt_sprite_lit_count.load(), BbSettings::SpritePlainMost), 2000,
                 s.rt_sprite_lit_key, s.rt_sprite_lit_dims, nullptr);
            list("Textures kept as the game draws them",
                 "Sprite textures never lit, whatever Light unmarked smoke, dust and splashes "
                 "says.",
                 std::min(s.rt_sprite_kept_count.load(), BbSettings::SpritePlainMost), 2100,
                 s.rt_sprite_kept_key, s.rt_sprite_kept_dims, nullptr);
            list("Mist hint textures",
                 "These sprites show where ground mist belongs. The mist replaces them while "
                 "it is active.",
                 s.rt_sprite_hint_count.load(), 400, s.rt_sprite_hint_key,
                 s.rt_sprite_hint_dims, nullptr);
            list("Textures whose bursts punch the fog",
                 "Where sprites of these textures appear and are gone again within seconds, "
                 "Fog physics lets them blow the fog away. The sprites themselves "
                 "are drawn as before, or as their other mark says.",
                 s.rt_sprite_burst_count.load(), 600, s.rt_sprite_burst_key,
                 s.rt_sprite_burst_dims, nullptr, BbSettings::SpriteActionBurstsOff);

            // The light source marks and their settings.
            if (const int lights = std::min(s.rt_sprite_light_count.load(),
                                            int(BbSettings::SpriteLightsMost));
                lights > 0) {
                ImGui::Text("Light sources: %d", lights);
                Hint("Sprite textures whose sprites shine. Sprites the game draws close together "
                     "are one source (a brazier's flames, a candle) and get one light, shadowed "
                     "like every lamp. Intensity 1 is one of the game's candle lamps. "
                     "Colour starts from the sprite's colour under the cursor when it was marked. "
                     "For a fire of: the fire size the intensity is for. The line gives the sizes "
                     "of the fires lit now. Lit: the sources shining by this mark now. In place "
                     "of a game lamp: those whose fire replaces a nearby game lamp, which "
                     "comes back if the mark is removed or the fire's sprites go. A mark made on "
                     "such a fire starts with that lamp's colour and brightness. 0 lit with the "
                     "fire in view: no sprite of the texture is being drawn, or (the line says "
                     "so) the game draws them in a way not read yet. A fire that burned in one "
                     "spot for two seconds stays lit while you look away; carried or thrown "
                     "fire fades when its sprites are gone. Show lamps marks them as marked "
                     "lights. Saved when you let go.");
                for (int i = 0; i < lights; ++i) {
                    const int id = s.rt_sprite_light_id[i].load();
                    const unsigned long long key = s.rt_sprite_light_key[i].load();
                    const int dims = s.rt_sprite_light_dims[i].load();
                    ImGui::PushID(800 + id);
                    if (s.rt_sprite_light_place[i].load() != 0) {
                        ImGui::BulletText("texture %012llx, %d x %d, at (%.1f %.1f %.1f) in area %d",
                                          key >> 16, dims >> 16, dims & 0xFFFF,
                                          s.rt_sprite_light_at[i][0].load(),
                                          s.rt_sprite_light_at[i][1].load(),
                                          s.rt_sprite_light_at[i][2].load(),
                                          s.rt_sprite_light_area[i].load());
                    } else {
                        ImGui::BulletText("texture %012llx, %d x %d, every sprite", key >> 16,
                                          dims >> 16, dims & 0xFFFF);
                    }
                    ImGui::SameLine();
                    if (const int lit = s.rt_sprite_light_lit[i].load();
                        lit == 0 && s.rt_sprite_light_unread[i].load() != 0) {
                        ImGui::TextDisabled("0 lit: its sprites are drawn in a way that is not "
                                            "read yet");
                    } else if (const float largest = s.rt_sprite_light_largest[i].load();
                               lit > 0 && largest > 0.0f) {
                        ImGui::TextDisabled("%d lit (%d in place of a game lamp), fires %.2f to "
                                            "%.2f m",
                                            lit, s.rt_sprite_light_replacing[i].load(),
                                            s.rt_sprite_light_smallest[i].load(), largest);
                    } else {
                        ImGui::TextDisabled("%d lit (%d in place of a game lamp)", lit,
                                            s.rt_sprite_light_replacing[i].load());
                    }
                    ImGui::Indent();
                    float intensity = s.rt_sprite_light_intensity[i].load();
                    float reach = s.rt_sprite_light_reach[i].load();
                    float colour[3] = {s.rt_sprite_light_colour[i][0].load(),
                                       s.rt_sprite_light_colour[i][1].load(),
                                       s.rt_sprite_light_colour[i][2].load()};
                    float size = s.rt_sprite_light_size[i].load();
                    bool changed = false, done = false;
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
                    changed |= ImGui::SliderFloat("intensity##ptlight", &intensity, 0.0f, 64.0f,
                                                  "%.2f", ImGuiSliderFlags_Logarithmic);
                    done |= ImGui::IsItemDeactivatedAfterEdit();
                    ImGui::SameLine();
                    changed |= ImGui::ColorEdit3("colour##ptlight", colour,
                                                 ImGuiColorEditFlags_NoInputs |
                                                     ImGuiColorEditFlags_Float);
                    done |= ImGui::IsItemDeactivatedAfterEdit();
                    // The fire size the intensity applies to.
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
                    changed |= ImGui::SliderFloat("for a fire of##ptlight", &size, 0.0f, 10.0f,
                                                  "%.2f m", ImGuiSliderFlags_Logarithmic);
                    done |= ImGui::IsItemDeactivatedAfterEdit();
                    if (changed || done) {
                        s.rt_sprite_light_edit[0] = intensity;
                        s.rt_sprite_light_edit[1] = reach;
                        for (int c = 0; c < 3; ++c) {
                            s.rt_sprite_light_edit[2 + c] = colour[c];
                        }
                        s.rt_sprite_light_edit[5] = size;
                        request(static_cast<unsigned long long>(id),
                                done ? BbSettings::SpriteActionLightEditSave
                                     : BbSettings::SpriteActionLightEdit);
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Remove##ptlight")) {
                        request(static_cast<unsigned long long>(id),
                                BbSettings::SpriteActionLightRemove);
                    }
                    ImGui::Unindent();
                    ImGui::PopID();
                }
            }
        }
        ImGui::SeparatorText("Marked sprites");
        SpriteSubsection("Lit sprites##pt", LitSpriteSettings);
        Checkbox("Show sprite marks (debug)##pt", s.rt_particle_debug);
        Hint("Paints every sprite flat: white where a marked mist texture is taken by the fog, "
             "pink for a lit sprite or relit smoke, any other sprite one colour per texture. "
             "Hovering a sprite with the menu open logs its colour, alpha, mark and texture.");
        ImGui::EndDisabled();

        ImGui::SeparatorText("Water");
#ifndef BB_PT_PUBLIC
        bool full_water_color = s.rt_water_full_color;
        if (ImGui::Checkbox("Full-precision water color", &full_water_color)) {
            LogToggle("Full-precision water color", full_water_color);
            s.rt_water_full_color = full_water_color;
        }
        Hint("Keeps all three color channels at each pixel of path-traced sewer water. "
             "Leaves ripple strength and shoreline blending unchanged. Not saved.");
#endif
        {
            // Diagnostics (not saved): what the WATER_SURFACE pass writes for a water pixel.
            static const char* const views[] = {"Shaded",
                                                "Reflection only",
                                                "Bottom only",
                                                "Normal",
                                                "Fresnel / transmission",
                                                "Without its own colour",
                                                "Without the game's layer under it"};
            const int view = std::clamp(s.rt_water_debug.load(), 0, 6);
            ImGui::BeginDisabled(!s.rt_water);
            if (ImGui::BeginCombo("Water surface view", views[view])) {
                for (int i = 0; i < int(std::size(views)); ++i) {
                    if (ImGui::Selectable(views[i], i == view) && i != view) {
                        std::printf("Menu: Water surface view -> %s\n", views[i]);
                        s.rt_water_debug = i;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            Hint("Diagnostics for the path-traced water surface, not saved. Reflection only: "
                 "the reflected light alone. Bottom only: the light through the water alone, "
                 "magenta where no bottom is found. Normal: the ripple normal as colour (red x, "
                 "green up, blue z). Fresnel / transmission: red the share reflected toward "
                 "you, green the share of the bottom's light that gets through. Without its own "
                 "colour: shaded, without the colour the game gives the water itself (the red "
                 "of the Hunter's Nightmare's blood).");
        }

        ImGui::SeparatorText("Reflections");
        ImGui::BeginDisabled(!s.rt_reflect);
        Slider("Reflection strength", s.rt_reflect_strength, 0.0f, 4.0f);
        Hint("1: as the game's materials say. Higher: stronger reflections, for taste.");
        ImGui::BeginDisabled(!s.rt_glass_through || !s.rt_glass_see_through);
        Slider("Glass reflections", s.rt_glass_reflect, 0.0f, 4.0f);
        Hint("How strongly see-through glass reflects the room and the lamps (their highlights "
             "on the glass). 1: physical glass; higher: more visible, like old glass in a dark "
             "room.");
        Slider("Glass grime", s.rt_glass_grime, 0.0f, 2.0f);
        Hint("Keeps the pane's own texture over see-through glass: scuff marks and crackle "
             "catch the room's reflection and dim what shows through them. 0: perfectly "
             "clean glass; 1: the texture as drawn; higher: dirtier.");
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::SeparatorText("Reflection diagnostics");
        {
            bool only = s.rt_reflect_only;
            if (ImGui::Checkbox("Show reflections only", &only)) {
                LogToggle("Show reflections only", only);
                s.rt_reflect_only = only;
            }
        }
        Hint("The picture shows the RT reflections alone (all other light removed). Not saved.");
        {
            bool show = s.rt_glass_show;
            if (ImGui::Checkbox("Show glass", &show)) {
                LogToggle("Show glass", show);
                s.rt_glass_show = show;
            }
        }
        Hint("Tints what the reflections treat as glass: cyan for see-through panes, magenta "
             "for meshes marked Glass but not admitted yet, yellow for mirrors, blue for "
             "water. Not saved.");

        ImGui::EndDisabled(); // path tracing off
    }
    ImGui::EndChild();
    return visible;
}

void IndirectLightingControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Indirect lighting");
    const auto multiplier = [](const char* label, const char* id, std::atomic<float>& setting,
                               float lower, float upper, const char* hint) {
        ImGui::TextUnformatted(label);
        Hint(hint);
        ImGui::SetNextItemWidth(-FLT_MIN);
        float value = setting;
        if (ImGui::SliderFloat(id, &value, lower, upper, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
            setting = std::round(std::clamp(value, lower, upper) * 100.0f) / 100.0f;
        }
    };
    multiplier("Overall indirect strength", "##indirect-strength", s.rt_debug_indirect_strength,
               0.0f, 3.0f, "Scales the finished visible indirect light after the bounces.");
    multiplier("Bounce surface brightness", "##bounce-brightness", s.rt_debug_bounce_brightness,
               1.0f, 4.0f, "Makes each surface return more light to other surfaces. "
                           "The increase can build up across several bounces.");
    ImGui::BeginDisabled(s.rt_debug_bounce_brightness == 1.0f);
    ImGui::TextUnformatted("Bounce colour retention");
    Hint("Controls the extra light from Bounce surface brightness. At 0% it is grey. "
         "At 100% it keeps the surface colour.");
    ImGui::SetNextItemWidth(-FLT_MIN);
    int colour_percent = static_cast<int>(std::round(s.rt_debug_bounce_colour * 100.0f));
    if (ImGui::SliderInt("##bounce-colour", &colour_percent, 0, 100, "%d%%",
                         ImGuiSliderFlags_AlwaysClamp)) {
        s.rt_debug_bounce_colour = std::clamp(colour_percent, 0, 100) / 100.0f;
    }
    ImGui::EndDisabled();
    multiplier("Skylight contribution", "##sky-bounce", s.rt_debug_sky_bounce, 0.0f, 4.0f,
               "Scales diffuse light from open sky, including outdoor hits and cached light. "
               "ReSTIR skylight also scales its own first-bounce sky samples.");
    multiplier("Sun/moon bounce", "##sun-bounce", s.rt_debug_sun_bounce, 0.0f, 4.0f,
               "Scales bounced sun and moon light. Direct lighting and placed window beams "
               "use separate controls.");
    multiplier("Lamp bounce", "##lamp-bounce", s.rt_debug_lamp_bounce, 0.0f, 4.0f,
               "Scales bounced lamp light. Direct lamp lighting uses separate controls.");
    if (ImGui::Button("Reset indirect lighting")) {
        s.ResetIndirectLighting();
    }
    Hint("Let cached lighting settle after changing these controls.");
    ImGui::TextDisabled("Session only");

    const bool picture_available = BbSettings::AllowsDiffusePicture(
        s.rt_debug_indirect_strength, s.rt_debug_sun_bounce, s.rt_debug_lamp_bounce);
    ImGui::BeginDisabled(!picture_available);
    bool diffuse_picture = picture_available && s.rt_debug_diffuse_picture;
    if (ImGui::Checkbox("Use the previous frame for diffuse bounces", &diffuse_picture)) {
        LogToggle("Use the previous frame for diffuse bounces", diffuse_picture);
        s.rt_debug_diffuse_picture = diffuse_picture;
    }
    ImGui::EndDisabled();
    Hint("Uses lighting from the previous frame when a diffuse ray hits a visible surface. "
         "Applies for this session.");
    if (!picture_available) {
        ImGui::TextWrapped("Previous-frame bounces are paused while overall indirect strength, "
                           "sun/moon bounce or lamp bounce differs from 1x.");
    }
    ImGui::Separator();
}

void DebugTab(BbSettings::Values& s, ImVec2 content_size) {
    if (ImGui::BeginChild("Debug", content_size)) {
        const bool pt_active = PathTracingActive(s);
        ImGui::BeginDisabled(!pt_active);
        IndirectLightingControls(s);
        const bool local_exposure_active = s.rt_gi_eye && s.rt_eye_local;
        ImGui::BeginDisabled(!local_exposure_active);
        bool show_gain_map = s.rt_debug_local_exposure_map;
        if (ImGui::Checkbox("Show local exposure gain map", &show_gain_map)) {
            LogToggle("Show local exposure gain map", show_gain_map);
            s.rt_debug_local_exposure_map = show_gain_map;
        }
        if (local_exposure_active && show_gain_map) {
            ImGui::TextWrapped("Extra gain in stops\nBlack 0, blue 0.5, cyan 1, yellow 2, red 2.5");
        }
        ImGui::EndDisabled();
#ifndef BB_PT_PUBLIC
        DebugLightSamplingControls(s, pt_active);

        ImGui::BeginDisabled(!s.rt_precise_ray_origins &&
                             !(s.rt_reflect && s.rt_precise_reflection_origins));
        bool selective_origins = s.rt_debug_selective_origins;
        if (ImGui::Checkbox("Selective ray origins", &selective_origins)) {
            LogToggle("Selective ray origins", selective_origins);
            s.rt_debug_selective_origins = selective_origins;
        }
        Hint("Uses the regular ray offset on low-risk surfaces and keeps precise origins at "
             "edges and uncertain surfaces. Requires Precise ray origins or Precise reflection "
             "origins with reflections enabled. Applies for this session.");
        ImGui::EndDisabled();
        bool reject_self_floor = s.rt_debug_reject_self_floor;
        if (ImGui::Checkbox("Ignore false floor hits", &reject_self_floor)) {
            LogToggle("Ignore false floor hits", reject_self_floor);
            s.rt_debug_reject_self_floor = reject_self_floor;
        }
        Hint("When a diffuse bounce would count the visible triangle as a floor, it searches "
             "behind it for a real floor. Applies for this session.");
        bool keep_near_uv = s.rt_debug_keep_near_uv;
        if (ImGui::Checkbox("Keep nearby surface textures", &keep_near_uv)) {
            LogToggle("Keep nearby surface textures", keep_near_uv);
            s.rt_debug_keep_near_uv = keep_near_uv;
        }
        Hint("Skips texture-only trimming within 100 m when the texture arena is at most 90% full. "
             "Already released textures stay unavailable until recaptured. Applies for this session.");
        bool retry_alpha = s.rt_debug_retry_alpha;
        if (ImGui::Checkbox("Retry cutout capture", &retry_alpha)) {
            LogToggle("Retry cutout capture", retry_alpha);
            s.rt_debug_retry_alpha = retry_alpha;
        }
        Hint("Lets newly drawn static cutouts retry when this frame's capture space is full. "
             "Applies for this session.");
        bool merge_foliage = s.rt_debug_merge_foliage;
        if (ImGui::Checkbox("Merge settled foliage", &merge_foliage)) {
            LogToggle("Merge settled foliage", merge_foliage);
            s.rt_debug_merge_foliage = merge_foliage;
        }
        Hint("Groups foliage cutouts after they settle. If they move, path tracing returns to "
             "individual meshes. Applies for this session.");
        bool cutout_mask = s.rt_debug_cutout_mask;
        if (ImGui::Checkbox("Skip transparent foliage regions", &cutout_mask)) {
            LogToggle("Skip transparent foliage regions", cutout_mask);
            s.rt_debug_cutout_mask = cutout_mask;
        }
        Hint("Builds masks over several seconds for cached foliage. Mixed edges keep their "
             "full alpha test. Requires Ray Reconstruction and Standard light sampling. "
             "Can increase GPU time. Reserves up to 17 MiB until exit. Applies for this session.");
        bool solid_moon = s.rt_debug_solid_moon;
        if (ImGui::Checkbox("Check solid blockers first for moon shadows", &solid_moon)) {
            LogToggle("Check solid blockers first for moon shadows", solid_moon);
            s.rt_debug_solid_moon = solid_moon;
        }
        Hint("Checks solid blockers before testing leaf cutouts. Requires DLSS Ray Reconstruction, "
             "Standard light sampling, and Light through leaves. Pixel probes use the regular "
             "trace. Applies for this session.");
        ImGui::BeginDisabled(!s.rt_lamp_core_characters);
        bool combined_lamp_core = s.rt_debug_combined_lamp_core;
        if (ImGui::Checkbox("Combine lamp shadow checks", &combined_lamp_core)) {
            LogToggle("Combine lamp shadow checks", combined_lamp_core);
            s.rt_debug_combined_lamp_core = combined_lamp_core;
        }
        Hint("Uses one query to test scenery and characters together near each lamp. "
             "Cutout holes and character facing still apply. Requires Characters shadow nearby "
             "lamps. Applies for this session.");
        ImGui::EndDisabled();
        {
            constexpr const char* modes[] = {"Off", "Radiance cache only",
                                             "Radiance cache and secondary hits"};
            const int mode = std::clamp(s.rt_debug_lamp_grid.load(), 0, int(std::size(modes)) - 1);
            if (ImGui::BeginCombo("Spatial lamp grid", modes[mode])) {
                for (int i = 0; i < int(std::size(modes)); ++i) {
                    if (ImGui::Selectable(modes[i], i == mode) && i != mode) {
                        std::printf("Menu: Spatial lamp grid -> %s\n", modes[i]);
                        s.rt_debug_lamp_grid = i;
                    }
                }
                ImGui::EndCombo();
            }
        }
        Hint("Narrows the list to nearby lamps for indirect light in the radiance cache. "
             "The secondary hits mode also narrows the list for bounced rays and reflection hits. "
             "Primary surfaces keep their existing lamp lists. Applies for this session.");
        ImGui::BeginDisabled(s.rt_lamp_rays == 0);
        {
            constexpr struct {
                const char* label;
                int target;
            } modes[] = {{"All candidates", 0}, {"About 8", 8}, {"About 16", 16},
                         {"About 8 (radiance cache only)", BbSettings::Values::CacheOnlyLampCandidates}};
            const int target = s.rt_debug_indirect_lamp_candidates;
            const char* preview = modes[0].label;
            for (const auto& mode : modes) {
                if (mode.target == target) {
                    preview = mode.label;
                    break;
                }
            }
            if (ImGui::BeginCombo("Indirect lamp candidates", preview)) {
                for (const auto& mode : modes) {
                    const bool selected = mode.target == target;
                    if (ImGui::Selectable(mode.label, selected) && !selected) {
                        std::printf("Menu: Indirect lamp candidates -> %s\n", mode.label);
                        s.rt_debug_indirect_lamp_candidates = mode.target;
                    }
                }
                ImGui::EndCombo();
            }
        }
        Hint("Samples a random subset of long lamp lists for diffuse bounces and the radiance "
             "cache. The cache-only choice samples about eight candidates when updating the "
             "built-in radiance cache. Diffuse hits and SHaRC keep their usual sampling in this mode. "
             "Shortlisting can add grain. Requires sampled lamp shadows. Applies for this session.");
        ImGui::EndDisabled();
#if defined(BB_SHARC) && !defined(BB_PT_PUBLIC)
        bool sharc = s.rt_debug_sharc;
        if (ImGui::Checkbox("SHaRC diffuse cache", &sharc)) {
            LogToggle("SHaRC diffuse cache", sharc);
            s.rt_debug_sharc = sharc;
        }
        Hint("Caches ordinary diffuse bounces for this session. Diffuse-only mode uses "
             "80 MiB of additional GPU memory. "
             "Requires active DLSS Ray Reconstruction and Standard light sampling. "
             "Stands by during timing and while either the solid moon blocker or "
             "transparent foliage region test is enabled.");
        if (sharc) {
            ImGui::Indent();
            bool sharc_shared = s.rt_debug_sharc_shared;
            if (ImGui::Checkbox("Use SHaRC for all lighting", &sharc_shared)) {
                LogToggle("Use SHaRC for all lighting", sharc_shared);
                s.rt_debug_sharc_shared = sharc_shared;
            }
            Hint("Extends SHaRC to close hits, reflections, fog, and water for this session. "
                 "Pauses updates to the original cache and reuses its GPU memory.");
            if (sharc_shared) {
                ImGui::Indent();
                bool sharc_early = s.rt_debug_sharc_early;
                if (ImGui::Checkbox("Early SHaRC lookup", &sharc_early)) {
                    LogToggle("Early SHaRC lookup", sharc_early);
                    s.rt_debug_sharc_early = sharc_early;
                }
                Hint("Tests whether the shared cache can skip diffuse material work where safe. "
                     "Applies for this session.");
                ImGui::Unindent();
            }
            ImGui::Unindent();

            const bool pt_active = PathTracingActive(s);
            if (pt_active && s.rt_active_sharc.load()) {
                ImGui::TextDisabled("%s", s.rt_active_sharc_shared.load()
                                              ? "SHaRC active (shared)"
                                              : "SHaRC active (diffuse only)");
            } else {
                ImGui::TextDisabled("SHaRC on standby");
                const char* reason = s.rt_sharc_problem.load();
                if (!pt_active) {
                    reason = "Path tracing must be active.";
                } else if (s.rt_active_denoiser.load() !=
                           BbSettings::ActiveDenoiser::RayReconstruction) {
                    reason = "DLSS Ray Reconstruction must be active.";
                } else if (s.rt_light_sampling.load() != BbSettings::LightSampling::Standard) {
                    reason = "Select Standard light sampling.";
                }
                ImGui::TextWrapped("%s", reason ? reason : "Waiting for a path-traced frame.");
            }
        }
#endif
        bool directional_sky = s.rt_debug_directional_sky;
        if (ImGui::Checkbox("Use directional sky lighting", &directional_sky)) {
            LogToggle("Use directional sky lighting", directional_sky);
            s.rt_debug_directional_sky = directional_sky;
        }
        Hint("Uses the sky map for diffuse bounces and sky lighting in fog. Switch off to use "
             "uniform sky lighting for those effects. Reflections still use their sky map. "
             "Applies for this session.");
#endif
        {
            static const char* views[] = {"All light", "Direct light only",
                                          "Indirect light only", "History length",
                                          "Specular only", "Path cost"};
            const int view = std::clamp(s.rt_path_view.load(), 0, 5);
            if (ImGui::BeginCombo("Path tracing view", views[view])) {
                for (int i = 0; i < 6; ++i) {
                    if (ImGui::Selectable(views[i], i == view) && i != view) {
                        std::printf("Menu: Path tracing view -> %s\n", views[i]);
                        s.rt_path_view = i; // debug, not saved
                    }
                }
                ImGui::EndCombo();
            }
        }
        Hint("Direct light only: the moon and lamps with their shadows. Indirect light only: the "
             "sky and the bounced light. History length: how many frames the shadows have "
             "settled over, red (new) to green (settled), tinted by the surfaces' colour. "
             "Specular only: the highlights and reflections alone. Path cost: what the path "
             "tracer spends on each part of the picture, blue (cheap, about 0.05 ms for a block "
             "of pixels) through green and yellow to red (about 0.8 ms), with fog and mist "
             "drawn over it; the first time it is chosen there is a short pause. Not saved.");
        if (ImGui::Button("Restart lighting")) {
            std::printf("Menu: Restart lighting\n");
            s.rt_path_restart = true;
        }
        Hint("Clears everything the lighting remembers between frames (the radiance cache, the "
             "accumulated light, eye adaptation) and lets it rebuild in about a second. This "
             "also happens by itself after every load; use it if bright patches stick to "
             "surfaces anyway.");
#ifndef BB_PT_PUBLIC
        ImGui::SeparatorText("Fog");
        ImGui::BeginDisabled(!s.rt_fog);
        bool smooth_fog_surfaces = s.rt_debug_smooth_fog_surfaces;
        if (ImGui::Checkbox("Smooth fog at surfaces", &smooth_fog_surfaces)) {
            LogToggle("Smooth fog at surfaces", smooth_fog_surfaces);
            s.rt_debug_smooth_fog_surfaces = smooth_fog_surfaces;
        }
        Hint("Smooths the blend between fog depths at the visible surface.");
        bool smooth_fog_rows = s.rt_debug_smooth_fog_rows;
        if (ImGui::Checkbox("Smooth fog between rows", &smooth_fog_rows)) {
            LogToggle("Smooth fog between rows", smooth_fog_rows);
            s.rt_debug_smooth_fog_rows = smooth_fog_rows;
        }
        Hint("Smooths the transition between neighboring rows of the fog grid.");
        ImGui::EndDisabled();

        ImGui::SeparatorText("Water");
        ImGui::BeginDisabled(!s.rt_water);
        bool original_tint_fade = s.rt_water_original_tint_fade;
        if (ImGui::Checkbox("Use original water tint fade", &original_tint_fade)) {
            LogToggle("Use original water tint fade", original_tint_fade);
            s.rt_water_original_tint_fade = original_tint_fade;
        }
        ImGui::EndDisabled();
        Hint("Restores the game's depth fade for the tint on sewer water and keeps ripple "
             "strength. Applies for this session.");
#endif
        ImGui::EndDisabled(); // path tracing off

        // The RT scene's own view needs only the scene, so it works with path tracing off.
        const bool rt_started = s.rt_supported && s.startup_rt_shadows;
        ImGui::BeginDisabled(!rt_started);
        {
            bool show_rt_depth = s.debug_view == BbSettings::DebugRtDepth;
            if (ImGui::Checkbox("Show RT geometry", &show_rt_depth)) {
                LogToggle("Show RT geometry", show_rt_depth);
                s.debug_view = show_rt_depth ? BbSettings::DebugRtDepth : BbSettings::DebugNone;
            }
        }
        ImGui::EndDisabled();
        Hint("Shows what the path tracer's scene holds: a ray per pixel, its hit compared with "
             "the game's depth. Green: matches (within 5 cm). Yellow: within 50 cm. Red: RT "
             "geometry in front. Cyan: RT hits behind. Blue: no RT geometry (missing from path "
             "tracing). Magenta: RT geometry where the game shows sky. White: only cut-out RT "
             "geometry (foliage, fences) matches. Needs Path tracing (RT) on at game start.");
        // The game's baked light (G-buffer 4 diffuse, G-buffer 5 reflections). With path
        // tracing off, hiding it shows what the game's live lights alone give.
        ImGui::BeginDisabled(!rt_started);
        {
            bool hidden = s.rt_hide_baked_diffuse;
            if (ImGui::Checkbox("Hide the game's baked light", &hidden)) {
                LogToggle("Hide the game's baked light", hidden);
                s.rt_hide_baked_diffuse = hidden; // debug, not saved
            }
            hidden = s.rt_hide_baked_specular;
            if (ImGui::Checkbox("Hide the game's baked reflections", &hidden)) {
                LogToggle("Hide the game's baked reflections", hidden);
                s.rt_hide_baked_specular = hidden; // debug, not saved
            }
            bool measure = s.rt_measure_baked;
            if (ImGui::Checkbox("Measure the game's baked light (log)", &measure)) {
                LogToggle("Measure the game's baked light", measure);
                s.rt_measure_baked = measure; // debug, not saved
            }
        }
        ImGui::EndDisabled();
        Hint("For comparing with path tracing off; path tracing replaces this light, so with it "
             "on the first two change nothing. Hide the game's baked light: leaves out the "
             "game's lightmap light (sky, bounce and whatever else was baked into the map), so "
             "only its live lamps and the moon remain. Hide the game's baked reflections: the "
             "same for its baked reflections. Measure: every 120 frames, logs the baked light at "
             "the right-clicked point and the sun pass's lights. Not saved.");
    }
    ImGui::EndChild();
}
#endif

void DisplayControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Frame generation");
    static const char* frame_gens[] = {"Off", "FSR 3.1 (any GPU)", "DLSS (NVIDIA RTX 40/50)",
        "AMD ML-FG 4.0.1 (RX 9000, 2x SDR, experimental)",
        "AMD ML-FG 4.0.2 (RX 9000, 2x SDR, experimental)"};
    static_assert(sizeof(frame_gens) / sizeof(*frame_gens) == BbSettings::FrameGenCount);
    const int frame_gen = s.frame_gen;
    if (ImGui::BeginCombo("Frame generation", frame_gens[frame_gen])) {
        for (int i = 0; i < BbSettings::FrameGenCount; ++i) {
            const bool supported = (i != BbSettings::FrameGenDlss || s.dlssg_max_multiplier > 1) &&
                (!BbSettings::IsMlFrameGen(i) || s.MlFgSupported(i));
            ImGui::BeginDisabled(!supported);
            if (ImGui::Selectable(frame_gens[i], i == frame_gen)) {
                BbSettings::SelectFrameGen(i);
                dirty = true;
            }
            ImGui::EndDisabled();
            if (!supported) {
                ImGui::SameLine();
                ImGui::TextDisabled(BbSettings::IsMlFrameGen(i) ? "- unavailable" : "- unsupported by this GPU");
                if (BbSettings::IsMlFrameGen(i))
                    if (const char* problem = s.MlFgProblem(i)) Hint(problem);
            }
        }
        ImGui::EndCombo();
    }
    Hint("Generates frames between two of the game's frames: 60 FPS on screen becomes 120. Needs a display with that refresh rate (120 Hz or more at 60 FPS); it pauses when the display cannot show the extra frames, and 3x/4x drop to what it can. Adds a little input latency. Menus and movies are not generated.");
    const int max_multiplier =
        s.frame_gen == BbSettings::FrameGenDlss ? s.dlssg_max_multiplier.load() : 2;
    ImGui::BeginDisabled(s.frame_gen == BbSettings::FrameGenOff || max_multiplier <= 2);
    int multiplier = std::min(s.frame_gen_multiplier.load(), max_multiplier);
    if (ImGui::SliderInt("Multiplier", &multiplier, 2, std::max(max_multiplier, 2), "%dx")) {
        Store(s.frame_gen_multiplier, multiplier, true);
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(s.frame_gen == BbSettings::FrameGenOff);
    Checkbox("Fit to display refresh", s.frame_gen_fit_display);
    ImGui::EndDisabled();
    Hint("On: no more frames than the display shows (an uncapped game gets fewer generated frames, and the GPU does less). Off: the multiplier as chosen; past the refresh rate the display shows the newest frames.");
    // What runs now (fitted: at most the frames the display shows between two of the game's).
    if (s.ActiveFrameGen() != BbSettings::FrameGenOff && !s.frame_gen_hdr && s.frame_gen_display_hz > 0) {
        const int now = std::min(s.frame_gen_now.load(), multiplier - 1);
        if (now > 0 && s.frame_gen_flip_limit > 0) {
            ImGui::TextDisabled("Now %dx on a %d Hz display; V-Sync (FIFO) caps the game at %d FPS",
                                now + 1, s.frame_gen_display_hz.load(),
                                s.frame_gen_flip_limit.load());
        } else if (now > 0) {
            ImGui::TextDisabled("Now %dx on a %d Hz display", now + 1,
                                s.frame_gen_display_hz.load());
        } else if (s.frame_gen_fit_display) {
            ImGui::TextDisabled("Paused: no room on a %d Hz display at this frame rate",
                                s.frame_gen_display_hz.load());
        } else {
            ImGui::TextDisabled("Paused: presenting fell behind (V-Sync on a slower display?)");
        }
    }
    if (BbSettings::IsMlFrameGen(s.frame_gen)) {
        if (const char* problem = s.MlFgProblem(s.frame_gen)) {
            ImGui::PushTextWrapPos();
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", problem);
            ImGui::PopTextWrapPos();
        }
        if (s.frame_gen_hdr)
            ImGui::TextDisabled("ML-FG paused: HDR output.");
    }
    if (const char* problem = s.frame_gen_problem.load(); problem && !s.frame_gen_hdr) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", problem);
    }

    ImGui::SeparatorText("Output resolution");
    static const char* outputs[] = {"1280 x 720", "1920 x 1080", "2560 x 1440", "3840 x 2160",
                                    "2560 x 1080 (21:9)", "3440 x 1440 (21:9)",
                                    "3840 x 1600 (21:9)", "5120 x 2160 (21:9)",
                                    "3840 x 1080 (32:9)", "5120 x 1440 (32:9)"};
    static_assert(sizeof(outputs) / sizeof(*outputs) == BbSettings::OutputCount);
    int output = s.output_res;
    if (ImGui::BeginCombo("Output resolution", outputs[output])) {
        for (int i = 0; i < BbSettings::OutputCount; ++i) {
            if (ImGui::Selectable(outputs[i], i == output)) {
                Store(s.output_res, i, true);
            }
        }
        ImGui::EndCombo();
    }
    if (BbSettings::Ultrawide(s.output_res)) {
        int hud = s.hud_position;
        Store(s.hud_position, hud,
              ImGui::SliderInt("HUD position", &hud, 0, 100, hud == 0 ? "Centred (16:9)" :
                                                         hud == 100 ? "Screen edges" : "%d%%"));
        Hint("Ultrawide (21:9, 32:9): moves the health, items and Blood Echoes from the centred 16:9 area toward the screen edges. Changes require a restart.");
    }
    if (BbSettings::FixedRenderSession()) {
        Hint("Final image and HUD resolution. The preset controls scene resolution relative to the output. 4K Performance is approximately 1920x1080. Changes require a restart.");
    } else {
        Hint("Output and HUD resolution changes at the next frame boundary. The preset controls scene resolution relative to the output. Resizing resets upscaler history and may pause briefly.");
    }
    static const char* live_modes[] = {"Auto (based on GPU)", "Off (faster)", "On"};
    const bool rr_priority = BbSettings::RrPriority();
    const int live = rr_priority ? 2 : s.live_resolution + 1;
    ImGui::BeginDisabled(rr_priority);
    if (ImGui::BeginCombo("Live resolution changes", live_modes[live])) {
        for (int i = 0; i < 3; ++i) {
            if (ImGui::Selectable(live_modes[i], i == live)) {
                Store(s.live_resolution, i - 1, true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (rr_priority) {
        ImGui::TextDisabled("Ray Reconstruction uses live resolution.");
    } else {
        Hint("On: presets change without restarting. Up to 1080p the output changes live too, with "
             "the game's post-processing at 1080p; above that the game is patched to the output "
             "size at startup, so an output change needs a restart to stay sharp. Off: the scene "
             "is patched to the preset resolution at startup. Auto turns it on for capable "
             "discrete GPUs, except for outputs above 1080p with depth of field on, which it "
             "would blur. Changes apply after restarting the game.");
    }
    ImGui::SeparatorText("Game effects (restart required)");
    static const char* lods[] = {"Highest (-2)", "Original", "Lower (1)", "Lowest (2)"};
    static constexpr int lod_values[] = {-2, 0, 1, 2};
    // RT shadows force the highest LOD at startup (patches.py), whatever model_lod says.
    const bool lod_forced = s.rt_shadows;
    int lod_index = 1;
    for (int i = 0; i < 4; ++i) {
        if (lod_values[i] == (lod_forced ? -2 : s.model_lod.load())) lod_index = i;
    }
    ImGui::BeginDisabled(lod_forced);
    if (ImGui::BeginCombo("Model detail", lods[lod_index])) {
        for (int i = 0; i < 4; ++i) {
            if (ImGui::Selectable(lods[i], i == lod_index)) {
                Store(s.model_lod, lod_values[i], true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (lod_forced) {
        Hint("Fixed at Highest while Path tracing (RT) is on: the RT geometry cache needs "
             "models that never switch LOD. Turn RT off to choose another level.");
    } else {
        Hint("Highest model detail can cause missing capes or incorrect armor.");
    }
    if (lod_forced || s.model_lod == -2) {
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Highest can break armor and capes");
    }
    int fov = s.fov;
    Store(s.fov, fov, ImGui::SliderInt("Field of view", &fov, BbSettings::FovMin, BbSettings::FovMax,
                                       fov == BbSettings::FovDefault ? "%d (game)" : "%d"));
    Hint("Vertical field of view in degrees; the game's camera has 43. Every camera is scaled by the same amount (scripts/fov.py).");
    const bool pt_active = PathTracingActive(s);
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        const auto& effect = BbSettings::Effects[e];
        const bool dof = std::strcmp(effect.key, "effect_dof") == 0;
        const bool rr_overrides = rr_priority && dof;
        const bool pt_overrides = pt_active && std::strcmp(effect.key, "effect_ssao") == 0;
        if (pt_overrides || rr_overrides) {
            // Show the forced setting without overwriting the saved game effect.
            bool enabled = false;
            ImGui::BeginDisabled();
            ImGui::Checkbox(effect.label, &enabled);
            ImGui::EndDisabled();
            ImGui::TextDisabled(rr_overrides ? "Ray Reconstruction turns off depth of field."
                                             : "Path tracing replaces the game's ambient occlusion.");
        } else {
            Checkbox(effect.label, s.effects[e]);
        }
    }
    Hint("Effects are applied through game patches at startup (patches/Bloodborne.xml). Motion blur and dynamic shadows can increase GPU load.");
    Hint("Free camera: hold Cross and press L3 (keyboard: Space + Z). Debug menu: left touchpad / Tab. Requires DbgFont14h.ccm and DbgFont14h.tpf in dvdroot_ps4/font from the debug-font mod. Right touchpad: Backspace.");

}

void RestartControls(BbSettings::Values& s) {
    const bool rr_priority = BbSettings::RrPriority();
    // Only the startup DoF patch is overridden. SSAO returns immediately when PT turns off.
    bool effects_need_restart = false;
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        const bool dof = std::strcmp(BbSettings::Effects[e].key, "effect_dof") == 0;
        const bool enabled = s.effects[e] && !(dof && rr_priority);
        const bool startup = s.startup_effects[e] && !(dof && s.startup_rr_priority);
        effects_need_restart |= enabled != startup;
    }
    const int live_resolution = rr_priority ? 1 : s.live_resolution.load();
    const int startup_live_resolution = s.startup_rr_priority ? 1 : s.startup_live_resolution;
    const bool restart = BbSettings::FsrSettingsNeedRestart() || effects_need_restart ||
                         s.object_motion != s.startup_object_motion ||
                         s.model_lod != s.startup_model_lod || s.fov != s.startup_fov ||
                         (s.rt_shadows && !s.startup_rt_shadows) || // the forced LOD patch
                         live_resolution != startup_live_resolution ||
                         s.fps_mode != s.startup_fps_mode || s.frame_cap != s.startup_frame_cap ||
                         BbSettings::ResolutionNeedsRestart();
    if (restart) {
        if (ImGui::Button("Apply and restart")) {
            BbSettings::Save();
            runtime_restart();
        }
        ImGui::SameLine();
    }
}

void OtherControls(BbSettings::Values& s) {
    ImGui::SeparatorText("Other");
    ImGui::TextDisabled("Counter (top right), one switch per line it shows:");
    Checkbox("FPS", s.show_fps);
    ImGui::SameLine();
    Checkbox("Frame times", s.show_frame_times);
    ImGui::SameLine();
    Checkbox("Render latency", s.show_latency);
    ImGui::SameLine();
    Checkbox("VRAM", s.show_vram);
    Checkbox("GPU usage", s.show_gpu);
    ImGui::SameLine();
    Checkbox("CPU usage", s.show_cpu);
    ImGui::SameLine();
    Checkbox("RAM usage", s.show_ram);
    Checkbox("Frame time graph", s.show_fps_graph);
    ImGui::SameLine();
    Checkbox("Colour-coded values", s.counter_colors);
    Checkbox("Mute when the game is in the background", s.mute_unfocused);
    static const char* prompt_modes[] = {"Follow the device in use", "PlayStation", "Keyboard and mouse", "Xbox",
                                         "Nintendo Switch"};
    int prompts = s.button_prompts;
    if (ImGui::BeginCombo("Button prompts", prompt_modes[prompts])) {
        for (int i = 0; i < BbSettings::PromptsCount; ++i) {
            if (ImGui::Selectable(prompt_modes[i], i == prompts)) Store(s.button_prompts, i, true);
        }
        ImGui::EndCombo();
    }
    Hint("The game's button icons: keyboard and mouse keys from input.ini while you play with them, the controller's (PlayStation, Xbox or Switch) while you use it.");

    // The port's credits stay accessible even when path tracing is off.
    if (ImGui::CollapsingHeader("Credits and licenses")) {
        ImGui::TextWrapped("Bloodborne Path Tracing is based on Supermedo's Windows 1.9.9 port, "
                           "bbport by deadinside28 and the shadPS4 renderer.");
        ImGui::TextWrapped("The optional DLSS bridge is adapted from IFreemz's work. It uses "
                           "the NVIDIA DLSS SDK and NGX for Super Resolution, Frame Generation "
                           "and Ray Reconstruction on compatible NVIDIA GeForce RTX GPUs.");
        ImGui::TextWrapped("NVIDIA, GeForce RTX and DLSS are trademarks of NVIDIA Corporation.");
        ImGui::TextWrapped("See README.md and the licenses folder for full credits.");
    }
}

void PostProcessingControls(BbSettings::Values& s, bool& compare) {
    ImGui::SeparatorText("Color grading");
    const bool active = PathTracingActive(s);
    ImGui::BeginDisabled(!PathTracingRequested(s));
    int style = s.post.style.load();
    if (ImGui::Combo("Style", &style, BbSettings::PostStyleNames,
                     IM_ARRAYSIZE(BbSettings::PostStyleNames))) {
        Store(s.post.style, style, true);
        std::printf("Menu: style %s, tone %s, strength %d%%\n", BbSettings::PostStyleNames[style],
                    BbSettings::PostToneNames[s.post.tone.load()], s.post.strength[style].load());
    }
    static constexpr const char* descriptions[] = {
        "Uses the original colors and tone response.",
        "Balances saturation and keeps shadow detail for a natural look.",
        "Deepens shadows and mutes colors for a darker look.",
        "Warms highlights and cools shadows for stronger color separation.",
        "Cools the scene and preserves warm light around lamps.",
    };
    static_assert(IM_ARRAYSIZE(descriptions) == IM_ARRAYSIZE(BbSettings::PostStyleNames));
    ImGui::TextWrapped("%s", descriptions[style]);
    ImGui::BeginDisabled(style == 0);
    int strength = s.post.strength[style].load();
    if (ImGui::SliderInt("Strength", &strength, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
        Store(s.post.strength[style], strength, true);
    }
    ImGui::BeginDisabled(strength == 0);
    int tone = s.post.tone.load();
    if (ImGui::Combo("Tone response", &tone, BbSettings::PostToneNames,
                     IM_ARRAYSIZE(BbSettings::PostToneNames))) {
        Store(s.post.tone, tone, true);
        std::printf("Menu: tone response %s\n", BbSettings::PostToneNames[tone]);
    }
    Hint("Preset uses each style's contrast and highlight response. Other choices override "
         "the curve for every style.");
    if (tone != 0 && style != 0) {
        ImGui::TextWrapped("%s overrides each style's tone curve. Select Preset to restore it.",
                           BbSettings::PostToneNames[tone]);
    }
    ImGui::BeginDisabled(!active);
#ifndef BB_PT_PUBLIC
    if (style == 1 && tone == 0) {
        bool stronger = s.post.strong_realism;
        if (ImGui::Checkbox("Stronger Realism contrast (debug)", &stronger)) {
            LogToggle("Stronger Realism contrast", stronger);
            s.post.strong_realism = stronger;
        }
        Hint("Separates light and dark midtones while protecting deep shadows and bright lamps. "
             "Leaves exposure, color balance and sharpening unchanged. Only for this session.");
    }
#endif
    ImGui::Button("Hold for Original");
    compare = ImGui::IsItemActive() && !ImGui::GetIO().AppFocusLost;
    ImGui::SameLine();
    bool split = s.post.split;
    if (ImGui::Checkbox("Split grade", &split)) {
        LogToggle("Split grade", split);
        s.post.split = split;
    }
    Hint("Shows Original on the left and the selected style on the right. Both sides use "
         "the same exposure and sharpening. Only applies during this session.");
    if (style && strength && active) {
        if (compare) ImGui::TextDisabled("Showing Original");
        else if (!s.post.graded) ImGui::TextDisabled("No color grade on the last frame.");
        else ImGui::TextDisabled("%s", split ? "Original left, style right" : "Color grade active");
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!active) ImGui::TextDisabled("Color grading needs active path tracing.");
    ExposureControls(s);
    ImGui::EndDisabled();

    ImGui::SeparatorText("Sharpening");
    ImGui::BeginDisabled(s.upscaler == BbSettings::UpscalerOff);
    SharpeningControls(s);
    ImGui::BeginDisabled(s.sharpen || !PathTracingRequested(s));
    int sharpness = s.post.sharpness.load();
    if (ImGui::SliderInt("After tone mapping", &sharpness, 0, 100, "%d%%",
                         ImGuiSliderFlags_AlwaysClamp)) {
        Store(s.post.sharpness, sharpness, true);
    }
    ImGui::EndDisabled();
    if (s.sharpen) {
        ImGui::TextDisabled("Turn off upscaler sharpening to try sharpening after tone mapping.");
    } else if (sharpness > 0) {
        ImGui::TextDisabled("%s", s.post.sharpened ? "Active before the HUD."
                                                   : "Inactive on the last frame.");
    }
    Hint("Applies RCAS to the finished path-traced scene before the HUD. Set to 0 to disable.");
    ImGui::EndDisabled();
}

void Menu() {
    auto& s = BbSettings::Get();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + 40.0f * base_scale,
                                   viewport->WorkPos.y + 40.0f * base_scale),
                            ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(ImVec2(620.0f * base_scale, 760.0f * base_scale), ImGuiCond_Appearing);
    // A menu taller than the screen would leave its last row (Close) off screen: the window
    // stays within the screen (below its 40 px offset) and scrolls instead.
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(0.0f, 0.0f),
        ImVec2(FLT_MAX, std::max(viewport->WorkSize.y - 60.0f * base_scale, 200.0f * base_scale)));
    bool keep_open = true;
    static const std::string title = "Bloodborne - Settings (" + MenuOpeners() + ")###settings";
    if (!ImGui::Begin(title.c_str(), &keep_open, ImGuiWindowFlags_NoCollapse)) {
#ifndef BB_PT_PUBLIC
        CancelSunMark(s);
#endif
        s.post.compare = false;
        ImGui::End();
        if (!keep_open) SetOpen(false);
        return;
    }
    ImGui::Text("%s", FpsText().c_str());

#ifndef BB_PT_PUBLIC
    bool world_editor_visible = false;
#endif
    bool compare = false;
    if (ImGui::BeginTabBar("Settings tabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
        // Scrolling a long section must leave the tab bar and shared actions in reach.
        const ImVec2 content_size(0.0f, -ImGui::GetFrameHeightWithSpacing());
        if (ImGui::BeginTabItem("Graphics")) {
            if (ImGui::BeginChild("Graphics", content_size)) {
                UpscalingControls(s);
                DisplayControls(s);
                OtherControls(s);
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Path tracing")) {
            if (ImGui::BeginChild("Path tracing", content_size)) {
                PathTracingControls(s);
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Volumetric fog")) {
            if (ImGui::BeginChild("Volumetric fog", content_size)) {
                VolumetricFogControls(s);
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Post-processing")) {
            if (ImGui::BeginChild("Post-processing", content_size)) {
                PostProcessingControls(s, compare);
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
#ifndef BB_PT_PUBLIC
        if (ImGui::BeginTabItem("World Editor")) {
            world_editor_visible = WorldEditorTab(s, content_size);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Debug")) {
            DebugTab(s, content_size);
            ImGui::EndTabItem();
        }
#endif
        ImGui::EndTabBar();
    }
#ifndef BB_PT_PUBLIC
    // Leaving the editor restores the saved sun mark before scene input is handled.
    if (!world_editor_visible) CancelSunMark(s);
#endif
    s.post.compare = keep_open && compare;
    RestartControls(s);
    if (ImGui::Button("Close")) {
        keep_open = false;
    }
    // Issues #74, #116: leaving the game from the pad (this menu opens with L3+R3). A second
    // press confirms; the window thread then closes like the window's own close button.
    // (From bbport 0.51.)
    static bool quit_armed;
    ImGui::SameLine();
    // One ID for both labels ("###bb_quit"): with a new ID the button lost the pad's or keyboard's
    // focus at the first press, which disarmed it at once.
    if (ImGui::Button(quit_armed ? "Press again to quit###bb_quit" : "Quit game###bb_quit")) {
        if (quit_armed) {
            SDL_Event quit{};
            quit.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit);
        }
        quit_armed = !quit_armed;
    }
    if (quit_armed && !ImGui::IsItemFocused() && !ImGui::IsItemHovered()) {
        quit_armed = false;
    }
    ImGui::SameLine();
#ifdef BB_PT_PUBLIC
    ImGui::TextDisabled("Changes are saved to bbport.ini as you make them");
#else
    ImGui::TextDisabled("Saved automatically");
#endif
    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}

// The game's text dialog: what is typed, and how to finish (keyboard or controller).
void TextEntryBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.32f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##text_entry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", text_entry_prompt.c_str());
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.4f);
    ImGui::Text("%s_", text_entry_text.c_str());
    // bbport: the IME places its candidate list next to this line (TextEntryArea), the cursor
    // where the "_" is drawn.
    const ImVec2 line_min = ImGui::GetItemRectMin(), line_max = ImGui::GetItemRectMax();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float cursor = ImGui::CalcTextSize(text_entry_text.c_str()).x;
    text_entry_area = {line_min.x, line_min.y, line_max.x - line_min.x, line_max.y - line_min.y,
                       cursor, display.x, display.y};
    text_entry_drawn = true;
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
    ImGui::TextDisabled("Keyboard: type, Backspace to erase, Enter = OK, Esc = cancel");
    ImGui::TextDisabled("Controller: Cross (A) = OK, Circle (B) = cancel");
    ImGui::End();
}

#ifndef BB_PT_PUBLIC
// Tints the picked mesh in the scene with a line round it (Mesh marks; RtFoliage draws the mask
// while the menu is open), to show what a mark would apply to.
void PickedMeshTint() {
    auto& shared = BbMeshHighlight::Get();
    const std::uint64_t view = shared.view;
    if (view == 0 || BbSettings::Get().rt_probe_entry < 0 || !BbMeshHighlight::Fresh()) {
        return;
    }
    static std::uint64_t added_view = 0;
    static VkDescriptorSet texture = VK_NULL_HANDLE;
    if (added_view != view) {
        added_view = view;
        texture = ImGui_ImplVulkan_AddTexture(reinterpret_cast<VkImageView>(view),
                                              VK_IMAGE_LAYOUT_GENERAL);
    }
    if (texture == VK_NULL_HANDLE) {
        return;
    }
    const ImVec2 from = PictureAt(shared.shift_u, shared.shift_v);
    ImGui::GetBackgroundDrawList()->AddImage(
        ImTextureRef{reinterpret_cast<ImTextureID>(texture)}, from,
        ImVec2(from.x + picture_size.x, from.y + picture_size.y), ImVec2(0.0f, 0.0f),
        ImVec2(shared.u_max, shared.v_max), IM_COL32(90, 220, 255, 255));
}

// Outlines the picked mesh's box in the scene while the menu is open (Mesh marks; RtFoliage's
// probe projects its corners): its whole extent, hidden parts included.
void PickedMeshOutline() {
    const auto& s = BbSettings::Get();
    const int entry = s.rt_probe_entry;
    if (!s.rt_probe_box_valid || entry < 0) {
        return;
    }
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    ImVec2 corner[8];
    ImVec2 top(size.x, size.y);
    for (int c = 0; c < 8; ++c) {
        corner[c] = PictureAt(s.rt_probe_box_u[c], s.rt_probe_box_v[c]);
        if (corner[c].y < top.y) {
            top = corner[c];
        }
    }
    auto* draw = ImGui::GetBackgroundDrawList();
    const ImU32 colour = IM_COL32(90, 220, 255, 230);
    for (int c = 0; c < 8; ++c) {
        for (int bit = 1; bit < 8; bit <<= 1) {
            if ((c & bit) == 0) {
                draw->AddLine(corner[c], corner[c | bit], IM_COL32(0, 0, 0, 180), 3.0f);
                draw->AddLine(corner[c], corner[c | bit], colour, 1.5f);
            }
        }
    }
    char label[48];
    std::snprintf(label, sizeof(label), "picked mesh %d", entry);
    const ImVec2 at(top.x + 4.0f, top.y - ImGui::GetFontSize() - 2.0f);
    draw->AddText(ImVec2(at.x + 1.0f, at.y + 1.0f), IM_COL32(0, 0, 0, 220), label);
    draw->AddText(at, colour, label);
}

// The lamps path tracing lights with, where they are on screen ("Show lamps"; RtBounce writes
// them every traced frame). Drawn under the menu's windows.
void LampMarkers() {
    std::vector<BbLampMarkers::Marker> markers;
    {
        auto& shared = BbLampMarkers::Get();
        std::scoped_lock lock{shared.mutex};
        markers = shared.markers;
    }
    auto* draw = ImGui::GetBackgroundDrawList();
    const float radius = 5.0f * base_scale;
    for (const auto& m : markers) {
        // An area light (Placed lights): its rectangle and a stroke out of its lit face, in its
        // marker's colour, whether or not its centre is on screen.
        if (m.panel) {
            const ImU32 outline = m.distant ? IM_COL32(200, 150, 255, 255)
                                            : IM_COL32(110, 190, 255, 255);
            ImVec2 corners[4];
            for (int k = 0; k < 4; ++k) {
                corners[k] = PictureAt(m.panel_u[k], m.panel_v[k]);
            }
            const ImVec2 centre = PictureAt(m.u, m.v);
            const ImVec2 tip = PictureAt(m.panel_u[4], m.panel_v[4]);
            draw->AddPolyline(corners, 4, IM_COL32(0, 0, 0, 200), ImDrawFlags_Closed, 3.5f);
            draw->AddPolyline(corners, 4, outline, ImDrawFlags_Closed, 1.5f);
            draw->AddLine(centre, tip, IM_COL32(0, 0, 0, 200), 3.5f);
            draw->AddLine(centre, tip, outline, 1.5f);
            draw->AddCircleFilled(tip, radius * 0.45f, outline, 10);
        }
        if (m.u < 0.0f || m.u > 1.0f || m.v < 0.0f || m.v > 1.0f) {
            continue;
        }
        const ImVec2 c = PictureAt(m.u, m.v);
        const ImU32 colour = m.distant                          ? IM_COL32(200, 150, 255, 255)
                             : m.state == BbLampMarkers::Drawn  ? IM_COL32(80, 255, 120, 255)
                             : m.state == BbLampMarkers::Kept   ? IM_COL32(255, 215, 60, 255)
                             : m.state == BbLampMarkers::Fading ? IM_COL32(255, 140, 40, 255)
                             : m.state == BbLampMarkers::Marked ? IM_COL32(110, 190, 255, 255)
                                                                : IM_COL32(255, 70, 70, 255);
        draw->AddCircle(c, radius, IM_COL32(0, 0, 0, 200), 16, 3.0f);
        draw->AddCircle(c, radius, colour, 16, 1.5f);
        if (m.placed) {
            draw->AddCircleFilled(c, radius * 0.5f, colour, 12);
        }
        if (m.selected) {
            // The menu's selected game lamp (Game lamps sliders).
            draw->AddCircle(c, radius * 2.0f, IM_COL32(0, 0, 0, 200), 20, 3.5f);
            draw->AddCircle(c, radius * 2.0f, IM_COL32(255, 255, 255, 240), 20, 2.0f);
        }
        if (m.edited) {
            draw->AddCircleFilled(c, radius * 0.3f, IM_COL32(255, 255, 255, 255), 10);
        }
        if (m.fill) {
            draw->AddCircle(c, radius * 1.5f, IM_COL32(0, 0, 0, 200), 18, 3.0f);
            draw->AddCircle(c, radius * 1.5f, IM_COL32(190, 120, 255, 255), 18, 1.5f);
        }
        const char* edited = m.fill && m.edited ? ", fill light, edited"
                             : m.fill           ? ", fill light"
                             : m.edited         ? ", edited"
                                                : "";
        char label[96];
        const char* state = m.state == BbLampMarkers::Drawn    ? ""
                            : m.state == BbLampMarkers::Kept   ? ", not drawn"
                            : m.state == BbLampMarkers::Fading ? ", fading"
                                                               : ", dropped";
        if (m.state == BbLampMarkers::Drawn) {
            std::snprintf(label, sizeof(label), "%u: %.1f m, %.2f%s", m.slot, m.radius,
                          m.brightness, edited);
        } else if (m.beam) {
            std::snprintf(label, sizeof(label), "beam: %.0f m, %.2f, %s", m.radius, m.brightness,
                          m.distant ? "long distance" : "placed");
        } else if (m.state == BbLampMarkers::Marked && m.distant) {
            std::snprintf(label, sizeof(label), "%u: %.0f m, %.2f, long distance%s (%.0f m away)",
                          m.slot, m.radius, m.brightness, m.panel ? " area light" : "",
                          m.distance);
        } else if (m.state == BbLampMarkers::Marked && m.user_placed) {
            std::snprintf(label, sizeof(label), "%u: %.1f m, %.2f, placed%s", m.slot, m.radius,
                          m.brightness, m.panel ? " area light" : "");
        } else if (m.state == BbLampMarkers::Marked) {
            std::snprintf(label, sizeof(label), "%u: %.1f m, %.2f, %u marked", m.slot, m.radius,
                          m.brightness, m.members);
        } else {
            std::snprintf(label, sizeof(label), "%u: %.1f m, %.2f%s%s %u", m.slot, m.radius,
                          m.brightness, edited, state, m.unseen);
        }
        const ImVec2 at(c.x + radius + 3.0f * base_scale, c.y - ImGui::GetFontSize() * 0.5f);
        draw->AddText(ImVec2(at.x + 1.0f, at.y + 1.0f), IM_COL32(0, 0, 0, 220), label);
        draw->AddText(at, colour, label);
    }
}

#endif
const char* UpscalerLabel(int upscaler) {
    switch (upscaler) {
    case BbSettings::UpscalerFsr3: return "FSR 3.1";
    case BbSettings::UpscalerFsr4: return "FSR 4";
    case BbSettings::UpscalerFsr411: return "FSR 4.1.1";
    case BbSettings::UpscalerFsr412: return "FSR 4.1.2";
    case BbSettings::UpscalerTaa: return "TAA";
    case BbSettings::UpscalerDlss: return "DLSS";
    default: return "";
    }
}

// The upscaler's vendor colour, as the vendors brand them.
// TODO(port): Intel XeSS (blue, #0068B5) when it is implemented: add the enum value in
// bbport_settings.h and a case here.
ImVec4 UpscalerColor(int upscaler) {
    switch (upscaler) {
    case BbSettings::UpscalerDlss:
        return ImVec4(0.55f, 0.90f, 0.30f, 1.0f); // NVIDIA green
    case BbSettings::UpscalerFsr3:
    case BbSettings::UpscalerFsr4:
    case BbSettings::UpscalerFsr411:
    case BbSettings::UpscalerFsr412:
        return ImVec4(0.95f, 0.40f, 0.35f, 1.0f); // AMD red
    default:
        return ImVec4(0.75f, 0.75f, 0.75f, 1.0f); // TAA, off: no vendor
    }
}

/// The processor name Windows shows in System settings, read once (a reference: the counter asks
/// for it every frame).
const std::string& CpuName() {
#if defined(_WIN32)
    static const std::string name = [] {
        wchar_t buffer[256]{};
        DWORD bytes = sizeof(buffer);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                         L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, buffer, &bytes) !=
            ERROR_SUCCESS) {
            return std::string{};
        }
        char utf8[512]{};
        const int length =
            WideCharToMultiByte(CP_UTF8, 0, buffer, -1, utf8, sizeof(utf8), nullptr, nullptr);
        return std::string(utf8, length > 1 ? size_t(length - 1) : 0);
    }();
    return name;
#else
    static const std::string name;
    return name;
#endif
}

std::string gpu_name; ///< the Vulkan device's model name, set in Init
u32 output_width = 0, output_height = 0; ///< the presented size, set in Render

// A dim label, with every value starting in the same column (the reference overlay's look). The
// column is measured, not a constant: a longer label or a larger UI scale would otherwise crowd a
// value or clip it.
void Label(const char* text, float column) {
    ImGui::TextDisabled("%s", text);
    ImGui::SameLine(column);
}

// Frame-time graph: the last four seconds as a filled curve, milliseconds on the left, the same
// heights read as FPS on the right. Auto-ranged like a scope, no fixed reference lines: the axes
// carry the scale. Each axis gets a gutter sized from its own widest tick, and the plot is inset by
// half a line top and bottom, so no number sits on the curve or gets cut by the box.
void FrameTimeGraph(float average_ms) {
    char text[32];
    const float font = ImGui::GetFontSize();
    const float unit = 4.0f * base_scale;
    // The samples in ring order, oldest first. frame_history_next is the next slot to write, so the
    // oldest stored one is frame_history_count back from it (not next itself: it is unwritten until
    // the ring has filled once).
    const size_t oldest =
        (frame_history_next + FrameHistorySize - frame_history_count) % FrameHistorySize;
    float lo = frame_history[oldest];
    float hi = lo;
    for (size_t i = 1; i < frame_history_count; ++i) {
        const float ms = frame_history[(oldest + i) % FrameHistorySize];
        lo = std::min(lo, ms);
        hi = std::max(hi, ms);
    }
    // At least 4 ms of span, so a steady scene does not zoom into noise.
    if (hi - lo < 4.0f) {
        const float mid = 0.5f * (lo + hi);
        lo = mid - 2.0f;
        hi = mid + 2.0f;
    }
    lo = std::max(lo - 0.4f, 0.0f);
    hi += 0.4f;

    const float ticks[3] = {lo, 0.5f * (lo + hi), hi};
    float gutter_l = 0.0f, gutter_r = 0.0f;
    for (const float ms : ticks) {
        std::snprintf(text, sizeof(text), "%.1f", double(ms));
        gutter_l = std::max(gutter_l, ImGui::CalcTextSize(text).x);
        std::snprintf(text, sizeof(text), "%.0f", double(ms > 0.0f ? 1000.0f / ms : 0.0f));
        gutter_r = std::max(gutter_r, ImGui::CalcTextSize(text).x);
    }
    gutter_l += unit * 2.0f;
    gutter_r += unit * 2.0f;

    const float plot_w = 210.0f * base_scale;
    const float vpad = font * 0.5f + unit; // half a line above and below the plot
    const float w = gutter_l + plot_w + gutter_r;
    const float h = 60.0f * base_scale + 2.0f * vpad;

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 end{origin.x + w, origin.y + h};
    ImGui::Dummy(ImVec2(w, h));
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 plot_min{origin.x + gutter_l, origin.y + vpad};
    const ImVec2 plot_max{end.x - gutter_r, end.y - vpad};
    IM_ASSERT(plot_max.x > plot_min.x && plot_max.y > plot_min.y); // gutters fit in the box
    const float plot_h = plot_max.y - plot_min.y;
    const ImVec4 tone = PaceColor(average_ms);
    const ImU32 line = ImGui::ColorConvertFloat4ToU32(tone);
    const ImU32 fill_top = ImGui::ColorConvertFloat4ToU32(ImVec4(tone.x, tone.y, tone.z, 0.35f));
    const ImU32 fill_bottom = ImGui::ColorConvertFloat4ToU32(ImVec4(tone.x, tone.y, tone.z, 0.02f));
    const ImU32 grid = ImGui::ColorConvertFloat4ToU32(ImVec4(1.0f, 1.0f, 1.0f, 0.08f));
    const bool plain = PlainCounter();
    const ImU32 ms_text = ImGui::ColorConvertFloat4ToU32(plain ? PlainValue : ImVec4(0.62f, 0.80f, 0.92f, 1.0f));
    const ImU32 fps_text = ImGui::ColorConvertFloat4ToU32(plain ? PlainValue : ImVec4(0.55f, 0.95f, 0.55f, 1.0f));

    draw->AddRectFilled(origin, end, ImGui::ColorConvertFloat4ToU32(ImVec4(0, 0, 0, 0.42f)),
                        4.0f * base_scale);
    const auto y_for = [&](float ms) {
        return plot_max.y - plot_h * (ms - lo) / (hi - lo);
    };
    for (int tick = 2; tick >= 0; --tick) {
        const float y = y_for(ticks[tick]);
        draw->AddLine(ImVec2(plot_min.x, y), ImVec2(plot_max.x, y), grid, 1.0f);
        std::snprintf(text, sizeof(text), "%.1f", double(ticks[tick]));
        draw->AddText(ImVec2(origin.x + unit, y - font * 0.5f), ms_text, text);
        std::snprintf(text, sizeof(text), "%.0f",
                      double(ticks[tick] > 0.0f ? 1000.0f / ticks[tick] : 0.0f));
        const ImVec2 size = ImGui::CalcTextSize(text);
        draw->AddText(ImVec2(end.x - unit - size.x, y - font * 0.5f), fps_text, text);
    }

    const float step = (plot_max.x - plot_min.x) / float(FrameHistorySize);
    ImVec2 points[FrameHistorySize];
    for (size_t i = 0; i < frame_history_count; ++i) {
        const size_t sample = (oldest + i) % FrameHistorySize; // oldest first
        const float x = plot_min.x + step * float(i + 1);
        points[i] = ImVec2(x, std::clamp(y_for(frame_history[sample]), plot_min.y, plot_max.y));
        draw->AddRectFilledMultiColor(ImVec2(x - step, points[i].y), ImVec2(x, plot_max.y),
                                      fill_top, fill_top, fill_bottom, fill_bottom);
    }
    draw->AddPolyline(points, int(frame_history_count), line, ImDrawFlags_None, 1.5f * base_scale);
    draw->AddCircleFilled(points[frame_history_count - 1], 2.2f * base_scale, line);
}

void FpsCounter() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad,
                                   viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.5f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    const auto& s = BbSettings::Get();
    const ImVec4 pace = PaceColor(frame_ms_avg);
    const float rate = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
    constexpr double gb = 1024.0 * 1024.0 * 1024.0;
    const float model_gap = 12.0f * base_scale;
    // One value column for the whole panel, as wide as the longest label it can show plus a gap.
    // Measured and constant, so values line up and never move when a switch is flipped.
    float column = 0.0f;
    for (const char* label : {"FPS:", "Frame:", "Latency:", "VRAM:", "GPU:", "CPU:", "RAM:"}) {
        column = std::max(column, ImGui::CalcTextSize(label).x);
    }
    column += 10.0f * base_scale;
    if (s.show_fps) {
        Label("FPS:", column);
        ImGui::PushStyleColor(ImGuiCol_Text, pace);
        ImGui::Text("%.1f", double(rate));
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, model_gap);
        const int out = s.output_res;
        ImGui::TextDisabled("|  %ux%u", output_width ? output_width : u32(BbSettings::OutputWidths[out]),
                            output_height ? output_height : u32(BbSettings::OutputHeights[out]));
        const int active_upscaler = s.ActiveUpscaler();
        if (UpscalerLabel(active_upscaler)[0] != '\0') {
            ImGui::SameLine(0.0f, 6.0f * base_scale);
            ImGui::TextColored(PlainCounter() ? PlainValue : UpscalerColor(active_upscaler), "%s",
                               UpscalerLabel(active_upscaler));
        }
        const int generated = s.frame_gen != BbSettings::FrameGenOff ? s.frame_gen_now.load() : 0;
        if (generated > 0 && s.game_fps > 0.0f) {
            ImGui::SameLine(0.0f, 6.0f * base_scale);
            ImGui::TextDisabled("(game %.0f, %dx)", double(s.game_fps.load()), generated);
        }
    }
    if (s.show_frame_times) {
        Label("Frame:", column);
        ImGui::PushStyleColor(ImGuiCol_Text, pace);
        ImGui::Text("%.1f ms", frame_ms_avg);
        ImGui::PopStyleColor();
    }
    // Render latency, its own line (it sat under FPS, where players took it for the frame time):
    // from the game starting a frame to the GPU finishing it (vk_low_latency.cpp), and the low
    // latency mode.
    if (s.show_latency) {
        static const char* modes[] = {"Low latency off", "Reflex", "Reflex + Boost", "Anti-Lag 2",
                                      "Low latency"};
        const int mode = std::clamp(s.latency_mode.load(), 0, 4);
        Label("Latency:", column);
        if (const float latency = s.latency_ms.load(std::memory_order_relaxed); latency > 0.0f) {
            ImGui::Text("%.1f ms", double(latency));
        } else {
            ImGui::TextDisabled("--");
        }
        ImGui::SameLine(0.0f, model_gap);
        ImGui::TextDisabled("|  render latency, %s", modes[mode]);
    }
    // Video memory in use, against the limit the collector holds itself to: the same numbers the
    // low-memory warning reports. 0, so nothing shown, until the first collector pass.
    const u64 used = vram_used.load(std::memory_order_relaxed);
    if (s.show_vram && used != 0) {
        const u64 limit = vram_limit.load(std::memory_order_relaxed);
        Label("VRAM:", column);
        ImGui::PushStyleColor(ImGuiCol_Text,
                             VramColor(used, vram_pressure.load(std::memory_order_relaxed),
                                       vram_critical.load(std::memory_order_relaxed)));
        if (limit != 0) {
            ImGui::Text("%.1f / %.1f GB", double(used) / gb, double(limit) / gb);
        } else {
            ImGui::Text("%.1f GB", double(used) / gb);
        }
        ImGui::PopStyleColor();
        // The card's own headroom: the limit above is the port's conservative budget, so without
        // this "4.6 of 4.6" reads as "the card is full" when it is not.
        ImGui::SameLine(0.0f, 8.0f * base_scale);
        ImGui::TextDisabled("(card: %.1f GB free)",
                            double(vram_card_free.load(std::memory_order_relaxed)) / gb);
    }
    if (s.show_gpu) {
        Label("GPU:", column);
        const float gpu = Load().gpu.load(std::memory_order_relaxed);
        if (gpu < 0.0f) {
            ImGui::TextDisabled("--");
        } else {
            ImGui::TextColored(LoadColor(gpu, 90.0f, 97.0f), "%.0f%%", double(gpu));
        }
        if (!gpu_name.empty()) {
            ImGui::SameLine(0.0f, model_gap);
            ImGui::TextDisabled("%s", gpu_name.c_str());
        }
    }
    if (s.show_cpu) {
        Label("CPU:", column);
        const float cpu = Load().cpu.load(std::memory_order_relaxed);
        if (cpu < 0.0f) {
            ImGui::TextDisabled("--");
        } else {
            ImGui::TextColored(LoadColor(cpu, 70.0f, 90.0f), "%.0f%%", double(cpu));
        }
        const std::string& model = CpuName();
        if (!model.empty()) {
            ImGui::SameLine(0.0f, model_gap);
            ImGui::TextDisabled("%s", model.c_str());
        }
    }
    if (s.show_ram) {
        Label("RAM:", column);
        const u64 ram = Load().ram.load(std::memory_order_relaxed);
        if (ram == 0) {
            ImGui::TextDisabled("--");
        } else {
            ImGui::Text("%.1f GB", double(ram) / gb);
            // The machine's headroom, like the VRAM row's card figure: the game's working set on
            // its own looks like it is eating all the memory.
            const u64 free = Load().ram_free.load(std::memory_order_relaxed);
            if (free != 0) {
                ImGui::SameLine(0.0f, 8.0f * base_scale);
                ImGui::TextDisabled("(%.1f GB free)", double(free) / gb);
            }
        }
    }
    if (s.show_fps_graph && frame_history_count > 1) {
        FrameTimeGraph(frame_ms_avg);
        // Legend under the graph, the current values of what the line shows.
        const float square = 9.0f * base_scale;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(square, square));
        ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + square, at.y + square),
                                                  ImGui::ColorConvertFloat4ToU32(pace),
                                                  1.5f * base_scale);
        ImGui::SameLine(0.0f, 6.0f * base_scale);
        ImGui::Text("Frame: %.1f ms", frame_ms_avg);
        ImGui::SameLine(0.0f, 14.0f * base_scale);
        ImGui::TextDisabled("%.0f FPS", double(rate));
    }
    ImGui::End();
}

// F10 (keyboard, menu open or closed): the menu's "Path tracing (RT)" switch, saved that
// frame by SaveChanges. Not F8: the window thread takes F8 to reload input.ini
// (hotkey_reload_inputs) before this handler sees the key.
void TogglePathTracing() {
    auto& s = BbSettings::Get();
    if (!s.rt_supported) {
        const char* problem = s.rt_problem.load();
        notice = std::string("Path tracing unavailable") + (problem ? std::string(": ") + problem
                                                                    : std::string());
    } else {
        const bool on = !s.rt_shadows;
        s.rt_shadows = on;
        s.rt_path = on;
        notice = !on                   ? "Path tracing off"
                 : s.startup_rt_shadows ? "Path tracing on"
                                        : "Path tracing on after a restart";
        dirty = true; // saved this frame (SaveChanges)
    }
    std::printf("Keys: F10: %s\n", notice.c_str());
    notice_until = (std::chrono::steady_clock::now() + std::chrono::seconds(2))
                       .time_since_epoch()
                       .count();
}

void Notice() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextUnformatted(notice.c_str());
    ImGui::End();
}

bool WarningActive() {
    std::scoped_lock lock{warn_mutex};
    return !warn_headline.empty() && std::chrono::steady_clock::now() < warn_until;
}

// Amber banner at the top of the screen: the player should save before the game runs out of
// video memory (nothing is blocked; the game still crashes if it has to). The headline is
// brighter than the detail so the point of the banner reads first.
void WarningBanner() {
    std::string headline, detail;
    float fraction = -1.0f;
    {
        std::scoped_lock lock{warn_mutex};
        headline = warn_headline;
        detail = warn_detail;
        fraction = warn_fraction;
    }
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + 24.0f * base_scale),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.42f, 0.20f, 0.02f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.95f, 0.60f, 0.20f, 1.0f));
    if (ImGui::Begin("##vram-warning", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing)) {
        ImGui::PushTextWrapPos(560.0f * base_scale);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.82f, 0.45f, 1.00f));
        ImGui::TextUnformatted(headline.c_str());
        ImGui::PopStyleColor();
        if (fraction >= 0.0f) {
            // How much of the memory in use: the bar says in one glance what the numbers say.
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                                  fraction > 0.90f ? ImVec4(1.00f, 0.45f, 0.40f, 1.0f)
                                                   : ImVec4(1.00f, 0.72f, 0.30f, 1.0f));
            ImGui::ProgressBar(std::min(fraction, 1.0f), ImVec2(-FLT_MIN, 5.0f * base_scale), "");
            ImGui::PopStyleColor();
        }
        if (!detail.empty()) {
            ImGui::Spacing();
            ImGui::TextUnformatted(detail.c_str());
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::PopStyleColor(2);
}

// Trophy pop-ups (TrophyUnlocked). The names come from the launcher (run.py writes them in the
// game's text language to the file BB_TROPHY_TEXT names: "lang\t<code>", "heading\t<text>" and
// "<id>\t<grade>\t<name>\t<description>" lines); without it the pop-up says "Trophy <id>".
struct TrophyEntry {
    char grade = 'b'; // p, g, s, b
    std::string name, description;
};
struct TrophyTable {
    std::string lang = "en";
    std::string heading = "Trophy earned";
    std::map<int, TrophyEntry> entries;
};
const TrophyTable& TrophyTexts() {
    static const TrophyTable table = [] {
        TrophyTable t;
#ifdef _WIN32
        const wchar_t* env = _wgetenv(L"BB_TROPHY_TEXT");
#else
        const char* env = std::getenv("BB_TROPHY_TEXT");
#endif
        if (!env || !*env) return t;
        std::ifstream file{std::filesystem::path(env)};
        std::string line;
        while (std::getline(file, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::vector<std::string> fields;
            size_t start = 0;
            for (size_t tab; (tab = line.find('\t', start)) != std::string::npos; start = tab + 1)
                fields.push_back(line.substr(start, tab - start));
            fields.push_back(line.substr(start));
            if (fields.size() == 2 && fields[0] == "lang") {
                t.lang = fields[1];
            } else if (fields.size() == 2 && fields[0] == "heading") {
                if (!fields[1].empty()) t.heading = fields[1];
            } else if (fields.size() == 4 && !fields[0].empty() &&
                       fields[0].find_first_not_of("0123456789") == std::string::npos) {
                TrophyEntry& e = t.entries[std::atoi(fields[0].c_str())];
                e.grade = fields[1].empty() ? 'b' : char(std::tolower((unsigned char)fields[1][0]));
                e.name = fields[2];
                e.description = fields[3];
            }
        }
        return t;
    }();
    return table;
}
bool TrophyPopupsOn() {
    static const bool on = [] {
        const char* env = std::getenv("BB_TROPHY_POPUPS");
        return !(env && env[0] == '0');
    }();
    return on;
}

struct TrophyNote {
    int id;
    bool started = false;
    std::chrono::steady_clock::time_point shown{};
};
std::mutex trophy_mutex;
std::deque<TrophyNote> trophy_queue;
std::chrono::steady_clock::time_point overlay_ready{}; // Init: when BB_TROPHY_TEST fires
constexpr float TrophyShowSeconds = 5.0f, TrophyInSeconds = 0.35f, TrophyOutSeconds = 0.5f;
constexpr float TrophyPi = 3.14159265f;

// BB_TROPHY_TEST=5,0 (test runs): those pop-ups BB_TROPHY_TEST_AT seconds (30) after the overlay
// starts, without touching trophies.log. Called with trophy_mutex held.
void TrophyTestHook(std::chrono::steady_clock::time_point now) {
    static bool fired = false;
    static const char* ids = std::getenv("BB_TROPHY_TEST");
    if (fired || !ids || !*ids || overlay_ready == std::chrono::steady_clock::time_point{}) return;
    const char* at_env = std::getenv("BB_TROPHY_TEST_AT");
    const double at = at_env && *at_env ? std::atof(at_env) : 30.0;
    if (now - overlay_ready < std::chrono::duration<double>(at)) return;
    fired = true;
    for (const char* p = ids; *p;) {
        char* end = nullptr;
        const long id = std::strtol(p, &end, 10);
        if (end == p) {
            ++p;
            continue;
        }
        trophy_queue.push_back(TrophyNote{int(id)});
        p = end;
    }
}

bool TrophyActive() {
    std::scoped_lock lock{trophy_mutex};
    const auto now = std::chrono::steady_clock::now();
    TrophyTestHook(now);
    while (!trophy_queue.empty() && trophy_queue.front().started &&
           now - trophy_queue.front().shown >= std::chrono::duration<float>(TrophyShowSeconds))
        trophy_queue.pop_front();
    return !trophy_queue.empty();
}

// The cup in the grade's colour, in the square at `at` with side `side`.
void DrawTrophyCup(ImDrawList* draw, ImVec2 at, float side, ImU32 colour, ImU32 shine) {
    const float s = side, cx = at.x + s * 0.5f;
    const ImVec2 bowl_min(at.x + s * 0.27f, at.y + s * 0.14f);
    const ImVec2 bowl_max(at.x + s * 0.73f, at.y + s * 0.52f);
    draw->AddRectFilled(bowl_min, bowl_max, colour, s * 0.18f, ImDrawFlags_RoundCornersBottom);
    const float thick = std::max(1.5f, s * 0.06f);
    const float handle_y = at.y + s * 0.29f, handle_r = s * 0.10f;
    draw->PathArcTo(ImVec2(bowl_min.x, handle_y), handle_r, TrophyPi * 0.5f, TrophyPi * 1.5f, 12);
    draw->PathStroke(colour, ImDrawFlags_None, thick);
    draw->PathArcTo(ImVec2(bowl_max.x, handle_y), handle_r, -TrophyPi * 0.5f, TrophyPi * 0.5f, 12);
    draw->PathStroke(colour, ImDrawFlags_None, thick);
    draw->AddRectFilled(ImVec2(cx - s * 0.05f, bowl_max.y - 1.0f), ImVec2(cx + s * 0.05f, at.y + s * 0.71f),
                        colour);
    draw->AddRectFilled(ImVec2(cx - s * 0.19f, at.y + s * 0.71f), ImVec2(cx + s * 0.19f, at.y + s * 0.82f),
                        colour, s * 0.03f);
    draw->AddRectFilled(ImVec2(bowl_min.x + s * 0.06f, bowl_min.y + s * 0.05f),
                        ImVec2(bowl_min.x + s * 0.11f, bowl_min.y + s * 0.24f), shine, s * 0.02f);
}

// The trophy's own picture, the one the launcher's trophy page shows: run.py reads the player's
// trophy00.trp and writes <id>.rgba (raw TrophyIconSize x TrophyIconSize RGBA, run.py TROPHY_ICON_SIZE)
// to the folder BB_TROPHY_ICONS names. An ImGui user texture: the backend creates it with the frame's
// draw data. nullptr for a trophy without a picture (the pop-up then draws the cup).
constexpr int TrophyIconSize = 128;
ImTextureData* TrophyIcon(int id) {
    static std::map<int, ImTextureData*> icons;
    if (const auto found = icons.find(id); found != icons.end()) return found->second;
    ImTextureData*& icon = icons[id];
#ifdef _WIN32
    const wchar_t* env = _wgetenv(L"BB_TROPHY_ICONS");
#else
    const char* env = std::getenv("BB_TROPHY_ICONS");
#endif
    if (!env || !*env) return icon;
    std::ifstream file{std::filesystem::path(env) / (std::to_string(id) + ".rgba"), std::ios::binary};
    std::vector<char> pixels(size_t(TrophyIconSize) * TrophyIconSize * 4);
    if (!file.read(pixels.data(), std::streamsize(pixels.size())) ||
        file.peek() != std::char_traits<char>::eof()) {
        return icon;
    }
    icon = IM_NEW(ImTextureData)();
    icon->Create(ImTextureFormat_RGBA32, TrophyIconSize, TrophyIconSize);
    std::memcpy(icon->GetPixels(), pixels.data(), pixels.size());
    icon->UseColors = true;
    ImGui::RegisterUserTexture(icon);
    return icon;
}

// The pop-up's sound: a short two-note chime made here (no sound file of anyone's), once a pop-up shows.
// BB_TROPHY_SOUND=0 leaves it out; silent without the game's audio (BB_AUDIO=none) and while the game
// is muted in the background (bbport.ini mute_unfocused).
extern "C" int bbgpu_audio_muted(void);
void PlayTrophySound() {
    static const bool wanted = [] {
        const char* env = std::getenv("BB_TROPHY_SOUND");
        return !env || env[0] != '0';
    }();
    static SDL_AudioStream* stream = nullptr;
    static bool failed = false;
    static std::vector<float> chime;
    if (!wanted || failed || !SDL_WasInit(SDL_INIT_AUDIO) || bbgpu_audio_muted()) return;
    if (!stream) {
        constexpr int rate = 48000;
        const SDL_AudioSpec spec{SDL_AUDIO_F32, 1, rate};
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (!stream) {
            failed = true;
            std::printf("Overlay: trophy sound unavailable (%s)\n", SDL_GetError());
            return;
        }
        SDL_ResumeAudioStreamDevice(stream);
        std::printf("Overlay: trophy sound ready (%s)\n", SDL_GetCurrentAudioDriver());
        // Two bell-like notes a fifth apart (E6, then B6 0.11 s later): a sine with a quieter octave,
        // 4 ms attack, decaying over about half a second.
        const struct { float start, hz; } notes[] = {{0.0f, 1318.5f}, {0.11f, 1975.5f}};
        chime.assign(size_t(rate * 0.9f), 0.0f);
        for (const auto& note : notes) {
            for (size_t i = size_t(note.start * rate); i < chime.size(); ++i) {
                const float t = float(i) / rate - note.start;
                const float envelope = std::min(t / 0.004f, 1.0f) * std::exp(-t * 7.0f);
                chime[i] += 0.16f * envelope *
                            (std::sin(2.0f * TrophyPi * note.hz * t) +
                             0.25f * std::sin(4.0f * TrophyPi * note.hz * t));
            }
        }
    }
    SDL_ClearAudioStream(stream);
    SDL_PutAudioStreamData(stream, chime.data(), int(chime.size() * sizeof(float)));
}

// The front of the queue, top left: slides in, stays five seconds, fades.
void TrophyPopup() {
    int id;
    float age;
    bool first;
    {
        std::scoped_lock lock{trophy_mutex};
        if (trophy_queue.empty()) return;
        TrophyNote& note = trophy_queue.front();
        const auto now = std::chrono::steady_clock::now();
        first = !note.started;
        if (first) {
            note.started = true;
            note.shown = now;
        }
        id = note.id;
        age = std::chrono::duration<float>(now - note.shown).count();
    }
    const TrophyTable& texts = TrophyTexts();
    const auto found = texts.entries.find(id);
    TrophyEntry entry;
    if (found != texts.entries.end()) {
        entry = found->second;
    } else {
        entry.grade = id == 0 ? 'p' : 'b';
        entry.name = "Trophy " + std::to_string(id);
    }
    ImTextureData* picture = TrophyIcon(id);
    if (first) {
        std::printf("Overlay: trophy %d pop-up (%s)%s\n", id, entry.name.c_str(),
                    picture ? ", its picture" : "");
        PlayTrophySound();
    }

    ImVec4 colour; // platinum, gold, silver, bronze
    switch (entry.grade) {
    case 'p': colour = ImVec4(0.80f, 0.88f, 0.94f, 1.0f); break;
    case 'g': colour = ImVec4(0.90f, 0.75f, 0.31f, 1.0f); break;
    case 's': colour = ImVec4(0.76f, 0.78f, 0.80f, 1.0f); break;
    default: colour = ImVec4(0.80f, 0.51f, 0.27f, 1.0f); break;
    }
    const float in = std::clamp(age / TrophyInSeconds, 0.0f, 1.0f);
    const float out = std::clamp((TrophyShowSeconds - age) / TrophyOutSeconds, 0.0f, 1.0f);
    const float ease = 1.0f - (1.0f - in) * (1.0f - in) * (1.0f - in);
    const float alpha = std::min(in, out);
    // A dark rounded card at the top left, as the PS5 lays it out: the trophy's picture, a cup in the
    // grade's colour before the name and the heading under it. Every pop-up the same size: a long name
    // gets a smaller font, not a wider card (35 letters fit at the full size, the longest name of any
    // language at the smallest).
    const float margin = 24.0f * base_scale, icon = 64.0f * base_scale, gap = 14.0f * base_scale;
    const float width = 536.0f * base_scale, cup_gap = 7.0f * base_scale;
    const float name_full = 1.3f, name_least = 0.95f;
    const ImVec2 padding(14.0f * base_scale, 12.0f * base_scale);
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + margin - (1.0f - ease) * (width + margin),
                                   viewport->WorkPos.y + margin),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22.0f * base_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.11f, 0.11f, 0.12f, 0.96f));
    if (ImGui::Begin("##trophy", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing)) {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImU32 grade = ImGui::GetColorU32(colour);
        const ImU32 shine = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.55f));
        if (picture && picture->Status == ImTextureStatus_OK) {
            draw->AddImageRounded(picture->GetTexRef(), at, ImVec2(at.x + icon, at.y + icon), ImVec2(0.0f, 0.0f),
                                  ImVec2(1.0f, 1.0f), ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f)),
                                  6.0f * base_scale);
        } else {
            draw->AddRectFilled(at, ImVec2(at.x + icon, at.y + icon),
                                ImGui::GetColorU32(ImVec4(0.18f, 0.18f, 0.20f, 1.0f)), 6.0f * base_scale);
            DrawTrophyCup(draw, at, icon, grade, shine);
        }
        ImGui::Dummy(ImVec2(icon, icon));
        ImGui::SameLine(0.0f, gap);
        ImGui::BeginGroup();
        // The middle of the capital letters of the font as it is set now, from the top of its line
        // (the font's 'H'), and their height.
        const auto capitals = [] {
            ImFontBaked* baked = ImGui::GetFontBaked();
            const ImFontGlyph* capital = baked ? baked->FindGlyphNoFallback('H') : nullptr;
            const float unit = baked && baked->Size > 0.0f ? ImGui::GetFontSize() / baked->Size : 1.0f;
            const float line = ImGui::GetTextLineHeight();
            const float top = capital ? capital->Y0 * unit : line * 0.25f;
            const float bottom = capital ? capital->Y1 * unit : line * 0.75f;
            return ImVec2((top + bottom) * 0.5f, bottom - top);
        };
        const float heading_height = ImGui::GetTextLineHeight();
        ImGui::SetWindowFontScale(name_full);
        const float name_height = ImGui::GetTextLineHeight();
        const ImVec2 full = capitals();
        // The two lines in the middle of the picture's height, in the same place on every pop-up.
        const float spacing = ImGui::GetStyle().ItemSpacing.y;
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                             std::max(0.0f, (icon - name_height - spacing - heading_height) * 0.5f));
        const ImVec2 line = ImGui::GetCursorScreenPos();
        // The cup as tall as the full-size capitals and level with them (its drawing fills 0.14-0.82 of
        // its square, centred at 0.48).
        const float cup = full.y / 0.68f;
        DrawTrophyCup(draw, ImVec2(line.x, line.y + full.x - cup * 0.48f), cup, grade, shine);
        const float room = width - padding.x * 2.0f - icon - gap - cup - cup_gap;
        const float full_width = ImGui::CalcTextSize(entry.name.c_str()).x;
        if (full_width > room) {
            // A step under the exact fit: the font's sizes are rounded.
            ImGui::SetWindowFontScale(std::max(name_least, name_full * room / full_width * 0.98f));
        }
        const float name_y = line.y + full.x - capitals().x; // its capitals level with the cup
        // Placed by hand: on the picture's line, SameLine would put it back at the picture's top.
        ImGui::SetCursorScreenPos(ImVec2(line.x + cup + cup_gap, name_y));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.96f, 0.96f, 1.0f));
        ImGui::TextUnformatted(entry.name.c_str());
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(1.0f);
        ImGui::SetCursorScreenPos(ImVec2(line.x, line.y + name_height + spacing));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.66f, 0.66f, 0.69f, 1.0f));
        ImGui::TextUnformatted(texts.heading.c_str());
        ImGui::PopStyleColor();
        ImGui::EndGroup();
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
}

} // namespace

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    gpu_name = std::string(instance.GetModelName());
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "bbport";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.92f;

    static ImVector<ImWchar> picker_glyphs;
    ImFontGlyphRangesBuilder ranges;
    ranges.AddRanges(io.Fonts->GetGlyphRangesDefault());
    ranges.AddRanges(io.Fonts->GetGlyphRangesCyrillic());
    for (const char* text : Fsr41Ui::texts[Fsr41Ui::Language()]) ranges.AddText(text);
    const TrophyTable& trophy_texts = TrophyTexts(); // the pop-ups' glyphs, in the game's language
    ranges.AddText(trophy_texts.heading.c_str());
    for (const auto& [id, entry] : trophy_texts.entries) {
        ranges.AddText(entry.name.c_str());
        ranges.AddText(entry.description.c_str());
    }
    ranges.BuildRanges(&picker_glyphs);
    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(bb_font_ttf),
                                   int(bb_font_ttf_end - bb_font_ttf), 18.0f, &font_config, picker_glyphs.Data);

#ifdef _WIN32
    if (const char* windows=std::getenv("WINDIR")) {
        const std::string language=Fsr41Ui::languages[Fsr41Ui::Language()];
        const auto cjk=[](const std::string& code){ return code=="zh" || code=="ja" || code=="ko"; };
        const char* candidates[] = {"msyh.ttc","YuGothM.ttc","msgothic.ttc","malgun.ttf","msjh.ttc"};
        if (cjk(language) || cjk(trophy_texts.lang)) for(const char* file:candidates) {
            const auto path=std::filesystem::path(windows)/"Fonts"/file;
            if(!std::filesystem::is_regular_file(path)) continue;
            ImFontConfig merge; merge.MergeMode=true;
            io.Fonts->AddFontFromFileTTF(path.string().c_str(),18.f,&merge,picker_glyphs.Data);
        }
    }
#endif
    // bbport: DejaVu Sans has no Hangul, kana or Han characters, so the game's text dialog
    // drew Korean as "?". Windows' own fonts are merged behind it (Korean first, then Japanese
    // and Chinese); glyphs load as they are drawn (dynamic fonts), the first font that has one
    // wins, and a missing file is skipped. In Chinese, Japanese and Korean the port has merged them
    // above: not twice.
    const std::string shown_language = Fsr41Ui::languages[Fsr41Ui::Language()];
    if (const char* windir = std::getenv("WINDIR");
        windir && shown_language != "zh" && shown_language != "ja" && shown_language != "ko") {
        static const char* const cjk_fonts[][2] = {
            {"malgun.ttf", "gulim.ttc"},  // Korean: Malgun Gothic, else Gulim
            {"YuGothM.ttc", "msgothic.ttc"},  // Japanese
            {"msyh.ttc", "simsun.ttc"},  // Chinese
        };
        for (const auto& choices : cjk_fonts) {
            for (const char* file : choices) {
                const std::string path = std::string(windir) + "\\Fonts\\" + file;
                if (FILE* probe = std::fopen(path.c_str(), "rb")) {
                    std::fclose(probe);
                    ImFontConfig merge;
                    merge.MergeMode = true;
                    if (io.Fonts->AddFontFromFileTTF(path.c_str(), 18.0f, &merge)) {
                        std::printf("Overlay: font %s merged (Korean, Japanese, Chinese text)\n", file);
                        break;
                    }
                }
            }
        }
    }
    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    info.DescriptorPoolSize = 16;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    initialized = true;
    {
        std::scoped_lock trophy_lock{trophy_mutex};
        overlay_ready = std::chrono::steady_clock::now();
    }
    std::printf("Overlay: menu ready (%s)\n", MenuOpeners().c_str());
}

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        want = initialized && menu_open && ImGui::GetIO().WantTextInput;
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        io.AddFocusEvent(event.type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) BbSettings::Get().post.compare = false;
        return false;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        const bool menu_key = MenuKey() != SDLK_UNKNOWN && event.key.key == MenuKey();
        if (down && !event.key.repeat && (menu_key || (is_open && event.key.key == SDLK_ESCAPE))) {
            SetOpen(menu_key ? !is_open : false);
            return true;
        }
        if (down && !event.key.repeat && event.key.key == SDLK_F10 && !text_entry_active) {
            TogglePathTracing();
            return true;
        }
        if (!is_open) {
            return false;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        if (button == SDL_GAMEPAD_BUTTON_LEFT_STICK) {
            l3_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            r3_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_BACK) {
            back_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_START) {
            start_down = down;
        }
        const MenuPad pad = MenuPadCombo();
        if (down && ((pad == MenuPad::L3R3 && l3_down && r3_down) ||
                     (pad == MenuPad::BackStart && back_down && start_down))) {
            SetOpen(!is_open);
            return true;
        }
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters (Ctrl+click on a slider, a text field): key events alone erase but
        // do not type. SDL sends them while text input is on (UpdateTextInput).
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open) {
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        // BB_INPUT_TRACE=1: logs menu clicks.
        static const bool trace = [] {
            const char* value = std::getenv("BB_INPUT_TRACE");
            return value && value[0] == '1';
        }();
        if (trace) {
            std::printf("Input: mouse %u button %d %s at %.0f,%.0f, %u clicks, t %llu ns\n",
                        unsigned(event.button.which), int(event.button.button),
                        event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? "down" : "up",
                        event.button.x, event.button.y, unsigned(event.button.clicks),
                        (unsigned long long)event.button.timestamp);
        }
        if (button >= 0) {
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

// Any of the counter's readouts asked for (the graph lives in the same window).
bool ReadoutsOn() {
    const auto& s = BbSettings::Get();
    return s.show_fps || s.show_frame_times || s.show_latency || s.show_vram || s.show_gpu ||
           s.show_cpu || s.show_ram || s.show_fps_graph;
}

bool Visible() {
    // First and every frame: it also retires a pop-up whose time is up (and starts BB_TROPHY_TEST),
    // which an FPS counter that is on must not skip.
    const bool trophy = TrophyActive();
    return initialized &&
           (trophy || menu_open || text_entry_active || WarningActive() || ReadoutsOn() ||
#ifndef BB_PT_PUBLIC
            BbSettings::Get().rt_lamp_markers ||
#endif
            NoticeShown());
}

bool CapturesInput() {
    return menu_open || text_entry_active;
}

void SetTextEntry(bool active, const std::string& prompt, const std::string& text) {
    std::scoped_lock lock{imgui_mutex};
    text_entry_active = active;
    text_entry_prompt = prompt;
    text_entry_text = text;
    if (!active) {
        text_entry_drawn = false;
    }
}

bool TextEntryArea(TextArea& area) {
    std::scoped_lock lock{imgui_mutex};
    if (!text_entry_active || !text_entry_drawn) {
        return false;
    }
    area = text_entry_area;
    return true;
}

void Warn(const std::string& headline, const std::string& detail, float used_fraction) {
    std::scoped_lock lock{warn_mutex};
    warn_headline = headline;
    warn_detail = detail;
    warn_fraction = used_fraction;
    warn_until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
}

void TrophyUnlocked(int id) {
    if (id < 0 || !TrophyPopupsOn()) return;
    std::scoped_lock lock{trophy_mutex};
    trophy_queue.push_back(TrophyNote{id});
}

void SetVramUsage(u64 used_bytes, u64 limit_bytes, u64 pressure_bytes, u64 critical_bytes,
                  u64 card_free_bytes) {
    vram_used.store(used_bytes, std::memory_order_relaxed);
    vram_limit.store(limit_bytes, std::memory_order_relaxed);
    vram_pressure.store(pressure_bytes, std::memory_order_relaxed);
    vram_critical.store(critical_bytes, std::memory_order_relaxed);
    vram_card_free.store(card_free_bytes, std::memory_order_relaxed);
}

// Called for every presented image: the interval for the FPS readout and BB_FPS_LOG.
void NotePresent() {
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    last_present_ms = ms;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
        frame_history[frame_history_next] = ms;
        frame_history_next = (frame_history_next + 1) % FrameHistorySize;
        frame_history_count = std::min(frame_history_count + 1, FrameHistorySize);
    }
    // CPU and RAM at 4 Hz (syscalls, and neither changes between two frames); the GPU reading
    // has its own thread, started the first time the readout is asked for.
    static auto last_sample = now;
    if (now - last_sample >= std::chrono::milliseconds(250)) {
        last_sample = now;
        SampleCpu();
        Load().ram.store(BbProcessMemory::Get().working_set, std::memory_order_relaxed);
        Load().ram_free.store(AvailableMemory(), std::memory_order_relaxed);
        if (BbSettings::Get().show_gpu) {
            StartGpuSampler();
        }
    }
    // BB_FPS_LOG=1: presents per second and the slowest frame, every 5 seconds (test runs).
    static const bool fps_log = [] {
        const char* env = std::getenv("BB_FPS_LOG");
        return env && env[0] == '1';
    }();
    if (fps_log) {
        static auto window_start = now;
        static int frames = 0;
        static float worst = 0.0f;
        ++frames;
        worst = std::max(worst, ms < 1000.0f ? ms : 0.0f);
        const float elapsed = std::chrono::duration<float>(now - window_start).count();
        if (elapsed >= 5.0f) {
            std::printf("Frame rate: %.1f FPS, slowest frame %.1f ms\n", frames / elapsed, worst);
            window_start = now;
            frames = 0;
            worst = 0.0f;
        }
    }
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent,
            vk::Extent2D frame) {
    const float ms = last_present_ms;
    // What is actually presented: follows a window resize, unlike the configured output.
    output_width = extent.width;
    output_height = extent.height;
    // The frame fitted into the window, as the presenter blits it.
    picture_size = ImVec2(float(extent.width), float(extent.height));
    if (frame.width > 0 && frame.height > 0) {
        const float aspect = float(frame.width) / float(frame.height);
        if (aspect > picture_size.x / picture_size.y) {
            picture_size.y = std::floor(picture_size.x / aspect);
        } else {
            picture_size.x = std::floor(picture_size.y * aspect);
        }
    }
    picture_from = ImVec2(std::floor((float(extent.width) - picture_size.x) * 0.5f),
                          std::floor((float(extent.height) - picture_size.y) * 0.5f));
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (menu_open) {
        Menu();
#ifndef BB_PT_PUBLIC
        // The probe follows the cursor while it is outside the menu window; a right-click there
        // pins it (probe_locked).
        const ImGuiIO& io = ImGui::GetIO();
        // Keep the probed sprite list's rows while the cursor is over the menu.
        BbSettings::Get().rt_sprite_probe_hold = io.WantCaptureMouse;
        if (!io.WantCaptureMouse && picture_size.x > 0.0f && picture_size.y > 0.0f &&
            ImGui::IsMousePosValid()) {
            const bool pick = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
            if (pick) {
                probe_locked = true;
                // BB_CAPTURE_TRIGGER: the click records the frame too (FrameCapture).
                if (const char* trigger = std::getenv("BB_CAPTURE_TRIGGER")) {
                    if (FILE* file = std::fopen(trigger, "w")) {
                        std::fclose(file);
                    }
                }
                // With Show lamps on, a right-click on a placed light's marker picks that light
                // wherever it shines; a light moved by its offset sliders floats off every
                // mesh, so the clicked point cannot find it. The nearest marker within reach
                // wins. A right-click on a game lamp's marker selects it for the Game lamps
                // sliders (rt_lamp_pick); a placed light's marker takes precedence.
                int picked_light = -1, picked_lamp = -1;
                float best = 14.0f * base_scale, best_lamp = best;
                auto& shared = BbLampMarkers::Get();
                std::scoped_lock lock{shared.mutex};
                for (const auto& m : shared.markers) {
                    const ImVec2 at = PictureAt(m.u, m.v);
                    const float d = std::hypot(at.x - io.MousePos.x, at.y - io.MousePos.y);
                    if (m.user_placed && m.placed_id >= 0 && d < best) {
                        best = d;
                        picked_light = m.placed_id;
                    } else if (m.game && d < best_lamp) {
                        best_lamp = d;
                        picked_lamp = int(m.id);
                    }
                }
                BbSettings::Get().rt_pin_pick = picked_light;
                BbSettings::Get().rt_lamp_pick = picked_light >= 0 ? -1 : picked_lamp;
                ++BbSettings::Get().rt_lamp_pick_serial;
            }
            if (pick || !probe_locked) {
                const ImVec2 uv = PictureUv(io.MousePos);
                BbSettings::Get().probe_u = uv.x;
                BbSettings::Get().probe_v = uv.y;
            }
            // Marking the sun: while the left button is held, the mark follows the pointer
            // live. ImGui keeps a drag begun in the scene out of the menu's windows.
            if (sun_marking && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                auto& s = BbSettings::Get();
                const ImVec2 uv = PictureUv(io.MousePos);
                s.rt_sun_pick_u = uv.x;
                s.rt_sun_pick_v = uv.y;
                s.rt_sun_action = 1;
            }
        }
    } else if (sun_marking) {
        // The menu closed while marking: restores the saved mark.
        BbSettings::Get().rt_sun_action = 7;
        sun_marking = false;
#endif
    }
    if (ReadoutsOn() && !menu_open) {
        FpsCounter();
    }
#ifndef BB_PT_PUBLIC
    if (BbSettings::Get().rt_lamp_markers) {
        LampMarkers();
    }
    if (menu_open && BbSettings::Get().rt_pick_tint) {
        PickedMeshTint();
        PickedMeshOutline();
    }
#endif
    if (text_entry_active) {
        TextEntryBox();
    }
    if (NoticeShown()) {
        Notice();
    }
    if (WarningActive()) {
        WarningBanner();
    }
    TrophyPopup();
#ifndef BB_PT_PUBLIC
    FogEdit::Finish();
#endif
    SaveChanges();
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace BbOverlay
