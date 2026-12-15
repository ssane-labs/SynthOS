/* USB device drivers (WDM, the way Windows' USB hub driver serves them).

   A USB device that none of the system's own drivers took (kernel/win32/devtree.c lists it as
   USB\VID_xxxx&PID_xxxx) gets a physical device object here once a driver package is installed for it. The
   function driver on top talks to it the Windows way: URBs sent down as IRP_MJ_INTERNAL_DEVICE_CONTROL with
   IOCTL_INTERNAL_USB_SUBMIT_URB. Descriptors, configuration and vendor or class requests go out on the default
   pipe at once; bulk and interrupt transfers queue on their pipe and complete when the device answers, a page at
   a time through the xHCI controller, so a read the device has nothing for yet waits as it does on Windows and
   can be cancelled. The parsing helpers drivers import from USBD.SYS are here too. A device unplugged has its
   waiting requests failed and its stack removed; plugged in again, the installed driver gets it back. */

#define IRP_MJ_INTERNAL_DEVICE_CONTROL 0x0f
#define IOCTL_INTERNAL_USB_SUBMIT_URB 0x220003u
#define IOCTL_INTERNAL_USB_RESET_PORT 0x220007u
#define IOCTL_INTERNAL_USB_GET_PORT_STATUS 0x220013u
#define IOCTL_INTERNAL_USB_GET_HUB_COUNT 0x22001bu
#define IOCTL_INTERNAL_USB_CYCLE_PORT 0x22001fu

#define STATUS_CANCELLED ((NTSTATUS)0xc0000120u)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xc000009du)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001u)

#define USBD_STATUS_STALL_PID 0xc0000004u
#define USBD_STATUS_DEV_NOT_RESPONDING 0xc0000005u
#define USBD_STATUS_INVALID_URB_FUNCTION 0x80000200u
#define USBD_STATUS_INVALID_PARAMETER 0x80000300u
#define USBD_STATUS_NOT_SUPPORTED 0xc0000e00u
#define USBD_STATUS_DEVICE_GONE 0xc0007000u
#define USBD_STATUS_CANCELED 0xc0010000u

#define USBD_TRANSFER_DIRECTION_IN 1u

/* URB offsets (64-bit): the header, then each function's fields */
#define URB_LEN 0x00
#define URB_FUNCTION 0x02
#define URB_STATUS 0x04
#define URB_PIPE 0x18     /* PipeHandle, or a request's reserved pointer */
#define URB_FLAGS 0x20    /* TransferFlags */
#define URB_LENGTH 0x24   /* TransferBufferLength */
#define URB_BUFFER 0x28   /* TransferBuffer */
#define URB_MDL 0x30      /* TransferBufferMDL */
#define URB_SETUP 0x80    /* a control transfer's setup packet; a request's fields from here */

#define UPIPE_MAX (USB_MAX_INTERFACES * USB_MAX_ENDPOINTS)
#define UPIPE_QUEUE 32
#define UPIPE_CHUNK 4096u

struct upipe {
    struct pnp_dev *owner;
    uint8_t address, attributes, interval;
    uint16_t max_packet;
    struct irp *queue[UPIPE_QUEUE]; /* waiting requests, the first one in flight */
    int head, count;
    bool busy;              /* a page of the first request is with the controller */
    volatile bool done;     /* and has come back: */
    volatile int result;    /* the bytes it moved, or an error */
    uint8_t *dst;           /* where a read's bytes go */
    uint32_t moved, chunk;  /* the first request's bytes so far, the page in flight */
};


static uint8_t *urb_of(struct irp *irp)
{
    return (uint8_t *)(uintptr_t)irp->current_stack->params[0];
}

static uint8_t *urb_buffer(const uint8_t *urb)
{
    uint8_t *b = *(uint8_t **)(urb + URB_BUFFER);
    struct mdl *m = *(struct mdl **)(urb + URB_MDL);
    if (!b && m)
        b = m->mapped ? m->mapped : (uint8_t *)m->start + m->offset;
    return b;
}

static void urb_finish(struct irp *irp, NTSTATUS st, uint32_t usbd, uint32_t length, bool set_length)
{
    uint8_t *urb = urb_of(irp);
    if (urb) {
        *(uint32_t *)(urb + URB_STATUS) = usbd;
        if (set_length)
            *(uint32_t *)(urb + URB_LENGTH) = length;
    }
    irp->cancel_routine = NULL;
    irp->status = st;
    irp->information = 0;
    IofCompleteRequest(irp, 0);
}

static uint32_t usbd_status_of(int err)
{
    return err == E_PIPE ? USBD_STATUS_STALL_PID : err == E_NODEV ? USBD_STATUS_DEVICE_GONE
                                                                   : USBD_STATUS_DEV_NOT_RESPONDING;
}

/* ---- the default pipe: requests made at once */

static int ucontrol(struct pnp_dev *p, uint8_t type, uint8_t request, uint16_t value, uint16_t index, void *data,
                    uint32_t length)
{
    struct usb_device *u = p->usb;
    if (!u || u->gone)
        return E_NODEV;
    if (length > UPIPE_CHUNK)
        return E_INVAL;
    const struct usb_host_ops *ops = u->host->ops;
    if (ops->control_len)
        return ops->control_len(u, type, request, value, index, data, (uint16_t)length);
    int err = ops->control(u, type, request, value, index, data, (uint16_t)length);
    return err ? err : (int)length;
}

/* a control request from the URB's own fields; `setup` the 8 bytes of its setup packet */
static void control_urb(struct pnp_dev *p, struct irp *irp, const uint8_t *setup)
{
    uint8_t *urb = urb_of(irp);
    uint32_t length = *(uint32_t *)(urb + URB_LENGTH);
    uint16_t want = (uint16_t)(setup[6] | setup[7] << 8);
    if (length > want && want)
        length = want;
    uint8_t *buf = urb_buffer(urb);
    if (length && !buf) {
        urb_finish(irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER, 0, true);
        return;
    }
    int n = ucontrol(p, setup[0], setup[1], (uint16_t)(setup[2] | setup[3] << 8), (uint16_t)(setup[4] | setup[5] << 8),
                     buf, length);
    if (n < 0)
        urb_finish(irp, n == E_NODEV ? STATUS_DEVICE_NOT_CONNECTED : STATUS_UNSUCCESSFUL, usbd_status_of(n), 0, true);
    else
        urb_finish(irp, STATUS_SUCCESS, 0, (uint32_t)n, true);
}

static void setup_packet(uint8_t *s, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint32_t length)
{
    s[0] = type, s[1] = request;
    s[2] = (uint8_t)value, s[3] = (uint8_t)(value >> 8);
    s[4] = (uint8_t)index, s[5] = (uint8_t)(index >> 8);
    s[6] = (uint8_t)length, s[7] = (uint8_t)(length >> 8);
}

/* ---- pipes */

static struct upipe *pipe_of(struct pnp_dev *p, const void *handle)
{
    struct upipe *pipes = p->pipes;
    for (int i = 0; pipes && i < UPIPE_MAX; i++)
        if (&pipes[i] == handle && pipes[i].owner)
            return &pipes[i];
    return NULL;
}

static struct upipe *pipe_for(struct pnp_dev *p, int intf, int k)
{
    if (!p->pipes && !(p->pipes = kzalloc(sizeof(struct upipe) * UPIPE_MAX)))
        return NULL;
    struct upipe *pp = &((struct upipe *)p->pipes)[intf * USB_MAX_ENDPOINTS + k];
    const struct usb_endpoint *e = &p->usb->interfaces[intf].endpoints[k];
    pp->owner = p;
    pp->address = e->address;
    pp->attributes = e->attributes;
    pp->interval = e->interval;
    pp->max_packet = e->max_packet;
    return pp;
}

static void pipe_complete(struct usb_device *dev, void *ctx, const uint8_t *data, int length)
{
    (void)dev;
    struct upipe *pp = ctx;
    if (length > 0 && pp->dst && (pp->address & USB_DIR_IN))
        memcpy(pp->dst, data, (size_t)MIN((uint32_t)length, pp->chunk));
    pp->result = length;
    pp->done = true;
    usb_due = true;
}

/* the next page of the first request to the controller; false when it could not go */
static bool pipe_send(struct upipe *pp)
{
    struct irp *irp = pp->queue[pp->head];
    uint8_t *urb = urb_of(irp);
    uint32_t total = *(uint32_t *)(urb + URB_LENGTH);
    uint8_t *buf = urb_buffer(urb);
    struct usb_device *u = pp->owner->usb;
    if (!u || u->gone || (total && !buf))
        return false;
    pp->chunk = MIN(total - pp->moved, UPIPE_CHUNK);
    bool in = pp->address & USB_DIR_IN;
    pp->dst = in ? buf + pp->moved : NULL;
    pp->done = false;
    pp->busy = true;
    int err = u->host->ops->submit(u, pp->address, in ? NULL : buf + pp->moved, (uint16_t)pp->chunk, pipe_complete, pp);
    if (err) {
        pp->busy = false;
        return false;
    }
    return true;
}

static struct irp *pipe_pop(struct upipe *pp)
{
    struct irp *irp = pp->queue[pp->head];
    pp->head = (pp->head + 1) % UPIPE_QUEUE;
    pp->count--;
    pp->moved = 0;
    pp->busy = false;
    return irp;
}

/* starts the first request if nothing is in flight; ones that cannot go fail */
static void pipe_kick(struct upipe *pp)
{
    while (pp->count && !pp->busy) {
        if (pipe_send(pp))
            return;
        struct irp *irp = pipe_pop(pp);
        bool gone = !pp->owner->usb || pp->owner->usb->gone;
        urb_finish(irp, gone ? STATUS_DEVICE_NOT_CONNECTED : STATUS_UNSUCCESSFUL,
                   gone ? USBD_STATUS_DEVICE_GONE : USBD_STATUS_INVALID_PARAMETER, 0, true);
    }
}

/* every waiting request on the pipe fails with `st`: an abort, a reset, the device gone */
static void pipe_flush(struct upipe *pp, NTSTATUS st, uint32_t usbd)
{
    struct usb_device *u = pp->owner->usb;
    if (pp->busy && u && !u->gone)
        u->host->ops->abort(u, pp->address);
    pp->busy = false;
    while (pp->count) {
        uint32_t moved = pp->moved;
        struct irp *irp = pipe_pop(pp);
        urb_finish(irp, st, usbd, moved, true);
    }
}

static MS void pipe_cancel(struct dev_obj *dev, struct irp *irp)
{
    struct pnp_dev *p = pnp_of(dev);
    struct upipe *pipes = p ? p->pipes : NULL;
    for (int i = 0; pipes && i < UPIPE_MAX; i++) {
        struct upipe *pp = &pipes[i];
        for (int k = 0; k < pp->count; k++) {
            int at = (pp->head + k) % UPIPE_QUEUE;
            if (pp->queue[at] != irp)
                continue;
            uint32_t moved = 0;
            if (k == 0) {
                if (pp->busy && p->usb && !p->usb->gone)
                    p->usb->host->ops->abort(p->usb, pp->address);
                if (pp->done && pp->result > 0) /* it came back as it was stopped */
                    pp->moved += (uint32_t)pp->result;
                moved = pp->moved;
                pipe_pop(pp);
            } else {
                for (int j = k; j < pp->count - 1; j++)
                    pp->queue[(pp->head + j) % UPIPE_QUEUE] = pp->queue[(pp->head + j + 1) % UPIPE_QUEUE];
                pp->count--;
            }
            urb_finish(irp, STATUS_CANCELLED, USBD_STATUS_CANCELED, moved, true);
            pipe_kick(pp);
            return;
        }
    }
}

/* a page came back: the request goes on, or completes */
static void pipe_done(struct upipe *pp)
{
    pp->done = false;
    pp->busy = false;
    if (!pp->count)
        return;
    struct irp *irp = pp->queue[pp->head];
    uint32_t total = *(uint32_t *)(urb_of(irp) + URB_LENGTH);
    int r = pp->result;
    if (r < 0) {
        uint32_t moved = pp->moved;
        pipe_pop(pp);
        urb_finish(irp, r == E_NODEV ? STATUS_DEVICE_NOT_CONNECTED : STATUS_UNSUCCESSFUL, usbd_status_of(r), moved,
                   true);
    } else {
        pp->moved += (uint32_t)r;
        bool short_read = (pp->address & USB_DIR_IN) && (uint32_t)r < pp->chunk;
        if (pp->moved < total && !short_read && pipe_send(pp))
            return;
        uint32_t moved = pp->moved;
        pipe_pop(pp);
        urb_finish(irp, STATUS_SUCCESS, 0, moved, true);
    }
    pipe_kick(pp);
}

static NTSTATUS pipe_queue(struct upipe *pp, struct irp *irp)
{
    if (pp->count == UPIPE_QUEUE) {
        urb_finish(irp, STATUS_INSUFFICIENT_RESOURCES, USBD_STATUS_NOT_SUPPORTED, 0, true);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    irp->current_stack->control |= SL_PENDING_RETURNED;
    irp->cancel_routine = (void *)pipe_cancel;
    pp->queue[(pp->head + pp->count++) % UPIPE_QUEUE] = irp;
    pipe_kick(pp);
    return STATUS_PENDING;
}

/* a transfer on its way: a driver that waits for one keeps the service running */
static bool usb_waiting(void)
{
    for (int i = 0; i < MAX_PNP; i++) {
        struct upipe *pipes = pnp[i].pdo && pnp[i].is_usb ? pnp[i].pipes : NULL;
        for (int k = 0; pipes && k < UPIPE_MAX; k++)
            if (pipes[k].busy)
                return true;
    }
    return false;
}

/* ---- configurations */

/* USBD_INTERFACE_INFORMATION: Length 0, InterfaceNumber 2, AlternateSetting 3, Class 4.., InterfaceHandle 8,
   NumberOfPipes 0x10, Pipes 0x18 (USBD_PIPE_INFORMATION, 0x18 bytes: MaximumPacketSize 0, EndpointAddress 2,
   Interval 3, PipeType 4, PipeHandle 8, MaximumTransferSize 0x10, PipeFlags 0x14) */
static bool fill_interface(struct pnp_dev *p, uint8_t *info, uint8_t *limit)
{
    struct usb_device *u = p->usb;
    uint16_t len = *(uint16_t *)info;
    if (len < 0x18 || info + len > limit)
        return false;
    int k = -1;
    for (int i = 0; i < u->interface_count; i++)
        if (u->interfaces[i].number == info[2])
            k = i;
    if (k < 0 || info[3]) /* alternate settings other than the first are not kept */
        return false;
    const struct usb_interface *f = &u->interfaces[k];
    info[4] = f->cls, info[5] = f->subclass, info[6] = f->protocol;
    void *handle = &u->interfaces[k];
    memcpy(info + 8, &handle, 8);
    uint32_t room = (uint32_t)(len - 0x18) / 0x18, n = (uint32_t)f->endpoint_count;
    if (n > room)
        return false;
    *(uint32_t *)(info + 0x10) = n;
    for (uint32_t e = 0; e < n; e++) {
        uint8_t *pi = info + 0x18 + 0x18 * e;
        struct upipe *pp = pipe_for(p, k, (int)e);
        if (!pp)
            return false;
        *(uint16_t *)pi = pp->max_packet;
        pi[2] = pp->address;
        pi[3] = pp->interval;
        *(uint32_t *)(pi + 4) = pp->attributes & 3; /* UsbdPipeType{Control,Isochronous,Bulk,Interrupt} */
        memcpy(pi + 8, &pp, 8);
        if (!*(uint32_t *)(pi + 0x10))
            *(uint32_t *)(pi + 0x10) = 0x400000;
    }
    return true;
}

static void select_configuration(struct pnp_dev *p, struct irp *irp)
{
    uint8_t *urb = urb_of(irp);
    uint8_t *config = *(uint8_t **)(urb + 0x18);
    if (!config) { /* unconfigured: nothing more goes to the device */
        urb_finish(irp, STATUS_SUCCESS, 0, 0, false);
        return;
    }
    /* the device was configured when it was plugged in; its endpoints keep their state as Windows' do */
    void *handle = p;
    memcpy(urb + 0x20, &handle, 8);
    uint8_t *limit = urb + *(uint16_t *)(urb + URB_LEN);
    for (uint8_t *info = urb + 0x28; info + 0x18 <= limit; info += *(uint16_t *)info) {
        if (!fill_interface(p, info, limit)) {
            urb_finish(irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER, 0, false);
            return;
        }
    }
    urb_finish(irp, STATUS_SUCCESS, 0, 0, false);
}

static void select_interface(struct pnp_dev *p, struct irp *irp)
{
    uint8_t *urb = urb_of(irp);
    uint8_t *info = urb + 0x20;
    bool ok = fill_interface(p, info, urb + *(uint16_t *)(urb + URB_LEN));
    urb_finish(irp, ok ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER, ok ? 0 : USBD_STATUS_INVALID_PARAMETER, 0, false);
}

/* ---- the request a driver sends down */

static NTSTATUS submit_urb(struct pnp_dev *p, struct irp *irp)
{
    uint8_t *urb = urb_of(irp);
    if (!urb) {
        irp->status = STATUS_INVALID_PARAMETER;
        IofCompleteRequest(irp, 0);
        return STATUS_INVALID_PARAMETER;
    }
    if (!p->usb || p->usb->gone) {
        urb_finish(irp, STATUS_DEVICE_NOT_CONNECTED, USBD_STATUS_DEVICE_GONE, 0, false);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    uint16_t fn = *(uint16_t *)(urb + URB_FUNCTION);
    uint32_t flags = *(uint32_t *)(urb + URB_FLAGS), length = *(uint32_t *)(urb + URB_LENGTH);
    uint8_t setup[8];
    uint8_t in = USB_DIR_IN;
    switch (fn) {
    case 0x00: /* SELECT_CONFIGURATION */
        select_configuration(p, irp);
        break;
    case 0x01: /* SELECT_INTERFACE */
        select_interface(p, irp);
        break;
    case 0x02:   /* ABORT_PIPE */
    case 0x1e:   /* SYNC_RESET_PIPE_AND_CLEAR_STALL */
    case 0x30:   /* SYNC_RESET_PIPE */
    case 0x31: { /* SYNC_CLEAR_STALL */
        struct upipe *pp = pipe_of(p, *(void **)(urb + URB_PIPE));
        if (!pp) {
            urb_finish(irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER, 0, false);
            break;
        }
        pipe_flush(pp, STATUS_CANCELLED, USBD_STATUS_CANCELED);
        if (fn != 0x02) {
            p->usb->host->ops->abort(p->usb, pp->address);
            if (fn != 0x30)
                ucontrol(p, USB_REQ_ENDPOINT, USB_CLEAR_FEATURE, 0, pp->address, NULL, 0);
        }
        urb_finish(irp, STATUS_SUCCESS, 0, 0, false);
        break;
    }
    case 0x07: /* GET_CURRENT_FRAME_NUMBER */
        *(uint32_t *)(urb + 0x18) = usb_now();
        urb_finish(irp, STATUS_SUCCESS, 0, 0, false);
        break;
    case 0x08:   /* CONTROL_TRANSFER */
    case 0x32: { /* CONTROL_TRANSFER_EX */
        struct upipe *pp = pipe_of(p, *(void **)(urb + URB_PIPE));
        if (pp && (pp->attributes & 3) != 0) {
            urb_finish(irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER, 0, true);
            break;
        }
        memcpy(setup, urb + URB_SETUP, 8);
        if (!(setup[6] | setup[7]))
            setup[6] = (uint8_t)length, setup[7] = (uint8_t)(length >> 8);
        control_urb(p, irp, setup);
        break;
    }
    case 0x09: { /* BULK_OR_INTERRUPT_TRANSFER */
        struct upipe *pp = pipe_of(p, *(void **)(urb + URB_PIPE));
        uint8_t kind = pp ? pp->attributes & 3 : 0;
        if (!pp || (kind != 2 && kind != 3)) { /* the direction is the pipe's, as on Windows */
            urb_finish(irp, STATUS_INVALID_PARAMETER, USBD_STATUS_INVALID_PARAMETER, 0, true);
            break;
        }
        return pipe_queue(pp, irp);
    }
    case 0x0a: /* ISOCH_TRANSFER */
        urb_finish(irp, STATUS_NOT_SUPPORTED, USBD_STATUS_NOT_SUPPORTED, 0, false);
        break;
    case 0x0b: case 0x24: case 0x28: /* GET_DESCRIPTOR_FROM_{DEVICE,ENDPOINT,INTERFACE} */
    case 0x0c: case 0x25: case 0x29: { /* SET_DESCRIPTOR_TO_... */
        bool get = fn == 0x0b || fn == 0x24 || fn == 0x28;
        uint8_t to = fn == 0x0b || fn == 0x0c ? 0 : fn == 0x24 || fn == 0x25 ? 2 : 1;
        uint16_t value = (uint16_t)(urb[0x83] << 8 | urb[0x82]);
        setup_packet(setup, (uint8_t)((get ? in : 0) | to), get ? USB_GET_DESCRIPTOR : 7, value,
                     *(uint16_t *)(urb + 0x84), length);
        control_urb(p, irp, setup);
        break;
    }
    case 0x0d: case 0x0e: case 0x0f: case 0x23: /* SET_FEATURE_TO_{DEVICE,INTERFACE,ENDPOINT,OTHER} */
    case 0x10: case 0x11: case 0x12: case 0x22: { /* CLEAR_FEATURE_TO_... */
        bool set = fn <= 0x0f || fn == 0x23;
        uint8_t to = fn == 0x23 || fn == 0x22 ? 3 : (uint8_t)((fn - (set ? 0x0d : 0x10)) & 3);
        *(uint32_t *)(urb + URB_LENGTH) = 0;
        setup_packet(setup, to, set ? USB_SET_FEATURE : USB_CLEAR_FEATURE, *(uint16_t *)(urb + 0x82),
                     *(uint16_t *)(urb + 0x84), 0);
        control_urb(p, irp, setup);
        break;
    }
    case 0x13: case 0x14: case 0x15: case 0x21: { /* GET_STATUS_FROM_{DEVICE,INTERFACE,ENDPOINT,OTHER} */
        uint8_t to = fn == 0x21 ? 3 : (uint8_t)(fn - 0x13);
        setup_packet(setup, (uint8_t)(in | to), USB_GET_STATUS, 0, *(uint16_t *)(urb + 0x84), 2);
        control_urb(p, irp, setup);
        break;
    }
    case 0x17: case 0x18: case 0x19: case 0x20: /* VENDOR_{DEVICE,INTERFACE,ENDPOINT,OTHER} */
    case 0x1a: case 0x1b: case 0x1c: case 0x1f: { /* CLASS_... */
        bool vendor = fn <= 0x19 || fn == 0x20;
        uint8_t to = fn == 0x20 || fn == 0x1f ? 3 : (uint8_t)((fn - (vendor ? 0x17 : 0x1a)) & 3);
        uint8_t type = (uint8_t)((vendor ? 0x40 : 0x20) | to | (flags & USBD_TRANSFER_DIRECTION_IN ? in : 0));
        setup_packet(setup, type, urb[0x81], *(uint16_t *)(urb + 0x82), *(uint16_t *)(urb + 0x84), length);
        control_urb(p, irp, setup);
        break;
    }
    case 0x26: /* GET_CONFIGURATION */
        setup_packet(setup, in, 8, 0, 0, 1);
        control_urb(p, irp, setup);
        break;
    case 0x27: /* GET_INTERFACE */
        setup_packet(setup, in | 1, 10, 0, *(uint16_t *)(urb + 0x84), 1);
        control_urb(p, irp, setup);
        break;
    default:
        klog("ntk: usb: URB function %x not handled", fn);
        urb_finish(irp, STATUS_NOT_SUPPORTED, USBD_STATUS_INVALID_URB_FUNCTION, 0, false);
        break;
    }
    return STATUS_SUCCESS; /* the status the request completed with is in the IRP */
}

static MS NTSTATUS pdo_internal(struct dev_obj *d, struct irp *irp)
{
    struct pnp_dev *p = pnp_of(d);
    struct stack_loc *s = irp->current_stack;
    if (!p || !p->is_usb)
        return pdo_other(d, irp);
    uint32_t code = (uint32_t)s->params[2];
    NTSTATUS st = STATUS_SUCCESS;
    switch (code) {
    case IOCTL_INTERNAL_USB_SUBMIT_URB: {
        NTSTATUS r = submit_urb(p, irp);
        return r == STATUS_PENDING ? STATUS_PENDING : r;
    }
    case IOCTL_INTERNAL_USB_GET_PORT_STATUS: {
        uint32_t *status = (uint32_t *)(uintptr_t)s->params[0];
        bool here = p->usb && !p->usb->gone;
        if (status)
            *status = here ? 3u : 0u; /* USBD_PORT_ENABLED | USBD_PORT_CONNECTED */
        break;
    }
    case IOCTL_INTERNAL_USB_RESET_PORT:
    case IOCTL_INTERNAL_USB_CYCLE_PORT:
        st = p->usb && !p->usb->gone ? STATUS_SUCCESS : STATUS_DEVICE_NOT_CONNECTED;
        break;
    case IOCTL_INTERNAL_USB_GET_HUB_COUNT: {
        uint32_t *count = (uint32_t *)(uintptr_t)s->params[0];
        if (count)
            *count = (uint32_t)(p->usb ? p->usb->depth + 1 : 1);
        break;
    }
    default:
        st = STATUS_NOT_SUPPORTED;
        break;
    }
    irp->status = st;
    IofCompleteRequest(irp, 0);
    return st;
}

/* ---- USB_BUS_INTERFACE_USBDI_GUID {b1a96a13-3de0-4574-9b01-c08feab318d6}, versions 0 to 3 */
static const uint8_t guid_usbdi[16] = {0x13, 0x6a, 0xa9, 0xb1, 0xe0, 0x3d, 0x74, 0x45,
                                       0x9b, 0x01, 0xc0, 0x8f, 0xea, 0xb3, 0x18, 0xd6};

static MS void usbdi_ref(void *ctx)
{
    (void)ctx;
}

static MS void usbdi_version(void *ctx, uint32_t *info, uint32_t *hcd)
{
    (void)ctx;
    if (info)
        info[0] = 0x600, info[1] = 0x300; /* USBD_VERSION_INFORMATION: USBDI and USB versions */
    if (hcd)
        *hcd = 0x300;
}

static MS NTSTATUS usbdi_bus_time(void *ctx, uint32_t *frame)
{
    (void)ctx;
    if (frame)
        *frame = usb_now();
    return STATUS_SUCCESS;
}

static MS NTSTATUS usbdi_iso_out(void *ctx, void *urb)
{
    (void)ctx, (void)urb;
    return STATUS_NOT_SUPPORTED;
}

static MS NTSTATUS usbdi_bus_info(void *ctx, uint32_t level, void *buf, uint32_t *len, uint32_t *actual)
{
    (void)ctx;
    if (level != 0 || !len || *len < 16)
        return STATUS_BUFFER_TOO_SMALL;
    uint32_t *b = buf; /* USB_BUS_INFORMATION_LEVEL_0: TotalBandwidth, ConsumedBandwidth */
    b[0] = 12000, b[1] = 0;
    if (actual)
        *actual = 8;
    return STATUS_SUCCESS;
}

static MS uint8_t usbdi_high_speed(void *ctx)
{
    struct pnp_dev *p = ctx;
    return p && p->usb && p->usb->speed >= USB_HIGH;
}

static MS NTSTATUS usbdi_log(void *ctx, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    (void)ctx, (void)a, (void)b, (void)c, (void)d;
    return STATUS_SUCCESS;
}

static MS NTSTATUS usbdi_controller(void *ctx, uint32_t *flags, uint16_t *vendor, uint16_t *device, uint8_t *cls,
                                    uint8_t *sub, uint8_t *rev, uint8_t *prog)
{
    (void)ctx;
    if (flags)
        *flags = 0;
    if (vendor)
        *vendor = 0x1b36;
    if (device)
        *device = 0x000d;
    if (cls)
        *cls = 0x0c;
    if (sub)
        *sub = 0x03;
    if (rev)
        *rev = 1;
    if (prog)
        *prog = 0x30;
    return STATUS_SUCCESS;
}

static NTSTATUS usb_interface(struct dev_obj *pdo, const struct stack_loc *s)
{
    const uint8_t *guid = (const uint8_t *)(uintptr_t)s->params[0];
    uint16_t size = (uint16_t)s->params[1], version = (uint16_t)(s->params[1] >> 16);
    uint8_t *out = (uint8_t *)(uintptr_t)s->params[2];
    struct pnp_dev *p = pnp_of(pdo);
    if (!guid || !out || !p || !p->is_usb || memcmp(guid, guid_usbdi, 16))
        return STATUS_NOT_SUPPORTED;
    const void *fns[] = {usbdi_ref, usbdi_ref, usbdi_version, usbdi_bus_time, usbdi_iso_out, usbdi_bus_info,
                         usbdi_high_speed, usbdi_log, usbdi_bus_time, usbdi_controller};
    static const uint8_t count[4] = {6, 7, 8, 10};
    if (version > 3)
        version = 3;
    uint16_t need = (uint16_t)(16 + 8 * count[version]);
    if (size < need)
        return STATUS_INVALID_PARAMETER;
    *(uint16_t *)out = need;
    *(uint16_t *)(out + 2) = version;
    void *ctx = p;
    memcpy(out + 8, &ctx, 8);
    memcpy(out + 16, fns, 8u * count[version]);
    return STATUS_SUCCESS;
}

/* a USB device's stack gone (its driver stopped, or the device unplugged): what its pipes held fails */
static void usbk_release(struct pnp_dev *p)
{
    struct upipe *pipes = p->pipes;
    for (int k = 0; pipes && k < UPIPE_MAX; k++)
        if (pipes[k].owner)
            pipe_flush(&pipes[k], STATUS_DEVICE_NOT_CONNECTED, USBD_STATUS_DEVICE_GONE);
    kfree(pipes);
    p->pipes = NULL;
}

/* ---- devices coming and going (the USB service, outside any driver: it only marks them) */

static void usbk_hook(struct usb_device *dev, bool gone)
{
    if (gone)
        for (int i = 0; i < MAX_PNP; i++)
            if (pnp[i].pdo && pnp[i].usb == dev) {
                pnp[i].usb = NULL;
                pnp[i].usb_gone = true;
            }
    usb_due = true;
}

static void usbk_init(void)
{
    if (!usb_hooked) {
        usb_hooked = true;
        usb_free_hook = usbk_hook;
    }
}

/* from ntk_service, before any driver is loaded: USB devices come and go under watch, and a HID device that the
   system's own input leaves alone gets the in-box HidUsb (hidusbk.inc) */
static void usbk_watch(void)
{
    if (usb_free_hook || hal_in_interrupt())
        return;
    usb_free_hook = usbk_hook;
    static struct usb_free now[8];
    int n = usb_free_devices(now, ARRAY_SIZE(now));
    for (int i = 0; i < n; i++)
        if (now[i].cls == 3)
            usb_due = true;
}

static bool hidusb_create(void);

/* from ntk_service: transfers that came back, devices unplugged (their requests fail, their stacks go), devices
   plugged in that an installed driver serves */
static void usbk_service(void)
{
    if (!usb_due)
        return;
    usb_due = false;
    for (int i = 0; i < MAX_PNP; i++) {
        struct pnp_dev *p = &pnp[i];
        if (!p->pdo || !p->is_usb)
            continue;
        struct upipe *pipes = p->pipes;
        for (int k = 0; pipes && k < UPIPE_MAX; k++) {
            struct upipe *pp = &pipes[k];
            if (!pp->owner)
                continue;
            if (p->usb_gone)
                pipe_flush(pp, STATUS_DEVICE_NOT_CONNECTED, USBD_STATUS_DEVICE_GONE);
            else if (pp->done)
                pipe_done(pp);
        }
        /* the stack goes only once no driver code waits under this service: a dispatch routine that waits for a
           transfer gets its failure first and returns, before its device is deleted under it */
        if (p->usb_gone && polling_waits) {
            usb_due = true;
            continue;
        }
        if (p->usb_gone) {
            char name[48];
            pdo_name(p, name, sizeof(name));
            klog("ntk: usb device %s unplugged", name);
            pnp_request(p->pdo, 0x17 /* IRP_MN_SURPRISE_REMOVAL */, 0, 0);
            pnp_remove_one(p);
        }
    }
    if (polling_waits) { /* new devices' drivers start once nothing waits under this service either */
        usb_due = true;
        return;
    }
    int count = w32_dev_count();
    for (int i = 0; i < count; i++) {
        char service[64];
        if (!w32_dev_usb(i) || !w32_dev_property(i, SPDRP_SERVICE, service, sizeof(service)))
            continue;
        bool known = false;
        for (int k = 0; k < MAX_PNP; k++)
            known |= pnp[k].pdo && pnp[k].index == i;
        if (!known && !driver_named(service) && !str_casecmp(service, "HidUsb"))
            hidusb_create();
        if (!known && driver_named(service))
            ntk_pnp_add(service);
    }
}

/* ---- USBD.SYS: the descriptor helpers */

static MS uint8_t *USBD_ParseDescriptors(uint8_t *buf, uint32_t total, uint8_t *start, int32_t type)
{
    uint8_t *end = buf + total;
    for (uint8_t *d = start; d && d + 2 <= end && d[0] >= 2; d += d[0])
        if (d[1] == (uint8_t)type)
            return d;
    return NULL;
}

static MS uint8_t *USBD_ParseConfigurationDescriptorEx(uint8_t *config, uint8_t *start, int32_t number, int32_t alt,
                                                       int32_t cls, int32_t sub, int32_t proto)
{
    uint32_t total = *(uint16_t *)(config + 2);
    for (uint8_t *d = start; (d = USBD_ParseDescriptors(config, total, d, 4)); d += d[0]) {
        if (d[0] < 9)
            continue;
        if ((number == -1 || d[2] == number) && (alt == -1 || d[3] == alt) && (cls == -1 || d[5] == cls) &&
            (sub == -1 || d[6] == sub) && (proto == -1 || d[7] == proto))
            return d;
    }
    return NULL;
}

static MS uint8_t *USBD_ParseConfigurationDescriptor(uint8_t *config, uint8_t number, uint8_t alt)
{
    return USBD_ParseConfigurationDescriptorEx(config, config, number, alt, -1, -1, -1);
}

static MS uint32_t USBD_GetInterfaceLength(uint8_t *intf, uint8_t *end)
{
    uint32_t n = intf[0];
    for (uint8_t *d = intf + intf[0]; d + 2 <= end && d[0] >= 2 && d[1] != 4; d += d[0])
        n += d[0];
    return n;
}

static MS void USBD_GetUSBDIVersion(uint32_t *info)
{
    usbdi_version(NULL, info, NULL);
}

/* USBD_INTERFACE_LIST_ENTRY: {InterfaceDescriptor, Interface}, ended by a NULL descriptor */
static MS uint8_t *USBD_CreateConfigurationRequestEx(uint8_t *config, void **list)
{
    uint32_t size = 0x28;
    for (void **e = list; e[0]; e += 2) {
        uint8_t *d = e[0];
        size += 0x18 + 0x18u * MAX(d[4], 1);
    }
    uint8_t *urb = ExAllocatePoolWithTag(0, MAX(size, 0x100u), 0x44425355 /* "USBD" */);
    if (!urb)
        return NULL;
    memset(urb, 0, MAX(size, 0x100u));
    *(uint16_t *)(urb + URB_LEN) = (uint16_t)size;
    *(uint16_t *)(urb + URB_FUNCTION) = 0; /* SELECT_CONFIGURATION */
    memcpy(urb + 0x18, &config, 8);
    uint8_t *info = urb + 0x28;
    for (void **e = list; e[0]; e += 2) {
        uint8_t *d = e[0];
        uint16_t len = (uint16_t)(0x18 + 0x18u * MAX(d[4], 1));
        *(uint16_t *)info = len;
        info[2] = d[2], info[3] = d[3];
        *(uint32_t *)(info + 0x10) = d[4];
        for (int k = 0; k < d[4]; k++)
            *(uint32_t *)(info + 0x18 + 0x18 * k + 0x10) = 0x400000; /* MaximumTransferSize */
        e[1] = info;
        info += len;
    }
    return urb;
}

/* the older form: every interface's first alternate setting */
static MS uint8_t *USBD_CreateConfigurationRequest(uint8_t *config, uint16_t *size)
{
    void *list[2 * USB_MAX_INTERFACES + 2] = {0};
    int n = 0;
    for (uint8_t *d = config; n < USB_MAX_INTERFACES &&
                              (d = USBD_ParseConfigurationDescriptorEx(config, d, -1, 0, -1, -1, -1));
         d += d[0])
        list[2 * n++] = d;
    uint8_t *urb = USBD_CreateConfigurationRequestEx(config, list);
    if (urb && size)
        *size = *(uint16_t *)urb;
    return urb;
}

static MS NTSTATUS USBD_QueryBusTime(void *pdo, uint32_t *frame)
{
    (void)pdo;
    return usbdi_bus_time(NULL, frame);
}

static MS uint32_t USBD_CalculateUsbBandwidth(uint32_t packet, uint8_t type, uint8_t high)
{
    (void)type, (void)high;
    return packet * 8;
}

#define USBK_EXPORTS                                                                                             \
    E(USBD_ParseDescriptors), E(USBD_ParseConfigurationDescriptorEx), E(USBD_ParseConfigurationDescriptor),      \
        E(USBD_GetInterfaceLength), E(USBD_GetUSBDIVersion), E(USBD_CreateConfigurationRequestEx),               \
        E(USBD_CreateConfigurationRequest), E(USBD_QueryBusTime), E(USBD_CalculateUsbBandwidth)
