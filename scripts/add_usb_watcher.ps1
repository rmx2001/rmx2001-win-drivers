<#
.SYNOPSIS
    Updates rmx2001_debug.cmd inside boot.wim (index 1) to run a fast, visible
    live USB hot-plug watcher (prints progress immediately, never stalls silently
    before output). Auto-saves logs to F:\rmx2001-debug\ whenever F:\ is present.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\add_usb_watcher.ps1 -UsbRoot F:\
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$UsbRoot
)
$ErrorActionPreference = "Stop"

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}

$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Mount = "C:\temp\winpe_usbwatch_mount"
if (-not (Test-Path $Wim)) { throw "Missing $Wim" }

if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

Write-Host "=== Mounting $Wim (index 1) ==="
dism /Mount-Wim /WimFile:$Wim /Index:1 /MountDir:$Mount
if ($LASTEXITCODE -ne 0) { throw "Mount failed" }

try {
    $dbgCmd = @'
@echo off
title RMX2001 Touch + Live USB Hot-Plug Watcher
mode con cols=132 lines=160 >nul 2>&1
echo ======================================================
echo   RMX2001 LIVE USB WATCHER BOOTING...
echo ======================================================
echo [1/2] Running wpeinit...
wpeinit
echo [2/2] wpeinit done! Starting live USB watcher...

echo ===== RMX2001 USB HOT-PLUG LOG ===== > X:\usb_hotplug.log
set /a ROUND=0
set DID_BIND=0

:LOOP
set /a ROUND+=1
echo.
echo ===== RMX2001 LIVE USB WATCHER (Round %ROUND%, %TIME%) =====
echo Scanning devices...
pnputil /scan-devices >nul 2>&1

pnputil /enum-devices /connected /class USB > X:\usb_now.txt 2>&1
pnputil /enum-devices /connected /class HIDClass > X:\hid_now.txt 2>&1
pnputil /enum-devices /connected /class Keyboard > X:\kbd_now.txt 2>&1
pnputil /enum-devices /connected /class Mouse > X:\mou_now.txt 2>&1
pnputil /enum-devices /problem > X:\prob_now.txt 2>&1

find /i "Problem Code:" X:\prob_now.txt >nul 2>&1
if not errorlevel 1 (
    if "%DID_BIND%"=="0" (
        set DID_BIND=1
        echo [AUTO-BIND] Problem device found - installing usb/input/keyboard/msmouse INFs...
        pnputil /add-driver "X:\Windows\INF\usb.inf" /install >> X:\usb_bind.log 2>&1
        pnputil /add-driver "X:\Windows\INF\input.inf" /install >> X:\usb_bind.log 2>&1
        pnputil /add-driver "X:\Windows\INF\keyboard.inf" /install >> X:\usb_bind.log 2>&1
        pnputil /add-driver "X:\Windows\INF\msmouse.inf" /install >> X:\usb_bind.log 2>&1
        pnputil /enum-devices /problem > X:\prob_now.txt 2>&1
    )
) else (
    set DID_BIND=0
)

echo --- ROUND %ROUND% %TIME% --- >> X:\usb_hotplug.log
type X:\usb_now.txt >> X:\usb_hotplug.log
type X:\hid_now.txt >> X:\usb_hotplug.log
type X:\kbd_now.txt >> X:\usb_hotplug.log
type X:\mou_now.txt >> X:\usb_hotplug.log
type X:\prob_now.txt >> X:\usb_hotplug.log

set USB=
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%D:\rmx2001-debug-usb.tag" set USB=%%D:
)
if not "%USB%"=="" (
    if not exist "%USB%\rmx2001-debug" mkdir "%USB%\rmx2001-debug"
    copy /y "X:\usb_hotplug.log" "%USB%\rmx2001-debug\usb_hotplug.log" >nul 2>&1
    if exist "X:\usb_bind.log" copy /y "X:\usb_bind.log" "%USB%\rmx2001-debug\usb_bind.log" >nul 2>&1
    if exist "X:\nvt_touch.log" copy /y "X:\nvt_touch.log" "%USB%\rmx2001-debug\nvt_touch.log" >nul 2>&1
)

cls
echo ===== RMX2001 LIVE USB WATCHER (Round %ROUND%, %TIME%) =====
echo Plug ONE USB mouse/keyboard directly (or via hub). Re-plug F:\ to save logs!
echo.
echo --- USB ---
type X:\usb_now.txt
echo --- KEYBOARD ---
type X:\kbd_now.txt
echo --- MOUSE ---
type X:\mou_now.txt
echo --- HID ---
type X:\hid_now.txt
echo --- PROBLEM ---
type X:\prob_now.txt
echo.
echo --- LOG SYNC: %USB% ---
echo Next scan in 4s...
ping -n 5 127.0.0.1 >nul
goto LOOP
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
Write-Host "DONE! Updated live USB hot-plug watcher in $Wim." -ForegroundColor Green
