# 构建 Windows 版 rkdeveloptool / rkflash（rockusb.sys 传输层）
# 用法:
#   .\build.ps1              # 构建全部
#   .\build.ps1 rkflash      # 只构建批量烧录工具
#   .\build.ps1 cli          # 只构建单设备命令行工具
#   .\build.ps1 gui          # 只构建自动烧录 GUI
param(
	[ValidateSet("all", "cli", "rkflash", "gui")]
	[string]$Target = "all"
)

$ErrorActionPreference = "Stop"
$gxx = "D:\TDM-GCC-64\bin\g++.exe"
if (-not (Test-Path $gxx)) {
	throw "未找到编译器: $gxx（请安装 TDM-GCC 或修改脚本中的路径）"
}

$root = $PSScriptRoot
$outDir = Join-Path $root "build_rk"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

# config.h 由 config.h.in 生成
if (-not (Test-Path (Join-Path $outDir "config.h"))) {
	$cfg = (Get-Content (Join-Path $root "rkdeveloptool\config.h.in") -Raw) `
		-replace '@RKDevelopTool_Mac_PACKAGE_VERSION@', '1.32'
	Set-Content -Path (Join-Path $outDir "config.h") -Value $cfg -NoNewline
}

Push-Location $root
try {
	if ($Target -eq "all" -or $Target -eq "cli") {
		Write-Host "构建 rkdeveloptool.exe ..."
		& $gxx --% -O2 -w -std=c++14 -pthread -Ibuild_rk -Irkdeveloptool rkdeveloptool/main.cpp rkdeveloptool/RKComm.cpp rkdeveloptool/RKDevice.cpp rkdeveloptool/RKImage.cpp rkdeveloptool/RKLog.cpp rkdeveloptool/RKScan.cpp rkdeveloptool/RKBoot.cpp rkdeveloptool/crc.cpp -o build_rk/rkdeveloptool.exe -lsetupapi
		if ($LASTEXITCODE -ne 0) { throw "rkdeveloptool.exe 构建失败" }
	}

	if ($Target -eq "all" -or $Target -eq "rkflash") {
		Write-Host "构建 rkflash.exe ..."
		& $gxx --% -O2 -w -std=c++14 -pthread -Ibuild_rk -Irkdeveloptool -Irkflash rkflash/BatchFlash.cpp rkflash/rkflash_main.cpp rkdeveloptool/RKComm.cpp rkdeveloptool/RKDevice.cpp rkdeveloptool/RKImage.cpp rkdeveloptool/RKLog.cpp rkdeveloptool/RKScan.cpp rkdeveloptool/RKBoot.cpp rkdeveloptool/crc.cpp -o build_rk/rkflash.exe -lsetupapi
		if ($LASTEXITCODE -ne 0) { throw "rkflash.exe 构建失败" }
	}
	if ($Target -eq "all" -or $Target -eq "gui") {
		Write-Host "构建 rkflash_gui.exe ..."
		& $gxx --% -O2 -w -std=c++14 -pthread -mwindows -Ibuild_rk -Irkdeveloptool -Irkflash rkflash/BatchFlash.cpp rkflash/gui_main.cpp rkdeveloptool/RKComm.cpp rkdeveloptool/RKDevice.cpp rkdeveloptool/RKImage.cpp rkdeveloptool/RKLog.cpp rkdeveloptool/RKScan.cpp rkdeveloptool/RKBoot.cpp rkdeveloptool/crc.cpp -o build_rk/rkflash_gui.exe -lsetupapi -lcomctl32 -lcomdlg32 -lcfgmgr32
		if ($LASTEXITCODE -ne 0) { throw "rkflash_gui.exe 构建失败" }
	}
} finally {
	Pop-Location
}

Write-Host "构建完成，输出目录: $outDir"
