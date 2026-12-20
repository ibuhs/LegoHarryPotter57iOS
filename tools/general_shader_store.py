#!/usr/bin/env python3
"""Reduces a recorded shader store to what a first launch must build.

usage: general_shader_store.py STORE_DIR OUT_DIR XXHASH_DIR [LIGHT_MIXES]

The renderer records a pipeline again for each combination of "finite multiply" facts its draws had
proven, often two or three times the same shader pair and constants. It never has to wait for those:
with the pair's general variant built, it draws with that and builds the exact one behind the draws
(metal-driver/patches/pipeline-cache.patch). This writes one record per group, with the facts and the
finite_multiply_one_sided flag cleared, which makes the renderer build the general variant in its
place. XXHASH_DIR is the folder of xxhash.h in a XeniOS checkout (third_party/xxhash).

LIGHT_MIXES adds this game's commonest mixes of lights to every material. Pixel boolean constants 128
to 143 say which lights reach a surface and of what kind, so the mix depends on where a character
stands, not on the material, and no amount of visiting places records them all. Six mixes closed
about half of the gaps that two sessions on the phone had left."""
import collections
import ctypes
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HEADER, RECORD = 12, 972
FINITE = slice(8 + 80, 8 + 96)  # vertex_finite_multiply_state, pixel_finite_multiply_state
FLAGS = 8 + 960
ONE_SIDED = 0x8000
PIXEL_SHADER, LIGHTS = slice(16, 24), slice(176, 178)  # of the description, without the hash


def make_hash(folder):
    with tempfile.TemporaryDirectory() as build:
        source, library = os.path.join(build, "xxh.c"), os.path.join(build, "xxh.dylib")
        Path(source).write_text('#define XXH_INLINE_ALL\n#include "xxhash.h"\n'
                                "unsigned long long h(const void* p, unsigned long n) { return XXH3_64bits(p, n); }\n")
        subprocess.run(["cc", "-O2", "-shared", "-I", folder, "-o", library, source], check=True)
        function = ctypes.CDLL(library).h
    function.restype, function.argtypes = ctypes.c_ulonglong, [ctypes.c_char_p, ctypes.c_ulong]
    return lambda data: function(bytes(data), len(data))


def add_light_mixes(general, count, digest):
    number = lambda body: int.from_bytes(body[LIGHTS], "little")
    common, used = collections.Counter(), collections.defaultdict(int)
    for body in general:
        common[number(body)] += 1
        used[body[PIXEL_SHADER]] |= number(body)
    for body in list(general):
        for mix, _ in common.most_common(count):
            wanted = bytearray(body)
            wanted[LIGHTS] = (mix & used[body[PIXEL_SHADER]]).to_bytes(2, "little")
            wanted = bytes(wanted)
            if wanted not in general:
                general[wanted] = struct.pack("<Q", digest(wanted)) + wanted


def main():
    if len(sys.argv) not in (4, 5):
        sys.exit(__doc__)
    store, out, digest = Path(sys.argv[1]), Path(sys.argv[2]), make_hash(sys.argv[3])
    mixes = int(sys.argv[4]) if len(sys.argv) == 5 else 0
    out.mkdir(parents=True, exist_ok=True)
    for path in sorted(store.glob("*.metal.xpso")):
        data = path.read_bytes()
        records = [data[o:o + RECORD] for o in range(HEADER, len(data) - RECORD + 1, RECORD)]
        for record in records:
            if struct.unpack_from("<Q", record)[0] != digest(record[8:]):
                sys.exit(f"{path.name}: a record's hash does not match; another layout?")
        general = {}
        for record in records:
            body = bytearray(record)
            body[FINITE] = bytes(16)
            struct.pack_into("<I", body, FLAGS, struct.unpack_from("<I", body, FLAGS)[0] & ~ONE_SIDED)
            body = bytes(body[8:])
            general.setdefault(body, struct.pack("<Q", digest(body)) + body)
        recorded = len(general)
        if mixes:
            add_light_mixes(general, mixes, digest)
        (out / path.name).write_bytes(data[:HEADER] + b"".join(general.values()))
        print(f"{path.name}: {len(records)} pipelines, {recorded} general ones, "
              f"{len(general) - recorded} more light mixes")
    for path in store.glob("*.xsh"):
        shutil.copy(path, out)


if __name__ == "__main__":
    main()
