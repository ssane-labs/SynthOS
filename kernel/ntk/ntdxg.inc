/* ---- the graphics kernel for Windows display miniports (\Device\DxgKrnl) -----------------------------

   A WDDM miniport's DriverEntry asks this device, with an internal device control, for the function it then
   registers its entry points with (DRIVER_INITIALIZATION_DATA of the DDK's dispmprt.h). That much is here: the
   registration is taken and reported. Nothing calls the entry points yet, so the driver loads but starts no
   card. */

static struct drv_obj *dxg_driver;
static struct dev_obj *dxg_dev;

/* DXGKRNL_DPIINITIALIZE. The data is its interface version, then its entry points: AddDevice and StartDevice
   first. */
static MS NTSTATUS dxg_initialize(struct drv_obj *drv, const struct ustr *registry_path, const uint32_t *data)
{
    (void)registry_path;
    if (!drv || !data)
        return STATUS_INVALID_PARAMETER;
    const uint64_t *entry = (const uint64_t *)data + 1;
    if (!entry[0] || !entry[1])
        return STATUS_INVALID_PARAMETER;
    char name[64] = "";
    narrow(&drv->name, name, sizeof(name));
    klog("ntk: dxgkrnl: %s registered as a display miniport, interface version 0x%x", name, data[0]);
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
