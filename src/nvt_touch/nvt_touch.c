/*
 * RMX2001 (MT6785T) NT36672C SPI3 Touch Driver (KMDF / HID skeleton).
 *
 * Verified hardware parameters from RMX2001 XNU bring-up (redwood_nvt.c):
 *   - SPI3 base: 0x11013000 (size 0x1000)
 *   - Panel:     1080 x 2400 (EVENT_BUF 1080 x 2408)
 *   - Bus:       SPI mode 0, active-low chip select
 */
#include <ntddk.h>
#include <wdf.h>

#define MT6785_SPI3_BASE       0x11013000UL
#define MT6785_SPI3_SIZE       0x1000UL
#define NVT_PANEL_WIDTH        1080
#define NVT_PANEL_HEIGHT       2400

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD NvtTouchDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE NvtTouchPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE NvtTouchReleaseHardware;

typedef struct _NVT_DEVICE_CTX {
    PVOID Spi3Va;
    SIZE_T Spi3Len;
} NVT_DEVICE_CTX, *PNVT_DEVICE_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(NVT_DEVICE_CTX, NvtGetContext)

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, NvtTouchDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS
NvtTouchDeviceAdd(
    _In_ WDFDRIVER Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = NvtTouchPrepareHardware;
    pnp.EvtDeviceReleaseHardware = NvtTouchReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, NVT_DEVICE_CTX);

    WDFDEVICE device;
    NTSTATUS status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
NvtTouchPrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    PNVT_DEVICE_CTX ctx = NvtGetContext(Device);
    ctx->Spi3Va = NULL;
    ctx->Spi3Len = 0;

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (d->Type == CmResourceTypeMemory) {
            ctx->Spi3Va = MmMapIoSpaceEx(d->u.Memory.Start, d->u.Memory.Length, PAGE_READWRITE | PAGE_NOCACHE);
            ctx->Spi3Len = d->u.Memory.Length;
            break;
        }
    }
    return (ctx->Spi3Va != NULL) ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

NTSTATUS
NvtTouchReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PNVT_DEVICE_CTX ctx = NvtGetContext(Device);
    if (ctx->Spi3Va != NULL) {
        MmUnmapIoSpace(ctx->Spi3Va, ctx->Spi3Len);
        ctx->Spi3Va = NULL;
        ctx->Spi3Len = 0;
    }
    return STATUS_SUCCESS;
}
