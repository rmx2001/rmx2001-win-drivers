<#
.SYNOPSIS
    Converts an existing boot.wim USB (works right now on your 4 GB USB F:\!)
    into a straight-to-shell WinPE driver debugger that skips Windows Setup
    and dumps all RMX2001 driver diagnostics to USB:\rmx2001-debug\.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\make_winpe_debug.ps1 -UsbRoot F:\
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$UsbRoot,
    [string]$DriverDir = "D:\rmx2001-nusantara-kernel\rmx2001-win-drivers\out\arm64\nvt_touch"
)
$ErrorActionPreference = "Stop"

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}

$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Bcd = Join-Path $UsbRoot "efi\microsoft\boot\bcd"
$Mount = "C:\temp\winpe_dbg_mount"
if (-not (Test-Path $Wim)) { throw "Missing $Wim" }

# Drop marker file so WinPE always finds this exact USB drive letter
Set-Content -Path (Join-Path $UsbRoot "rmx2001-debug-usb.tag") -Value "RMX2001" -Encoding ASCII
New-Item -ItemType Directory -Force -Path (Join-Path $UsbRoot "rmx2001-debug") | Out-Null

# Optional: copy driver package directly onto USB for manual drvload testing
if (Test-Path $DriverDir) {
    $usbDrv = Join-Path $UsbRoot "rmx2001-drivers\nvt_touch"
    New-Item -ItemType Directory -Force -Path $usbDrv | Out-Null
    Copy-Item -Force -Path (Join-Path (Resolve-Path $DriverDir).Path "*") -Destination $usbDrv
}

if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

Write-Host "=== Mounting $Wim (index 1) ==="
dism /Mount-Wim /WimFile:$Wim /Index:1 /MountDir:$Mount
if ($LASTEXITCODE -ne 0) { throw "Mount failed" }

try {
    $sys32 = Join-Path $Mount "Windows\System32"

    $winpeshl = @'
[LaunchApps]
%SYSTEMDRIVE%\Windows\System32\cmd.exe, /c start "" /max /wait %SYSTEMDRIVE%\Windows\System32\cmd.exe /k %SYSTEMDRIVE%\Windows\System32\rmx2001_debug.cmd
'@
    Set-Content -Path (Join-Path $sys32 "winpeshl.ini") -Value $winpeshl -Encoding ASCII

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
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%D:\rmx2001-debug-usb.tag" set USB=%%D:
)
if "%USB%"=="" (
    set OUT=X:\rmx2001-debug
    echo [WARN] USB marker not found yet, logging to X:\rmx2001-debug
) else (
    set OUT=%USB%\rmx2001-debug
    echo [OK] Logging directly to %OUT%
)
if not exist "%OUT%" mkdir "%OUT%"

echo [2/4] Capturing driver and device state...
echo ===== RMX2001 WINPE DEBUG %DATE% %TIME% ===== > "%OUT%\summary.txt"
echo USB=%USB% >> "%OUT%\summary.txt"
ver >> "%OUT%\summary.txt"
bcdedit /enum {current} >> "%OUT%\summary.txt" 2>&1
pnputil /enum-drivers > "%OUT%\drivers.txt" 2>&1
pnputil /enum-devices /problem > "%OUT%\devices_problem.txt" 2>&1
pnputil /enum-devices /connected > "%OUT%\devices_connected.txt" 2>&1
pnputil /enum-devices /instanceid "ACPI\NVT36672\0" /properties > "%OUT%\nvt_devnode.txt" 2>&1
driverquery /v > "%OUT%\driverquery.txt" 2>&1

echo [3/4] Testing nvt_touch driver load...
if exist "%USB%\rmx2001-drivers\nvt_touch\nvt_touch.inf" (
    drvload "%USB%\rmx2001-drivers\nvt_touch\nvt_touch.inf" > "%OUT%\drvload_nvt.txt" 2>&1
    type "%OUT%\drvload_nvt.txt"
)
if exist "X:\nvt_touch.log" copy /y "X:\nvt_touch.log" "%OUT%\nvt_touch.log" >nul
if exist "X:\Windows\INF\setupapi.dev.log" copy /y "X:\Windows\INF\setupapi.dev.log" "%OUT%\setupapi.dev.log" >nul
if exist "X:\Windows\INF\setupapi.offline.log" copy /y "X:\Windows\INF\setupapi.offline.log" "%OUT%\setupapi.offline.log" >nul

echo [4/4] Re-scanning devices...
pnputil /scan-devices >> "%OUT%\summary.txt" 2>&1
cls
echo ===== RMX2001 NVT36672 DIAGNOSTIC =====
pnputil /enum-devices /instanceid "ACPI\NVT36672\0"
echo.
echo --- ALL PROBLEM DEVICES ---
pnputil /enum-devices /problem
echo.
echo --- REG: nvt_touch ---
reg query "HKLM\SYSTEM\CurrentControlSet\Services\nvt_touch" /v Start 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\nvt_touch" /v ImagePath 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\nvt_touch\Parameters\Wdf" 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\vhf" /v Start 2>&1
echo.
echo --- X:\nvt_touch.log ---
if exist "X:\nvt_touch.log" (
    type "X:\nvt_touch.log"
) else (
    echo [NO X:\nvt_touch.log]
)
echo.
echo --- setupapi.dev.log (errors) ---
if exist "X:\Windows\INF\setupapi.dev.log" (
    find /i "!!!" "X:\Windows\INF\setupapi.dev.log"
)
echo.
echo DONE! Snap a photo of this screen.
'@
    Set-Content -Path (Join-Path $sys32 "rmx2001_debug.cmd") -Value $dbgCmd -Encoding ASCII

    Write-Host "=== Committing $Wim ==="
    dism /Unmount-Wim /MountDir:$Mount /Commit
    if ($LASTEXITCODE -ne 0) { throw "Commit failed" }
} catch {
    dism /Unmount-Wim /MountDir:$Mount /Discard | Out-Null
    throw
}

if (Test-Path $Bcd) {
    Write-Host "=== Ensuring testsigning & nointegritychecks on $Bcd ==="
    bcdedit /store $Bcd /set "{default}" testsigning on
    bcdedit /store $Bcd /set "{default}" nointegritychecks on
    bcdedit /store $Bcd /set "{bootmgr}" testsigning on
    bcdedit /store $Bcd /set "{bootmgr}" nointegritychecks on
}

Remove-Item -Recurse -Force $Mount -ErrorAction SilentlyContinue
Write-Host ""
Write-Host "DONE! $UsbRoot now skips Setup and boots straight into the RMX2001 auto-debug console." -ForegroundColor Green
Write-Host "Boot on phone -> wait ~30s -> plug USB back into PC -> read ${UsbRoot}rmx2001-debug\" -ForegroundColor Cyan
