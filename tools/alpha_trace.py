"""Identify the textures and interpolants used in pixel shader discards.

python tools/alpha_trace.py user/shader/dumps/fs_0x<hash>.irprogram.txt [...]

Follows the operands of every Discard/DiscardCond back through the IR dump and prints the image
samples it depends on (binding, component used), the interpolated attributes their coordinates
come from, and the constant-buffer floats in the condition (thresholds).
"""
import re
import sys

DEF = re.compile(r"^\[[0-9a-f]+\]\s+%(\d+)\s+=\s+(\w+)\s*(.*)$")
STMT = re.compile(r"^\[[0-9a-f]+\]\s+(\w+)\s*(.*)$")
REF = re.compile(r"%(\d+)")


def parse(path):
    defs = {}
    discards = []
    for line in open(path, encoding="utf-8", errors="replace"):
        line = line.rstrip()
        m = DEF.match(line)
        if m:
            defs[int(m.group(1))] = (m.group(2), m.group(3))
            continue
        m = STMT.match(line)
        if m and m.group(1).startswith("Discard"):
            discards.append(m.group(2))
    return defs, discards


def slice_of(defs, roots, stop_at_samples=False):
    seen, todo = set(), list(roots)
    while todo:
        n = todo.pop()
        if n in seen or n not in defs:
            continue
        seen.add(n)
        op, args = defs[n]
        if stop_at_samples and op.startswith("ImageSample"):
            continue
        todo.extend(int(r) for r in REF.findall(args.split("(uses")[0]))
    return seen


def describe(path):
    defs, discards = parse(path)
    print(f"== {path}: {len(discards)} discard(s)")
    for cond in discards:
        roots = [int(r) for r in REF.findall(cond)]
        # The condition up to (not into) the samples: which samples, which components.
        near = slice_of(defs, roots, stop_at_samples=True)
        samples = sorted(n for n in near if defs[n][0].startswith("ImageSample"))
        extracts = sorted(n for n in near if defs[n][0].startswith("CompositeExtract")
                          and any(f"%{s}" in defs[n][1].split(",")[0] for s in samples))
        consts = sorted({defs[n][1].split("(uses")[0].strip() for n in near
                         if defs[n][0] == "ReadConstBuffer"})
        print(f"  condition {cond.strip()}: {len(near)} ops")
        for e in extracts:
            print(f"    uses %{e} = {defs[e][0]} {defs[e][1].split('(uses')[0].strip()}")
        for s in samples:
            op, args = defs[s]
            coord = int(REF.findall(args)[0])
            attrs = sorted({defs[n][1].split("(uses")[0].strip() for n in slice_of(defs, [coord])
                            if defs[n][0] == "GetAttribute"})
            print(f"    %{s} = {op} {args.split(',')[0]}  coord from: {attrs}")
        print(f"    constants: {consts}")


for p in sys.argv[1:]:
    describe(p)
