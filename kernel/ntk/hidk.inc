/* hidclass.sys: the HID class driver, for HID minidrivers (game controllers, vJoy-style virtual devices, vendor
   keyboards and mice, the drivers of HID over other buses).

   A minidriver calls HidRegisterMinidriver from DriverEntry; from then on the class driver owns its driver
   object: AddDevice and every dispatch come here first. Each device gets a functional device object whose
   extension starts with HID_DEVICE_EXTENSION (the physical device, the device below, the minidriver's own
   extension); the minidriver is called on it with an extra stack location, as Windows' class driver does. When the
   device starts, the class driver asks for its descriptors and attributes (the internal IOCTL_HID_* requests),
   reads the report descriptor (synth/hidparse.h) and makes a device for each top-level collection: a devnode
   HID\VID_xxxx&PID_xxxx\... in the device tree with GUID_DEVINTERFACE_HID turned on, which programs open with
   CreateFile and read with ReadFile and hid.dll (kernel/win32/hid.c). One IOCTL_HID_READ_REPORT is kept at the
   minidriver; each report it completes goes into its collection's ring and to the reads waiting there. */

#include <synth/hidparse.h>

#define HID_DEVS 4
#define HID_MINIS 4
#define HID_WAITING 8
#define HID_CTL(id, method) (0xb0000u | (uint32_t)(id) << 2 | (method))
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120u)
#define STATUS_DELETE_PENDING ((NTSTATUS)0xc0000056u)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xc0000206u)
#define STATUS_DEVICE_NOT_CONNECTED ((NTSTATUS)0xc000009du)

enum {
    /* the class driver to its minidriver (IRP_MJ_INTERNAL_DEVICE_CONTROL) */
    HIDM_DEVICE_DESCRIPTOR = HID_CTL(0, 3),
    HIDM_REPORT_DESCRIPTOR = HID_CTL(1, 3),
    HIDM_READ_REPORT = HID_CTL(2, 3),
    HIDM_WRITE_REPORT = HID_CTL(3, 3),
    HIDM_GET_STRING = HID_CTL(4, 3),
    HIDM_ACTIVATE = HID_CTL(7, 3),
    HIDM_ATTRIBUTES = HID_CTL(9, 3),
    /* programs to a collection (IRP_MJ_DEVICE_CONTROL); the report ones go on to the minidriver as they are */
    HIDC_GET_FEATURE = HID_CTL(100, 2),
    HIDC_SET_FEATURE = HID_CTL(100, 1),
    HIDC_SET_OUTPUT_REPORT = HID_CTL(101, 1),
    HIDC_PHYSICAL_DESCRIPTOR = HID_CTL(102, 2),
    HIDC_HARDWARE_ID = HID_CTL(103, 2),
    HIDC_GET_INPUT_REPORT = HID_CTL(104, 2),
    HIDC_GET_OUTPUT_REPORT = HID_CTL(105, 2),
    HIDC_MANUFACTURER = HID_CTL(110, 2),
    HIDC_PRODUCT = HID_CTL(111, 2),
    HIDC_SERIAL = HID_CTL(112, 2),
    HIDC_INDEXED_STRING = HID_CTL(120, 2),
    HIDC_COLLECTION_DESCRIPTOR = HID_CTL(100, 3),
    HIDC_FLUSH_QUEUE = HID_CTL(101, 3),
    HIDC_GET_POLL = HID_CTL(102, 0),
    HIDC_SET_POLL = HID_CTL(103, 0),
    HIDC_GET_BUFFERS = HID_CTL(104, 0),
    HIDC_SET_BUFFERS = HID_CTL(105, 0),
    HIDC_COLLECTION_INFORMATION = HID_CTL(106, 0),
};

/* the collection descriptor programs get (IOCTL_HID_GET_COLLECTION_DESCRIPTOR), which hid.dll turns into its
   preparsed data: this header, then the whole report descriptor */
struct hid_coll_header {
    char magic[4]; /* "HIDS" */
    uint16_t length;
    uint8_t col, ncols;
};

/* GUID_DEVINTERFACE_HID {4d1e55b2-f16f-11cf-88cb-001111000030} */
static const uint8_t guid_hid[16] = {0xb2, 0x55, 0x1e, 0x4d, 0x6f, 0xf1, 0xcf, 0x11,
                                     0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};

struct hid_mini { /* a registered minidriver: its own AddDevice and dispatch routines */
    struct drv_obj *drv;
    void *major[IRP_MJ_COUNT];
    void *add;
    uint32_t ext_size;
    bool polled;
};

struct hid_dev;

struct hid_col { /* a top-level collection: its device, devnode, link and reports waiting to be read */
    struct hid_dev *owner;
    struct dev_obj *dev;
    int node;
    struct ustr *link;
    uint16_t in_len, out_len, feat_len;
    uint8_t *ring; /* buffers input reports of in_len bytes, the oldest dropped when it is full */
    uint32_t ring_max, head, count;
    struct irp *waiting[HID_WAITING];
    int nwait;
};

struct hid_dev {
    struct dev_obj *fdo, *pdo, *next;
    struct hid_mini *mini;
    uint8_t *rdesc;
    uint16_t rdesc_len, vid, pid, ver;
    struct hidp_desc *desc;
    struct hid_col cols[HIDP_MAX_COLS];
    int ncols;
    struct irp *read; /* the one read kept at the minidriver */
    uint8_t *read_buf;
    uint16_t read_len;
    bool reading, issuing, stopping, read_failed;
};

static struct hid_mini hid_minis[HID_MINIS];
static struct hid_dev *hid_devs[HID_DEVS];

static struct hid_mini *hid_mini_of(const struct drv_obj *drv)
{
    for (int i = 0; drv && i < HID_MINIS; i++)
        if (hid_minis[i].drv == drv)
            return &hid_minis[i];
    return NULL;
}

static struct hid_dev *hid_fdo_of(const struct dev_obj *d)
{
    for (int i = 0; d && i < HID_DEVS; i++)
        if (hid_devs[i] && hid_devs[i]->fdo == d)
            return hid_devs[i];
    return NULL;
}

static struct hid_col *hid_col_of(const struct dev_obj *d)
{
    for (int i = 0; d && i < HID_DEVS; i++)
        for (int k = 0; hid_devs[i] && k < hid_devs[i]->ncols; k++)
            if (hid_devs[i]->cols[k].dev == d)
                return &hid_devs[i]->cols[k];
    return NULL;
}

/* the minidriver called on the device, a stack location further down, as IoCallDriver would for a device of
   its own */
static NTSTATUS hid_call_mini(struct hid_dev *h, struct irp *irp)
{
    if (irp->current_location <= 1)
        return STATUS_INVALID_PARAMETER;
    irp->current_location--;
    struct stack_loc *s = --irp->current_stack;
    s->device = h->fdo;
    typedef NTSTATUS(MS * dispatch_fn)(struct dev_obj *, struct irp *);
    return ((dispatch_fn)h->mini->major[s->major])(h->fdo, irp);
}

static MS NTSTATUS hid_sync_done(struct dev_obj *d, struct irp *irp, void *ctx)
{
    (void)d, (void)irp;
    *(volatile bool *)ctx = true;
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* waits for a request the minidriver pended; false when it never came back (the request is then left to it) */
static bool hid_wait(struct irp *irp, volatile bool *done)
{
    for (int i = 0; i < 5000 && !*done; i++) {
        ntk_service();
        if (!*done)
            hal_sleep_ms(1);
    }
    if (!*done)
        IoCancelIrp(irp);
    for (int i = 0; i < 100 && !*done; i++) {
        ntk_service();
        if (!*done)
            hal_sleep_ms(1);
    }
    return *done;
}

/* the current request passed to the minidriver in the next stack location, waited for, and left for the caller
   to complete */
static NTSTATUS hid_pass_sync(struct hid_dev *h, struct irp *irp)
{
    volatile bool *done = kzalloc(sizeof(bool));
    if (!done)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct stack_loc *s = irp->current_stack, *next = s - 1;
    *next = *s;
    next->completion = (void *)hid_sync_done;
    next->context = (void *)done;
    next->control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    NTSTATUS st = hid_call_mini(h, irp);
    if (st != STATUS_PENDING && !*done) /* not completed: its status stands */
        *done = true;
    else if (!hid_wait(irp, done))
        return STATUS_TIMEOUT;
    if (*done && irp->current_stack == s)
        st = irp->status;
    kfree((void *)done);
    return st;
}

/* the current request passed on, not waited for */
static NTSTATUS hid_pass(struct hid_dev *h, struct irp *irp)
{
    struct stack_loc *s = irp->current_stack;
    s[-1] = *s;
    s[-1].completion = s[-1].context = NULL;
    s[-1].control = 0;
    return hid_call_mini(h, irp);
}

/* an internal request to the minidriver, in a request of its own: METHOD_NEITHER, the buffer as UserBuffer */
static NTSTATUS hid_mini_ioctl(struct hid_dev *h, uint32_t code, void *buf, uint32_t len, uint64_t type3,
                               uint32_t *info)
{
    struct irp *irp = IoAllocateIrp(h->fdo->stack_size, 0);
    volatile bool *done = kzalloc(sizeof(bool));
    if (!irp || !done) {
        kfree(irp), kfree((void *)done);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    struct stack_loc *s = irp->current_stack - 1;
    s->major = 0x0f;
    s->params[0] = len;
    s->params[2] = code;
    s->params[3] = type3;
    s->completion = (void *)hid_sync_done;
    s->context = (void *)done;
    s->control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
    irp->user_buffer = buf;
    irp->status = STATUS_NOT_SUPPORTED;
    NTSTATUS st = hid_call_mini(h, irp);
    if (st != STATUS_PENDING && !*done) {
        kfree(irp), kfree((void *)done);
        return st;
    }
    if (!hid_wait(irp, done))
        return STATUS_TIMEOUT; /* the minidriver still holds it */
    st = irp->status;
    if (info)
        *info = (uint32_t)irp->information;
    kfree(irp);
    kfree((void *)done);
    return st;
}

/* a report transfer (HID_XFER_PACKET): the ID byte stays at the front only when the device numbers its reports */
static NTSTATUS hid_xfer(struct hid_dev *h, uint32_t code, uint8_t *report, uint32_t len, uint32_t *info)
{
    struct {
        uint8_t *buf;
        uint32_t len;
        uint8_t id;
    } packet = {report, len, len ? report[0] : 0};
    if (!len)
        return STATUS_INVALID_BUFFER_SIZE;
    if (!h->desc->ids)
        packet.buf++, packet.len--;
    uint32_t got = 0;
    NTSTATUS st = hid_mini_ioctl(h, code, &packet, sizeof(packet), 0, &got);
    if (info)
        *info = st >= 0 ? MIN(got + (h->desc->ids ? 0u : 1u), len) : 0;
    return st;
}

/* ---- input reports */

static void hid_fill(struct hid_col *c, struct irp *irp)
{
    uint32_t len = (uint32_t)irp->current_stack->params[0], n = 0;
    uint8_t *out = irp->system_buffer ? irp->system_buffer : irp->user_buffer;
    while (c->count && n + c->in_len <= len) { /* as many whole reports as fit */
        memcpy(out + n, c->ring + (size_t)c->head * c->in_len, c->in_len);
        c->head = (c->head + 1) % c->ring_max;
        c->count--;
        n += c->in_len;
    }
    irp->information = n;
    irp->status = STATUS_SUCCESS;
}

static void hid_complete_waiting(struct hid_col *c)
{
    while (c->nwait && c->count) {
        struct irp *irp = c->waiting[0];
        memmove(c->waiting, c->waiting + 1, sizeof(c->waiting[0]) * (size_t)--c->nwait);
        irp->cancel_routine = NULL;
        hid_fill(c, irp);
        IofCompleteRequest(irp, 0);
    }
}

/* a report from the device: to the collection whose report it is */
static void hid_report_in(struct hid_dev *h, const uint8_t *buf, uint32_t n)
{
    if (!n)
        return;
    uint8_t id = h->desc->ids ? buf[0] : 0;
    int col = 0;
    for (int i = 0; i < h->desc->nreports; i++)
        if (h->desc->reports[i].kind == HIDP_INPUT && h->desc->reports[i].id == id)
            col = h->desc->reports[i].col;
    if (col >= h->ncols)
        return;
    struct hid_col *c = &h->cols[col];
    if (!c->ring || !c->in_len)
        return;
    if (c->count == c->ring_max) { /* full: the oldest goes */
        c->head = (c->head + 1) % c->ring_max;
        c->count--;
    }
    uint8_t *slot = c->ring + (size_t)((c->head + c->count) % c->ring_max) * c->in_len;
    memset(slot, 0, c->in_len);
    if (h->desc->ids)
        memcpy(slot, buf, MIN(n, (uint32_t)c->in_len));
    else
        memcpy(slot + 1, buf, MIN(n, (uint32_t)c->in_len - 1u));
    c->count++;
    hid_complete_waiting(c);
}

static void hid_read_issue(struct hid_dev *h);

static MS NTSTATUS hid_read_done(struct dev_obj *d, struct irp *irp, void *ctx)
{
    (void)d;
    struct hid_dev *h = ctx;
    h->reading = false;
    if (irp->status >= 0)
        hid_report_in(h, h->read_buf, (uint32_t)MIN(irp->information, (uint64_t)h->read_len));
    else
        h->read_failed = true;
    if (!h->issuing)
        hid_read_issue(h);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/* keeps a read at the minidriver; one it completes at once is sent again, a few times, then left for the next
   program read to send */
static void hid_read_issue(struct hid_dev *h)
{
    if (h->mini->polled || !h->read)
        return;
    h->issuing = true;
    for (int i = 0; i < 32 && !h->stopping && !h->reading && !h->read_failed; i++) {
        IoReuseIrp(h->read, STATUS_NOT_SUPPORTED);
        struct stack_loc *s = h->read->current_stack - 1;
        s->major = 0x0f;
        s->params[0] = h->read_len;
        s->params[2] = HIDM_READ_REPORT;
        s->completion = (void *)hid_read_done;
        s->context = h;
        s->control = SL_INVOKE_ON_SUCCESS | SL_INVOKE_ON_ERROR | SL_INVOKE_ON_CANCEL;
        h->read->user_buffer = h->read_buf;
        h->reading = true;
        hid_call_mini(h, h->read);
    }
    h->issuing = false;
}

static MS void hid_read_cancel(struct dev_obj *d, struct irp *irp)
{
    struct hid_col *c = hid_col_of(d);
    for (int i = 0; c && i < c->nwait; i++)
        if (c->waiting[i] == irp) {
            memmove(c->waiting + i, c->waiting + i + 1, sizeof(c->waiting[0]) * (size_t)(c->nwait - i - 1));
            c->nwait--;
            break;
        }
    irp->status = STATUS_CANCELLED;
    irp->information = 0;
    IofCompleteRequest(irp, 0);
}

/* ---- a collection's requests from programs */

static NTSTATUS hid_col_read(struct hid_col *c, struct irp *irp)
{
    struct hid_dev *h = c->owner;
    if ((uint32_t)irp->current_stack->params[0] < c->in_len)
        return STATUS_INVALID_BUFFER_SIZE;
    if (h->mini->polled && !c->count) { /* a polled device answers each read with what it has now */
        uint32_t got = 0;
        NTSTATUS st = hid_mini_ioctl(h, HIDM_READ_REPORT, h->read_buf, h->read_len, 0, &got);
        if (st < 0)
            return st;
        hid_report_in(h, h->read_buf, MIN(got, (uint32_t)h->read_len));
    }
    if (c->count) {
        hid_fill(c, irp);
        return STATUS_SUCCESS;
    }
    if (h->stopping)
        return STATUS_DEVICE_NOT_CONNECTED;
    if (c->nwait >= HID_WAITING)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (!h->reading) { /* a read the minidriver failed or completed too often: once more for this one */
        h->read_failed = false;
        hid_read_issue(h);
        if (c->count) {
            hid_fill(c, irp);
            return STATUS_SUCCESS;
        }
    }
    c->waiting[c->nwait++] = irp;
    irp->cancel_routine = (void *)hid_read_cancel;
    irp->current_stack->control |= SL_PENDING_RETURNED;
    return STATUS_PENDING;
}

static uint32_t wide_len(const uint16_t *s, uint32_t max)
{
    uint32_t n = 0;
    while (n < max && s[n])
        n++;
    return n;
}

static NTSTATUS hid_col_ioctl(struct hid_col *c, struct irp *irp)
{
    struct hid_dev *h = c->owner;
    struct stack_loc *s = irp->current_stack;
    uint32_t out_len = (uint32_t)s->params[0], in_len = (uint32_t)s->params[1], code = (uint32_t)s->params[2];
    uint8_t *sys = irp->system_buffer, *out = irp->user_buffer;
    irp->information = 0;
    switch (code) {
    case HIDC_COLLECTION_INFORMATION: { /* HID_COLLECTION_INFORMATION */
        if (out_len < 12)
            return STATUS_INVALID_BUFFER_SIZE;
        uint32_t size = (uint32_t)sizeof(struct hid_coll_header) + h->rdesc_len;
        memset(sys, 0, 12);
        memcpy(sys, &size, 4);
        sys[4] = h->mini->polled;
        memcpy(sys + 6, &h->vid, 2);
        memcpy(sys + 8, &h->pid, 2);
        memcpy(sys + 10, &h->ver, 2);
        irp->information = 12;
        return STATUS_SUCCESS;
    }
    case HIDC_COLLECTION_DESCRIPTOR: {
        uint32_t size = (uint32_t)sizeof(struct hid_coll_header) + h->rdesc_len;
        if (!out || out_len < size)
            return STATUS_INVALID_BUFFER_SIZE;
        struct hid_coll_header hd = {{'H', 'I', 'D', 'S'}, h->rdesc_len, (uint8_t)(c - h->cols), (uint8_t)h->ncols};
        memcpy(out, &hd, sizeof(hd));
        memcpy(out + sizeof(hd), h->rdesc, h->rdesc_len);
        irp->information = size;
        return STATUS_SUCCESS;
    }
    case HIDC_MANUFACTURER:
    case HIDC_PRODUCT:
    case HIDC_SERIAL:
    case HIDC_INDEXED_STRING: {
        uint16_t text[128] = {0};
        uint64_t which = code == HIDC_MANUFACTURER ? 14 : code == HIDC_PRODUCT ? 15 : 16;
        uint32_t mcode = HIDM_GET_STRING;
        if (code == HIDC_INDEXED_STRING) {
            uint32_t index = 0;
            if (!sys || in_len < 4)
                return STATUS_INVALID_PARAMETER;
            memcpy(&index, sys, 4);
            which = index, mcode = HIDC_INDEXED_STRING;
        }
        NTSTATUS st = hid_mini_ioctl(h, mcode, text, sizeof(text) - 2, which | 0x0409ull << 16, NULL);
        if (st < 0)
            return st;
        uint32_t n = (wide_len(text, 127) + 1) * 2;
        if (!out || out_len < 2)
            return STATUS_INVALID_BUFFER_SIZE;
        memcpy(out, text, MIN(n, out_len));
        irp->information = MIN(n, out_len);
        return n > out_len ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
    }
    case HIDC_GET_FEATURE:
    case HIDC_GET_INPUT_REPORT:
    case HIDC_GET_OUTPUT_REPORT: {
        if (!out || !out_len)
            return STATUS_INVALID_BUFFER_SIZE;
        uint8_t *buf = kzalloc(out_len);
        if (!buf)
            return STATUS_INSUFFICIENT_RESOURCES;
        buf[0] = sys && in_len ? sys[0] : out[0]; /* the report's ID, from the program's buffer */
        uint32_t got = 0;
        NTSTATUS st = hid_xfer(h, code, buf, out_len, &got);
        if (st >= 0) {
            memcpy(out, buf, got);
            irp->information = got;
        }
        kfree(buf);
        return st;
    }
    case HIDC_SET_FEATURE:
    case HIDC_SET_OUTPUT_REPORT: { /* the report in the input buffer, else the output one */
        uint8_t *report = sys && in_len ? sys : out;
        uint32_t len = sys && in_len ? in_len : out_len;
        if (!report || !len)
            return STATUS_INVALID_BUFFER_SIZE;
        uint8_t *buf = kmalloc(len);
        if (!buf)
            return STATUS_INSUFFICIENT_RESOURCES;
        memcpy(buf, report, len);
        NTSTATUS st = hid_xfer(h, code, buf, len, NULL);
        kfree(buf);
        if (st >= 0)
            irp->information = len;
        return st;
    }
    case HIDC_GET_BUFFERS:
        if (out_len < 4)
            return STATUS_INVALID_BUFFER_SIZE;
        memcpy(sys, &c->ring_max, 4);
        irp->information = 4;
        return STATUS_SUCCESS;
    case HIDC_SET_BUFFERS: {
        uint32_t n = 0;
        if (in_len < 4)
            return STATUS_INVALID_BUFFER_SIZE;
        memcpy(&n, sys, 4);
        if (n < 2 || n > 512)
            return STATUS_INVALID_PARAMETER;
        uint8_t *ring = kzalloc((size_t)n * c->in_len);
        if (!ring)
            return STATUS_INSUFFICIENT_RESOURCES;
        kfree(c->ring);
        c->ring = ring, c->ring_max = n, c->head = c->count = 0;
        return STATUS_SUCCESS;
    }
    case HIDC_FLUSH_QUEUE:
        c->head = c->count = 0;
        return STATUS_SUCCESS;
    case HIDC_GET_POLL: {
        uint32_t ms = 0;
        if (out_len < 4)
            return STATUS_INVALID_BUFFER_SIZE;
        memcpy(sys, &ms, 4);
        irp->information = 4;
        return STATUS_SUCCESS;
    }
    case HIDC_SET_POLL:
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS hid_col_dispatch(struct hid_col *c, struct irp *irp)
{
    struct hid_dev *h = c->owner;
    struct stack_loc *s = irp->current_stack;
    NTSTATUS st;
    switch (s->major) {
    case IRP_MJ_CREATE:
    case IRP_MJ_CLOSE:
        st = h->stopping && s->major == IRP_MJ_CREATE ? STATUS_DELETE_PENDING : STATUS_SUCCESS;
        break;
    case IRP_MJ_CLEANUP: /* the handle's reads end */
        for (int i = c->nwait - 1; i >= 0; i--)
            if (c->waiting[i]->current_stack->file == s->file) {
                struct irp *w = c->waiting[i];
                memmove(c->waiting + i, c->waiting + i + 1, sizeof(c->waiting[0]) * (size_t)(c->nwait - i - 1));
                c->nwait--;
                w->cancel_routine = NULL;
                w->status = STATUS_CANCELLED;
                w->information = 0;
                IofCompleteRequest(w, 0);
            }
        st = STATUS_SUCCESS;
        break;
    case IRP_MJ_READ:
        st = hid_col_read(c, irp);
        if (st == STATUS_PENDING)
            return st;
        break;
    case IRP_MJ_WRITE: {
        uint32_t len = (uint32_t)s->params[0];
        uint8_t *buf = irp->system_buffer ? irp->system_buffer : irp->user_buffer;
        uint32_t done = 0;
        if (len < c->out_len || !c->out_len)
            st = STATUS_INVALID_BUFFER_SIZE;
        else
            st = hid_xfer(h, HIDM_WRITE_REPORT, buf, c->out_len, &done);
        irp->information = st >= 0 ? c->out_len : 0;
        break;
    }
    case IRP_MJ_DEVICE_CONTROL:
        st = hid_col_ioctl(c, irp);
        break;
    case IRP_MJ_PNP:
    case IRP_MJ_POWER:
        st = irp->status;
        break;
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    if (st != STATUS_PENDING) {
        irp->status = st;
        IofCompleteRequest(irp, 0);
    }
    return st;
}

/* ---- starting and removing a device */

static void hid_cols_remove(struct hid_dev *h)
{
    h->stopping = true;
    if (h->reading && h->read) { /* the minidriver gives the read back */
        IoCancelIrp(h->read);
        for (int i = 0; i < 200 && h->reading; i++) {
            ntk_service();
            if (h->reading)
                hal_sleep_ms(1);
        }
    }
    for (int k = 0; k < h->ncols; k++) {
        struct hid_col *c = &h->cols[k];
        while (c->nwait) {
            struct irp *w = c->waiting[--c->nwait];
            w->cancel_routine = NULL;
            w->status = STATUS_DEVICE_NOT_CONNECTED;
            w->information = 0;
            IofCompleteRequest(w, 0);
        }
        if (c->link) {
            IoDeleteSymbolicLink(c->link);
            kfree(c->link);
        }
        if (c->node >= 0) {
            w32_dev_interface(c->node, guid_hid, false);
            w32_dev_hid_remove(c->node);
        }
        if (c->dev)
            IoDeleteDevice(c->dev);
        kfree(c->ring);
        memset(c, 0, sizeof(*c));
    }
    h->ncols = 0;
}

static void hid_product(struct hid_dev *h, char *out, size_t cap)
{
    uint16_t text[64] = {0};
    out[0] = 0;
    if (hid_mini_ioctl(h, HIDM_GET_STRING, text, sizeof(text) - 2, 15 | 0x0409ull << 16, NULL) < 0)
        return;
    size_t n = 0;
    for (int i = 0; i < 63 && text[i] && n + 1 < cap; i++)
        out[n++] = text[i] < 0x80 ? (char)text[i] : '?';
    out[n] = 0;
}

/* the descriptors read, the collections made and turned on, the first read sent */
static NTSTATUS hid_start(struct hid_dev *h)
{
    uint8_t hd[16] = {0}, attrs[32] = {0};
    uint32_t got = 0;
    NTSTATUS st = hid_mini_ioctl(h, HIDM_DEVICE_DESCRIPTOR, hd, 9, 0, &got);
    if (st < 0)
        return st;
    uint16_t rlen = (uint16_t)(hd[7] | hd[8] << 8);
    attrs[0] = 32;
    st = hid_mini_ioctl(h, HIDM_ATTRIBUTES, attrs, 32, 0, NULL);
    if (st < 0)
        return st;
    memcpy(&h->vid, attrs + 4, 2);
    memcpy(&h->pid, attrs + 6, 2);
    memcpy(&h->ver, attrs + 8, 2);
    kfree(h->rdesc);
    kfree(h->desc);
    h->rdesc = rlen ? kzalloc(rlen) : NULL;
    h->desc = kzalloc(sizeof(*h->desc));
    if (!h->rdesc || !h->desc)
        return STATUS_INSUFFICIENT_RESOURCES;
    got = 0;
    st = hid_mini_ioctl(h, HIDM_REPORT_DESCRIPTOR, h->rdesc, rlen, 0, &got);
    if (st < 0)
        return st;
    h->rdesc_len = (uint16_t)(got && got < rlen ? got : rlen);
    if (!hidp_parse(h->rdesc, h->rdesc_len, -1, h->desc)) {
        klog("ntk: hid: a report descriptor of %u bytes that does not parse", h->rdesc_len);
        return (NTSTATUS)0xc0110001u; /* HIDP_STATUS_INVALID_PREPARSED_DATA */
    }
    char product[64];
    hid_product(h, product, sizeof(product));
    struct pnp_dev *p = pnp_of(h->pdo);
    h->read_len = 1;
    h->stopping = false;
    for (int k = 0; k < h->desc->ncols; k++) {
        struct hid_col *c = &h->cols[k];
        memset(c, 0, sizeof(*c));
        c->owner = h;
        c->node = -1;
        c->in_len = h->desc->cols[k].len[HIDP_INPUT];
        c->out_len = h->desc->cols[k].len[HIDP_OUTPUT];
        c->feat_len = h->desc->cols[k].len[HIDP_FEATURE];
        h->read_len = MAX(h->read_len, c->in_len);
        h->ncols = k + 1;
        if (c->in_len) {
            c->ring_max = 32;
            c->ring = kzalloc((size_t)c->ring_max * c->in_len);
        }
        struct ntk_hid_node n = {h->vid, h->pid, h->ver, h->desc->cols[k].page, h->desc->cols[k].usage,
                                 (int16_t)(h->desc->ncols > 1 ? k : -1), p ? p->index : -1, ""};
        str_copy(n.product, product, sizeof(n.product));
        c->node = w32_dev_hid_add(&n);
        char name[48], inst[128], link[224];
        if (c->node < 0 || !w32_dev_instance(c->node, inst, sizeof(inst)))
            continue;
        ksnprintf(name, sizeof(name), "\\Device\\_HID%08X", (unsigned)c->node + 1u);
        struct ustr *uname = widen(name);
        st = uname ? IoCreateDevice(h->mini->drv, 0, uname, 0x0b, 0, 0, &c->dev) : STATUS_INSUFFICIENT_RESOURCES;
        kfree(uname);
        if (st < 0) {
            c->dev = NULL;
            continue;
        }
        c->dev->flags = 0x4; /* DO_BUFFERED_IO; initialized */
        for (char *ch = inst; *ch; ch++)
            *ch = *ch == '\\' ? '#' : *ch;
        ksnprintf(link, sizeof(link), "\\??\\%s#{4d1e55b2-f16f-11cf-88cb-001111000030}", inst);
        c->link = widen(link);
        struct ustr *target = widen(name);
        if (c->link && target && IoCreateSymbolicLink(c->link, target) >= 0)
            w32_dev_interface(c->node, guid_hid, true);
        kfree(target);
        klog("ntk: hid: collection %d of %04x:%04x, usage %x:%x, %u-byte input reports, as %s", k, h->vid,
             h->pid, h->desc->cols[k].page, h->desc->cols[k].usage, c->in_len, name);
    }
    kfree(h->read_buf);
    h->read_buf = kzalloc(h->read_len);
    if (!h->read)
        h->read = IoAllocateIrp(h->fdo->stack_size, 0);
    if (!h->read_buf || !h->read)
        return STATUS_INSUFFICIENT_RESOURCES;
    h->read_failed = false;
    hid_read_issue(h);
    return STATUS_SUCCESS;
}

static NTSTATUS hid_fdo_pnp(struct hid_dev *h, struct irp *irp)
{
    uint8_t minor = irp->current_stack->minor;
    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = hid_pass_sync(h, irp);
        if (st == STATUS_TIMEOUT)
            return st;
        if (st >= 0) {
            st = hid_start(h);
            if (st < 0)
                klog("ntk: hid: the device did not start: %x", (uint32_t)st);
        }
        irp->status = st;
        IofCompleteRequest(irp, 0);
        return st;
    }
    if (minor == IRP_MN_REMOVE_DEVICE || minor == 0x17 /* surprise removal */ || minor == 0x04 /* stop */)
        hid_cols_remove(h);
    if (minor != IRP_MN_REMOVE_DEVICE)
        return hid_pass(h, irp);
    NTSTATUS st = hid_pass(h, irp);
    IoDetachDevice(h->next);
    for (int i = 0; i < HID_DEVS; i++)
        if (hid_devs[i] == h)
            hid_devs[i] = NULL;
    IoDeleteDevice(h->fdo);
    kfree(h->read);
    kfree(h->read_buf);
    kfree(h->rdesc);
    kfree(h->desc);
    kfree(h);
    return st;
}

/* every request to a minidriver's devices: its collections are the class driver's, its device goes to it */
static MS NTSTATUS hid_dispatch(struct dev_obj *d, struct irp *irp)
{
    struct hid_col *c = hid_col_of(d);
    if (c)
        return hid_col_dispatch(c, irp);
    struct hid_dev *h = hid_fdo_of(d);
    if (!h) { /* a control device of the minidriver's own: its routine */
        struct hid_mini *m = hid_mini_of(d->driver);
        typedef NTSTATUS(MS * dispatch_fn)(struct dev_obj *, struct irp *);
        if (m && m->major[irp->current_stack->major])
            return ((dispatch_fn)m->major[irp->current_stack->major])(d, irp);
        irp->status = STATUS_INVALID_DEVICE_REQUEST;
        IofCompleteRequest(irp, 0);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    switch (irp->current_stack->major) {
    case IRP_MJ_PNP:
        return hid_fdo_pnp(h, irp);
    case IRP_MJ_CREATE: /* the device itself is not opened, its collections are */
    case IRP_MJ_READ:
    case IRP_MJ_WRITE:
    case IRP_MJ_DEVICE_CONTROL:
        irp->status = STATUS_INVALID_DEVICE_REQUEST;
        IofCompleteRequest(irp, 0);
        return STATUS_INVALID_DEVICE_REQUEST;
    default: /* power, system control, the rest: the minidriver's */
        return hid_pass(h, irp);
    }
}

static MS NTSTATUS hid_add_device(struct drv_obj *drv, struct dev_obj *pdo)
{
    struct hid_mini *m = hid_mini_of(drv);
    int slot = -1;
    for (int i = 0; i < HID_DEVS && slot < 0; i++)
        if (!hid_devs[i])
            slot = i;
    if (!m || slot < 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct hid_dev *h = kzalloc(sizeof(*h));
    if (!h)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct dev_obj *fdo = NULL;
    NTSTATUS st = IoCreateDevice(drv, 24 + m->ext_size, NULL, 0x22, 0x100, 0, &fdo);
    if (st < 0) {
        kfree(h);
        return st;
    }
    struct dev_obj *next = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!next) {
        IoDeleteDevice(fdo);
        kfree(h);
        return (NTSTATUS)0xc000000eu;
    }
    fdo->stack_size++; /* the minidriver is called a location further down */
    uint8_t *ext = fdo->extension; /* HID_DEVICE_EXTENSION */
    void *mini_ext = ext + 24;
    memcpy(ext, &pdo, 8);
    memcpy(ext + 8, &next, 8);
    memcpy(ext + 16, &mini_ext, 8);
    *h = (struct hid_dev){.fdo = fdo, .pdo = pdo, .next = next, .mini = m};
    hid_devs[slot] = h;
    typedef NTSTATUS(MS * add_fn)(struct drv_obj *, struct dev_obj *);
    st = ((add_fn)m->add)(drv, fdo);
    if (st < 0) {
        hid_devs[slot] = NULL;
        IoDetachDevice(next);
        IoDeleteDevice(fdo);
        kfree(h);
        return st;
    }
    fdo->flags &= ~0x80u;
    return STATUS_SUCCESS;
}

/* HID_MINIDRIVER_REGISTRATION: Revision, DriverObject, RegistryPath, DeviceExtensionSize, DevicesArePolled */
static MS NTSTATUS HidRegisterMinidriver(const uint8_t *reg)
{
    uint32_t revision, ext_size;
    struct drv_obj *drv;
    memcpy(&revision, reg, 4);
    memcpy(&drv, reg + 8, 8);
    memcpy(&ext_size, reg + 24, 4);
    if (revision != 1 || !drv)
        return (NTSTATUS)0xc0000059u; /* STATUS_REVISION_MISMATCH */
    struct hid_mini *m = hid_mini_of(drv);
    for (int i = 0; i < HID_MINIS && !m; i++)
        if (!hid_minis[i].drv)
            m = &hid_minis[i];
    if (!m)
        return STATUS_INSUFFICIENT_RESOURCES;
    m->drv = drv;
    m->ext_size = ext_size;
    m->polled = reg[28] != 0;
    memcpy(&m->add, (uint8_t *)drv->extension + 8, 8);
    for (int i = 0; i < IRP_MJ_COUNT; i++) {
        m->major[i] = drv->major[i];
        drv->major[i] = (void *)hid_dispatch;
    }
    void *add = (void *)hid_add_device;
    memcpy((uint8_t *)drv->extension + 8, &add, 8);
    klog("ntk: hid: a minidriver registered, %u bytes of extension%s", ext_size, m->polled ? ", polled" : "");
    return STATUS_SUCCESS;
}

static MS NTSTATUS HidNotifyPresence(struct dev_obj *d, uint8_t present)
{
    (void)d, (void)present;
    return STATUS_SUCCESS;
}

/* a driver unloaded: no longer a minidriver */
static void hidk_drop(struct drv_obj *drv)
{
    struct hid_mini *m = hid_mini_of(drv);
    if (m)
        memset(m, 0, sizeof(*m));
}

#define HIDK_EXPORTS E(HidRegisterMinidriver), E(HidNotifyPresence)
