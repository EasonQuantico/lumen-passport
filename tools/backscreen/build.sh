#!/usr/bin/env bash
# =============================================================================
# build.sh —— 一条命令构建合并镜像 build/FoloToy-AI-Passport-full.bin
#
# 在仓库目录里依次执行：
#   idf.py set-target esp32c3      （仅当还没有 sdkconfig 时）
#   idf.py build
#   idf.py merge-bin -o build/FoloToy-AI-Passport-full.bin
# merge-bin 不可用时回退到 esptool merge_bin，并在输出里说明走了回退路径。
#
# 前置条件：已经激活 ESP-IDF v5.5.3 环境（idf.py 在 PATH 里）：
#   . $HOME/esp/esp-idf/export.sh
#
# 用法：
#   bash tools/build.sh --repo ~/work/ai-passport [--clean]
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
IMAGE_NAME="FoloToy-AI-Passport-full.bin"

REPO=""
CLEAN=0

if [ -t 1 ]; then
    C_RESET=$'\033[0m'; C_BOLD=$'\033[1m'; C_CYAN=$'\033[36m'
    C_YELLOW=$'\033[33m'; C_RED=$'\033[31m'; C_GRAY=$'\033[90m'; C_GREEN=$'\033[32m'
else
    C_RESET=''; C_BOLD=''; C_CYAN=''; C_YELLOW=''; C_RED=''; C_GRAY=''; C_GREEN=''
fi

step() { printf '\n%s== %s%s\n' "$C_CYAN" "$*" "$C_RESET"; }
info() { printf '   %s\n' "$*"; }
warn() { printf '   %s! %s%s\n' "$C_YELLOW" "$*" "$C_RESET"; }
die()  { printf '\n%s错误：%s%s\n' "$C_RED" "$*" "$C_RESET" >&2; exit 1; }

usage() {
    cat <<'USAGE'
用法：
  bash tools/build.sh --repo <ai-passport 仓库路径> [--clean]

参数：
  --repo <路径>    ai-passport 仓库根目录（apply_to_repo.sh 跑过的那个）
  --clean          先 idf.py fullclean 再构建（换过 sdkconfig 或组件后建议加）
  -h, --help       显示这段帮助
USAGE
}

while [ $# -gt 0 ]; do
    case "$1" in
        --repo)     [ $# -ge 2 ] || die "--repo 后面要跟一个路径"; REPO="$2"; shift 2 ;;
        --repo=*)   REPO="${1#--repo=}"; shift ;;
        --clean)    CLEAN=1; shift ;;
        -h|--help)  usage; exit 0 ;;
        *)          printf '未知参数：%s\n\n' "$1" >&2; usage >&2; exit 2 ;;
    esac
done

[ -n "$REPO" ] || { usage >&2; die "缺少 --repo 参数"; }

case "$REPO" in
    "~") REPO="$HOME" ;;
    "~/"*) REPO="$HOME/${REPO#\~/}" ;;
esac
[ -d "$REPO" ] || die "仓库路径不存在：$REPO
       先跑 apply_to_repo.sh，--repo 指向同一个目录。"
REPO="$(cd -- "$REPO" && pwd)"
[ -f "$REPO/main/CMakeLists.txt" ] || die "这个目录不像 ai-passport 仓库（缺少 main/CMakeLists.txt）：$REPO"

printf '\n%spassport-backscreen：构建合并镜像%s\n' "$C_BOLD" "$C_RESET"
info "仓库：$REPO"

# ------------------------------------------------------------------ 前置：idf.py
command -v idf.py >/dev/null 2>&1 || die "找不到 idf.py —— 还没有激活 ESP-IDF v5.5.3 环境。
       Linux / macOS：     . \$HOME/esp/esp-idf/export.sh
       Windows（Git Bash）：先跑一次 \$HOME/esp/esp-idf/export.sh（用 PowerShell 也行）
       装好之后重开一个终端再跑本脚本。"

# ------------------------------------------------------------------ 1) 版本
step "1/4 检查 ESP-IDF 版本"
VER_TEXT="$(idf.py --version 2>&1 || true)"
if printf '%s' "$VER_TEXT" | grep -q 'v5\.5\.3'; then
    info "idf.py --version → $VER_TEXT（符合 v5.5.3）"
else
    warn "ESP-IDF 版本不是 v5.5.3：${VER_TEXT:-（读不到版本号）}"
    warn "项目只在这个版本上验证过；继续构建，但可能出现编译错误或运行异常。"
fi

cd "$REPO"

# ------------------------------------------------------------------ 2) 目标芯片
step "2/4 目标芯片 esp32c3"
if [ "$CLEAN" -eq 1 ] && [ -d build ]; then
    info "idf.py fullclean（--clean）"
    idf.py fullclean
fi
if [ ! -f sdkconfig ]; then
    info "没有 sdkconfig → idf.py set-target esp32c3"
    idf.py set-target esp32c3
else
    info "sdkconfig 已存在 → 跳过 set-target（要重来请加 --clean 或删掉 sdkconfig）"
fi

# ------------------------------------------------------------------ 3) 构建
step "3/4 构建"
if ! idf.py build; then
    die "idf.py build 失败。
       常见原因：没跑 apply_to_repo.sh、components/link/www/index.html 缺失、
       sdkconfig.defaults 里没有 CONFIG_HTTPD_WS_SUPPORT=y（重新跑一次 apply 脚本）。"
fi

# ------------------------------------------------------------------ 4) 合并镜像
step "4/4 合并成整片镜像"
IMAGE_PATH="$REPO/build/$IMAGE_NAME"
USED_FALLBACK=0

if ! idf.py merge-bin -o "build/$IMAGE_NAME" || [ ! -f "$IMAGE_PATH" ]; then
    warn "idf.py merge-bin 不可用或失败，回退到 esptool merge_bin"
    USED_FALLBACK=1

    APP_BIN="build/ai-passport.bin"
    if [ ! -f "$APP_BIN" ]; then
        APP_BIN="$(ls build/*.bin 2>/dev/null | grep -v -E '(bootloader|partition-table|ota_data)' | head -n 1 || true)"
    fi
    [ -n "${APP_BIN:-}" ] && [ -f "$APP_BIN" ] || die "build/ 里找不到应用镜像（build/*.bin）——构建可能没有真正完成。"
    info "应用镜像：$APP_BIN"

    for f in build/bootloader/bootloader.bin build/partition_table/partition-table.bin "$APP_BIN"; do
        [ -f "$f" ] || die "回退合并所需的分区文件缺失：$f（先确认 idf.py build 成功）"
    done

    if command -v esptool.py >/dev/null 2>&1; then
        ESPTOOL=(esptool.py)
    elif command -v esptool >/dev/null 2>&1; then
        ESPTOOL=(esptool)
    elif command -v python3 >/dev/null 2>&1 && python3 -c 'import esptool' >/dev/null 2>&1; then
        ESPTOOL=(python3 -m esptool)
    elif command -v python >/dev/null 2>&1 && python -c 'import esptool' >/dev/null 2>&1; then
        ESPTOOL=(python -m esptool)
    else
        die "找不到 esptool —— 无法合并镜像。（ESP-IDF 的 export.sh 会把它加到 PATH）"
    fi

    "${ESPTOOL[@]}" --chip esp32c3 merge_bin \
        -o "build/$IMAGE_NAME" \
        --flash_mode dio --flash_freq 80m --flash_size 8MB \
        0x0 build/bootloader/bootloader.bin \
        0x8000 build/partition_table/partition-table.bin \
        0x10000 "$APP_BIN" || die "esptool merge_bin 失败。"
fi

[ -f "$IMAGE_PATH" ] || die "构建结束但没找到镜像：$IMAGE_PATH"

SIZE_BYTES="$(wc -c < "$IMAGE_PATH" | tr -d ' ')"
SIZE_MIB="$(awk -v b="$SIZE_BYTES" 'BEGIN { printf "%.2f", b / 1048576 }')"

printf '\n%s构建完成。%s\n' "$C_GREEN" "$C_RESET"
printf '\n'
printf 'Image: %s\n' "$IMAGE_PATH"
printf 'Size: %s B (%s MiB)\n' "$SIZE_BYTES" "$SIZE_MIB"
printf 'Port: -（构建不需要串口）\n'
printf 'Next: bash %s/flash.sh --repo "%s"\n' "$SCRIPT_DIR" "$REPO"
printf '\n'
if [ "$USED_FALLBACK" -eq 1 ]; then
    printf '%s   注：本次走的是 esptool merge_bin 回退路径（idf.py merge-bin 不可用）。%s\n' "$C_YELLOW" "$C_RESET"
fi
printf '%s   整个镜像从 0x0 写入，会覆盖设备原有内容（含 NVS 里的 Wi-Fi 配置）。%s\n' "$C_GRAY" "$C_RESET"
