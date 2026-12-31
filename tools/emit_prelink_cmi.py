#!/usr/bin/env python3
"""Prelinker for iOS 26.5 MH_FILESET -> MH_EXECUTE (kernel-ios26.macho) against mach.26.unstripped."""
import argparse
import bisect
import json
import plistlib
import struct
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, "/mnt/games/polaris-ios26/tools")
import match_symbols as ms
import match_symbols_v3 as v3

KC_PATH = Path("/mnt/games/polaris-ios26/ipsw/23F77/kernelcache.nopac")
MACH_PATH = Path("/mnt/games/cmi-ios27/work/mach.cmi27.unstripped")
SYMMAP_PATH = Path("/mnt/games/polaris-ios26/work/kc_kernel_symmap_clean.json")
GOTS_PATH = Path("/mnt/games/polaris-ios26/work/kc_kernel_got_aliases.json")
OUT_PATH = Path("/mnt/games/cmi-ios27/out/kernel-cmi27.macho")

MINIMAL_ROOTS = [
    "com.apple.filesystems.apfs",
    "com.apple.iokit.IOStorageFamily",
    "com.apple.driver.AppleMobileFileIntegrity",
    "com.apple.security.sandbox",
    "com.apple.driver.AppleUSBDeviceMux",
    # Built-in SweetSurface (IOCoreSurfaceRoot) in XNU replaces Apple's IOSurface.kext:
    # "com.apple.iokit.IOSurface",
    "com.apple.kec.corecrypto",
    "com.apple.kext.CoreTrust",
    "com.apple.kext.AppleMatch",
    "com.apple.kec.Compression",
    "com.apple.kec.Libm",
    # "com.apple.kec.pthread",  # replaced by builtin libpthread-539.100.4 in XNU
    "com.apple.AppleFSCompression.AppleFSCompressionTypeZlib",
    "com.apple.driver.AppleARMPlatform",
    "com.apple.iokit.IOUSBDeviceFamily",
    "com.apple.driver.usb.AppleUSBCommon",
    "com.apple.driver.AppleUSBXDCI",
]


def align_up(v, a=0x4000):
    return (v + a - 1) & ~(a - 1)


def parse_fileset_entries(kc):
    ncmds, _ = struct.unpack_from("<II", kc, 16)
    off = 32
    entries = {}
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", kc, off)
        if cmd == 0x80000035:
            vm, fo, eoff = struct.unpack_from("<QQI", kc, off + 8)
            end = kc.find(b"\x00", off + eoff)
            eid = kc[off + eoff : end].decode("ascii", "replace")
            entries[eid] = (vm, fo)
        off += sz
    return entries


def parse_prelink_info(kc):
    ncmds, _ = struct.unpack_from("<II", kc, 16)
    off = 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", kc, off)
        if cmd == 0x19:
            seg = kc[off + 8 : off + 24].split(b"\x00", 1)[0].decode("ascii", "replace")
            if seg == "__PRELINK_INFO":
                vm, vmsz, fo, fsz = struct.unpack_from("<QQQQ", kc, off + 24)
                return plistlib.loads(kc[fo : fo + fsz].rstrip(b"\x00"))
        off += sz
    raise RuntimeError("__PRELINK_INFO not found")


def compute_closure(roots, info_by_id, entries):
    closure = set()
    stack = list(roots)
    while stack:
        kid = stack.pop()
        if kid in closure:
            continue
        if kid.startswith("com.apple.kpi.") or kid == "com.apple.kernel" or kid.startswith("com.apple.kernel."):
            continue
        if kid not in entries and kid not in info_by_id:
            print(f"WARNING: unknown kext {kid}")
            continue
        closure.add(kid)
        info = info_by_id.get(kid, {})
        for dep in info.get("OSBundleLibraries", {}):
            if dep not in closure:
                stack.append(dep)
    return sorted(closure)


def load_dev_symbols(m):
    m_cmds, m_segs, _ = ms.parse_macho_segs(m, 0)
    symoff, nsyms, stroff, strsz = next(struct.unpack_from("<4I", m, off + 8) for c, off, _ in m_cmds if c == 0x2)
    strs = m[stroff : stroff + strsz]
    by_name = {}
    for i in range(nsyms):
        strx, n_type, _, _, n_val = struct.unpack_from("<IBBHQ", m, symoff + i * 16)
        if (n_type & 0x0E) != 0x0E or n_val == 0 or strx == 0:
            continue
        nm = strs[strx : strs.find(b"\x00", strx)].decode("utf-8", "replace")
        if nm:
            by_name[nm] = n_val
    return by_name


def resolve_kernel_sym(sym_name, dev_syms):
    if ".cold." in sym_name:
        base = sym_name.split(".cold.", 1)[0]
        if base in dev_syms:
            return dev_syms[base]
    if sym_name in dev_syms:
        return dev_syms[sym_name]
    if "+" in sym_name:
        base, off_s = sym_name.rsplit("+", 1)
        if base in dev_syms:
            return dev_syms[base] + int(off_s)
    return None


def encode_branch(pc, target, is_bl):
    diff = target - pc
    if diff & 3 or not (-(1 << 27) <= diff < (1 << 27)):
        raise ValueError(f"Branch out of range: pc={hex(pc)} target={hex(target)} diff={hex(diff)}")
    imm26 = (diff >> 2) & 0x03FFFFFF
    return (0x94000000 if is_bl else 0x14000000) | imm26


def encode_adrp(pc, target_page, rd):
    diff_pages = (target_page - (pc & ~0xFFF)) >> 12
    if not (-(1 << 20) <= diff_pages < (1 << 20)):
        raise ValueError(f"ADRP out of range: pc={hex(pc)} page={hex(target_page)}")
    imm = diff_pages & 0x1FFFFF
    immlo = imm & 0x3
    immhi = (imm >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 0x1F)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--report-only", action="store_true", help="Audit closure & unresolved symbols without writing output")
    ap.add_argument("--allow-unresolved", action="store_true", help="Write kernel-ios26.macho even with unresolved symbols (stubs/zero)")
    args = ap.parse_args()

    kc = KC_PATH.read_bytes()
    m = MACH_PATH.read_bytes()
    symmap = {int(k, 16): v for k, v in json.loads(SYMMAP_PATH.read_text()).items()}
    symmap[0xfffffff009f49cf0] = "_vfs_event_signal"  # APFS apfs_lowdisk_check_volume:355 -> vfs_event_signal
    symmap[0xfffffff00a25fde0] = "_proc_rele"         # Fix mislabeled _proc_isinferior -> _proc_rele (fixes Sandbox.kext p_refcount leak & overnight overflow panic)
    gots = {int(k, 16): v for k, v in json.loads(GOTS_PATH.read_text()).items()}
    dev_syms = load_dev_symbols(m)

    entries = parse_fileset_entries(kc)
    prelink_pl = parse_prelink_info(kc)
    info_by_id = {it["CFBundleIdentifier"]: it for it in prelink_pl.get("_PrelinkInfoDictionary", []) if "CFBundleIdentifier" in it}

    closure = compute_closure(MINIMAL_ROOTS, info_by_id, entries)
    print(f"Transitive minimal closure ({len(closure)} kexts):")
    for kid in closure:
        print(f"  - {kid}")

    # Parse root chained fixups
    r_cmds, r_segs, _ = ms.parse_macho_segs(kc, 0)
    r_base_va = next(s[1] for s in r_segs if s[0] == "__TEXT")
    kc_ptrs = v3.decode_kc_fixups(kc, r_cmds, r_base_va)

    # Kernel VA ranges
    _, k_segs, _ = ms.parse_macho_segs(kc, entries["com.apple.kernel"][1])
    k_ranges = [(s[1], s[2]) for s in k_segs]
    def in_kernel(va):
        return any(lo <= va < hi for lo, hi in k_ranges)

    # Collect kext segments and build VA -> (kid, segname, seg_va, seg_vmsz, seg_fo, seg_fsz)
    kext_segs = {}
    all_extents = []  # (old_va, old_end, kid, segname, fo, fsz, vmsz)
    for kid in closure:
        if kid not in entries:
            print(f"  [codeless] {kid}")
            continue
        _, fo = entries[kid]
        _, segs, _ = ms.parse_macho_segs(kc, fo)
        kext_segs[kid] = [(sn, vm, vmend - vm, sfo, sfsz) for sn, vm, vmend, sfo, sfsz in segs]
        for sname, vm, vmsz, sfo, sfsz in kext_segs[kid]:
            if sname == "__LINKEDIT" or vmsz == 0:
                continue
            all_extents.append((vm, vm + vmsz, kid, sname, sfo, sfsz, vmsz))
    all_extents.sort()
    ext_starts = [e[0] for e in all_extents]

    def find_owner(va):
        idx = bisect.bisect_right(ext_starts, va) - 1
        if idx >= 0 and va < all_extents[idx][1]:
            return all_extents[idx]
        return None

    # Assign new VAs in 0xfffffff004004000 .. 0xfffffff007000000
    cur_text = 0xfffffff004004000
    # First pass to compute total sizes of each prelink bucket
    text_items, exec_items, dconst_items, data_items = [], [], [], []
    for kid in closure:
        if kid not in kext_segs:
            continue
        for sname, vm, vmsz, sfo, sfsz in kext_segs[kid]:
            if sname == "__LINKEDIT" or vmsz == 0:
                continue
            if sname == "__TEXT":
                text_items.append((kid, sname, vm, vmsz, sfo, sfsz))
            elif sname == "__TEXT_EXEC":
                exec_items.append((kid, sname, vm, vmsz, sfo, sfsz))
            elif sname == "__DATA_CONST":
                dconst_items.append((kid, sname, vm, vmsz, sfo, sfsz))
            elif sname == "__DATA":
                data_items.append((kid, sname, vm, vmsz, sfo, sfsz))
            else:
                print(f"WARNING: unhandled segment {kid} {sname}")

    new_va_map = {}  # (kid, segname) -> (new_va, old_va, vmsz, sfo, sfsz)
    def assign_bucket(items, start_va):
        va = start_va
        for kid, sname, old_va, vmsz, sfo, sfsz in items:
            # Preserve 16KB/4KB sub-page alignment so ADRP+ADD/LDR offsets remain exact!
            seg_va = align_up(va, 0x4000) + (old_va & 0x3FFF)
            new_va_map[(kid, sname)] = (seg_va, old_va, vmsz, sfo, sfsz)
            va = align_up(seg_va + vmsz, 0x4000)
        return va

    plk_text_va = 0xfffffff004004000
    plk_text_end = assign_bucket(text_items, plk_text_va)
    plk_text_end = max(align_up(plk_text_end, 0x4000), 0xfffffff004318000)
    plk_exec_va = plk_text_end
    plk_exec_end = assign_bucket(exec_items, plk_exec_va)
    plk_exec_end = max(align_up(plk_exec_end, 0x4000), 0xfffffff004734000)
    plk_dconst_va = plk_exec_end
    plk_dconst_end = assign_bucket(dconst_items, plk_dconst_va)
    # Reserve space at end of __PLK_DATA_CONST for synthesized GOT cells
    got_pool_va = plk_dconst_end
    got_cells = {}  # sym_name -> new_va
    def get_got_cell(sym_name):
        nonlocal plk_dconst_end
        if sym_name not in got_cells:
            got_cells[sym_name] = plk_dconst_end
            plk_dconst_end += 8
        return got_cells[sym_name]

    # Audit & collect relocations
    unres_bl = Counter()
    unres_ptr = Counter()
    unres_dev = Counter()
    unres_ext_kext = Counter()
    ext_adrp_list = []

    def translate_va(old_va):
        own = find_owner(old_va)
        if own:
            _, _, kid, sname, _, _, _ = own
            if (kid, sname) in new_va_map:
                new_seg_va, old_seg_va, _, _, _ = new_va_map[(kid, sname)]
                return new_seg_va + (old_va - old_seg_va), "kext"
            return old_va, "kext_pending"
        if in_kernel(old_va) or old_va in symmap:
            if old_va in symmap:
                sym = symmap[old_va]
                dev_va = resolve_kernel_sym(sym, dev_syms)
                if dev_va is None:
                    unres_dev[sym] += 1
                    return None, f"missing_dev:{sym}"
                return dev_va, "kernel"
            if old_va in gots:
                sym = gots[old_va]
                dev_va = resolve_kernel_sym(sym, dev_syms)
                if dev_va is None:
                    unres_dev[sym] += 1
                    return None, f"missing_dev:{sym}"
                return get_got_cell(sym), "got"
            return None, "unmatched_kernel"
        return None, "external_kext"

    # First pass: resolve all kext fixups and branches to count unresolved & populate got_cells
    for kid in closure:
        if kid not in entries:
            continue
        _, fo = entries[kid]
        _, segs, sects = ms.parse_macho_segs(kc, fo)
        for sg, sn, addr, size, sfo in sects:
            if sfo == 0 or size == 0:
                continue
            if sg == "__TEXT_EXEC" or sn == "__text":
                new_seg_va, old_seg_va, _, _, _ = new_va_map[(kid, sg)]
                for off in range(0, size, 4):
                    insn, = struct.unpack_from("<I", kc, sfo + off)
                    pc_old = addr + off
                    top6 = insn >> 26
                    if top6 in (0x05, 0x25):
                        imm = insn & 0x03FFFFFF
                        if imm & 0x02000000:
                            imm -= 0x04000000
                        tgt_old = pc_old + (imm << 2)
                        own = find_owner(tgt_old)
                        if own and own[2] == kid and own[3] == sg:
                            continue  # intra-segment branch invariant
                        new_tgt, kind = translate_va(tgt_old)
                        if new_tgt is None:
                            if kind == "unmatched_kernel":
                                unres_bl[tgt_old] += 1
                            elif kind == "external_kext":
                                unres_ext_kext[tgt_old] += 1
                    elif (insn & 0x9F000000) == 0x90000000:
                        immhi = (insn >> 5) & 0x7FFFF
                        immlo = (insn >> 29) & 0x3
                        imm = (immhi << 2) | immlo
                        if imm & 0x100000:
                            imm -= 0x200000
                        page_old = (pc_old & ~0xFFF) + (imm << 12)
                        # Check kid's own segments (page-rounded down) first!
                        matched_self = False
                        for sname_s, vm_s, vmsz_s, _, _ in kext_segs[kid]:
                            if sname_s != "__LINKEDIT" and vmsz_s > 0:
                                if (vm_s & ~0xFFF) <= page_old < vm_s + vmsz_s:
                                    matched_self = True
                                    break
                        if not matched_self and not find_owner(page_old):
                            ext_adrp_list.append((kid, pc_old, page_old))
            if sg in ("__DATA_CONST", "__DATA"):
                for off in range(0, size, 4):
                    if (sfo + off) in kc_ptrs:
                        tgt_old = kc_ptrs[sfo + off]
                        new_tgt, kind = translate_va(tgt_old)
                        if new_tgt is None:
                            if kind == "unmatched_kernel":
                                unres_ptr[tgt_old] += 1
                            elif kind == "external_kext":
                                unres_ext_kext[tgt_old] += 1

    plk_dconst_end = max(align_up(plk_dconst_end, 0x4000), 0xfffffff004818000)
    plk_data_va = plk_dconst_end
    plk_data_end = assign_bucket(data_items, plk_data_va)

    print(f"\nLayout summary:")
    print(f"  __PRELINK_TEXT   : 0x{plk_text_va:016x} .. 0x{plk_text_end:016x} ({(plk_text_end-plk_text_va)//1024} KB)")
    print(f"  __PLK_TEXT_EXEC  : 0x{plk_exec_va:016x} .. 0x{plk_exec_end:016x} ({(plk_exec_end-plk_exec_va)//1024} KB)")
    print(f"  __PLK_DATA_CONST : 0x{plk_dconst_va:016x} .. 0x{plk_dconst_end:016x} ({(plk_dconst_end-plk_dconst_va)//1024} KB, {len(got_cells)} GOT cells)")
    print(f"  __PRELINK_DATA   : 0x{plk_data_va:016x} .. 0x{plk_data_end:016x} ({(plk_data_end-plk_data_va)//1024} KB)")
    print(f"\nUnresolved summary:")
    print(f"  Unmatched kernel BL targets  : {len(unres_bl)} unique ({sum(unres_bl.values())} sites)")
    print(f"  Unmatched kernel PTR targets : {len(unres_ptr)} unique ({sum(unres_ptr.values())} sites)")
    print(f"  Missing in DEVELOPMENT mach  : {len(unres_dev)} unique ({sum(unres_dev.values())} sites)")
    print(f"  Outside-closure kext targets : {len(unres_ext_kext)} unique ({sum(unres_ext_kext.values())} sites)")
    print(f"  External ADRPs               : {len(ext_adrp_list)}")
    if unres_dev:
        print("  Top missing in dev:", unres_dev.most_common(10))
    if ext_adrp_list:
        print("  Sample external ADRPs:", [(k, hex(p), hex(pg)) for k, p, pg in ext_adrp_list[:5]])

    if args.report_only:
        return
    if (unres_bl or unres_ptr or unres_dev or unres_ext_kext) and not args.allow_unresolved:
        print("Aborting emit: unresolved symbols remain (pass --allow-unresolved to emit anyway).")
        sys.exit(1)

    # Emit kernel-ios26.macho
    out = bytearray(m)
    # Pad to 16KB
    while len(out) % 0x4000:
        out.append(0)

    # Helper to copy & patch kext segments
    def build_bucket(items, start_va, end_va):
        buf = bytearray(end_va - start_va)
        for kid, sname, old_va, vmsz, sfo, sfsz in items:
            new_va, _, _, _, _ = new_va_map[(kid, sname)]
            off_in_buf = new_va - start_va
            if sfsz > 0 and sfo > 0:
                buf[off_in_buf : off_in_buf + sfsz] = kc[sfo : sfo + sfsz]
            # If __TEXT, patch the embedded MH_KEXT_BUNDLE load commands inside buf
            if sname == "__TEXT":
                ncmds, _ = struct.unpack_from("<II", buf, off_in_buf + 16)
                coff = off_in_buf + 32
                for _ in range(ncmds):
                    cmd, csz = struct.unpack_from("<II", buf, coff)
                    if cmd == 0x19:
                        seg = buf[coff + 8 : coff + 24].split(b"\x00", 1)[0].decode("ascii", "replace")
                        if (kid, seg) in new_va_map:
                            nva, ova, _, _, _ = new_va_map[(kid, seg)]
                            delta = nva - ova
                            struct.pack_into("<Q", buf, coff + 24, nva)
                            nsects = struct.unpack_from("<I", buf, coff + 64)[0]
                            soff = coff + 72
                            for _ in range(nsects):
                                s_addr, = struct.unpack_from("<Q", buf, soff + 32)
                                struct.pack_into("<Q", buf, soff + 32, s_addr + delta)
                                soff += 80
                    coff += csz
        return buf

    text_buf = build_bucket(text_items, plk_text_va, plk_text_end)
    exec_buf = build_bucket(exec_items, plk_exec_va, plk_exec_end)
    dconst_buf = build_bucket(dconst_items, plk_dconst_va, plk_dconst_end)
    data_buf = build_bucket(data_items, plk_data_va, plk_data_end)

    # Bypass AppleMatch bytecode validator false-fail on iOS 26.5 Sandbox builtin regex 117 (op 0x43)
    if ("com.apple.kext.AppleMatch", "__TEXT_EXEC") in new_va_map:
        n_seg, o_seg, _, _, _ = new_va_map[("com.apple.kext.AppleMatch", "__TEXT_EXEC")]
        pc_fail = n_seg + (0xfffffff008a6e738 - o_seg)
        off_fail = pc_fail - plk_exec_va
        if struct.unpack_from("<I", exec_buf, off_fail)[0] == 0xd503249f:
            struct.pack_into("<I", exec_buf, off_fail, 0x14000006)
            print(f"  Patched AppleMatch validator fail -> pass at 0x{pc_fail:016x}")

    # Allow execve in Sandbox.kext hook..execve()
    if ("com.apple.security.sandbox", "__TEXT_EXEC") in new_va_map:
        n_sb, o_sb, _, _, _ = new_va_map[("com.apple.security.sandbox", "__TEXT_EXEC")]
        for old_va, old_w, new_w in [
            (0xfffffff009b31e38, 0x52800034, 0x52800014),  # mov w20, #1 -> mov w20, #0
            (0xfffffff009b31e3c, 0x7100067f, 0x14000006),  # cmp w19, #1 -> b 0xfffffff009b31e54 (skip kill/signal)
            (0xfffffff009b31dcc, 0x340000c0, 0x14000046),  # cbz w0, kill -> b 0xfffffff009b31ee4
            (0xfffffff009b32414, 0x3607cd7b, 0x17fffe6b),  # tbz w27, #0, 0x...1dc0 -> b 0x...1dc0
            (0xfffffff009b10494, 0xb40000a0, 0xb6f800a0),  # cbz x0, #20 -> tbz x0, #63, #20 (guard non-kernel label ptr)
            (0xfffffff009b27fc8, 0xb4000ad5, 0xb6f80ad5),  # cbz x21, #344 -> tbz x21, #63, #344 (guard non-kernel label ptr)
            (0xfffffff009b18d54, 0xd10843ff, 0xd11003ff),  # sub sp, sp, #528 -> #1024 (cushion RELEASE->DEV stack overflow before canary)
            (0xfffffff009b18e78, 0x540000a1, 0xd503201f),
        (0xfffffff009b18e7c, 0x910843ff, 0x911003ff),  # add sp, sp, #528 -> #1024
            (0xfffffff009b37230, 0x340000e0, 0x1400001d),  # syscall_extension_issue: jump directly to 0x09b372a4 (skip authorize_extension_issue & storage_class_for_vnode on non-encrypted APFS)
            (0xfffffff009b37284, 0x36000108, 0x14000008),  # syscall_extension_issue: bypass [sp,#198] EPERM -> jump to 0x09b372a4 (mint token)
        ]:
            pc_sb = n_sb + (old_va - o_sb)
            off_sb = pc_sb - plk_exec_va
            if struct.unpack_from("<I", exec_buf, off_sb)[0] == old_w:
                struct.pack_into("<I", exec_buf, off_sb, new_w)
                print(f"  Patched Sandbox hook..execve at 0x{pc_sb:016x} (0x{old_w:08x} -> 0x{new_w:08x})")

    # Patch AMFI amfi-only-platform-code DT check -> mov w8, #1; b +0x5c
    if ("com.apple.driver.AppleMobileFileIntegrity", "__TEXT_EXEC") in new_va_map:
        n_amfi, _, _, _, _ = new_va_map[("com.apple.driver.AppleMobileFileIntegrity", "__TEXT_EXEC")]
        for rel_off, old_insn, new_insn in [
            (0xd898, 0xb40021e0, 0x52800028),  # mov w8, #1
            (0xd89c, 0xaa0003f6, 0x14000017),  # b +0x5c
        ]:
            amfi_va = n_amfi + rel_off
            aoff = amfi_va - plk_exec_va
            insn_a, = struct.unpack_from("<I", exec_buf, aoff)
            if old_insn is None or insn_a == old_insn:
                struct.pack_into("<I", exec_buf, aoff, new_insn)
                print(f"  Patched AMFI at 0x{amfi_va:016x} (0x{insn_a:08x} -> 0x{new_insn:08x})")

    # Write synthesized GOT cells into dconst_buf
    for sym, gva in got_cells.items():
        dev_va = resolve_kernel_sym(sym, dev_syms)
        if dev_va:
            struct.pack_into("<Q", dconst_buf, gva - plk_dconst_va, dev_va)

    # Apply branch, ADRP, and pointer fixups
    kaslr_offsets = []
    for kid in closure:
        if kid not in entries:
            continue
        _, fo = entries[kid]
        _, segs, sects = ms.parse_macho_segs(kc, fo)
        for sg, sn, addr, size, sfo in sects:
            if sfo == 0 or size == 0:
                continue
            if sg == "__TEXT_EXEC" or sn == "__text":
                new_seg_va, old_seg_va, _, _, _ = new_va_map[(kid, sg)]
                for off in range(0, size, 4):
                    insn, = struct.unpack_from("<I", kc, sfo + off)
                    pc_old = addr + off
                    pc_new = new_seg_va + (pc_old - old_seg_va)
                    top6 = insn >> 26
                    if top6 in (0x05, 0x25):
                        imm = insn & 0x03FFFFFF
                        if imm & 0x02000000:
                            imm -= 0x04000000
                        tgt_old = pc_old + (imm << 2)
                        own = find_owner(tgt_old)
                        if own and own[2] == kid and own[3] == sg:
                            continue
                        new_tgt, _ = translate_va(tgt_old)
                        if new_tgt is not None:
                            new_insn = encode_branch(pc_new, new_tgt, top6 == 0x25)
                            struct.pack_into("<I", exec_buf, pc_new - plk_exec_va, new_insn)
                    elif (insn & 0x9F000000) == 0x90000000:
                        immhi = (insn >> 5) & 0x7FFFF
                        immlo = (insn >> 29) & 0x3
                        imm = (immhi << 2) | immlo
                        if imm & 0x100000:
                            imm -= 0x200000
                        page_old = (pc_old & ~0xFFF) + (imm << 12)
                        page_new = None
                        for sname_s, vm_s, vmsz_s, _, _ in kext_segs[kid]:
                            if sname_s != "__LINKEDIT" and vmsz_s > 0 and (vm_s & ~0xFFF) <= page_old < vm_s + vmsz_s:
                                n_seg, o_seg, _, _, _ = new_va_map[(kid, sname_s)]
                                page_new = (n_seg & ~0xFFF) + (page_old - (o_seg & ~0xFFF))
                                break
                        if page_new is None:
                            own = find_owner(page_old)
                            if own:
                                _, _, okid, osg, _, _, _ = own
                                n_seg, o_seg, _, _, _ = new_va_map[(okid, osg)]
                                page_new = (n_seg & ~0xFFF) + (page_old - (o_seg & ~0xFFF))
                        if page_new is not None:
                            new_insn = encode_adrp(pc_new, page_new, insn & 0x1F)
                            struct.pack_into("<I", exec_buf, pc_new - plk_exec_va, new_insn)
            if sg in ("__DATA_CONST", "__DATA"):
                new_seg_va, old_seg_va, _, _, _ = new_va_map[(kid, sg)]
                target_buf = dconst_buf if sg == "__DATA_CONST" else data_buf
                bucket_va = plk_dconst_va if sg == "__DATA_CONST" else plk_data_va
                for off in range(0, size, 4):
                    if (sfo + off) in kc_ptrs:
                        slot_old = addr + off
                        slot_new = new_seg_va + (slot_old - old_seg_va)
                        tgt_old = kc_ptrs[sfo + off]
                        new_tgt, _ = translate_va(tgt_old)
                        struct.pack_into("<Q", target_buf, slot_new - bucket_va, new_tgt or 0)
                        if new_tgt:
                            kaslr_offsets.append(slot_new - plk_text_va)

    for gva in got_cells.values():
        kaslr_offsets.append(gva - plk_text_va)
    kaslr_offsets.sort()

    # Build __PRELINK_INFO XML
    new_dicts = []
    for it in prelink_pl.get("_PrelinkInfoDictionary", []):
        bid = it.get("CFBundleIdentifier", "")
        if bid.startswith("com.apple.kpi.") or bid == "com.apple.kernel" or bid.startswith("com.apple.kernel."):
            new_dicts.append(dict(it))
    for kid in closure:
        it = dict(info_by_id[kid])
        if kid in new_va_map or (kid, "__TEXT") in new_va_map:
            nva, ova, vsz, _, _ = new_va_map[(kid, "__TEXT")]
            it["_PrelinkExecutableLoadAddr"] = nva
            it["_PrelinkExecutableSourceAddr"] = nva
            it["_PrelinkExecutableSize"] = vsz
            if "_PrelinkKmodInfo" in it:
                kold = it["_PrelinkKmodInfo"]
                if isinstance(kold, str):
                    kold = int(kold, 0)
                if kold < 0:
                    kold = kold & 0xFFFFFFFFFFFFFFFF
                knew, _ = translate_va(kold)
                if knew:
                    it["_PrelinkKmodInfo"] = knew
                    # kmod_info_t is #pragma pack(4): address is at +156 (0x9c), size is at +164 (0xa4)
                    if plk_data_va <= knew < plk_data_va + len(data_buf):
                        struct.pack_into("<QQ", data_buf, (knew - plk_data_va) + 156, nva, vsz)
                        addr_slot = (knew + 156) - plk_text_va
                        if addr_slot not in kaslr_offsets:
                            kaslr_offsets.append(addr_slot)
                            kaslr_offsets.sort()
        # Allow arm64 (strip arm64e requirement)
        if "UIRequiredDeviceCapabilities" in it:
            it["UIRequiredDeviceCapabilities"] = [c if c != "arm64e" else "arm64" for c in it["UIRequiredDeviceCapabilities"]]
        if kid == "com.apple.driver.AppleARMPlatform" and isinstance(it.get("IOKitPersonalities"), dict):
            pers = dict(it["IOKitPersonalities"])
            pers.pop("AppleARMCPU", None)
            it["IOKitPersonalities"] = pers
        if kid == "com.apple.iokit.CoreAnalyticsFamily" and isinstance(it.get("IOKitPersonalities"), dict):
            pers = dict(it["IOKitPersonalities"])
            pers.pop("CoreAnalyticsHub", None)
            it["IOKitPersonalities"] = pers
        new_dicts.append(it)

    prelink_dict = {
        "_PrelinkInfoDictionary": new_dicts,
        "_PrelinkLinkKASLROffsets": struct.pack("<I", len(kaslr_offsets)) + struct.pack(f"<{len(kaslr_offsets)}I", *kaslr_offsets),
    }
    xml_bytes = plistlib.dumps(prelink_dict, fmt=plistlib.FMT_XML)
    # Strip <?xml...> and <plist...> wrapper if needed for OSUnserializeXML
    s_idx = xml_bytes.find(b"<dict>")
    e_idx = xml_bytes.rfind(b"</dict>") + 7
    info_bytes = xml_bytes[s_idx:e_idx] + b"\x00"
    info_aligned = align_up(len(info_bytes), 0x4000)
    info_buf = info_bytes + b"\x00" * (info_aligned - len(info_bytes))

    # Dynamic post-relocation kext patches (relative to each kext's __TEXT_EXEC base so adding/removing kexts never shifts them)
    amfi_exec_base = new_va_map[("com.apple.driver.AppleMobileFileIntegrity", "__TEXT_EXEC")][0]
    apfs_exec_base = new_va_map[("com.apple.filesystems.apfs", "__TEXT_EXEC")][0]

    # Note: previously (with com.apple.kec.pthread present) amfi_exec_base was 0xfffffff004390000? Let's compute exact offsets via shift -0x4000:
    # AMFI old base = amfi_exec_base + 0x4000; APFS old base = apfs_exec_base + 0x4000
    # Verify exact offsets directly against expected opcodes!
    post_patches = [
        # (kext_base, rel_off, expected_orig_or_None, new_insn, desc)
        (apfs_exec_base, 0x000a1550, 0x54001220, 0x14000091, "APFS mountroot"),
        (apfs_exec_base, 0x000eeb04, 0x37000148, 0x1400000a, "APFS mount_livefs allow root rw"),
        (amfi_exec_base, 0x00019c20, None,       0x52800000, "AMFI PPL check"),
        (amfi_exec_base, 0x0000d828, 0x34002640, 0xd503201f, "AMFI cs_enforcement_disable panic"),
        (amfi_exec_base, 0x00008480, 0xd503237f, 0x52800000, "AMFI 0x8480 return 0"),
        (amfi_exec_base, 0x00008484, 0xd10603ff, 0xd65f03c0, "AMFI 0x8484 ret"),
        (amfi_exec_base, 0x0000d374, 0x9400695f, 0x17fffffc, "AMFI vnode_isreg(vp) assert -> return 0"),
        (amfi_exec_base, 0x000151f8, 0x94004ab7, 0x17fffffc, "AMFI OSEntitlements.cpp:806 OSDictionary copy panic -> return"),
        (amfi_exec_base, 0x000136f0, 0xb5000428, 0xd503201f, "AMFI OSEntitlements.cpp:260 cbnz panic -> nop"),
        (amfi_exec_base, 0x00007bc8, 0x94007e6c, 0x17ffffb0, "AMFI NO PMGR panic -> epilogue"),
        (apfs_exec_base, 0x00060b48, None,       0xd503201f, "APFS _smr_enter ABI mismatch"),
        (apfs_exec_base, 0x00060b64, None,       0xd503201f, "APFS _smr_leave ABI mismatch"),
        # APFS apfs_vnop_getattr NULL xf_ptr guard (when _smr_enter/_smr_leave NOP'd on 8-core SMP):
        # Trampoline at apfs_exec_base - 0x20 checks x10 ([x26, #336]) == NULL -> branches to +0x800b0
        (apfs_exec_base, 0x00080080, 0xf940ab4a, 0x14000000 | (((-0x800a0) >> 2) & 0x03ffffff), "APFS xf_ptr NULL guard jmp"),
        (apfs_exec_base, -0x20,      0x00000000, 0xf940ab4a, "APFS xf_ptr cave: ldr x10, [x26, #336]"),
        (apfs_exec_base, -0x1c,      0x00000000, 0xb400006a, "APFS xf_ptr cave: cbz x10, +12"),
        (apfs_exec_base, -0x18,      0x00000000, 0x9100094c, "APFS xf_ptr cave: add x12, x10, #2"),
        (apfs_exec_base, -0x14,      0x00000000, 0x14000000 | ((0x8009c >> 2) & 0x03ffffff), "APFS xf_ptr cave: b +0x80088"),
        (apfs_exec_base, -0x10,      0x00000000, 0x14000000 | ((0x800c0 >> 2) & 0x03ffffff), "APFS xf_ptr cave: b +0x800b0"),
        # APFS apfs_vnop_getattr NULL vnode_fsnode(vp) guard (+0x7fd08: ldr x24, [x0, #8] with x0==0 -> return ENOENT)
        (apfs_exec_base, 0x0007fd08, 0xf9400418, 0x14000000 | (((-0x7fd48) >> 2) & 0x03ffffff), "APFS fsnode NULL guard jmp"),
        (apfs_exec_base, -0x40,      0x00000000, 0xb4000060, "APFS fsnode cave: cbz x0, +12"),
        (apfs_exec_base, -0x3c,      0x00000000, 0xf9400418, "APFS fsnode cave: ldr x24, [x0, #8]"),
        (apfs_exec_base, -0x38,      0x00000000, 0x14000000 | ((0x7fd44 >> 2) & 0x03ffffff), "APFS fsnode cave: b +0x7fd0c"),
        (apfs_exec_base, -0x34,      0x00000000, 0x52800040, "APFS fsnode cave: mov w0, #2 (ENOENT)"),
        (apfs_exec_base, -0x30,      0x00000000, 0x14000000 | ((0x805c4 >> 2) & 0x03ffffff), "APFS fsnode cave: b epilogue +0x80594"),
        # Re-enable APFS purgatory_cleaner_cb (+0xec118) -> EBUSY guard to eliminate periodic Kernel instruction fetch abort (pc=0, lr=0)
        (apfs_exec_base, 0x000ec118, 0xd503237f, 0x52800200, "APFS purgatory_cleaner_cb -> mov w0, #16 (EBUSY)"),
        (apfs_exec_base, 0x000ec11c, 0xd10203ff, 0xd65f03c0, "APFS purgatory_cleaner_cb -> ret"),
        # APFS apfs_vnop_getattr epilogue (+0x80544): guard non-kernel x28 (e.g. 0x20028683) before ldr x0, [x28]; bl _os_pcpu_ref_release
        (apfs_exec_base, 0x00080544, 0xb400009c, 0xb6f8009c, "APFS getattr x28 kernel-ptr guard: tbz x28, #63, +16"),
    ]
    for kbase, rel_off, exp_orig, new_insn, desc in post_patches:
        pva = kbase + rel_off
        poff = pva - plk_exec_va
        if 0 <= poff <= len(exec_buf) - 4:
            orig = struct.unpack_from("<I", exec_buf, poff)[0]
            if exp_orig is not None and orig != exp_orig:
                raise RuntimeError(f"Patch {desc} @ {hex(pva)} (base {hex(kbase)}+{hex(rel_off)}): got {hex(orig)}, expected {hex(exp_orig)}")
            struct.pack_into("<I", exec_buf, poff, new_insn)
            print(f"  Patched {desc} at {hex(pva)} ({hex(orig)} -> {hex(new_insn)})")

    # Rename AppleARMWatchdogTimer's IOWatchdog/IOWatchdogUserClient OSMetaClass names so builtin PolarisWatchdog owns IOWatchdog
    if ("com.apple.driver.AppleARMWatchdogTimer", "__TEXT") in new_va_map:
        wdt_tva, wdt_tfo, wdt_tsz = new_va_map[("com.apple.driver.AppleARMWatchdogTimer", "__TEXT")][0], new_va_map[("com.apple.driver.AppleARMWatchdogTimer", "__TEXT")][2], new_va_map[("com.apple.driver.AppleARMWatchdogTimer", "__TEXT")][3]
        toff = wdt_tva - plk_text_va
        seg_slice = bytes(text_buf[toff : toff + wdt_tsz])
        for old_s, new_s in [(b"IOWatchdog\x00", b"JOWatchdog\x00"), (b"IOWatchdogUserClient\x00", b"JOWatchdogUserClient\x00")]:
            seg_slice = seg_slice.replace(old_s, new_s)
        text_buf[toff : toff + wdt_tsz] = seg_slice
        print(f"  Renamed AppleARMWatchdogTimer IOWatchdog OSMetaClass strings in __TEXT @ {hex(wdt_tva)}")

    # Rename AppleARMPlatform's AppleARMBacklight so builtin AppleARMBacklight owns /backlight
    if ("com.apple.driver.AppleARMPlatform", "__TEXT") in new_va_map:
        bl_tva, bl_tsz = new_va_map[("com.apple.driver.AppleARMPlatform", "__TEXT")][0], new_va_map[("com.apple.driver.AppleARMPlatform", "__TEXT")][3]
        toff = bl_tva - plk_text_va
        seg_slice = bytes(text_buf[toff : toff + bl_tsz])
        if b"AppleARMBacklight\x00" in seg_slice:
            seg_slice = seg_slice.replace(b"AppleARMBacklight\x00", b"AppleARMBacklighX\x00")
            text_buf[toff : toff + bl_tsz] = seg_slice
            print(f"  Renamed AppleARMPlatform AppleARMBacklight OSMetaClass string in __TEXT @ {hex(bl_tva)}")

    # Append buckets to out
    fo_text = len(out); out.extend(text_buf)
    fo_exec = len(out); out.extend(exec_buf)
    fo_dconst = len(out); out.extend(dconst_buf)
    fo_data = len(out); out.extend(data_buf)
    fo_info = len(out); out.extend(info_buf)

    # __PRELINK_INFO VA after __LINKEDIT
    m_cmds, m_segs, _ = ms.parse_macho_segs(m, 0)
    le_end = max(s[2] for s in m_segs if s[2] > s[1])
    plk_info_va = align_up(le_end, 0x4000)

    # Patch Mach-O header LC_SEGMENT_64 commands
    updates = {
        "__PRELINK_TEXT": (plk_text_va, plk_text_end - plk_text_va, fo_text, len(text_buf)),
        "__PLK_TEXT_EXEC": (plk_exec_va, plk_exec_end - plk_exec_va, fo_exec, len(exec_buf)),
        "__PLK_DATA_CONST": (plk_dconst_va, plk_dconst_end - plk_dconst_va, fo_dconst, len(dconst_buf)),
        "__PRELINK_DATA": (plk_data_va, plk_data_end - plk_data_va, fo_data, len(data_buf)),
        "__PRELINK_INFO": (plk_info_va, info_aligned, fo_info, info_aligned),
    }
    for cmd, off, sz in m_cmds:
        if cmd == 0x19:
            seg = out[off + 8 : off + 24].split(b"\x00", 1)[0].decode("ascii", "replace")
            if seg in updates:
                va, vsz, fo, fsz = updates[seg]
                struct.pack_into("<QQQQ", out, off + 24, va, vsz, fo, fsz)
                nsects = struct.unpack_from("<I", out, off + 64)[0]
                if seg == "__PRELINK_INFO" and nsects >= 1:
                    struct.pack_into("<QQI", out, off + 72 + 32, va, len(info_bytes), fo)

    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUT_PATH.write_bytes(out)
    print(f"Wrote {OUT_PATH} ({len(out) // (1024*1024)} MB)")


if __name__ == "__main__":
    main()
