#!/usr/bin/env python3
import json, subprocess
from pathlib import Path

DST = Path("/Users/mac/cmi/ios27/drivers/cmi-a650-kmd")
SRC = DST / "src"
OUT = DST / "obj_turnip"
OUT.mkdir(parents=True, exist_ok=True)

record = json.loads(Path("/Users/mac/cmi/ios27/obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))
args = record["arguments"]
base_cmd, i = [], 0
while i < len(args):
    v = args[i]
    if v == record["file"] or v == "-o":
        if v == "-o":
            i += 1
    elif v == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
        i += 1
    elif v in ("-flto=thin", "-flto", "-flto=full"):
        pass
    elif not v.startswith("-W") and v not in ("-MD", "-MP"):
        base_cmd.append(v)
    i += 1
    if v in ("-MF", "-MJ"):
        i += 1

incs = [
    "-I", str(SRC / "TurnipCore"),
    "-I", str(SRC / "PolarisA630Probe"),
    "-I", str(SRC / "PolarisA630Probe/compat_inc"),
    "-I", str(SRC / "Adreno740"),
    "-I", str(SRC / "AdrenoPM4"),
    "-I", "/Users/mac/cmi/ios27/xnu-12377.121.6/osfmk",
    "-include", str(SRC / "PolarisA630Probe/PolarisXnuCompat.h"),
    "-Wno-unused-parameter", "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion", "-Wno-overloaded-virtual",
    "-fno-sanitize=undefined",
]

c_sources = [
    SRC / "TurnipCore/ArmSmmu4KContext.c",
    SRC / "TurnipCore/ArmSmmu4KProgram.c",
    SRC / "TurnipCore/ArmSmmu4KPaged.c",
    SRC / "AdrenoPM4/AdrenoPM4.c",
    SRC / "AdrenoPM4/AdrenoConstants.c",
]

cpp_sources = [
    SRC / "PolarisA630Probe/PolarisA630Ring.cpp",
    SRC / "TurnipCore/GpuCache.cpp",
    SRC / "TurnipCore/GpuMemory.cpp",
    SRC / "TurnipCore/GpuSpace.cpp",
    SRC / "TurnipCore/GpuScheduler.cpp",
    SRC / "TurnipCore/GpuDevice.cpp",
    SRC / "TurnipCore/GpuResidency.cpp",
    SRC / "TurnipCore/GpuSurfaceCache.cpp",
    SRC / "TurnipCore/GpuUserClient.cpp",
    SRC / "TurnipCore/CmiTurnipAccelerator.cpp",
    SRC / "TurnipCore/CmiTurnipKmd.cpp",
]

objs = []
for src in c_sources:
    obj = OUT / (src.stem + ".o")
    cmd = [a for a in base_cmd if a not in ("--driver-mode=g++", "-std=gnu++2b", "-std=gnu++20", "-std=gnu++17", "-fsized-deallocation", "-fno-c++-static-destructors", "-fno-exceptions", "-fno-rtti")]
    cmd = [cmd[0], "-xc", str(src), "-o", str(obj), "-std=c11"] + cmd[1:] + incs
    print("CC", src.name, flush=True)
    subprocess.run(cmd, cwd=record["directory"], check=True)
    objs.append(obj)

for src in cpp_sources:
    obj = OUT / (src.stem + ".o")
    cmd = [base_cmd[0], "-xc++", str(src), "-o", str(obj)] + base_cmd[1:] + incs
    print("CXX", src.name, flush=True)
    subprocess.run(cmd, cwd=record["directory"], check=True)
    objs.append(obj)

ar = DST / "libCmiTurnipKmd.a"
ar.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(ar)] + [str(o) for o in objs], check=True)
print(f"ARCHIVED {ar} ({len(objs)} objects) OK")
