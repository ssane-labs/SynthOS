#ifdef __x86_64__
/* \\.\PhysicalDriveN and \\.\C: for Windows programs: sector reads and the disk IOCTLs installers, games and
   disk tools ask (geometry, length, device number, storage descriptor, volume extents, partition
   information). Raw writes are refused: a program with them could wreck the file systems SynthOS has mounted.
 */
#include <synth/block.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/string.h>
#include <synth/vfs.h>
#include <synth/winpath.h>

#include "rawdisk.h"

#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER ((int)0xc000000du)
#define STATUS_INVALID_DEVICE_REQUEST ((int)0xc0000010u)
#define STATUS_BUFFER_TOO_SMALL ((int)0xc0000023u)
#define STATUS_ACCESS_DENIED ((int)0xc0000022u)
#define STATUS_NOT_SUPPORTED ((int)0xc00000bbu)
#define STATUS_END_OF_FILE ((int)0xc0000011u)
#define STATUS_DEVICE_DATA_ERROR ((int)0xc000009cu)
#define STATUS_INSUFFICIENT_RESOURCES ((int)0xc000009au)
#define MAX_DISKS 16

static struct blockdev *whole(struct blockdev *d)
{
    while (d && d->parent)
        d = d->parent;
    return d;
}

/* the block device of the mount that holds a SynthOS path; "/" is a RAM file system, so it means /home's */
static struct blockdev *device_of_path(const char *path)
{
    struct mount *best = NULL, *home = NULL;
    for (struct mount *m = vfs_mounts(); m; m = m->next) {
        size_t n = strlen(m->path);
        if (!strcmp(m->path, "/home"))
            home = m;
        if (!strncmp(path, m->path, n) && (path[n] == '/' || !path[n] || n == 1) &&
            (!best || n > strlen(best->path)))
            best = m;
    }
    struct blockdev *d = best ? block_find(best->source) : NULL;
    if (!d && home)
        d = block_find(home->source);
    return d;
}

/* whole disks, the one SynthOS runs from first, as PhysicalDrive0 */
static int disks(struct blockdev **out)
{
    struct blockdev *boot = whole(device_of_path("/home"));
    int n = 0;
    if (boot)
        out[n++] = boot;
    for (struct blockdev *d = block_list(); d && n < MAX_DISKS; d = d->next)
        if (!d->parent && d != boot)
            out[n++] = d;
    return n;
}

static int disk_number(struct blockdev *d)
{
    struct blockdev *list[MAX_DISKS];
    int n = disks(list);
    for (int i = 0; i < n; i++)
        if (list[i] == whole(d))
            return i;
    return 0;
}

bool rawdisk_find(const char *name, struct rawdisk *out)
{
    const char *base = name;
    if ((name[0] == '\\' || name[0] == '/') && (name[1] == '\\' || name[1] == '/') && name[2] == '.' &&
        (name[3] == '\\' || name[3] == '/'))
        base = name + 4;
    memset(out, 0, sizeof(*out));
    if (!str_ncasecmp(base, "PhysicalDrive", 13) && base[13] >= '0' && base[13] <= '9') {
        int want = base[13] - '0';
        if (base[14] >= '0' && base[14] <= '9')
            want = want * 10 + base[14] - '0';
        struct blockdev *list[MAX_DISKS];
        if (want >= disks(list))
            return false;
        out->dev = list[want];
        out->number = want;
        return true;
    }
    char c = base[0];
    if (((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) && base[1] == ':' && !base[2]) {
        char win[4] = {c, ':', '\\', 0}, path[PATH_MAX_LEN];
        if (winpath_to_vfs("/", win, path, sizeof(path)) != 0)
            return false;
        out->dev = device_of_path(path);
        if (!out->dev)
            return false;
        out->number = disk_number(out->dev);
        out->volume = true;
        return true;
    }
    return false;
}

int rawdisk_read(struct rawdisk *r, uint64_t *pos, void *buf, uint32_t len, uint32_t *done)
{
    *done = 0;
    if (*pos % BLOCK_SIZE || len % BLOCK_SIZE)
        return STATUS_INVALID_PARAMETER; /* as on Windows: whole sectors only */
    uint64_t lba = *pos / BLOCK_SIZE, size = r->dev->sectors;
    if (lba >= size)
        return len ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    uint32_t count = (uint32_t)MIN((uint64_t)len / BLOCK_SIZE, size - lba);
    uint8_t *tmp = kmalloc(64 * BLOCK_SIZE);
    if (!tmp)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (uint32_t at = 0; at < count;) {
        uint32_t n = MIN(count - at, 64u);
        if (block_read(r->dev, (uint32_t)(lba + at), n, tmp) < 0) {
            kfree(tmp);
            return STATUS_DEVICE_DATA_ERROR;
        }
        memcpy((uint8_t *)buf + (size_t)at * BLOCK_SIZE, tmp, (size_t)n * BLOCK_SIZE);
        at += n;
        *done += n * BLOCK_SIZE;
    }
    kfree(tmp);
    *pos += *done;
    return STATUS_SUCCESS;
}

static void put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void put64(uint8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

/* DISK_GEOMETRY: cylinders of 255 heads and 63 sectors, as Windows reports for any modern disk */
static void geometry(struct rawdisk *r, uint8_t *g)
{
    uint64_t sectors = r->dev->sectors;
    memset(g, 0, 24);
    put64(g, sectors / (255 * 63));
    put32(g + 8, 12); /* FixedMedia */
    put32(g + 12, 255);
    put32(g + 16, 63);
    put32(g + 20, BLOCK_SIZE);
}

/* STORAGE_DEVICE_DESCRIPTOR with the vendor, product, revision and serial strings after it */
static int storage_descriptor(struct rawdisk *r, uint8_t *out, uint32_t out_len, uint32_t *done)
{
    struct blockdev *d = whole(r->dev);
    char product[48], serial[24];
    ksnprintf(product, sizeof(product), "%s", d->model[0] ? d->model : "SynthOS Disk");
    ksnprintf(serial, sizeof(serial), "SYN%08X", d->sectors ^ 0x5a17c0deu);
    uint32_t head = 40, vendor_at = head, product_at = vendor_at + 1,
             rev_at = product_at + (uint32_t)strlen(product) + 1, serial_at = rev_at + 5,
             size = serial_at + (uint32_t)strlen(serial) + 1;
    if (out_len < 8)
        return STATUS_BUFFER_TOO_SMALL;
    uint8_t *t = kzalloc(size);
    if (!t)
        return STATUS_INSUFFICIENT_RESOURCES;
    put32(t, size);     /* Version */
    put32(t + 4, size); /* Size */
    t[8] = 0;           /* DeviceType: direct access */
    t[10] = (uint8_t)(strstr(d->name, "usb") != NULL);
    put32(t + 12, vendor_at);
    put32(t + 16, product_at);
    put32(t + 20, rev_at);
    put32(t + 24, serial_at);
    put32(t + 28, strstr(d->name, "usb")    ? 7
                  : strstr(d->name, "nvme") ? 17
                                            : 11); /* BusType: USB, NVMe, SATA */
    memcpy(t + product_at, product, strlen(product));
    memcpy(t + rev_at, "1.0", 3);
    memcpy(t + serial_at, serial, strlen(serial));
    *done = MIN(size, out_len);
    memcpy(out, t, *done);
    kfree(t);
    return STATUS_SUCCESS;
}

/* PARTITION_INFORMATION_EX, MBR style: a volume's partition, or the whole disk */
static void partition_info(struct rawdisk *r, uint8_t *p)
{
    memset(p, 0, 144);
    put64(p + 8, (uint64_t)(r->dev->parent ? r->dev->offset : 0) * BLOCK_SIZE);
    put64(p + 16, (uint64_t)r->dev->sectors * BLOCK_SIZE);
    put32(p + 24, r->dev->parent ? 1u : 0u);
    p[32] = r->volume ? 0x07 : 0; /* PartitionType: an IFS volume */
    p[33] = r->volume;            /* BootIndicator */
    p[34] = r->volume;            /* RecognizedPartition */
    put32(p + 36, r->dev->parent ? r->dev->offset : 0);
}

int rawdisk_ioctl(struct rawdisk *r, uint32_t code, const void *in, uint32_t in_len, void *outp,
                  uint32_t out_len, uint32_t *done)
{
    uint8_t *out = outp;
    *done = 0;
    switch (code) {
    case 0x70000: /* IOCTL_DISK_GET_DRIVE_GEOMETRY */
        if (out_len < 24)
            return STATUS_BUFFER_TOO_SMALL;
        geometry(r, out);
        *done = 24;
        return STATUS_SUCCESS;
    case 0x700a0: /* IOCTL_DISK_GET_DRIVE_GEOMETRY_EX */
        if (out_len < 32)
            return STATUS_BUFFER_TOO_SMALL;
        geometry(r, out);
        put64(out + 24, (uint64_t)r->dev->sectors * BLOCK_SIZE);
        *done = 32;
        return STATUS_SUCCESS;
    case 0x7405c: /* IOCTL_DISK_GET_LENGTH_INFO */
        if (out_len < 8)
            return STATUS_BUFFER_TOO_SMALL;
        put64(out, (uint64_t)r->dev->sectors * BLOCK_SIZE);
        *done = 8;
        return STATUS_SUCCESS;
    case 0x2d1080: /* IOCTL_STORAGE_GET_DEVICE_NUMBER */
        if (out_len < 12)
            return STATUS_BUFFER_TOO_SMALL;
        put32(out, 7); /* FILE_DEVICE_DISK */
        put32(out + 4, (uint32_t)r->number);
        put32(out + 8, r->volume && r->dev->parent ? 1u : 0u);
        *done = 12;
        return STATUS_SUCCESS;
    case 0x2d1400: { /* IOCTL_STORAGE_QUERY_PROPERTY */
        uint32_t q[2] = {0, 0};
        if (!in || in_len < 8)
            return STATUS_INVALID_PARAMETER;
        memcpy(q, in, 8);
        if (q[0] != 0) /* only StorageDeviceProperty */
            return STATUS_NOT_SUPPORTED;
        if (q[1] == 1) /* PropertyExistsQuery */
            return STATUS_SUCCESS;
        return storage_descriptor(r, out, out_len, done);
    }
    case 0x560000: /* IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS */
        if (!r->volume)
            return STATUS_INVALID_DEVICE_REQUEST;
        if (out_len < 32)
            return STATUS_BUFFER_TOO_SMALL;
        memset(out, 0, 32);
        put32(out, 1);
        put32(out + 8, (uint32_t)r->number);
        put64(out + 16, (uint64_t)(r->dev->parent ? r->dev->offset : 0) * BLOCK_SIZE);
        put64(out + 24, (uint64_t)r->dev->sectors * BLOCK_SIZE);
        *done = 32;
        return STATUS_SUCCESS;
    case 0x70048: /* IOCTL_DISK_GET_PARTITION_INFO_EX */
        if (out_len < 144)
            return STATUS_BUFFER_TOO_SMALL;
        partition_info(r, out);
        *done = 144;
        return STATUS_SUCCESS;
    case 0x2d4800: /* IOCTL_STORAGE_CHECK_VERIFY */
    case 0x74800:  /* IOCTL_DISK_CHECK_VERIFY */
    case 0x2d0940: /* IOCTL_STORAGE_CHECK_VERIFY2 */
    case 0x90018:  /* FSCTL_LOCK_VOLUME: nothing writes through this handle anyway */
    case 0x9001c:  /* FSCTL_UNLOCK_VOLUME */
        return STATUS_SUCCESS;
    case 0x70024:                /* IOCTL_DISK_IS_WRITABLE */
        return (int)0xc00000a2u; /* STATUS_MEDIA_WRITE_PROTECTED: raw writes are not let through */
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}
#endif
