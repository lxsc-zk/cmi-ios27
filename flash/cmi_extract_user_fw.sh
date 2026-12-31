#!/system/bin/sh
# 小米 10 Pro (cmi / SM8250) 本机隐私无关固件与原厂引导提取工具
# 在用户手机 TWRP Recovery 中现场提取：
#   1. 用户本机原厂 Android boot.img 与实时设备树 /sys/firmware/fdt -> ESP Payloads/
#   2. 用户本机 5 路固件（Wi-Fi + 本机 MAC、蓝牙、5G 基带 + 本机 IMEI EFS、ADSP、SLPI + 校准）
#      打包为 /tmp/cmi_user_fw.tar，并写入 ios27 末尾 256 MiB 暂存槽供首次进 iOS 自动导入。

set -eu

STAGE_ESP=0
STAGE_TAIL=0
for arg in "$@"; do
  case "$arg" in
    --stage-esp)      STAGE_ESP=1 ;;
    --stage-ios-tail) STAGE_TAIL=1 ;;
  esac
done

WORK="/tmp/cmi_fw_stage"
OUT_TAR="/tmp/cmi_user_fw.tar"

log()  { echo "[固件提取] $*"; }
warn() { echo "[固件提取] 警告: $*"; }
die()  { echo "[固件提取] 错误: $*" >&2; exit 1; }

rm -rf "$WORK" "$OUT_TAR"
mkdir -p "$WORK/firmware/qca6390" "$WORK/fw/bt" "$WORK/fw_sdx55m" "$WORK/fw_adsp" "$WORK/fw_slpi"

mount_ro_fs() {
  local dev="$1" mp="$2" fstype="$3"
  mkdir -p "$mp"
  if ! mount | grep -q " $mp "; then
    mount -t "$fstype" -o ro "$dev" "$mp" 2>/dev/null || true
  fi
}

[ -b /dev/block/by-name/bluetooth ] && mount_ro_fs /dev/block/by-name/bluetooth /tmp/mnt_bt vfat
[ -b /dev/block/by-name/modem ]     && [ ! -d /vendor/firmware_mnt/image ] && mount_ro_fs /dev/block/by-name/modem /tmp/mnt_modem vfat
[ -b /dev/block/by-name/persist ]   && [ ! -d /mnt/vendor/persist/sensors ] && mount_ro_fs /dev/block/by-name/persist /tmp/mnt_persist ext4

MODEM_IMG="/vendor/firmware_mnt/image"
[ -d "$MODEM_IMG" ] || MODEM_IMG="/firmware/image"
[ -d "$MODEM_IMG" ] || MODEM_IMG="/tmp/mnt_modem/image"
BT_IMG="/tmp/mnt_bt/image"
[ -d "$BT_IMG" ] || BT_IMG="/vendor/bt_firmware/image"
VENDOR_DIR="/vendor"
PERSIST_DIR="/mnt/vendor/persist"
[ -d "$PERSIST_DIR/sensors" ] || PERSIST_DIR="/tmp/mnt_persist"

log "1/5 正在提取 QCA6390 Wi-Fi 固件与本机 wlan_mac.bin..."
if [ -d "$MODEM_IMG/qca6390" ]; then
  cp -rf "$MODEM_IMG/qca6390/." "$WORK/firmware/qca6390/" 2>/dev/null || true
fi
if [ ! -f "$WORK/firmware/qca6390/bdwlan.elf" ]; then
  for cand in "$WORK/firmware/qca6390/bd_j1_b.elf" "$WORK/firmware/qca6390/bdwlan.e0c" "$WORK/firmware/qca6390/bdwlan.e01"; do
    if [ -f "$cand" ]; then
      cp -f "$cand" "$WORK/firmware/qca6390/bdwlan.elf"
      break
    fi
  done
fi
for macp in "$PERSIST_DIR/wlan_mac.bin" "$VENDOR_DIR/firmware/wlan/qca_cld/wlan_mac.bin"; do
  if [ -f "$macp" ]; then
    cp -f "$macp" "$WORK/firmware/qca6390/wlan_mac.bin"
    log "    已提取本机 MAC 地址文件: $macp"
    break
  fi
done
log "    Wi-Fi 固件提取完成，共 $(ls "$WORK/firmware/qca6390" | wc -l) 个文件"

log "2/5 正在提取 QCA6390 蓝牙固件..."
if [ -d "$BT_IMG" ]; then
  cp -rf "$BT_IMG/." "$WORK/fw/bt/" 2>/dev/null || true
fi
[ -f "$PERSIST_DIR/bluetooth/.bt_nv.bin" ] && cp -f "$PERSIST_DIR/bluetooth/.bt_nv.bin" "$WORK/fw/bt/bt_nv.bin" 2>/dev/null || true
log "    蓝牙固件提取完成，共 $(ls "$WORK/fw/bt" | wc -l) 个文件"

log "3/5 正在提取 SDX55M 5G 基带固件与本机 EFS (mdm1m9kefs1..3)..."
if [ -d "$MODEM_IMG/sdx55m" ]; then
  cp -rf "$MODEM_IMG/sdx55m/." "$WORK/fw_sdx55m/" 2>/dev/null || true
fi
for pair in "mdm1m9kefs1:efs1.img" "mdm1m9kefs2:efs2.img" "mdm1m9kefs3:efs3.img" "mdm1m9kefsc:efsc.img"; do
  part="${pair%%:*}"
  out="${pair##*:}"
  if [ -b "/dev/block/by-name/$part" ]; then
    dd if="/dev/block/by-name/$part" of="$WORK/fw_sdx55m/$out" bs=1048576 2>/dev/null || warn "读取 $part 失败"
    log "    已提取 $part -> $out ($(stat -c%s "$WORK/fw_sdx55m/$out" 2>/dev/null || echo ?) 字节)"
  else
    warn "未找到基带 EFS 分区 /dev/block/by-name/$part"
  fi
done
if [ -b /dev/block/by-name/mdmddr ]; then
  dd if=/dev/block/by-name/mdmddr of="$WORK/fw_sdx55m/mdmddr.img" bs=1048576 count=1 2>/dev/null || true
elif [ ! -f "$WORK/fw_sdx55m/mdmddr.img" ]; then
  dd if=/dev/zero of="$WORK/fw_sdx55m/mdmddr.img" bs=1048576 count=1 2>/dev/null || true
fi
log "    5G 基带固件提取完成，共 $(ls "$WORK/fw_sdx55m" | wc -l) 个文件"

log "4/5 正在提取 ADSP 音频固件..."
for p in "$MODEM_IMG"/adsp.* "$MODEM_IMG"/adspr.jsn "$MODEM_IMG"/adspua.jsn "$MODEM_IMG"/adsp_dtb.*; do
  [ -f "$p" ] && cp -f "$p" "$WORK/fw_adsp/" 2>/dev/null || true
done
log "    ADSP 固件提取完成，共 $(ls "$WORK/fw_adsp" | wc -l) 个文件"

log "5/5 正在提取 SLPI 传感器固件与本机 persist 校准数据..."
for p in "$MODEM_IMG"/slpi.* "$MODEM_IMG"/slpir.jsn "$MODEM_IMG"/slpius.jsn; do
  [ -f "$p" ] && cp -f "$p" "$WORK/fw_slpi/" 2>/dev/null || true
done
if [ -d "$PERSIST_DIR/sensors/registry/registry" ]; then
  cp -f "$PERSIST_DIR/sensors/registry/registry/"* "$WORK/fw_slpi/" 2>/dev/null || true
elif [ -d "$PERSIST_DIR/sensors" ]; then
  find "$PERSIST_DIR/sensors" -type f -exec cp -f {} "$WORK/fw_slpi/" \; 2>/dev/null || true
fi
for sdir in "$VENDOR_DIR/etc/sensors/config" "$VENDOR_DIR/etc/sensors/proto"; do
  [ -d "$sdir" ] && cp -f "$sdir/"* "$WORK/fw_slpi/" 2>/dev/null || true
done
if [ -f "$VENDOR_DIR/etc/sensors/sns_reg_config" ]; then
  cp -f "$VENDOR_DIR/etc/sensors/sns_reg_config" "$WORK/fw_slpi/sns_reg_config.ini"
fi
log "    SLPI 传感器固件提取完成，共 $(ls "$WORK/fw_slpi" | wc -l) 个文件"

tar -cf "$OUT_TAR" -C "$WORK" .
TAR_SIZE="$(stat -c%s "$OUT_TAR")"
log "本机固件归档完成：$(( TAR_SIZE / 1048576 )) MiB（$TAR_SIZE 字节）"

if [ "$STAGE_ESP" = "1" ]; then
  umount /cache 2>/dev/null || true
  umount /tmp/esp 2>/dev/null || true
  mkdir -p /tmp/esp
  if ! mount -t vfat /dev/block/sda29 /tmp/esp 2>/dev/null; then
    log "检测到 sda29 为原厂非 FAT 分区 (ext4 /cache)，正在使用原生 mkfs.fat 格式化为 UNIXNU_ESP..."
    MKFS=$(command -v mkfs.fat 2>/dev/null || command -v mkfs.vfat 2>/dev/null || echo /sbin/mkfs.fat)
    "$MKFS" -n UNIXNU_ESP /dev/block/sda29 || die "格式化 sda29 为 FAT ESP 失败"
    sync
    mount -t vfat /dev/block/sda29 /tmp/esp || die "挂载格式化后的 sda29 ESP 分区失败"
  fi
  mkdir -p /tmp/esp/EFI/UniXNU/Payloads

  dd if=/dev/block/by-name/boot of=/tmp/boot_probe.img bs=4096 count=1 2>/dev/null || true
  BOOT_KSZ=$(od -An -t u4 -j 8 -N 4 /tmp/boot_probe.img 2>/dev/null | tr -d ' \t\n')
  BOOT_RSZ=$(od -An -t u4 -j 16 -N 4 /tmp/boot_probe.img 2>/dev/null | tr -d ' \t\n')
  [ -n "$BOOT_KSZ" ] || BOOT_KSZ=0
  [ -n "$BOOT_RSZ" ] || BOOT_RSZ=0
  if [ "$BOOT_KSZ" -lt 5000000 ] || [ "$BOOT_RSZ" -lt 1024 ]; then
    log "当前 boot 分区是 Mu-Silicium UEFI (ksz=${BOOT_KSZ}, rsz=${BOOT_RSZ})，保留 ESP 内已有原厂 android_boot.img。"
  else
    log "正在提取本机原厂 Android boot.img (ksz=${BOOT_KSZ}, rsz=${BOOT_RSZ}) 至 ESP..."
    dd if=/dev/block/by-name/boot of=/tmp/esp/EFI/UniXNU/Payloads/android_boot.img bs=1048576 count=64 2>/dev/null
  fi
  rm -f /tmp/boot_probe.img

  if [ -f /sys/firmware/fdt ]; then
    cp -f /sys/firmware/fdt /tmp/esp/EFI/UniXNU/Payloads/android.dtb
    log "已采集本机实时设备树 -> ESP Payloads/android.dtb（$(stat -c%s /tmp/esp/EFI/UniXNU/Payloads/android.dtb) 字节）"
  fi
  sync
  umount /tmp/esp
fi

if [ "$STAGE_TAIL" = "1" ]; then
  IOS_DEV="/dev/block/by-name/ios27"
  [ -b "$IOS_DEV" ] || die "未找到 $IOS_DEV，请先完成双系统分区"
  IOS_512_SECTS="$(blockdev --getsz "$IOS_DEV")"
  IOS_4K_BLOCKS="$(awk -v s="$IOS_512_SECTS" 'BEGIN { printf "%.0f", int(s / 8) }')"
  SLOT_4K_BLOCKS=65536   # 末尾 256 MiB
  SLOT_BYTES=$(( 256 * 1024 * 1024 ))
  [ "$IOS_4K_BLOCKS" -ge 6291456 ] || die "ios27 分区过小（${IOS_4K_BLOCKS} 个 4K 块，至少需 24 GiB）"
  [ "$TAR_SIZE" -lt $(( SLOT_BYTES - 4096 )) ] || die "固件归档（$TAR_SIZE 字节）超出 256 MiB 暂存槽"

  SLOT_OFF_4K="$(awk -v b="$IOS_4K_BLOCKS" -v sl="$SLOT_4K_BLOCKS" 'BEGIN { printf "%.0f", b - sl }')"
  python3 -c "
import struct
hdr = b'CMIUSERFW0000001' + struct.pack('<Q', $TAR_SIZE)
hdr = hdr.ljust(4096, b'\x00')
open('/tmp/fw_hdr.bin', 'wb').write(hdr)
" 2>/dev/null || {
    printf 'CMIUSERFW0000001' > /tmp/fw_hdr.bin
    local s="$TAR_SIZE" i=0
    while [ "$i" -lt 8 ]; do
      printf "\\$(printf '%03o' $(( s & 255 )))" >> /tmp/fw_hdr.bin
      s=$(( s >> 8 ))
      i=$(( i + 1 ))
    done
    dd if=/dev/zero bs=1 count=4072 >> /tmp/fw_hdr.bin 2>/dev/null
  }

  SLOT_DATA_4K="$(awk -v o="$SLOT_OFF_4K" 'BEGIN { printf "%.0f", o + 1 }')"
  log "正在将本机固件写入 ios27 末尾 256 MiB 暂存槽（4K 块偏移 ${SLOT_OFF_4K} / 总计 ${IOS_4K_BLOCKS}）..."
  dd if=/tmp/fw_hdr.bin of="$IOS_DEV" bs=4096 seek="$SLOT_OFF_4K" count=1 conv=notrunc 2>/dev/null
  dd if="$OUT_TAR" of="$IOS_DEV" bs=4096 seek="$SLOT_DATA_4K" conv=notrunc 2>/dev/null
  rm -f /tmp/fw_hdr.bin
  sync
  log "已将 $TAR_SIZE 字节本机固件写入暂存槽，等待首次进入 iOS 自动导入。"
fi

for mp in /tmp/mnt_modem /tmp/mnt_bt /tmp/mnt_dsp /tmp/mnt_persist /tmp/mnt_vendor; do
  umount "$mp" 2>/dev/null || true
done
rm -rf "$WORK"
log "本机固件提取全部完成。"
