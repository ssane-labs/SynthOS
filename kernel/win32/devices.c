#include <synth/net.h>
#include <synth/string.h>

#include "win32.h"

#define ERROR_NOT_SUPPORTED 50u
#define ERROR_NO_MORE_ITEMS 259u
#define ERROR_NOT_FOUND 1168u
#define ERROR_CANCELLED 1223u
#define ERROR_NO_SUCH_DEVINST 0xe000020bu
#define HIDP_STATUS_INVALID_PREPARSED_DATA 0xc0110001u
#define CR_NO_SUCH_DEVNODE 13u
#define CR_MACHINE_UNAVAILABLE 0x31u
#define TRUST_E_NOSIGNATURE 0x800b0100u
#define PDH_CSTATUS_NO_OBJECT 0xc0000bb8u
#define PDH_NO_DATA 0x800007d5u
#define PDH_INVALID_DATA 0xc0000bc6u
#define TBS_E_TPM_NOT_FOUND 0x8028400fu
#define NTE_NOT_SUPPORTED 0x80090029u
#define E_NOTIMPL 0x80004001u
#define E_HANDLE 0x80070006u
#define TYPE_E_ELEMENTNOTFOUND 0x8002802bu
#define JET_ERR_FEATURE_NOT_AVAILABLE ((uint32_t)-1001)

#define ARGS(n)                                                                                                        \
    struct args##n {                                                                                                   \
        uint32_t v[n];                                                                                                 \
    }
ARGS(1);
ARGS(2);
ARGS(3);
ARGS(4);
ARGS(5);
ARGS(6);
ARGS(7);
ARGS(8);
ARGS(9);
ARGS(10);
ARGS(11);

#define STUB(name, n, value, error)                                                                                    \
    static uint32_t WINAPI name(struct args##n a)                                                                      \
    {                                                                                                                  \
        UNUSED(a);                                                                                                     \
        if (error)                                                                                                     \
            w32_set_error(error);                                                                                      \
        return value;                                                                                                  \
    }

/* setupapi and cfgmgr32: the device tree itself is devtree.c; here what changes devices */
STUB(CM_Request_Device_EjectW, 5, CR_NO_SUCH_DEVNODE, 0)
STUB(CM_Request_Device_Eject_ExW, 6, CR_NO_SUCH_DEVNODE, 0)
STUB(CM_Disconnect_Machine, 1, 0, 0)

/* only the local machine can be "connected" */
static uint32_t WINAPI CM_Connect_MachineW(const uint16_t *name, uint32_t *machine)
{
    if (name && name[0])
        return CR_MACHINE_UNAVAILABLE;
    *machine = 0;
    return 0;
}

STUB(SetupDiOpenDevRegKey, 6, 0xffffffffu, ERROR_NOT_FOUND)
STUB(SetupDiOpenDeviceInterfaceW, 4, 0, ERROR_NO_SUCH_DEVINST)
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* the 64-bit kernel's are in devtree.c */
STUB(SetupDiCallClassInstaller, 3, 0, ERROR_NO_SUCH_DEVINST)
STUB(SetupDiRemoveDevice, 2, 0, ERROR_NO_SUCH_DEVINST)
#endif
STUB(SetupDiSetClassInstallParamsW, 4, 0, ERROR_NO_SUCH_DEVINST)

static const struct w32_export setupapi_exports[] = {
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG)
    W32_FN(SetupDiCallClassInstaller),
    W32_FN(SetupDiRemoveDevice),
#endif
    W32_FN(SetupDiSetClassInstallParamsW),
    W32_AS("SetupDiSetClassInstallParamsA", SetupDiSetClassInstallParamsW),
    W32_FN(SetupDiOpenDevRegKey),
    W32_FN(SetupDiOpenDeviceInterfaceW),
};

#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* the 64-bit kernel has the real hid.dll (hid.c) */
/* hid: no HID devices are opened through Windows paths */
STUB(HidD_GetAttributes, 2, 0, ERROR_NOT_SUPPORTED)
STUB(HidD_GetPreparsedData, 2, 0, ERROR_NOT_SUPPORTED)
STUB(HidD_GetString, 3, 0, ERROR_NOT_SUPPORTED)
STUB(HidP_Caps, 4, HIDP_STATUS_INVALID_PREPARSED_DATA, 0)
STUB(HidP_GetCaps, 2, HIDP_STATUS_INVALID_PREPARSED_DATA, 0)
STUB(HidP_Value, 8, HIDP_STATUS_INVALID_PREPARSED_DATA, 0)
STUB(HidP_GetUsagesEx, 7, HIDP_STATUS_INVALID_PREPARSED_DATA, 0)
STUB(HidP_GetLinkCollectionNodes, 3, HIDP_STATUS_INVALID_PREPARSED_DATA, 0)

static void WINAPI HidD_GetHidGuid(uint8_t *guid)
{
    static const uint8_t hid[16] = {0xb2, 0x55, 0x1e, 0x4d, 0x6f, 0xf1, 0xcf, 0x11,
                                    0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
    memcpy(guid, hid, 16);
}

static const struct w32_export hid_exports[] = {
    W32_FN(HidD_GetHidGuid),
    W32_AS("HidD_FreePreparsedData", w32_one1),
    W32_FN(HidD_GetAttributes),
    W32_FN(HidD_GetPreparsedData),
    W32_AS("HidD_GetProductString", HidD_GetString),
    W32_AS("HidD_GetManufacturerString", HidD_GetString),
    W32_AS("HidD_GetSerialNumberString", HidD_GetString),
    W32_AS("HidD_GetFeature", HidD_GetString),
    W32_AS("HidD_SetFeature", HidD_GetString),
    W32_AS("HidP_GetButtonCaps", HidP_Caps),
    W32_AS("HidP_GetValueCaps", HidP_Caps),
    W32_FN(HidP_GetCaps),
    W32_AS("HidP_GetScaledUsageValue", HidP_Value),
    W32_AS("HidP_GetUsageValue", HidP_Value),
    W32_FN(HidP_GetUsagesEx),
    W32_FN(HidP_GetLinkCollectionNodes),
};

#endif

STUB(CM_Get_DevNode_PropertyW, 6, CR_NO_SUCH_DEVNODE, 0)
static const struct w32_export cfgmgr32_exports[] = {
    W32_FN(CM_Get_DevNode_PropertyW),
    W32_FN(CM_Request_Device_EjectW),
    W32_AS("CM_Request_Device_EjectA", CM_Request_Device_EjectW),
    W32_FN(CM_Request_Device_Eject_ExW),
    W32_AS("CM_Request_Device_Eject_ExA", CM_Request_Device_Eject_ExW),
    W32_FN(CM_Connect_MachineW),
    W32_AS("CM_Connect_MachineA", CM_Connect_MachineW),
    W32_FN(CM_Disconnect_Machine),
    W32_AS("CM_Disconnect_MachineA", CM_Disconnect_Machine),
};

/* wintrust: nothing is Authenticode-signed here */
STUB(WinVerifyTrust, 3, TRUST_E_NOSIGNATURE, 0)
STUB(CryptCATAdminAcquireContext, 3, 0, ERROR_NOT_SUPPORTED)
STUB(CryptCATAdminCalcHashFromFileHandle, 4, 0, ERROR_NOT_SUPPORTED)
STUB(CryptCATAdminEnumCatalogFromHash, 5, 0, ERROR_NOT_FOUND)
STUB(CryptCATCatalogInfoFromContext, 3, 0, ERROR_NOT_SUPPORTED)

/* catalog files are not kept: opening one fails, so there is nothing to enumerate */
static HANDLE WINAPI CryptCATOpen(const WCHAR *file, DWORD flags, uintptr_t prov, DWORD version, DWORD encoding)
{
    UNUSED(file);
    UNUSED(flags);
    UNUSED(prov);
    UNUSED(version);
    UNUSED(encoding);
    w32_set_error(2);
    return (HANDLE)(intptr_t)-1;
}

static const struct w32_export wintrust_exports[] = {
    W32_FN(WinVerifyTrust),
    W32_FN(CryptCATOpen),
    W32_AS("CryptCATClose", w32_one1),
    W32_AS("CryptCATEnumerateAttr", w32_zero3),
    W32_AS("CryptCATEnumerateCatAttr", w32_zero2),
    W32_AS("CryptCATEnumerateMember", w32_zero2),
    W32_FN(CryptCATAdminAcquireContext),
    W32_AS("CryptCATAdminAcquireContext2", w32_fail5),
    W32_FN(CryptCATAdminCalcHashFromFileHandle),
    W32_AS("CryptCATAdminCalcHashFromFileHandle2", w32_fail5),
    W32_FN(CryptCATAdminEnumCatalogFromHash),
    W32_AS("CryptCATAdminReleaseCatalogContext", w32_one3),
    W32_AS("CryptCATAdminReleaseContext", w32_one2),
    W32_FN(CryptCATCatalogInfoFromContext),
    W32_AS("WTHelperGetProvCertFromChain", w32_zero2),
    W32_AS("WTHelperGetProvSignerFromChain", w32_zero4),
    W32_AS("WTHelperProvDataFromStateData", w32_zero1),
};

STUB(EvtCreateRenderContext, 3, 0, ERROR_NOT_SUPPORTED)
STUB(EvtNext, 6, 0, ERROR_NO_MORE_ITEMS)
STUB(EvtQuery, 4, 0, ERROR_NOT_SUPPORTED)
STUB(EvtRender, 7, 0, ERROR_NOT_SUPPORTED)

static const struct w32_export wevtapi_exports[] = {
    W32_AS("EvtClose", w32_one1), W32_FN(EvtCreateRenderContext), W32_FN(EvtNext), W32_FN(EvtQuery), W32_FN(EvtRender),
};

/* pdh: no performance counters */
STUB(PdhAddCounterW, 4, PDH_CSTATUS_NO_OBJECT, 0)
STUB(PdhCollectQueryData, 1, PDH_NO_DATA, 0)
STUB(PdhGetFormattedCounterValue, 4, PDH_INVALID_DATA, 0)

static uint32_t WINAPI PdhOpenQueryW(const WCHAR *source, uintptr_t data, HANDLE *query)
{
    UNUSED(source);
    UNUSED(data);
    if (query)
        *query = (HANDLE)0x5e7d0002u;
    return 0;
}

static const struct w32_export pdh_exports[] = {
    W32_FN(PdhOpenQueryW),
    W32_AS("PdhOpenQueryA", PdhOpenQueryW),
    W32_AS("PdhAddEnglishCounterW", PdhAddCounterW),
    W32_FN(PdhAddCounterW),
    W32_AS("PdhCloseQuery", w32_zero1),
    W32_FN(PdhCollectQueryData),
    W32_FN(PdhGetFormattedCounterValue),
    W32_AS("PdhRemoveCounter", w32_zero1),
};

/* dbghelp: symbols are not available */
STUB(SymFromAddr, 5, 0, ERROR_NOT_FOUND)
STUB(SymGetLineFromAddr64, 5, 0, ERROR_NOT_FOUND)
STUB(SymGetModuleInfo64, 4, 0, ERROR_NOT_FOUND)
STUB(SymGetSearchPathW, 3, 0, ERROR_NOT_SUPPORTED)
STUB(SymSrvGetFileIndexInfo, 3, 0, ERROR_NOT_SUPPORTED)
STUB(MiniDumpWriteDump, 7, 0, ERROR_NOT_SUPPORTED)

static DWORD WINAPI SymSetOptions(DWORD options)
{
    return options;
}

static const struct w32_export dbghelp_exports[] = {
    W32_AS("SymCleanup", w32_one1),
    W32_FN(SymFromAddr),
    W32_FN(SymGetLineFromAddr64),
    W32_FN(SymGetModuleInfo64),
    W32_FN(SymGetSearchPathW),
    W32_AS("SymInitialize", w32_one3),
    W32_AS("SymInitializeW", w32_one3),
    W32_FN(SymSetOptions),
    W32_AS("SymGetOptions", w32_zero0),
    W32_AS("SymSetSearchPathW", w32_one2),
    W32_AS("SymSetSearchPath", w32_one2),
    W32_AS("SymRefreshModuleList", w32_one1),
    W32_FN(SymSrvGetFileIndexInfo),
    W32_FN(MiniDumpWriteDump),
    W32_AS("StackWalk64", w32_zero9),
    W32_AS("SymFunctionTableAccess64", w32_zero3),
    W32_AS("SymGetModuleBase64", w32_zero3),
};

STUB(PSGetPropertyKeyFromName, 2, TYPE_E_ELEMENTNOTFOUND, 0)

/* VT_CLSID: the GUID in memory PropVariantClear frees */
static uint32_t WINAPI InitPropVariantFromCLSID(const void *clsid, uint16_t *pv)
{
    void *copy = clsid && pv ? w32_alloc(16) : NULL;
    if (!copy)
        return clsid && pv ? 0x8007000eu : 0x80070057u;
    memcpy(copy, clsid, 16);
    memset(pv, 0, 16);
    pv[0] = 72;
    *(void **)(pv + 4) = copy;
    return 0;
}

static const struct w32_export propsys_exports[] = {
    W32_FN(InitPropVariantFromCLSID),
    W32_FN(PSGetPropertyKeyFromName),
    W32_AS("VariantCompare", w32_zero2),
};

/* tbs / ncrypt: no TPM and no key storage provider */
STUB(Tbs2, 2, TBS_E_TPM_NOT_FOUND, 0)
STUB(Tbs7, 7, TBS_E_TPM_NOT_FOUND, 0)

static const struct w32_export tbs_exports[] = {
    W32_AS("Tbsi_GetDeviceInfo", Tbs2),
    W32_AS("Tbsi_Context_Create", Tbs2),
    W32_AS("Tbsip_Submit_Command", Tbs7),
    W32_AS("Tbsip_Context_Close", w32_zero1),
};

STUB(NCrypt2, 2, NTE_NOT_SUPPORTED, 0)
STUB(NCrypt3, 3, NTE_NOT_SUPPORTED, 0)
STUB(NCrypt5, 5, NTE_NOT_SUPPORTED, 0)
STUB(NCrypt6, 6, NTE_NOT_SUPPORTED, 0)
STUB(NCrypt8, 8, NTE_NOT_SUPPORTED, 0)

static const struct w32_export ncrypt_exports[] = {
    W32_AS("NCryptCreateClaim", NCrypt8),     W32_AS("NCryptCreatePersistedKey", NCrypt6),
    W32_AS("NCryptDeleteKey", NCrypt2),       W32_AS("NCryptExportKey", NCrypt8),
    W32_AS("NCryptFinalizeKey", NCrypt2),     W32_AS("NCryptFreeObject", w32_zero1),
    W32_AS("NCryptFreeBuffer", w32_zero1),    W32_AS("NCryptGetProperty", NCrypt6),
    W32_AS("NCryptImportKey", NCrypt8),       W32_AS("NCryptIsAlgSupported", NCrypt3),
    W32_AS("NCryptOpenKey", NCrypt5),         W32_AS("NCryptOpenStorageProvider", NCrypt3),
    W32_AS("NCryptSetProperty", NCrypt5),     W32_AS("NCryptSignHash", NCrypt8),
};

/* winspool: no printers */
static BOOL WINAPI EnumPrintersW(DWORD flags, const WCHAR *name, DWORD level, uint8_t *buf, DWORD size, DWORD *needed,
                                 DWORD *returned)
{
    UNUSED(flags);
    UNUSED(name);
    UNUSED(level);
    UNUSED(buf);
    UNUSED(size);
    if (needed)
        *needed = 0;
    if (returned)
        *returned = 0;
    return TRUE;
}

STUB(OpenPrinterW, 3, 0, ERROR_NOT_FOUND)
STUB(GetPrinterW, 5, 0, ERROR_NOT_FOUND)
STUB(GetPrinterDriverW, 6, 0, ERROR_NOT_FOUND)
STUB(GetDefaultPrinterW, 2, 0, ERROR_FILE_NOT_FOUND)

static const struct w32_export winspool_exports[] = {
    W32_FN(EnumPrintersW),
    W32_AS("EnumPrintersA", EnumPrintersW),
    W32_FN(OpenPrinterW),
    W32_AS("ClosePrinter", w32_one1),
    W32_FN(GetPrinterW),
    W32_FN(GetPrinterDriverW),
    W32_FN(GetDefaultPrinterW),
    W32_AS("DeviceCapabilitiesW", w32_neg5),
    W32_AS("DocumentPropertiesW", w32_neg6),
};

/* uxtheme: classic look, no theme data */
STUB(Theme5, 5, E_HANDLE, 0)
STUB(Theme6, 6, E_HANDLE, 0)
STUB(Theme7, 7, E_HANDLE, 0)
STUB(Theme2, 2, E_HANDLE, 0)
STUB(Theme3, 3, E_HANDLE, 0)
STUB(Theme4, 4, E_HANDLE, 0)
STUB(Theme8, 8, E_HANDLE, 0)
STUB(Theme9, 9, E_HANDLE, 0)
STUB(Theme10, 10, E_HANDLE, 0)

static uint32_t user32_call(const char *name, int index)
{
    typedef uint32_t WINAPI (*fn1)(int);
    fn1 f = (fn1)w32_builtin_lookup("user32.dll", name);
    return f ? f(index) : 0;
}

static uint32_t WINAPI ThemeSysColor(HANDLE theme, int index)
{
    UNUSED(theme);
    return user32_call("GetSysColor", index);
}

static uint32_t WINAPI ThemeSysBrush(HANDLE theme, int index)
{
    UNUSED(theme);
    return user32_call("GetSysColorBrush", index);
}

static uint32_t WINAPI ThemeSysSize(HANDLE theme, int index)
{
    UNUSED(theme);
    return user32_call("GetSystemMetrics", index);
}

static const struct w32_export uxtheme_exports[] = {
    W32_AS("OpenThemeData", w32_zero2),
    /* the unnamed dark-mode calls of Windows 10 1809 and later, which programs take by ordinal without checking */
    W32_AS("OpenNcThemeData", w32_zero2),
    W32_AS("RefreshImmersiveColorPolicyState", w32_zero0),
    W32_AS("GetIsImmersiveColorUsingHighContrast", w32_zero1),
    W32_AS("ShouldAppsUseDarkMode", w32_zero0),
    W32_AS("AllowDarkModeForWindow", w32_zero2),
    W32_AS("SetPreferredAppMode", w32_zero1),
    W32_AS("FlushMenuThemes", w32_zero0),
    W32_AS("IsDarkModeAllowedForWindow", w32_zero1),
    W32_AS("ShouldSystemUseDarkMode", w32_zero0),
    W32_AS("IsDarkModeAllowedForApp", w32_zero0),
    W32_AS("GetImmersiveColorFromColorSetEx", w32_zero4),
    W32_AS("GetImmersiveUserColorSetPreference", w32_zero2),
    W32_AS("GetImmersiveColorTypeFromName", w32_zero1),
    W32_AS("OpenThemeDataForDpi", w32_zero3),
    W32_AS("CloseThemeData", w32_zero1),
    W32_AS("IsThemeActive", w32_zero0),
    W32_AS("IsAppThemed", w32_zero0),
    W32_AS("SetWindowTheme", w32_zero3),
    W32_AS("DrawThemeBackground", Theme6),
    W32_AS("GetThemeBackgroundContentRect", Theme6),
    W32_AS("GetThemePartSize", Theme7),
    W32_AS("GetThemeColor", Theme5),
    W32_AS("GetThemeTransitionDuration", Theme6),
    W32_AS("DrawThemeBackgroundEx", Theme6),
    W32_AS("BufferedPaintInit", w32_zero0),
    W32_AS("BufferedPaintUnInit", w32_zero0),
    W32_AS("GetWindowTheme", w32_zero1),
    W32_AS("EnableThemeDialogTexture", w32_zero2),
    W32_AS("IsThemeDialogTextureEnabled", w32_zero1),
    W32_AS("GetThemeAppProperties", w32_zero0),
    W32_AS("SetThemeAppProperties", w32_zero1),
    W32_AS("EnableTheming", w32_zero1),
    W32_AS("IsThemePartDefined", w32_zero3),
    W32_AS("IsThemeBackgroundPartiallyTransparent", w32_zero3),
    W32_AS("GetThemeSysBool", w32_zero2),
    W32_AS("GetThemeSysColor", ThemeSysColor),
    W32_AS("GetThemeSysColorBrush", ThemeSysBrush),
    W32_AS("GetThemeSysSize", ThemeSysSize),
    W32_AS("GetThemeSysInt", Theme3),
    W32_AS("GetThemeSysFont", Theme3),
    W32_AS("GetThemeSysString", Theme4),
    W32_AS("GetCurrentThemeName", Theme6),
    W32_AS("GetThemeDocumentationProperty", Theme4),
    W32_AS("DrawThemeParentBackground", Theme3),
    W32_AS("DrawThemeText", Theme9),
    W32_AS("DrawThemeEdge", Theme8),
    W32_AS("DrawThemeIcon", Theme7),
    W32_AS("GetThemeTextExtent", Theme9),
    W32_AS("GetThemeTextMetrics", Theme5),
    W32_AS("GetThemeBackgroundExtent", Theme6),
    W32_AS("GetThemeBackgroundRegion", Theme6),
    W32_AS("HitTestThemeBackground", Theme10),
    W32_AS("GetThemeInt", Theme5),
    W32_AS("GetThemeBool", Theme5),
    W32_AS("GetThemeEnumValue", Theme5),
    W32_AS("GetThemePosition", Theme5),
    W32_AS("GetThemeRect", Theme5),
    W32_AS("GetThemeIntList", Theme5),
    W32_AS("GetThemePropertyOrigin", Theme5),
    W32_AS("GetThemeMetric", Theme6),
    W32_AS("GetThemeFont", Theme6),
    W32_AS("GetThemeString", Theme6),
    W32_AS("GetThemeFilename", Theme6),
    W32_AS("GetThemeMargins", Theme7),
    W32_AS("DrawThemeTextEx", Theme9),
    W32_AS("BeginBufferedPaint", w32_zero5),
    W32_AS("EndBufferedPaint", Theme2),
    W32_AS("BufferedPaintSetAlpha", Theme3),
    W32_AS("BeginBufferedAnimation", w32_zero8),
    W32_AS("EndBufferedAnimation", Theme2),
    W32_AS("BufferedPaintRenderAnimation", w32_zero2),
    W32_AS("BufferedPaintStopAllAnimations", w32_zero1),
};

static const struct w32_export dcomp_exports[] = {
    W32_AS("DCompositionCreateDevice", w32_notimpl3),
    W32_AS("DCompositionCreateDevice2", w32_notimpl3),
    W32_AS("DCompositionCreateSurfaceHandle", w32_notimpl3),
};

/* winusb / bluetooth: no devices */
STUB(Usb2, 2, 0, ERROR_NOT_SUPPORTED)
STUB(Usb3, 3, 0, ERROR_NOT_SUPPORTED)
STUB(Usb4, 4, 0, ERROR_NOT_SUPPORTED)
STUB(Usb6, 6, 0, ERROR_NOT_SUPPORTED)
STUB(Usb7, 7, 0, ERROR_NOT_SUPPORTED)

static const struct w32_export winusb_exports[] = {
    W32_AS("WinUsb_ControlTransfer", Usb7),        W32_AS("WinUsb_Free", w32_one1),
    W32_AS("WinUsb_GetAssociatedInterface", Usb3), W32_AS("WinUsb_GetOverlappedResult", Usb4),
    W32_AS("WinUsb_Initialize", Usb2),             W32_AS("WinUsb_ReadPipe", Usb6),
    W32_AS("WinUsb_ResetPipe", Usb2),              W32_AS("WinUsb_SetCurrentAlternateSetting", Usb2),
    W32_AS("WinUsb_WritePipe", Usb6),
};

STUB(BluetoothFind, 2, 0, ERROR_NO_MORE_ITEMS)
STUB(BluetoothGetRadioInfo, 2, ERROR_INVALID_HANDLE, 0)
STUB(BluetoothSdp, 4, ERROR_INVALID_PARAMETER, 0)

static const struct w32_export bthprops_exports[] = {
    W32_AS("BluetoothFindFirstRadio", BluetoothFind),
    W32_AS("BluetoothFindRadioClose", w32_one1),
    W32_AS("BluetoothFindFirstDevice", BluetoothFind),
    W32_AS("BluetoothFindNextDevice", BluetoothFind),
    W32_AS("BluetoothFindDeviceClose", w32_one1),
    W32_FN(BluetoothGetRadioInfo),
    W32_AS("BluetoothIsConnectable", w32_zero1),
    W32_AS("BluetoothEnableDiscovery", w32_zero2),
    W32_AS("BluetoothEnableIncomingConnections", w32_zero2),
    W32_AS("BluetoothSdpGetAttributeValue", BluetoothSdp),
    W32_AS("BluetoothSdpGetContainerElementData", BluetoothSdp),
};

static const struct w32_export comdlg32_exports[] = {
    W32_AS("PrintDlgExW", w32_notimpl1),
    W32_AS("CommDlgExtendedError", w32_zero0),
};

static DWORD WINAPI DhcpCApiInitialize(DWORD *version)
{
    if (version)
        *version = 2;
    return 0;
}

STUB(DhcpRequestParams, 11, ERROR_NOT_SUPPORTED, 0)

static const struct w32_export dhcpcsvc_exports[] = {
    W32_FN(DhcpCApiInitialize),
    W32_AS("DhcpCApiCleanup", w32_zero0),
    W32_FN(DhcpRequestParams),
};

/* esent: the Jet database engine is not available */
STUB(Jet1, 1, JET_ERR_FEATURE_NOT_AVAILABLE, 0)
STUB(Jet2, 2, JET_ERR_FEATURE_NOT_AVAILABLE, 0)
STUB(Jet4, 4, JET_ERR_FEATURE_NOT_AVAILABLE, 0)
STUB(Jet5, 5, JET_ERR_FEATURE_NOT_AVAILABLE, 0)
STUB(Jet6, 6, JET_ERR_FEATURE_NOT_AVAILABLE, 0)
STUB(Jet7, 7, JET_ERR_FEATURE_NOT_AVAILABLE, 0)
STUB(Jet8, 8, JET_ERR_FEATURE_NOT_AVAILABLE, 0)

static const struct w32_export esent_exports[] = {
    W32_AS("JetAttachDatabase2W", Jet4),     W32_AS("JetBeginSessionW", Jet4),
    W32_AS("JetCloseTable", Jet2),           W32_AS("JetCreateInstanceW", Jet2),
    W32_AS("JetGetTableColumnInfoW", Jet6),  W32_AS("JetInit", Jet1),
    W32_AS("JetMove", Jet4),                 W32_AS("JetOpenDatabaseW", Jet5),
    W32_AS("JetOpenTableW", Jet7),           W32_AS("JetRetrieveColumn", Jet8),
    W32_AS("JetSetSystemParameterW", Jet5),  W32_AS("JetTerm", Jet1),
};

STUB(CredUIPromptForWindowsCredentialsW, 9, ERROR_CANCELLED, 0)

static const struct w32_export credui_exports[] = {
    W32_FN(CredUIPromptForWindowsCredentialsW),
};

static const struct w32_export cryptui_exports[] = {
    W32_AS("CryptUIDlgCertMgr", w32_zero1),
    W32_AS("CryptUIDlgViewCertificateW", w32_zero2),
};

static const struct w32_export ndfapi_exports[] = {
    W32_AS("NdfCloseIncident", w32_zero1),
    W32_AS("NdfCreateWebIncident", w32_notimpl2),
    W32_AS("NdfExecuteDiagnosis", w32_notimpl2),
};

/* what the Steam client probes: no services, event logs, mixers, TCP tables or device nodes */
STUB(CancelSynchronousIo, 1, 0, ERROR_NOT_FOUND)
STUB(SetSystemPowerState, 2, 0, 5u)
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
STUB(StartServiceW, 3, 0, 1058u)
STUB(ControlService, 3, 0, 1062u)
#endif
STUB(OpenEventLogA, 2, 0, 5u)
STUB(ReadEventLogW, 7, 0, 38u)
STUB(mixer3, 3, 6, 0)
STUB(mixer1, 1, 6, 0)
STUB(wave_message, 4, 6, 0)
STUB(GetIfEntry2, 1, 2, 0)
STUB(ConvertInterfaceGuidToLuid, 2, 87, 0)
STUB(CompleteAuthToken, 2, 0x80090302u, 0)
STUB(WSASendMsg, 6, 0xffffffffu, 10045u)
STUB(VariantChangeType, 4, 0x80020005u, 0)
static const struct w32_export probe_setupapi[] = {
    W32_FN(CM_Request_Device_EjectW),
    W32_AS("CM_Request_Device_EjectA", CM_Request_Device_EjectW),
    W32_FN(CM_Request_Device_Eject_ExW),
    W32_AS("CM_Request_Device_Eject_ExA", CM_Request_Device_Eject_ExW),
    W32_FN(CM_Connect_MachineW),
    W32_AS("CM_Connect_MachineA", CM_Connect_MachineW),
    W32_AS("CM_Disconnect_MachineA", CM_Disconnect_Machine),
};

static const struct w32_export probe_kernel32[] = {
    W32_FN(CancelSynchronousIo),
    W32_FN(SetSystemPowerState),
};

static const struct w32_export probe_advapi32[] = {
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(StartServiceW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("StartServiceA", StartServiceW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(ControlService),
#endif
    W32_FN(OpenEventLogA),
    W32_AS("OpenEventLogW", OpenEventLogA),
    W32_AS("CloseEventLog", w32_one1),
    W32_FN(ReadEventLogW),
};

static const struct w32_export probe_winmm[] = {
    W32_AS("mixerSetControlDetails", mixer3),
    W32_AS("mixerGetControlDetailsA", mixer3),
    W32_AS("mixerGetLineControlsA", mixer3),
    W32_AS("mixerGetID", mixer3),
    W32_AS("mixerGetLineInfoA", mixer3),
    W32_AS("mixerGetDevCapsA", mixer3),
    W32_AS("mixerClose", mixer1),
    W32_AS("waveInClose", mixer1),
    W32_AS("waveInMessage", wave_message),
    W32_AS("waveOutMessage", wave_message),
};

/* The connection tables: MIB rows of the kernel's IPv4 sockets (addresses and ports in network order). Table classes
   up to 2 are the basic rows, the others add the owning process (Steam lets only its own web helper connect). */
static DWORD socket_table(void *table, DWORD *size, bool tcp, bool owner)
{
    struct net_socket_info list[NET_MAX_SOCKETS];
    int n = net_sockets(list, NET_MAX_SOCKETS);
    uint32_t cols = (tcp ? 5 : 2) + (owner ? 1 : 0), rows = 0;
    uint32_t row[6];
    for (int pass = 0; pass < 2; pass++) {
        uint32_t k = 0;
        for (int i = 0; i < n; i++) {
            if ((list[i].type == NET_TCP) != tcp || net_is_v6(list[i].local_ip) || net_is_v6(list[i].remote_ip))
                continue;
            if (pass) {
                uint32_t c = 0;
                if (tcp)
                    row[c++] = (uint32_t)list[i].state + 1;
                row[c++] = net_htonl(list[i].local_ip);
                row[c++] = net_htons(list[i].local_port);
                if (tcp) {
                    row[c++] = list[i].remote_port ? net_htonl(list[i].remote_ip) : 0;
                    row[c++] = net_htons(list[i].remote_port);
                }
                if (owner)
                    row[c++] = list[i].owner ? list[i].owner : 4;
                memcpy((uint8_t *)table + 4 + k * cols * 4, row, cols * 4);
            }
            k++;
        }
        rows = k;
        DWORD need = 4 + rows * cols * 4;
        if (!pass && (!table || *size < need)) {
            *size = need;
            return ERROR_INSUFFICIENT_BUFFER;
        }
    }
    memcpy(table, &rows, 4);
    return 0;
}

static DWORD WINAPI GetExtendedTcpTable(void *table, DWORD *size, BOOL sort, ULONG af, ULONG cls, ULONG reserved)
{
    UNUSED(sort);
    UNUSED(reserved);
    if (af != 2 || cls > 8)
        return ERROR_NOT_SUPPORTED;
    return socket_table(table, size, true, cls > 2);
}

static DWORD WINAPI GetExtendedUdpTable(void *table, DWORD *size, BOOL sort, ULONG af, ULONG cls, ULONG reserved)
{
    UNUSED(sort);
    UNUSED(reserved);
    if (af != 2 || cls > 2)
        return ERROR_NOT_SUPPORTED;
    return socket_table(table, size, false, cls > 0);
}

static DWORD WINAPI GetTcpTable(void *table, DWORD *size, BOOL sort)
{
    UNUSED(sort);
    return socket_table(table, size, true, false);
}

static DWORD WINAPI GetUdpTable(void *table, DWORD *size, BOOL sort)
{
    UNUSED(sort);
    return socket_table(table, size, false, false);
}

static const struct w32_export probe_iphlpapi[] = {
    W32_FN(GetExtendedTcpTable),
    W32_FN(GetExtendedUdpTable),
    W32_FN(GetTcpTable),
    W32_FN(GetUdpTable),
    W32_FN(GetIfEntry2),
    W32_FN(ConvertInterfaceGuidToLuid),
};

static const struct w32_export probe_secur32[] = {
    W32_FN(CompleteAuthToken),
};

static const struct w32_export probe_ws2_32[] = {
    W32_FN(WSASendMsg),
};

static const struct w32_export probe_oleaut32[] = {
    W32_FN(VariantChangeType),
};

W32_EXPORTS(probe_setupapi_module, "setupapi.dll", probe_setupapi);
W32_EXPORTS(probe_kernel32_module, "kernel32.dll", probe_kernel32);
W32_EXPORTS(probe_advapi32_module, "advapi32.dll", probe_advapi32);
W32_EXPORTS(probe_winmm_module, "winmm.dll", probe_winmm);
W32_EXPORTS(probe_iphlpapi_module, "iphlpapi.dll", probe_iphlpapi);
W32_EXPORTS(probe_secur32_module, "secur32.dll", probe_secur32);
W32_EXPORTS(probe_ws2_32_module, "ws2_32.dll", probe_ws2_32);
W32_EXPORTS(probe_oleaut32_module, "oleaut32.dll", probe_oleaut32);
W32_EXPORTS(setupapi_module, "setupapi.dll", setupapi_exports);
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG)
W32_EXPORTS(hid_module, "hid.dll", hid_exports);
#endif
W32_EXPORTS(cfgmgr32_module, "cfgmgr32.dll", cfgmgr32_exports);
W32_EXPORTS(wintrust_module, "wintrust.dll", wintrust_exports);
W32_EXPORTS(wevtapi_module, "wevtapi.dll", wevtapi_exports);
W32_EXPORTS(pdh_module, "pdh.dll", pdh_exports);
W32_EXPORTS(dbghelp_module, "dbghelp.dll", dbghelp_exports);
W32_EXPORTS(propsys_module, "propsys.dll", propsys_exports);
W32_EXPORTS(tbs_module, "tbs.dll", tbs_exports);
W32_EXPORTS(ncrypt_module, "ncrypt.dll", ncrypt_exports);
W32_EXPORTS(winspool_module, "winspool.drv", winspool_exports);
static const char *const uxtheme_ordinals[] = {
    [47] = "DrawThemeBackgroundEx",
    [49] = "OpenNcThemeData",
    [95] = "GetImmersiveColorFromColorSetEx",
    [96] = "GetImmersiveUserColorSetPreference",
    [98] = "GetImmersiveColorTypeFromName",
    [104] = "RefreshImmersiveColorPolicyState",
    [106] = "GetIsImmersiveColorUsingHighContrast",
    [132] = "ShouldAppsUseDarkMode",
    [133] = "AllowDarkModeForWindow",
    [135] = "SetPreferredAppMode",
    [136] = "FlushMenuThemes",
    [137] = "IsDarkModeAllowedForWindow",
    [138] = "ShouldSystemUseDarkMode",
    [139] = "IsDarkModeAllowedForApp",
};
W32_EXPORTS(uxtheme_module, "uxtheme.dll", uxtheme_exports, .ordinals = uxtheme_ordinals,
            .ordinal_count = ARRAY_SIZE(uxtheme_ordinals));
W32_EXPORTS(dcomp_module, "dcomp.dll", dcomp_exports);
W32_EXPORTS(winusb_module, "winusb.dll", winusb_exports);
W32_EXPORTS(bthprops_module, "bthprops.cpl", bthprops_exports);
W32_EXPORTS(comdlg32_module, "comdlg32.dll", comdlg32_exports);
W32_EXPORTS(dhcpcsvc_module, "dhcpcsvc.dll", dhcpcsvc_exports);
W32_EXPORTS(esent_module, "esent.dll", esent_exports);
W32_EXPORTS(credui_module, "credui.dll", credui_exports);
W32_EXPORTS(cryptui_module, "cryptui.dll", cryptui_exports);
W32_EXPORTS(ndfapi_module, "ndfapi.dll", ndfapi_exports);

#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG)
/* the 32-bit kernel has no room for devtree.c and inf.c (it must stay below 3.5 MiB): an empty device tree */
STUB(CM_Locate_DevNode_ExW, 4, CR_NO_SUCH_DEVNODE, 0)
STUB(CM_Get_Device_IDW, 4, CR_NO_SUCH_DEVNODE, 0)
STUB(CM_Get_Parent, 3, CR_NO_SUCH_DEVNODE, 0)
STUB(CM_Locate_DevNodeW, 3, CR_NO_SUCH_DEVNODE, 0)
STUB(CM_Get_DevNode_Status, 4, 0xd, 0)
STUB(SetupDiGetClassDevsW, 4, 0x5e7d0001u, 0)
STUB(SetupDiGetClassDevsExW, 7, 0x5e7d0001u, 0)
STUB(SetupDiCreateDeviceInfoList, 2, 0x5e7d0001u, 0)
STUB(SetupDiEnumDeviceInfo, 3, 0, ERROR_NO_MORE_ITEMS)
STUB(SetupDiEnumDeviceInterfaces, 5, 0, ERROR_NO_MORE_ITEMS)
STUB(SetupDiGetDeviceInterfaceDetailW, 6, 0, ERROR_NO_MORE_ITEMS)
STUB(SetupDiGetDevicePropertyW, 8, 0, ERROR_NOT_FOUND)
STUB(SetupDiGetDeviceRegistryPropertyW, 7, 0, ERROR_NOT_FOUND)
STUB(SetupDiOpenDeviceInfoW, 5, 0, ERROR_NO_SUCH_DEVINST)
STUB(SetupDiGetDeviceInstanceIdA, 5, 0, ERROR_NO_SUCH_DEVINST)

static BOOL WINAPI SetupDiClassGuidsFromNameA(const char *name, void *guids, DWORD size, DWORD *required)
{
    UNUSED(name);
    UNUSED(guids);
    UNUSED(size);
    if (required)
        *required = 0;
    return TRUE;
}

static const struct w32_export empty_setupapi_exports[] = {
    W32_FN(SetupDiGetClassDevsW),
    W32_AS("SetupDiGetClassDevsA", SetupDiGetClassDevsW),
    W32_FN(SetupDiGetClassDevsExW),
    W32_AS("SetupDiGetClassDevsExA", SetupDiGetClassDevsExW),
    W32_FN(SetupDiCreateDeviceInfoList),
    W32_AS("SetupDiDestroyDeviceInfoList", w32_one1),
    W32_FN(SetupDiEnumDeviceInfo),
    W32_FN(SetupDiEnumDeviceInterfaces),
    W32_FN(SetupDiGetDeviceInterfaceDetailW),
    W32_FN(SetupDiGetDevicePropertyW),
    W32_FN(SetupDiGetDeviceRegistryPropertyW),
    W32_AS("SetupDiGetDeviceRegistryPropertyA", SetupDiGetDeviceRegistryPropertyW),
    W32_FN(SetupDiOpenDeviceInfoW),
    W32_FN(SetupDiGetDeviceInstanceIdA),
    W32_FN(SetupDiClassGuidsFromNameA),
    W32_AS("CM_Locate_DevNodeA", CM_Locate_DevNodeW),
    W32_FN(CM_Locate_DevNodeW),
    W32_FN(CM_Get_DevNode_Status),
    W32_FN(CM_Locate_DevNode_ExW),
    W32_AS("CM_Locate_DevNode_ExA", CM_Locate_DevNode_ExW),
};

static const struct w32_export empty_cfgmgr32_exports[] = {
    W32_FN(CM_Get_Device_IDW),
    W32_FN(CM_Get_Parent),
    W32_AS("CM_Get_Child", CM_Get_Parent),
    W32_AS("CM_Get_Sibling", CM_Get_Parent),
    W32_FN(CM_Locate_DevNodeW),
    W32_FN(CM_Locate_DevNode_ExW),
    W32_AS("CM_Locate_DevNode_ExA", CM_Locate_DevNode_ExW),
};

W32_EXPORTS(empty_setupapi_module, "setupapi.dll", empty_setupapi_exports);
W32_EXPORTS(empty_cfgmgr32_module, "cfgmgr32.dll", empty_cfgmgr32_exports);
#endif
