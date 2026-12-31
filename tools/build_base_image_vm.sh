#!/usr/bin/env bash
# Build compact (20 GB / 18.63 GiB) lossless privacy-free iOS 27.3 base APFS raw image
# using official macOS diskutil apfs resizeContainer + hdiutil convert -format UDSB (sparsebundle,
# only uses ~17 GiB on VM, zero 40 GiB preallocation!) -> direct band stream to zstd -9.

set -euo pipefail

VM_SSH="ssh -i $HOME/.ssh/polaris_vm -p 2222 mac@127.0.0.1"
OUT_ZST="/mnt/games/cmi-ios27/dualboot-pkg/payloads/cmi-ios27-base.img.zst"

if [ "${SKIP_SHRINK:-0}" != "1" ]; then
echo "[1/3] Cloning verified master sparseimage, stripping private firmware, and shrinking APFS to 20 GB..."
$VM_SSH 'bash -s' <<'REMOTE_EOF'
set -euo pipefail
SRC_IMG="/Users/mac/cmi/ios27/cmi-ios27-userdata.sparseimage"
WORK_IMG="/Users/mac/cmi/ios27/cmi-ios27-release-work.sparseimage"
MNT="/Volumes/iOS27_REL"

hdiutil detach "$MNT" 2>/dev/null || true
rm -rf "$WORK_IMG" /Users/mac/cmi/ios27/cmi-ios27-base.sparsebundle

cp "$SRC_IMG" "$WORK_IMG"
ATTACH_OUT="$(hdiutil attach -nobrowse -mountpoint "$MNT" "$WORK_IMG")"
echo "$ATTACH_OUT"
PHYS_DEV="$(echo "$ATTACH_OUT" | awk 'NR==1{print $1}')"
CONT_DEV="$(echo "$ATTACH_OUT" | awk '/EF57347C/{print $1}')"

rm -rf \
  "$MNT/private/var/local/firmware" \
  "$MNT/private/var/local/fw" \
  "$MNT/private/var/local/fw_sdx55m" \
  "$MNT/private/var/local/fw_adsp" \
  "$MNT/private/var/local/fw_slpi" \
  "$MNT/private/var/local/wifi_saved.txt" \
  "$MNT/private/var/local/.firstboot_done" \
  "$MNT/private/var/local/"*.log \
  "$MNT/private/var/local/"*.log.prev \
  "$MNT/private/var/local/"*.boot \
  "$MNT/private/var/local/gps_last_fix.txt" \
  "$MNT/private/var/local/sms_dedup.txt" \
  "$MNT/private/var/preferences/SystemConfiguration/com.apple.wifi.plist" \
  "$MNT/private/var/preferences/SystemConfiguration/com.apple.wifi-networks.plist" \
  2>/dev/null || true

mkdir -p \
  "$MNT/private/var/local/firmware/qca6390" \
  "$MNT/private/var/local/fw/bt" \
  "$MNT/private/var/local/fw_sdx55m" \
  "$MNT/private/var/local/fw_adsp" \
  "$MNT/private/var/local/fw_slpi"

diskutil apfs resizeContainer "$CONT_DEV" 20g
sync
hdiutil detach "$PHYS_DEV" -force >/dev/null 2>&1 || true
REMOTE_EOF
fi

echo "[2/3] Converting to UDSB sparsebundle (official hdiutil, low disk) & streaming 20 GB -> $OUT_ZST..."
$VM_SSH 'bash -s' <<'CONV_EOF'
set -euo pipefail
WORK_IMG="/Users/mac/cmi/ios27/cmi-ios27-release-work.sparseimage"
BUNDLE="/Users/mac/cmi/ios27/cmi-ios27-base.sparsebundle"
rm -rf "$BUNDLE"
hdiutil convert "$WORK_IMG" -format UDSB -o /Users/mac/cmi/ios27/cmi-ios27-base
rm -f "$WORK_IMG"
CONV_EOF

$VM_SSH 'python3 -u -' <<'PY_EOF' | zstd -9 -T0 -f -o "$OUT_ZST"
import os, plistlib, sys

bundle = "/Users/mac/cmi/ios27/cmi-ios27-base.sparsebundle"
info = plistlib.loads(open(os.path.join(bundle, "Info.plist"), "rb").read())
band_size = int(info["band-size"])
target_bytes = 20002635776  # 19076 MiB (> 19,999,997,952 shrunk APFS container)
num_bands = (target_bytes + band_size - 1) // band_size

b0_path = os.path.join(bundle, "bands", "0")
with open(b0_path, "rb") as f:
    head = f.read(64)
assert head[32:36] == b"NXSB", f"Bad APFS magic in band 0: {head[32:36]!r}"

zeros = b"\x00" * band_size
out = sys.stdout.buffer
for i in range(num_bands):
    bp = os.path.join(bundle, "bands", f"{i:x}")
    if os.path.exists(bp):
        with open(bp, "rb") as f:
            data = f.read()
        if len(data) < band_size:
            data += b"\x00" * (band_size - len(data))
        out.write(data[:band_size])
    else:
        out.write(zeros)
out.flush()
PY_EOF
$VM_SSH "rm -rf /Users/mac/cmi/ios27/cmi-ios27-base.sparsebundle"

ZST_BYTES="$(stat -c%s "$OUT_ZST")"
[ "$ZST_BYTES" -gt 5368709120 ] || { echo "ERROR: $OUT_ZST too small ($ZST_BYTES bytes)!"; exit 1; }

echo "[3/3] Updating payloads/manifest.sha256..."
cd /mnt/games/cmi-ios27/dualboot-pkg/payloads && sha256sum \
  cmi-ios27-base.img.zst \
  boot-cmi.img \
  esp/EFI/BOOT/BOOTAA64.EFI \
  esp/EFI/UniXNU/unixnu.toml \
  esp/EFI/UniXNU/Payloads/DarwinBoot.efi \
  esp/EFI/UniXNU/Payloads/kernel.macho \
  esp/EFI/UniXNU/Payloads/kernel.macho.adt \
  esp/EFI/UniXNU/Payloads/kernel.macho.trustcache \
  > manifest.sha256

ls -lh "$OUT_ZST"
cat /mnt/games/cmi-ios27/dualboot-pkg/payloads/manifest.sha256
