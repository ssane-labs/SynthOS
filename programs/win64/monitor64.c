/* The monitor as Windows programs ask about it: EnumDisplayDevices for the adapter and the monitor on it (its name
   and PnP id from the EDID), the refresh rate of the current mode, and the display configuration API that browsers
   and games use for the monitor's own name (QueryDisplayConfig, DisplayConfigGetDeviceInfo). */
#include <stdio.h>
#include <windows.h>

int main(void)
{
    DISPLAY_DEVICEW adapter = {.cb = sizeof(adapter)}, monitor = {.cb = sizeof(monitor)};
    if (!EnumDisplayDevicesW(NULL, 0, &adapter, 0)) {
        printf("monitor64 no adapter\n");
        return 1;
    }
    BOOL got = EnumDisplayDevicesW(adapter.DeviceName, 0, &monitor, 0);
    printf("monitor64 adapter %ls, monitor %d %ls | %ls | %ls\n", adapter.DeviceName, got, monitor.DeviceName,
           monitor.DeviceString, monitor.DeviceID);
    DEVMODEW dm = {.dmSize = sizeof(dm)};
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm))
        printf("monitor64 mode %lux%lu %lu Hz\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);

    UINT32 npaths = 0, nmodes = 0;
    LONG r = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &npaths, &nmodes);
    printf("monitor64 config sizes %ld %u %u\n", r, npaths, nmodes);
    DISPLAYCONFIG_PATH_INFO paths[4];
    DISPLAYCONFIG_MODE_INFO modes[8];
    npaths = 4, nmodes = 8;
    r = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &npaths, paths, &nmodes, modes, NULL);
    printf("monitor64 query %ld %u paths %u modes\n", r, npaths, nmodes);
    for (UINT32 i = 0; r == ERROR_SUCCESS && i < npaths; i++) {
        DISPLAYCONFIG_PATH_INFO *p = &paths[i];
        DISPLAYCONFIG_TARGET_DEVICE_NAME target = {0};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = p->targetInfo.adapterId;
        target.header.id = p->targetInfo.id;
        LONG t = DisplayConfigGetDeviceInfo(&target.header);
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {0};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = p->sourceInfo.adapterId;
        source.header.id = p->sourceInfo.id;
        LONG s = DisplayConfigGetDeviceInfo(&source.header);
        UINT16 maker = (UINT16)(target.edidManufactureId >> 8 | target.edidManufactureId << 8);
        printf("monitor64 target %ld \"%ls\" edid %d maker %c%c%c product %04X, source %ld %ls, %u/%u Hz\n", t,
               target.monitorFriendlyDeviceName, target.flags.edidIdsValid, 'A' - 1 + (maker >> 10 & 31),
               'A' - 1 + (maker >> 5 & 31), 'A' - 1 + (maker & 31), target.edidProductCodeId, s,
               source.viewGdiDeviceName, p->targetInfo.refreshRate.Numerator, p->targetInfo.refreshRate.Denominator);
        DISPLAYCONFIG_SOURCE_MODE *sm = &modes[p->sourceInfo.modeInfoIdx].sourceMode;
        printf("monitor64 source mode %ux%u\n", sm->width, sm->height);
    }
    return 0;
}
