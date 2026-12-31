param(
    [Parameter(Mandatory = $true)]
    [string]$UsbRoot,
    [Parameter(Mandatory = $true)]
    [string]$DriverDir
)
$ErrorActionPreference = "Stop"

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}

$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Bcd = Join-Path $UsbRoot "efi\microsoft\boot\bcd"
$Mount = "C:\temp\winpe_mount"
$ResolvedDrivers = (Resolve-Path $DriverDir).Path

if (-not (Test-Path $Wim)) { throw "Missing $Wim" }
if (-not (Test-Path $ResolvedDrivers)) { throw "Missing $ResolvedDrivers" }

if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

$wimInfo = dism /Get-WimInfo /WimFile:$Wim
if ($LASTEXITCODE -ne 0) { throw "Get-WimInfo failed for $Wim" }
$indices = @($wimInfo | ForEach-Object { if ($_ -match '^Index\s*:\s*(\d+)') { [int]$matches[1] } })
if ($indices.Count -eq 0) { $indices = @(1) }

$certs = Get-ChildItem -Path $ResolvedDrivers -Recurse -Filter "*.cer" -ErrorAction SilentlyContinue

foreach ($idx in $indices) {
    Write-Host "=== Mounting boot.wim index $idx ==="
    dism /Mount-Wim /WimFile:$Wim /Index:$idx /MountDir:$Mount
    if ($LASTEXITCODE -ne 0) { throw "Mount failed for index $idx" }
    try {
        Write-Host "=== Injecting ARM64 drivers from $ResolvedDrivers ==="
        dism /Image:$Mount /Add-Driver /Driver:$ResolvedDrivers /Recurse /ForceUnsigned
        if ($LASTEXITCODE -ne 0) { throw "Add-Driver failed for index $idx" }

        if ($certs) {
            $certDir = Join-Path $Mount "Windows\System32\rmx2001-certs"
            New-Item -ItemType Directory -Force -Path $certDir | Out-Null
            foreach ($c in $certs) {
                Copy-Item -Force $c.FullName (Join-Path $certDir $c.Name)
            }
            Write-Host "Copied test-signing certificate(s) into offline WIM."
        }

        Write-Host "=== Committing index $idx ==="
        dism /Unmount-Wim /MountDir:$Mount /Commit
        if ($LASTEXITCODE -ne 0) { throw "Commit failed for index $idx" }
    } catch {
        dism /Unmount-Wim /MountDir:$Mount /Discard | Out-Null
        throw
    }
}

if (Test-Path $Bcd) {
    Write-Host "=== Enabling testsigning & nointegritychecks on $Bcd ==="
    bcdedit /store $Bcd /set "{default}" testsigning on
    bcdedit /store $Bcd /set "{default}" nointegritychecks on
    bcdedit /store $Bcd /set "{bootmgr}" testsigning on
    bcdedit /store $Bcd /set "{bootmgr}" nointegritychecks on
}

Remove-Item -Recurse -Force $Mount -ErrorAction SilentlyContinue
Write-Host "DONE: Injected drivers into $Wim and enabled testsigning on $Bcd."
