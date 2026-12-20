#Requires -Version 5.1
<#
.SYNOPSIS
    一条命令构建合并镜像 build/FoloToy-AI-Passport-full.bin。

.DESCRIPTION
    在仓库目录里依次执行：
      idf.py set-target esp32c3      （仅当还没有 sdkconfig 时）
      idf.py build
      idf.py merge-bin -o build/FoloToy-AI-Passport-full.bin
    merge-bin 失败时回退到 esptool.py merge_bin，并在输出里说明走了回退路径。

    前置条件：已经激活 ESP-IDF v5.5.3 环境（idf.py 在 PATH 里）。

.PARAMETER Repo
    ai-passport 仓库根目录（apply_to_repo 跑过的那个）。

.PARAMETER Clean
    先 idf.py fullclean 再构建（换过 sdkconfig 或组件后建议加）。

.EXAMPLE
    .\tools\build.ps1 -Repo C:\work\ai-passport
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Repo,

    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$ImageName = 'FoloToy-AI-Passport-full.bin'

function Write-Step([string]$text) { Write-Host ''; Write-Host "== $text" -ForegroundColor Cyan }
function Write-Detail([string]$text) { Write-Host "   $text" }
function Write-Warn([string]$text) { Write-Host "   ! $text" -ForegroundColor Yellow }
function Fail([string]$text) {
    Write-Host ''
    Write-Host "错误：$text" -ForegroundColor Red
    exit 1
}

# ------------------------------------------------------------------ 0) 前置检查
if (-not (Test-Path -LiteralPath $Repo)) {
    Fail "仓库路径不存在：$Repo`n       先跑 apply_to_repo.ps1，参数 -Repo 指向同一个目录。"
}
$repoFull = (Resolve-Path -LiteralPath $Repo).Path
if (-not (Test-Path -LiteralPath (Join-Path $repoFull 'main/CMakeLists.txt'))) {
    Fail "这个目录不像 ai-passport 仓库（缺少 main/CMakeLists.txt）：$repoFull"
}

Write-Host ''
Write-Host 'passport-backscreen：构建合并镜像' -ForegroundColor White
Write-Detail "仓库：$repoFull"

# 找 idf.py：优先 PATH（export 脚本会加），其次 IDF_PATH/tools/idf.py + python
$idfExe = $null
$idfBase = @()
$onPath = Get-Command idf.py -ErrorAction SilentlyContinue
if ($onPath) {
    $idfExe = $onPath.Source
} elseif ($env:IDF_PATH -and (Test-Path -LiteralPath (Join-Path $env:IDF_PATH 'tools/idf.py'))) {
    $py = Get-Command python -ErrorAction SilentlyContinue
    if ($py) {
        $idfExe = $py.Source
        $idfBase = @((Join-Path $env:IDF_PATH 'tools/idf.py'))
        Write-Warn 'idf.py 不在 PATH，改用 IDF_PATH\tools\idf.py + python（若报缺 python 模块，请先运行 export 脚本）'
    }
}
if (-not $idfExe) {
    Fail ("找不到 idf.py —— 还没有激活 ESP-IDF v5.5.3 环境。`n" +
        "       Windows PowerShell：. $HOME\esp\esp-idf\export.ps1`n" +
        "       Windows cmd：       `%USERPROFILE%\esp\esp-idf\export.bat`n" +
        "       Linux / macOS：     . ~/esp/esp-idf/export.sh`n" +
        "       装好之后重开一个终端再跑本脚本。")
}

# 统一调用 idf.py，返回退出码
# 注意：子进程输出必须用 Out-Host 直接打到控制台。否则它会被当成函数返回值的一部分，
#       $rc 就变成「输出行 + 退出码」的数组，后面 -ne 0 的判断就失去意义。
function Invoke-Idf([string[]]$IdfArgs2) {
    $all = @($idfBase) + $IdfArgs2
    & $idfExe @all | Out-Host
    return $LASTEXITCODE
}

# 统一调用 esptool，返回退出码；找不到工具时返回 -1。
# 说明：Windows 上 esptool.py 可能是 .exe（IDF 虚拟环境里有），也可能只是 .py 脚本。
#       .py 直接执行依赖文件关联，不可靠，所以那种情况改走 `python -m esptool`。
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

# ------------------------------------------------------------------ 1) 版本检查（只警告）
Write-Step '1/4 检查 ESP-IDF 版本'
$verText = ''
try {
    $verText = (& $idfExe @($idfBase + @('--version')) 2>&1 | Out-String).Trim()
} catch {
    $verText = ''
}
if ($verText -match 'v5\.5\.3') {
    Write-Detail "idf.py --version → $verText（符合 v5.5.3）"
} else {
    $shown = if ($verText) { $verText } else { '(读不到版本号)' }
    Write-Warn "ESP-IDF 版本不是 v5.5.3：$shown"
    Write-Warn '项目只在这个版本上验证过；继续构建，但可能出现编译错误或运行异常。'
}

# ------------------------------------------------------------------ 2) 目标芯片
Write-Step '2/4 目标芯片 esp32c3'
$sdkconfig = Join-Path $repoFull 'sdkconfig'
Push-Location -LiteralPath $repoFull
try {
    if ($Clean -and (Test-Path -LiteralPath (Join-Path $repoFull 'build'))) {
        Write-Detail 'idf.py fullclean（-Clean）'
        $rc = Invoke-Idf @('fullclean')
        if ($rc -ne 0) { throw "idf.py fullclean 失败（退出码 $rc）" }
    }

    if (-not (Test-Path -LiteralPath $sdkconfig)) {
        Write-Detail '没有 sdkconfig → idf.py set-target esp32c3'
        $rc = Invoke-Idf @('set-target', 'esp32c3')
        if ($rc -ne 0) { throw "idf.py set-target esp32c3 失败（退出码 $rc）" }
    } else {
        Write-Detail 'sdkconfig 已存在 → 跳过 set-target（要重来请加 -Clean 或删掉 sdkconfig）'
    }

    # ------------------------------------------------------------------ 3) 构建
    Write-Step '3/4 构建'
    $rc = Invoke-Idf @('build')
    if ($rc -ne 0) {
        throw ("idf.py build 失败（退出码 $rc）。`n" +
            '       常见原因：没跑 apply_to_repo.ps1、components/link/www/index.html 缺失、`n' +
            '       sdkconfig.defaults 里没有 CONFIG_HTTPD_WS_SUPPORT=y（重新跑一次 apply 脚本）。')
    }

    # ------------------------------------------------------------------ 4) 合并镜像
    Write-Step '4/4 合并成整片镜像'
    $imagePath = Join-Path $repoFull ("build/" + $ImageName)
    $usedFallback = $false

    $rc = Invoke-Idf @('merge-bin', '-o', ('build/' + $ImageName))
    if ($rc -ne 0 -or -not (Test-Path -LiteralPath $imagePath)) {
        Write-Warn "idf.py merge-bin 不可用或失败（退出码 $rc），回退到 esptool.py merge_bin"
        $usedFallback = $true

        # 找 app bin：优先 ai-passport.bin，否则扫 build/*.bin（排除 bootloader / partition_table）
        $appBin = Join-Path $repoFull 'build/ai-passport.bin'
        if (-not (Test-Path -LiteralPath $appBin)) {
            $candidates = @(Get-ChildItem -LiteralPath (Join-Path $repoFull 'build') -Filter '*.bin' -File -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -notmatch '^(bootloader|partition-table|ota_data)' })
            if ($candidates.Count -eq 0) {
                throw 'build/ 里找不到应用镜像（build/*.bin）——构建可能没有真正完成。'
            }
            $appBin = $candidates[0].FullName
            Write-Detail "应用镜像：$appBin"
        }
        $need = @('build/bootloader/bootloader.bin', 'build/partition_table/partition-table.bin', $appBin)
        foreach ($p in $need) {
            $full = if ([System.IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $repoFull $p }
            if (-not (Test-Path -LiteralPath $full)) {
                throw "回退合并所需的分区文件缺失：$p（先确认 idf.py build 成功）"
            }
        }

        $mergeArgs = @(
            '--chip', 'esp32c3', 'merge_bin',
            '-o', ('build/' + $ImageName),
            '--flash_mode', 'dio', '--flash_freq', '80m', '--flash_size', '8MB',
            '0x0', 'build/bootloader/bootloader.bin',
            '0x8000', 'build/partition_table/partition-table.bin',
            '0x10000', $appBin
        )
        $rc = Invoke-Esptool $mergeArgs
        if ($rc -eq -1) { throw '找不到 esptool.py（也没有 python）—— 无法合并镜像。' }
        if ($rc -ne 0) { throw "esptool.py merge_bin 失败（退出码 $rc）" }
    }

    if (-not (Test-Path -LiteralPath $imagePath)) {
        throw "构建结束但没找到镜像：$imagePath"
    }

    # ------------------------------------------------------------------ 汇总
    $sizeBytes = (Get-Item -LiteralPath $imagePath).Length
    $sizeText = '{0:N0} B ({1:N2} MiB)' -f $sizeBytes, ($sizeBytes / 1MB)
    Write-Host ''
    Write-Host '构建完成。' -ForegroundColor Green
    Write-Host ''
    Write-Host ('Image: ' + $imagePath)
    Write-Host ('Size: ' + $sizeText)
    Write-Host ('Port: -（构建不需要串口）')
    Write-Host ('Next: .\tools\flash.ps1 -Repo "' + $repoFull + '"')
    Write-Host ''
    if ($usedFallback) {
        Write-Host '   注：本次走的是 esptool.py merge_bin 回退路径（idf.py merge-bin 不可用）。' -ForegroundColor Yellow
    }
    Write-Host '   整个镜像从 0x0 写入，会覆盖设备原有内容（含 NVS 里的 Wi-Fi 配置）。' -ForegroundColor DarkGray
    exit 0
}
catch {
    Write-Host ''
    Write-Host ('错误：' + $_.Exception.Message) -ForegroundColor Red
    exit 1
}
finally {
    Pop-Location
}
