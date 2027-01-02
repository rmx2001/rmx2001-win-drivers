<#
.SYNOPSIS
    LOCAL TEST ONLY. Patches inbox usbxhci.sys 10.0.22621.2506 (ARM64) so interrupt
    endpoints get MediaTek's bpkts=1 in endpoint context reserved[0] (offset 0x14),
    as Linux xhci-mtk-sch.c does for LS/FS devices on the root port.
    Do not publish the patched Microsoft binary.

.EXAMPLE
    .\patch_usbxhci.ps1 -UsbRoot F:\             # patch boot.wim (Administrator)
    .\patch_usbxhci.ps1 -UsbRoot F:\ -Restore    # put the original driver back
    .\patch_usbxhci.ps1 -InFile a.sys -OutFile b.sys   # patch a loose copy
#>
param(
    [string]$UsbRoot,
    [switch]$Restore,
    [string]$InFile,
    [string]$OutFile
)
$ErrorActionPreference = "Stop"

$OrigHash = "2AECD36BD5F7C73B805E193E12D9DBAED40BDC822077CE91B1A2C8EFFEB509EE"
$Backup = Join-Path $PSScriptRoot "..\out\usbxhci-orig\usbxhci.sys"

function Set-Bytes([byte[]]$Data, [int]$Offset, [uint32[]]$Words) {
    foreach ($w in $Words) {
        [BitConverter]::GetBytes($w).CopyTo($Data, $Offset)
        $Offset += 4
    }
}

function New-PatchedDriver([string]$Src, [string]$Dst) {
    if ((Get-FileHash $Src -Algorithm SHA256).Hash -ne $OrigHash) { throw "Unexpected usbxhci.sys (hash mismatch): $Src" }
    $b = [IO.File]::ReadAllBytes($Src)

    # Epilogue of UsbDevice_InitializeEndpointContext (RVA 0x418b0, file 0x40cb0):
    # ldp x29,x30,[sp],#0x20 -> b <cave RVA 0x54684>
    if ([BitConverter]::ToUInt32($b, 0x40cb0) -ne [uint32]'0xA8C27BFD') { throw "Unexpected epilogue bytes" }
    $branch = [uint32](0x14000000 + ((0x54684 - 0x418b0) / 4))
    Set-Bytes $b 0x40cb0 @($branch)

    # Cave in .text padding (file 0x53a84). x2 = endpoint context.
    Set-Bytes $b 0x53a84 @(
        [uint32]'0xB9400448',  # ldr  w8, [x2, #4]
        [uint32]'0x121D0508',  # and  w8, w8, #0x18
        [uint32]'0x7100611F',  # cmp  w8, #0x18       ; EP type 3/7 = interrupt
        [uint32]'0x54000061',  # b.ne +3
        [uint32]'0x52800028',  # mov  w8, #1
        [uint32]'0xB9001448',  # str  w8, [x2, #0x14]
        [uint32]'0xA8C27BFD',  # ldp  x29, x30, [sp], #0x20
        [uint32]'0xD50323FF',  # autibsp
        [uint32]'0xD65F03C0'   # ret
    )

    # Grow .text VirtualSize to cover the cave.
    $pe = [BitConverter]::ToInt32($b, 0x3c)
    $sec = $pe + 24 + [BitConverter]::ToUInt16($b, $pe + 20)
    if ([BitConverter]::ToUInt32($b, $sec + 8) -ne 0x53684) { throw "Unexpected .text size" }
    Set-Bytes $b ($sec + 8) @([uint32](0x53684 + 36))
    [IO.File]::WriteAllBytes($Dst, $b)

    # Test-sign (replaces the Microsoft signature).
    $subject = "CN=RMX2001 Local Patched Driver"
    $cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert | Where-Object Subject -eq $subject | Select-Object -First 1
    if (-not $cert) {
        $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\CurrentUser\My
    }
    $null = Set-AuthenticodeSignature -FilePath $Dst -Certificate $cert -HashAlgorithm SHA256
    if (-not (Get-AuthenticodeSignature $Dst).SignerCertificate) { throw "Signing failed" }

    # Fix the PE checksum (boot loader verifies it; not covered by the signature hash).
    if (-not ("Rmx.Img" -as [type])) {
        Add-Type -Namespace Rmx -Name Img -MemberDefinition '[DllImport("imagehlp.dll", CharSet=CharSet.Unicode)] public static extern int MapFileAndCheckSumW(string f, out uint header, out uint sum);'
    }
    [uint32]$h = 0; [uint32]$c = 0
    if ([Rmx.Img]::MapFileAndCheckSumW((Resolve-Path $Dst).Path, [ref]$h, [ref]$c) -ne 0) { throw "Checksum failed" }
    $b = [IO.File]::ReadAllBytes($Dst)
    Set-Bytes $b ($pe + 24 + 64) @($c)
    [IO.File]::WriteAllBytes($Dst, $b)
}

if ($InFile) {
    New-PatchedDriver $InFile $OutFile
    Write-Host "Patched copy written to $OutFile"
    return
}

if (-not $UsbRoot) { throw "Specify -UsbRoot, or -InFile and -OutFile." }
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Run this script from an elevated (Administrator) PowerShell window."
}
$Wim = Join-Path $UsbRoot "sources\boot.wim"
$Bcd = Join-Path $UsbRoot "efi\microsoft\boot\bcd"
$Mount = "C:\temp\winpe_xhci_mount"
if (-not (Test-Path $Wim)) { throw "Missing $Wim" }
if ($Restore -and -not (Test-Path $Backup)) { throw "No backup at $Backup" }
if (Test-Path $Mount) { Remove-Item -Recurse -Force $Mount }
New-Item -ItemType Directory -Force -Path $Mount | Out-Null

dism /Mount-Wim /WimFile:$Wim /Index:1 /MountDir:$Mount
if ($LASTEXITCODE -ne 0) { throw "Mount failed" }
try {
    $target = Join-Path $Mount "Windows\System32\drivers\usbxhci.sys"
    takeown /f $target /a | Out-Null
    icacls $target /grant "*S-1-5-32-544:F" | Out-Null

    if ($Restore) {
        Copy-Item -Force $Backup $target
    } else {
        if ((Get-FileHash $target -Algorithm SHA256).Hash -eq $OrigHash) {
            New-Item -ItemType Directory -Force -Path (Split-Path $Backup) | Out-Null
            Copy-Item -Force $target $Backup
        }
        if (-not (Test-Path $Backup)) { throw "Image driver is not the original and no backup exists." }
        $tmp = Join-Path $env:TEMP "usbxhci-patched.sys"
        New-PatchedDriver $Backup $tmp
        Copy-Item -Force $tmp $target
    }

    dism /Unmount-Wim /MountDir:$Mount /Commit
    if ($LASTEXITCODE -ne 0) { throw "Commit failed" }
} catch {
    dism /Unmount-Wim /MountDir:$Mount /Discard | Out-Null
    throw
}

bcdedit /store $Bcd /set "{default}" testsigning on
if ($LASTEXITCODE -ne 0) { throw "bcdedit failed" }
Remove-Item -Recurse -Force $Mount -ErrorAction SilentlyContinue
Write-Host "DONE." -ForegroundColor Green
