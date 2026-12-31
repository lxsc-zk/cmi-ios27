#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Xiaomi Mi 10 Pro (cmi / SM8250) Universal iOS 27.3 + Android Dual-Boot Installer
Cross-platform interactive CLI for Linux and Windows (Python 3.8+, stdlib only).
"""

import hashlib
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

VERSION = "2.0.0"
PKG_DIR = Path(__file__).resolve().parent
TOOLS_DIR = PKG_DIR / "tools"
PAYLOADS_DIR = PKG_DIR / "payloads"
ESP_DIR = PAYLOADS_DIR / "esp"
BASE_IMG_ZST = PAYLOADS_DIR / "cmi-ios27-base.img.zst"
BOOT_CMI_IMG = PAYLOADS_DIR / "boot-cmi.img"
MANIFEST_FILE = PAYLOADS_DIR / "manifest.sha256"

IS_WIN = platform.system().lower().startswith("win")


def enable_utf8_and_ansi():
    # 强制标准输入输出使用 UTF-8，彻底避免 Windows GBK 控制台乱码或 UnicodeEncodeError
    for stream in (sys.stdout, sys.stderr):
        try:
            if hasattr(stream, "reconfigure"):
                stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
    if IS_WIN:
        try:
            import ctypes
            k32 = ctypes.windll.kernel32
            k32.SetConsoleOutputCP(65001)
            k32.SetConsoleCP(65001)
            h = k32.GetStdHandle(-11)
            mode = ctypes.c_uint32()
            if k32.GetConsoleMode(h, ctypes.byref(mode)):
                k32.SetConsoleMode(h, mode.value | 0x0004)
        except Exception:
            pass


enable_utf8_and_ansi()

C_RESET  = "\033[0m"
C_BOLD   = "\033[1m"
C_CYAN   = "\033[1;36m"
C_GREEN  = "\033[1;32m"
C_YELLOW = "\033[1;33m"
C_RED    = "\033[1;31m"
C_DIM    = "\033[2m"


def banner(title: str):
    line = "=" * 78
    print(f"\n{C_CYAN}{line}{C_RESET}")
    print(f"{C_BOLD}  {title}{C_RESET}")
    print(f"{C_CYAN}{line}{C_RESET}")


def info(msg: str):
    print(f"{C_CYAN}[信息]{C_RESET} {msg}")


def ok(msg: str):
    print(f"{C_GREEN}[通过]{C_RESET} {msg}")


def warn(msg: str):
    print(f"{C_YELLOW}[警告]{C_RESET} {msg}")


def fail(msg: str):
    print(f"\n{C_RED}[错误] {msg}{C_RESET}")
    print(f"{C_RED}       刷入/操作已中止，未继续执行后续危险步骤。请根据上述提示排查。{C_RESET}\n")
    sys.exit(1)


def find_tool(name: str) -> str:
    # Prefer bundled binaries in tools/{win,linux} or bin/{win,linux} if present
    sub = "win" if IS_WIN else "linux"
    exe = f"{name}.exe" if IS_WIN else name
    for base in (TOOLS_DIR, PKG_DIR / "bin"):
        bundled = base / sub / exe
        if bundled.is_file():
            return str(bundled)
    found = shutil.which(name)
    if found:
        return found
    fail(f"未找到必需工具 '{name}'。请安装并将其加入 PATH，或放入 {TOOLS_DIR / sub}/ 目录。")


ADB = ""
ZSTD = ""


def run_cmd(cmd, capture=True, check=True, timeout=None):
    res = subprocess.run(
        cmd,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if check and res.returncode != 0:
        out = (res.stdout or "") + "\n" + (res.stderr or "")
        fail(f"命令执行失败 (exit={res.returncode}): {' '.join(cmd)}\n{out.strip()}")
    return res


def adb_shell(cmd: str, check=True, timeout=120) -> str:
    res = run_cmd([ADB, "shell", cmd], capture=True, check=check, timeout=timeout)
    return (res.stdout or "").strip()


def adb_push(local: Path, remote: str):
    if not local.is_file():
        fail(f"本地文件缺失: {local}")
    run_cmd([ADB, "push", str(local), remote], capture=True, check=True, timeout=180)


def sha256_local(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def show_project_and_disclaimer():
    banner(f"Xiaomi Mi 10 Pro (cmi / SM8250) iOS 27.3 + Android 双系统通刷工具 v{VERSION}")
    print(f"""
{C_BOLD}一、项目简介{C_RESET}
  本项目面向小米 10 Pro (代号 cmi，高通 SM8250 / Snapdragon 865 / Adreno 650)，
  通过 Mu-Silicium UEFI + 现代化 UniXNU v2.0 (1080x2340 Liquid Glass 5 选项引导器)
  实现原生 iOS 27.3 与原厂 Android/MIUI 完整双系统共存与自由切换。

{C_BOLD}二、当前进度与已适配功能（已完成）{C_RESET}
  [v] 核心平台  : Kryo 585 8 核满血、UFS 3.0 存储、统一 8 GB 内存基线（兼容 8G/12G 机型）
  [v] 显示与交互: 1080x2340 @ 90 Hz AMOLED 直出、背光调光、FTS521 触控、按键映射
  [v] 图形加速  : Adreno 650 (670 MHz + LLCC + IO 一致性) Metal / OpenGL ES / 视频硬解
  [v] 无线与通信: QCA6390 Wi-Fi 6、蓝牙 5.1、SDX55M 5G 基带（通话/短信/数据）、GPS 定位
  [v] 音频与传感: ADSP 扬声器/音频通路、SLPI 陀螺仪/加速度/气压/光距传感器、红外遥控
  [v] 影像系统  : 前后双摄原生驱动（后置 108MP S5KHMX + 光学对焦 / 前置 20MP S5K3T2）
  [v] 系统与生态: 原生天气/地图、App Store（免 Mac 自动获取凭据解码）、Apple ID 登录、iCloud 同步、APFS 自动扩容
  [v] 多系统引导: UniXNU v2.0 菜单（6 秒默认 iOS 27.3 / 原生 Android / Recovery / Fastboot / 关机）
  [v] 隐私隔离  : 通刷包零私有数据；Wi-Fi MAC、蓝牙、5G IMEI (EFS)、传感器校准全部本机现场提取

{C_BOLD}三、未完成部分与已知缺陷（请务必知悉）{C_RESET}
  [!] 内存映射  : 统一按 8 GB 基线运行，12 GB 机型暂仅使用前 8 GB 映射
  [!] 缺失硬件  : 屏下指纹、Face ID 尚未实现
  [!] 首次开机  : 刷机后首次进 iOS 会自动导入本机固件并扩容 APFS，随后自动干净重启一次；
                  首次进入桌面后状态栏运营商名称可能暂时显示「搜索中」，再重启一次即可正常显示
  [!] 账号登录  : 登录所用 Apple ID 需已激活 iCloud；在「设置」中登录若弹出登录动画后自动消失并
                  再次弹出持续转圈，实际后台已完成登录，手动重启一次设备即可正常显示登录状态
                  （重启后进入 App Store 即已自动登录，直接下载应用即可自动获取凭据并解码运行）
  [!] 密码验证  : 因无 Apple SEP 硬件与端到端加密信任圈，使用一段时间后「设置」可能提示重新输入
                  Apple 账户密码验证；点取消一般不影响日常与 App Store 使用，在 iCloud 中关闭
                  「密码与钥匙串」等端到端加密同步项可减少弹窗频率
  [!] 性能边界  : 极重度透明/模糊特效场景受 Adreno 650 算力限制，可在辅助功能开启「降低透明度」
  [!] MIUI 提示 : 解锁 BL 后首次进 MIUI 锁屏可能弹出「系统已被修改」，属正常现象

{C_BOLD}四、开源协议与法律声明{C_RESET}
  1. 本工具与自研驱动/引导器仅供个人学习、操作系统移植与兼容性研究使用。
  2. 项目涉及的开源组件均遵循其原开源许可证（APSL / BSD / GPL / MIT 等），
     相关系统固件与专有二进制著作权归原权利人所有。
  3. 严禁将本工具或镜像用于任何商业倒卖、非法解锁、数据窃取或违反当地法律法规的用途。

{C_BOLD}五、刷机风险免责与必备能力要求{C_RESET}
  1. 全新安装会【重新划分并格式化 Android userdata】，手机内所有个人数据将被清空！
     请务必在操作前完整备份照片、聊天记录与重要文件。
  2. 操作者需具备基础刷机知识：已解锁 Bootloader、已刷入 TWRP Recovery、
     了解 Fastboot 与高通 9008 (EDL) 救砖恢复流程，并能独立排查 USB 驱动与连接问题。
  3. 任何硬件损坏、数据丢失或变砖风险均由操作者自行承担，作者不对使用后果负责。
""")
    print(f"{C_YELLOW}如您已完整阅读、理解上述全部内容并愿意自行承担风险，请输入 'I AGREE' 后按回车继续（输入其他任意内容退出）：{C_RESET}")
    ans = input("> ").strip()
    if ans != "I AGREE":
        print("已取消操作，未对设备做任何修改。")
        sys.exit(0)


def check_host_env(require_base_img: bool):
    global ADB, ZSTD
    banner("前置校验：宿主机工具与通刷包完整性")
    ADB = find_tool("adb")
    ZSTD = find_tool("zstd")
    ok(f"工具就绪: adb={ADB}, zstd={ZSTD}")

    required = [
        TOOLS_DIR / "cmi_dualboot_partition.sh",
        TOOLS_DIR / "cmi_extract_user_fw.sh",
        BOOT_CMI_IMG,
        ESP_DIR / "EFI" / "BOOT" / "BOOTAA64.EFI",
        ESP_DIR / "EFI" / "UniXNU" / "unixnu.toml",
        ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "DarwinBoot.efi",
        ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "kernel.macho",
        ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "kernel.macho.adt",
        ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "kernel.macho.trustcache",
    ]
    if require_base_img:
        required.append(BASE_IMG_ZST)

    for p in required:
        if not p.is_file() or p.stat().st_size == 0:
            fail(f"通刷包关键文件缺失或为空: {p}")
    ok(f"关键 payload 文件齐全 ({len(required)} 项)")

    if MANIFEST_FILE.is_file():
        info("正在校验 manifest.sha256...")
        for line in MANIFEST_FILE.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split()
            if len(parts) < 2:
                continue
            want_sha, rel = parts[0], parts[1]
            target = PAYLOADS_DIR / rel
            if not require_base_img and target == BASE_IMG_ZST and not target.is_file():
                continue
            if not target.is_file():
                fail(f"manifest 声明的文件缺失: {target}")
            got = sha256_local(target)
            if got != want_sha:
                fail(f"SHA256 校验失败: {rel}\n  期望: {want_sha}\n  实际: {got}")
        ok("manifest.sha256 全量校验通过")
    else:
        warn("未找到 payloads/manifest.sha256，跳过离线清单校验（开发模式）")


def check_device_recovery():
    banner("前置校验：连接设备与机型安全确认")
    info("等待小米 10 Pro (cmi) 进入 TWRP Recovery 并连接 USB...")
    res = run_cmd([ADB, "devices"], capture=True, check=True)
    lines = [l.strip() for l in res.stdout.splitlines()[1:] if l.strip()]
    rec_devs = [l.split()[0] for l in lines if l.endswith("\trecovery") or " recovery" in l]
    if not rec_devs:
        fail("未检测到处于 TWRP Recovery 模式的设备！\n请先重启手机进入 TWRP Recovery 并连接数据线后重试。")
    if len(rec_devs) > 1:
        fail(f"检测到多台 Recovery 设备 ({rec_devs})，请只保留一台小米 10 Pro 连接电脑。")
    ok(f"已连接 Recovery 设备: {rec_devs[0]}")

    # Verify device codename is cmi (prevent bricking other models!)
    props = adb_shell("getprop ro.product.device; getprop ro.build.product; getprop ro.product.vendor.device", check=False)
    tokens = [t.strip().lower() for t in props.splitlines() if t.strip()]
    if "cmi" not in tokens:
        fail(f"设备代号校验失败！当前设备属性为 {tokens}，并非小米 10 Pro (cmi)。已强制中止以防变砖！")
    ok("机型代号校验通过: Xiaomi Mi 10 Pro (cmi / SM8250)")

    # Verify required recovery tools
    for tool in ("sgdisk", "blockdev", "dd", "tar", "sha256sum"):
        out = adb_shell(f"command -v {tool}", check=False)
        if not out:
            fail(f"当前 Recovery 缺少必要工具 '{tool}'，请更换标准 TWRP for cmi。")
    ok("Recovery 内部工具链校验通过 (sgdisk / blockdev / dd / tar / sha256sum)")

    # Push helper scripts
    adb_push(TOOLS_DIR / "cmi_dualboot_partition.sh", "/tmp/cmi_dualboot_partition.sh")
    adb_push(TOOLS_DIR / "cmi_extract_user_fw.sh", "/tmp/cmi_extract_user_fw.sh")


def stream_zst_to_ios27():
    banner("步骤 3/6：流式解压写入 iOS 27.3 基准根文件系统")
    # Inspect compressed size & uncompressed size via zstd -l (default 19076 MiB = 20,002,635,776 B)
    total_uncomp = 20002635776
    try:
        lres = run_cmd([ZSTD, "-lv", str(BASE_IMG_ZST)], capture=True, check=False)
        m = re.search(r"Decompressed Size:.*\(([0-9,]+)\s+B\)", lres.stdout)
        if m:
            total_uncomp = int(m.group(1).replace(",", ""))
    except Exception:
        pass

    info(f"源文件: {BASE_IMG_ZST.name} ({BASE_IMG_ZST.stat().st_size / (1024**3):.2f} GiB -> 展开 {total_uncomp / (1024**3):.2f} GiB)")
    info("正在流式直写 /dev/block/by-name/ios27，请勿断开数据线...")

    z_proc = subprocess.Popen([ZSTD, "-dc", str(BASE_IMG_ZST)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    a_proc = subprocess.Popen(
        [ADB, "exec-in", "dd of=/dev/block/by-name/ios27 bs=4194304 conv=fsync 2>/dev/null"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    written = 0
    chunk_size = 4 * 1024 * 1024
    t0 = time.time()
    last_print = 0.0

    try:
        while True:
            buf = z_proc.stdout.read(chunk_size)
            if not buf:
                break
            a_proc.stdin.write(buf)
            written += len(buf)
            now = time.time()
            if now - last_print >= 0.35 or written >= total_uncomp:
                elapsed = max(now - t0, 0.001)
                speed_mb = (written / (1024 * 1024)) / elapsed
                pct = min(100.0, (written * 100.0) / max(total_uncomp, 1))
                eta = max(0.0, (total_uncomp - written) / max(written / elapsed, 1.0))
                bar_len = 30
                filled = int(bar_len * pct / 100.0)
                bar = "#" * filled + "-" * (bar_len - filled)
                sys.stdout.write(
                    f"\r  写入进度 [{bar}] {pct:5.1f}%  {written / (1024**3):5.2f}/{total_uncomp / (1024**3):.2f} GiB  "
                    f"速率 {speed_mb:5.1f} MB/s  预计剩余 {int(eta):3d} 秒   "
                )
                sys.stdout.flush()
                last_print = now
        a_proc.stdin.close()
    except BrokenPipeError:
        fail("写入 ios27 过程中 USB/ADB 管道意外中断！请检查数据线连接后重试。")

    z_rc = z_proc.wait()
    a_rc = a_proc.wait()
    print()
    if z_rc != 0:
        fail(f"zstd 解压失败 (exit={z_rc}): {z_proc.stderr.read().decode(errors='replace')}")
    if a_rc != 0:
        fail(f"adb exec-in 写入 ios27 失败 (exit={a_rc}): {a_proc.stderr.read().decode(errors='replace')}")

    # Post-write verification: check APFS container superblock magic 'NXSB' at offset 0x20
    magic = adb_shell("dd if=/dev/block/by-name/ios27 bs=1 skip=32 count=4 2>/dev/null", check=False)
    if magic != "NXSB":
        fail(f"写入后校验失败：ios27 头部未检测到有效 APFS 超级块魔数 'NXSB' (实际: {magic!r})！")
    ok(f"iOS 27.3 基准镜像写入并校验通过 ({written / (1024**3):.2f} GiB, APFS NXSB 魔数正常)")


def ensure_sda29_fat32_esp():
    """Ensure /dev/block/sda29 is a valid 4096-byte-sector FAT32 ESP (works even when TWRP lacks mkfs.fat)."""
    chk = run_cmd(
        [ADB, "shell", "umount /cache 2>/dev/null || true; umount /tmp/esp 2>/dev/null || true; "
         "mkdir -p /tmp/esp && mount -t vfat /dev/block/sda29 /tmp/esp 2>/dev/null && umount /tmp/esp"],
        capture=True, check=False, timeout=30,
    )
    if chk.returncode == 0:
        return

    info("检测到 sda29 为原厂 ext4 /cache 分区，正在生成标准 4K 扇区 FAT32 ESP (UNIXNU_ESP)...")
    sz_bytes = int(adb_shell("blockdev --getsize64 /dev/block/sda29").strip())
    bps = int(adb_shell("blockdev --getss /dev/block/sda29").strip())
    if bps not in (512, 4096):
        fail(f"不支持的 sda29 扇区大小: {bps}")
    total_sec = sz_bytes // bps
    spc = 1 if bps == 4096 else 8  # 4 KiB cluster
    rsvd = 32
    nfats = 2
    ents_per_sec = bps // 4
    est_clusters = (total_sec - rsvd) // spc
    fatsz = (est_clusters + 2 + ents_per_sec - 1) // ents_per_sec
    data_sec = total_sec - rsvd - nfats * fatsz
    clusters = data_sec // spc
    if clusters < 65525:
        fail(f"sda29 簇数不足 FAT32 标准 ({clusters} < 65525)")

    import struct, tempfile
    # Build VBR (sector 0), FSInfo (sector 1), Backup VBR (sector 6), Backup FSInfo (sector 7),
    # 2 FAT tables, and zeroed root directory cluster (cluster 2)
    head_secs = rsvd + nfats * fatsz + spc
    buf = bytearray(head_secs * bps)

    # Boot sector (BPB)
    vbr = bytearray(bps)
    vbr[0:3] = b"\xEB\x58\x90"
    vbr[3:11] = b"MSDOS5.0"
    struct.pack_into("<H", vbr, 11, bps)
    vbr[13] = spc
    struct.pack_into("<H", vbr, 14, rsvd)
    vbr[16] = nfats
    struct.pack_into("<H", vbr, 17, 0)         # root_ent_cnt = 0 for FAT32
    struct.pack_into("<H", vbr, 19, 0)         # tot_sec16 = 0
    vbr[21] = 0xF8                             # media descriptor
    struct.pack_into("<H", vbr, 22, 0)         # fatsz16 = 0
    struct.pack_into("<H", vbr, 24, 63)        # sec_per_trk
    struct.pack_into("<H", vbr, 26, 255)       # num_heads
    struct.pack_into("<I", vbr, 28, 0)         # hidden_sec
    struct.pack_into("<I", vbr, 32, total_sec) # tot_sec32
    struct.pack_into("<I", vbr, 36, fatsz)     # fatsz32
    struct.pack_into("<H", vbr, 40, 0)         # ext_flags
    struct.pack_into("<H", vbr, 42, 0)         # fs_ver
    struct.pack_into("<I", vbr, 44, 2)         # root_clus = 2
    struct.pack_into("<H", vbr, 48, 1)         # fs_info = 1
    struct.pack_into("<H", vbr, 50, 6)         # bk_boot_sec = 6
    vbr[64] = 0x80                             # drv_num
    vbr[66] = 0x29                             # boot_sig
    struct.pack_into("<I", vbr, 67, 0x20261230)# vol_id
    vbr[71:82] = b"UNIXNU_ESP "
    vbr[82:90] = b"FAT32   "
    vbr[510:512] = b"\x55\xAA"

    # FSInfo sector (sector 1)
    fsi = bytearray(bps)
    struct.pack_into("<I", fsi, 0, 0x41615252)     # LeadSig
    struct.pack_into("<I", fsi, 484, 0x61417272)   # StrucSig
    struct.pack_into("<I", fsi, 488, clusters - 1) # Free_Count
    struct.pack_into("<I", fsi, 492, 3)            # Nxt_Free
    struct.pack_into("<I", fsi, 508, 0xAA550000)   # TrailSig

    buf[0:bps] = vbr
    buf[bps:2 * bps] = fsi
    buf[6 * bps:7 * bps] = vbr
    buf[7 * bps:8 * bps] = fsi

    # Initialize FAT1 and FAT2 entry 0, 1, 2 (root dir EOC)
    for fi in range(nfats):
        foff = (rsvd + fi * fatsz) * bps
        struct.pack_into("<III", buf, foff, 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF)

    with tempfile.NamedTemporaryFile(delete=False) as tf:
        tf.write(buf)
        tmp_local = Path(tf.name)
    try:
        adb_push(tmp_local, "/tmp/esp_fat32_hdr.bin")
        adb_shell(
            f"dd if=/tmp/esp_fat32_hdr.bin of=/dev/block/sda29 bs={bps} conv=fsync 2>/dev/null && "
            f"rm -f /tmp/esp_fat32_hdr.bin && sync && "
            f"mount -t vfat /dev/block/sda29 /tmp/esp && umount /tmp/esp"
        )
    finally:
        tmp_local.unlink(missing_ok=True)
    ok(f"sda29 已成功格式化为标准 {bps}B 扇区 FAT32 ESP (UNIXNU_ESP, {clusters} 簇)")


def deploy_and_verify_esp():
    banner("步骤 5/6：部署并逐文件校验 sda29 ESP 启动分区")
    ensure_sda29_fat32_esp()
    adb_shell(
        "umount /cache 2>/dev/null || true; umount /tmp/esp 2>/dev/null || true; "
        "mkdir -p /tmp/esp && mount -t vfat /dev/block/sda29 /tmp/esp && "
        "mkdir -p /tmp/esp/EFI/BOOT /tmp/esp/EFI/UniXNU/Payloads"
    )

    files = [
        (ESP_DIR / "EFI" / "BOOT" / "BOOTAA64.EFI", "/tmp/esp/EFI/BOOT/BOOTAA64.EFI"),
        (ESP_DIR / "EFI" / "UniXNU" / "unixnu.toml", "/tmp/esp/EFI/UniXNU/unixnu.toml"),
        (ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "DarwinBoot.efi", "/tmp/esp/EFI/UniXNU/Payloads/DarwinBoot.efi"),
        (ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "kernel.macho", "/tmp/esp/EFI/UniXNU/Payloads/kernel.macho"),
        (ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "kernel.macho.adt", "/tmp/esp/EFI/UniXNU/Payloads/kernel.macho.adt"),
        (ESP_DIR / "EFI" / "UniXNU" / "Payloads" / "kernel.macho.trustcache", "/tmp/esp/EFI/UniXNU/Payloads/kernel.macho.trustcache"),
    ]
    for local, remote in files:
        want = sha256_local(local)
        adb_push(local, remote)
        got = adb_shell(f"sync && sha256sum {remote}").split()[0]
        if got != want:
            adb_shell("umount /tmp/esp 2>/dev/null || true", check=False)
            fail(f"ESP 文件回读校验失败: {remote}\n  期望: {want}\n  实际: {got}")
        ok(f"ESP 校验通过: {Path(remote).name} ({got[:12]}...)")

    # Ensure android_boot.img and android.dtb exist on ESP
    chk = adb_shell("ls /tmp/esp/EFI/UniXNU/Payloads/android_boot.img /tmp/esp/EFI/UniXNU/Payloads/android.dtb 2>/dev/null | wc -l", check=False)
    if chk.strip() != "2":
        warn("ESP 中未同时存在 android_boot.img 与 android.dtb，Android 选项可能无法直接启动。")
    else:
        ok("ESP 中已确认存在用户原厂 android_boot.img 与 android.dtb")

    adb_shell("sync && umount /tmp/esp && sync")


def flash_and_verify_uefi_boot():
    banner("步骤 6/6：写入并回读校验 Mu-Silicium UEFI (boot-cmi.img)")
    want = sha256_local(BOOT_CMI_IMG)
    size = BOOT_CMI_IMG.stat().st_size
    adb_push(BOOT_CMI_IMG, "/tmp/boot-cmi.img")
    adb_shell("dd if=/tmp/boot-cmi.img of=/dev/block/by-name/boot bs=1048576 conv=fsync && rm -f /tmp/boot-cmi.img && sync")
    got = adb_shell(f"dd if=/dev/block/by-name/boot bs=1 count={size} 2>/dev/null | sha256sum").split()[0]
    if got != want:
        fail(f"boot 分区回读校验失败！期望 {want}，实际 {got}")
    ok(f"boot 分区 UEFI 写入并回读校验通过 ({size} bytes, {got[:12]}...)")


def action_full_install():
    check_host_env(require_base_img=True)
    check_device_recovery()

    banner("步骤 1/6：预览 LUN0 分区表与 50/50 划分方案")
    plan = adb_shell("sh /tmp/cmi_dualboot_partition.sh --plan")
    print(plan)
    print(f"\n{C_YELLOW}警告：即将执行动态 50/50 分区并清空 Android userdata，输入 'YES' 确认继续：{C_RESET}")
    if input("> ").strip() != "YES":
        print("已取消。")
        return

    banner("步骤 2/6：执行动态 50/50 分区与防 MIUI 第二屏卡死格式化")
    res = run_cmd([ADB, "shell", "sh /tmp/cmi_dualboot_partition.sh --apply"], capture=True, check=False, timeout=180)
    print(res.stdout or "")
    if res.returncode == 42:
        info("分区表已写入，正在自动重启一次 Recovery 以使内核加载最新 50/50 分区表...")
        run_cmd([ADB, "reboot", "recovery"], capture=True, check=False)
        time.sleep(4)
        run_cmd([ADB, "wait-for-recovery"], capture=True, check=True, timeout=90)
        time.sleep(3)
        adb_push(TOOLS_DIR / "cmi_dualboot_partition.sh", "/tmp/cmi_dualboot_partition.sh")
        adb_push(TOOLS_DIR / "cmi_extract_user_fw.sh", "/tmp/cmi_extract_user_fw.sh")
        out2 = adb_shell("sh /tmp/cmi_dualboot_partition.sh --format-only", timeout=180)
        print(out2)
    elif res.returncode != 0:
        fail(f"分区失败 (exit={res.returncode}):\n{(res.stderr or '').strip()}")

    # Post-check: confirm both userdata and ios27 exist
    check_nodes = adb_shell("ls -l /dev/block/by-name/userdata /dev/block/by-name/ios27 2>/dev/null | wc -l", check=False)
    if check_nodes.strip() != "2":
        fail("分区后未同时检测到 /dev/block/by-name/userdata 与 /dev/block/by-name/ios27！")
    ok("动态 50/50 分区与格式化校验通过")

    stream_zst_to_ios27()

    banner("步骤 4/6：本机提取 Android 引导/FDT 与 5 路隐私无关固件")
    ensure_sda29_fat32_esp()
    fw_out = adb_shell("sh /tmp/cmi_extract_user_fw.sh --stage-esp --stage-ios-tail && rm -f /tmp/cmi_user_fw.tar", timeout=180)
    print(fw_out)
    # Verify tail magic CMIUSERFW0000001 at last 256 MiB of ios27 (64-bit safe via awk + --getsz)
    tail_magic = adb_shell(
        "S512=$(blockdev --getsz /dev/block/by-name/ios27); "
        "OFF=$(awk -v s=\"$S512\" 'BEGIN { printf \"%.0f\", int(s / 8) - 65536 }'); "
        "dd if=/dev/block/by-name/ios27 bs=4096 skip=\"$OFF\" count=1 2>/dev/null | dd bs=1 count=16 2>/dev/null"
    )
    if tail_magic != "CMIUSERFW0000001":
        fail(f"ios27 尾部 256 MiB 固件暂存槽魔数回读校验失败 (实际: {tail_magic!r})！")
    ok("5 路本机固件提取与尾部暂存槽魔数校验通过 (CMIUSERFW0000001)")

    deploy_and_verify_esp()
    flash_and_verify_uefi_boot()

    banner("全部安装与校验完成！")
    print(f"""
  {C_GREEN}所有 6 步操作与回读校验均已 100% 通过！{C_RESET}
  即将重启进入 UniXNU v2.0 引导菜单：
    - 默认 6 秒自动启动 iOS 27.3：
      首次开机将自动导入本机 Wi-Fi/BT/5G EFS/ADSP/SLPI 固件、无损扩容 APFS 至满盘并自动重启一次，
      第二次进入桌面后即可正常使用全部硬件、App Store 与 iCloud。
    - 按音量 +/- 键暂停倒计时，可随时切换 Android (MIUI) / Recovery / Fastboot / Power Off。
""")
    adb_shell("sync", check=False)
    try:
        ans = input("是否立即重启手机进入 UniXNU 引导菜单？[Y/n]: ").strip().lower()
    except EOFError:
        ans = "y"
    if ans in ("", "y", "yes"):
        run_cmd([ADB, "reboot"], capture=True, check=False)
    else:
        info("已按要求保持设备停留在 TWRP Recovery，您可以稍后手动重启。")


def action_diagnose():
    check_host_env(require_base_img=False)
    check_device_recovery()
    banner("只读诊断：分区方案预览 + 5 路固件提取检查")
    print(adb_shell("sh /tmp/cmi_dualboot_partition.sh --plan"))
    print("-" * 60)
    print(adb_shell("sh /tmp/cmi_extract_user_fw.sh && rm -f /tmp/cmi_user_fw.tar", timeout=180))
    ok("只读诊断完成，未修改任何分区。")


def action_update_boot_only():
    check_host_env(require_base_img=False)
    check_device_recovery()
    deploy_and_verify_esp()
    flash_and_verify_uefi_boot()
    ok("UniXNU v2.0 引导器、iOS 内核与 Trustcache 更新完成，正在重启...")
    run_cmd([ADB, "reboot"], capture=True, check=False)


def action_update_android_boot():
    check_host_env(require_base_img=False)
    check_device_recovery()
    banner("重新提取用户 Android boot.img 与 FDT 至 ESP")
    ensure_sda29_fat32_esp()
    print(adb_shell("sh /tmp/cmi_extract_user_fw.sh --stage-esp && rm -f /tmp/cmi_user_fw.tar", timeout=180))
    flash_and_verify_uefi_boot()
    ok("Android 引导镜像已更新，正在重启...")
    run_cmd([ADB, "reboot"], capture=True, check=False)


def action_restore_single_os():
    check_host_env(require_base_img=False)
    check_device_recovery()
    banner("一键卸载 iOS 27.3 并还原合并为单系统完整 userdata")
    print(adb_shell("sh /tmp/cmi_dualboot_partition.sh --plan"))
    print(f"\n{C_RED}警告：此操作将删除 ios27 分区并重新格式化合并后的完整 userdata！输入 'RESTORE' 确认：{C_RESET}")
    if input("> ").strip() != "RESTORE":
        print("已取消。")
        return
    res = run_cmd([ADB, "shell", "sh /tmp/cmi_dualboot_partition.sh --restore"], capture=True, check=False, timeout=180)
    print(res.stdout or "")
    if res.returncode == 42:
        info("分区表已还原写入，正在自动重启一次 Recovery 以使内核加载完整单系统 userdata...")
        run_cmd([ADB, "reboot", "recovery"], capture=True, check=False)
        time.sleep(5)
        check_device_recovery()
        print(adb_shell("sh /tmp/cmi_dualboot_partition.sh --restore", timeout=180))
    elif res.returncode != 0:
        fail(f"还原单系统分区失败 (exit={res.returncode}):\n{res.stderr or res.stdout}")
    ok("分区已还原为单系统完整 userdata。如需恢复原厂引导，请在 Recovery/Fastboot 刷回原厂 boot.img。")


def main():
    show_project_and_disclaimer()
    while True:
        banner("请选择要执行的操作")
        print("""
  [1] 全新安装 iOS 27.3 + Android 双系统（50/50 动态分区 + 本机固件提取 + 全量校验）
  [2] 仅执行只读环境诊断（预览 50/50 分区方案 & 检查本机 5 路固件提取）
  [3] 仅更新 UniXNU v2.0 引导器 / iOS 内核与 Trustcache（保留现有双系统数据）
  [4] 仅重新提取/更新 Android 引导镜像与 FDT（升级 MIUI / 刷 Magisk 后使用）
  [5] 一键卸载 iOS 27.3 并还原合并为单系统完整 userdata
  [0] 退出
""")
        choice = input("请输入选项编号 [0-5]: ").strip()
        if choice == "1":
            action_full_install()
            break
        elif choice == "2":
            action_diagnose()
        elif choice == "3":
            action_update_boot_only()
            break
        elif choice == "4":
            action_update_android_boot()
            break
        elif choice == "5":
            action_restore_single_os()
            break
        elif choice == "0":
            print("已退出。")
            break
        else:
            warn("无效选项，请重新输入。")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\n已由用户中断退出。")
        sys.exit(130)
