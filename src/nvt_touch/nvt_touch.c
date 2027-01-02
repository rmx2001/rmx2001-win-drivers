/*
 * RMX2001 (MT6785T) Novatek NT36672C SPI3 Multi-Touch Driver (WDM HID Minidriver).
 *
 * Direct hidclass.sys minidriver (no VHF / no MsHidKmdf / no KMDF dependency).
 * Works identically on full Windows 11 ARM64 and stripped WinPE (boot.wim).
 *
 * Ported directly from verified RMX2001 hardware bring-up (redwood_nvt.c & NvtTouchDxe.c):
 *   - SPI3 base:     0x11013000 (0x1000)
 *   - GPIO base:     0x10005000 (0x1000)
 *   - TOPCKGEN base: 0x10000000 (0x1000)
 *   - INFRACFG base: 0x10001000 (0x1000)
 *   - IOCFG_RT base: 0x11EA0000 (0x1000)
 *   - IOCFG_LT base: 0x11F20000 (0x1000)
 *   - Panel:         1080 x 2400, 10-point parallel HID Touch Screen (VHF)
 *   - Never resets GPIO2 (incell LCD shares reset domain).
 *   - Uses EVENT_BUF (0x22D00) nopage reads after initial latch & flush.
 */
#include <ntddk.h>
#include <hidport.h>

#define RAMOOPS_CONSOLE_PHYS   0x4D09F000ULL
#define RAMOOPS_CONSOLE_SIZE   0x00040000UL
#define RAMOOPS_SIG            0x43474244UL /* "DBGC" */

typedef struct _RAMOOPS_HDR {
    volatile ULONG Sig;
    volatile ULONG Start;
    volatile ULONG Size;
} RAMOOPS_HDR;

static PUCHAR g_RamoopsVa = NULL;
static KSPIN_LOCK g_LogLock;
static BOOLEAN g_LogLockInited = FALSE;

/* Live OVL0 framebuffer beacon so boot state is visible right on the Setup screen. */
static PUCHAR g_FbVa = NULL;
static SIZE_T g_FbLen = 0;
static ULONG  g_FbPitch = 0;
static ULONG  g_FbBpp = 0;
static ULONG  g_FbWidth = 0;
static ULONG  g_FbHeight = 0;
static BOOLEAN g_FbTried = FALSE;

static VOID NvtFbInit(VOID)
{
    PHYSICAL_ADDRESS pa;
    PUCHAR clkVa = NULL;
    ULONG gates;

    if (g_FbTried || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    g_FbTried = TRUE;

    pa.QuadPart = 0x14000000LL;
    clkVa = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000UL, PAGE_READWRITE | PAGE_NOCACHE);
    if (clkVa == NULL) {
        return;
    }
    gates = READ_REGISTER_ULONG((volatile ULONG *)(clkVa + 0x100UL));
    MmUnmapIoSpace(clkVa, 0x1000UL);

    for (ULONG engine = 0; engine < 3UL; engine++) {
        PUCHAR ovlVa;
        ULONG active;
        ULONG layerCount;

        if ((gates & (1UL << (20UL + engine))) != 0) {
            continue;
        }
        pa.QuadPart = (LONGLONG)(0x14008000ULL + (ULONGLONG)engine * 0x1000ULL);
        ovlVa = (PUCHAR)MmMapIoSpaceEx(pa, 0x1000UL, PAGE_READWRITE | PAGE_NOCACHE);
        if (ovlVa == NULL) {
            continue;
        }
        active = READ_REGISTER_ULONG((volatile ULONG *)(ovlVa + 0x2CUL));
        layerCount = (engine == 0UL) ? 4UL : 2UL;

        for (ULONG l = layerCount; l > 0UL; l--) {
            ULONG layer = l - 1UL;
            ULONG regOff = layer * 0x20UL;
            ULONG ctrl, fmt, flips, bpp, pitch, sz, w, h;
            ULONGLONG base, len;

            if ((active & (1UL << layer)) == 0) {
                continue;
            }
            ctrl = READ_REGISTER_ULONG((volatile ULONG *)(ovlVa + regOff + 0x30UL));
            fmt = (ctrl >> 12) & 0xFUL;
            flips = ctrl & ((1UL << 9) | (1UL << 10));
            bpp = (fmt == 0UL) ? 2UL : ((fmt == 1UL) ? 3UL : 4UL);
            pitch = READ_REGISTER_ULONG((volatile ULONG *)(ovlVa + regOff + 0x44UL)) & 0xFFFFUL;
            sz = READ_REGISTER_ULONG((volatile ULONG *)(ovlVa + regOff + 0x38UL));
            w = sz & 0x1FFFUL;
            h = (sz >> 16) & 0x1FFFUL;
            if (fmt > 3UL || w < 400UL || w > 2560UL || h < 400UL || h > 2560UL ||
                pitch < w * bpp || pitch > 10240UL) {
                continue;
            }
            base = (ULONGLONG)READ_REGISTER_ULONG((volatile ULONG *)(ovlVa + regOff + 0xF40UL));
            if (flips == ((1UL << 9) | (1UL << 10))) {
                ULONGLONG off = (ULONGLONG)(h - 1UL) * pitch + (ULONGLONG)w * bpp - 1ULL;
                if (base < off) {
                    continue;
                }
                base -= off;
            }
            len = (((ULONGLONG)pitch * h) + 4095ULL) & ~4095ULL;
            if (base < 0x44000000ULL || (base & 4095ULL) != 0 || base + len > 0xC0000000ULL) {
                continue;
            }
            pa.QuadPart = (LONGLONG)base;
            g_FbVa = (PUCHAR)MmMapIoSpaceEx(pa, (SIZE_T)len, PAGE_READWRITE | PAGE_NOCACHE);
            if (g_FbVa != NULL) {
                g_FbLen = (SIZE_T)len;
                g_FbPitch = pitch;
                g_FbBpp = bpp;
                g_FbWidth = w;
                g_FbHeight = h;
                MmUnmapIoSpace(ovlVa, 0x1000UL);
                return;
            }
        }
        MmUnmapIoSpace(ovlVa, 0x1000UL);
    }
}

static VOID NvtFbBeacon(_In_ ULONG Slot, _In_ ULONG Rgb)
{
    ULONG x0 = 20UL + Slot * 60UL;
    ULONG y0 = 120UL;
    ULONG sz = 44UL;
    UCHAR r = (UCHAR)((Rgb >> 16) & 0xFFUL);
    UCHAR g = (UCHAR)((Rgb >> 8) & 0xFFUL);
    UCHAR b = (UCHAR)(Rgb & 0xFFUL);

    NvtFbInit();
    if (g_FbVa == NULL || x0 + sz > g_FbWidth || y0 + sz > g_FbHeight) {
        return;
    }
    for (ULONG y = y0; y < y0 + sz; y++) {
        PUCHAR row = g_FbVa + (SIZE_T)y * g_FbPitch;
        for (ULONG x = x0; x < x0 + sz; x++) {
            PUCHAR px = row + (SIZE_T)x * g_FbBpp;
            if (g_FbBpp == 4UL) {
                px[0] = b; px[1] = g; px[2] = r; px[3] = 0xFF;
            } else if (g_FbBpp == 3UL) {
                px[0] = b; px[1] = g; px[2] = r;
            }
        }
    }
}

#define MT6785_SPI3_PHYS       0x11013000ULL
#define MT6785_GPIO_PHYS       0x10005000ULL
#define MT6785_TOP_PHYS        0x10000000ULL
#define MT6785_INFRA_PHYS      0x10001000ULL
#define MT6785_IOCFG_RT_PHYS   0x11EA0000ULL
#define MT6785_IOCFG_LT_PHYS   0x11F20000ULL
#define MT6785_MMIO_SIZE       0x1000UL

#define SPI_CMD                0x18UL
#define SPI_STATUS             0x1CUL
#define SPI_STATUS1            0x20UL
#define SPI_CMD_BASE           ((1UL << 12) | (1UL << 13))

#define PIN_IRQ                1UL
#define PIN_MO                 150UL
#define PIN_CS                 153UL
#define PIN_CLK                165UL
#define PIN_MI                 166UL

#define NVT_EVENT_BUF          0x22D00UL
#define NVT_REPORT_LEN         65UL
#define NVT_MAX_FINGERS        10UL
#define NVT_PANEL_WIDTH        1080UL
#define NVT_PANEL_HEIGHT       2400UL

#define NVT_REPORT_ID_TOUCH    0x01
#define NVT_REPORT_ID_MAXCNT   0x02

#define NVT_VENDOR_ID          0x0603
#define NVT_PRODUCT_ID         0xF001
#define NVT_VERSION_NUMBER     0x0001

/*
 * Standard Windows 10/11 HID Parallel Multi-Touch Screen descriptor:
 *   Input Report ID 1 (52 bytes):
 *     10x contacts: Tip Switch (1b) + In Range (1b) + Contact ID (6b) + X (u16) + Y (u16)
 *     Contact Count (u8)
 *   Feature Report ID 2 (2 bytes):
 *     Contact Count Maximum (u8 = 10)
 */
#define NVT_CONTACT_DESC \
    0x05, 0x0D,       /* Usage Page (Digitizer) */ \
    0x09, 0x22,       /* Usage (Finger) */ \
    0xA1, 0x02,       /* Collection (Logical) */ \
    0x09, 0x42,       /*   Usage (Tip Switch) */ \
    0x09, 0x32,       /*   Usage (In Range) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x25, 0x01,       /*   Logical Maximum (1) */ \
    0x75, 0x01,       /*   Report Size (1) */ \
    0x95, 0x02,       /*   Report Count (2) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x09, 0x51,       /*   Usage (Contact Identifier) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x25, 0x3F,       /*   Logical Maximum (63) */ \
    0x75, 0x06,       /*   Report Size (6) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x05, 0x01,       /*   Usage Page (Generic Desktop) */ \
    0x26, 0x37, 0x04, /*   Logical Maximum (1079) */ \
    0x75, 0x10,       /*   Report Size (16) */ \
    0x55, 0x0E,       /*   Unit Exponent (-2) */ \
    0x65, 0x11,       /*   Unit (Centimeter) */ \
    0x09, 0x30,       /*   Usage (X) */ \
    0x35, 0x00,       /*   Physical Minimum (0) */ \
    0x46, 0xBC, 0x02, /*   Physical Maximum (700 = 7.00 cm) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x26, 0x5F, 0x09, /*   Logical Maximum (2399) */ \
    0x46, 0x13, 0x06, /*   Physical Maximum (1555 = 15.55 cm) */ \
    0x09, 0x31,       /*   Usage (Y) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0xC0              /* End Collection */

static UCHAR g_NvtHidReportDesc[] = {
    0x05, 0x0D,                   /* Usage Page (Digitizer) */
    0x09, 0x04,                   /* Usage (Touch Screen) */
    0xA1, 0x01,                   /* Collection (Application) */
    0x85, NVT_REPORT_ID_TOUCH,    /*   Report ID (1) */
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    NVT_CONTACT_DESC,
    0x05, 0x0D,                   /*   Usage Page (Digitizer) */
    0x09, 0x54,                   /*   Usage (Contact Count) */
    0x15, 0x00,                   /*   Logical Minimum (0) */
    0x25, 0x0A,                   /*   Logical Maximum (10) */
    0x75, 0x08,                   /*   Report Size (8) */
    0x95, 0x01,                   /*   Report Count (1) */
    0x81, 0x02,                   /*   Input (Data, Var, Abs) */
    0x85, NVT_REPORT_ID_MAXCNT,   /*   Report ID (2) */
    0x09, 0x55,                   /*   Usage (Contact Count Maximum) */
    0x15, 0x00,                   /*   Logical Minimum (0) */
    0x25, 0x0A,                   /*   Logical Maximum (10) */
    0x75, 0x08,                   /*   Report Size (8) */
    0x95, 0x01,                   /*   Report Count (1) */
    0xB1, 0x02,                   /*   Feature (Data, Var, Abs) */
    0xC0                          /* End Collection */
};

static HID_DESCRIPTOR g_NvtHidDescriptor = {
    sizeof(HID_DESCRIPTOR),
    HID_HID_DESCRIPTOR_TYPE,
    0x0111, /* bcdHID 1.11 */
    0x00,   /* bCountry */
    0x01,   /* bNumDescriptors */
    { { HID_REPORT_DESCRIPTOR_TYPE, (USHORT)sizeof(g_NvtHidReportDesc) } }
};

#pragma pack(push, 1)
typedef struct _NVT_HID_CONTACT {
    UCHAR  FlagsId; /* bit0=Tip, bit1=InRange, bits2..7=ContactId */
    USHORT X;
    USHORT Y;
} NVT_HID_CONTACT, *PNVT_HID_CONTACT;

typedef struct _NVT_HID_TOUCH_REPORT {
    UCHAR           ReportId;
    NVT_HID_CONTACT Contacts[NVT_MAX_FINGERS];
    UCHAR           ContactCount;
} NVT_HID_TOUCH_REPORT, *PNVT_HID_TOUCH_REPORT;
#pragma pack(pop)

typedef struct _NVT_MMIO_REGION {
    PUCHAR Va;
    SIZE_T Len;
} NVT_MMIO_REGION;

typedef struct _NVT_DEVICE_CTX {
    PDEVICE_OBJECT Fdo;
    PDEVICE_OBJECT Lower;

    NVT_MMIO_REGION Spi;
    NVT_MMIO_REGION Gpio;
    NVT_MMIO_REGION Top;
    NVT_MMIO_REGION Infra;
    NVT_MMIO_REGION IoCfgRt;
    NVT_MMIO_REGION IoCfgLt;

    KSPIN_LOCK SpiLock;

    KSPIN_LOCK ReadQueueLock;
    LIST_ENTRY ReadQueue;
    BOOLEAN    HasPendingReport;
    NVT_HID_TOUCH_REPORT PendingReport;
    ULONG      HidReportsSent;

    PKTHREAD   PollThread;
    KEVENT     StopEvent;
    BOOLEAN    ThreadRunning;

    BOOLEAN    Down[NVT_MAX_FINGERS];
    USHORT     LastX[NVT_MAX_FINGERS];
    USHORT     LastY[NVT_MAX_FINGERS];
    BOOLEAN    AutoResync;
    ULONG      FfStreak;
    ULONG      ResyncOk;
    ULONG      Errors;
    ULONG      HighTicks;
} NVT_DEVICE_CTX, *PNVT_DEVICE_CTX;

static __forceinline PNVT_DEVICE_CTX NvtCtx(_In_ PDEVICE_OBJECT Fdo)
{
    return (PNVT_DEVICE_CTX)((PHID_DEVICE_EXTENSION)Fdo->DeviceExtension)->MiniDeviceExtension;
}

static __forceinline PDEVICE_OBJECT NvtLower(_In_ PDEVICE_OBJECT Fdo)
{
    return ((PHID_DEVICE_EXTENSION)Fdo->DeviceExtension)->NextDeviceObject;
}

static VOID NvtRamoopsInit(VOID)
{
    PHYSICAL_ADDRESS pa;
    if (!g_LogLockInited) {
        KeInitializeSpinLock(&g_LogLock);
        g_LogLockInited = TRUE;
    }
    if (g_RamoopsVa == NULL) {
        pa.QuadPart = (LONGLONG)RAMOOPS_CONSOLE_PHYS;
        g_RamoopsVa = (PUCHAR)MmMapIoSpaceEx(pa, RAMOOPS_CONSOLE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    }
}

static VOID NvtRamoopsWrite(_In_reads_(Len) const CHAR *Buf, _In_ ULONG Len)
{
    RAMOOPS_HDR *hdr;
    volatile UCHAR *data;
    ULONG cap, at, size;
    KIRQL oldIrql;

    if (g_RamoopsVa == NULL || Len == 0 || !g_LogLockInited) {
        return;
    }
    hdr = (RAMOOPS_HDR *)g_RamoopsVa;
    data = (volatile UCHAR *)(g_RamoopsVa + sizeof(RAMOOPS_HDR));
    cap = RAMOOPS_CONSOLE_SIZE - (ULONG)sizeof(RAMOOPS_HDR);

    KeAcquireSpinLock(&g_LogLock, &oldIrql);
    if (hdr->Sig != RAMOOPS_SIG || hdr->Start >= cap || hdr->Size > cap) {
        hdr->Sig = RAMOOPS_SIG;
        hdr->Start = 0;
        hdr->Size = 0;
    }
    at = hdr->Start;
    size = hdr->Size;
    for (ULONG i = 0; i < Len; i++) {
        data[at] = (UCHAR)Buf[i];
        at++;
        if (at == cap) {
            at = 0;
        }
        if (size < cap) {
            size++;
        }
    }
    hdr->Start = at;
    hdr->Size = size;
    KeMemoryBarrier();
    KeReleaseSpinLock(&g_LogLock, oldIrql);
}

static VOID NvtLog(_In_z_ PCSTR Msg)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;
    SIZE_T len = 0;

    while (Msg[len] != '\0' && len < 256) {
        len++;
    }
    NvtRamoopsInit();
    NvtRamoopsWrite(Msg, (ULONG)len);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    RtlInitUnicodeString(&path, L"\\??\\X:\\nvt_touch.log");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(
            &hFile,
            FILE_APPEND_DATA | SYNCHRONIZE,
            &oa,
            &iosb,
            NULL,
            FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            FILE_OPEN_IF,
            FILE_SYNCHRONOUS_IO_NONALERT,
            NULL,
            0))) {
        (VOID)ZwWriteFile(hFile, NULL, NULL, NULL, &iosb, (PVOID)Msg, (ULONG)len, NULL, NULL);
        ZwClose(hFile);
    }
}

static VOID NvtAppendHex(_Inout_updates_(Cap) CHAR *Dst, _In_ ULONG Cap, _Inout_ ULONG *Pos, _In_ ULONGLONG Val, _In_ ULONG Nibbles)
{
    static const CHAR Hex[] = "0123456789abcdef";
    for (ULONG i = 0; i < Nibbles && (*Pos + 1UL) < Cap; i++) {
        ULONG shift = (Nibbles - 1UL - i) * 4UL;
        Dst[(*Pos)++] = Hex[(Val >> shift) & 0xFULL];
    }
    Dst[*Pos] = '\0';
}

static VOID NvtAppendStr(_Inout_updates_(Cap) CHAR *Dst, _In_ ULONG Cap, _Inout_ ULONG *Pos, _In_z_ PCSTR Src)
{
    while (*Src != '\0' && (*Pos + 1UL) < Cap) {
        Dst[(*Pos)++] = *Src++;
    }
    Dst[*Pos] = '\0';
}

static VOID NvtLogHex(_In_z_ PCSTR Prefix, _In_ ULONGLONG Val, _In_ ULONG Nibbles)
{
    CHAR buf[128];
    ULONG pos = 0;
    buf[0] = '\0';
    NvtAppendStr(buf, sizeof(buf), &pos, Prefix);
    NvtAppendHex(buf, sizeof(buf), &pos, Val, Nibbles);
    NvtAppendStr(buf, sizeof(buf), &pos, "\r\n");
    NvtLog(buf);
}

static VOID NvtLogPkt(_In_z_ PCSTR Prefix, _In_ ULONG Idx, _In_ BOOLEAN Ok, _In_reads_(6) const UCHAR *B, _In_ UCHAR B64)
{
    CHAR buf[160];
    ULONG pos = 0;
    buf[0] = '\0';
    NvtAppendStr(buf, sizeof(buf), &pos, Prefix);
    NvtAppendHex(buf, sizeof(buf), &pos, Idx, 2);
    NvtAppendStr(buf, sizeof(buf), &pos, Ok ? " ok " : " bad ");
    for (ULONG i = 0; i < 6UL; i++) {
        NvtAppendHex(buf, sizeof(buf), &pos, B[i], 2);
    }
    NvtAppendStr(buf, sizeof(buf), &pos, " b64=");
    NvtAppendHex(buf, sizeof(buf), &pos, B64, 2);
    NvtAppendStr(buf, sizeof(buf), &pos, "\r\n");
    NvtLog(buf);
}

DRIVER_INITIALIZE DriverEntry;
DRIVER_ADD_DEVICE NvtHidAddDevice;
DRIVER_UNLOAD NvtHidUnload;
DRIVER_DISPATCH NvtHidCreateClose;
DRIVER_DISPATCH NvtHidInternalIoctl;
DRIVER_DISPATCH NvtHidSystemControl;
DRIVER_DISPATCH NvtHidPnp;
DRIVER_DISPATCH NvtHidPower;
DRIVER_CANCEL NvtCancelReadIrp;
IO_COMPLETION_ROUTINE NvtSyncCompletion;
KSTART_ROUTINE NvtPollThread;

static __forceinline ULONG NvtRd(_In_ PUCHAR Base, _In_ ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset));
}

static __forceinline VOID NvtWr(_In_ PUCHAR Base, _In_ ULONG Offset, _In_ ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Offset), Value);
}

static __forceinline VOID NvtPinMode(_In_ PNVT_DEVICE_CTX Ctx, _In_ ULONG Pin, _In_ ULONG Func)
{
    ULONG off = 0x300UL + (Pin / 8UL) * 0x10UL;
    ULONG sh = (Pin % 8UL) * 4UL;
    ULONG val = NvtRd(Ctx->Gpio.Va, off);
    val = (val & ~(0xFUL << sh)) | ((Func & 0xFUL) << sh);
    NvtWr(Ctx->Gpio.Va, off, val);
}

static __forceinline BOOLEAN NvtIrqLevel(_In_ PNVT_DEVICE_CTX Ctx)
{
    return ((NvtRd(Ctx->Gpio.Va, 0x200UL) >> PIN_IRQ) & 1UL) != 0;
}

static VOID NvtHwSpi3Setup(_In_ PNVT_DEVICE_CTX Ctx)
{
    /* Enable input buffers & IRQ pull-up; never touch GPIO2 (reset). */
    NvtWr(Ctx->IoCfgRt.Va, 0x60UL, NvtRd(Ctx->IoCfgRt.Va, 0x60UL) | (1UL << 5));
    NvtWr(Ctx->IoCfgLt.Va, 0x40UL, NvtRd(Ctx->IoCfgLt.Va, 0x40UL) | (1UL << 4));
    NvtWr(Ctx->IoCfgLt.Va, 0x60UL, NvtRd(Ctx->IoCfgLt.Va, 0x60UL) & ~(1UL << 4));
    NvtWr(Ctx->IoCfgLt.Va, 0x80UL, NvtRd(Ctx->IoCfgLt.Va, 0x80UL) | (1UL << 4));

    NvtPinMode(Ctx, PIN_IRQ, 0UL);
    NvtWr(Ctx->Gpio.Va, 0x008UL, 1UL << PIN_IRQ); /* IRQ input */

    NvtPinMode(Ctx, PIN_MO, 1UL);
    NvtPinMode(Ctx, PIN_CS, 1UL);
    NvtPinMode(Ctx, PIN_CLK, 1UL);
    NvtPinMode(Ctx, PIN_MI, 1UL);

    /* 26 MHz spi_sel, ungate SPI3, configure 1 MHz mode 0, PAD_SEL = 0 (SPI3_A) */
    NvtWr(Ctx->Top.Va, 0x78UL, (3UL << 8) | (1UL << 15));
    NvtWr(Ctx->Top.Va, 0x04UL, 1UL << 21);
    NvtWr(Ctx->Infra.Va, 0xA8UL, 1UL << 10);
    NvtWr(Ctx->Spi.Va, SPI_CMD, 4UL);
    NvtWr(Ctx->Spi.Va, SPI_CMD, 0UL);
    NvtWr(Ctx->Spi.Va, 0x28UL, 12UL | (12UL << 16));
    NvtWr(Ctx->Spi.Va, 0x00UL, 5UL | (5UL << 16));
    NvtWr(Ctx->Spi.Va, 0x24UL, 0UL);
}

static NTSTATUS NvtSpiTransferLocked(
    _In_ PNVT_DEVICE_CTX Ctx,
    _In_reads_opt_(Len) const UCHAR *Tx,
    _Out_writes_opt_(Len) UCHAR *Rx,
    _In_ ULONG Len
)
{
    ULONG done = 0;
    BOOLEAN paused = FALSE;

    if (Len == 0 || Len > 256UL) {
        return STATUS_INVALID_PARAMETER;
    }

    NvtWr(Ctx->Spi.Va, SPI_CMD, SPI_CMD_BASE | 4UL);
    KeStallExecutionProcessor(1UL);
    NvtWr(Ctx->Spi.Va, SPI_CMD, SPI_CMD_BASE);
    (VOID)NvtRd(Ctx->Spi.Va, SPI_STATUS);

    while (done < Len) {
        ULONG count = ((Len - done) > 32UL) ? 32UL : (Len - done);
        ULONG cmd = SPI_CMD_BASE;
        ULONG timeout;

        NvtWr(Ctx->Spi.Va, 0x04UL, ((count - 1UL) << 16) | 5UL);
        for (ULONG i = 0; i < count; i += 4UL) {
            ULONG word = 0;
            for (ULONG j = 0; j < 4UL && (i + j) < count; j++) {
                UCHAR b = (Tx != NULL) ? Tx[done + i + j] : 0;
                word |= ((ULONG)b) << (8UL * j);
            }
            NvtWr(Ctx->Spi.Va, 0x10UL, word);
        }

        if ((done + count) < Len) {
            cmd |= (1UL << 4);
        }
        NvtWr(Ctx->Spi.Va, SPI_CMD, cmd | (paused ? 2UL : 1UL));
        KeStallExecutionProcessor(count * 8UL + 14UL);

        for (timeout = 0; timeout < 2000UL; timeout++) {
            if ((NvtRd(Ctx->Spi.Va, SPI_STATUS1) & 1UL) != 0) {
                break;
            }
            KeStallExecutionProcessor(10UL);
        }
        if (timeout == 2000UL) {
            NvtWr(Ctx->Spi.Va, SPI_CMD, SPI_CMD_BASE | 4UL);
            NvtWr(Ctx->Spi.Va, SPI_CMD, SPI_CMD_BASE);
            return STATUS_IO_TIMEOUT;
        }

        (VOID)NvtRd(Ctx->Spi.Va, SPI_STATUS);
        paused = ((done + count) < Len);
        for (ULONG i = 0; i < count; i += 4UL) {
            ULONG word = NvtRd(Ctx->Spi.Va, 0x14UL);
            for (ULONG j = 0; j < 4UL && (i + j) < count; j++) {
                if (Rx != NULL) {
                    Rx[done + i + j] = (UCHAR)(word >> (8UL * j));
                }
            }
        }
        done += count;
    }

    KeStallExecutionProcessor(5UL);
    return paused ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}

static NTSTATUS NvtSpiTransfer(
    _In_ PNVT_DEVICE_CTX Ctx,
    _In_reads_opt_(Len) const UCHAR *Tx,
    _Out_writes_opt_(Len) UCHAR *Rx,
    _In_ ULONG Len
)
{
    KIRQL oldIrql;
    NTSTATUS status;
    KeAcquireSpinLock(&Ctx->SpiLock, &oldIrql);
    status = NvtSpiTransferLocked(Ctx, Tx, Rx, Len);
    KeReleaseSpinLock(&Ctx->SpiLock, oldIrql);
    return status;
}

static NTSTATUS NvtSetPage(_In_ PNVT_DEVICE_CTX Ctx, _In_ ULONG Addr)
{
    UCHAR buf[3];
    buf[0] = 0xFF;
    buf[1] = (UCHAR)((Addr >> 15) & 0xFFUL);
    buf[2] = (UCHAR)((Addr >> 7) & 0xFFUL);
    return NvtSpiTransfer(Ctx, buf, NULL, sizeof(buf));
}

static NTSTATUS NvtReadNoPage(
    _In_ PNVT_DEVICE_CTX Ctx,
    _In_ UCHAR Off,
    _Out_writes_(Length) UCHAR *Data,
    _In_ ULONG Length
)
{
    UCHAR tx[128];
    UCHAR rx[128];
    NTSTATUS status;

    if (Length > 126UL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(tx, Length + 2UL);
    RtlZeroMemory(rx, Length + 2UL);
    tx[0] = (UCHAR)(Off & 0x7F);

    status = NvtSpiTransfer(Ctx, tx, rx, Length + 2UL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    RtlCopyMemory(Data, rx + 2, Length);
    return STATUS_SUCCESS;
}

static VOID NvtLatchAndFlush(_In_ PNVT_DEVICE_CTX Ctx)
{
    UCHAR tmp[8] = { 0 };
    (VOID)NvtSetPage(Ctx, NVT_EVENT_BUF);
    (VOID)NvtReadNoPage(Ctx, 0x00, tmp, sizeof(tmp));
}

static BOOLEAN NvtIsAllFf(_In_reads_(6) const UCHAR *B)
{
    for (ULONG i = 0; i < 6UL; i++) {
        if (B[i] != 0xFF) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN NvtIsFwInfoEcho(_In_reads_(6) const UCHAR *B)
{
    return (B[0] == 0x0A && B[1] == 0xF5 && B[2] == 0x10 &&
            B[3] == 0x24 && B[4] == 0x04 && B[5] == 0x38);
}

static BOOLEAN NvtChecksumOk(_In_reads_(NVT_REPORT_LEN) const UCHAR *B)
{
    UCHAR sum = 0;
    for (ULONG i = 0; i < 64UL; i++) {
        sum = (UCHAR)(sum + B[i]);
    }
    return ((UCHAR)((UCHAR)(~sum) + 1U) == B[64]);
}

static VOID NvtSubmitHidReport(_In_ PNVT_DEVICE_CTX Ctx, _In_ PNVT_HID_TOUCH_REPORT Report)
{
    KIRQL oldIrql;
    PIRP irpToComplete = NULL;

    KeAcquireSpinLock(&Ctx->ReadQueueLock, &oldIrql);
    while (!IsListEmpty(&Ctx->ReadQueue)) {
        PLIST_ENTRY entry = RemoveHeadList(&Ctx->ReadQueue);
        PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
        if (IoSetCancelRoutine(irp, NULL) != NULL) {
            irpToComplete = irp;
            break;
        }
        /* Already cancelled; cancel routine will complete it after dropping lock. */
        InitializeListHead(entry);
    }
    if (irpToComplete == NULL) {
        Ctx->PendingReport = *Report;
        Ctx->HasPendingReport = TRUE;
    }
    KeReleaseSpinLock(&Ctx->ReadQueueLock, oldIrql);

    if (irpToComplete != NULL) {
        PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(irpToComplete);
        ULONG outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
        if (irpToComplete->UserBuffer != NULL && outLen >= sizeof(*Report)) {
            RtlCopyMemory(irpToComplete->UserBuffer, Report, sizeof(*Report));
            irpToComplete->IoStatus.Information = sizeof(*Report);
            irpToComplete->IoStatus.Status = STATUS_SUCCESS;
            if (Ctx->HidReportsSent < 3UL) {
                Ctx->HidReportsSent++;
                NvtLogHex("WIN_NVT: hid rep#", Ctx->HidReportsSent, 2);
            }
        } else {
            irpToComplete->IoStatus.Information = 0;
            irpToComplete->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
        }
        IoCompleteRequest(irpToComplete, IO_NO_INCREMENT);
    }
}

VOID NvtCancelReadIrp(_Inout_ PDEVICE_OBJECT DeviceObject, _Inout_ _IRQL_uses_cancel_ PIRP Irp)
{
    PNVT_DEVICE_CTX ctx = NvtCtx(DeviceObject);
    KIRQL oldIrql;

    IoReleaseCancelSpinLock(Irp->CancelIrql);
    KeAcquireSpinLock(&ctx->ReadQueueLock, &oldIrql);
    if (!IsListEmpty(&Irp->Tail.Overlay.ListEntry)) {
        RemoveEntryList(&Irp->Tail.Overlay.ListEntry);
        InitializeListHead(&Irp->Tail.Overlay.ListEntry);
    }
    KeReleaseSpinLock(&ctx->ReadQueueLock, oldIrql);

    Irp->IoStatus.Information = 0;
    Irp->IoStatus.Status = STATUS_CANCELLED;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

static VOID NvtDrainReadQueue(_In_ PNVT_DEVICE_CTX Ctx, _In_ NTSTATUS Status)
{
    LIST_ENTRY done;
    KIRQL oldIrql;

    InitializeListHead(&done);
    KeAcquireSpinLock(&Ctx->ReadQueueLock, &oldIrql);
    while (!IsListEmpty(&Ctx->ReadQueue)) {
        PLIST_ENTRY entry = RemoveHeadList(&Ctx->ReadQueue);
        PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
        if (IoSetCancelRoutine(irp, NULL) != NULL) {
            InsertTailList(&done, entry);
        } else {
            InitializeListHead(entry);
        }
    }
    Ctx->HasPendingReport = FALSE;
    KeReleaseSpinLock(&Ctx->ReadQueueLock, oldIrql);

    while (!IsListEmpty(&done)) {
        PLIST_ENTRY entry = RemoveHeadList(&done);
        PIRP irp = CONTAINING_RECORD(entry, IRP, Tail.Overlay.ListEntry);
        irp->IoStatus.Information = 0;
        irp->IoStatus.Status = Status;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
}

static VOID NvtReleaseAll(_In_ PNVT_DEVICE_CTX Ctx)
{
    NVT_HID_TOUCH_REPORT rep;
    UCHAR count = 0;

    RtlZeroMemory(&rep, sizeof(rep));
    rep.ReportId = NVT_REPORT_ID_TOUCH;

    for (ULONG w = 0; w < NVT_MAX_FINGERS; w++) {
        if (Ctx->Down[w]) {
            rep.Contacts[count].FlagsId = (UCHAR)((w & 0x3FUL) << 2); /* Tip=0, InRange=0 */
            rep.Contacts[count].X = Ctx->LastX[w];
            rep.Contacts[count].Y = Ctx->LastY[w];
            count++;
            Ctx->Down[w] = FALSE;
        }
    }
    if (count > 0) {
        rep.ContactCount = count;
        NvtSubmitHidReport(Ctx, &rep);
    }
}

static VOID NvtProcessPacket(_In_ PNVT_DEVICE_CTX Ctx, _In_reads_(NVT_REPORT_LEN) const UCHAR *Buf)
{
    BOOLEAN seen[NVT_MAX_FINGERS] = { FALSE };
    USHORT nx[NVT_MAX_FINGERS] = { 0 };
    USHORT ny[NVT_MAX_FINGERS] = { 0 };
    BOOLEAN recover = TRUE;
    BOOLEAN wdt = TRUE;
    BOOLEAN changed = FALSE;
    NVT_HID_TOUCH_REPORT rep;
    UCHAR count = 0;

    for (ULONG i = 0; i < 6UL; i++) {
        if (Buf[i] != 0x77) {
            recover = FALSE;
        }
        if (Buf[i] != 0xFD && Buf[i] != 0xFE) {
            wdt = FALSE;
        }
    }
    if (recover || wdt) {
        return;
    }

    for (ULONG i = 0; i < NVT_MAX_FINGERS; i++) {
        ULONG at = 6UL * i;
        ULONG which = (ULONG)(Buf[at] >> 3);
        ULONG kind = (ULONG)(Buf[at] & 0x07);
        ULONG x, y;

        if (kind != 1UL && kind != 2UL) {
            continue;
        }
        if (which == 0UL || which > NVT_MAX_FINGERS) {
            return;
        }
        which--;
        if (seen[which]) {
            return;
        }
        x = (((ULONG)Buf[at + 1]) << 4) | (ULONG)(Buf[at + 3] >> 4);
        y = (((ULONG)Buf[at + 2]) << 4) | (ULONG)(Buf[at + 3] & 0x0F);
        if (x > NVT_PANEL_WIDTH || y > NVT_PANEL_HEIGHT) {
            return;
        }
        if (x >= NVT_PANEL_WIDTH) {
            x = NVT_PANEL_WIDTH - 1UL;
        }
        if (y >= NVT_PANEL_HEIGHT) {
            y = NVT_PANEL_HEIGHT - 1UL;
        }
        seen[which] = TRUE;
        nx[which] = (USHORT)x;
        ny[which] = (USHORT)y;
    }

    RtlZeroMemory(&rep, sizeof(rep));
    rep.ReportId = NVT_REPORT_ID_TOUCH;

    for (ULONG w = 0; w < NVT_MAX_FINGERS; w++) {
        if (seen[w]) {
            if (!Ctx->Down[w] || nx[w] != Ctx->LastX[w] || ny[w] != Ctx->LastY[w]) {
                changed = TRUE;
            }
            rep.Contacts[count].FlagsId = (UCHAR)(0x03U | ((w & 0x3FUL) << 2)); /* Tip=1, InRange=1 */
            rep.Contacts[count].X = nx[w];
            rep.Contacts[count].Y = ny[w];
            count++;
            Ctx->LastX[w] = nx[w];
            Ctx->LastY[w] = ny[w];
            Ctx->Down[w] = TRUE;
        } else if (Ctx->Down[w]) {
            changed = TRUE;
            rep.Contacts[count].FlagsId = (UCHAR)((w & 0x3FUL) << 2); /* Tip=0, InRange=0 */
            rep.Contacts[count].X = Ctx->LastX[w];
            rep.Contacts[count].Y = Ctx->LastY[w];
            count++;
            Ctx->Down[w] = FALSE;
        }
    }

    if (changed) {
        rep.ContactCount = count;
        NvtSubmitHidReport(Ctx, &rep);
    }
}

VOID NvtPollThread(_In_ PVOID StartContext)
{
    PNVT_DEVICE_CTX ctx = (PNVT_DEVICE_CTX)StartContext;
    UCHAR buf[NVT_REPORT_LEN];
    LARGE_INTEGER delay;
    ULONG pktLogs = 0;
    ULONG irqLogs = 0;
    ULONG hbTicks = 0;
    ULONG slot3Color = 0x00FFFFUL;

    NvtLatchAndFlush(ctx);
    NvtLogHex("WIN_NVT: poll start irq=", NvtIrqLevel(ctx) ? 1ULL : 0ULL, 1);
    NvtFbBeacon(3UL, slot3Color); /* CYAN: poll thread running */

    for (;;) {
        BOOLEAN irqLow;
        ULONG waitMs = 2UL;

        if (KeReadStateEvent(&ctx->StopEvent) != 0) {
            break;
        }

        irqLow = !NvtIrqLevel(ctx);
        if (irqLow) {
            waitMs = 1UL;
            ctx->HighTicks = 0;
            if (ctx->AutoResync) {
                NvtLatchAndFlush(ctx);
            }
            RtlZeroMemory(buf, sizeof(buf));
            if (!NT_SUCCESS(NvtReadNoPage(ctx, 0x00, buf, NVT_REPORT_LEN))) {
                ctx->Errors++;
            } else {
                ctx->Errors = 0;
                if (NvtIsAllFf(buf)) {
                    ctx->FfStreak++;
                    if (!ctx->AutoResync && ctx->FfStreak >= 2UL) {
                        NvtLatchAndFlush(ctx);
                        if (NT_SUCCESS(NvtReadNoPage(ctx, 0x00, buf, NVT_REPORT_LEN)) &&
                            !NvtIsAllFf(buf) && !NvtIsFwInfoEcho(buf)) {
                            ctx->ResyncOk++;
                            if (ctx->ResyncOk >= 2UL) {
                                ctx->AutoResync = TRUE;
                            }
                        }
                    }
                } else {
                    ctx->FfStreak = 0;
                }

                if (NvtIsFwInfoEcho(buf)) {
                    (VOID)NvtReadNoPage(ctx, 0x00, buf, NVT_REPORT_LEN);
                }

                if (!NvtIsAllFf(buf) && !NvtIsFwInfoEcho(buf)) {
                    BOOLEAN ok = NvtChecksumOk(buf);
                    if (++pktLogs <= 5UL) {
                        NvtLogPkt("WIN_NVT: pkt#", pktLogs, ok, buf, buf[64]);
                    }
                    slot3Color = ok ? 0xFFFFFFUL : 0xFF0000UL;
                    NvtFbBeacon(3UL, slot3Color); /* WHITE=ok, RED=raw */
                    if (ok) {
                        NvtProcessPacket(ctx, buf);
                    }
                } else if (++irqLogs <= 5UL) {
                    NvtLogPkt("WIN_NVT: raw#", irqLogs, FALSE, buf, buf[64]);
                }
            }

            if (ctx->Errors >= 10UL) {
                NvtReleaseAll(ctx);
                NvtHwSpi3Setup(ctx);
                delay.QuadPart = -50000LL; /* 5 ms */
                (VOID)KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &delay);
                NvtLatchAndFlush(ctx);
                ctx->Errors = 0;
                ctx->FfStreak = 0;
            }
        } else {
            ctx->FfStreak = 0;
            if (++ctx->HighTicks >= 20UL) {
                NvtReleaseAll(ctx);
                ctx->HighTicks = 20UL;
            }
        }

        if ((++hbTicks % 250UL) == 0UL) {
            NvtFbBeacon(0UL, 0x00FF00UL);
            NvtFbBeacon(1UL, 0x0088FFUL);
            NvtFbBeacon(2UL, 0xFFFF00UL);
            NvtFbBeacon(3UL, slot3Color);
        }

        delay.QuadPart = -((LONGLONG)waitMs * 10000LL);
        if (KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &delay) == STATUS_WAIT_0) {
            break;
        }
    }

    NvtReleaseAll(ctx);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID NvtUnmapRegion(_Inout_ NVT_MMIO_REGION *R)
{
    if (R->Va != NULL) {
        MmUnmapIoSpace(R->Va, R->Len);
        R->Va = NULL;
        R->Len = 0;
    }
}

static NTSTATUS NvtMapRegion(_Out_ NVT_MMIO_REGION *R, _In_ PHYSICAL_ADDRESS Pa, _In_ SIZE_T Len)
{
    R->Va = (PUCHAR)MmMapIoSpaceEx(Pa, Len, PAGE_READWRITE | PAGE_NOCACHE);
    if (R->Va == NULL) {
        R->Len = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    R->Len = Len;
    return STATUS_SUCCESS;
}

static VOID NvtCleanupAll(_In_ PNVT_DEVICE_CTX Ctx)
{
    if (Ctx->ThreadRunning && Ctx->PollThread != NULL) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        (VOID)KeWaitForSingleObject(Ctx->PollThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Ctx->PollThread);
        Ctx->PollThread = NULL;
        Ctx->ThreadRunning = FALSE;
    }
    NvtDrainReadQueue(Ctx, STATUS_CANCELLED);
    if (g_FbVa != NULL) {
        MmUnmapIoSpace(g_FbVa, g_FbLen);
        g_FbVa = NULL;
        g_FbLen = 0;
        g_FbTried = FALSE;
    }
    NvtUnmapRegion(&Ctx->Spi);
    NvtUnmapRegion(&Ctx->Gpio);
    NvtUnmapRegion(&Ctx->Top);
    NvtUnmapRegion(&Ctx->Infra);
    NvtUnmapRegion(&Ctx->IoCfgRt);
    NvtUnmapRegion(&Ctx->IoCfgLt);
}

NTSTATUS NvtSyncCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    if (Context != NULL) {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS NvtForwardIrpSync(_In_ PNVT_DEVICE_CTX Ctx, _Inout_ PIRP Irp)
{
    KEVENT evt;
    NTSTATUS status;

    KeInitializeEvent(&evt, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, NvtSyncCompletion, &evt, TRUE, TRUE, TRUE);
    status = IoCallDriver(Ctx->Lower, Irp);
    if (status == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&evt, Executive, KernelMode, FALSE, NULL);
        status = Irp->IoStatus.Status;
    }
    return status;
}

static NTSTATUS NvtStartHardware(
    _In_ PNVT_DEVICE_CTX Ctx,
    _In_opt_ PCM_RESOURCE_LIST ResourcesTranslated
)
{
    HANDLE threadHandle = NULL;
    NTSTATUS status;

    if (ResourcesTranslated == NULL) {
        NvtLog("WIN_NVT: StartHw NULL resources\r\n");
        NvtFbBeacon(1UL, 0xFF0000UL); /* RED: missing resources */
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    NvtLogHex("WIN_NVT: StartHw lists=", ResourcesTranslated->Count, 2);

    for (ULONG l = 0; l < ResourcesTranslated->Count; l++) {
        PCM_FULL_RESOURCE_DESCRIPTOR full = &ResourcesTranslated->List[l];
        ULONG count = full->PartialResourceList.Count;
        NvtLogHex("WIN_NVT: StartHw count=", count, 2);

        for (ULONG i = 0; i < count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &full->PartialResourceList.PartialDescriptors[i];
            if (d->Type != CmResourceTypeMemory) {
                continue;
            }
            ULONGLONG base = (ULONGLONG)d->u.Memory.Start.QuadPart;
            SIZE_T len = (SIZE_T)d->u.Memory.Length;
            NvtLogHex("WIN_NVT: mem pa=0x", base, 8);

            if (base == MT6785_SPI3_PHYS) {
                status = NvtMapRegion(&Ctx->Spi, d->u.Memory.Start, len);
            } else if (base == MT6785_GPIO_PHYS) {
                status = NvtMapRegion(&Ctx->Gpio, d->u.Memory.Start, len);
            } else if (base == MT6785_TOP_PHYS) {
                status = NvtMapRegion(&Ctx->Top, d->u.Memory.Start, len);
            } else if (base == MT6785_INFRA_PHYS) {
                status = NvtMapRegion(&Ctx->Infra, d->u.Memory.Start, len);
            } else if (base == MT6785_IOCFG_RT_PHYS) {
                status = NvtMapRegion(&Ctx->IoCfgRt, d->u.Memory.Start, len);
            } else if (base == MT6785_IOCFG_LT_PHYS) {
                status = NvtMapRegion(&Ctx->IoCfgLt, d->u.Memory.Start, len);
            } else {
                status = STATUS_SUCCESS;
            }
            if (!NT_SUCCESS(status)) {
                NvtCleanupAll(Ctx);
                return status;
            }
        }
    }

    if (Ctx->Spi.Va == NULL || Ctx->Gpio.Va == NULL || Ctx->Top.Va == NULL ||
        Ctx->Infra.Va == NULL || Ctx->IoCfgRt.Va == NULL || Ctx->IoCfgLt.Va == NULL) {
        NvtLog("nvt: missing MMIO region\r\n");
        NvtFbBeacon(1UL, 0xFF0000UL); /* RED: missing MMIO */
        NvtCleanupAll(Ctx);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NvtLog("nvt: all 6 MMIO regions mapped\r\n");
    NvtFbBeacon(1UL, 0x0088FFUL); /* BLUE: all 6 MMIO mapped */

    NvtHwSpi3Setup(Ctx);
    NvtFbBeacon(2UL, 0xFFFF00UL); /* YELLOW: direct HID minidriver ready */

    KeClearEvent(&Ctx->StopEvent);
    status = PsCreateSystemThread(
        &threadHandle,
        THREAD_ALL_ACCESS,
        NULL,
        NULL,
        NULL,
        NvtPollThread,
        Ctx
    );
    if (!NT_SUCCESS(status)) {
        NvtCleanupAll(Ctx);
        return status;
    }

    status = ObReferenceObjectByHandle(
        threadHandle,
        THREAD_ALL_ACCESS,
        *PsThreadType,
        KernelMode,
        (PVOID *)&Ctx->PollThread,
        NULL
    );
    ZwClose(threadHandle);
    if (!NT_SUCCESS(status)) {
        Ctx->PollThread = NULL;
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        NvtCleanupAll(Ctx);
        return status;
    }
    Ctx->ThreadRunning = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS NvtHidCreateClose(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Information = 0;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

NTSTATUS NvtHidInternalIoctl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp
)
{
    PNVT_DEVICE_CTX ctx = NvtCtx(DeviceObject);
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    ULONG info = 0;

    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        if (Irp->UserBuffer == NULL || outLen < sizeof(g_NvtHidDescriptor)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(Irp->UserBuffer, &g_NvtHidDescriptor, sizeof(g_NvtHidDescriptor));
            info = sizeof(g_NvtHidDescriptor);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        if (Irp->UserBuffer == NULL || outLen < sizeof(g_NvtHidReportDesc)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(Irp->UserBuffer, g_NvtHidReportDesc, sizeof(g_NvtHidReportDesc));
            info = sizeof(g_NvtHidReportDesc);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        if (Irp->UserBuffer == NULL || outLen < sizeof(HID_DEVICE_ATTRIBUTES)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            PHID_DEVICE_ATTRIBUTES attr = (PHID_DEVICE_ATTRIBUTES)Irp->UserBuffer;
            RtlZeroMemory(attr, sizeof(*attr));
            attr->Size = sizeof(*attr);
            attr->VendorID = NVT_VENDOR_ID;
            attr->ProductID = NVT_PRODUCT_ID;
            attr->VersionNumber = NVT_VERSION_NUMBER;
            info = sizeof(*attr);
            status = STATUS_SUCCESS;
        }
        break;

    case IOCTL_HID_GET_STRING:
    {
        ULONG strId = (ULONG)((ULONG_PTR)stack->Parameters.DeviceIoControl.Type3InputBuffer & 0xFFFFUL);
        PCWSTR src = NULL;
        ULONG bytes = 0;
        if (strId == HID_STRING_ID_IMANUFACTURER) {
            src = L"RMX2001";
            bytes = sizeof(L"RMX2001");
        } else if (strId == HID_STRING_ID_IPRODUCT) {
            src = L"NT36672C Touch Screen";
            bytes = sizeof(L"NT36672C Touch Screen");
        } else if (strId == HID_STRING_ID_ISERIALNUMBER) {
            src = L"0001";
            bytes = sizeof(L"0001");
        }
        if (src == NULL) {
            status = STATUS_NOT_SUPPORTED;
        } else if (Irp->UserBuffer == NULL || outLen < bytes) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(Irp->UserBuffer, src, bytes);
            info = bytes;
            status = STATUS_SUCCESS;
        }
        break;
    }

    case IOCTL_HID_GET_FEATURE:
    {
        PHID_XFER_PACKET pkt = (PHID_XFER_PACKET)Irp->UserBuffer;
        if (pkt != NULL && pkt->reportId == NVT_REPORT_ID_MAXCNT &&
            pkt->reportBuffer != NULL && pkt->reportBufferLen >= 2UL) {
            pkt->reportBuffer[0] = NVT_REPORT_ID_MAXCNT;
            pkt->reportBuffer[1] = (UCHAR)NVT_MAX_FINGERS;
            info = 2UL;
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_INVALID_DEVICE_REQUEST;
        }
        break;
    }

    case IOCTL_HID_READ_REPORT:
    {
        KIRQL oldIrql;
        BOOLEAN havePending = FALSE;
        NVT_HID_TOUCH_REPORT pending;

        if (Irp->UserBuffer == NULL || outLen < sizeof(NVT_HID_TOUCH_REPORT)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(&pending, sizeof(pending));
        KeAcquireSpinLock(&ctx->ReadQueueLock, &oldIrql);
        if (ctx->HasPendingReport) {
            pending = ctx->PendingReport;
            ctx->HasPendingReport = FALSE;
            havePending = TRUE;
        } else {
            InitializeListHead(&Irp->Tail.Overlay.ListEntry);
            IoMarkIrpPending(Irp);
            IoSetCancelRoutine(Irp, NvtCancelReadIrp);
            if (Irp->Cancel && IoSetCancelRoutine(Irp, NULL) != NULL) {
                KeReleaseSpinLock(&ctx->ReadQueueLock, oldIrql);
                Irp->IoStatus.Information = 0;
                Irp->IoStatus.Status = STATUS_CANCELLED;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_CANCELLED;
            }
            InsertTailList(&ctx->ReadQueue, &Irp->Tail.Overlay.ListEntry);
            KeReleaseSpinLock(&ctx->ReadQueueLock, oldIrql);
            return STATUS_PENDING;
        }
        KeReleaseSpinLock(&ctx->ReadQueueLock, oldIrql);

        if (havePending) {
            RtlCopyMemory(Irp->UserBuffer, &pending, sizeof(pending));
            info = sizeof(pending);
            status = STATUS_SUCCESS;
            if (ctx->HidReportsSent < 3UL) {
                ctx->HidReportsSent++;
                NvtLogHex("WIN_NVT: hid rep#", ctx->HidReportsSent, 2);
            }
        }
        break;
    }

    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    Irp->IoStatus.Information = info;
    Irp->IoStatus.Status = status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

NTSTATUS NvtHidSystemControl(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp
)
{
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(NvtLower(DeviceObject), Irp);
}

NTSTATUS NvtHidPower(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp
)
{
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(NvtLower(DeviceObject), Irp);
}

NTSTATUS NvtHidPnp(
    _In_ PDEVICE_OBJECT DeviceObject,
    _Inout_ PIRP Irp
)
{
    PNVT_DEVICE_CTX ctx = NvtCtx(DeviceObject);
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status;

    switch (stack->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = NvtForwardIrpSync(ctx, Irp);
        if (NT_SUCCESS(status)) {
            status = NvtStartHardware(ctx, stack->Parameters.StartDevice.AllocatedResourcesTranslated);
        }
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;

    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_QUERY_STOP_DEVICE:
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ctx->Lower, Irp);

    case IRP_MN_CANCEL_REMOVE_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
        Irp->IoStatus.Status = STATUS_SUCCESS;
        status = NvtForwardIrpSync(ctx, Irp);
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
    case IRP_MN_REMOVE_DEVICE:
        NvtCleanupAll(ctx);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ctx->Lower, Irp);

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(ctx->Lower, Irp);
    }
}

NTSTATUS NvtHidAddDevice(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PDEVICE_OBJECT FunctionalDeviceObject
)
{
    PNVT_DEVICE_CTX ctx = NvtCtx(FunctionalDeviceObject);
    UNREFERENCED_PARAMETER(DriverObject);

    NvtLog("WIN_NVT: HidAddDevice ENTER\r\n");
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Fdo = FunctionalDeviceObject;
    ctx->Lower = NvtLower(FunctionalDeviceObject);
    KeInitializeSpinLock(&ctx->SpiLock);
    KeInitializeSpinLock(&ctx->ReadQueueLock);
    InitializeListHead(&ctx->ReadQueue);
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);

    FunctionalDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    NvtLog("WIN_NVT: HidAddDevice OK\r\n");
    return STATUS_SUCCESS;
}

VOID NvtHidUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    NvtLog("WIN_NVT: Unload\r\n");
}

NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
{
    HID_MINIDRIVER_REGISTRATION hidReg;
    NTSTATUS status;

    NvtLog("WIN_NVT: HID Minidriver v3.0 ENTER\r\n");
    NvtFbBeacon(0UL, 0x00FF00UL); /* GREEN: DriverEntry entered */

    DriverObject->MajorFunction[IRP_MJ_CREATE] = NvtHidCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = NvtHidCreateClose;
    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = NvtHidInternalIoctl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = NvtHidPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = NvtHidPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = NvtHidSystemControl;
    DriverObject->DriverExtension->AddDevice = NvtHidAddDevice;
    DriverObject->DriverUnload = NvtHidUnload;

    RtlZeroMemory(&hidReg, sizeof(hidReg));
    hidReg.Revision = HID_REVISION;
    hidReg.DriverObject = DriverObject;
    hidReg.RegistryPath = RegistryPath;
    hidReg.DeviceExtensionSize = sizeof(NVT_DEVICE_CTX);
    hidReg.DevicesArePolled = FALSE;

    status = HidRegisterMinidriver(&hidReg);
    NvtLogHex("WIN_NVT: HidRegisterMinidriver st=0x", (ULONG)status, 8);
    if (!NT_SUCCESS(status)) {
        NvtFbBeacon(0UL, 0xFF0000UL);
    }
    return status;
}
