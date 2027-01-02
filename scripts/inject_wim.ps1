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

function New-CertRegistryBlob {
    param([System.Security.Cryptography.X509Certificates.X509Certificate2]$Cert)
    $ms = New-Object System.IO.MemoryStream
    $bw = New-Object System.IO.BinaryWriter($ms)
    $sha1 = [byte[]]($Cert.GetCertHash())
    $der  = [byte[]]($Cert.RawData)
    # CERT_SHA1_HASH_PROP_ID = 3
    $bw.Write([uint32]3)
    $bw.Write([uint32]1)
    $bw.Write([uint32]$sha1.Length)
    $bw.Write($sha1)
    # CERT_CERT_PROP_ID = 32
    $bw.Write([uint32]32)
    $bw.Write([uint32]1)
    $bw.Write([uint32]$der.Length)
    $bw.Write($der)
    $bw.Flush()
    return ,$ms.ToArray()
}

function Import-CertToOfflineHive {
    param(
        [string]$MountDir,
        [string[]]$CerPaths
    )
    $swHive = Join-Path $MountDir "Windows\System32\config\SOFTWARE"
    if (-not (Test-Path $swHive)) {
        Write-Warning "Offline SOFTWARE hive not found at $swHive"
        return
    }
    $hiveKey = "HKLM\OFFLINE_RMX_SW"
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
                Write-Host "Imported cert $thumb into offline $store store."
            }
        }
    } finally {
        [gc]::Collect()
        Start-Sleep -Milliseconds 300
        reg unload $hiveKey | Out-Null
    }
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

$certs = @(Get-ChildItem -Path $ResolvedDrivers -Recurse -Filter "*.cer" -ErrorAction SilentlyContinue)

foreach ($idx in $indices) {
    Write-Host "=== Mounting boot.wim index $idx ==="
    dism /Mount-Wim /WimFile:$Wim /Index:$idx /MountDir:$Mount
    if ($LASTEXITCODE -ne 0) { throw "Mount failed for index $idx" }
    try {
        # Remove older nvt_touch oem*.inf copies so only the newest package exists
        $oldOems = Get-ChildItem -Path (Join-Path $Mount "Windows\INF") -Filter "oem*.inf" -ErrorAction SilentlyContinue |
            Where-Object { (Get-Content $_.FullName -Raw -ErrorAction SilentlyContinue) -match 'NVT36672|RMXU0001' }
        foreach ($old in $oldOems) {
            Write-Host "Removing previous driver $($old.Name)..."
            dism /Image:$Mount /Remove-Driver /Driver:$($old.Name) | Out-Null
        }

        Write-Host "=== Injecting ARM64 drivers from $ResolvedDrivers ==="
        dism /Image:$Mount /Add-Driver /Driver:$ResolvedDrivers /Recurse /ForceUnsigned
        if ($LASTEXITCODE -ne 0) { throw "Add-Driver failed for index $idx" }

        if ($certs.Count -gt 0) {
            $certDir = Join-Path $Mount "Windows\System32\rmx2001-certs"
            New-Item -ItemType Directory -Force -Path $certDir | Out-Null
            foreach ($c in $certs) {
                Copy-Item -Force $c.FullName (Join-Path $certDir $c.Name)
            }
            Import-CertToOfflineHive -MountDir $Mount -CerPaths ($certs | ForEach-Object { $_.FullName })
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
Write-Host "DONE: Injected drivers, trusted test cert(s) in offline ROOT/TrustedPublisher, and enabled testsigning on $Bcd."
