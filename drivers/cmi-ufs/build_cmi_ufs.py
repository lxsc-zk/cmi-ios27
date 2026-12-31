#!/usr/bin/env python3
import json, subprocess
from pathlib import Path

DST = Path("/Users/mac/cmi/ios27/drivers/cmi-ufs")
SRC = DST / "NativeUfs.cpp"
OBJ = DST / "CmiUfs.o"
LIB = DST / "libCmiUfs.a"

record = json.loads(Path("/Users/mac/cmi/ios27/obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))
args = record["arguments"]
base_cmd, i = [], 0
while i < len(args):
    v = args[i]
    if v == record["file"] or v == "-o":
        if v == "-o": i += 1
    elif v == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
        i += 1
    elif v in ("-flto=thin", "-flto", "-flto=full"):
        pass
    elif not v.startswith("-W") and v not in ("-MD", "-MP"):
        base_cmd.append(v)
    i += 1
    if v in ("-MF", "-MJ"):
        i += 1

cmd = base_cmd + [
    "-DPOLARIS_UFS_BLOCK_RUNTIME=1",
    "-I", str(DST),
    "-I", "/Users/mac/cmi/ios27/xnu-12377.121.6/osfmk",
    "-isystem", "/Applications/Xcode_15.3.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk/System/Library/Frameworks/Kernel.framework/Versions/A/Headers",
    "-Wno-unused-parameter", "-Wno-overloaded-virtual", "-fno-sanitize=undefined",
    "-c", str(SRC), "-o", str(OBJ),
]
print("Compiling cmi-ufs NativeUfs.cpp ...")
subprocess.run(cmd, cwd=record["directory"], check=True)
LIB.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(LIB), str(OBJ)], check=True)
print("Built", LIB)
