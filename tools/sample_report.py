#!/usr/bin/env python3
"""Symbolizes a BB_SAMPLE=1 dump (out/sample-N.txt, gpu/shim/bbport_sampler.cpp).

usage: python tools/sample_report.py out/sample-3.txt [--exe out/bb-probe.exe] [--top 40]

Prints the functions with the most samples: `self` (the thread was executing it) and `total`
(it was on the stack). Needs llvm-symbolizer (MSYS2 clang64) on PATH.
"""
import argparse
import collections
import re
import subprocess


def image_base(exe):
    out = subprocess.run(["llvm-objdump", "-p", exe], capture_output=True, text=True).stdout
    match = re.search(r"ImageBase\s+([0-9a-fA-F]+)", out)
    return int(match.group(1), 16) if match else 0x140000000


def symbolize(exe, offsets):
    base = image_base(exe)
    query = "".join(f"0x{base + offset:x}\n" for offset in offsets)
    out = subprocess.run(
        ["llvm-symbolizer", f"--obj={exe}", "--no-inlines", "--functions=linkage", "-C"],
        input=query, capture_output=True, text=True).stdout
    names = [block.split("\n")[0] for block in out.strip().split("\n\n")]
    return dict(zip(offsets, names))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dump")
    parser.add_argument("--exe", default="out/bb-probe.exe")
    parser.add_argument("--top", type=int, default=40)
    args = parser.parse_args()

    # A dump holds one section per sampled thread.
    sections = []
    with open(args.dump) as file:
        for line in file:
            parts = line.split()
            if parts[0] == "thread":
                sections.append((parts[1], int(parts[3]), []))
                continue
            kind, count, where = parts
            module, offset = where.split("+0x")
            sections[-1][2].append((kind, int(count), module, int(offset, 16)))

    exe_name = args.exe.replace("\\", "/").split("/")[-1].lower()
    offsets = sorted({offset for _, _, rows in sections for _, _, module, offset in rows
                      if module.lower() == exe_name})
    names = symbolize(args.exe, offsets) if offsets else {}

    for thread, samples, rows in sections:
        for kind in ("self", "total"):
            by_function = collections.Counter()
            for row_kind, count, module, offset in rows:
                if row_kind != kind:
                    continue
                name = names.get(offset, "?") if module.lower() == exe_name else f"[{module}]"
                by_function[name] += count
            print(f"== {thread} thread, {kind}: {samples} samples")
            for name, count in by_function.most_common(args.top):
                print(f"{100.0 * count / max(samples, 1):6.2f}%  {name[:180]}")
            print()


if __name__ == "__main__":
    main()
