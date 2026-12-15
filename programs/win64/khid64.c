/* Installs the HID test minidriver (synthhid.sys) on a root-enumerated device from an INF of class HIDClass, the
   way a virtual game controller's setup does, then uses the game pad the way games and controller tools do: found
   through GUID_DEVINTERFACE_HID, opened with CreateFile, described by hid.dll (attributes, strings, preparsed
   data, capabilities), and driven with output and feature reports while its input reports are read with ReadFile
   and taken apart with HidP_ calls. Then the device is removed and its collection goes away. */
#include <stdio.h>
#include <string.h>
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>

static const GUID guid_hidclass = {0x745a17a0, 0x74d3, 0x11d0, {0xb6, 0xfe, 0x00, 0xa0, 0xc9, 0x0f, 0x57, 0xda}};

static const char inf[] =
    "[Version]\r\nSignature=\"$WINDOWS NT$\"\r\nClass=HIDClass\r\nClassGUID={745a17a0-74d3-11d0-b6fe-00a0c90f57da}\r\n"
    "Provider=%Maker%\r\nDriverVer=12/15/2026,1.0.0.0\r\n\r\n"
    "[Manufacturer]\r\n%Maker%=Models,NTamd64\r\n\r\n"
    "[Models.NTamd64]\r\n%Desc% = Inst, Root\\SynthHid\r\n\r\n"
    "[DestinationDirs]\r\nDefaultDestDir = 12\r\n\r\n"
    "[Inst.NT]\r\nCopyFiles = Inst.Copy\r\n\r\n[Inst.Copy]\r\nsynthhid.sys\r\n\r\n"
    "[Inst.NT.Services]\r\nAddService = SynthHid, 0x00000002, Svc\r\n\r\n"
    "[Svc]\r\nServiceType = 1\r\nStartType = 3\r\nErrorControl = 1\r\nServiceBinary = %12%\\synthhid.sys\r\n\r\n"
    "[SourceDisksNames]\r\n1 = %Disk%,,,\r\n\r\n[SourceDisksFiles]\r\nsynthhid.sys = 1\r\n\r\n"
    "[Strings]\r\nMaker = \"SynthOS Labs\"\r\nDesc = \"SynthOS HID Game Pad\"\r\nDisk = \"Disk 1\"\r\n";

static FARPROC proc(const char *dll, const char *name)
{
    HMODULE m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

#define HID(name) __typeof__(name) *p##name = (void *)proc("hid.dll", #name)

/* the HID collections present: the first one's path and instance, how many there are */
static int find_hid(char *path, size_t cap, char *instance, size_t icap, char *desc, size_t dcap)
{
    GUID guid;
    HID(HidD_GetHidGuid);
    pHidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsA(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return -1;
    SP_DEVICE_INTERFACE_DATA iface = {.cbSize = sizeof(iface)};
    int n = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &iface); i++) {
        char buf[512];
        SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (void *)buf;
        detail->cbSize = sizeof(*detail);
        SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
        if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(buf), NULL, &dev))
            continue;
        if (!n++ && path) {
            snprintf(path, cap, "%s", detail->DevicePath);
            SetupDiGetDeviceInstanceIdA(set, &dev, instance, (DWORD)icap, NULL);
            SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_DEVICEDESC, NULL, (BYTE *)desc, (DWORD)dcap, NULL);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

static void narrow(const WCHAR *w, char *out, size_t cap)
{
    size_t i = 0;
    for (; w[i] && i + 1 < cap; i++)
        out[i] = (char)w[i];
    out[i] = 0;
}

int main(void)
{
    HID(HidD_GetAttributes);
    HID(HidD_GetPreparsedData);
    HID(HidD_FreePreparsedData);
    HID(HidD_GetProductString);
    HID(HidD_GetManufacturerString);
    HID(HidD_GetSerialNumberString);
    HID(HidD_GetFeature);
    HID(HidD_SetFeature);
    HID(HidD_GetInputReport);
    HID(HidD_SetOutputReport);
    HID(HidD_GetNumInputBuffers);
    HID(HidD_SetNumInputBuffers);
    HID(HidP_GetCaps);
    HID(HidP_GetButtonCaps);
    HID(HidP_GetValueCaps);
    HID(HidP_GetLinkCollectionNodes);
    HID(HidP_GetUsages);
    HID(HidP_GetUsageValue);
    HID(HidP_GetScaledUsageValue);
    HID(HidP_InitializeReportForID);
    HID(HidP_SetUsageValueArray);
    HID(HidP_GetData);
    HID(HidP_MaxUsageListLength);
    HID(HidP_UsageListDifference);
    if (!pHidD_GetAttributes || !pHidP_GetCaps || !pHidP_UsageListDifference) {
        printf("hid functions missing\n");
        return 1;
    }

    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char *slash = strrchr(path, '\\');
    strcpy(slash ? slash + 1 : path, "synthhid.sys");
    CreateDirectoryA("C:\\hidtest", NULL);
    BOOL copied = CopyFileA(path, "C:\\hidtest\\synthhid.sys", FALSE);
    HANDLE f = CreateFileA("C:\\hidtest\\synthhid.inf", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD done = 0;
    WriteFile(f, inf, sizeof(inf) - 1, &done, NULL);
    CloseHandle(f);
    int before = find_hid(NULL, 0, NULL, 0, NULL, 0);

    /* the device, as a virtual controller's setup creates it, and its driver from the INF */
    HDEVINFO set = SetupDiCreateDeviceInfoList(&guid_hidclass, NULL);
    SP_DEVINFO_DATA dev = {.cbSize = sizeof(dev)};
    BOOL created = SetupDiCreateDeviceInfoA(set, "HIDClass", &guid_hidclass, NULL, NULL, DICD_GENERATE_ID, &dev);
    static const char hwid[] = "Root\\SynthHid\0";
    BOOL prop = created && SetupDiSetDeviceRegistryPropertyA(set, &dev, SPDRP_HARDWAREID, (const BYTE *)hwid,
                                                             sizeof(hwid));
    BOOL registered = prop && SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev);
    BOOL(WINAPI * update)(HWND, const char *, const char *, DWORD, BOOL *) =
        (void *)proc("newdev.dll", "UpdateDriverForPlugAndPlayDevicesA");
    BOOL reboot = FALSE;
    BOOL installed = update && update(NULL, "Root\\SynthHid", "C:\\hidtest\\synthhid.inf", 1, &reboot);
    printf("hid install created %d registered %d installed %d copied %d err %lu\n", created, registered, installed,
           copied, installed ? 0 : GetLastError());

    char hid_path[512] = "", instance[200] = "", desc[128] = "";
    int count = find_hid(hid_path, sizeof(hid_path), instance, sizeof(instance), desc, sizeof(desc));
    printf("hid collections %d new %d\n", count, count - before);
    printf("hid instance %.22s desc \"%s\"\n", instance, desc);
    HANDLE h = CreateFileA(hid_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    printf("hid open %d\n", h != INVALID_HANDLE_VALUE);
    if (h == INVALID_HANDLE_VALUE) {
        printf("hid open error %lu path %s\n", GetLastError(), hid_path);
        return 1;
    }

    HIDD_ATTRIBUTES attrs = {.Size = sizeof(attrs)};
    BOOL ok = pHidD_GetAttributes(h, &attrs);
    printf("hid attributes %d vid %04x pid %04x version %04x\n", ok, attrs.VendorID, attrs.ProductID,
           attrs.VersionNumber);
    WCHAR w[64] = {0};
    char product[64] = "", maker[64] = "", serial[64] = "";
    pHidD_GetProductString(h, w, sizeof(w)), narrow(w, product, sizeof(product));
    pHidD_GetManufacturerString(h, w, sizeof(w)), narrow(w, maker, sizeof(maker));
    pHidD_GetSerialNumberString(h, w, sizeof(w)), narrow(w, serial, sizeof(serial));
    printf("hid strings \"%s\" \"%s\" \"%s\"\n", product, maker, serial);

    PHIDP_PREPARSED_DATA ppd = NULL;
    ok = pHidD_GetPreparsedData(h, &ppd);
    HIDP_CAPS caps = {0};
    NTSTATUS st = ok ? pHidP_GetCaps(ppd, &caps) : 0;
    printf("hid caps %lx usage %x:%x lengths %u %u %u\n", (unsigned long)st, caps.UsagePage, caps.Usage,
           caps.InputReportByteLength, caps.OutputReportByteLength, caps.FeatureReportByteLength);
    printf("hid caps buttons %u values %u indices %u output values %u feature values %u nodes %u\n",
           caps.NumberInputButtonCaps, caps.NumberInputValueCaps, caps.NumberInputDataIndices,
           caps.NumberOutputValueCaps, caps.NumberFeatureValueCaps, caps.NumberLinkCollectionNodes);
    HIDP_BUTTON_CAPS bcaps[4] = {0};
    USHORT nb = 4;
    st = pHidP_GetButtonCaps(HidP_Input, bcaps, &nb, ppd);
    printf("hid button caps %lx n %u page %x range %d %u-%u id %u indices %u-%u\n", (unsigned long)st, nb,
           bcaps[0].UsagePage, bcaps[0].IsRange, bcaps[0].Range.UsageMin, bcaps[0].Range.UsageMax,
           bcaps[0].ReportID, bcaps[0].Range.DataIndexMin, bcaps[0].Range.DataIndexMax);
    HIDP_VALUE_CAPS vcaps[4] = {0};
    USHORT nv = 4;
    st = pHidP_GetValueCaps(HidP_Input, vcaps, &nv, ppd);
    int hat = -1;
    for (int i = 0; i < nv; i++)
        if (!vcaps[i].IsRange && vcaps[i].NotRange.Usage == 0x39)
            hat = i;
    printf("hid value caps %lx n %u x %ld..%ld bits %u hat %d null %d physical %ld..%ld units %lx\n",
           (unsigned long)st, nv, vcaps[0].LogicalMin, vcaps[0].LogicalMax, vcaps[0].BitSize, hat >= 0,
           hat >= 0 && vcaps[hat].HasNull, hat >= 0 ? vcaps[hat].PhysicalMin : 0,
           hat >= 0 ? vcaps[hat].PhysicalMax : 0, hat >= 0 ? vcaps[hat].Units : 0);
    HIDP_LINK_COLLECTION_NODE nodes[4];
    ULONG nn = 4;
    st = pHidP_GetLinkCollectionNodes(nodes, &nn, ppd);
    printf("hid nodes %lx n %lu usage %x:%x type %u max usages %lu\n", (unsigned long)st, nn,
           nodes[0].LinkUsagePage, nodes[0].LinkUsage, nodes[0].CollectionType,
           pHidP_MaxUsageListLength(HidP_Input, HID_USAGE_PAGE_BUTTON, ppd));

    /* an output report: the game pad sends it back as input */
    UCHAR out[3] = {2, 0x05, 0x20}, in[16] = {0};
    DWORD n = 0;
    ok = WriteFile(h, out, sizeof(out), &n, NULL);
    printf("hid write %d bytes %lu\n", ok, n);
    n = 0;
    ok = ReadFile(h, in, caps.InputReportByteLength, &n, NULL);
    printf("hid read %d bytes %lu id %u\n", ok, n, in[0]);
    USAGE usages[8] = {0};
    ULONG nu = 8;
    st = pHidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, usages, &nu, ppd, (PCHAR)in,
                         caps.InputReportByteLength);
    ULONG x = 0;
    LONG y = 0, angle = 0;
    NTSTATUS sx = pHidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, HID_USAGE_GENERIC_X, &x, ppd,
                                      (PCHAR)in, caps.InputReportByteLength);
    NTSTATUS sy = pHidP_GetScaledUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, HID_USAGE_GENERIC_Y, &y, ppd,
                                            (PCHAR)in, caps.InputReportByteLength);
    NTSTATUS sh = pHidP_GetScaledUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, 0x39, &angle, ppd, (PCHAR)in,
                                            caps.InputReportByteLength);
    printf("hid buttons %lx n %lu %u %u x %lx %lu y %lx %ld hat %lx %ld\n", (unsigned long)st, nu, usages[0],
           usages[1], (unsigned long)sx, x, (unsigned long)sy, y, (unsigned long)sh, angle);
    HIDP_DATA data[16];
    ULONG nd = 16;
    st = pHidP_GetData(HidP_Input, data, &nd, ppd, (PCHAR)in, caps.InputReportByteLength);
    printf("hid data %lx n %lu\n", (unsigned long)st, nd);

    /* the same through the output report's value array, built with hid.dll, sent with HidD_SetOutputReport */
    UCHAR rep[8] = {0}, vals[2] = {0x80, 0x10};
    st = pHidP_InitializeReportForID(HidP_Output, 2, ppd, (PCHAR)rep, caps.OutputReportByteLength);
    NTSTATUS sa = pHidP_SetUsageValueArray(HidP_Output, 0xff00, 0, 1, (PCHAR)vals, 2, ppd, (PCHAR)rep,
                                           caps.OutputReportByteLength);
    ok = pHidD_SetOutputReport(h, rep, caps.OutputReportByteLength);
    UCHAR in2[16] = {0};
    n = 0;
    BOOL rd = ReadFile(h, in2, caps.InputReportByteLength, &n, NULL);
    USAGE now[8] = {0}, prev[8] = {usages[0], usages[1]}, brk[8], make[8];
    nu = 8;
    pHidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, now, &nu, ppd, (PCHAR)in2, caps.InputReportByteLength);
    pHidP_UsageListDifference(prev, now, brk, make, 8);
    printf("hid output report %lx %lx sent %d read %d button %u released %u %u pressed %u\n", (unsigned long)st,
           (unsigned long)sa, ok, rd, now[0], brk[0], brk[1], make[0]);
    UCHAR last[8] = {1};
    ok = pHidD_GetInputReport(h, last, caps.InputReportByteLength);
    printf("hid input report %d same %d\n", ok, !memcmp(last, in2, caps.InputReportByteLength));

    UCHAR feat[8] = {3};
    ok = pHidD_GetFeature(h, feat, caps.FeatureReportByteLength);
    printf("hid feature %d %02x %02x %02x %02x\n", ok, feat[1], feat[2], feat[3], feat[4]);
    UCHAR set_feat[5] = {3, 1, 2, 3, 4};
    BOOL sf = pHidD_SetFeature(h, set_feat, sizeof(set_feat));
    memset(feat, 0, sizeof(feat));
    feat[0] = 3;
    ok = pHidD_GetFeature(h, feat, caps.FeatureReportByteLength);
    printf("hid feature set %d read %d %02x %02x %02x %02x\n", sf, ok, feat[1], feat[2], feat[3], feat[4]);
    ULONG buffers = 0;
    BOOL gb = pHidD_GetNumInputBuffers(h, &buffers);
    BOOL sb = pHidD_SetNumInputBuffers(h, 64);
    ULONG buffers2 = 0;
    pHidD_GetNumInputBuffers(h, &buffers2);
    printf("hid buffers %d %lu set %d %lu\n", gb, buffers, sb, buffers2);

    /* several reports queued, then read in one call */
    for (int i = 0; i < 3; i++) {
        UCHAR o[3] = {2, (UCHAR)(1 << i), (UCHAR)i};
        WriteFile(h, o, 3, &n, NULL);
    }
    UCHAR many[32] = {0};
    n = 0;
    rd = ReadFile(h, many, sizeof(many), &n, NULL);
    printf("hid queued read %d bytes %lu buttons %u %u %u\n", rd, n, many[1], many[6], many[11]);
    pHidD_FreePreparsedData(ppd);
    CloseHandle(h);

    /* the device removed, as devcon remove does it: its collection leaves */
    BOOL removed = SetupDiCallClassInstaller(DIF_REMOVE, set, &dev);
    SetupDiDestroyDeviceInfoList(set);
    int after = find_hid(NULL, 0, NULL, 0, NULL, 0);
    h = CreateFileA(hid_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    printf("hid removed %d collections %d gone %d\n", removed, after - before, h == INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    return 0;
}
