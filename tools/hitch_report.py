#!/usr/bin/env python3
"""Sums up a run's late frames (BB_SAMPLE, out/hitch-<frame>.txt; gpu/shim/bbport_sampler.cpp).

usage: python tools/hitch_report.py out/rt-run.log out/hitch-dir [--exe out/bb-probe.exe]

Groups the log's `RT hitch` frames (while geometry streams in / at the 600-frame reports / the
rest) and prints, per group, where the GPU thread spent the late frames' time: functions on the
stack (inclusive) and executing (self), in ms. Needs llvm-symbolizer (MSYS2 clang64) on PATH.
"""
import argparse
import collections
import glob
import os
import re

import sample_report


def short(name):
    return re.sub(r"\(.*", "", name).replace("Vulkan::", "")[:70]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    parser.add_argument("folder")
    parser.add_argument("--exe", default="out/bb-probe.exe")
    parser.add_argument("--top", type=int, default=40)
    args = parser.parse_args()

    hitches = {}
    with open(args.log, errors="replace") as file:
        for line in file:
            match = re.match(r"RT hitch: frame (\d+) .*?started (\d+) ms.*?typical (\d+) ms\)(.*)",
                             line)
            if match:
                rest = match[4]
                built = sum(int(n) for n in re.findall(r"BLAS (\d+) tris", rest))
                hitches[int(match[1])] = (int(match[2]), int(match[3]),
                                          built > 0 or "merged" in rest)

    exe_name = os.path.basename(args.exe).lower()
    dumps = {}
    offsets = set()
    for path in glob.glob(os.path.join(args.folder, "hitch-*.txt")):
        frame = int(re.search(r"hitch-(\d+)\.txt$", path)[1])
        threads = {}
        with open(path) as file:
            for line in file:
                parts = line.split()
                if parts[0] == "thread":
                    rows = threads.setdefault(parts[1], [int(parts[3]), []])[1]
                    continue
                module, offset = parts[2].split("+0x")
                rows.append((parts[0], int(parts[1]), module, int(offset, 16)))
                if module.lower() == exe_name:
                    offsets.add(int(offset, 16))
        dumps[frame] = threads
    names = sample_report.symbolize(args.exe, sorted(offsets)) if offsets else {}

    groups = collections.defaultdict(list)
    for frame in dumps:
        if frame in hitches:
            streaming = hitches[frame][2]
            periodic = frame % 600 in range(88, 97)
            groups["streaming" if streaming else "periodic" if periodic else "other"].append(frame)

    for group, frames in sorted(groups.items()):
        total = sum(hitches[f][0] for f in frames)
        over = sum(hitches[f][0] - hitches[f][1] for f in frames)
        print(f"== {group}: {len(frames)} late frames, {total} ms, {over} ms over the typical")
        inclusive = collections.Counter()
        own = collections.Counter()
        for frame in frames:
            samples, rows = dumps[frame].get("GPU", (0, []))
            if not samples:
                continue
            weight = hitches[frame][0] / samples
            per_frame = collections.Counter()
            for kind, count, module, offset in rows:
                name = (short(names.get(offset, "?")) if module.lower() == exe_name
                        else f"[{module}]")
                if kind == "total":
                    per_frame[name] += count
                else:
                    own[name] += count * weight
            for name, count in per_frame.items():
                inclusive[name] += min(count, samples) * weight
        for title, counts in (("on the stack", inclusive), ("executing", own)):
            print(f"-- GPU thread, {title}:")
            for name, ms in counts.most_common(args.top):
                print(f"  {ms:8.0f} ms {100 * ms / max(total, 1):5.1f}%  {name}")
        print()


if __name__ == "__main__":
    main()
