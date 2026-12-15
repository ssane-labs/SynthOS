/* hidusb.sys: the in-box HID minidriver for USB devices, which Windows gives every USB device of the HID class
   (input.inf). A game pad, a joystick, a wheel, a tablet's or a vendor's input device that the system's own input
   driver leaves alone (arch/x86/usbhid.c), or a device handed to Windows drivers (hal_usb_give), is listed with
   the service HidUsb; the first such device makes this driver, and each one gets a stack of it on its physical
   device object, under the class driver (hidk.inc). It answers the class driver's IOCTL_HID_* requests with URBs
   sent down the stack, as hidusb.sys does: the descriptors and strings from the default pipe, input reports
   from the interrupt IN pipe (a read waits there until the device has something, and can be cancelled), output
   reports on the interrupt OUT pipe or, with none, as SET_REPORT, and feature and input reports on request with
   GET_REPORT and SET_REPORT. */

struct hidusb { /* the minidriver's part of each device's extension */
    uint8_t intf;     /* the HID interface's number */
    uint8_t hid[9];   /* its HID descriptor */
    uint8_t dev[18];  /* the device descriptor */
    void *in, *out;   /* the interrupt pipes */
};

static struct drv_obj *hidusb_drv;

static struct hidusb *hidusb_of(struct dev_obj *fdo)
{
    return *(struct hidusb **)((uint8_t *)fdo->extension + 16);
}

static struct dev_obj *hidusb_next(struct dev_obj *fdo)
{
    return *(struct dev_obj **)((uint8_t *)fdo->extension + 8);
}

static MS NTSTATUS hidusb_sync_done(struct dev_obj *d, struct irp *irp, void *ctx)
{
    (void)d, (void)irp;
    *(volatile bool *)ctx = true;
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* a URB down to the device in a request of its own, waited for */
static NTSTATUS hidusb_urb(struct dev_obj *fdo, uint8_t *urb)
{
    struct dev_obj *next = hidusb_next(fdo);
    struct irp *irp = IoAllocateIrp(next->stack_size, 0);
    volatile bool *done = kzalloc(sizeof(bool));
    if (!irp || !done) {
        kfree(irp), kfree((void *)done);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    struct stack_loc *s = irp->current_stack - 1;
    s->major = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    s->params[0] = (uint64_t)(uintptr_t)urb;
    s->params[2] = IOCTL_INTERNAL_USB_SUBMIT_URB;
    s->completion = (void *)hidusb_sync_done;
    s->context = (void *)done;
    s->control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    irp->status = STATUS_NOT_SUPPORTED;
    NTSTATUS st = IofCallDriver(next, irp);
    if (st == STATUS_PENDING || !*done) {
        if (!hid_wait(irp, done))
            return STATUS_TIMEOUT; /* the request is still the bus's */
    }
    st = irp->status;
    kfree(irp);
    kfree((void *)done);
    return st;
}

/* a request on the default pipe: the bytes it moved, or a failure */
static NTSTATUS hidusb_control(struct dev_obj *fdo, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                               void *data, uint32_t length, uint32_t *moved)
{
    uint8_t urb[0x90] = {0};
    *(uint16_t *)(urb + URB_LEN) = 0x88;
    *(uint16_t *)(urb + URB_FUNCTION) = 0x08; /* CONTROL_TRANSFER, on the default pipe */
    *(uint32_t *)(urb + URB_FLAGS) = (type & USB_DIR_IN) ? USBD_TRANSFER_DIRECTION_IN | 2u : 0;
    *(uint32_t *)(urb + URB_LENGTH) = length;
    memcpy(urb + URB_BUFFER, &data, 8);
    setup_packet(urb + URB_SETUP, type, request, value, index, length);
    NTSTATUS st = hidusb_urb(fdo, urb);
    if (moved)
        *moved = st >= 0 ? *(uint32_t *)(urb + URB_LENGTH) : 0;
    return st;
}

/* the device's descriptors, its HID interface chosen and its pipes found: hidusb.sys's start */
static NTSTATUS hidusb_start(struct dev_obj *fdo)
{
    struct hidusb *u = hidusb_of(fdo);
    uint8_t head[9];
    uint32_t got = 0;
    NTSTATUS st = hidusb_control(fdo, USB_DIR_IN, USB_GET_DESCRIPTOR, 0x0100, 0, u->dev, 18, &got);
    if (st < 0 || got < 18)
        return st < 0 ? st : STATUS_UNSUCCESSFUL;
    st = hidusb_control(fdo, USB_DIR_IN, USB_GET_DESCRIPTOR, 0x0200, 0, head, 9, &got);
    if (st < 0 || got < 9)
        return st < 0 ? st : STATUS_UNSUCCESSFUL;
    uint16_t total = (uint16_t)MIN(head[2] | head[3] << 8, 1024);
    uint8_t *config = kzalloc(total);
    if (!config)
        return STATUS_INSUFFICIENT_RESOURCES;
    st = hidusb_control(fdo, USB_DIR_IN, USB_GET_DESCRIPTOR, 0x0200, 0, config, total, &got);
    *(uint16_t *)(config + 2) = (uint16_t)MIN(got, (uint32_t)total);
    uint8_t *intf = st >= 0 ? USBD_ParseConfigurationDescriptorEx(config, config, -1, 0, 3, -1, -1) : NULL;
    uint8_t *hid = intf ? USBD_ParseDescriptors(config, *(uint16_t *)(config + 2), intf + intf[0], 0x21) : NULL;
    uint8_t *after = intf ? USBD_ParseDescriptors(config, *(uint16_t *)(config + 2), intf + intf[0], 4) : NULL;
    if (!intf || !hid || (after && hid > after) || hid[0] < 9) {
        kfree(config);
        return st < 0 ? st : (NTSTATUS)0xc0000010u; /* STATUS_INVALID_DEVICE_REQUEST: no HID interface */
    }
    u->intf = intf[2];
    memcpy(u->hid, hid, 9);
    void *list[4] = {intf, NULL, NULL, NULL};
    uint8_t *urb = USBD_CreateConfigurationRequestEx(config, list);
    st = urb ? hidusb_urb(fdo, urb) : STATUS_INSUFFICIENT_RESOURCES;
    if (st >= 0) {
        uint8_t *info = list[1];
        uint32_t pipes = *(uint32_t *)(info + 0x10);
        for (uint32_t k = 0; k < pipes; k++) {
            uint8_t *pi = info + 0x18 + 0x18 * k;
            void *handle;
            memcpy(&handle, pi + 8, 8);
            if (*(uint32_t *)(pi + 4) != 3) /* UsbdPipeTypeInterrupt */
                continue;
            if ((pi[2] & USB_DIR_IN) && !u->in)
                u->in = handle;
            else if (!(pi[2] & USB_DIR_IN) && !u->out)
                u->out = handle;
        }
    }
    ExFreePool(urb);
    kfree(config);
    if (st < 0)
        return st;
    if (!u->in)
        return (NTSTATUS)0xc0000010u;
    /* no reports while nothing changes, as hidusb.sys asks; a device that does not know the request is fine */
    hidusb_control(fdo, USB_REQ_CLASS | USB_REQ_INTERFACE, 0x0a /* SET_IDLE */, 0, u->intf, NULL, 0, NULL);
    klog("ntk: hidusb: %04x:%04x, interface %u, a %u-byte report descriptor%s", u->dev[8] | u->dev[9] << 8,
         u->dev[10] | u->dev[11] << 8, u->intf, u->hid[7] | u->hid[8] << 8, u->out ? ", an output pipe" : "");
    return STATUS_SUCCESS;
}

/* an interrupt transfer's URB, made for a request and freed when it completes */
static uint8_t *hidusb_transfer_urb(void *pipe, bool in, void *buf, uint32_t length)
{
    uint8_t *urb = kzalloc(0x88);
    if (!urb)
        return NULL;
    *(uint16_t *)(urb + URB_LEN) = 0x80;
    *(uint16_t *)(urb + URB_FUNCTION) = 0x09; /* BULK_OR_INTERRUPT_TRANSFER */
    memcpy(urb + URB_PIPE, &pipe, 8);
    *(uint32_t *)(urb + URB_FLAGS) = in ? USBD_TRANSFER_DIRECTION_IN | 2u /* SHORT_TRANSFER_OK */ : 0;
    *(uint32_t *)(urb + URB_LENGTH) = length;
    memcpy(urb + URB_BUFFER, &buf, 8);
    return urb;
}

static MS NTSTATUS hidusb_read_done(struct dev_obj *d, struct irp *irp, void *ctx)
{
    (void)d;
    uint8_t *urb = ctx;
    irp->information = irp->status >= 0 ? *(uint32_t *)(urb + URB_LENGTH) : 0;
    kfree(urb);
    if (irp->pending_returned && irp->current_location <= irp->stack_count)
        irp->current_stack->control |= SL_PENDING_RETURNED;
    return STATUS_SUCCESS;
}

/* IOCTL_HID_READ_REPORT: an interrupt IN transfer, left waiting at the pipe until the device answers */
static NTSTATUS hidusb_read(struct dev_obj *fdo, struct irp *irp)
{
    struct hidusb *u = hidusb_of(fdo);
    struct stack_loc *s = irp->current_stack;
    uint8_t *urb = hidusb_transfer_urb(u->in, true, irp->user_buffer, (uint32_t)s->params[0]);
    if (!urb) {
        irp->status = STATUS_INSUFFICIENT_RESOURCES;
        IofCompleteRequest(irp, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    struct stack_loc *n = s - 1;
    memset(n, 0, sizeof(*n));
    n->major = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    n->params[0] = (uint64_t)(uintptr_t)urb;
    n->params[2] = IOCTL_INTERNAL_USB_SUBMIT_URB;
    n->completion = (void *)hidusb_read_done;
    n->context = urb;
    n->control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    return IofCallDriver(hidusb_next(fdo), irp);
}

/* HID_XFER_PACKET: reportBuffer, reportBufferLen, reportId */
static NTSTATUS hidusb_report(struct dev_obj *fdo, uint32_t code, uint8_t *packet, uint64_t *info)
{
    struct hidusb *u = hidusb_of(fdo);
    uint8_t *buf;
    uint32_t len, moved = 0;
    memcpy(&buf, packet, 8);
    memcpy(&len, packet + 8, 4);
    uint8_t id = packet[12];
    if (!buf || !len)
        return STATUS_INVALID_PARAMETER;
    NTSTATUS st;
    if (code == HIDM_WRITE_REPORT && u->out) {
        uint8_t *urb = hidusb_transfer_urb(u->out, false, buf, len);
        st = urb ? hidusb_urb(fdo, urb) : STATUS_INSUFFICIENT_RESOURCES;
        moved = st >= 0 ? *(uint32_t *)(urb + URB_LENGTH) : 0;
        if (st != STATUS_TIMEOUT)
            kfree(urb);
    } else {
        bool get = code == HIDC_GET_FEATURE || code == HIDC_GET_INPUT_REPORT || code == HIDC_GET_OUTPUT_REPORT;
        uint16_t type = code == HIDC_GET_INPUT_REPORT                                ? 1
                        : code == HIDC_GET_FEATURE || code == HIDC_SET_FEATURE ? 3
                                                                               : 2;
        st = hidusb_control(fdo, (uint8_t)((get ? USB_DIR_IN : 0) | USB_REQ_CLASS | USB_REQ_INTERFACE),
                            get ? 0x01 /* GET_REPORT */ : 0x09 /* SET_REPORT */, (uint16_t)(type << 8 | id), u->intf,
                            buf, len, &moved);
    }
    *info = st >= 0 ? moved : 0;
    return st;
}

/* a string of the device's, from its device descriptor's index or the one asked for, as a wide string */
static NTSTATUS hidusb_string(struct dev_obj *fdo, struct irp *irp, bool indexed)
{
    struct hidusb *u = hidusb_of(fdo);
    struct stack_loc *s = irp->current_stack;
    uint32_t cap = (uint32_t)s->params[0], which = (uint32_t)s->params[3] & 0xffff;
    uint16_t lang = (uint16_t)(s->params[3] >> 16);
    uint8_t index = indexed ? (uint8_t)which : which == 14 ? u->dev[14] : which == 15 ? u->dev[15]
                                                                      : which == 16 ? u->dev[16] : 0;
    uint16_t *out = irp->user_buffer;
    if (!index || !out || cap < 2)
        return STATUS_INVALID_DEVICE_REQUEST;
    uint8_t buf[256];
    uint32_t got = 0;
    NTSTATUS st = hidusb_control(fdo, USB_DIR_IN, USB_GET_DESCRIPTOR, (uint16_t)(0x0300 | index), lang ? lang : 0x0409,
                                 buf, sizeof(buf), &got);
    if (st < 0)
        return st;
    if (got < 2 || buf[1] != 3)
        return STATUS_INVALID_DEVICE_REQUEST;
    uint32_t chars = (MIN((uint32_t)buf[0], got) - 2) / 2, n = MIN(chars, cap / 2 - 1);
    memcpy(out, buf + 2, n * 2);
    out[n] = 0;
    irp->information = (n + 1) * 2;
    return STATUS_SUCCESS;
}

static NTSTATUS hidusb_ioctl(struct dev_obj *fdo, struct irp *irp)
{
    struct hidusb *u = hidusb_of(fdo);
    struct stack_loc *s = irp->current_stack;
    uint32_t len = (uint32_t)s->params[0], code = (uint32_t)s->params[2];
    uint8_t *out = irp->user_buffer;
    NTSTATUS st = STATUS_SUCCESS;
    irp->information = 0;
    switch (code) {
    case HIDM_READ_REPORT:
        return hidusb_read(fdo, irp);
    case HIDM_DEVICE_DESCRIPTOR:
        if (!out || len < 9) {
            st = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        memcpy(out, u->hid, 9);
        irp->information = 9;
        break;
    case HIDM_REPORT_DESCRIPTOR: {
        uint32_t want = MIN(len, (uint32_t)(u->hid[7] | u->hid[8] << 8)), got = 0;
        st = out ? hidusb_control(fdo, USB_DIR_IN | USB_REQ_INTERFACE, USB_GET_DESCRIPTOR, 0x2200, u->intf, out,
                                  want, &got)
                 : STATUS_INVALID_BUFFER_SIZE;
        irp->information = got;
        break;
    }
    case HIDM_ATTRIBUTES: /* HID_DEVICE_ATTRIBUTES: Size, VendorID, ProductID, VersionNumber */
        if (!out || len < 10) {
            st = STATUS_INVALID_BUFFER_SIZE;
            break;
        }
        memset(out, 0, MIN(len, 32u));
        *(uint32_t *)out = 32;
        memcpy(out + 4, u->dev + 8, 2);
        memcpy(out + 6, u->dev + 10, 2);
        memcpy(out + 8, u->dev + 12, 2);
        irp->information = MIN(len, 32u);
        break;
    case HIDM_GET_STRING:
    case HIDC_INDEXED_STRING:
        st = hidusb_string(fdo, irp, code == HIDC_INDEXED_STRING);
        break;
    case HIDM_WRITE_REPORT:
    case HIDC_GET_FEATURE:
    case HIDC_SET_FEATURE:
    case HIDC_GET_INPUT_REPORT:
    case HIDC_SET_OUTPUT_REPORT:
    case HIDC_GET_OUTPUT_REPORT:
        st = out && len >= 13 ? hidusb_report(fdo, code, out, &irp->information) : STATUS_INVALID_PARAMETER;
        if (st == STATUS_TIMEOUT)
            return st; /* the transfer is still the bus's; it completes nothing more here */
        break;
    case HIDM_ACTIVATE:
    case HID_CTL(8, 3): /* IOCTL_HID_DEACTIVATE_DEVICE */
        break;
    default:
        st = STATUS_NOT_SUPPORTED;
        break;
    }
    irp->status = st;
    IofCompleteRequest(irp, 0);
    return st;
}

/* the request passed on to the device below as it is */
static NTSTATUS hidusb_pass(struct dev_obj *fdo, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    s[-1] = *s;
    s[-1].completion = s[-1].context = NULL;
    s[-1].control = 0;
    return IofCallDriver(hidusb_next(fdo), irp);
}

static MS NTSTATUS hidusb_dispatch(struct dev_obj *fdo, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    if (s->major == IRP_MJ_INTERNAL_DEVICE_CONTROL)
        return hidusb_ioctl(fdo, irp);
    if (s->major != IRP_MJ_PNP || s->minor != IRP_MN_START_DEVICE)
        return hidusb_pass(fdo, irp);
    /* start: the device below first, then this driver's own start */
    volatile bool *done = kzalloc(sizeof(bool));
    if (!done) {
        irp->status = STATUS_INSUFFICIENT_RESOURCES;
        IofCompleteRequest(irp, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    s[-1] = *s;
    s[-1].completion = (void *)hidusb_sync_done;
    s[-1].context = (void *)done;
    s[-1].control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    NTSTATUS st = IofCallDriver(hidusb_next(fdo), irp);
    if ((st == STATUS_PENDING || !*done) && !hid_wait(irp, done))
        return STATUS_TIMEOUT;
    kfree((void *)done);
    st = irp->status;
    if (st >= 0)
        st = hidusb_start(fdo);
    irp->status = st;
    IofCompleteRequest(irp, 0);
    return st;
}

static MS NTSTATUS hidusb_add(struct drv_obj *drv, struct dev_obj *fdo)
{
    (void)drv;
    memset(hidusb_of(fdo), 0, sizeof(struct hidusb));
    return STATUS_SUCCESS;
}

/* the driver, made the first time a device needs it: a driver object of the kernel's own, registered with the
   class driver as any minidriver does from its DriverEntry */
static bool hidusb_create(void)
{
    if (hidusb_drv)
        return true;
    ntk_prepare();
    if (!world_init())
        return false;
    int slot = -1;
    for (int i = 0; i < MAX_DRIVERS && slot < 0; i++)
        if (!drivers[i].used)
            slot = i;
    struct drv_obj *obj = slot >= 0 ? kzalloc(sizeof(*obj) + 64) : NULL;
    if (!obj)
        return false;
    obj->type = 4;
    obj->size = sizeof(*obj);
    obj->extension = (uint8_t *)(obj + 1);
    memcpy(obj->extension, &obj, 8);
    void *add = (void *)hidusb_add;
    memcpy((uint8_t *)obj->extension + 8, &add, 8);
    for (int i = 0; i < IRP_MJ_COUNT; i++)
        obj->major[i] = (void *)hidusb_dispatch;
    struct ustr *name = widen("\\Driver\\HidUsb");
    if (name)
        obj->name = *name;
    uint8_t reg[32] = {0}; /* HID_MINIDRIVER_REGISTRATION */
    *(uint32_t *)reg = 1;
    memcpy(reg + 8, &obj, 8);
    *(uint32_t *)(reg + 24) = sizeof(struct hidusb);
    if (HidRegisterMinidriver(reg) < 0) {
        kfree(obj);
        return false;
    }
    drivers[slot] = (struct driver){.obj = obj, .used = true};
    str_copy(drivers[slot].name, "HidUsb", sizeof(drivers[slot].name));
    hidusb_drv = obj;
    klog("ntk: HidUsb ready for USB input devices");
    return true;
}
