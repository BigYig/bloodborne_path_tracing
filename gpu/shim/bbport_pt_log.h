// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdlib>
#include <cstring>

namespace BbPtLog {

// Developer sessions keep the full renderer log. The launcher opts a player into one
// detailed session. Profiling and GPU captures have separate switches in both builds.
#ifdef BB_PT_PUBLIC
inline constexpr const char* Build = "public";
inline bool Detailed() {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_PT_DIAGNOSTICS");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}
#else
inline constexpr const char* Build = "developer";
inline constexpr bool Detailed() { return true; }
#endif

// Called once per completed frame, while the denoiser result still belongs to that frame.
void ReportFrame(unsigned area);

} // namespace BbPtLog
