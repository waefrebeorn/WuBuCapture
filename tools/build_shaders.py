#!/usr/bin/env python3
"""Compile every shader in tools/shader/ to SPIR-V and embed it as a C header.

WuBuMM's build script warns that a stale embedded *_shader.h builds fine and
silently ships the old kernel; this script rewrites the headers on EVERY build,
so that failure mode cannot happen here.
"""
import glob
import os
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "tools", "shader")
OUT = os.path.join(ROOT, "src", "gen")
os.makedirs(OUT, exist_ok=True)

GLSLC = None
for cand in (os.path.join(os.environ.get("VULKAN_SDK", ""), "Bin", "glslc.exe"),
             "/c/VulkanSDK/1.4.357.0/Bin/glslc.exe",
             "glslc"):
    if cand and (os.path.exists(cand) or cand == "glslc"):
        GLSLC = cand
        break
if not GLSLC:
    sys.exit("glslc not found")

STAGE = {".comp": "comp", ".vert": "vert", ".frag": "frag"}
# blit.vert and blit.frag must not both emit "blit_spv" -- the second would
# silently overwrite the first and the build would link a fragment shader as a
# vertex stage. Suffix the symbol by stage whenever the stem is shared.
SUFFIX = {".vert": "_vert", ".frag": "_frag", ".comp": ""}

for path in sorted(glob.glob(os.path.join(SRC, "*.*"))):
    base, ext = os.path.splitext(os.path.basename(path))
    if ext not in STAGE:
        continue
    sym = base + SUFFIX[ext]
    spv = os.path.join(OUT, sym + ".spv")
    cmd = [GLSLC, "-O", "-fshader-stage=" + STAGE[ext], path, "-o", spv]
    subprocess.run(cmd, check=True)
    data = open(spv, "rb").read()
    if len(data) % 4:
        sys.exit(f"{sym}: SPIR-V not word aligned")
    words = struct.unpack("<%dI" % (len(data) // 4), data)
    lines = []
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join("0x%08xu" % w for w in words[i:i + 8]) + ",")
    header = os.path.join(OUT, sym + "_spv.h")
    with open(header, "w") as f:
        f.write(f"/* generated from tools/shader/{os.path.basename(path)} -- do not edit */\n")
        f.write("#pragma once\n#include <stdint.h>\n")
        f.write(f"static const uint32_t {sym}_spv[] = {{\n")
        f.write("\n".join(lines))
        f.write("\n};\n")
    print(f"{sym:14s} {len(data):6d} bytes -> src/gen/{sym}_spv.h")
