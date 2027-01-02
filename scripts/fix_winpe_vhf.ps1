<#
.SYNOPSIS
    Restores the missing inbox Windows\INF\mshidkmdf.inf inside boot.wim (index 1)
    so hidvhf.inf can bind VHF\HID_DEVICE_SYSTEM_VHF\... (fixes 0xC0000494 /
    STATUS_PNP_FUNCTION_DRIVER_REQUIRED) and expose the live NT36672C touchscreen.

    Also updates rmx2001_debug.cmd to retry USB tag detection (for hubs) and dump
    VHF / HID child device status.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\fix_winpe_vhf.ps1 -UsbRoot F:\
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$UsbRoot,
    [string]$MsHidKmdfInf = "D:\rmx2001-nusantara-kernel\rmx2001-win-drivers\out\arm64\winpe_hid_fix\mshidkmdf.inf"
)
$ErrorActionPreference = "Stop"

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}

$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Mount = "C:\temp\winpe_vhf_mount"
if (-not (Test-Path $Wim)) { throw "Missing $Wim" }
if (-not (Test-Path $MsHidKmdfInf)) { throw "Missing $MsHidKmdfInf" }

if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

Write-Host "=== Mounting $Wim (index 1) ==="
dism /Mount-Wim /WimFile:$Wim /Index:1 /MountDir:$Mount
if ($LASTEXITCODE -ne 0) { throw "Mount failed" }

try {
    $infDst = Join-Path $Mount "Windows\INF\mshidkmdf.inf"
    Copy-Item -Force $MsHidKmdfInf $infDst
    if (-not (Test-Path $infDst)) { throw "Failed to copy $infDst" }
    Write-Host "Restored Windows\INF\mshidkmdf.inf."

    # Update rmx2001_debug.cmd: explicitly load hidvhf.inf + input.inf (WinPE skips dynamic child PnP installs!)
    $dbgCmd = @'
@echo off
title RMX2001 WinPE Driver Auto-Debugger
mode con cols=132 lines=160 >nul 2>&1
echo ======================================================
echo   RMX2001 WinPE Straight-to-Shell Auto-Debugger
echo ======================================================
echo [1/4] Initializing WinPE hardware stack (wpeinit)...
wpeinit

set USB=
for %%T in (1 2 3 4 5) do (
    if "%USB%"=="" (
        for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
            if exist "%%D:\rmx2001-debug-usb.tag" set USB=%%D:
        )
        if "%USB%"=="" (
            ping -n 2 127.0.0.1 >nul
        )
    )
)
if "%USB%"=="" (
    set OUT=X:\rmx2001-debug
    echo [WARN] USB marker not found yet, logging to X:\rmx2001-debug
) else (
    set OUT=%USB%\rmx2001-debug
    echo [OK] Logging directly to %OUT%
)
if not exist "%OUT%" mkdir "%OUT%"

echo [2/4] Loading hidvhf.inf + input.inf for VHF child & HID peripherals...
drvload "X:\Windows\INF\hidvhf.inf" > "%OUT%\drvload_vhf.txt" 2>&1
pnputil /add-driver "X:\Windows\INF\hidvhf.inf" /install > "%OUT%\pnputil_vhf.txt" 2>&1
drvload "X:\Windows\INF\input.inf" > "%OUT%\drvload_input.txt" 2>&1
pnputil /add-driver "X:\Windows\INF\input.inf" /install > "%OUT%\pnputil_input.txt" 2>&1
pnputil /add-driver "X:\Windows\INF\keyboard.inf" /install >> "%OUT%\pnputil_input.txt" 2>&1
pnputil /add-driver "X:\Windows\INF\msmouse.inf" /install >> "%OUT%\pnputil_input.txt" 2>&1
pnputil /scan-devices > "%OUT%\scan.txt" 2>&1
ping -n 4 127.0.0.1 >nul

echo [3/4] Capturing driver and device state...
echo ===== RMX2001 WINPE DEBUG %DATE% %TIME% ===== > "%OUT%\summary.txt"
echo USB=%USB% >> "%OUT%\summary.txt"
ver >> "%OUT%\summary.txt"
pnputil /enum-drivers > "%OUT%\drivers.txt" 2>&1
pnputil /enum-devices /problem > "%OUT%\devices_problem.txt" 2>&1
pnputil /enum-devices /connected > "%OUT%\devices_connected.txt" 2>&1
pnputil /enum-devices /connected /properties > "%OUT%\devices_props.txt" 2>&1
pnputil /enum-devices /instanceid "ACPI\NVT36672\0" /properties > "%OUT%\nvt_devnode.txt" 2>&1
driverquery /v > "%OUT%\driverquery.txt" 2>&1
if exist "X:\nvt_touch.log" copy /y "X:\nvt_touch.log" "%OUT%\nvt_touch.log" >nul
if exist "X:\Windows\INF\setupapi.dev.log" copy /y "X:\Windows\INF\setupapi.dev.log" "%OUT%\setupapi.dev.log" >nul

echo [4/4] Summary...
cls
echo ===== RMX2001 NVT36672 + VHF DIAGNOSTIC =====
pnputil /enum-devices /instanceid "ACPI\NVT36672\0"
echo.
echo --- drvload_vhf / pnputil_vhf ---
type "%OUT%\drvload_vhf.txt"
type "%OUT%\pnputil_vhf.txt"
echo.
echo --- ALL PROBLEM DEVICES ---
pnputil /enum-devices /problem
echo.
echo --- CONNECTED HIDClass ---
pnputil /enum-devices /connected /class HIDClass
echo.
echo --- X:\nvt_touch.log ---
if exist "X:\nvt_touch.log" (
    type "X:\nvt_touch.log"
) else (
    echo [NO X:\nvt_touch.log]
)
echo.
echo --- LOG DIR: %OUT% ---
echo DONE! Wait 10s for USB flush. Test touch right now!
'@
    Set-Content -Path (Join-Path $Mount "Windows\System32\rmx2001_debug.cmd") -Value $dbgCmd -Encoding ASCII

    Write-Host "=== Committing $Wim ==="
    dism /Unmount-Wim /MountDir:$Mount /Commit
    if ($LASTEXITCODE -ne 0) { throw "Commit failed" }
} catch {
    dism /Unmount-Wim /MountDir:$Mount /Discard | Out-Null
    throw
}

Remove-Item -Recurse -Force $Mount -ErrorAction SilentlyContinue
Write-Host "DONE! Restored mshidkmdf.inf inside $Wim." -ForegroundColor Green
