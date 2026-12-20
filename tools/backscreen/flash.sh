#!/usr/bin/env bash
# =============================================================================
# flash.sh —— 一条命令把 build/FoloToy-AI-Passport-full.bin 烧进 AI Passport
#
#   1. 没有镜像就先调用 build.sh 构建
#   2. 自动探测串口（能跟芯片握手的那个）
#   3. 打印要写入的内容与风险，要求输入 YES 才继续（--yes 可跳过）
#   4. esptool 从 0x0 写整片镜像；--erase 时先整片擦除（非推荐）
#
# 用法：
#   bash tools/flash.sh --repo ~/work/ai-passport
#   bash tools/flash.sh --repo ~/work/ai-passport --port /dev/ttyACM0 --yes
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
IMAGE_NAME="FoloToy-AI-Passport-full.bin"
WRITE_ADDR="0x0"

REPO=""
PORT=""
BAUD="460800"
DO_ERASE=0
ASSUME_YES=0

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
  bash tools/flash.sh --repo <ai-passport 仓库路径> [选项]

参数：
  --repo <路径>    ai-passport 仓库根目录（必填）
  --port <设备>    串口设备，例如 /dev/ttyACM0、/dev/cu.usbmodem1101；不传则自动探测
  --baud <速率>    波特率，默认 460800（不稳时试 115200）
  --erase          烧录前整片擦除（非推荐，会连 NVS 一起擦掉）
  --yes            跳过 YES 二次确认
  -h, --help       显示这段帮助
USAGE
}

while [ $# -gt 0 ]; do
    case "$1" in
        --repo)   [ $# -ge 2 ] || die "--repo 后面要跟一个路径"; REPO="$2"; shift 2 ;;
        --repo=*) REPO="${1#--repo=}"; shift ;;
        --port)   [ $# -ge 2 ] || die "--port 后面要跟一个串口设备"; PORT="$2"; shift 2 ;;
        --port=*) PORT="${1#--port=}"; shift ;;
        --baud)   [ $# -ge 2 ] || die "--baud 后面要跟一个数字"; BAUD="$2"; shift 2 ;;
        --baud=*) BAUD="${1#--baud=}"; shift ;;
        --erase)  DO_ERASE=1; shift ;;
        --yes|-y) ASSUME_YES=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf '未知参数：%s\n\n' "$1" >&2; usage >&2; exit 2 ;;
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

printf '\n%spassport-backscreen：烧录整片镜像%s\n' "$C_BOLD" "$C_RESET"
info "仓库：$REPO"

# ------------------------------------------------------------------ 0) 镜像
IMAGE_PATH="$REPO/build/$IMAGE_NAME"
if [ ! -f "$IMAGE_PATH" ]; then
    warn "还没有合并镜像，先构建一次"
    [ -f "$SCRIPT_DIR/build.sh" ] || die "找不到 build.sh（应该和 flash.sh 在同一个 tools 目录里）：$SCRIPT_DIR/build.sh"
    bash "$SCRIPT_DIR/build.sh" --repo "$REPO" || die "构建失败，已中止烧录。"
    [ -f "$IMAGE_PATH" ] || die "构建结束但没有得到镜像：$IMAGE_PATH"
fi
SIZE_BYTES="$(wc -c < "$IMAGE_PATH" | tr -d ' ')"
SIZE_MIB="$(awk -v b="$SIZE_BYTES" 'BEGIN { printf "%.2f", b / 1048576 }')"

# ------------------------------------------------------------------ 1) esptool 与串口
step "1/3 找串口"

if command -v esptool.py >/dev/null 2>&1; then
    ESPTOOL=(esptool.py)
elif command -v esptool >/dev/null 2>&1; then
    ESPTOOL=(esptool)
elif command -v python3 >/dev/null 2>&1 && python3 -c 'import esptool' >/dev/null 2>&1; then
    ESPTOOL=(python3 -m esptool)
elif command -v python >/dev/null 2>&1 && python -c 'import esptool' >/dev/null 2>&1; then
    ESPTOOL=(python -m esptool)
else
    die "找不到 esptool —— 先激活 ESP-IDF 环境：. \$HOME/esp/esp-idf/export.sh"
fi

# 打开串口问一下芯片，能问到就认为它是目标板
probe_port() {
    "${ESPTOOL[@]}" --chip esp32c3 --port "$1" --connect-attempts 1 chip_id >/dev/null 2>&1 && return 0
    # esptool v5 去掉了 chip_id，换 read_mac 再试一次
    "${ESPTOOL[@]}" --chip esp32c3 --port "$1" --connect-attempts 1 read_mac >/dev/null 2>&1
}

if [ -n "$PORT" ]; then
    info "使用指定串口：$PORT"
    if ! probe_port "$PORT"; then
        warn "在 $PORT 上没能和芯片握手 —— 设备名对不对？板子插好了吗？"
        warn "继续尝试烧录，失败请换 --port 再试。"
    fi
else
    # 用空格分隔的字符串收集候选设备，避免空数组在旧 bash + set -u 下的坑
    CANDIDATES=""
    for dev in /dev/ttyACM* /dev/ttyUSB* /dev/cu.usbmodem* /dev/cu.usbserial*; do
        if [ -e "$dev" ]; then CANDIDATES="$CANDIDATES $dev"; fi
    done
    CANDIDATES="${CANDIDATES# }"
    [ -n "$CANDIDATES" ] || die "没有检测到串口设备（/dev/ttyACM* 或 /dev/ttyUSB*）。
       Linux：插上板子后看 ls /dev/ttyACM* /dev/ttyUSB*；当前用户要在 dialout 组里（sudo usermod -aG dialout \$USER 后重新登录）
       macOS：看 ls /dev/cu.usbmodem*；没设备就换一根数据线
       然后手动指定：--port /dev/ttyACM0"
    info "候选串口：$CANDIDATES"
    for dev in $CANDIDATES; do
        info "试 $dev ……"
        if probe_port "$dev"; then PORT="$dev"; break; fi
    done
    [ -n "$PORT" ] || die "自动探测失败：在 $CANDIDATES 上都没有芯片应答。
       1) 拔掉 USB 再插一次，注意是数据线不是纯充电线
       2) 手动指定：--port /dev/ttyACM0
       3) 若别的程序（串口助手、idf.py monitor）占着这个口，先关掉它"
    info "选定：$PORT"
fi

# ------------------------------------------------------------------ 2) 风险确认
step "2/3 确认要写入什么"
printf '   镜像：  %s\n' "$IMAGE_PATH"
printf '   大小：  %s B (%s MiB)\n' "$SIZE_BYTES" "$SIZE_MIB"
printf '   端口：  %s\n' "$PORT"
printf '   地址：  %s（整片覆盖，不是只换应用）\n' "$WRITE_ADDR"
printf '\n'
printf '%s   将覆盖：bootloader、分区表、应用固件、NVS%s\n' "$C_YELLOW" "$C_RESET"
printf '%s   会丢失：设备原来的 Wi-Fi 配置、BLE 绑定、以及官方玩法的全部状态%s\n' "$C_YELLOW" "$C_RESET"
printf '%s   不会碰：没有例外 —— 从 0x0 到镜像结尾全部重写%s\n' "$C_YELLOW" "$C_RESET"
if [ "$DO_ERASE" -eq 1 ]; then
    printf '\n'
    printf '%s   注意：你加了 --erase，会先整片擦除 flash（连 NVS、射频校准一起擦）。%s\n' "$C_RED" "$C_RESET"
    printf '%s   这不是推荐做法：擦完整片后设备第一次开机会变慢，且没有任何好处。%s\n' "$C_RED" "$C_RESET"
fi
printf '\n'

if [ "$ASSUME_YES" -ne 1 ]; then
    printf '确认继续？输入大写 YES 继续，其他任意内容取消：'
    ANSWER=""
    read -r ANSWER || true
    if [ "$ANSWER" != "YES" ]; then
        printf '\n%s已取消，设备没有被改动。%s\n' "$C_YELLOW" "$C_RESET"
        exit 1
    fi
fi

# ------------------------------------------------------------------ 3) 擦除 + 烧录
if [ "$DO_ERASE" -eq 1 ]; then
    step "整片擦除（--erase）"
    "${ESPTOOL[@]}" --chip esp32c3 --port "$PORT" erase_flash \
        || die "erase_flash 失败 —— 检查串口是否被占用、板子是否在下载模式。"
fi

step "3/3 写入镜像"
"${ESPTOOL[@]}" --chip esp32c3 \
    -p "$PORT" \
    -b "$BAUD" \
    --before default_reset \
    --after hard_reset \
    write_flash \
    --flash_mode dio \
    --flash_freq 80m \
    --flash_size 8MB \
    "$WRITE_ADDR" "$IMAGE_PATH" \
    || die "烧录失败。
       1) 把波特率降下来：--baud 115200（默认 460800，个别线材会不稳）
       2) 确认没有别的程序占着 $PORT
       3) 手动进下载模式：按住 BOOT 再点一下 RST，然后重跑本命令"

printf '\n%s烧录完成。%s\n' "$C_GREEN" "$C_RESET"
printf '\n'
printf 'Image: %s\n' "$IMAGE_PATH"
printf 'Size: %s B (%s MiB)\n' "$SIZE_BYTES" "$SIZE_MIB"
printf 'Port: %s\n' "$PORT"
printf 'Next: 手机连 Passport-XXXX Wi-Fi → 浏览器打开 http://192.168.4.1:8080/ → 令牌见设备屏幕\n'
printf '\n'
printf '%s   设备会自己复位。开机页上会显示 AP 名称、Wi-Fi 密码和访问令牌。%s\n' "$C_GRAY" "$C_RESET"
printf '%s   想边烧边看日志：idf.py -p %s monitor（Ctrl+] 退出）%s\n' "$C_GRAY" "$PORT" "$C_RESET"
