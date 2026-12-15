#ifndef SYNTH_NTK_H
#define SYNTH_NTK_H

#include <synth/types.h>

/* Windows kernel drivers (.sys, x64) in the 64-bit kernel (kernel/ntk/ntk.c). Results are NTSTATUS values. */
int ntk_load(const char *service, const char *path); /* path in the SynthOS file system */
int ntk_unload(const char *service);
void ntk_pnp_add(const char *service); /* the devices installed for a loaded driver: AddDevice, START_DEVICE */
void ntk_pnp_remove_index(int index); /* a software device (devtree.c) removed: its driver lets go of it */
bool ntk_loaded(const char *service);
bool ntk_device_exists(
    const char *name); /* \\.\Name, \DosDevices\Name or Name; also \\.\PhysicalDriveN, \\.\C: */
void ntk_caller(uint32_t pid, uint32_t tid, bool is32);
int ntk_open(const char *name); /* a handle from 1, or a negative NTSTATUS */
void ntk_close(int h);
int ntk_ioctl(int h, uint32_t code, uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len,
              uint32_t *done);
void ntk_service(void); /* fires the timers drivers set; called from the kernel's waits */
/* NDIS lightweight filters (Npcap, frame-level firewalls) sit on every network card: the network core says
   when a card comes and before one goes, and ntk puts the card's sends and receives through them */
struct netdev;
void ntk_net_added(struct netdev *dev);
void ntk_net_removed(struct netdev *dev);
int ntk_seek(int h, int64_t distance, uint32_t method, uint64_t *pos); /* the new file pointer */
int ntk_rw(int h, bool write, uint64_t buf, uint32_t len, uint32_t *done);
/* an overlapped one: STATUS_PENDING with *aio set while the driver keeps it; poll or cancel it from the program's
   own process (its buffers are the program's), each ending it with its status unless STATUS_PENDING */
int ntk_rw_start(int h, bool write, uint64_t buf, uint32_t len, uint32_t *done, uint64_t *aio);
int ntk_rw_poll(uint64_t aio, uint32_t *done);
int ntk_rw_cancel(uint64_t aio, uint32_t *done); /* done NULL: the program is gone, nothing is copied back */
/* RTL_PROCESS_MODULES (SystemModuleInformation) for a 64-bit (wide) or 32-bit caller: the size it needs */
uint32_t ntk_modules(void *out, uint32_t len, bool wide);

/* File-system minifilters (fltmgr.sys): a Windows program's file operation, shown to each started filter before
   (ntk_filter_pre) and after (ntk_filter_post) it is done. major: IRP_MJ_CREATE 0, CLOSE 2, READ 3, WRITE 4,
   SET_INFORMATION 6, CLEANUP 0x12. */
struct ntk_fop { /* the same layout for the Windows subsystem (x32): pointers as 64-bit numbers */
    uint64_t path;   /* const char *: the Windows path, C:\\dir\\file (create) */
    uint64_t vfs;    /* const char *: the same file's SynthOS path (create) */
    uint64_t file;   /* the file object: made by the create's pre, kept with the handle, given back after */
    uint64_t target; /* const char *: a rename's new Windows path */
    uint64_t buf, offset; /* read, write: a filter may change them */
    uint64_t info;        /* the result's byte count */
    uint64_t ctx;         /* ntk's, from pre to post */
    uint32_t pid, tid;
    uint32_t access, disposition, options, share, attributes; /* create: Windows CreateFile's */
    uint32_t len;
    uint32_t info_class; /* set information: 10 rename (to target), 13 delete */
    int32_t status;      /* the result, an NTSTATUS */
    uint8_t major, is32, replace, pad[5];
};
_Static_assert(sizeof(struct ntk_fop) == 112, "ntk_fop");
bool ntk_filtering(void);                  /* a filter is attached: worth building an ntk_fop */
bool ntk_filter_pre(struct ntk_fop *op);   /* false: a filter finished (or refused) it, op->status says how */
void ntk_filter_post(struct ntk_fop *op);  /* after a pre that returned true, with status and info set */
void ntk_filter_release(uint64_t file, uint32_t pid, uint32_t tid, bool is32); /* the handle closed */
/* a filter's communication port, from the program's end (fltlib.dll): a handle from 1, or a negative NTSTATUS */
int ntk_port_connect(const char *name, uint64_t ctx, uint32_t ctx_len, uint32_t pid);
void ntk_port_close(int h);
int ntk_port_send(int h, uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len, uint32_t *ret);
int ntk_port_get(int h, uint64_t buf, uint32_t size); /* STATUS_PENDING (0x103): nothing yet */
int ntk_port_reply(int h, uint64_t buf, uint32_t size);

/* A HID top-level collection the class driver (kernel/ntk/hidk.inc) found on a minidriver's device: its devnode
   in the device tree (kernel/win32/devtree.c, x32 code), HID\VID_xxxx&PID_xxxx\..., an index or -1 */
struct ntk_hid_node {
    uint16_t vid, pid, ver, page, usage;
    int16_t col;    /* 0.. when the device has several (&Col01), -1 for its only one */
    int32_t parent; /* the device's own devnode index */
    char product[64];
};
int w32_dev_hid_add(const struct ntk_hid_node *n);
void w32_dev_hid_remove(int index);

#endif
