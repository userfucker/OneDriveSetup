# fetch_libs.ps1 — 一次性脚本：下载 libjpeg-turbo 3.0.4 官方 VC 预编译包，
# 把 turbojpeg-static.lib（Win32 + x64）放到 lib\<平台>\ 下。
# 工程已做条件接线：这两个 .lib 存在时自动启用 TurboJPEG 编码（比 GDI+ 快数倍），
# 不存在时回退 GDI+ 编码，构建不会失败。只需在第一次构建前跑一次。
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$tmp = Join-Path $env:TEMP 'ljt-3.0.4'
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

function Fetch-Lib($url, $platform) {
    $exe = Join-Path $tmp "ljt-$platform.exe"
    $dest = Join-Path $tmp "inst-$platform"
    if (-not (Test-Path $exe)) {
        Write-Host "下载 $url"
        Invoke-WebRequest -Uri $url -OutFile $exe
    }
    Write-Host "静默安装（解包）到 $dest"
    Start-Process -FilePath $exe -ArgumentList '/S', "/D=$dest" -Wait
    $src = Join-Path $dest 'lib\turbojpeg-static.lib'
    if (-not (Test-Path $src)) { throw "未在安装包中找到 turbojpeg-static.lib：$src" }
    $outDir = Join-Path $root "lib\$platform"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    Copy-Item $src (Join-Path $outDir 'turbojpeg-static.lib') -Force
    Write-Host "已就位：$outDir\turbojpeg-static.lib"
}

Fetch-Lib 'https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.0.4/libjpeg-turbo-3.0.4-vc.exe' 'Win32'
Fetch-Lib 'https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.0.4/libjpeg-turbo-3.0.4-vc64.exe' 'x64'
Write-Host '完成。重新生成被控端工程即可启用 TurboJPEG。'
