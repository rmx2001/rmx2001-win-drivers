<#
.SYNOPSIS
    Makes the stick boot the normal Windows Setup screen again, with the
    current touch and UFS drivers. The patched usbxhci.sys already in boot.wim stays.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\setup_boot.ps1 -UsbRoot F:\
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$UsbRoot,
    [string]$DriverDir
)
$ErrorActionPreference = "Stop"
if (-not $DriverDir) { $DriverDir = Join-Path $PSScriptRoot "..\out\ufs1\rmx2001-win-drivers-arm64" }

# Injects the touch driver and enables test signing (also checks for elevation).
& (Join-Path $PSScriptRoot "inject_wim.ps1") -UsbRoot $UsbRoot -DriverDir $DriverDir

$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Mount = "C:\temp\winpe_setup_mount"
if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

dism /Mount-Wim /WimFile:$Wim /Index:1 /MountDir:$Mount
if ($LASTEXITCODE -ne 0) { throw "Mount failed" }
try {
    # Without winpeshl.ini, WinPE starts X:\setup.exe as normal.
    $ini = Join-Path $Mount "Windows\System32\winpeshl.ini"
    if (Test-Path $ini) { Remove-Item -Force $ini }

    # Skip the "This PC can't run Windows 11" checks in Setup.
    reg load HKLM\RMX_SETUP_SYS (Join-Path $Mount "Windows\System32\config\SYSTEM") | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg load failed" }
    foreach ($check in "TPM", "SecureBoot", "RAM", "CPU", "Storage") {
        reg add HKLM\RMX_SETUP_SYS\Setup\LabConfig /v "Bypass${check}Check" /t REG_DWORD /d 1 /f | Out-Null
    }
    # SAN policy 4: keep internal disks (the phone's UFS) offline; the USB stick stays online.
    reg add HKLM\RMX_SETUP_SYS\ControlSet001\Services\partmgr\Parameters /v SanPolicy /t REG_DWORD /d 4 /f | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Setting SanPolicy failed; do not boot with the UFS firmware." }
    reg unload HKLM\RMX_SETUP_SYS | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg unload failed" }
    dism /Unmount-Wim /MountDir:$Mount /Commit
    if ($LASTEXITCODE -ne 0) { throw "Commit failed" }
} catch {
    dism /Unmount-Wim /MountDir:$Mount /Discard | Out-Null
    throw
}
Remove-Item -Recurse -Force $Mount -ErrorAction SilentlyContinue
# One-word diagnostic for Shift+F10: <stick>:\d
Set-Content -Path (Join-Path $UsbRoot "d.cmd") -Encoding ASCII -Value @"
@echo off
set O=%~dp0rmx2001-debug
pnputil /enum-devices /instanceid "ACPI\RMXU0001\0" /properties > "%O%\ufs.txt"
pnputil /enum-devices > "%O%\dev.txt"
pnputil /enum-drivers > "%O%\drv.txt"
reg export HKLM\SYSTEM\CurrentControlSet\Services\storufs "%O%\storufs.txt" /y
echo list disk> X:\dp.txt
diskpart /s X:\dp.txt > "%O%\disks.txt"
findstr /c:"Status" /c:"Problem" "%O%\ufs.txt"
type "%O%\disks.txt"
echo SAVED - wait 10 seconds before unplugging.
"@
Write-Host "DONE: stick boots normal Windows Setup with the RMX2001 drivers." -ForegroundColor Green
