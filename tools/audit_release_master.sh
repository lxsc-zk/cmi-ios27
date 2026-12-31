#!/usr/bin/env bash
# Xiaomi Mi 10 Pro (cmi) iOS 27.3 — 母盘 / 通刷包隐私脱敏与公共层完整性审计门禁
#
# 用法：
#   1. 只读审计默认 VM 母盘（安全，不修改镜像）：
#        bash /mnt/games/cmi-ios27/tools/audit_release_master.sh --check
#   2. 只读审计指定通刷包副本：
#        bash /mnt/games/cmi-ios27/tools/audit_release_master.sh --check /Users/mac/cmi/ios27/release-copy.sparseimage
#   3. 对通刷包副本执行一键脱敏清洗 + 自动复审：
#        bash /mnt/games/cmi-ios27/tools/audit_release_master.sh --clean /Users/mac/cmi/ios27/release-copy.sparseimage
#
# 可选环境变量：
#   SENSITIVE_PATTERNS="20279769452|b8c4b96c|Redmi_4034"   # 追加自定义个人敏感特征（正则）

set -euo pipefail

MODE="check"
DEFAULT_IMG="/Users/mac/cmi/ios27/cmi-ios27-userdata.sparseimage"
TARGET_IMG="$DEFAULT_IMG"
ALLOW_MASTER=0
VM_SSH="ssh -i $HOME/.ssh/polaris_vm -p 2222 mac@127.0.0.1"
SENSITIVE_PATTERNS="${SENSITIVE_PATTERNS:-20279769452|b8c4b96c|Redmi_4034}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --check) MODE="check"; shift ;;
        --clean) MODE="clean"; shift ;;
        --allow-master) ALLOW_MASTER=1; shift ;;
        -h|--help)
            sed -n '2,15p' "$0"
            exit 0
            ;;
        *) TARGET_IMG="$1"; shift ;;
    esac
done

if [[ "$MODE" == "clean" && "$TARGET_IMG" == "$DEFAULT_IMG" && "$ALLOW_MASTER" -ne 1 ]]; then
    echo "[ERROR] 为防止误操作，--clean 默认禁止直接修改原始母盘 $DEFAULT_IMG"
    echo "        请先在 VM 中复制出通刷包副本再执行 --clean，或显式加 --allow-master。"
    exit 2
fi

echo "=== CMI iOS 27.3 镜像脱敏审计门禁 ==="
echo "模式: $MODE | 目标镜像 (VM): $TARGET_IMG"

Q_MODE=$(printf '%q' "$MODE")
Q_IMG=$(printf '%q' "$TARGET_IMG")
Q_PAT=$(printf '%q' "$SENSITIVE_PATTERNS")
$VM_SSH "bash -s -- $Q_MODE $Q_IMG $Q_PAT" <<'REMOTE_EOF'
set -euo pipefail

MODE="$1"
IMG="$2"
PATTERNS="$3"

if [[ ! -e "$IMG" ]]; then
    echo "[FAIL] 镜像不存在: $IMG"
    exit 1
fi

ATTACH_ARGS="-nobrowse"
if [[ "$MODE" == "check" ]]; then
    ATTACH_ARGS="-nobrowse -readonly"
fi

echo "[*] 正在挂载镜像 ($ATTACH_ARGS)..."
MNT=$(hdiutil attach $ATTACH_ARGS "$IMG" | awk '/\/Volumes\//{for(i=1;i<=NF;i++) if($i ~ /^\/Volumes\//){sub(/^.*\/Volumes\//, "/Volumes/", $0); print; exit}}')
if [[ -z "$MNT" || ! -d "$MNT" ]]; then
    echo "[FAIL] 镜像挂载失败"
    exit 1
fi

cleanup() {
    sync || true
    hdiutil detach "$MNT" >/dev/null 2>&1 || hdiutil detach -force "$MNT" >/dev/null 2>&1 || true
}
trap cleanup EXIT
echo "[OK] 已挂载至: $MNT"

if [[ "$MODE" == "clean" ]]; then
    echo "[*] 正在执行隐私层脱敏清洗（保留公共系统层）..."
    # 1. FairPlay 个人凭据
    rm -f "$MNT/private/var/hakios/fairplay/"*.cred 2>/dev/null || true
    rm -f "$MNT/private/var/containers/Bundle/Application/.rw_fpdec_armed" 2>/dev/null || true

    # 2. Wi-Fi 与网络隐私
    rm -f "$MNT/private/var/local/wifi_saved.txt" 2>/dev/null || true
    rm -f "$MNT/private/var/preferences/SystemConfiguration/com.apple.wifi.plist" 2>/dev/null || true
    rm -f "$MNT/private/var/preferences/SystemConfiguration/com.apple.wifi-networks.plist" 2>/dev/null || true

    # 3. 调试日志、转储与崩溃报告
    rm -f "$MNT/private/var/tmp/store_console.log" \
          "$MNT/private/var/tmp/buy_req_dump.plist" \
          "$MNT/private/var/tmp/fp_installd.log" \
          "$MNT/private/var/log/redwood_fpdec.log" 2>/dev/null || true
    rm -rf "$MNT/private/var/mobile/Library/Logs/CrashReporter/"*.ips \
           "$MNT/private/var/mobile/Library/Logs/CrashReporter/"*.synced 2>/dev/null || true
    rm -rf "$MNT/private/var/db/diagnostics/Persist/"*.tracev3 \
           "$MNT/private/var/db/diagnostics/Special/"*.tracev3 2>/dev/null || true

    # 4. Apple ID / Accounts / Keychain / 商店与 JetPack 缓存
    rm -f "$MNT/private/var/mobile/Library/Accounts/Accounts3.sqlite"* 2>/dev/null || true
    rm -f "$MNT/private/var/Keychains/keychain-2.db"* 2>/dev/null || true
    rm -f "$MNT/private/var/mobile/Library/Preferences/com.apple.itunesstored.plist" \
          "$MNT/private/var/mobile/Library/Preferences/com.apple.appstored.plist" \
          "$MNT/private/var/mobile/Library/Preferences/com.apple.AppleMediaServices"*.plist \
          "$MNT/private/var/mobile/Library/Preferences/com.apple.accountsd.plist" 2>/dev/null || true
    rm -rf "$MNT/private/var/mobile/Library/Caches/com.apple.AppleMediaServices" \
           "$MNT/private/var/mobile/Library/Caches/com.apple.appstored" \
           "$MNT/private/var/mobile/Library/Caches/com.apple.jetpackassetd/JetPackCache/store.db"* 2>/dev/null || true

    # 5. 第三方已装 App 与个人相册媒体
    rm -rf "$MNT/private/var/containers/Bundle/Application/"* 2>/dev/null || true
    rm -rf "$MNT/private/var/mobile/Media/DCIM/"* 2>/dev/null || true

    sync
    echo "[OK] 清洗完成，开始复审..."
fi

FAILS=0
WARNS=0

echo ""
echo "--- [1/3] 公共系统层完整性校验 ---"
REQUIRED_PUBLIC=(
    "usr/lib/libredwood26_store.dylib"
    "usr/lib/libredwood26_fp.dylib"
    "private/var/local/bin/redwood_anisetted"
    "private/var/local/bin/redwood_fpdec"
    "private/var/local/bin/ldid"
    "private/var/local/lib/libiosexec.1.dylib"
    "private/var/local/lib/libcrypto.3.dylib"
    "private/var/local/lib/libplist-2.0.3.dylib"
    "private/var/local/anisette_url.txt"
    "private/var/hakios_sapd/anisette_url.txt"
    "private/var/hakios_sapd/auth_native_mode.txt"
    "System/Library/xpc/launchd.plist"
)
for rel in "${REQUIRED_PUBLIC[@]}"; do
    if [[ -e "$MNT/$rel" ]]; then
        echo "  [PASS] /$rel"
    else
        echo "  [FAIL] 缺失公共文件: /$rel"
        FAILS=$((FAILS + 1))
    fi
done

echo ""
echo "--- [2/3] 隐私层残留检查 ---"
check_absent() {
    local label="$1"
    local path="$2"
    if compgen -G "$path" >/dev/null 2>&1; then
        echo "  [FAIL] $label 存在残留:"
        ls -la $path 2>/dev/null | sed 's/^/         /'
        FAILS=$((FAILS + 1))
    else
        echo "  [PASS] $label 已清空"
    fi
}

check_absent "FairPlay *.cred" "$MNT/private/var/hakios/fairplay/*.cred"
check_absent ".rw_fpdec_armed" "$MNT/private/var/containers/Bundle/Application/.rw_fpdec_armed"
check_absent "Wi-Fi 自动重连密码" "$MNT/private/var/local/wifi_saved.txt"
check_absent "App Store 调试日志" "$MNT/private/var/tmp/store_console.log"
check_absent "购买请求转储" "$MNT/private/var/tmp/buy_req_dump.plist"
check_absent "FairPlay 安装日志" "$MNT/private/var/tmp/fp_installd.log"
check_absent "fpdec 运行日志" "$MNT/private/var/log/redwood_fpdec.log"
check_absent "JetPackCache store.db" "$MNT/private/var/mobile/Library/Caches/com.apple.jetpackassetd/JetPackCache/store.db*"
check_absent "个人相册 DCIM" "$MNT/private/var/mobile/Media/DCIM/*"

# 检查第三方已装 App
if [[ -d "$MNT/private/var/containers/Bundle/Application" ]]; then
    APP_CNT=$(find "$MNT/private/var/containers/Bundle/Application" -mindepth 1 -maxdepth 1 2>/dev/null | wc -l | tr -d ' ')
else
    APP_CNT=0
fi
if [[ "$APP_CNT" -gt 0 ]]; then
    echo "  [FAIL] 存在 $APP_CNT 个已安装第三方 App（可能含个人 SINF）:"
    ls -la "$MNT/private/var/containers/Bundle/Application" | sed 's/^/         /'
    FAILS=$((FAILS + 1))
else
    echo "  [PASS] /private/var/containers/Bundle/Application 为空"
fi

# 检查 Accounts3.sqlite 是否含个人账号记录
ACC_DB="$MNT/private/var/mobile/Library/Accounts/Accounts3.sqlite"
if [[ -f "$ACC_DB" ]]; then
    ACC_USERS=$(sqlite3 "$ACC_DB" "SELECT ZUSERNAME FROM ZACCOUNT WHERE ZUSERNAME IS NOT NULL AND ZUSERNAME != '';" 2>/dev/null || true)
    if [[ -n "$ACC_USERS" ]]; then
        echo "  [FAIL] Accounts3.sqlite 含个人账号: $ACC_USERS"
        FAILS=$((FAILS + 1))
    else
        echo "  [PASS] Accounts3.sqlite 无个人账号记录"
    fi
else
    echo "  [PASS] Accounts3.sqlite 不存在"
fi

# 检查 Keychain
KC_DB="$MNT/private/var/Keychains/keychain-2.db"
if [[ -f "$KC_DB" ]]; then
    KC_CNT=$(sqlite3 "$KC_DB" "SELECT count(*) FROM genp;" 2>/dev/null || echo 0)
    if [[ "$KC_CNT" -gt 0 ]]; then
        echo "  [WARN] keychain-2.db 存在 $KC_CNT 条 genp 记录（出通刷包前建议用 --clean 清除）"
        WARNS=$((WARNS + 1))
    else
        echo "  [PASS] keychain-2.db 无 genp 记录"
    fi
else
    echo "  [PASS] keychain-2.db 不存在"
fi

echo ""
echo "--- [3/3] 敏感特征关键字扫描 ($PATTERNS) ---"
SCAN_DIRS=(
    "$MNT/private/var/local"
    "$MNT/private/var/hakios_sapd"
    "$MNT/private/var/tmp"
    "$MNT/private/var/mobile/Library/Preferences"
    "$MNT/private/var/preferences"
)
HITS=""
for d in "${SCAN_DIRS[@]}"; do
    if [[ -d "$d" ]]; then
        h=$(grep -rnI -E "$PATTERNS" "$d" 2>/dev/null || true)
        if [[ -n "$h" ]]; then
            HITS+="$h"$'\n'
        fi
    fi
done
if [[ -n "$HITS" ]]; then
    echo "  [FAIL] 命中个人敏感特征:"
    echo "$HITS" | head -n 20 | sed 's/^/         /'
    FAILS=$((FAILS + 1))
else
    echo "  [PASS] 未命中任何个人敏感特征"
fi

echo ""
echo "=========================================="
if [[ "$FAILS" -eq 0 ]]; then
    echo "[PASS] 审计通过！(FAIL=0, WARN=$WARNS)"
    exit 0
else
    echo "[FAIL] 审计未通过！(FAIL=$FAILS, WARN=$WARNS) —— 禁止直接对外发布！"
    exit 1
fi
REMOTE_EOF
