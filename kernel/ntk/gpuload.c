/* gpudriver: a Windows graphics driver (a WDDM miniport such as NVIDIA's nvlddmkm.sys) taken from the user's own
   disk and started for the card in this computer, with the log written to a file as it goes, so that a machine the
   driver hangs still leaves a trail. The driver is never part of SynthOS: it is read from a Windows installation
   (C:\Windows\System32\DriverStore) or from a copy of that folder on a USB stick. */
#if defined(__x86_64__) && CONFIG_WIN32

#include <synth/block.h>
#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/ntk.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vfs.h>
#include <synth/winpath.h>

/* devtree.c and registry.c (the Windows subsystem's, x32 code): pointers passed to them are below 4 GiB */
int w32_dev_count(void);
bool w32_dev_property(int i, uint32_t spdrp, char *text, size_t cap);
bool w32_dev_instance(int i, char *out, size_t cap);
bool w32_reg_set(const char *path, const char *name, uint32_t type, const void *data, uint32_t size);

#define SPDRP_DEVICEDESC 0u
#define SPDRP_HARDWAREID 1u
#define SPDRP_CLASS 7u
#define SPDRP_DRIVER 9u
#define REG_SZ 1u
#define REG_EXPAND_SZ 2u
#define REG_DWORD 4u

#define STORE "Windows\\System32\\DriverStore\\FileRepository"
#define CONTROL_SET "HKLM\\SYSTEM\\CurrentControlSet\\"

/* ---- the log, followed into a file */

static char follow_path[PATH_MAX_LEN];
static uint64_t follow_from;
static char running[64]; /* the service of the driver gpudriver started */

static void follow_flush(bool panicking)
{
    static bool busy;
    static char buf[4096];
    uint32_t flags = hal_irq_save();
    hal_irq_restore(flags);
    /* a disk write needs interrupts; at a panic it is tried anyway, being the last chance */
    if (busy || (!panicking && (hal_in_interrupt() || !(flags & 0x200))))
        return;
    busy = true;
    struct file *f;
    if (vfs_open(follow_path, VFS_WRITE | VFS_CREATE | VFS_APPEND, &f) == 0) {
        size_t n;
        while ((n = log_since(&follow_from, buf, sizeof(buf))) > 0 && vfs_write(f, buf, n) == (long)n) {
        }
        vfs_close(f);
    }
    busy = false;
}

/* the volume's disk, when it is a USB one other than the stick SynthOS started from */
static bool other_usb_stick(const char *volume)
{
    struct blockdev *d = block_find(volume);
    while (d && d->parent)
        d = d->parent;
    return d && d != hal_boot_disk() && !strncmp(d->name, "usb", 3);
}

/* gpudriver.log on a second USB stick, where another computer can read it, or else under /home */
static void default_log(char *out, size_t cap)
{
    struct vdir dir;
    struct vfs_dirent e;
    str_copy(out, "/home/gpudriver.log", cap);
    if (vfs_opendir("/mnt", &dir))
        return;
    while (vfs_readdir(&dir, &e) == 0)
        if (other_usb_stick(e.name)) {
            ksnprintf(out, cap, "/mnt/%s/gpudriver.log", e.name);
            break;
        }
    vfs_closedir(&dir);
}

/* ---- finding the card and the driver */

static void first_line(char *s)
{
    char *end = strchr(s, '\n');
    if (end)
        *end = 0;
}

/* the first NVIDIA display device, or else the first display device: its place in the device tree, or -1 */
static int find_card(struct shell *sh)
{
    int chosen = -1;
    bool nvidia = false;
    for (int i = 0; i < w32_dev_count(); i++) {
        char class[32] = "", id[256] = "", name[96] = "";
        if (!w32_dev_property(i, SPDRP_CLASS, class, sizeof(class)) || str_casecmp(class, "Display"))
            continue;
        w32_dev_property(i, SPDRP_HARDWAREID, id, sizeof(id));
        first_line(id); /* the first, most exact, of the list */
        w32_dev_property(i, SPDRP_DEVICEDESC, name, sizeof(name));
        if (sh)
            sh_printf(sh, "card: %s (%s)\n", name, id);
        bool is_nvidia = !str_ncasecmp(id, "PCI\\VEN_10DE", 12);
        if (chosen < 0 || (is_nvidia && !nvidia))
            chosen = i, nvidia = is_nvidia;
    }
    return chosen;
}

struct found {
    char path[PATH_MAX_LEN]; /* of the .sys file */
    uint32_t mtime;
};

static void consider(struct found *best, const char *folder, const char *file)
{
    char path[PATH_MAX_LEN];
    struct vstat st;
    ksnprintf(path, sizeof(path), "%s/%s", folder, file);
    if (vfs_stat(path, &st) || st.type == VN_DIR || (best->path[0] && st.mtime <= best->mtime))
        return;
    str_copy(best->path, path, sizeof(best->path));
    best->mtime = st.mtime;
}

/* nvlddmkm.sys in folder, or in a folder of it whose name starts as prefix does */
static void search(struct found *best, const char *folder, const char *prefix)
{
    struct vdir dir;
    struct vfs_dirent e;
    consider(best, folder, "nvlddmkm.sys");
    if (vfs_opendir(folder, &dir))
        return;
    while (vfs_readdir(&dir, &e) == 0) {
        char sub[PATH_MAX_LEN];
        if (e.type != VN_DIR || e.name[0] == '.' || str_ncasecmp(e.name, prefix, strlen(prefix)))
            continue;
        ksnprintf(sub, sizeof(sub), "%s/%s", folder, e.name);
        consider(best, sub, "nvlddmkm.sys");
    }
    vfs_closedir(&dir);
}

/* the newest NVIDIA driver on the mounted disks: in a Windows driver store, or a folder copied to a disk */
static void find_driver(struct found *best)
{
    struct vdir dir;
    struct vfs_dirent e;
    best->path[0] = 0;
    if (vfs_opendir("/mnt", &dir))
        return;
    while (vfs_readdir(&dir, &e) == 0) {
        char volume[PATH_MAX_LEN], store[PATH_MAX_LEN];
        if (e.name[0] == '.')
            continue;
        ksnprintf(volume, sizeof(volume), "/mnt/%s", e.name);
        search(best, volume, "");
        ksnprintf(store, sizeof(store), "%s/%s", volume, STORE);
        for (char *p = store; *p; p++)
            if (*p == '\\')
                *p = '/';
        search(best, store, "nv");
    }
    vfs_closedir(&dir);
}

/* ---- installing and starting */

static bool ends_with(const char *s, const char *end)
{
    size_t n = strlen(s), k = strlen(end);
    return n >= k && !str_casecmp(s + n - k, end);
}

/* The driver's files under C:\Windows, where it expects itself: the .sys file and, beside it, the firmware it
   loads onto the card (gsp_*.bin) and its INF. The path written to is returned in image. */
static int install_files(struct shell *sh, const char *source, char *image, size_t image_cap, char *win,
                         size_t win_cap)
{
    char folder[PATH_MAX_LEN], to_dir[PATH_MAX_LEN];
    str_copy(folder, source, sizeof(folder));
    char *file = strrchr(folder, '/');
    if (!file)
        return E_INVAL;
    *file++ = 0;
    const char *parent = strrchr(folder, '/');
    parent = parent && parent[1] ? parent + 1 : "driver";
    ksnprintf(win, win_cap, "C:\\" STORE "\\%s", parent);
    int err = winpath_to_vfs("/", win, to_dir, sizeof(to_dir));
    if (!err)
        err = vfs_mkdirs(to_dir);
    if (err)
        return err;
    ksnprintf(image, image_cap, "%s/%s", to_dir, file);
    struct vdir dir;
    struct vfs_dirent e;
    if ((err = vfs_opendir(folder, &dir)))
        return err;
    while (!err && vfs_readdir(&dir, &e) == 0) {
        char from[PATH_MAX_LEN], to[PATH_MAX_LEN];
        if (e.type == VN_DIR || (str_casecmp(e.name, file) && !ends_with(e.name, ".inf") &&
                                  !(ends_with(e.name, ".bin") && !str_ncasecmp(e.name, "gsp", 3))))
            continue;
        ksnprintf(from, sizeof(from), "%s/%s", folder, e.name);
        ksnprintf(to, sizeof(to), "%s/%s", to_dir, e.name);
        if (!str_casecmp(from, to))
            continue;
        sh_printf(sh, "copying %s (%u KB)\n", e.name, e.size >> 10);
        err = vfs_copy(from, to);
    }
    vfs_closedir(&dir);
    return err;
}

static void set_text(const char *key, const char *name, uint32_t type, const char *text)
{
    static uint16_t wide[512]; /* the registry keeps strings as UTF-16 */
    size_t n = 0;
    while (text[n] && n + 1 < ARRAY_SIZE(wide))
        wide[n] = (uint8_t)text[n], n++;
    wide[n] = 0;
    w32_reg_set(key, name, type, wide, (uint32_t)(n + 1) * 2);
}

static void set_number(const char *key, const char *name, uint32_t value)
{
    static uint32_t v;
    v = value;
    w32_reg_set(key, name, REG_DWORD, &v, 4);
}

/* what installing a driver leaves in the registry: its service, and the device pointing at it */
static bool install_service(int card, const char *service, const char *win_image)
{
    char key[300], instance[160], driver[80] = "";
    if (!w32_dev_instance(card, instance, sizeof(instance)))
        return false;
    ksnprintf(key, sizeof(key), CONTROL_SET "Services\\%s", service);
    set_number(key, "Type", 1);  /* a kernel driver */
    set_number(key, "Start", 3); /* on demand */
    set_number(key, "ErrorControl", 1);
    set_text(key, "ImagePath", REG_EXPAND_SZ, win_image);
    ksnprintf(key, sizeof(key), CONTROL_SET "Enum\\%s", instance);
    set_text(key, "Service", REG_SZ, service);
    if (w32_dev_property(card, SPDRP_DRIVER, driver, sizeof(driver))) {
        set_text(key, "Driver", REG_SZ, driver);
        ksnprintf(key, sizeof(key), CONTROL_SET "Control\\Class\\%s", driver);
        set_text(key, "DriverDesc", REG_SZ, service);
    }
    return true;
}

static int start(struct shell *sh, const char *wanted, const char *log)
{
    int card = find_card(sh);
    if (card < 0)
        return sh_error(sh, "gpudriver", "no graphics card found");
    static struct found driver;
    struct vstat st;
    if (wanted && !vfs_stat(wanted, &st) && st.type != VN_DIR) {
        str_copy(driver.path, wanted, sizeof(driver.path));
    } else if (wanted) {
        driver.path[0] = 0;
        search(&driver, wanted, "");
    } else {
        find_driver(&driver);
    }
    const char *slash = strrchr(driver.path, '/');
    if (!driver.path[0] || !slash || !ends_with(driver.path, ".sys"))
        return sh_error(sh, "gpudriver", "no driver found: name the .sys file or its folder");
    char service[64];
    str_copy(service, slash + 1, sizeof(service));
    service[strlen(service) - 4] = 0;
    char id[256] = "";
    w32_dev_property(card, SPDRP_HARDWAREID, id, sizeof(id));
    first_line(id);
    if (!str_casecmp(service, "nvlddmkm") && str_ncasecmp(id, "PCI\\VEN_10DE", 12))
        return sh_error(sh, "gpudriver", "this is NVIDIA's driver and there is no NVIDIA card here");

    /* from here on everything goes to the log file */
    if (log)
        str_copy(follow_path, log, sizeof(follow_path));
    else
        default_log(follow_path, sizeof(follow_path));
    vfs_unlink(follow_path);
    follow_from = 0;
    klog("gpudriver: %s for %s", driver.path, id);
    follow_flush(false);
    if (!vfs_exists(follow_path))
        return sh_error(sh, "gpudriver", "cannot write the log file");
    sh_printf(sh, "driver: %s\nlog: %s\n", driver.path, follow_path);
    sh_printf(sh, "The screen may go black. The log is written as it goes: if nothing happens for a minute,\n"
                  "switch the computer off.\n");
    log_follow = follow_flush;

    char image[PATH_MAX_LEN], win_dir[PATH_MAX_LEN], win_image[PATH_MAX_LEN];
    int err = install_files(sh, driver.path, image, sizeof(image), win_dir, sizeof(win_dir));
    if (!err) {
        ksnprintf(win_image, sizeof(win_image), "\\SystemRoot\\%s\\%s", win_dir + sizeof("C:\\Windows"), slash + 1);
        if (!install_service(card, service, win_image))
            err = E_NOENT;
    }
    if (err) {
        klog("gpudriver: cannot install the driver: %s", err_str(err));
        follow_flush(false);
        return sh_error(sh, "gpudriver", "cannot install the driver");
    }
    follow_flush(false);
    if (ntk_loaded(service)) {
        ntk_pnp_add(service);
    } else {
        int status = ntk_load(service, image);
        if (status < 0)
            klog("gpudriver: the driver did not load: %x", (uint32_t)status);
    }
    if (ntk_loaded(service))
        str_copy(running, service, sizeof(running));
    klog("gpudriver: done");
    follow_flush(false);
    sh_printf(sh, "done: the log is in %s\n", follow_path);
    return 0;
}

/* the card stopped and removed and the driver unloaded, the log followed to the end of it */
static int stop(struct shell *sh)
{
    if (!running[0] || !ntk_loaded(running))
        return sh_error(sh, "gpudriver", "no driver was started by gpudriver");
    int status = ntk_unload(running);
    klog("gpudriver: %s %s", running, status < 0 ? "did not stop" : "stopped");
    follow_flush(false);
    if (status < 0)
        return sh_error(sh, "gpudriver", "the driver did not stop");
    log_follow = NULL;
    running[0] = 0;
    sh_printf(sh, "the driver is stopped\n");
    return 0;
}

COMMAND(gpudriver, NULL, "system", "gpudriver [start [driver.sys or folder] [log file] | stop]",
        "start a Windows graphics driver from your own disk for the card in this computer (experimental)")
{
    if (argc >= 2 && !strcmp(argv[1], "start"))
        return start(sh, argc > 2 ? argv[2] : NULL, argc > 3 ? argv[3] : NULL);
    if (argc == 2 && !strcmp(argv[1], "stop"))
        return stop(sh);
    if (argc > 1)
        return command_usage(sh, command_find(argv[0]));
    if (find_card(sh) < 0)
        sh_printf(sh, "no graphics card found\n");
    static struct found driver;
    find_driver(&driver);
    sh_printf(sh, "driver: %s\n", driver.path[0] ? driver.path : "none found on the mounted disks");
    return 0;
}

#endif
