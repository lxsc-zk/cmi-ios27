#!/usr/bin/env bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
if ! command -v python3 >/dev/null 2>&1; then
  echo "[错误] 未检测到 python3，请先安装："
  echo "  Ubuntu/Debian: sudo apt update && sudo apt install -y python3 adb zstd"
  echo "  Arch/Manjaro : sudo pacman -S --needed python android-tools zstd"
  echo "  Fedora       : sudo dnf install -y python3 android-tools zstd"
  exit 1
fi
exec python3 "$DIR/cmi_dualboot_installer.py" "$@"
