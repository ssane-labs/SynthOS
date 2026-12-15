/* A real USB HID device through Windows' in-box HidUsb driver: the test hands QEMU's USB keyboard to Windows
   drivers first (usbdriver 0627:0001 windows), so it is listed as USB\VID_0627&PID_0001 with the service HidUsb.
   This program finds its collection the way games and device tools do (GUID_DEVINTERFACE_HID), reads its
   attributes, strings and capabilities, asks for an input report (GET_REPORT), sends an output report (the
   keyboard's lights, as SET_REPORT: it has no OUT pipe), and leaves a read waiting at the interrupt pipe, which
   it then cancels. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

#define HID(name) __typeof__(name) *p##name = (void *)proc("hid.dll", #name)

/* the collection of the QEMU device: its path and description */
static int find_qemu(char *path, size_t cap, char *desc, size_t dcap)
{
    GUID guid;
    HID(HidD_GetHidGuid);
    pHidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsA(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return 0;
    SP_DEVICE_INTERFACE_DATA iface = {.cbSize = sizeof(iface)};
    int n = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &iface); i++) {
        char buf[512];
        SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buf;
        detail->cbSize = sizeof(*detail);
        SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
        if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buf), NULL, &dev))
            continue;
        if (!strstr(detail->DevicePath, "vid_0627") && !strstr(detail->DevicePath, "VID_0627"))
            continue;
        if (!n++) {
            snprintf(path, cap, "%s", detail->DevicePath);
            SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_DEVICEDESC, NULL, (BYTE *)desc, (DWORD)dcap, NULL);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

/* the USB device itself, as Device Manager lists it: its description and service */
static void usb_node(char *desc, size_t dcap, char *service, size_t scap)
{
    HDEVINFO set = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
    for (DWORD i = 0; set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        char id[200] = "";
        SetupDiGetDeviceInstanceIdA(set, &dev, id, sizeof(id), NULL);
        if (strncmp(id, "USB\\VID_0627&PID_0001", 21))
            continue;
        SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_DEVICEDESC, NULL, (BYTE *)desc, (DWORD)dcap, NULL);
        SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_SERVICE, NULL, (BYTE *)service, (DWORD)scap, NULL);
        break;
    }
    if (set != INVALID_HANDLE_VALUE)
        SetupDiDestroyDeviceInfoList(set);
}

static void narrow(const WCHAR *w, char *out, size_t cap)
{
    size_t i = 0;
    for (; w[i] && i + 1 < cap; i++)
        out[i] = (char)w[i];
    out[i] = 0;
}

int main(int argc, char **argv)
{
    HID(HidD_GetAttributes);
    HID(HidD_GetPreparsedData);
    HID(HidD_FreePreparsedData);
    HID(HidD_GetProductString);
    HID(HidD_GetManufacturerString);
    HID(HidD_GetInputReport);
    HID(HidD_SetOutputReport);
    HID(HidP_GetCaps);
    if (!pHidD_GetAttributes || !pHidP_GetCaps || !pHidD_SetOutputReport) {
        printf("hidusb functions missing\n");
        return 1;
    }
    char udesc[128] = "", service[64] = "";
    usb_node(udesc, sizeof(udesc), service, sizeof(service));
    printf("hidusb device \"%s\" service %s\n", udesc, service);

    /* the device's stack comes up as the system notices it: a moment, as on Windows after plugging in */
    char path[512] = "", desc[128] = "";
    int found = 0;
    for (int i = 0; i < 100 && !(found = find_qemu(path, sizeof(path), desc, sizeof(desc))); i++)
        Sleep(20);
    printf("hidusb collections %d desc \"%s\"\n", found, desc);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    printf("hidusb open %d\n", h != INVALID_HANDLE_VALUE);
    if (h == INVALID_HANDLE_VALUE)
        return 1;

    HIDD_ATTRIBUTES attrs = {.Size = sizeof(attrs)};
    BOOL ok = pHidD_GetAttributes(h, &attrs);
    printf("hidusb attributes %d vid %04x pid %04x\n", ok, attrs.VendorID, attrs.ProductID);
    WCHAR w[64] = {0};
    char product[64] = "", maker[64] = "";
    pHidD_GetProductString(h, w, sizeof(w)), narrow(w, product, sizeof(product));
    pHidD_GetManufacturerString(h, w, sizeof(w)), narrow(w, maker, sizeof(maker));
    printf("hidusb strings \"%s\" \"%s\"\n", product, maker);

    PHIDP_PREPARSED_DATA ppd = NULL;
    ok = pHidD_GetPreparsedData(h, &ppd);
    HIDP_CAPS caps = {0};
    NTSTATUS st = ok ? pHidP_GetCaps(ppd, &caps) : 0;
    printf("hidusb caps %lx usage %x:%x lengths %u %u\n", (unsigned long)st, caps.UsagePage, caps.Usage,
           caps.InputReportByteLength, caps.OutputReportByteLength);

    /* an input report on request: the keys held now (none) */
    UCHAR in[16] = {0};
    ok = pHidD_GetInputReport(h, in, caps.InputReportByteLength);
    int keys = 0;
    for (int i = 1; i < caps.InputReportByteLength; i++)
        keys += in[i] != 0;
    printf("hidusb input report %d keys %d\n", ok, keys);

    /* the lights: Num Lock and Caps Lock */
    UCHAR out[2] = {0, 0x03};
    ok = pHidD_SetOutputReport(h, out, caps.OutputReportByteLength ? caps.OutputReportByteLength : 2);
    printf("hidusb output report %d\n", ok);

    /* "khidusb64 key": a key pressed while the read waits ends it with that key's report */
    if (argc > 1 && !strcmp(argv[1], "key")) {
        OVERLAPPED kov = {.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL)};
        UCHAR rep[16] = {0};
        DWORD got = 0;
        BOOL r = ReadFile(h, rep, caps.InputReportByteLength, &got, &kov);
        if (!r && GetLastError() == ERROR_IO_PENDING && WaitForSingleObject(kov.hEvent, 30000) == WAIT_OBJECT_0)
            r = GetOverlappedResult(h, &kov, &got, FALSE);
        printf("hidusb key %d bytes %lu usage %02x\n", r, (unsigned long)got, rep[3]);
        CloseHandle(kov.hEvent);
    }

    /* a read with nothing typed waits at the interrupt pipe until it is cancelled */
    OVERLAPPED ov = {.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL)};
    DWORD n = 0;
    ok = ReadFile(h, in, caps.InputReportByteLength, &n, &ov);
    DWORD pending = !ok ? GetLastError() : 0;
    DWORD wait = WaitForSingleObject(ov.hEvent, 200);
    CancelIo(h);
    BOOL got = GetOverlappedResult(h, &ov, &n, TRUE);
    printf("hidusb read pending %d waited %d cancelled %d\n", pending == ERROR_IO_PENDING, wait == WAIT_TIMEOUT,
           !got && GetLastError() == ERROR_OPERATION_ABORTED);
    CloseHandle(ov.hEvent);
    pHidD_FreePreparsedData(ppd);
    CloseHandle(h);
    printf("hidusb done\n");
    return 0;
}
