param(
    [Parameter(Mandatory = $true)]
    [string]$UsbRoot,
    [Parameter(Mandatory = $true)]
    [string]$DriverDir
)
$ErrorActionPreference = "Stop"

# Requires elevated Administrator PowerShell
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}

$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Bcd = Join-Path $UsbRoot "efi\microsoft\boot\bcd"
$Mount = "C:\temp\winpe_mount"

if (-not (Test-Path $Wim)) { throw "Missing $Wim" }
if (-not (Test-Path $DriverDir)) { throw "Missing $DriverDir" }

if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

foreach ($idx in 1, 2) {
    Write-Host "=== Mounting boot.wim index $idx ==="
    dism /Mount-Wim /WimFile:$Wim /Index:$idx /MountDir:$Mount
    if ($LASTEXITCODE -ne 0) { throw "Mount failed for index $idx" }
    try {
        Write-Host "=== Injecting unsigned/test-signed ARM64 drivers from $DriverDir ==="
        dism /Image:$Mount /Add-Driver /Driver:$DriverDir /Recurse /ForceUnsigned
        if ($LASTEXITCODE -ne 0) { throw "Add-Driver failed for index $idx" }
        Write-Host "=== Committing index $idx ==="
        dism /Unmount-Wim /MountDir:$Mount /Commit
        if ($LASTEXITCODE -ne 0) { throw "Commit failed for index $idx" }
    } catch {
        dism /Unmount-Wim /MountDir:$Mount /Discard | Out-Null
        throw
    }
}

if (Test-Path $Bcd) {
    Write-Host "=== Enabling testsigning on $Bcd ==="
    bcdedit /store $Bcd /set "{default}" testsigning on
    bcdedit /store $Bcd /set "{bootmgr}" testsigning on
}

Remove-Item -Recurse -Force $Mount -ErrorAction SilentlyContinue
Write-Host "DONE: Injected drivers into $Wim and enabled testsigning on $Bcd."
