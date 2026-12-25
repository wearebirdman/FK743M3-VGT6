<#
.SYNOPSIS
    生成 UI 中文字库（lv_font_conv），只收录 APP/ui 源码里字符串字面量出现的非 ASCII 字符。

.DESCRIPTION
    扫描 APP/ui 下的 *.c / *.h（不含 font 子目录）：
      1. 去掉注释，避免注释里的汉字被编进字库；
      2. 取出所有字符串字面量，收集其中的非 ASCII 字符；
      3. 连同 ASCII 0x20-0x7E 一起，用 lv_font_conv 生成 APP/ui/font/ui_font_cn_<size>.c。

    界面文字改动后重新运行本脚本即可，生成文件需提交（EIDE 会自动编译 APP 目录下的 .c）。

.EXAMPLE
    pwsh -File tools\gen_font.ps1
    pwsh -File tools\gen_font.ps1 -Sizes 16,24 -Bpp 4
    pwsh -File tools\gen_font.ps1 -FullBin    # 另生成全量 GB2312 一级字 bin（res/ 目录，供资源烧录）
#>
param(
    [int[]]  $Sizes = @(16, 24),
    [string] $Ttf   = "$env:WINDIR\Fonts\simhei.ttf",
    [int]    $Bpp   = 4,
    [switch] $FullBin
)

$ErrorActionPreference = 'Stop'

$root   = Split-Path -Parent $PSScriptRoot
$uiDir  = Join-Path $root 'APP\ui'
$outDir = Join-Path $uiDir 'font'

if (-not (Test-Path $Ttf)) { throw "字体文件不存在: $Ttf" }

# ---------- 1) 收集字符串字面量中的非 ASCII 字符 ----------
$codePoints = New-Object 'System.Collections.Generic.HashSet[int]'

$files = Get-ChildItem -Path $uiDir -File | Where-Object { $_.Extension -in '.c', '.h' }
foreach ($file in $files) {
    $text = Get-Content -Path $file.FullName -Raw -Encoding UTF8

    # 去注释：/* ... */ 与 // ...（UI 源码里字符串不含 "//"，可安全处理）
    $text = [regex]::Replace($text, '(?s)/\*.*?\*/', '')
    $text = [regex]::Replace($text, '(?m)//.*$', '')

    foreach ($m in [regex]::Matches($text, '"((?:[^"\\\r\n]|\\.)*)"')) {
        foreach ($ch in $m.Groups[1].Value.ToCharArray()) {
            $cp = [int]$ch
            if ($cp -gt 0x7F) { [void]$codePoints.Add($cp) }
        }
    }
}

$sorted = $codePoints | Sort-Object
Write-Host ("收集到 {0} 个非 ASCII 字符（来自 {1} 个文件）" -f $sorted.Count, $files.Count)

# ---------- 2) 逐个字号生成 ----------
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Path $outDir | Out-Null }

foreach ($size in $Sizes) {
    $name = "ui_font_cn_$size"
    $out  = Join-Path $outDir "$name.c"

    $convArgs = @(
        '--yes', 'lv_font_conv',
        '--font', $Ttf,
        '--size', $size,
        '--bpp', $Bpp,
        '--format', 'lvgl',
        '--lv-include', 'lvgl.h',
        '--lv-font-name', $name,
        '-r', '0x20-0x7E'
    )
    foreach ($cp in $sorted) { $convArgs += @('-r', ('0x{0:X}' -f $cp)) }
    $convArgs += @('-o', $out)

    Write-Host "生成 $name.c ..."
    & npx @convArgs
    if ($LASTEXITCODE -ne 0) { throw "lv_font_conv 失败（size=$size）" }

    $kb = [math]::Round((Get-Item $out).Length / 1KB, 1)
    Write-Host ("  -> {0} ({1} KB)" -f $out, $kb)
}

# ---------- 3) 可选：全量 GB2312 一级字 bin（供资源烧录到外拓 Flash） ----------
if ($FullBin) {
    $symFile = Join-Path $PSScriptRoot 'gb2312_lv1.txt'
    if (-not (Test-Path $symFile)) { throw "缺少字符表: $symFile" }
    $resDir = Join-Path $root 'res'
    if (-not (Test-Path $resDir)) { New-Item -ItemType Directory -Path $resDir | Out-Null }

    $symbols = Get-Content $symFile -Raw -Encoding UTF8
    foreach ($size in $Sizes) {
        $out = Join-Path $resDir "font_cn_${size}_full.bin"
        $binArgs = @(
            '--yes', 'lv_font_conv',
            '--font', $Ttf,
            '--size', $size,
            '--bpp', $Bpp,
            '--format', 'bin',
            '--no-compress',      # 读取端(res_font)直接按位抽取位图，不支持 RLE 压缩
            '--symbols', $symbols,
            '-r', '0x20-0x7E',
            '-o', $out
        )
        Write-Host "生成 font_cn_${size}_full.bin ..."
        & npx @binArgs
        if ($LASTEXITCODE -ne 0) { throw "lv_font_conv bin 失败（size=$size）" }
        $kb = [math]::Round((Get-Item $out).Length / 1KB, 1)
        $rid = switch ($size) { 16 { 1 } 24 { 2 } default { 4 } }
        Write-Host ("  -> {0} ({1} KB)  发送: python tools/flash_send.py {2} {3}" -f $out, $kb, (Split-Path $out -Leaf), $rid)
    }
}
