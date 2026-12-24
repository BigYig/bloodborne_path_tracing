// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace BbProcessMemory {

struct Usage {
    std::uint64_t private_bytes; ///< committed memory of the process (Linux: its virtual size)
    std::uint64_t working_set;   ///< in RAM now
};

Usage Get();

/// Logs what grew whenever the process's committed memory has grown by 1.5 GiB since
/// the last report: the totals by kind (private, mapped, image) and the allocations
/// that grew most. Call it often; it checks every 5 seconds. Windows only.
void Watch();

} // namespace BbProcessMemory
