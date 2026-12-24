// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_SAMPLE, a sampling profiler for a few threads (Windows). A helper thread suspends
// each of them every millisecond, records its instruction pointer and callers (RtlVirtualUnwind)
// and resumes it. For every late frame (NoteHitch) it writes what each thread did during that
// frame to out/hitch-<frame>.txt. BB_SAMPLE=1 also writes the GPU thread's counts every 10 s
// to out/sample-N.txt; BB_SAMPLE=2 writes the late frames only. Addresses are
// `bb-probe.exe+0x...` offsets; symbolize them with tools/sample_report.py.

#pragma once

namespace BbSampler {

/// Samples the calling thread from now on, when BB_SAMPLE is set. Later calls do nothing.
void StartForCurrentThread(const char* name);

/// The frame that just ended took `ms`: its samples go to out/hitch-<frame>.txt.
void NoteHitch(unsigned long long frame, double ms);

} // namespace BbSampler
