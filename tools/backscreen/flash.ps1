#Requires -Version 5.1
<#
.SYNOPSIS
    一条命令把 build/FoloToy-AI-Passport-full.bin 烧进 AI Passport（ESP32-C3）。

.DESCRIPTION
    1. 没有镜像就先调用同目录的 build.ps1 构建
    2. 自动探测串口（优先能跟芯片握手的那个 COM 口）
    3. 打印将写入的内容与风险，要求输入 YES 才继续（-Yes 可跳过）
    4. esptool.py 从 0x0 写整片镜像；-Erase 时先整片擦除（非推荐）

.PARAMETER Repo
    ai-passport 仓库根目录。

.PARAMETER Port
    串口名，例如 COM5。不传则自动探测。

.PARAMETER Erase
    烧录前先 erase_flash 整片擦除（会连 NVS/校准数据一起擦，非推荐）。

.PARAMETER Yes
    跳过 YES 二次确认（给 CI 或已经知道后果的人用）。

.EXAMPLE
    .\tools\flash.ps1 -Repo C:\work\ai-passport
.EXAMPLE
    .\tools\flash.ps1 -Repo C:\work\ai-passport -Port COM5 -Yes
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Repo,

    [string]$Port,

    [int]$Baud = 460800,

    [switch]$Erase,

    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
$ImageName = 'FoloToy-AI-Passport-full.bin'
$WriteAddr = '0x0'

function Write-Step([string]$text) { Write-Host ''; Write-Host "== $text" -ForegroundColor Cyan }
function Write-Detail([string]$text) { Write-Host "   $text" }
function Write-Warn([string]$text) { Write-Host "   ! $text" -ForegroundColor Yellow }
function Fail([string]$text) {
    Write-Host ''
    Write-Host "错误：$text" -ForegroundColor Red
    exit 1
}

# 统一调用 esptool，返回退出码；找不到工具时返回 -1
function Invoke-Esptool([string[]]$EsptoolArgs) {
    $cmd = Get-Command esptool.py -ErrorAction SilentlyContinue
    if ($cmd -and ($cmd.Source -notmatch '\.py$')) {
        & $cmd.Source @EsptoolArgs | Out-Host
        return $LASTEXITCODE
    }
    $py = Get-Command python -ErrorAction SilentlyContinue
    if (-not $py) { $py = Get-Command python3 -ErrorAction SilentlyContinue }
    if ($py) {
        & $py.Source @(@('-m', 'esptool') + $EsptoolArgs) | Out-Host
        return $LASTEXITCODE
    }
    if ($cmd) {
        & $cmd.Source @EsptoolArgs | Out-Host
        return $LASTEXITCODE
    }
    return -1
}

# 打开某个串口问一下芯片，能问到就认为它是目标板
function Test-Port([string]$portName) {
    $rc = Invoke-Esptool @('--chip', 'esp32c3', '--port', $portName, '--connect-attempts', '1', 'chip_id')
    if ($rc -ne 0) {
        # esptool v5 去掉了 chip_id，换 read_mac 再试一次
        $rc = Invoke-Esptool @('--chip', 'esp32c3', '--port', $portName, '--connect-attempts', '1', 'read_mac')
    }
    return ($rc -eq 0)
}

# ------------------------------------------------------------------ 0) 仓库与镜像
if (-not (Test-Path -LiteralPath $Repo)) {
    Fail "仓库路径不存在：$Repo`n       先跑 apply_to_repo.ps1，-Repo 指向同一个目录。"
}
$repoFull = (Resolve-Path -LiteralPath $Repo).Path
if (-not (Test-Path -LiteralPath (Join-Path $repoFull 'main/CMakeLists.txt'))) {
    Fail "这个目录不像 ai-passport 仓库（缺少 main/CMakeLists.txt）：$repoFull"
}

Write-Host ''
Write-Host 'passport-backscreen：烧录整片镜像' -ForegroundColor White
Write-Detail "仓库：$repoFull"

$imagePath = Join-Path $repoFull ("build/" + $ImageName)
if (-not (Test-Path -LiteralPath $imagePath)) {
    Write-Warn '还没有合并镜像，先构建一次'
    $buildScript = Join-Path $PSScriptRoot 'build.ps1'
    if (-not (Test-Path -LiteralPath $buildScript)) {
        Fail "找不到 build.ps1（应该和 flash.ps1 放在同一个 tools 目录里）：$buildScript"
    }
    Write-Step '构建'
    & $buildScript -Repo $repoFull
    if ($LASTEXITCODE -ne 0) { Fail '构建失败，已中止烧录。' }
    if (-not (Test-Path -LiteralPath $imagePath)) { Fail "构建结束但没有得到镜像：$imagePath" }
}

$sizeBytes = (Get-Item -LiteralPath $imagePath).Length
$sizeText = '{0:N0} B ({1:N2} MiB)' -f $sizeBytes, ($sizeBytes / 1MB)

# ------------------------------------------------------------------ 1) 串口
Write-Step '1/3 找串口'
if ($Port) {
    Write-Detail "使用指定串口：$Port"
    if (-not (Test-Port $Port)) {
        Write-Warn "在 $Port 上没能和芯片握手 —— 端口号对不对？板子插好了吗？驱动装了吗？"
        Write-Warn '继续尝试烧录，失败请换 -Port 再试。'
    }
} else {
    $ports = @()
    try { $ports = [System.IO.Ports.SerialPort]::GetPortNames() } catch { $ports = @() }
    if ($ports.Count -eq 0) {
        Fail ("没有检测到任何串口。`n" +
            "       AI Passport 用的是 ESP32-C3 的**原生 USB Serial/JTAG**，Win10/11 自带驱动，`n" +
            "       不需要 CH340/CP210x。所以先怀疑这三件事：`n" +
            "         1) 这根 Type-C 线是「只能充电」的（换一根能传数据的）；`n" +
            "         2) 换一个 USB 口 / 换一台机器，别接在无源的 Hub 上；`n" +
            "         3) 设备没在开机状态：按住电源键 0.5 s 开机，屏幕亮起后再插线。`n" +
            "       Linux：  ls /dev/ttyACM*（当前用户要在 dialout 组里）`n" +
            "       macOS：  ls /dev/cu.usbmodem*`n" +
            "       然后手动指定：-Port COM5 / -Port /dev/ttyACM0")
    }
    Write-Detail ("候选串口：" + ($ports -join ', '))
    foreach ($p in $ports) {
        Write-Detail "试 $p ……"
        if (Test-Port $p) { $Port = $p; break }
    }
    if (-not $Port) {
        Fail ("自动探测失败：在 " + ($ports -join ', ') + " 上都没有芯片应答。`n" +
            "       1) 拔掉 USB 再插一次，注意是数据线不是纯充电线`n" +
            "       2) 换成手动指定：-Port COM5（Windows）/-Port /dev/ttyACM0（Linux）`n" +
            "       3) 若别的工具（串口助手、idf.py monitor）占着这个口，先关掉它")
    }
    Write-Detail "选定：$Port"
}

# ------------------------------------------------------------------ 2) 风险确认
Write-Step '2/3 确认要写入什么'
Write-Host ('   镜像：  ' + $imagePath)
Write-Host ('   大小：  ' + $sizeText)
Write-Host ('   端口：  ' + $Port)
Write-Host ('   地址：  ' + $WriteAddr + '（整片覆盖，不是只换应用）')
Write-Host ''
Write-Host '   将覆盖：bootloader、分区表、应用固件、NVS' -ForegroundColor Yellow
Write-Host '   会丢失：设备原来的 Wi-Fi 配置、BLE 绑定、以及官方玩法的全部状态' -ForegroundColor Yellow
Write-Host '   不会碰：没有例外 —— 从 0x0 到镜像结尾全部重写' -ForegroundColor Yellow
if ($Erase) {
    Write-Host ''
    Write-Host '   注意：你加了 -Erase，会先整片擦除 flash（连 NVS、射频校准一起擦）。' -ForegroundColor Red
    Write-Host '   这不是推荐做法：擦完整片后设备第一次开机会变慢，且没有任何好处。' -ForegroundColor Red
}
Write-Host ''

if (-not $Yes) {
    $answer = Read-Host '确认继续？输入大写 YES 继续，输入其他任意内容取消'
    if ($answer -cne 'YES') {
        Write-Host ''
        Write-Host '已取消，设备没有被改动。' -ForegroundColor Yellow
        exit 1
    }
}

# ------------------------------------------------------------------ 3) 擦除 + 烧录
if ($Erase) {
    Write-Step '整片擦除（-Erase）'
    $rc = Invoke-Esptool @('--chip', 'esp32c3', '--port', $Port, 'erase_flash')
    if ($rc -ne 0) { Fail 'erase_flash 失败 —— 检查串口是否被占用、板子是否在下载模式。' }
}

Write-Step '3/3 写入镜像'
$rc = Invoke-Esptool @(
    '--chip', 'esp32c3',
    '-p', $Port,
    '-b', ($Baud.ToString()),
    '--before', 'default_reset',
    '--after', 'hard_reset',
    'write_flash',
    '--flash_mode', 'dio',
    '--flash_freq', '80m',
    '--flash_size', '8MB',
    $WriteAddr, $imagePath
)
if ($rc -ne 0) {
    Fail ("烧录失败（esptool 退出码 $rc）。`n" +
        "       1) 把波特率降下来：加 -Baud 115200（默认 460800，个别线材会不稳）`n" +
        "       2) 确认没有别的程序占着 $Port（串口助手、另一个 monitor）`n" +
        "       3) 手动进下载模式：按住 BOOT 再点一下 RST，然后重跑本命令")
}

Write-Host ''
Write-Host '烧录完成。' -ForegroundColor Green
Write-Host ''
Write-Host ('Image: ' + $imagePath)
Write-Host ('Size: ' + $sizeText)
Write-Host ('Port: ' + $Port)
Write-Host ('Next: 手机连 Passport-XXXX Wi-Fi → 浏览器打开 http://192.168.4.1:8080/ → 令牌见设备屏幕')
Write-Host ''
Write-Host '   设备会自己复位。开机页上会显示 AP 名称、Wi-Fi 密码和访问令牌。' -ForegroundColor DarkGray
Write-Host '   想边烧边看日志：idf.py -p ' -NoNewline -ForegroundColor DarkGray
Write-Host $Port -NoNewline -ForegroundColor DarkGray
Write-Host ' monitor（Ctrl+] 退出）' -ForegroundColor DarkGray
exit 0
