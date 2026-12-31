#!/usr/bin/env python3
import json, subprocess, sys
from pathlib import Path

DST = Path("/Users/mac/cmi/ios27/drivers/cmi-a650-kmd")
SRC = DST / "src"
OUT = DST / "obj"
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
    "-I", str(SRC / "Adreno740"),
    "-I", str(SRC / "PolarisA630Probe/compat_inc"),
    "-I", str(SRC / "ArmSmmu4K"),
    "-I", str(SRC / "AdrenoPM4"),
    "-I", "/Users/mac/cmi/ios27/xnu-12377.121.6/osfmk",
    "-include", str(SRC / "PolarisA630Probe/PolarisXnuCompat.h"),
    "-Wno-unused-parameter", "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion", "-Wno-overloaded-virtual",
    "-fno-sanitize=undefined",
]

c_sources = [
    SRC / "ArmSmmu4K/ArmSmmu4K.c",
    SRC / "ArmSmmu4K/ArmSmmu4KContext.c",
    SRC / "ArmSmmu4K/ArmSmmu4KLive.c",
    SRC / "ArmSmmu4K/ArmSmmu4KMmio.c",
    SRC / "ArmSmmu4K/ArmSmmu4KProgram.c",
    SRC / "ArmSmmu4K/ArmSmmu4KStreams.c",
    SRC / "ArmSmmu4K/ArmSmmu4KTableMemory.c",
    SRC / "ArmSmmu4K/ArmSmmu4KAudit.c",
    SRC / "AdrenoPM4/AdrenoPM4.c",
    SRC / "AdrenoPM4/AdrenoConstants.c",
]

cpp_sources = [
    SRC / "Adreno740/NativeAdrenoMemory.cpp",
    SRC / "Adreno740/NativeAdrenoSmmuMemory.cpp",
    SRC / "Adreno740/NativeAdrenoSmmuContext.cpp",
    SRC / "Adreno740/NativeAdrenoVm.cpp",
    SRC / "Adreno740/NativeAdrenoPool.cpp",
    SRC / "Adreno740/NativeAdrenoSubmit.cpp",
    SRC / "Adreno740/NativeAdrenoGpuContext.cpp",
    SRC / "Adreno740/NativeAdrenoUserClient.cpp",
    SRC / "Adreno740/NativeAdrenoTimer.cpp",
    SRC / "Adreno740/NativeAdrenoIrq.cpp",
    SRC / "Adreno740/NativeAdrenoCpu.cpp",
    SRC / "Adreno740/NativeAdrenoKernelTime.cpp",
    SRC / "Adreno740/NativeAdrenoPreempt.cpp",
    SRC / "Adreno740/NativeAdrenoPublish.cpp",
    SRC / "Adreno740/NativeAdrenoAccelerator.cpp",
    SRC / "PolarisA630Probe/PolarisA630Ring.cpp",
    SRC / "PolarisA630Probe/PolarisA630Kmd.cpp",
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

ar = DST / "libCmiA650Kmd.a"
ar.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(ar)] + [str(o) for o in objs], check=True)
print(f"ARCHIVED {ar} ({len(objs)} objects) OK")
