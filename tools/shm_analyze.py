#!/usr/bin/env python3
"""Parses ps5-shm-dump output (firmware 12.40): walks the shm_scap rings, writes the video
access units and a decodable HEVC stream, and summarises the audio rings.

usage: python3 -I tools/shm_analyze.py DUMP_DIR OUT_DIR
The dump holds game picture and sound: keep it and the output private."""
import collections
import glob
import os
import re
import struct
import sys

# ring file: {u32 size, u32 write, u32 reserve_end, u32 wraps}, then size-16 bytes of data
# record:    {u32 meta_size, u32 data_max, u32 data_size, u32 0}, meta, data, padded to 4
KINDS = {(0x480, 0x54600): "video", (0x10, 0xC000): "audio 49152", (0x18, 0x800): "audio? 2048"}


def at(ring, offset, count):
    """count bytes from a file offset, wrapping inside the data area."""
    span = len(ring) - 16
    start = (offset - 16) % span
    part = ring[16 + start:16 + start + count]
    return part if len(part) == count else part + ring[16:16 + count - len(part)]


def longest_chain(ring, meta, cap):
    span = len(ring) - 16
    follow = {}
    for m in re.finditer(re.escape(struct.pack("<II", meta, cap)), ring):
        p = m.start()
        size = struct.unpack("<I", at(ring, p + 8, 4))[0]
        if p >= 16 and size <= cap:
            follow[p] = (16 + (p - 16 + ((16 + meta + size + 3) & ~3)) % span, size)
    best = []
    targets = {n for n, _ in follow.values()}
    for first in [p for p in follow if p not in targets] or list(follow)[:1]:
        chain, p, seen = [], first, set()
        while p in follow and p not in seen:
            seen.add(p)
            nxt, size = follow[p]
            chain.append((at(ring, p + 16, meta), at(ring, p + 16 + meta, size)))
            p = nxt
        if len(chain) > len(best):
            best = chain
    return best


def hevc_nals(data):
    for m in re.finditer(re.escape(b"\0\0\1"), data):
        p = m.start() + 3
        if p + 1 < len(data) and not data[p] & 0x81 and data[p + 1] == 1:
            yield m.start(), data[p] >> 1 & 63


def main(src, out):
    os.makedirs(out, exist_ok=True)
    video = []
    for path in sorted(glob.glob(os.path.join(src, "shm_avc_scap_*.bin"))):
        if re.search(r"_(t1|t2)\.bin$", path):
            continue
        ring = open(path, "rb").read()
        size, write, reserve, wraps = struct.unpack_from("<4I", ring)
        name = os.path.basename(path)
        for (meta, cap), kind in KINDS.items():
            chain = longest_chain(ring, meta, cap)
            if len(chain) < 4:
                continue
            chain = [(m, d) for m, d in chain if d]
            sizes = [len(d) for _, d in chain]
            print(f"{name}\n  {kind}: size {size:#x} write {write:#x} reserve_end {reserve:#x} wraps {wraps}; "
                  f"{len(chain)} records, data {min(sizes)}..{max(sizes)} bytes")
            if kind == "video":
                chain = [(m, d) for m, d in chain if d.startswith(b"\0\0\0\1")]
                pts = [struct.unpack_from("<Q", m, 0x18)[0] for m, _ in chain]
                times = [struct.unpack_from("<Q", m, 0x38)[0] + struct.unpack_from("<Q", m, 0x40)[0] / 1e9
                         for m, _ in chain]
                seconds = times[-1] - times[0]
                width, height = struct.unpack_from("<I", chain[0][0], 0x4C)[0], struct.unpack_from("<I", chain[0][0], 0x50)[0]
                print(f"  {width}x{height}, {(len(chain) - 1) / seconds:.2f} fps over {seconds:.2f} s, "
                      f"{sum(len(d) for _, d in chain) * 8 / seconds / 1000:.0f} kbit/s")
                print("  pts steps", collections.Counter(b - a for a, b in zip(pts, pts[1:])).most_common(3))
                print("  NAL types", dict(collections.Counter(t for _, d in chain for _, t in hevc_nals(d))))
                video.append((name, [d for _, d in chain]))
            else:
                field = 8 if meta == 0x10 else 0
                stamps = [struct.unpack_from("<Q", m, field)[0] for m, _ in chain]
                if meta == 0x10:
                    print("  pts steps", collections.Counter(b - a for a, b in zip(stamps, stamps[1:])).most_common(3))
                print("  records holding sound (any non-zero byte):", sum(any(d) for _, d in chain))
    # The one large buffer that starts with parameter sets holds the same stream from its key frame.
    for path in sorted(glob.glob(os.path.join(src, "shm_avc_map_*.bin"))):
        if re.search(r"_(t1|t2)\.bin$", path):
            continue
        data = open(path, "rb").read()
        nals = list(hevc_nals(data))
        kinds = collections.Counter(t for _, t in nals)
        if not (kinds[32] and (kinds[19] or kinds[20]) and kinds[1] > 100):
            continue
        start = next(p for p, t in nals if t == 32)
        start -= 1 if start and data[start - 1] == 0 else 0
        stream = os.path.join(out, "capture.h265")
        open(stream, "wb").write(data[start:])
        print(f"{os.path.basename(path)}\n  stream from {start:#x}: NAL types {dict(kinds)} -> {stream}")
        for name, units in video:
            print(f"  access units of {name} found whole in it: {sum(u in data for u in units)}/{len(units)}")
        slices = [data[p + 5] for p, t in nals if t == 1]
        print("  slice header top bits of trailing pictures (0xd0 = P slice):",
              dict(collections.Counter(hex(b & 0xF8) for b in slices)))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
