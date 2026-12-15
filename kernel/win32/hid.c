/* hid.dll: what programs use to talk to HID devices (game controllers, joysticks, vendor keyboards and mice,
   light and fan controllers, the configuration tools of all of them). A program finds a collection through
   GUID_DEVINTERFACE_HID with SetupDi, opens it with CreateFile and reads its input reports with ReadFile; the
   HidD_ functions here ask the class driver (kernel/ntk/hidk.inc) for its attributes, strings and feature reports,
   and the HidP_ functions read and build reports. Their preparsed data is the collection's report descriptor read
   by synth/hidparse.h, in the program's memory. */

#include <synth/hidparse.h>
#include <synth/ntk.h>
#include <synth/string.h>

#include "win32.h"
#include "win64.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 32-bit kernel keeps the stubs in devices.c */

#define ERROR_INVALID_DATA 13u
#define HIDP_STATUS_SUCCESS 0x00110000u
#define HIDP_STATUS_NULL 0x80110001u
#define HIDP_STATUS_INVALID_PREPARSED_DATA 0xc0110001u
#define HIDP_STATUS_INVALID_REPORT_TYPE 0xc0110002u
#define HIDP_STATUS_INVALID_REPORT_LENGTH 0xc0110003u
#define HIDP_STATUS_USAGE_NOT_FOUND 0xc0110004u
#define HIDP_STATUS_VALUE_OUT_OF_RANGE 0xc0110005u
#define HIDP_STATUS_BAD_LOG_PHY_VALUES 0xc0110006u
#define HIDP_STATUS_BUFFER_TOO_SMALL 0xc0110007u
#define HIDP_STATUS_INCOMPATIBLE_REPORT_ID 0xc011000au
#define HIDP_STATUS_NOT_VALUE_ARRAY 0xc011000bu
#define HIDP_STATUS_IS_VALUE_ARRAY 0xc011000cu
#define HIDP_STATUS_DATA_INDEX_NOT_FOUND 0xc011000du
#define HIDP_STATUS_REPORT_DOES_NOT_EXIST 0xc0110010u

#define HID_IOCTL(id, method) (0xb0000u | (uint32_t)(id) << 2 | (method))
enum {
    IOCTL_GET_FEATURE = HID_IOCTL(100, 2),
    IOCTL_SET_FEATURE = HID_IOCTL(100, 1),
    IOCTL_SET_OUTPUT_REPORT = HID_IOCTL(101, 1),
    IOCTL_PHYSICAL_DESCRIPTOR = HID_IOCTL(102, 2),
    IOCTL_GET_INPUT_REPORT = HID_IOCTL(104, 2),
    IOCTL_MANUFACTURER = HID_IOCTL(110, 2),
    IOCTL_PRODUCT = HID_IOCTL(111, 2),
    IOCTL_SERIAL = HID_IOCTL(112, 2),
    IOCTL_INDEXED_STRING = HID_IOCTL(120, 2),
    IOCTL_COLLECTION_DESCRIPTOR = HID_IOCTL(100, 3),
    IOCTL_FLUSH_QUEUE = HID_IOCTL(101, 3),
    IOCTL_GET_BUFFERS = HID_IOCTL(104, 0),
    IOCTL_SET_BUFFERS = HID_IOCTL(105, 0),
    IOCTL_COLLECTION_INFORMATION = HID_IOCTL(106, 0),
};

/* ---- HidD: the device */

static bool hid_ioctl(HANDLE h, uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len,
                      uint32_t *got)
{
    struct w32_object *o = w32_handle_get(h);
    if (got)
        *got = 0;
    if (!o || o->type != WH_KDEV) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return false;
    }
    ntk_caller(w32_current_pid(), w32_thread_id(), !w32->win64);
    uint32_t n = 0;
    int st = ntk_ioctl((int)o->value, code, (uint64_t)(uintptr_t)in, in_len, (uint64_t)(uintptr_t)out, out_len,
                       &n);
    if (got)
        *got = n;
    if (st < 0) {
        w32_set_error(w32_kdev_error(st));
        return false;
    }
    return true;
}

static uint8_t WINAPI HidD_GetAttributes(HANDLE h, uint8_t *attrs)
{
    uint8_t info[12] = {0};
    if (!attrs || !hid_ioctl(h, IOCTL_COLLECTION_INFORMATION, NULL, 0, info, sizeof(info), NULL))
        return 0;
    uint32_t size = 12;
    memcpy(attrs, &size, 4);
    memcpy(attrs + 4, info + 6, 6); /* vendor, product, version */
    return 1;
}

struct preparsed {
    char magic[8];
    struct hidp_desc d;
};

static struct preparsed *preparsed_of(const void *p)
{
    const struct preparsed *pd = p;
    return pd && !memcmp(pd->magic, "HidP KDR", 8) ? (struct preparsed *)pd : NULL;
}

static uint8_t WINAPI HidD_GetPreparsedData(HANDLE h, void **out)
{
    uint8_t info[12] = {0};
    uint32_t size, got = 0;
    if (!out || !hid_ioctl(h, IOCTL_COLLECTION_INFORMATION, NULL, 0, info, sizeof(info), NULL))
        return 0;
    memcpy(&size, info, 4);
    if (size < 8 || size > 0x10000) {
        w32_set_error(ERROR_INVALID_DATA);
        return 0;
    }
    uint8_t *raw = w32_alloc(size);
    struct preparsed *pd = w32_zalloc(sizeof(*pd));
    bool ok = raw && pd && hid_ioctl(h, IOCTL_COLLECTION_DESCRIPTOR, NULL, 0, raw, size, &got);
    if (ok && (got < 8 || memcmp(raw, "HIDS", 4))) {
        w32_set_error(ERROR_INVALID_DATA);
        ok = false;
    }
    uint16_t len = 0;
    if (ok) {
        memcpy(&len, raw + 4, 2);
        ok = 8u + len <= got && hidp_parse(raw + 8, len, raw[6], &pd->d);
        if (!ok)
            w32_set_error(ERROR_INVALID_DATA);
    }
    w32_free(raw);
    if (!ok) {
        w32_free(pd);
        return 0;
    }
    memcpy(pd->magic, "HidP KDR", 8);
    *out = pd;
    return 1;
}

static uint8_t WINAPI HidD_FreePreparsedData(void *p)
{
    struct preparsed *pd = preparsed_of(p);
    if (!pd)
        return 0;
    memset(pd->magic, 0, sizeof(pd->magic));
    w32_free(pd);
    return 1;
}

static uint8_t WINAPI HidD_GetProductString(HANDLE h, void *buf, uint32_t len)
{
    return hid_ioctl(h, IOCTL_PRODUCT, NULL, 0, buf, len, NULL);
}

static uint8_t WINAPI HidD_GetManufacturerString(HANDLE h, void *buf, uint32_t len)
{
    return hid_ioctl(h, IOCTL_MANUFACTURER, NULL, 0, buf, len, NULL);
}

static uint8_t WINAPI HidD_GetSerialNumberString(HANDLE h, void *buf, uint32_t len)
{
    return hid_ioctl(h, IOCTL_SERIAL, NULL, 0, buf, len, NULL);
}

static uint8_t WINAPI HidD_GetIndexedString(HANDLE h, uint32_t index, void *buf, uint32_t len)
{
    return hid_ioctl(h, IOCTL_INDEXED_STRING, &index, 4, buf, len, NULL);
}

/* the report's ID byte goes in as well, for the class driver to ask for that report */
static uint8_t WINAPI HidD_GetFeature(HANDLE h, void *buf, uint32_t len)
{
    return buf && len && hid_ioctl(h, IOCTL_GET_FEATURE, buf, 1, buf, len, NULL);
}

static uint8_t WINAPI HidD_SetFeature(HANDLE h, void *buf, uint32_t len)
{
    return buf && len && hid_ioctl(h, IOCTL_SET_FEATURE, buf, len, NULL, 0, NULL);
}

static uint8_t WINAPI HidD_GetInputReport(HANDLE h, void *buf, uint32_t len)
{
    return buf && len && hid_ioctl(h, IOCTL_GET_INPUT_REPORT, buf, 1, buf, len, NULL);
}

static uint8_t WINAPI HidD_SetOutputReport(HANDLE h, void *buf, uint32_t len)
{
    return buf && len && hid_ioctl(h, IOCTL_SET_OUTPUT_REPORT, buf, len, NULL, 0, NULL);
}

static uint8_t WINAPI HidD_GetNumInputBuffers(HANDLE h, uint32_t *n)
{
    return n && hid_ioctl(h, IOCTL_GET_BUFFERS, NULL, 0, n, 4, NULL);
}

static uint8_t WINAPI HidD_SetNumInputBuffers(HANDLE h, uint32_t n)
{
    return hid_ioctl(h, IOCTL_SET_BUFFERS, &n, 4, NULL, 0, NULL);
}

static uint8_t WINAPI HidD_FlushQueue(HANDLE h)
{
    return hid_ioctl(h, IOCTL_FLUSH_QUEUE, NULL, 0, NULL, 0, NULL);
}

static uint8_t WINAPI HidD_GetPhysicalDescriptor(HANDLE h, void *buf, uint32_t len)
{
    return hid_ioctl(h, IOCTL_PHYSICAL_DESCRIPTOR, NULL, 0, buf, len, NULL);
}

static void WINAPI HidD_GetHidGuid(uint8_t *guid)
{
    static const uint8_t hid[16] = {0xb2, 0x55, 0x1e, 0x4d, 0x6f, 0xf1, 0xcf, 0x11,
                                    0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
    memcpy(guid, hid, 16);
}

/* ---- HidP: reports */

static uint16_t report_len(const struct hidp_desc *d, int kind)
{
    return d->cols[d->col < 0 ? 0 : d->col].len[kind];
}

/* the checks every report routine makes: the preparsed data, the report type and the report's length */
static uint32_t check(const void *ppd, uint32_t kind, const void *report, uint32_t len, struct hidp_desc **d)
{
    struct preparsed *pd = preparsed_of(ppd);
    if (!pd)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    if (kind > HIDP_FEATURE)
        return HIDP_STATUS_INVALID_REPORT_TYPE;
    *d = &pd->d;
    if (report && (!len || len < report_len(&pd->d, (int)kind)))
        return HIDP_STATUS_INVALID_REPORT_LENGTH;
    return HIDP_STATUS_SUCCESS;
}

static bool link_matches(const struct hidp_field *f, uint32_t link)
{
    link &= 0xffff;
    return !link || (link == 0xffff ? f->link == 0 : f->link == link);
}

/* the field of a report that has a usage: the report's own one, else why there is none */
static struct hidp_field *find(struct hidp_desc *d, uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                               bool button, const uint8_t *report, uint32_t *status)
{
    bool elsewhere = false;
    for (int i = 0; i < d->nfields; i++) {
        struct hidp_field *f = &d->f[i];
        if (f->kind != kind || f->is_button != button || f->page != (page & 0xffff) || !link_matches(f, link))
            continue;
        if ((usage & 0xffff) < f->umin || (usage & 0xffff) > f->umax)
            continue;
        if (report && d->ids && f->report_id != report[0]) {
            elsewhere = true;
            continue;
        }
        return f;
    }
    *status = elsewhere ? HIDP_STATUS_INCOMPATIBLE_REPORT_ID : HIDP_STATUS_USAGE_NOT_FOUND;
    return NULL;
}

static bool in_report(const struct hidp_desc *d, const struct hidp_field *f, const uint8_t *report)
{
    return !d->ids || f->report_id == report[0];
}

/* the report's ID byte set by a routine that writes one, when the program left it 0 */
static uint32_t claim(const struct hidp_desc *d, const struct hidp_field *f, uint8_t *report)
{
    if (!d->ids)
        return HIDP_STATUS_SUCCESS;
    if (!report[0])
        report[0] = f->report_id;
    return report[0] == f->report_id ? HIDP_STATUS_SUCCESS : HIDP_STATUS_INCOMPATIBLE_REPORT_ID;
}

/* the usage an array element names, or 0 */
static uint16_t array_usage(const struct hidp_field *f, uint32_t v)
{
    int32_t idx = (int32_t)v - f->lmin;
    if (f->lmin > f->lmax || (int32_t)v < f->lmin || (int32_t)v > f->lmax)
        return 0;
    if (idx < f->abase || idx > f->abase + (f->umax - f->umin))
        return 0;
    return (uint16_t)(f->umin + idx - f->abase);
}

struct usage_page {
    uint16_t usage, page;
};

/* the buttons that are on: each with its page, in the order of the report */
static int buttons_on(const struct hidp_desc *d, uint32_t kind, uint32_t link, const uint8_t *report,
                      uint32_t len, int32_t page, struct usage_page *out, int max)
{
    int n = 0;
    for (int i = 0; i < d->nfields; i++) {
        const struct hidp_field *f = &d->f[i];
        if (f->kind != kind || !f->is_button || !link_matches(f, link) || !in_report(d, f, report))
            continue;
        if (page >= 0 && f->page != page)
            continue;
        for (int e = 0; e < f->count; e++) {
            uint32_t v = hidp_get(report, len, f->bit_pos + (unsigned)e * f->bit_size, f->bit_size);
            uint16_t usage = f->is_array ? array_usage(f, v) : v ? (uint16_t)(f->umin + (f->is_range ? e : 0)) : 0;
            if (!usage)
                continue;
            if (n < max)
                out[n] = (struct usage_page){usage, f->page};
            n++;
        }
    }
    return n;
}

static uint32_t WINAPI HidP_GetUsages(uint32_t kind, uint32_t page, uint32_t link, uint16_t *list, uint32_t *n,
                                      const void *ppd, const uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    if (!n || !report)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    struct usage_page found[64];
    int got = buttons_on(d, kind, link, report, len, (int32_t)(page & 0xffff), found, 64);
    bool any = false;
    for (int i = 0; i < d->nfields && !any; i++)
        any = d->f[i].kind == kind && d->f[i].is_button && d->f[i].page == (page & 0xffff) &&
              in_report(d, &d->f[i], report);
    if (!any)
        return HIDP_STATUS_USAGE_NOT_FOUND;
    uint32_t cap = *n;
    *n = (uint32_t)got;
    if ((uint32_t)got > cap)
        return HIDP_STATUS_BUFFER_TOO_SMALL;
    for (int i = 0; i < got && i < 64; i++)
        list[i] = found[i].usage;
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_GetUsagesEx(uint32_t kind, uint32_t link, struct usage_page *list, uint32_t *n,
                                        const void *ppd, const uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    if (!n || !report)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    struct usage_page found[64];
    int got = buttons_on(d, kind, link, report, len, -1, found, 64);
    uint32_t cap = *n;
    *n = (uint32_t)got;
    if ((uint32_t)got > cap)
        return HIDP_STATUS_BUFFER_TOO_SMALL;
    for (int i = 0; i < got && i < 64; i++)
        list[i] = found[i];
    return HIDP_STATUS_SUCCESS;
}

static uint32_t set_usages(uint32_t kind, uint32_t page, uint32_t link, const uint16_t *list, uint32_t *n,
                           const void *ppd, uint8_t *report, uint32_t len, bool on)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    if (!n || !report)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    for (uint32_t i = 0; i < *n; i++) {
        if (!list[i])
            continue;
        struct hidp_field *f = find(d, kind, page, link, list[i], true, NULL, &st);
        if (f)
            st = claim(d, f, report);
        if (st != HIDP_STATUS_SUCCESS) {
            *n = i;
            return st;
        }
        if (!f->is_array) {
            hidp_put(report, len, f->bit_pos + (unsigned)(list[i] - f->umin) * f->bit_size, f->bit_size, on);
            continue;
        }
        uint32_t want = (uint32_t)(f->lmin + f->abase + (list[i] - f->umin));
        int slot = -1;
        for (int e = 0; e < f->count; e++) {
            uint32_t v = hidp_get(report, len, f->bit_pos + (unsigned)e * f->bit_size, f->bit_size);
            if (on && v == want) {
                slot = -2; /* on already */
                break;
            }
            if ((on && slot == -1 && !array_usage(f, v)) || (!on && v == want))
                slot = e;
        }
        if (slot == -1) {
            *n = i;
            return on ? HIDP_STATUS_BUFFER_TOO_SMALL : HIDP_STATUS_USAGE_NOT_FOUND;
        }
        if (slot >= 0)
            hidp_put(report, len, f->bit_pos + (unsigned)slot * f->bit_size, f->bit_size, on ? want : 0);
    }
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_SetUsages(uint32_t kind, uint32_t page, uint32_t link, const uint16_t *list,
                                      uint32_t *n, const void *ppd, uint8_t *report, uint32_t len)
{
    return set_usages(kind, page, link, list, n, ppd, report, len, true);
}

static uint32_t WINAPI HidP_UnsetUsages(uint32_t kind, uint32_t page, uint32_t link, const uint16_t *list,
                                        uint32_t *n, const void *ppd, uint8_t *report, uint32_t len)
{
    return set_usages(kind, page, link, list, n, ppd, report, len, false);
}

/* a value's element: the usage's own in a range, else the first */
static unsigned value_pos(const struct hidp_field *f, uint32_t usage)
{
    return f->bit_pos + (f->is_range ? (unsigned)((usage & 0xffff) - f->umin) * f->bit_size : 0u);
}

static uint32_t WINAPI HidP_GetUsageValue(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                          uint32_t *value, const void *ppd, const uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    struct hidp_field *f = report && value ? find(d, kind, page, link, usage, false, report, &st) : NULL;
    if (!f)
        return st == HIDP_STATUS_SUCCESS ? HIDP_STATUS_INVALID_PREPARSED_DATA : st;
    *value = hidp_get(report, len, value_pos(f, usage), f->bit_size);
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_SetUsageValue(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                          uint32_t value, const void *ppd, uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    struct hidp_field *f = report ? find(d, kind, page, link, usage, false, NULL, &st) : NULL;
    if (!f)
        return st == HIDP_STATUS_SUCCESS ? HIDP_STATUS_INVALID_PREPARSED_DATA : st;
    if ((st = claim(d, f, report)) != HIDP_STATUS_SUCCESS)
        return st;
    hidp_put(report, len, value_pos(f, usage), f->bit_size, value);
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_GetScaledUsageValue(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                                int32_t *value, const void *ppd, const uint8_t *report,
                                                uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    struct hidp_field *f = report && value ? find(d, kind, page, link, usage, false, report, &st) : NULL;
    if (!f)
        return st == HIDP_STATUS_SUCCESS ? HIDP_STATUS_INVALID_PREPARSED_DATA : st;
    int32_t pmin = f->pmin, pmax = f->pmax;
    if (!pmin && !pmax)
        pmin = f->lmin, pmax = f->lmax;
    if (f->lmin >= f->lmax || pmin >= pmax)
        return HIDP_STATUS_BAD_LOG_PHY_VALUES;
    uint32_t raw = hidp_get(report, len, value_pos(f, usage), f->bit_size);
    int32_t v = f->lmin < 0 ? hidp_signed(raw, f->bit_size) : (int32_t)raw;
    if (v < f->lmin || v > f->lmax) {
        *value = 0;
        return f->flags & 0x40 ? HIDP_STATUS_NULL : HIDP_STATUS_VALUE_OUT_OF_RANGE;
    }
    *value = (int32_t)(pmin + (int64_t)(v - f->lmin) * (pmax - pmin) / (f->lmax - f->lmin));
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_SetScaledUsageValue(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                                int32_t value, const void *ppd, uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    struct hidp_field *f = report ? find(d, kind, page, link, usage, false, NULL, &st) : NULL;
    if (!f)
        return st == HIDP_STATUS_SUCCESS ? HIDP_STATUS_INVALID_PREPARSED_DATA : st;
    int32_t pmin = f->pmin, pmax = f->pmax;
    if (!pmin && !pmax)
        pmin = f->lmin, pmax = f->lmax;
    if (f->lmin >= f->lmax || pmin >= pmax)
        return HIDP_STATUS_BAD_LOG_PHY_VALUES;
    if (value < pmin || value > pmax)
        return HIDP_STATUS_VALUE_OUT_OF_RANGE;
    if ((st = claim(d, f, report)) != HIDP_STATUS_SUCCESS)
        return st;
    int32_t v = (int32_t)(f->lmin + (int64_t)(value - pmin) * (f->lmax - f->lmin) / (pmax - pmin));
    hidp_put(report, len, value_pos(f, usage), f->bit_size, (uint32_t)v);
    return HIDP_STATUS_SUCCESS;
}

static uint32_t value_array(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage, uint8_t *buf,
                            uint32_t buf_len, const void *ppd, uint8_t *report, uint32_t len, bool set)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    struct hidp_field *f = report && buf ? find(d, kind, page, link, usage, false, set ? NULL : report, &st) : NULL;
    if (!f)
        return st == HIDP_STATUS_SUCCESS ? HIDP_STATUS_INVALID_PREPARSED_DATA : st;
    if (f->is_range || f->count < 2)
        return HIDP_STATUS_NOT_VALUE_ARRAY;
    unsigned bits = (unsigned)f->count * f->bit_size;
    if ((buf_len & 0xffff) * 8u < bits)
        return HIDP_STATUS_BUFFER_TOO_SMALL;
    if (set && (st = claim(d, f, report)) != HIDP_STATUS_SUCCESS)
        return st;
    for (unsigned b = 0; b < bits; b++) {
        if (set)
            hidp_put(report, len, f->bit_pos + b, 1, buf[b / 8] >> (b % 8) & 1);
        else if (hidp_get(report, len, f->bit_pos + b, 1))
            buf[b / 8] |= (uint8_t)(1u << (b % 8));
        else
            buf[b / 8] &= (uint8_t)~(1u << (b % 8));
    }
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_GetUsageValueArray(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                               uint8_t *buf, uint32_t buf_len, const void *ppd,
                                               uint8_t *report, uint32_t len)
{
    return value_array(kind, page, link, usage, buf, buf_len, ppd, report, len, false);
}

static uint32_t WINAPI HidP_SetUsageValueArray(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                               uint8_t *buf, uint32_t buf_len, const void *ppd,
                                               uint8_t *report, uint32_t len)
{
    return value_array(kind, page, link, usage, buf, buf_len, ppd, report, len, true);
}

static uint32_t WINAPI HidP_InitializeReportForID(uint32_t kind, uint32_t id, const void *ppd, uint8_t *report,
                                                  uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    bool exists = false;
    for (int i = 0; i < d->nreports; i++)
        exists |= d->reports[i].kind == kind && d->reports[i].id == (id & 0xff);
    if (!exists || !report)
        return HIDP_STATUS_REPORT_DOES_NOT_EXIST;
    memset(report, 0, len);
    report[0] = (uint8_t)id;
    for (int i = 0; i < d->nfields; i++) { /* values with a null state start at it */
        const struct hidp_field *f = &d->f[i];
        if (f->kind != kind || f->is_button || !(f->flags & 0x40) || !in_report(d, f, report))
            continue;
        uint32_t null = f->lmin > 0 ? 0u : (uint32_t)f->lmax + 1u;
        for (int e = 0; e < f->count; e++)
            hidp_put(report, len, f->bit_pos + (unsigned)e * f->bit_size, f->bit_size, null);
    }
    return HIDP_STATUS_SUCCESS;
}

struct hidp_data { /* HIDP_DATA */
    uint16_t index, reserved;
    uint32_t value;
};

static uint32_t WINAPI HidP_GetData(uint32_t kind, struct hidp_data *list, uint32_t *n, const void *ppd,
                                    const uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    if (!n || !report)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    uint32_t cap = *n, got = 0;
    for (int i = 0; i < d->nfields; i++) {
        const struct hidp_field *f = &d->f[i];
        if (f->kind != kind || !in_report(d, f, report))
            continue;
        if (!f->is_button && !f->is_range && f->count > 1)
            continue; /* a value array is read with HidP_GetUsageValueArray */
        for (int e = 0; e < f->count; e++) {
            uint32_t v = hidp_get(report, len, f->bit_pos + (unsigned)e * f->bit_size, f->bit_size);
            uint16_t index;
            if (f->is_array) {
                uint16_t usage = array_usage(f, v);
                if (!usage)
                    continue;
                index = (uint16_t)(f->index + usage - f->umin);
                v = 1;
            } else {
                if (f->is_button && !v)
                    continue;
                index = (uint16_t)(f->index + (f->is_range ? e : 0));
            }
            if (got < cap && list)
                list[got] = (struct hidp_data){index, 0, v};
            got++;
        }
    }
    *n = got;
    return got > cap ? HIDP_STATUS_BUFFER_TOO_SMALL : HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_SetData(uint32_t kind, struct hidp_data *list, uint32_t *n, const void *ppd,
                                    uint8_t *report, uint32_t len)
{
    struct hidp_desc *d;
    uint32_t st = check(ppd, kind, report, len, &d);
    if (st != HIDP_STATUS_SUCCESS)
        return st;
    if (!n || !report || !list)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    for (uint32_t i = 0; i < *n; i++) {
        struct hidp_field *f = NULL;
        for (int k = 0; k < d->nfields && !f; k++) {
            struct hidp_field *c = &d->f[k];
            unsigned span = c->is_range || c->is_array ? (unsigned)(c->umax - c->umin) : 0u;
            if (c->kind == kind && list[i].index >= c->index && list[i].index <= c->index + span)
                f = c;
        }
        st = f ? claim(d, f, report) : HIDP_STATUS_DATA_INDEX_NOT_FOUND;
        if (st != HIDP_STATUS_SUCCESS) {
            *n = i;
            return st;
        }
        uint16_t usage = (uint16_t)(f->umin + list[i].index - f->index);
        uint32_t one = 1;
        if (f->is_button)
            st = set_usages(kind, f->page, 0, &usage, &one, ppd, report, len, list[i].value != 0);
        else
            hidp_put(report, len, value_pos(f, usage), f->bit_size, list[i].value);
        if (st != HIDP_STATUS_SUCCESS) {
            *n = i;
            return st;
        }
    }
    return HIDP_STATUS_SUCCESS;
}

static uint32_t WINAPI HidP_MaxUsageListLength(uint32_t kind, uint32_t page, const void *ppd)
{
    struct preparsed *pd = preparsed_of(ppd);
    if (!pd || kind > HIDP_FEATURE)
        return 0;
    uint32_t n = 0;
    for (int i = 0; i < pd->d.nfields; i++) {
        const struct hidp_field *f = &pd->d.f[i];
        if (f->kind != kind || !f->is_button || ((page & 0xffff) && f->page != (page & 0xffff)))
            continue;
        if (f->is_array && f->abase) /* an array's elements are counted once, with its first usage entry */
            continue;
        n += f->count;
    }
    return n;
}

static uint32_t WINAPI HidP_MaxDataListLength(uint32_t kind, const void *ppd)
{
    struct preparsed *pd = preparsed_of(ppd);
    return pd && kind <= HIDP_FEATURE ? pd->d.indices[kind] : 0;
}

static uint32_t WINAPI HidP_UsageListDifference(const uint16_t *prev, const uint16_t *cur, uint16_t *brk,
                                                uint16_t *make, uint32_t len)
{
    uint32_t nb = 0, nm = 0;
    for (uint32_t i = 0; i < len && prev[i]; i++) {
        bool still = false;
        for (uint32_t k = 0; k < len && cur[k] && !still; k++)
            still = cur[k] == prev[i];
        if (!still)
            brk[nb++] = prev[i];
    }
    for (uint32_t i = 0; i < len && cur[i]; i++) {
        bool was = false;
        for (uint32_t k = 0; k < len && prev[k] && !was; k++)
            was = prev[k] == cur[i];
        if (!was)
            make[nm++] = cur[i];
    }
    for (; nb < len; nb++)
        brk[nb] = 0;
    for (; nm < len; nm++)
        make[nm] = 0;
    return HIDP_STATUS_SUCCESS;
}

/* ---- HidP: capabilities */

static void put16(uint8_t *p, unsigned at, uint32_t v)
{
    p[at] = (uint8_t)v, p[at + 1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, unsigned at, uint32_t v)
{
    memcpy(p + at, &v, 4);
}

static int count_caps(const struct hidp_desc *d, uint32_t kind, bool button)
{
    int n = 0;
    for (int i = 0; i < d->nfields; i++)
        n += d->f[i].kind == kind && d->f[i].is_button == button;
    return n;
}

static uint32_t WINAPI HidP_GetCaps(const void *ppd, uint8_t *caps)
{
    struct preparsed *pd = preparsed_of(ppd);
    if (!pd)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    const struct hidp_desc *d = &pd->d;
    int col = d->col < 0 ? 0 : d->col;
    memset(caps, 0, 64);
    put16(caps, 0, d->cols[col].usage);
    put16(caps, 2, d->cols[col].page);
    for (int k = 0; k < 3; k++) {
        put16(caps, 4 + 2u * k, d->cols[col].len[k]);
        put16(caps, 46 + 6u * k, (uint32_t)count_caps(d, (uint32_t)k, true));
        put16(caps, 48 + 6u * k, (uint32_t)count_caps(d, (uint32_t)k, false));
        put16(caps, 50 + 6u * k, d->indices[k]);
    }
    put16(caps, 44, (uint32_t)d->nnodes);
    return HIDP_STATUS_SUCCESS;
}

/* a HIDP_BUTTON_CAPS or HIDP_VALUE_CAPS: 72 bytes, the same in both layouts */
static void fill_cap(const struct hidp_desc *d, const struct hidp_field *f, uint8_t *c)
{
    memset(c, 0, 72);
    put16(c, 0, f->page);
    c[2] = f->report_id;
    put16(c, 4, f->flags);
    put16(c, 6, f->link);
    if (f->link < d->nnodes) {
        put16(c, 8, d->nodes[f->link].usage);
        put16(c, 10, d->nodes[f->link].page);
    }
    bool range = f->is_range;
    c[12] = range;
    c[15] = !(f->flags & 4);
    if (f->is_button) {
        put16(c, 16, f->count);
    } else {
        c[16] = (f->flags & 0x40) != 0;
        put16(c, 18, f->bit_size);
        put16(c, 20, f->count);
        put32(c, 32, f->unit_exp);
        put32(c, 36, f->units);
        put32(c, 40, (uint32_t)f->lmin);
        put32(c, 44, (uint32_t)f->lmax);
        put32(c, 48, (uint32_t)f->pmin);
        put32(c, 52, (uint32_t)f->pmax);
    }
    uint16_t last = (uint16_t)(f->index + (range ? f->umax - f->umin : 0));
    put16(c, 56, f->umin);
    put16(c, 58, range ? f->umax : 0);
    put16(c, 60, f->string);
    put16(c, 62, range ? f->string : 0);
    put16(c, 64, f->designator);
    put16(c, 66, range ? f->designator : 0);
    put16(c, 68, f->index);
    put16(c, 70, range ? last : 0);
}

static uint32_t specific_caps(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage, uint8_t *caps,
                              uint16_t *n, const void *ppd, bool button)
{
    struct preparsed *pd = preparsed_of(ppd);
    if (!pd)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    if (kind > HIDP_FEATURE)
        return HIDP_STATUS_INVALID_REPORT_TYPE;
    if (!n)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    const struct hidp_desc *d = &pd->d;
    uint16_t got = 0;
    for (int i = 0; i < d->nfields && got < *n; i++) {
        const struct hidp_field *f = &d->f[i];
        if (f->kind != kind || f->is_button != button || !link_matches(f, link))
            continue;
        if (((page & 0xffff) && f->page != (page & 0xffff)) ||
            ((usage & 0xffff) && ((usage & 0xffff) < f->umin || (usage & 0xffff) > f->umax)))
            continue;
        if (caps)
            fill_cap(d, f, caps + 72u * got);
        got++;
    }
    *n = got;
    return got ? HIDP_STATUS_SUCCESS : HIDP_STATUS_USAGE_NOT_FOUND;
}

static uint32_t WINAPI HidP_GetSpecificButtonCaps(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                                  uint8_t *caps, uint16_t *n, const void *ppd)
{
    return specific_caps(kind, page, link, usage, caps, n, ppd, true);
}

static uint32_t WINAPI HidP_GetSpecificValueCaps(uint32_t kind, uint32_t page, uint32_t link, uint32_t usage,
                                                 uint8_t *caps, uint16_t *n, const void *ppd)
{
    return specific_caps(kind, page, link, usage, caps, n, ppd, false);
}

static uint32_t WINAPI HidP_GetButtonCaps(uint32_t kind, uint8_t *caps, uint16_t *n, const void *ppd)
{
    return specific_caps(kind, 0, 0, 0, caps, n, ppd, true);
}

static uint32_t WINAPI HidP_GetValueCaps(uint32_t kind, uint8_t *caps, uint16_t *n, const void *ppd)
{
    return specific_caps(kind, 0, 0, 0, caps, n, ppd, false);
}

/* HIDP_LINK_COLLECTION_NODE: 20 bytes for a 32-bit program, 24 with the 64-bit one's UserContext */
static uint32_t WINAPI HidP_GetLinkCollectionNodes(uint8_t *nodes, uint32_t *n, const void *ppd)
{
    struct preparsed *pd = preparsed_of(ppd);
    if (!pd || !n)
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    const struct hidp_desc *d = &pd->d;
    uint32_t cap = *n, size = w32->win64 ? 24 : 20;
    *n = (uint32_t)d->nnodes;
    if (cap < (uint32_t)d->nnodes)
        return HIDP_STATUS_BUFFER_TOO_SMALL;
    for (int i = 0; i < d->nnodes; i++) {
        uint8_t *p = nodes + size * (uint32_t)i;
        const struct hidp_node *nd = &d->nodes[i];
        memset(p, 0, size);
        put16(p, 0, nd->usage);
        put16(p, 2, nd->page);
        put16(p, 4, nd->parent);
        put16(p, 6, nd->children);
        put16(p, 8, nd->next);
        put16(p, 10, nd->first);
        put32(p, 12, nd->type);
    }
    return HIDP_STATUS_SUCCESS;
}

static const struct w32_export hid_exports[] = {
    W32_FN(HidD_GetHidGuid),
    W32_FN(HidD_GetAttributes),
    W32_FN(HidD_GetPreparsedData),
    W32_FN(HidD_FreePreparsedData),
    W32_FN(HidD_GetProductString),
    W32_FN(HidD_GetManufacturerString),
    W32_FN(HidD_GetSerialNumberString),
    W32_FN(HidD_GetIndexedString),
    W32_FN(HidD_GetFeature),
    W32_FN(HidD_SetFeature),
    W32_FN(HidD_GetInputReport),
    W32_FN(HidD_SetOutputReport),
    W32_FN(HidD_GetNumInputBuffers),
    W32_FN(HidD_SetNumInputBuffers),
    W32_FN(HidD_FlushQueue),
    W32_FN(HidD_GetPhysicalDescriptor),
    W32_FN(HidP_GetCaps),
    W32_FN(HidP_GetButtonCaps),
    W32_FN(HidP_GetValueCaps),
    W32_FN(HidP_GetSpecificButtonCaps),
    W32_FN(HidP_GetSpecificValueCaps),
    W32_FN(HidP_GetLinkCollectionNodes),
    W32_FN(HidP_GetUsages),
    W32_FN(HidP_GetUsagesEx),
    W32_FN(HidP_SetUsages),
    W32_FN(HidP_UnsetUsages),
    W32_FN(HidP_GetUsageValue),
    W32_FN(HidP_SetUsageValue),
    W32_FN(HidP_GetScaledUsageValue),
    W32_FN(HidP_SetScaledUsageValue),
    W32_FN(HidP_GetUsageValueArray),
    W32_FN(HidP_SetUsageValueArray),
    W32_FN(HidP_InitializeReportForID),
    W32_FN(HidP_GetData),
    W32_FN(HidP_SetData),
    W32_FN(HidP_MaxUsageListLength),
    W32_FN(HidP_MaxDataListLength),
    W32_FN(HidP_UsageListDifference),
};
W32_EXPORTS(hid_module, "hid.dll", hid_exports);

static const struct w64_export hid64_exports[] = {
    W64_OUT("HidD_GetPreparsedData", 1u << 1),
};
W64_EXPORTS(hid64_module, "hid.dll", hid64_exports);

#endif
