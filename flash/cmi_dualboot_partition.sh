#!/system/bin/sh
# 小米 10 Pro (cmi / SM8250) 双系统动态分区与安全格式化工具
# 自动检测 LUN0 GPT userdata 起止扇区，按 4 MiB 对齐平分为 Android userdata + iOS ios27，
# 并以预留 16 KiB 加密尾 + 清理 /metadata FBE 残留方式格式化，根治 MIUI 第二屏卡死。
#
# 用法（在 TWRP Recovery 中通过 adb shell 运行）：
#   sh cmi_dualboot_partition.sh --plan         # 只读预览 50/50 划分方案
#   sh cmi_dualboot_partition.sh --apply        # 执行 50/50 划分与安全格式化
#   sh cmi_dualboot_partition.sh --format-only  # 重启 Recovery 刷新分区表后执行格式化与校验
#   sh cmi_dualboot_partition.sh --restore      # 卸载 ios27 并还原合并为单一完整 userdata

set -eu

MODE="${1:---plan}"
DISK="/dev/block/sda"
ALIGN_SECT=1024   # 4 MiB 对齐（1024 * 4096 B）

log()  { echo "[分区工具] $*"; }
die()  { echo "[分区工具] 错误: $*" >&2; exit 1; }

command -v sgdisk >/dev/null 2>&1 || die "当前 Recovery 缺少 sgdisk 工具"

get_part_info() {
  local name="$1"
  sgdisk --print "$DISK" | awk -v n="$name" '$NF == n { print $1, $2, $3; exit }'
}

UD_INFO="$(get_part_info userdata)"
IOS_INFO="$(get_part_info ios27)"

[ -n "$UD_INFO" ] || die "在 $DISK 上未找到 userdata 分区"

UD_NUM="$(echo "$UD_INFO" | awk '{print $1}')"
UD_START="$(echo "$UD_INFO" | awk '{print $2}')"
UD_END="$(echo "$UD_INFO" | awk '{print $3}')"

if [ -n "$IOS_INFO" ]; then
  IOS_NUM="$(echo "$IOS_INFO" | awk '{print $1}')"
  IOS_START="$(echo "$IOS_INFO" | awk '{print $2}')"
  IOS_END="$(echo "$IOS_INFO" | awk '{print $3}')"
  TOTAL_END="$IOS_END"
  log "检测到现有双系统分区布局："
  log "  Android userdata (#$UD_NUM): LBA $UD_START .. $UD_END ($(( (UD_END - UD_START + 1) * 4 / 1024 )) MiB)"
  log "  iOS 27  ios27    (#$IOS_NUM): LBA $IOS_START .. $IOS_END ($(( (IOS_END - IOS_START + 1) * 4 / 1024 )) MiB)"
else
  IOS_NUM=""
  TOTAL_END="$UD_END"
  log "检测到原厂单系统分区布局："
  log "  Android userdata (#$UD_NUM): LBA $UD_START .. $UD_END ($(( (UD_END - UD_START + 1) * 4 / 1024 )) MiB)"
fi

TOTAL_SECTS=$(( TOTAL_END - UD_START + 1 ))
TOTAL_MIB=$(( TOTAL_SECTS * 4 / 1024 ))
HALF_SECTS=$(( (TOTAL_SECTS / 2 / ALIGN_SECT) * ALIGN_SECT ))

NEW_UD_START="$UD_START"
NEW_UD_END=$(( NEW_UD_START + HALF_SECTS - 1 ))
NEW_IOS_START=$(( NEW_UD_END + 1 ))
NEW_IOS_END="$TOTAL_END"

NEW_UD_MIB=$(( (NEW_UD_END - NEW_UD_START + 1) * 4 / 1024 ))
NEW_IOS_MIB=$(( (NEW_IOS_END - NEW_IOS_START + 1) * 4 / 1024 ))

[ "$NEW_IOS_MIB" -ge 24576 ] || die "分配给 ios27 的空间过小（${NEW_IOS_MIB} MiB，至少需要 24 GiB）"

log "规划 50/50 均分方案（总计 ${TOTAL_MIB} MiB，4 MiB 扇区对齐）："
log "  Android userdata (#$UD_NUM): LBA $NEW_UD_START .. $NEW_UD_END (${NEW_UD_MIB} MiB / $(( NEW_UD_MIB / 1024 )) GiB)"
log "  iOS 27  ios27    (#$((UD_NUM + 1))): LBA $NEW_IOS_START .. $NEW_IOS_END (${NEW_IOS_MIB} MiB / $(( NEW_IOS_MIB / 1024 )) GiB)"

if [ "$MODE" = "--plan" ]; then
  log "分区预览完成（未修改任何分区）。"
  exit 0
fi

unmount_all_data() {
  for mp in /data /sdcard /metadata /mnt/vendor/metadata /mnt/vendor/persist /persist /cache /cust /tmp/esp; do
    umount -f "$mp" 2>/dev/null || true
  done
}

verify_part_size_4k() {
  local dev="$1" want_4k="$2"
  local got_512 got_4k
  got_512="$(blockdev --getsz "$dev" 2>/dev/null || echo 0)"
  got_4k="$(awk -v s="$got_512" 'BEGIN { printf "%.0f", int(s / 8) }')"
  log "内核上报 $dev 大小为 ${got_4k} 个 4K 块（期望 ${want_4k}）"
  [ "$got_4k" = "$want_4k" ]
}

format_android_userdata_safe() {
  local want_4k="$1"
  local ud_dev="/dev/block/sda${UD_NUM}"
  [ -b "$ud_dev" ] || ud_dev="/dev/block/by-name/userdata"
  [ -b "$ud_dev" ] || die "分区后未找到 userdata 块设备"

  if ! verify_part_size_4k "$ud_dev" "$want_4k"; then
    log "内核仍缓存旧分区表，需重启一次 Recovery 使新分区表生效（返回码 42）。"
    exit 42
  fi

  local ud_512 ud_4k_total ud_4k_blocks ud_mib tail_seek
  ud_512="$(blockdev --getsz "$ud_dev")"
  ud_4k_total="$(awk -v s="$ud_512" 'BEGIN { printf "%.0f", int(s / 8) }')"
  ud_4k_blocks="$(awk -v b="$ud_4k_total" 'BEGIN { printf "%.0f", b - 4 }')"   # 预留 16 KiB 加密尾
  ud_mib="$(awk -v b="$ud_4k_total" 'BEGIN { printf "%.0f", int(b / 256) }')"
  tail_seek="$(awk -v b="$ud_4k_total" 'BEGIN { printf "%.0f", b - 16 }')"

  log "正在清理 $ud_dev 首尾旧超级块（总计 ${ud_mib} MiB，${ud_4k_total} 个 4K 块）..."
  dd if=/dev/zero of="$ud_dev" bs=1048576 count=16 2>/dev/null || true
  dd if=/dev/zero of="$ud_dev" bs=4096 seek="$tail_seek" count=16 2>/dev/null || true

  local fs_type="f2fs"
  for fstab in /vendor/etc/fstab.qcom /odm/etc/fstab.qcom /etc/recovery.fstab; do
    if [ -f "$fstab" ]; then
      if grep -E '[[:space:]]/data[[:space:]]+ext4' "$fstab" >/dev/null 2>&1; then
        fs_type="ext4"
        break
      elif grep -E '[[:space:]]/data[[:space:]]+f2fs' "$fstab" >/dev/null 2>&1; then
        fs_type="f2fs"
        break
      fi
    fi
  done

  log "正在将 $ud_dev 格式化为 $fs_type（预留 16 KiB 加密尾，4K 块数=${ud_4k_blocks}）..."
  if [ "$fs_type" = "f2fs" ] && command -v make_f2fs >/dev/null 2>&1; then
    make_f2fs -f -d1 -O encrypt -O quota -O verity -w 4096 "$ud_dev" "$ud_4k_blocks" >/dev/null 2>&1 \
      || make_f2fs -f -O encrypt,quota -w 4096 "$ud_dev" "$ud_4k_blocks" >/dev/null 2>&1 \
      || die "make_f2fs 格式化失败"
  elif command -v mke2fs >/dev/null 2>&1; then
    mke2fs -F -t ext4 -b 4096 -O encrypt,quota "$ud_dev" "$ud_4k_blocks" >/dev/null 2>&1 || die "mke2fs 格式化失败"
  else
    die "当前 Recovery 缺少 make_f2fs 与 mke2fs 工具"
  fi

  if [ -b /dev/block/by-name/metadata ]; then
    log "正在清理 /metadata FBE 加密残留（防 MIUI 第二屏卡死）..."
    umount -f /metadata 2>/dev/null || true
    umount -f /tmp/meta_clean 2>/dev/null || true
    mkdir -p /tmp/meta_clean
    if mount -t ext4 /dev/block/by-name/metadata /tmp/meta_clean 2>/dev/null; then
      rm -rf /tmp/meta_clean/vold /tmp/meta_clean/fbe /tmp/meta_clean/keymaster /tmp/meta_clean/gsi 2>/dev/null || true
      sync
      umount /tmp/meta_clean 2>/dev/null || true
    else
      log "警告：挂载 /metadata (ext4) 失败，跳过残留清理。"
    fi
  fi
  sync
  log "Android userdata 安全格式化完成。"
}

if [ "$MODE" = "--restore" ]; then
  unmount_all_data
  log "正在还原合并为单一完整 userdata（LBA $UD_START .. $TOTAL_END）..."
  sgdisk --backup=/tmp/sda_gpt_before_restore.bin "$DISK" >/dev/null 2>&1 || true
  [ -n "$IOS_NUM" ] && sgdisk --delete="$IOS_NUM" "$DISK" >/dev/null 2>&1
  sgdisk --delete="$UD_NUM" "$DISK" >/dev/null 2>&1
  sgdisk --new="${UD_NUM}:${UD_START}:${TOTAL_END}" --change-name="${UD_NUM}:userdata" --typecode="${UD_NUM}:1B81E7E6-F50D-419B-A739-2AEEF8DA3335" "$DISK" >/dev/null 2>&1
  blockdev --rereadpt "$DISK" 2>/dev/null || true
  sleep 2
  format_android_userdata_safe "$TOTAL_SECTS"
  log "单系统完整 userdata 还原完成。"
  exit 0
fi

if [ "$MODE" = "--apply" ]; then
  unmount_all_data
  log "正在备份原分区表至 /tmp/sda_gpt_orig.bin..."
  sgdisk --backup=/tmp/sda_gpt_orig.bin "$DISK" >/dev/null 2>&1 || true

  if [ -n "$IOS_NUM" ]; then
    log "正在移除旧 ios27 分区 (#$IOS_NUM)..."
    sgdisk --delete="$IOS_NUM" "$DISK" >/dev/null 2>&1
  fi
  sgdisk --delete="$UD_NUM" "$DISK" >/dev/null 2>&1

  NEW_IOS_NUM=$(( UD_NUM + 1 ))
  log "正在写入新 GPT 分区：Android userdata (#$UD_NUM) 与 iOS ios27 (#$NEW_IOS_NUM)..."
  sgdisk \
    --new="${UD_NUM}:${NEW_UD_START}:${NEW_UD_END}" \
    --change-name="${UD_NUM}:userdata" \
    --typecode="${UD_NUM}:1B81E7E6-F50D-419B-A739-2AEEF8DA3335" \
    --new="${NEW_IOS_NUM}:${NEW_IOS_START}:${NEW_IOS_END}" \
    --change-name="${NEW_IOS_NUM}:ios27" \
    --typecode="${NEW_IOS_NUM}:7C3457EF-0000-11AA-AA11-00306543ECAC" \
    "$DISK" >/dev/null 2>&1

  blockdev --rereadpt "$DISK" 2>/dev/null || true
  sleep 2

  NEW_UD_4K=$(( NEW_UD_END - NEW_UD_START + 1 ))
  NEW_IOS_4K=$(( NEW_IOS_END - NEW_IOS_START + 1 ))
  format_android_userdata_safe "$NEW_UD_4K"
  verify_part_size_4k "/dev/block/sda${NEW_IOS_NUM}" "$NEW_IOS_4K" || exit 42
  log "双系统 50/50 动态分区与格式化全部完成。"
  exit 0
fi

if [ "$MODE" = "--format-only" ]; then
  unmount_all_data
  [ -n "$IOS_NUM" ] || die "GPT 中未找到 ios27 分区"
  CUR_UD_4K=$(( UD_END - UD_START + 1 ))
  CUR_IOS_4K=$(( IOS_END - IOS_START + 1 ))
  format_android_userdata_safe "$CUR_UD_4K"
  verify_part_size_4k "/dev/block/sda${IOS_NUM}" "$CUR_IOS_4K" || die "重启后 ios27 大小仍与 GPT 不符"
  log "新分区表校验与 Android userdata 安全格式化完成。"
  exit 0
fi

die "未知参数: $MODE（仅支持 --plan / --apply / --format-only / --restore）"
