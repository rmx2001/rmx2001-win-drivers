<#
.SYNOPSIS
    Builds a pre-installed, straight-to-Desktop Windows 11 ARM64 (Windows To Go)
    on a 16 GB+ USB drive for RMX2001 driver debugging.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\make_wtg_arm64.ps1 -DiskNumber 2
#>
param(
    [Parameter(Mandatory = $true)]
    [int]$DiskNumber,
    [string]$IsoPath = "C:\Users\mizo\Downloads\tiny11 core arm64.iso",
    [string]$DriverDir = "D:\rmx2001-nusantara-kernel\rmx2001-win-drivers\out\arm64\nvt_touch",
    [string]$EfiLetter = "S",
    [string]$WinLetter = "W"
)
$ErrorActionPreference = "Stop"

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}
if (-not (Test-Path $IsoPath)) { throw "ISO not found: $IsoPath" }
$ResolvedDrivers = (Resolve-Path $DriverDir).Path

$disk = Get-Disk -Number $DiskNumber
if ($disk.IsSystem -or $disk.IsBoot) {
    throw "REFUSING to wipe Disk $DiskNumber (system/boot disk)."
}
if ($disk.Size -lt 14GB) {
    throw "Disk $DiskNumber is only $([math]::Round($disk.Size/1GB,2)) GB. tiny11 core ARM64 expands to ~8.5 GB; use a 16 GB+ USB drive (or use make_winpe_debug.ps1 on your 4 GB USB)."
}

Write-Host "WARNING: This will ERASE Disk $DiskNumber ($($disk.FriendlyName), $([math]::Round($disk.Size/1GB,2)) GB)." -ForegroundColor Yellow
$confirm = Read-Host "Type YES to continue"
if ($confirm -ne "YES") { throw "Cancelled." }

function New-CertRegistryBlob {
    param([System.Security.Cryptography.X509Certificates.X509Certificate2]$Cert)
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $sha1 = [byte[]]($Cert.GetCertHash())
    $der  = [byte[]]($Cert.RawData)
    $bw.Write([uint32]3);  $bw.Write([uint32]1); $bw.Write([uint32]$sha1.Length); $bw.Write($sha1)
    $bw.Write([uint32]32); $bw.Write([uint32]1); $bw.Write([uint32]$der.Length);  $bw.Write($der)
    $bw.Flush()
    return ,$ms.ToArray()
}

function Import-CertToOfflineHive {
    param([string]$RootDir, [string[]]$CerPaths)
    $swHive = Join-Path $RootDir "Windows\System32\config\SOFTWARE"
    if (-not (Test-Path $swHive)) { Write-Warning "Offline SOFTWARE hive missing"; return }
    $hiveKey = "HKLM\OFFLINE_RMX_WTG_SW"
    reg load $hiveKey $swHive | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "reg load failed for $swHive" }
    try {
        foreach ($cerPath in $CerPaths) {
            $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($cerPath)
            $thumb = $cert.Thumbprint.ToUpperInvariant()
            $blob = New-CertRegistryBlob -Cert $cert
            foreach ($store in "ROOT", "TrustedPublisher") {
                $regPath = "Registry::$hiveKey\Microsoft\SystemCertificates\$store\Certificates\$thumb"
                New-Item -Path $regPath -Force | Out-Null
                New-ItemProperty -Path $regPath -Name "Blob" -PropertyType Binary -Value $blob -Force | Out-Null
                Write-Host "Trusted cert $thumb in offline $store"
            }
        }
    } finally {
        [gc]::Collect()
        Start-Sleep -Milliseconds 300
        reg unload $hiveKey | Out-Null
    }
}

Write-Host "=== 1. Partitioning Disk $DiskNumber (GPT: 260MB FAT32 EFI + NTFS Windows) ==="
$dpScript = @"
select disk $DiskNumber
clean
convert gpt
create partition efi size=260
format quick fs=fat32 label="EFI"
assign letter=$EfiLetter
create partition primary
format quick fs=ntfs label="WIN11ARM"
assign letter=$WinLetter
exit
"@
$dpFile = Join-Path $env:TEMP "rmx_wtg_dp.txt"
Set-Content -Path $dpFile -Value $dpScript -Encoding ASCII
diskpart /s $dpFile | Out-Host
Remove-Item -Force $dpFile -ErrorAction SilentlyContinue
if ($LASTEXITCODE -ne 0) { throw "diskpart failed" }

Write-Host "=== 2. Mounting ISO: $IsoPath ==="
$mount = Mount-DiskImage -ImagePath $IsoPath -PassThru
$isoLetter = ($mount | Get-Volume).DriveLetter
if (-not $isoLetter) { throw "Failed to mount ISO" }
try {
    $imgFile = "${isoLetter}:\sources\install.esd"
    if (-not (Test-Path $imgFile)) { $imgFile = "${isoLetter}:\sources\install.wim" }
    if (-not (Test-Path $imgFile)) { throw "No install.esd or install.wim in ${isoLetter}:\sources\" }

    $winRoot = "${WinLetter}:\"

    Write-Host "=== 3. Applying $imgFile -> $winRoot (CompactOS) ==="
    dism /Apply-Image /ImageFile:$imgFile /Index:1 /ApplyDir:$winRoot /Compact
    if ($LASTEXITCODE -ne 0) { throw "dism /Apply-Image failed" }

    Write-Host "=== 4. Injecting ARM64 drivers from $ResolvedDrivers ==="
    dism /Image:$winRoot /Add-Driver /Driver:$ResolvedDrivers /Recurse /ForceUnsigned
    if ($LASTEXITCODE -ne 0) { throw "Add-Driver failed" }

    $certs = @(Get-ChildItem -Path $ResolvedDrivers -Recurse -Filter "*.cer" -ErrorAction SilentlyContinue)
    if ($certs.Count -gt 0) {
        $certDir = Join-Path $winRoot "Windows\System32\rmx2001-certs"
        New-Item -ItemType Directory -Force -Path $certDir | Out-Null
        foreach ($c in $certs) { Copy-Item -Force $c.FullName (Join-Path $certDir $c.Name) }
        Import-CertToOfflineHive -RootDir $winRoot -CerPaths ($certs | ForEach-Object { $_.FullName })
    }

    Write-Host "=== 5. Disabling OOBE + Auto-Logon Administrator (Unattend.xml) ==="
    $panther = Join-Path $winRoot "Windows\Panther"
    New-Item -ItemType Directory -Force -Path $panther | Out-Null
    $unattend = @'
<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend">
  <settings pass="specialize">
    <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <ComputerName>RMX2001-WIN</ComputerName>
    </component>
    <component name="Microsoft-Windows-Deployment" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <RunSynchronous>
        <RunSynchronousCommand wcm:action="add" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
          <Order>1</Order>
          <Path>reg add HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\OOBE /v BypassNRO /t REG_DWORD /d 1 /f</Path>
        </RunSynchronousCommand>
        <RunSynchronousCommand wcm:action="add" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
          <Order>2</Order>
          <Path>net user Administrator /active:yes</Path>
        </RunSynchronousCommand>
      </RunSynchronous>
    </component>
  </settings>
  <settings pass="oobeSystem">
    <component name="Microsoft-Windows-International-Core" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <InputLocale>en-US</InputLocale>
      <SystemLocale>en-US</SystemLocale>
      <UILanguage>en-US</UILanguage>
      <UserLocale>en-US</UserLocale>
    </component>
    <component name="Microsoft-Windows-Shell-Setup" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <OOBE>
        <HideEULAPage>true</HideEULAPage>
        <HideLocalAccountScreen>true</HideLocalAccountScreen>
        <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>
        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
        <ProtectYourPC>3</ProtectYourPC>
        <SkipMachineOOBE>true</SkipMachineOOBE>
        <SkipUserOOBE>true</SkipUserOOBE>
      </OOBE>
      <AutoLogon>
        <Enabled>true</Enabled>
        <LogonCount>999999</LogonCount>
        <Username>Administrator</Username>
        <Password><Value></Value><PlainText>true</PlainText></Password>
      </AutoLogon>
      <UserAccounts>
        <AdministratorPassword><Value></Value><PlainText>true</PlainText></AdministratorPassword>
      </UserAccounts>
    </component>
  </settings>
</unattend>
'@
    Set-Content -Path (Join-Path $panther "Unattend.xml") -Value $unattend -Encoding UTF8

    Write-Host "=== 6. Installing auto-debug logger ==="
    $dbgDir = Join-Path $winRoot "rmx2001-debug"
    $startupDir = Join-Path $winRoot "ProgramData\Microsoft\Windows\Start Menu\Programs\StartUp"
    New-Item -ItemType Directory -Force -Path $dbgDir, $startupDir | Out-Null
    $dbgCmd = @'
@echo off
set OUT=C:\rmx2001-debug
if not exist "%OUT%" mkdir "%OUT%"
echo ===== RMX2001 DEBUG %DATE% %TIME% ===== > "%OUT%\summary.txt"
ver >> "%OUT%\summary.txt"
whoami >> "%OUT%\summary.txt"
bcdedit /enum {current} >> "%OUT%\summary.txt" 2>&1
pnputil /enum-drivers > "%OUT%\drivers.txt" 2>&1
pnputil /enum-devices /problem > "%OUT%\devices_problem.txt" 2>&1
pnputil /enum-devices /connected > "%OUT%\devices_connected.txt" 2>&1
pnputil /enum-devices /instanceid "ACPI\NVT36672\0" /properties > "%OUT%\nvt_devnode.txt" 2>&1
driverquery /v > "%OUT%\driverquery.txt" 2>&1
if exist "C:\nvt_touch.log" copy /y "C:\nvt_touch.log" "%OUT%\nvt_touch.log" >nul
if exist "C:\Windows\INF\setupapi.dev.log" copy /y "C:\Windows\INF\setupapi.dev.log" "%OUT%\setupapi.dev.log" >nul
if exist "C:\Windows\INF\setupapi.setup.log" copy /y "C:\Windows\INF\setupapi.setup.log" "%OUT%\setupapi.setup.log" >nul
powershell -NoProfile -Command "Get-PnpDevice | Sort-Object Class,Status | Format-Table -AutoSize | Out-String -Width 220" > "%OUT%\pnp_all.txt" 2>&1
powershell -NoProfile -Command "Get-WinEvent -LogName System -MaxEvents 120 | Format-Table TimeCreated,LevelDisplayName,ProviderName,Id,Message -Wrap | Out-String -Width 240" > "%OUT%\system_events.txt" 2>&1
echo DONE %DATE% %TIME% >> "%OUT%\summary.txt"
start devmgmt.msc
'@
    Set-Content -Path (Join-Path $startupDir "RMX2001-AutoDebug.cmd") -Value $dbgCmd -Encoding ASCII
    Set-Content -Path (Join-Path $dbgDir "RMX2001-AutoDebug.cmd") -Value $dbgCmd -Encoding ASCII

    Write-Host "=== 7. Writing UEFI boot files & enabling testsigning ==="
    bcdboot "${WinLetter}:\Windows" /s "${EfiLetter}:" /f UEFI
    if ($LASTEXITCODE -ne 0) { throw "bcdboot failed" }
    $bcd = "${EfiLetter}:\EFI\Microsoft\Boot\BCD"
    bcdedit /store $bcd /set "{default}" testsigning on
    bcdedit /store $bcd /set "{default}" nointegritychecks on
    bcdedit /store $bcd /set "{default}" recoveryenabled no
    bcdedit /store $bcd /set "{default}" bootstatuspolicy ignoreallfailures
    bcdedit /store $bcd /set "{bootmgr}" testsigning on
    bcdedit /store $bcd /set "{bootmgr}" nointegritychecks on

    Write-Host ""
    Write-Host "DONE! Windows 11 ARM64 (Windows To Go) is ready on Disk $DiskNumber." -ForegroundColor Green
    Write-Host "Boot on RMX2001 -> auto-logs in -> wait ~45s -> plug back into PC -> read WIN11ARM:\rmx2001-debug\" -ForegroundColor Cyan
} finally {
    Dismount-DiskImage -ImagePath $IsoPath | Out-Null
}
