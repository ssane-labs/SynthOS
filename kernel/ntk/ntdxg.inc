/* ---- the graphics kernel for Windows display miniports (\Device\DxgKrnl) -----------------------------

   A WDDM miniport's DriverEntry asks this device, with an internal device control, for the function it then
   registers its entry points with (DRIVER_INITIALIZATION_DATA of the DDK's dispmprt.h). For each card of the
   driver's it then calls DxgkDdiAddDevice and DxgkDdiStartDevice, giving the latter the calls back of
   DXGKRNL_INTERFACE: those a start needs are here, the others name themselves in the log when called. Nothing
   is drawn through the driver yet: no video memory, command queue, outputs or Direct3D part. */

static struct drv_obj *dxg_driver;
static struct dev_obj *dxg_dev;

/* the entry points of DRIVER_INITIALIZATION_DATA that are kept, by their place after the version */
enum {
    DDI_ADD_DEVICE = 1,
    DDI_START_DEVICE,
    DDI_STOP_DEVICE,
    DDI_REMOVE_DEVICE,
    DDI_INTERRUPT = 6,
    DDI_DPC,
    DDI_UNLOAD = 14,
    DDI_KEPT
};

static struct dxg_miniport {
    struct drv_obj *driver;
    uint32_t version;
    uint64_t ddi[DDI_KEPT];
} miniports[4];

/* a card a miniport has added: its DeviceHandle in every call back */
static struct dxg_adapter {
    struct dxg_miniport *m;
    struct dev_obj *fdo, *pdo, *lower;
    void *context; /* the miniport's own */
    void *interrupt;
    bool started;
    uint32_t interrupts, sources, children;
    struct kdpc dpc;
    uint8_t resources[0x14 + 8 * 20]; /* CM_RESOURCE_LIST, translated */
} adapters[4];

/* DXGKRNL_INTERFACE: the size, the version and the handle, then the calls back, in the DDK's order */
static const char *const dxgk_callbacks[] = {
    "EvalAcpiMethod", "GetDeviceInformation", "IndicateChildStatus", "MapMemory", "QueueDpc", "QueryServices",
    "ReadDeviceSpace", "SynchronizeExecution", "UnmapMemory", "WriteDeviceSpace", "IsDevicePresent",
    "GetHandleData", "GetHandleParent", "EnumHandleChildren", "NotifyInterrupt", "NotifyDpc",
    "QueryVidPnInterface", "QueryMonitorInterface", "GetCaptureAddress", "LogEtwEvent", "ExcludeAdapterAccess",
    "CreateContextAllocation", "DestroyContextAllocation", "SetPowerComponentActive", "SetPowerComponentIdle",
    "AcquirePostDisplayOwnership", "PowerRuntimeControlRequest", "SetPowerComponentLatency",
    "SetPowerComponentResidency", "CompleteFStateTransition", "CompletePStateTransition",
    "MapContextAllocation", "UpdateContextAllocation", "ReserveGpuVirtualAddressRange", "AcquireHandleData",
    "ReleaseHandleData", "HardwareContentProtectionTeardown", "MultiPlaneOverlayDisabled",
    "MitigatedRangeUpdate", "InvalidateHwContext", "IndicateConnectorChange", "UnblockUEFIFrameBufferRanges",
    "AcquirePostDisplayOwnership2", "SetProtectedSessionStatus", "AllocateContiguousMemory",
    "FreeContiguousMemory", "AllocatePagesForMdl", "FreePagesFromMdl", "PinFrameBufferForSave",
    "UnpinFrameBufferForSave", "MapFrameBufferPointer", "UnmapFrameBufferPointer", "MapMdlToIoMmu",
    "UnmapMdlFromIoMmu", "ReportDiagnostic", "SignalEvent", "IsFeatureEnabled", "SaveMemoryForHotUpdate",
    "NotifyCursorSupportChange", "QueryFeatureSupport", "CreatePhysicalMemoryObject",
    "DestroyPhysicalMemoryObject", "MapPhysicalMemory", "UnmapPhysicalMemory", "AllocateAdl", "FreeAdl",
    "OpenPhysicalMemoryObject", "ClosePhysicalMemoryObject", "PinFrameBufferForSave2", "DisconnectDoorbell"};

static struct {
    uint32_t size, version;
    void *handle;
    void *call[ARRAY_SIZE(dxgk_callbacks)];
} dxgk_interface;
_Static_assert(sizeof(dxgk_interface) == 16 + 70 * 8, "DXGKRNL_INTERFACE");

static struct dxg_adapter *adapter_of(const void *handle)
{
    for (size_t i = 0; i < ARRAY_SIZE(adapters); i++)
        if (handle == &adapters[i] && adapters[i].fdo)
            return &adapters[i];
    return NULL;
}

/* ---- the calls back */

static MS NTSTATUS DxgkCbGetDeviceInformation(void *handle, uint8_t *info)
{
    struct dxg_adapter *a = adapter_of(handle);
    struct pnp_dev *p = a ? pnp_of(a->pdo) : NULL;
    if (!p || !info)
        return STATUS_INVALID_PARAMETER;
    char driver[80] = "", path[200];
    w32_dev_property(p->index, 9 /* SPDRP_DRIVER */, driver, sizeof(driver));
    ksnprintf(path, sizeof(path), "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\Class\\%s", driver);
    static struct ustr *key[ARRAY_SIZE(adapters)];
    size_t slot = (size_t)(a - adapters);
    if (!key[slot])
        key[slot] = widen(path);
    if (!key[slot])
        return STATUS_INSUFFICIENT_RESOURCES;
    uint64_t memory = (uint64_t)vmm_high_total_pages() * 4096 + 0x80000000ull, highest = memory + 0x100000000ull - 1;
    memset(info, 0, 80); /* DXGK_DEVICE_INFO */
    memcpy(info, &a->context, 8);
    memcpy(info + 8, &a->pdo, 8);
    memcpy(info + 16, key[slot], sizeof(struct ustr));
    void *resources = a->resources;
    memcpy(info + 32, &resources, 8);
    memcpy(info + 40, &memory, 8);
    memcpy(info + 48, &highest, 8);
    const uint8_t *r = a->resources;
    for (uint32_t i = 0; i < *(const uint32_t *)(r + 0x10); i++) {
        const uint8_t *d = r + 0x14 + 20 * i;
        uint64_t start;
        uint32_t size;
        memcpy(&start, d + 4, 8);
        memcpy(&size, d + 12, 4);
        if (d[0] == 2)
            klog("ntk: dxgkrnl: resource: interrupt line %u", (uint32_t)start);
        else
            klog("ntk: dxgkrnl: resource: %s at %llx, %u KB", d[0] == 1 ? "ports" : "memory",
                 (unsigned long long)start, size >> 10);
    }
    follow();
    return STATUS_SUCCESS;
}

static MS NTSTATUS DxgkCbMapMemory(void *handle, uint64_t phys, uint32_t length, uint8_t io, uint8_t user,
                                   uint32_t cache, void **out)
{
    if (!adapter_of(handle) || !out || !length)
        return STATUS_INVALID_PARAMETER;
    *out = NULL;
    if (user) {
        klog("ntk: dxgkrnl: mapping card memory into a program is not implemented");
        return STATUS_NOT_IMPLEMENTED;
    }
    *out = io ? (void *)(uintptr_t)phys : MmMapIoSpace(phys, length, cache);
    if (!*out) {
        klog("ntk: dxgkrnl: cannot map %u KB at %llx", length >> 10, (unsigned long long)phys);
        follow();
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    klog("ntk: dxgkrnl: mapped %u KB of the card at %llx", length >> 10, (unsigned long long)phys);
    follow(); /* before the driver touches it */
    return STATUS_SUCCESS;
}

static MS NTSTATUS DxgkCbUnmapMemory(void *handle, void *address)
{
    (void)address; /* device mappings stay, as MmUnmapIoSpace's do here */
    return adapter_of(handle) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

/* the card's PCI configuration space: the first 256 bytes, the part reachable here */
static NTSTATUS config_space(void *handle, uint32_t space, uint8_t *buf, uint32_t offset, uint32_t length,
                             uint32_t *done, bool write)
{
    struct dxg_adapter *a = adapter_of(handle);
    struct pnp_dev *p = a ? pnp_of(a->pdo) : NULL;
    if (!p || !buf || !done)
        return STATUS_INVALID_PARAMETER;
    *done = 0;
    if (space != 0 /* DXGK_WHICHSPACE_CONFIG */ || offset >= 256) {
        klog("ntk: dxgkrnl: %s of device space %x at %u is not implemented", write ? "a write" : "a read", space,
             offset);
        follow();
        return STATUS_NOT_SUPPORTED;
    }
    uint32_t n = MIN(length, 256 - offset);
    for (uint32_t i = 0; i < n;) {
        uint32_t at = offset + i, shift = at & 3, k = MIN(4 - shift, n - i);
        uint32_t v = pci_read(&p->pci, (uint8_t)(at & ~3u));
        if (write) {
            memcpy((uint8_t *)&v + shift, buf + i, k);
            pci_write(&p->pci, (uint8_t)(at & ~3u), v);
        } else {
            memcpy(buf + i, (uint8_t *)&v + shift, k);
        }
        i += k;
    }
    *done = n;
    return STATUS_SUCCESS;
}

static MS NTSTATUS DxgkCbReadDeviceSpace(void *handle, uint32_t space, void *buf, uint32_t offset,
                                         uint32_t length, uint32_t *done)
{
    return config_space(handle, space, buf, offset, length, done, false);
}

static MS NTSTATUS DxgkCbWriteDeviceSpace(void *handle, uint32_t space, void *buf, uint32_t offset,
                                          uint32_t length, uint32_t *done)
{
    return config_space(handle, space, buf, offset, length, done, true);
}

/* PCI_DEVICE_PRESENCE_PARAMETERS: its size, then the vendor and device asked about */
static MS NTSTATUS DxgkCbIsDevicePresent(void *handle, const uint16_t *wanted, uint8_t *present)
{
    struct dxg_adapter *a = adapter_of(handle);
    struct pnp_dev *p = a ? pnp_of(a->pdo) : NULL;
    if (!p || !wanted || !present)
        return STATUS_INVALID_PARAMETER;
    uint32_t id = pci_read(&p->pci, 0);
    *present = wanted[1] == (uint16_t)id && wanted[2] == id >> 16;
    return STATUS_SUCCESS;
}

static MS uint8_t DxgkCbQueueDpc(void *handle)
{
    struct dxg_adapter *a = adapter_of(handle);
    return a ? KeInsertQueueDpc(&a->dpc, NULL, NULL) : 0;
}

static MS NTSTATUS DxgkCbSynchronizeExecution(void *handle, uint8_t(MS *routine)(void *), void *ctx,
                                              uint32_t message, uint8_t *result)
{
    (void)message;
    if (!adapter_of(handle) || !routine)
        return STATUS_INVALID_PARAMETER;
    uint32_t flags = hal_irq_save();
    uint8_t r = routine(ctx);
    hal_irq_restore(flags);
    if (result)
        *result = r;
    return STATUS_SUCCESS;
}

static MS void DxgkCbNotify(void *handle, const void *data)
{
    (void)handle, (void)data;
}

static MS void DxgkCbLogEtwEvent(const void *guid)
{
    (void)guid;
}

static MS NTSTATUS DxgkCbExcludeAdapterAccess(void *handle, uint32_t attributes, void(MS *callback)(void *),
                                              void *ctx)
{
    (void)attributes;
    if (!adapter_of(handle) || !callback)
        return STATUS_INVALID_PARAMETER;
    callback(ctx);
    return STATUS_SUCCESS;
}

static MS NTSTATUS DxgkCbIndicateChildStatus(void *handle, const uint32_t *status)
{
    (void)handle;
    klog("ntk: dxgkrnl: the driver reports a change on output %u (kind %u)", status ? status[1] : 0,
         status ? status[0] : 0);
    return STATUS_SUCCESS;
}

/* ACPI_EVAL_INPUT_BUFFER_COMPLEX: a signature, then the method's four letters; the firmware's methods are not run */
static MS NTSTATUS DxgkCbEvalAcpiMethod(void *handle, uint32_t uid, const uint8_t *in, uint32_t in_size,
                                        void *out, uint32_t out_size)
{
    (void)handle, (void)out, (void)out_size;
    char method[5] = "";
    if (in && in_size >= 8)
        memcpy(method, in + 4, 4);
    klog("ntk: dxgkrnl: ACPI method %s of output %x is not run", method, uid);
    follow();
    return STATUS_NOT_SUPPORTED;
}

/* ---- DXGK_TIMED_OPERATION_INTERFACE: delays and waits that together may take no longer than the operation
   was given, five seconds at most */

struct timed_operation { /* DXGK_TIMED_OPERATION */
    uint16_t size;
    uint64_t owner;
    uint8_t os_handled, triggered;
    int64_t timeout;  /* kept as a length, in 100 ns */
    int64_t started;  /* kept in milliseconds since the start */
};
_Static_assert(sizeof(struct timed_operation) == 40, "DXGK_TIMED_OPERATION");

static MS NTSTATUS timed_start(struct timed_operation *op, const int64_t *timeout, uint8_t os_handled)
{
    if (!op || !timeout || *timeout >= 0) /* a relative time */
        return STATUS_INVALID_PARAMETER;
    *op = (struct timed_operation){.size = sizeof(*op), .os_handled = os_handled,
                                   .timeout = MIN(-*timeout, 5 * 10000000ll), .started = (int64_t)hal_ticks_ms()};
    return STATUS_SUCCESS;
}

/* what is left of it, in milliseconds */
static int64_t timed_left(const struct timed_operation *op)
{
    return op->timeout / 10000 - ((int64_t)hal_ticks_ms() - op->started);
}

static NTSTATUS timed_over(struct timed_operation *op)
{
    op->triggered = 1;
    return STATUS_TIMEOUT;
}

static MS NTSTATUS timed_delay(struct timed_operation *op, int8_t mode, uint8_t alertable, const int64_t *interval)
{
    if (!op || op->size != sizeof(*op))
        return STATUS_INVALID_PARAMETER;
    if (timed_left(op) <= 0)
        return timed_over(op);
    if (interval)
        KeDelayExecutionThread(mode, alertable, interval);
    return timed_left(op) <= 0 ? timed_over(op) : STATUS_SUCCESS;
}

static MS NTSTATUS timed_wait(struct timed_operation *op, void *object, int reason, int8_t mode,
                              uint8_t alertable, const int64_t *timeout)
{
    if (!op || op->size != sizeof(*op) || !object)
        return STATUS_INVALID_PARAMETER;
    int64_t left = timed_left(op);
    if (left <= 0)
        return timed_over(op);
    int64_t wait = -left * 10000;
    if (timeout && *timeout <= 0 && *timeout > wait)
        wait = *timeout; /* the caller's is the shorter */
    NTSTATUS st = KeWaitForSingleObject(object, reason, mode, alertable, &wait);
    return st == STATUS_TIMEOUT && timed_left(op) <= 0 ? timed_over(op) : st;
}

static MS void interface_reference(void *context)
{
    (void)context;
}

static MS NTSTATUS DxgkCbQueryServices(void *handle, uint32_t type, uint16_t *out)
{
    /* an INTERFACE: its size and version, then what is filled in here */
    if (type == 2 /* DxgkServicesTimedOperation */ && adapter_of(handle) && out && out[0] >= 56 && out[1] == 1) {
        void *fill[] = {handle, (void *)interface_reference, (void *)interface_reference,
                        (void *)timed_start, (void *)timed_delay, (void *)timed_wait};
        memcpy(out + 4, fill, sizeof(fill));
        return STATUS_SUCCESS;
    }
    klog("ntk: dxgkrnl: the driver asked for service %u, which is not there", type);
    follow();
    return STATUS_NOT_SUPPORTED;
}

/* DXGK_DISPLAY_INFORMATION of the screen the firmware left on, when it is this card's: the driver keeps showing
   it instead of going dark. All zero otherwise. */
static MS NTSTATUS DxgkCbAcquirePostDisplayOwnership(void *handle, uint8_t *info)
{
    struct dxg_adapter *a = adapter_of(handle);
    if (!a || !info)
        return STATUS_INVALID_PARAMETER;
    memset(info, 0, 32);
    uint64_t phys;
    uint32_t width, height, pitch;
    if (!hal_firmware_screen(&phys, &width, &height, &pitch))
        return STATUS_SUCCESS;
    uint32_t count = *(uint32_t *)(a->resources + 0x10);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *d = a->resources + 0x14 + 20 * i;
        uint64_t start;
        uint32_t size;
        memcpy(&start, d + 4, 8);
        memcpy(&size, d + 12, 4);
        if (d[0] != 3 || phys < start || phys >= start + size)
            continue;
        uint32_t format = 21; /* D3DDDIFMT_A8R8G8B8 */
        memcpy(info, &width, 4);
        memcpy(info + 4, &height, 4);
        memcpy(info + 8, &pitch, 4);
        memcpy(info + 12, &format, 4);
        memcpy(info + 16, &phys, 8);
    }
    klog("ntk: dxgkrnl: the driver takes over the screen: %s",
         *(uint32_t *)info ? "the firmware's is on this card" : "none of the firmware's is on this card");
    follow();
    return STATUS_SUCCESS;
}

static MS NTSTATUS DxgkCbAcquirePostDisplayOwnership2(void *handle, uint8_t *info, uint32_t *flags)
{
    if (flags)
        *flags = 0; /* nothing is known about what the screen holds */
    return DxgkCbAcquirePostDisplayOwnership(handle, info);
}

/* each call back that is not implemented names itself in the log when the driver calls it */
static bool dxg_fill_interface(void)
{
    static const struct {
        const char *name;
        void *fn;
    } ours[] = {
        {"EvalAcpiMethod", (void *)DxgkCbEvalAcpiMethod},
        {"GetDeviceInformation", (void *)DxgkCbGetDeviceInformation},
        {"IndicateChildStatus", (void *)DxgkCbIndicateChildStatus},
        {"MapMemory", (void *)DxgkCbMapMemory},
        {"QueueDpc", (void *)DxgkCbQueueDpc},
        {"QueryServices", (void *)DxgkCbQueryServices},
        {"ReadDeviceSpace", (void *)DxgkCbReadDeviceSpace},
        {"SynchronizeExecution", (void *)DxgkCbSynchronizeExecution},
        {"UnmapMemory", (void *)DxgkCbUnmapMemory},
        {"WriteDeviceSpace", (void *)DxgkCbWriteDeviceSpace},
        {"IsDevicePresent", (void *)DxgkCbIsDevicePresent},
        {"NotifyInterrupt", (void *)DxgkCbNotify},
        {"NotifyDpc", (void *)DxgkCbNotify},
        {"LogEtwEvent", (void *)DxgkCbLogEtwEvent},
        {"ExcludeAdapterAccess", (void *)DxgkCbExcludeAdapterAccess},
        {"AcquirePostDisplayOwnership", (void *)DxgkCbAcquirePostDisplayOwnership},
        {"AcquirePostDisplayOwnership2", (void *)DxgkCbAcquirePostDisplayOwnership2},
    };
    dxgk_interface.size = sizeof(dxgk_interface);
    for (size_t i = 0; i < ARRAY_SIZE(dxgk_callbacks); i++) {
        if (dxgk_interface.call[i])
            continue;
        for (size_t k = 0; k < ARRAY_SIZE(ours) && !dxgk_interface.call[i]; k++)
            if (!strcmp(dxgk_callbacks[i], ours[k].name))
                dxgk_interface.call[i] = ours[k].fn;
        if (!dxgk_interface.call[i]) {
            char what[64];
            ksnprintf(what, sizeof(what), "dxgkrnl!DxgkCb%s", dxgk_callbacks[i]);
            dxgk_interface.call[i] = missing_stub(what);
        }
        if (!dxgk_interface.call[i])
            return false;
    }
    return true;
}

/* ---- starting and stopping a card */

static MS uint8_t dxg_isr(void *interrupt, void *ctx)
{
    (void)interrupt;
    struct dxg_adapter *a = ctx;
    typedef uint8_t(MS * isr_fn)(void *, uint32_t);
    uint8_t ours = a->m->ddi[DDI_INTERRUPT] ? ((isr_fn)a->m->ddi[DDI_INTERRUPT])(a->context, 0) : 0;
    a->interrupts += ours ? 1 : 0;
    return ours;
}

static MS void dxg_dpc(struct kdpc *d, void *ctx, void *a1, void *a2)
{
    (void)d, (void)a1, (void)a2;
    struct dxg_adapter *a = ctx;
    typedef void(MS * dpc_fn)(void *);
    if (a->m->ddi[DDI_DPC])
        ((dpc_fn)a->m->ddi[DDI_DPC])(a->context);
}

static NTSTATUS dxg_start(struct dxg_adapter *a, const uint8_t *translated)
{
    struct pnp_dev *p = pnp_of(a->pdo);
    if (!p || p->root || p->is_usb || !translated || !dxg_fill_interface())
        return STATUS_INSUFFICIENT_RESOURCES;
    memcpy(a->resources, translated, sizeof(a->resources));
    pci_write(&p->pci, 4, (pci_read(&p->pci, 4) & 0xffff) | 0x7); /* I/O, memory and bus mastering on */
    KeInitializeDpc(&a->dpc, dxg_dpc, a);
    if (p->line && connect_line(&a->interrupt, (void *)dxg_isr, a, p->line) < 0)
        a->interrupt = NULL;
    if (!a->interrupt)
        klog("ntk: dxgkrnl: no interrupt line for this card");
    dxgk_interface.version = a->m->version;
    dxgk_interface.handle = a;
    /* DXGK_START_INFO: the DMA queue's length, the adapter's GUID and LUID */
    uint32_t start[7] = {128, 0x53594e54, 0x44584742, 0, (uint32_t)(a - adapters) + 1, (uint32_t)(a - adapters) + 1,
                         0};
    typedef NTSTATUS(MS * start_fn)(void *, void *, void *, uint32_t *, uint32_t *);
    klog("ntk: dxgkrnl: calling DxgkDdiStartDevice");
    follow();
    NTSTATUS st = DRIVER_CALL(((start_fn)a->m->ddi[DDI_START_DEVICE])(a->context, start, &dxgk_interface,
                                                                      &a->sources, &a->children));
    a->started = st >= 0;
    if (a->started)
        klog("ntk: dxgkrnl: the card started: %u picture sources, %u outputs, %u interrupts so far", a->sources,
             a->children, a->interrupts);
    else
        klog("ntk: dxgkrnl: DxgkDdiStartDevice returned %x", (uint32_t)st);
    follow();
    return st;
}

static void dxg_remove(struct dxg_adapter *a)
{
    typedef NTSTATUS(MS * device_fn)(void *);
    if (a->started && a->m->ddi[DDI_STOP_DEVICE])
        klog("ntk: dxgkrnl: DxgkDdiStopDevice returned %x",
             (uint32_t)DRIVER_CALL(((device_fn)a->m->ddi[DDI_STOP_DEVICE])(a->context)));
    a->started = false;
    struct kint *k = a->interrupt ? kint_of(a->interrupt) : NULL;
    if (k)
        disconnect(k);
    if (a->m->ddi[DDI_REMOVE_DEVICE])
        DRIVER_CALL(((device_fn)a->m->ddi[DDI_REMOVE_DEVICE])(a->context));
    follow();
}

/* the miniport's PnP dispatch: the graphics kernel handles it, not the miniport */
static MS NTSTATUS dxg_pnp(struct dev_obj *d, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    struct dxg_adapter *a = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(adapters) && !a; i++)
        if (adapters[i].fdo == d)
            a = &adapters[i];
    if (!a) {
        irp->status = STATUS_NOT_SUPPORTED;
        IofCompleteRequest(irp, 0);
        return STATUS_NOT_SUPPORTED;
    }
    if (s->minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = dxg_start(a, (const uint8_t *)(uintptr_t)s->params[1]);
        irp->status = st;
        IofCompleteRequest(irp, 0);
        return st;
    }
    struct dev_obj *lower = a->lower;
    if (s->minor == IRP_MN_REMOVE_DEVICE) {
        dxg_remove(a);
        irp->status = STATUS_SUCCESS;
        IoDetachDevice(lower);
        IoDeleteDevice(a->fdo);
        memset(a, 0, sizeof(*a));
    }
    irp->current_location++, irp->current_stack++; /* passed down as it is */
    return IofCallDriver(lower, irp);
}

static MS NTSTATUS dxg_add_device(struct drv_obj *drv, struct dev_obj *pdo)
{
    struct dxg_miniport *m = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(miniports) && !m; i++)
        if (miniports[i].driver == drv)
            m = &miniports[i];
    struct dxg_adapter *a = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(adapters) && !a; i++)
        if (!adapters[i].fdo)
            a = &adapters[i];
    if (!m || !a)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct dev_obj *fdo = NULL;
    NTSTATUS st = IoCreateDevice(drv, 0, NULL, 0x23 /* FILE_DEVICE_VIDEO */, 0, 0, &fdo);
    if (st < 0)
        return st;
    *a = (struct dxg_adapter){.m = m, .fdo = fdo, .pdo = pdo};
    typedef NTSTATUS(MS * add_fn)(struct dev_obj *, void **);
    klog("ntk: dxgkrnl: calling DxgkDdiAddDevice");
    follow();
    st = DRIVER_CALL(((add_fn)m->ddi[DDI_ADD_DEVICE])(pdo, &a->context));
    klog("ntk: dxgkrnl: DxgkDdiAddDevice returned %x", (uint32_t)st);
    follow();
    if (st >= 0)
        a->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (st < 0 || !a->lower) {
        IoDeleteDevice(fdo);
        memset(a, 0, sizeof(*a));
        return st < 0 ? st : STATUS_INSUFFICIENT_RESOURCES;
    }
    fdo->flags &= ~0x80u; /* DO_DEVICE_INITIALIZING */
    return STATUS_SUCCESS;
}

static MS void dxg_unload(struct drv_obj *drv)
{
    typedef void(MS * unload_fn)(void);
    for (size_t i = 0; i < ARRAY_SIZE(miniports); i++)
        if (miniports[i].driver == drv) {
            if (miniports[i].ddi[DDI_UNLOAD])
                ((unload_fn)miniports[i].ddi[DDI_UNLOAD])();
            memset(&miniports[i], 0, sizeof(miniports[i]));
        }
}

/* DXGKRNL_DPIINITIALIZE. The data is its interface version, then its entry points. The graphics kernel becomes the
   driver's PnP face: its AddDevice and PnP requests call those entry points, as dxgkrnl.sys does. */
static MS NTSTATUS dxg_initialize(struct drv_obj *drv, const struct ustr *registry_path, const uint32_t *data)
{
    (void)registry_path;
    if (!drv || !data)
        return STATUS_INVALID_PARAMETER;
    const uint64_t *entry = (const uint64_t *)data;
    if (!entry[DDI_ADD_DEVICE] || !entry[DDI_START_DEVICE])
        return STATUS_INVALID_PARAMETER;
    struct dxg_miniport *m = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(miniports) && !m; i++)
        if (!miniports[i].driver || miniports[i].driver == drv)
            m = &miniports[i];
    if (!m)
        return STATUS_INSUFFICIENT_RESOURCES;
    m->driver = drv;
    m->version = data[0];
    for (int i = 1; i < DDI_KEPT; i++)
        m->ddi[i] = entry[i];
    void *add = (void *)dxg_add_device;
    memcpy(drv->extension + 8, &add, 8); /* DriverExtension->AddDevice */
    drv->major[IRP_MJ_PNP] = (void *)dxg_pnp;
    drv->unload = (void *)dxg_unload;
    char name[64] = "";
    narrow(&drv->name, name, sizeof(name));
    klog("ntk: dxgkrnl: %s registered as a display miniport, interface version 0x%x", name, data[0]);
    follow();
    return STATUS_SUCCESS;
}

/* the internal device control a miniport asks for that function with (dispmprt.lib's DxgkInitialize) */
#define IOCTL_DXGK_GET_INITIALIZE 0x230047u

static MS NTSTATUS dxg_control(struct dev_obj *d, struct irp *irp)
{
    (void)d;
    struct stack_loc *s = irp->current_stack;
    uint32_t out_len = (uint32_t)s->params[0], code = (uint32_t)s->params[2];
    NTSTATUS st = STATUS_NOT_SUPPORTED;
    if (code == IOCTL_DXGK_GET_INITIALIZE && irp->user_buffer && out_len >= sizeof(void *)) {
        *(void **)irp->user_buffer = (void *)dxg_initialize; /* METHOD_NEITHER */
        irp->information = sizeof(void *);
        st = STATUS_SUCCESS;
    } else {
        klog("ntk: dxgkrnl: control 0x%x is not implemented", code);
    }
    irp->status = st;
    IofCompleteRequest(irp, 0);
    return st;
}

/* the device, made the first time a driver looks it up */
static struct dev_obj *dxg_device(void)
{
    if (dxg_dev)
        return dxg_dev;
    if (!dxg_driver) {
        dxg_driver = kzalloc(sizeof(*dxg_driver));
        if (!dxg_driver)
            return NULL;
        dxg_driver->type = 4;
        dxg_driver->size = sizeof(*dxg_driver);
        struct ustr *name = widen("\\Driver\\DXGKrnl");
        if (name)
            dxg_driver->name = *name;
        for (int i = 0; i < IRP_MJ_COUNT; i++)
            dxg_driver->major[i] = (void *)pdo_other;
        dxg_driver->major[0x0f] = (void *)dxg_control; /* IRP_MJ_INTERNAL_DEVICE_CONTROL */
    }
    struct ustr *name = widen("\\Device\\DxgKrnl");
    if (name && IoCreateDevice(dxg_driver, 0, name, 0x23 /* FILE_DEVICE_VIDEO */, 0, 0, &dxg_dev) == STATUS_SUCCESS)
        dxg_dev->flags &= ~0x80u; /* DO_DEVICE_INITIALIZING */
    return dxg_dev;
}

/* ZwLoadDriver: a miniport asks for the graphics kernel to be loaded before it looks for its device. It is part
   of this kernel, so it is already there. Loading another driver this way is not done. */
static MS NTSTATUS ZwLoadDriver(const struct ustr *service_key)
{
    char n[160] = "";
    narrow(service_key, n, sizeof(n));
    const char *last = strrchr(n, '\\');
    if (last && !str_casecmp(last + 1, "DXGKrnl"))
        return STATUS_IMAGE_ALREADY_LOADED;
    klog("ntk: ZwLoadDriver of %s is not implemented", n);
    return STATUS_NOT_IMPLEMENTED;
}

/* the graphics kernel's device and the PCI bus's device objects can be looked up by name; no other driver's */
static MS NTSTATUS IoGetDeviceObjectPointer(const struct ustr *name, uint32_t access, void **file, void **dev)
{
    (void)access;
    char n[64] = "";
    narrow(name, n, sizeof(n));
    struct dev_obj *d = !str_casecmp(n, "\\Device\\DxgKrnl") ? dxg_device() : pci_pdo_named(n);
    if (!d)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    struct file_obj *f = kzalloc(sizeof(*f));
    if (!f)
        return STATUS_INSUFFICIENT_RESOURCES;
    f->type = 5, f->size = sizeof(*f), f->device = d;
    *file = f;
    *dev = d;
    return STATUS_SUCCESS;
}
