# RMX2001 (MT6785T) Windows 11 ARM64 Drivers

Cloud-built WDK ARM64 KMDF driver workspace for **Realme 6 (`RMX2001` / `MT6785T`)**.

> **Note:** Existing `edk2-rmx2001` (`v86`, commit `fe925c7`) is intentionally kept intact — `USB0` (`PNP0D10`) was previously hidden in `v82` so Windows inbox `usbxhci.sys` wouldn't reset the live `SSUSB` controller while booting from USB.

## Verified `MT6785T` Hardware Map (from `mt6785.dts`)
| Peripheral | MMIO Base | Size | GIC SPI | ACPI GSIV | Polarity |
| --- | --- | --- | --- | --- | --- |
| `xHCI` (`usb_host`) | `0x11200000` | `0x1000` | `97` | `129` | Level, ActiveLow |
| `SSUSB` (`mac` / `ippc`) | `0x11201000` / `0x11203E00` | `0x2E00` / `0x100` | `96` | `128` | Level, ActiveLow |
| `UFSHCI` | `0x11270000` | `0x2300` | `104` | `136` | Level, ActiveLow |
| `SPI3` (`NT36672C` touch) | `0x11013000` | `0x1000` | — | — | Polling (`EVENT_BUF`) |

## Layout
- `src/nvt_touch/` — `NT36672C` `SPI3` KMDF touch driver skeleton (`HID` report descriptor + `SPI3` register definitions matching `redwood_nvt.c`).
- `scripts/inject_wim.ps1` — Elevated `DISM` + `bcdedit` helper to inject compiled ARM64 `.inf`/`.sys` packages into `E:\sources\boot.wim` and enable `testsigning` on `E:\efi\microsoft\boot\bcd`.
- `.github/workflows/build-wdk-arm64.yml` — GitHub Actions `windows-2022` workflow to build & test-sign ARM64 `.sys` drivers without installing VS/WDK locally.

## Building & Injecting
1. Push this folder to a GitHub repo (e.g. `rmx2001/rmx2001-win-drivers`) to trigger `.github/workflows/build-wdk-arm64.yml` and download the `rmx2001-win-drivers-arm64` artifact.
2. Run **PowerShell as Administrator**:
   ```powershell
   .\scripts\inject_wim.ps1 -UsbRoot E:\ -DriverDir .\out\arm64
   ```
