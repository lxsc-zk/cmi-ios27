#!/bin/bash
# Fully automated build (optional) -> prelink -> reboot iOS -> Recovery -> flash sda29 -> fastboot boot -> wait xferd
set -euo pipefail

DO_BUILD="${DO_BUILD:-1}"
DO_ADT="${DO_ADT:-0}"
DO_TC="${DO_TC:-0}"
WAIT_XFERD="${WAIT_XFERD:-1}"
VM_SSH="ssh -i $HOME/.ssh/polaris_vm -p 2222 mac@127.0.0.1"
VM_SCP="scp -i $HOME/.ssh/polaris_vm -P 2222"
OUT_MACHO="/mnt/games/cmi-ios27/out/kernel-cmi27.macho"
OUT_ADT="/mnt/games/cmi-ios27/out/cmi_1080x2340.adt"
OUT_TC="/mnt/games/cmi-ios27/out/cmi27-trust.bundle"
BOOT_IMG="/mnt/games/cmi-ios27/out/boot-cmi.img"

if [ "$DO_BUILD" = "1" ]; then
  echo "[1/5] Building XNU on macOS VM..."
  $VM_SSH "rm -f /Users/mac/cmi/ios27/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf && bash /Users/mac/cmi/ios27/build_cmi27.sh"
  echo "[2/5] Syncing unstripped kernel & prelinking..."
  $VM_SCP "mac@127.0.0.1:/Users/mac/cmi/ios27/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf" /mnt/games/cmi-ios27/work/mach.cmi27.unstripped
  python3 /mnt/games/cmi-ios27/tools/emit_prelink_cmi.py --allow-unresolved | tail -n 8
  cp -f "$OUT_MACHO" /mnt/games/cmi-ios27/out/cmi-esp-tree/EFI/UniXNU/Payloads/kernel.macho
fi

WANT_SHA="$(sha256sum "$OUT_MACHO" | awk '{print $1}')"
echo "[3/5] Kernel SHA256: $WANT_SHA"

# If phone is currently in iOS (xferd reachable) and NOT in recovery, trigger automated reboot to Recovery
if ! adb devices 2>/dev/null | grep -qE $'\trecovery$'; then
  if lsusb | grep -qi '05ac:12a8'; then
    echo "      Device is in iOS 27.3 — sending sync + reboot (UDP 5141)..."
    IF=$(ip -o link show | awk -F': ' '{print $2}' | grep -E '^(enx|usb|eth|enp0s)' | grep -v '^enp46s0$' | head -n1 || true)
    if [ -n "$IF" ]; then
      echo 123456 | sudo -S ip link set "$IF" up 2>/dev/null || true
      if ! ip -o addr show dev "$IF" 2>/dev/null | grep -q '192.168.7.1/'; then
        echo 123456 | sudo -S ip addr replace 192.168.7.1/24 dev "$IF" 2>/dev/null || true
      fi
    fi
    ping -c 1 -W 1 192.168.7.2 >/dev/null 2>&1 || true
    python3 -c 'import socket,time; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); [s.sendto(b"reboot",("192.168.7.2",5141)) or time.sleep(0.2) for _ in range(3)]' 2>/dev/null || true
  elif adb devices 2>/dev/null | grep -qE $'\tdevice$'; then
    echo "      Device is in Android — running adb reboot recovery..."
    adb reboot recovery || true
  elif ping -c 1 -W 1 192.168.5.7 >/dev/null 2>&1; then
    echo "      Device is reachable over Wi-Fi (192.168.5.7) — sending reboot (UDP 5141)..."
    python3 -c 'import socket,time; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); [s.sendto(b"reboot",("192.168.5.7",5141)) or time.sleep(0.2) for _ in range(3)]' 2>/dev/null || true
  fi
fi

echo "      Waiting for Recovery..."
adb wait-for-recovery
sleep 2

echo "[4/5] Flashing kernel.macho to sda29 ESP..."
adb shell "umount /cache 2>/dev/null || true; umount /tmp/esp 2>/dev/null || true; mkdir -p /tmp/esp && mount -t vfat /dev/block/sda29 /tmp/esp"
adb push "$OUT_MACHO" /tmp/esp/EFI/UniXNU/Payloads/kernel.macho
if [ "$DO_ADT" = "1" ]; then
  adb push "$OUT_ADT" /tmp/esp/EFI/UniXNU/Payloads/kernel.macho.adt
fi
if [ "$DO_TC" = "1" ]; then
  adb push "$OUT_TC" /tmp/esp/EFI/UniXNU/Payloads/kernel.macho.trustcache
fi
GOT_SHA="$(adb shell "sync && sha256sum /tmp/esp/EFI/UniXNU/Payloads/kernel.macho" | awk '{print $1}' | tr -d '\r')"
adb shell "umount /tmp/esp && sync"
echo "      Verified SHA256: $GOT_SHA"
[ "$GOT_SHA" = "$WANT_SHA" ] || { echo "ERROR: SHA256 mismatch!"; exit 1; }

echo "[5/5] Rebooting to bootloader & fastboot booting iOS 27.3..."
adb reboot bootloader
sleep 6
echo 123456 | sudo -S fastboot boot "$BOOT_IMG"

if [ "$WAIT_XFERD" = "1" ]; then
  echo "      Waiting for USB network & polaris-xferd..."
  for i in $(seq 1 35); do
    IF=$(ip -o link show | awk -F': ' '{print $2}' | grep -E '^(enx|usb|eth|enp0s)' | grep -v '^enp46s0$' | head -n1 || true)
    if [ -n "$IF" ]; then
      echo 123456 | sudo -S ip link set "$IF" up
      echo 123456 | sudo -S ip addr replace 192.168.7.1/24 dev "$IF"
      echo "      IF=$IF ready"
      break
    fi
    sleep 1
  done
  for i in $(seq 1 45); do
    if echo "PING" | nc -w 1 192.168.7.2 2222 2>/dev/null | grep -q "PONG"; then
      echo "      xferd READY!"
      exit 0
    fi
    sleep 1
  done
  echo "      WARNING: timeout waiting for xferd"
  exit 2
fi
