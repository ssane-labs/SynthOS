#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/crypto.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/input.h>
#include <synth/module.h>
#include <synth/path.h>
#include <synth/sha256.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/trash.h>
#include <synth/users.h>
#include <synth/versions.h>
#include <synth/vfs.h>

#include "../internal.h"

/* Backups: copies of everything in /home on another disk, made every hour while that disk is connected (like File
   History or Time Machine). A backup folder ("SynthOS Backups" on the disk) holds
     id                    which disk this is, so it is found again under another /mnt name
     objects/ab/cdef...    the content of each file once, named by its SHA-256 (the same file in many backups, or
                           in two folders, takes the room once)
     snapshots/<time>      one text line per file and folder of that backup: type, size, time, content, path
   A file whose size and time did not change since the last backup is not read again. Older backups are thinned:
   every one of the last day, one a day for a month, one a week before that; when the disk is full the oldest go.
   Rewind (versions.c) keeps the minutes-old versions on this computer; `backup history` shows both. */

#define CONF "/etc/backup.conf"
#define FOLDER "SynthOS Backups"
#define CHUNK (64u << 10)
#define MAX_SNAPS 400
#define HOUR 3600u
#define DAY (24u * HOUR)

static const char *const skipped[] = {"/home/.versions", TRASH_DIR, "/home/apps", "/home/.cache"};

static struct {
    char folder[PATH_MAX_LEN]; /* the backup folder, "/mnt/usb0/SynthOS Backups" */
    char id[20];
    char disk[48];
    char only[PATH_MAX_LEN]; /* the folders backed up, ':' between them; empty: all of /home */
    bool automatic;
    uint32_t last, last_try;
    uint32_t began; /* when the last good backup started looking at files */
    char status[120];
    bool loaded;
} cfg;

/* ---- settings ---- */

static void save_conf(void)
{
    char text[1200];
    ksnprintf(text, sizeof(text), "folder=%s\nid=%s\ndisk=%s\nauto=%s\nlast=%u\nstatus=%s\nonly=%s\nbegan=%u\n",
              cfg.folder, cfg.id, cfg.disk, cfg.automatic ? "on" : "off", cfg.last, cfg.status, cfg.only, cfg.began);
    vfs_write_all(CONF, text, strlen(text));
}

static void load_conf(void)
{
    if (cfg.loaded)
        return;
    cfg.loaded = true;
    cfg.automatic = true;
    char *text;
    size_t size;
    if (vfs_read_all(CONF, &text, &size))
        return;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq++ = 0;
        if (!strcmp(line, "folder"))
            str_copy(cfg.folder, eq, sizeof(cfg.folder));
        else if (!strcmp(line, "id"))
            str_copy(cfg.id, eq, sizeof(cfg.id));
        else if (!strcmp(line, "disk"))
            str_copy(cfg.disk, eq, sizeof(cfg.disk));
        else if (!strcmp(line, "auto"))
            cfg.automatic = strcmp(eq, "off") != 0;
        else if (!strcmp(line, "last"))
            cfg.last = (uint32_t)str_to_long(eq, NULL, 10);
        else if (!strcmp(line, "status"))
            str_copy(cfg.status, eq, sizeof(cfg.status));
        else if (!strcmp(line, "only"))
            str_copy(cfg.only, eq, sizeof(cfg.only));
        else if (!strcmp(line, "began"))
            cfg.began = (uint32_t)str_to_long(eq, NULL, 10);
    }
    kfree(text);
}

static bool id_matches(const char *folder)
{
    char path[PATH_MAX_LEN], *text;
    size_t size;
    ksnprintf(path, sizeof(path), "%s/id", folder);
    if (vfs_read_all(path, &text, &size))
        return false;
    bool same = size >= strlen(cfg.id) && !strncmp(text, cfg.id, strlen(cfg.id));
    kfree(text);
    return same;
}

/* the backup folder where it is now (the disk may be under another name this time), or NULL */
static const char *folder_now(void)
{
    load_conf();
    if (!cfg.folder[0])
        return NULL;
    if (id_matches(cfg.folder))
        return cfg.folder;
    struct volume vols[16];
    int n = vfs_volumes(vols, 16);
    for (int i = 0; i < n; i++) {
        char f[PATH_MAX_LEN];
        ksnprintf(f, sizeof(f), "%s/" FOLDER, vols[i].path);
        if (id_matches(f)) {
            str_copy(cfg.folder, f, sizeof(cfg.folder));
            save_conf();
            return cfg.folder;
        }
    }
    return NULL;
}

/* use FOLDER on the volume (or the folder) at path; the id names the disk from now on */
static int set_target(const char *path, const char *disk)
{
    load_conf();
    if (!vfs_is_dir(path))
        return E_NOENT;
    if (!strncmp(path, "/home", 5) && (!path[5] || path[5] == '/'))
        return E_INVAL; /* a backup must not be inside what it backs up */
    char folder[PATH_MAX_LEN];
    if (!strcmp(path_basename(path), FOLDER))
        str_copy(folder, path, sizeof(folder));
    else
        path_join(path, FOLDER, folder, sizeof(folder));
    char sub[PATH_MAX_LEN];
    ksnprintf(sub, sizeof(sub), "%s/snapshots", folder);
    int err = vfs_mkdirs(sub);
    ksnprintf(sub, sizeof(sub), "%s/objects", folder);
    if (!err)
        err = vfs_mkdirs(sub);
    if (err)
        return err;
    char idp[PATH_MAX_LEN], *text;
    size_t size;
    ksnprintf(idp, sizeof(idp), "%s/id", folder);
    if (vfs_read_all(idp, &text, &size) == 0) { /* a disk used before: its backups stay */
        size_t n = MIN(size, sizeof(cfg.id) - 1);
        memcpy(cfg.id, text, n);
        cfg.id[n] = 0;
        char *nl = strchr(cfg.id, '\n');
        if (nl)
            *nl = 0;
        kfree(text);
    } else {
        uint8_t r[8];
        random_bytes(r, sizeof(r));
        for (int i = 0; i < 8; i++)
            ksnprintf(cfg.id + i * 2, 3, "%02x", r[i]);
        if ((err = vfs_write_all(idp, cfg.id, strlen(cfg.id))) != 0)
            return err;
    }
    str_copy(cfg.folder, folder, sizeof(cfg.folder));
    str_copy(cfg.disk, disk && *disk ? disk : path_basename(path), sizeof(cfg.disk));
    cfg.status[0] = 0;
    save_conf();
    return 0;
}

/* ---- snapshots ---- */

struct entry {
    char type; /* 'f' or 'd' */
    uint32_t size, mtime;
    char hash[33];
    const char *path; /* relative to /home, into the snapshot's text */
};

struct snapshot {
    char *text;
    struct entry *e;
    int n;
};

static void snap_free(struct snapshot *s)
{
    kfree(s->text);
    kfree(s->e);
    memset(s, 0, sizeof(*s));
}

static int snap_load(const char *folder, const char *name, struct snapshot *s)
{
    memset(s, 0, sizeof(*s));
    char path[PATH_MAX_LEN];
    size_t size;
    ksnprintf(path, sizeof(path), "%s/snapshots/%s", folder, name);
    int err = vfs_read_all(path, &s->text, &size);
    if (err)
        return err;
    int lines = 1;
    for (size_t i = 0; i < size; i++)
        lines += s->text[i] == '\n';
    s->e = kmalloc(sizeof(struct entry) * (size_t)lines);
    if (!s->e) {
        snap_free(s);
        return E_NOMEM;
    }
    for (char *line = s->text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        struct entry *e = &s->e[s->n];
        char *f[4];
        char *p = line;
        int k = 0;
        for (; k < 4 && p; k++) {
            f[k] = p;
            p = strchr(p, ' ');
            if (p)
                *p++ = 0;
        }
        if (k < 4 || !p || (f[0][0] != 'f' && f[0][0] != 'd'))
            continue;
        e->type = f[0][0];
        e->size = (uint32_t)str_to_long(f[1], NULL, 10);
        e->mtime = (uint32_t)str_to_long(f[2], NULL, 10);
        str_copy(e->hash, f[3], sizeof(e->hash));
        e->path = p;
        s->n++;
    }
    return 0;
}

/* snapshot names, oldest first */
static int snap_names(const char *folder, char (*names)[24], int max)
{
    char path[PATH_MAX_LEN];
    ksnprintf(path, sizeof(path), "%s/snapshots", folder);
    struct vdir d;
    if (vfs_opendir(path, &d))
        return 0;
    struct vfs_dirent e;
    int n = 0;
    while (vfs_readdir(&d, &e) == 0) {
        if (e.name[0] < '0' || e.name[0] > '9' || strlen(e.name) >= 24)
            continue;
        int k = n < max ? n++ : max - 1;
        if (k == max - 1 && n == max && strcmp(names[k], e.name) < 0)
            continue;
        while (k > 0 && strcmp(names[k - 1], e.name) > 0) {
            str_copy(names[k], names[k - 1], 24);
            k--;
        }
        str_copy(names[k], e.name, 24);
    }
    vfs_closedir(&d);
    return n;
}

/* "2026-12-04-111800" -> local seconds (compared only with each other and with the local clock) */
static uint32_t snap_time(const char *name)
{
    struct rtc_time t = {0};
    t.year = (uint16_t)str_to_long(name, NULL, 10);
    t.month = (uint8_t)str_to_long(name + 5, NULL, 10);
    t.day = (uint8_t)str_to_long(name + 8, NULL, 10);
    long hms = str_to_long(name + 11, NULL, 10);
    t.hour = (uint8_t)(hms / 10000);
    t.minute = (uint8_t)(hms / 100 % 100);
    t.second = (uint8_t)(hms % 100);
    return time_from_rtc(&t);
}

static uint32_t local_now(void)
{
    struct rtc_time t;
    time_local(&t);
    return time_from_rtc(&t);
}

static void snap_title(const char *name, char *out, size_t cap)
{
    uint32_t t = snap_time(name), now = local_now();
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int month = (int)str_to_long(name + 5, NULL, 10);
    const char *hm = name + 11;
    if (now / DAY == t / DAY)
        ksnprintf(out, cap, "Today, %.2s:%.2s", hm, hm + 2);
    else if (now / DAY == t / DAY + 1)
        ksnprintf(out, cap, "Yesterday, %.2s:%.2s", hm, hm + 2);
    else
        ksnprintf(out, cap, "%d %s %.4s, %.2s:%.2s", (int)str_to_long(name + 8, NULL, 10),
                  months[CLAMP(month, 1, 12) - 1], name, hm, hm + 2);
}

static void object_path(const char *folder, const char *hash, char *out, size_t cap)
{
    ksnprintf(out, cap, "%s/objects/%.2s/%s", folder, hash, hash + 2);
}

/* ---- removing old backups ---- */

static int cmp_hash(const void *a, const void *b)
{
    return memcmp(a, b, 16);
}

static void sort16(uint8_t *keys, int n)
{
    for (int gap = n / 2; gap > 0; gap /= 2) /* shell sort: no qsort in the kernel's module interface */
        for (int i = gap; i < n; i++)
            for (int j = i; j >= gap && cmp_hash(keys + (j - gap) * 16, keys + j * 16) > 0; j -= gap) {
                uint8_t t[16];
                memcpy(t, keys + j * 16, 16);
                memcpy(keys + j * 16, keys + (j - gap) * 16, 16);
                memcpy(keys + (j - gap) * 16, t, 16);
            }
}

static bool unhex16(const char *hex, uint8_t *out)
{
    for (int i = 0; i < 16; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = hex[i * 2 + k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0)
                return false;
            v = v * 16 + d;
        }
        out[i] = (uint8_t)v;
    }
    return true;
}

/* contents no backup refers to any more are deleted; returns how many */
static int collect(const char *folder)
{
    char (*names)[24] = kmalloc(sizeof(*names) * MAX_SNAPS);
    if (!names)
        return 0;
    int ns = snap_names(folder, names, MAX_SNAPS), cap = 4096, n = 0;
    uint8_t *keys = kmalloc((size_t)cap * 16);
    bool ok = keys != NULL;
    for (int i = 0; ok && i < ns; i++) {
        struct snapshot s;
        if (snap_load(folder, names[i], &s)) {
            ok = false;
            break;
        }
        for (int k = 0; ok && k < s.n; k++) {
            if (s.e[k].type != 'f')
                continue;
            if (n == cap) {
                uint8_t *more = krealloc(keys, (size_t)cap * 32);
                if (!more) {
                    ok = false;
                    break;
                }
                keys = more;
                cap *= 2;
            }
            if (unhex16(s.e[k].hash, keys + n * 16))
                n++;
        }
        snap_free(&s);
    }
    kfree(names);
    int removed = 0;
    if (ok) { /* (when something could not be read, nothing is deleted) */
        sort16(keys, n);
        char dir[PATH_MAX_LEN];
        ksnprintf(dir, sizeof(dir), "%s/objects", folder);
        struct vdir top;
        if (vfs_opendir(dir, &top) == 0) {
            struct vfs_dirent t;
            while (vfs_readdir(&top, &t) == 0) {
                if (strlen(t.name) != 2 || t.type != VN_DIR)
                    continue;
                char sub[PATH_MAX_LEN];
                ksnprintf(sub, sizeof(sub), "%s/%s", dir, t.name);
                struct vdir d;
                if (vfs_opendir(sub, &d))
                    continue;
                struct vfs_dirent e;
                while (vfs_readdir(&d, &e) == 0) {
                    char hex[40];
                    uint8_t key[16];
                    ksnprintf(hex, sizeof(hex), "%s%s", t.name, e.name);
                    if (e.type != VN_FILE || strlen(hex) != 32 || !unhex16(hex, key))
                        continue;
                    int lo = 0, hi = n - 1;
                    bool found = false;
                    while (lo <= hi && !found) {
                        int mid = (lo + hi) / 2, c = cmp_hash(keys + mid * 16, key);
                        found = c == 0;
                        if (c < 0)
                            lo = mid + 1;
                        else if (c > 0)
                            hi = mid - 1;
                    }
                    if (!found) {
                        char p[PATH_MAX_LEN];
                        ksnprintf(p, sizeof(p), "%s/%s", sub, e.name);
                        removed += vfs_unlink(p) == 0;
                    }
                }
                vfs_closedir(&d);
            }
            vfs_closedir(&top);
        }
    }
    kfree(keys);
    return removed;
}

static void snap_delete(const char *folder, const char *name)
{
    char path[PATH_MAX_LEN];
    ksnprintf(path, sizeof(path), "%s/snapshots/%s", folder, name);
    vfs_unlink(path);
}

/* every backup of the last day, the newest of each day for a month, of each week before that */
static int thin(const char *folder)
{
    char (*names)[24] = kmalloc(sizeof(*names) * MAX_SNAPS);
    if (!names)
        return 0;
    int n = snap_names(folder, names, MAX_SNAPS), gone = 0;
    uint32_t now = local_now(), kept_bucket = 0xffffffffu;
    for (int i = n - 2; i >= 0; i--) { /* newest first; the newest always stays */
        uint32_t t = snap_time(names[i]), age = now > t ? now - t : 0;
        if (age < DAY)
            continue;
        uint32_t bucket = age < 30 * DAY ? t / DAY : 100000 + t / (7 * DAY);
        uint32_t newer = snap_time(names[i + 1]);
        uint32_t newer_bucket = now - newer < 30 * DAY ? newer / DAY : 100000 + newer / (7 * DAY);
        if (bucket == newer_bucket || bucket == kept_bucket) {
            snap_delete(folder, names[i]);
            gone++;
        } else {
            kept_bucket = bucket;
        }
    }
    kfree(names);
    if (gone)
        collect(folder);
    return gone;
}

/* ---- making a backup, a little at a time ---- */

struct prev_entry {
    uint32_t key;
    struct entry *e;
};

static struct job {
    bool running;
    char folder[PATH_MAX_LEN];
    char **todo; /* absolute paths still to do (a stack) */
    int ntodo, captodo;
    struct snapshot prev;
    uint32_t prev_began, began;
    struct prev_entry *index;
    int index_cap;
    struct file *out; /* the snapshot being written */
    /* the file being copied */
    struct file *src, *dst;
    char rel[PATH_MAX_LEN];
    struct vstat st;
    struct sha256 sha;
    char *buf;
    /* what was done */
    int files, copied, err;
    uint64_t bytes, new_bytes;
    uint32_t started;
    int retries;
} job;

static uint32_t path_key(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h ? h : 1;
}

static void index_prev(void)
{
    job.index_cap = 1;
    while (job.index_cap < job.prev.n * 2 + 2)
        job.index_cap *= 2;
    job.index = kzalloc(sizeof(struct prev_entry) * (size_t)job.index_cap);
    if (!job.index)
        return;
    for (int i = 0; i < job.prev.n; i++) {
        uint32_t k = path_key(job.prev.e[i].path), at = k & (uint32_t)(job.index_cap - 1);
        while (job.index[at].key)
            at = (at + 1) & (uint32_t)(job.index_cap - 1);
        job.index[at].key = k;
        job.index[at].e = &job.prev.e[i];
    }
}

static const struct entry *prev_find(const char *rel)
{
    if (!job.index)
        return NULL;
    uint32_t k = path_key(rel), at = k & (uint32_t)(job.index_cap - 1);
    for (; job.index[at].key; at = (at + 1) & (uint32_t)(job.index_cap - 1))
        if (job.index[at].key == k && !strcmp(job.index[at].e->path, rel))
            return job.index[at].e;
    return NULL;
}

static bool push(const char *path)
{
    if (job.ntodo == job.captodo) {
        int cap = job.captodo ? job.captodo * 2 : 64;
        char **more = krealloc(job.todo, sizeof(char *) * (size_t)cap);
        if (!more)
            return false;
        job.todo = more;
        job.captodo = cap;
    }
    char *copy = kmalloc(strlen(path) + 1);
    if (!copy)
        return false;
    memcpy(copy, path, strlen(path) + 1);
    job.todo[job.ntodo++] = copy;
    return true;
}

static void job_end(void)
{
    while (job.ntodo)
        kfree(job.todo[--job.ntodo]);
    kfree(job.todo);
    job.todo = NULL;
    job.captodo = 0;
    if (job.src)
        vfs_close(job.src);
    if (job.dst)
        vfs_close(job.dst);
    if (job.out)
        vfs_close(job.out);
    job.src = job.dst = job.out = NULL;
    kfree(job.buf);
    job.buf = NULL;
    kfree(job.index);
    job.index = NULL;
    snap_free(&job.prev);
    job.running = false;
}

static int start_backup(void)
{
    if (job.running)
        return E_BUSY;
    const char *folder = folder_now();
    if (!folder)
        return E_NOENT;
    int retries = job.retries;
    memset(&job, 0, sizeof(job));
    job.retries = retries;
    str_copy(job.folder, folder, sizeof(job.folder));
    char (*names)[24] = kmalloc(sizeof(*names) * MAX_SNAPS);
    job.buf = kmalloc(CHUNK);
    if (!names || !job.buf) {
        kfree(names);
        kfree(job.buf);
        job.buf = NULL;
        return E_NOMEM;
    }
    int n = snap_names(folder, names, MAX_SNAPS);
    if (n && snap_load(folder, names[n - 1], &job.prev) == 0)
        index_prev();
    kfree(names);
    char path[PATH_MAX_LEN];
    ksnprintf(path, sizeof(path), "%s/snapshots/partial", folder);
    int err = vfs_open(path, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &job.out);
    if (err || !push("/home")) {
        job_end();
        return err ? err : E_NOMEM;
    }
    job.running = true;
    job.started = local_now();
    job.prev_began = cfg.began;
    job.began = time_now();
    return 0;
}

static int out_line(char type, uint32_t size, uint32_t mtime, const char *hash, const char *rel)
{
    char line[PATH_MAX_LEN + 80];
    int n = ksnprintf(line, sizeof(line), "%c %u %u %s %s\n", type, size, mtime, hash, rel);
    return vfs_write(job.out, line, (size_t)n) == n ? 0 : E_NOSPC;
}

/* a inside b, or b itself */
static bool inside(const char *a, const char *b, size_t bn)
{
    return !strncmp(a, b, bn) && (a[bn] == 0 || a[bn] == '/');
}

static bool skip(const char *path)
{
    for (size_t i = 0; i < ARRAY_SIZE(skipped); i++)
        if (!strcmp(path, skipped[i]))
            return true;
    if (!strcmp(path_basename(path), FOLDER))
        return true;
    if (!cfg.only[0])
        return false;
    /* only some folders: what is in one of them, and the folders on the way to them */
    size_t pn = strlen(path);
    for (const char *f = cfg.only; *f;) {
        const char *end = strchr(f, ':');
        size_t fn = end ? (size_t)(end - f) : strlen(f);
        if (inside(path, f, fn) || (pn < fn && !strncmp(f, path, pn) && f[pn] == '/'))
            return false;
        f += fn + (end ? 1 : 0);
    }
    return true;
}

/* one directory: its line, and its contents on the stack */
static int do_dir(const char *path)
{
    const char *rel = path + 5;
    if (*rel == '/')
        rel++;
    if (*rel) {
        int err = out_line('d', 0, 0, "-", rel);
        if (err)
            return err;
    }
    struct vdir d;
    if (vfs_opendir(path, &d))
        return 0; /* unreadable: left out */
    struct vfs_dirent e;
    while (vfs_readdir(&d, &e) == 0) {
        if (!strcmp(e.name, ".") || !strcmp(e.name, ".."))
            continue;
        char child[PATH_MAX_LEN];
        path_join(path, e.name, child, sizeof(child));
        if (!skip(child) && !push(child)) {
            vfs_closedir(&d);
            return E_NOMEM;
        }
    }
    vfs_closedir(&d);
    return 0;
}

static void hex16(const uint8_t *d, char *out)
{
    for (int i = 0; i < 16; i++)
        ksnprintf(out + i * 2, 3, "%02x", d[i]);
}

/* the copy of the current file is complete: it goes to objects/ under its content's name */
static int finish_file(void)
{
    uint8_t d[32];
    char hash[33], obj[PATH_MAX_LEN], tmp[PATH_MAX_LEN];
    sha256_final(&job.sha, d);
    hex16(d, hash);
    vfs_close(job.src);
    vfs_close(job.dst);
    job.src = job.dst = NULL;
    ksnprintf(tmp, sizeof(tmp), "%s/objects/partial", job.folder);
    object_path(job.folder, hash, obj, sizeof(obj));
    int err = 0;
    if (vfs_exists(obj)) {
        vfs_unlink(tmp);
    } else {
        char dir[PATH_MAX_LEN];
        ksnprintf(dir, sizeof(dir), "%s/objects/%.2s", job.folder, hash);
        vfs_mkdirs(dir);
        err = vfs_rename(tmp, obj);
        if (!err) {
            job.copied++;
            job.new_bytes += job.st.size;
        }
    }
    job.files++;
    job.bytes += job.st.size;
    return err ? err : out_line('f', job.st.size, job.st.mtime, hash, job.rel);
}

/* one file: unchanged ones take the line of the last backup, others start being copied */
static int do_file(const char *path)
{
    struct vstat st;
    if (vfs_stat(path, &st))
        return 0;
    if (st.type == VN_DIR)
        return do_dir(path);
    if (st.type != VN_FILE)
        return 0;
    const char *rel = path + 6;
    const struct entry *old = prev_find(rel);
    /* a file changed in the same second the last backup read it could keep its size and time: only one older
       than the start of that backup is surely the same */
    if (old && old->type == 'f' && old->size == st.size && old->mtime == st.mtime && st.mtime < job.prev_began) {
        char obj[PATH_MAX_LEN];
        object_path(job.folder, old->hash, obj, sizeof(obj));
        if (vfs_exists(obj)) {
            job.files++;
            job.bytes += st.size;
            return out_line('f', st.size, st.mtime, old->hash, rel);
        }
    }
    if (vfs_open(path, VFS_READ, &job.src))
        return 0; /* gone or locked: left out this time */
    char tmp[PATH_MAX_LEN];
    ksnprintf(tmp, sizeof(tmp), "%s/objects/partial", job.folder);
    int err = vfs_open(tmp, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &job.dst);
    if (err) {
        vfs_close(job.src);
        job.src = NULL;
        return err;
    }
    str_copy(job.rel, rel, sizeof(job.rel));
    job.st = st;
    sha256_init(&job.sha);
    return 0;
}

static void job_done(int err);

/* works until the deadline (ms of hal_ticks_ms); false when the backup is over */
static bool job_step(uint64_t deadline)
{
    while (job.running && hal_ticks_ms() < deadline) {
        int err = 0;
        if (job.src) {
            long n = vfs_read(job.src, job.buf, CHUNK);
            if (n > 0) {
                sha256_update(&job.sha, job.buf, (size_t)n);
                if (vfs_write(job.dst, job.buf, (size_t)n) != n)
                    err = E_NOSPC;
            } else {
                err = n < 0 ? (int)n : finish_file();
            }
        } else if (job.ntodo) {
            char *path = job.todo[--job.ntodo];
            err = do_file(path);
            kfree(path);
        } else {
            job_done(0);
            return false;
        }
        if (err) {
            job_done(err);
            return false;
        }
    }
    return job.running;
}

static void job_done(int err)
{
    char folder[PATH_MAX_LEN], partial[PATH_MAX_LEN];
    str_copy(folder, job.folder, sizeof(folder));
    int files = job.files, copied = job.copied;
    uint64_t new_bytes = job.new_bytes;
    bool full = err == E_NOSPC;
    job_end();
    ksnprintf(partial, sizeof(partial), "%s/objects/partial", folder);
    vfs_unlink(partial);
    ksnprintf(partial, sizeof(partial), "%s/snapshots/partial", folder);
    if (err) {
        vfs_unlink(partial);
        char (*names)[24] = full ? kmalloc(sizeof(*names) * MAX_SNAPS) : NULL;
        int n = names ? snap_names(folder, names, MAX_SNAPS) : 0;
        if (full && n > 1 && job.retries < 5) { /* the disk is full: the oldest backup makes room */
            snap_delete(folder, names[0]);
            collect(folder);
            job.retries++;
            kfree(names);
            if (start_backup() == 0)
                return;
        }
        kfree(names);
        ksnprintf(cfg.status, sizeof(cfg.status), full ? "The backup disk is full" : "The backup stopped: %s",
                  err_str(err));
        job.retries = 0;
        save_conf();
        if (gui_active())
            gui_notify("Backups", cfg.status);
        return;
    }
    job.retries = 0;
    struct rtc_time t;
    time_local(&t);
    char name[PATH_MAX_LEN];
    ksnprintf(name, sizeof(name), "%s/snapshots/%04u-%02u-%02u-%02u%02u%02u", folder, t.year, t.month, t.day, t.hour,
              t.minute, t.second);
    vfs_unlink(name); /* two in one second: the newer wins */
    vfs_rename(partial, name);
    cfg.last = time_now();
    cfg.began = job.began;
    char size[24];
    fmt_size(size, sizeof(size), new_bytes);
    ksnprintf(cfg.status, sizeof(cfg.status), "%d files, %d copied (%s)", files, copied, size);
    thin(folder);
    save_conf();
}

/* the whole backup, here and now (the shell) */
static int backup_now(void)
{
    int err = start_backup();
    if (err)
        return err;
    while (job_step(hal_ticks_ms() + 50))
        input_yield();
    return strncmp(cfg.status, "The backup", 10) ? 0 : E_IO;
}

/* ---- putting files back ---- */

/* the snapshot named by a list number (1 = newest), a name or "latest" */
static bool find_snap(const char *folder, const char *which, char *out)
{
    char (*names)[24] = kmalloc(sizeof(*names) * MAX_SNAPS);
    if (!names)
        return false;
    int n = snap_names(folder, names, MAX_SNAPS);
    long k;
    bool ok = false;
    if (!strcmp(which, "latest") && n) {
        str_copy(out, names[n - 1], 24);
        ok = true;
    } else if (str_parse_long(which, &k) && k >= 1 && k <= n && strlen(which) < 5) {
        str_copy(out, names[n - k], 24);
        ok = true;
    } else {
        for (int i = 0; i < n && !ok; i++)
            if (!strcmp(names[i], which)) {
                str_copy(out, which, 24);
                ok = true;
            }
    }
    kfree(names);
    return ok;
}

/* "/home/a/b" or "a/b" -> "a/b" ("" for everything) */
static const char *rel_of(const char *path)
{
    if (!strncmp(path, "/home", 5) && (!path[5] || path[5] == '/'))
        path += 5;
    while (*path == '/')
        path++;
    return path;
}

/* the file or folder rel of the snapshot back to its place, or into to (a folder) when given; how many files */
static int restore(const char *folder, const struct snapshot *s, const char *rel, const char *to, int *err)
{
    size_t len = strlen(rel);
    int count = 0;
    *err = 0;
    for (int i = 0; i < s->n; i++) {
        const struct entry *e = &s->e[i];
        if (len && strcmp(e->path, rel) && !(str_starts(e->path, rel) && e->path[len] == '/'))
            continue;
        char dest[PATH_MAX_LEN];
        if (to) { /* the item keeps its own name inside "to" */
            const char *base = len ? strrchr(rel, '/') : NULL;
            const char *tail = len ? e->path + (base ? (size_t)(base + 1 - rel) : 0) : e->path;
            path_join(to, tail, dest, sizeof(dest));
        } else {
            path_join("/home", e->path, dest, sizeof(dest));
        }
        if (e->type == 'd') {
            vfs_mkdirs(dest);
            continue;
        }
        char parent[PATH_MAX_LEN], obj[PATH_MAX_LEN];
        str_copy(parent, dest, sizeof(parent));
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = 0;
            vfs_mkdirs(parent);
        }
        object_path(folder, e->hash, obj, sizeof(obj));
        int r = vfs_copy(obj, dest); /* (Rewind keeps the file that was there) */
        if (r)
            *err = r;
        else
            count++;
    }
    return count;
}

/* ---- the window ---- */

struct backup_win {
    struct ui_state st;
    char (*names)[24];
    int count, selected; /* selected: index into names, newest at the top of the list */
    struct snapshot snap;
    char loaded[24];
    char dir[PATH_MAX_LEN]; /* the folder shown, relative to /home */
    int *rows, nrows, row_sel;
    struct ui_list list;
    int snap_scroll;
    char note[120];
};

static struct window *backup_win;

static void reload(struct backup_win *b)
{
    const char *folder = folder_now();
    b->count = folder && b->names ? snap_names(folder, b->names, MAX_SNAPS) : 0;
    b->selected = CLAMP(b->selected, 0, MAX(b->count - 1, 0));
}

/* the rows of the folder shown: entries whose parent is b->dir, folders first */
static void list_dir(struct backup_win *b)
{
    kfree(b->rows);
    b->rows = kmalloc(sizeof(int) * (size_t)(b->snap.n + 1));
    b->nrows = 0;
    size_t len = strlen(b->dir);
    for (int pass = 0; pass < 2 && b->rows; pass++)
        for (int i = 0; i < b->snap.n; i++) {
            const struct entry *e = &b->snap.e[i];
            if ((e->type == 'd') != (pass == 0))
                continue;
            const char *p = e->path;
            if (len) {
                if (!str_starts(p, b->dir) || p[len] != '/')
                    continue;
                p += len + 1;
            }
            if (!strchr(p, '/'))
                b->rows[b->nrows++] = i;
        }
    for (int i = 1; i < b->nrows; i++) /* by name in each group, hidden ones last */
        for (int j = i; j > 0; j--) {
            const struct entry *x = &b->snap.e[b->rows[j - 1]], *y = &b->snap.e[b->rows[j]];
            const char *nx = path_basename(x->path), *ny = path_basename(y->path);
            if (x->type != y->type || (nx[0] == '.') < (ny[0] == '.') ||
                ((nx[0] == '.') == (ny[0] == '.') && str_casecmp(nx, ny) <= 0))
                break;
            int t = b->rows[j];
            b->rows[j] = b->rows[j - 1];
            b->rows[j - 1] = t;
        }
    b->row_sel = 0;
    b->list.selected = 0;
    b->list.scroll = 0;
}

static void open_snap(struct backup_win *b)
{
    const char *folder = folder_now();
    if (!b->count || !folder) {
        snap_free(&b->snap);
        b->loaded[0] = 0;
        b->nrows = 0;
        return;
    }
    const char *name = b->names[b->count - 1 - b->selected];
    if (!strcmp(b->loaded, name))
        return;
    snap_free(&b->snap);
    str_copy(b->loaded, name, sizeof(b->loaded));
    if (snap_load(folder, name, &b->snap))
        b->loaded[0] = 0;
    list_dir(b);
}

static void draw_snap(struct canvas *c, struct rect row, int index, bool selected, void *ctx)
{
    struct backup_win *b = ctx;
    char title[48];
    snap_title(b->names[b->count - 1 - index], title, sizeof(title));
    gfx_text_box(c, (struct rect){row.x + 10, row.y, row.w - 16, row.h}, &font_sans, title, ui_row_text(selected),
                 ALIGN_LEFT);
}

static void draw_row(struct canvas *c, struct rect row, int index, bool selected, void *ctx)
{
    struct backup_win *b = ctx;
    const struct entry *e = &b->snap.e[b->rows[index]];
    const char *name = strrchr(e->path, '/');
    name = name ? name + 1 : e->path;
    gfx_icon(c, row.x + 8, row.y + (row.h - 20) / 2, e->type == 'd' ? ICON_FOLDER : ICON_FILE, 20);
    gfx_text_box(c, (struct rect){row.x + 36, row.y, row.w - 140, row.h}, &font_sans, name, ui_row_text(selected),
                 ALIGN_LEFT);
    if (e->type == 'f') {
        char size[24];
        fmt_size(size, sizeof(size), e->size);
        gfx_text_box(c, (struct rect){row.x + row.w - 100, row.y, 90, row.h}, &font_small, size,
                     selected ? ui_row_text(true) : style.secondary, ALIGN_RIGHT);
    }
}

static void chosen(struct window *owner, int index)
{
    struct backup_win *b = owner && wm_window_alive(owner) ? owner->data : NULL;
    struct volume vols[16];
    int n = vfs_volumes(vols, 16);
    if (!b || index < 0 || index >= n)
        return;
    int err = set_target(vols[index].path, vols[index].label);
    ksnprintf(b->note, sizeof(b->note), err ? "Cannot use %s: %s" : "Backing up to %s", vols[index].label,
              err ? err_str(err) : "");
    reload(b);
    b->loaded[0] = 0;
    if (!err && !job.running)
        start_backup();
    wm_invalidate(owner);
}

static void restore_selected(struct backup_win *b, bool to_desktop)
{
    const char *folder = folder_now();
    if (!folder || !b->nrows)
        return;
    const struct entry *e = &b->snap.e[b->rows[b->row_sel]];
    char to[PATH_MAX_LEN];
    path_join(user_home(), "Desktop", to, sizeof(to));
    int err, n = restore(folder, &b->snap, e->path, to_desktop ? to : NULL, &err);
    if (err)
        ksnprintf(b->note, sizeof(b->note), "Could not restore everything: %s", err_str(err));
    else
        ksnprintf(b->note, sizeof(b->note), n == 1 ? "1 file restored" : "%d files restored", n);
}

static void frame(struct ui *ui, void *data)
{
    struct backup_win *b = data;
    int W = ui->win->surface.w, H = ui->win->surface.h, side = 230;
    const char *folder = folder_now();
    ui_panel(ui, (struct rect){side, 0, W - side, H}, style.content);
    ui_sidebar_panel(ui, side, H, style.window);
    ui_sidebar_header(ui, (struct rect){22, 44, side - 32, 20}, "Backups");
    struct ui_list snaps = {b->count, b->selected, b->snap_scroll, 30, false};
    ui_list(ui, (struct rect){10, 68, side - 20, H - 78}, &snaps, draw_snap, b);
    b->snap_scroll = snaps.scroll;
    if (snaps.selected != b->selected) {
        b->selected = snaps.selected;
        b->dir[0] = 0;
    }
    if (!b->count)
        ui_label(ui, (struct rect){10, H / 2, side - 20, 20}, "No backups yet", &font_sans, style.tertiary,
                 ALIGN_CENTER);
    open_snap(b);

    int x = side + 20, w = W - side - 40, y = 14;
    char line[200], when[64];
    if (job.running) {
        char size[24];
        fmt_size(size, sizeof(size), job.bytes);
        ksnprintf(line, sizeof(line), "Backing up... %d files, %s", job.files, size);
    } else if (!cfg.folder[0]) {
        str_copy(line, "Choose a disk for the backups", sizeof(line));
    } else if (!folder) {
        ksnprintf(line, sizeof(line), "Connect %s to back up", cfg.disk);
    } else if (cfg.last) {
        time_format(cfg.last, when, sizeof(when));
        ksnprintf(line, sizeof(line), "%s: last backup %s", cfg.disk, when);
    } else {
        ksnprintf(line, sizeof(line), "%s: no backup yet", cfg.disk);
    }
    ui_label(ui, (struct rect){x, y, w - 330, 22}, line, &font_bold, style.text, ALIGN_LEFT);
    ui_label(ui, (struct rect){x, y + 20, w - 330, 18}, b->note[0] ? b->note : cfg.status, &font_small,
             style.secondary, ALIGN_LEFT);
    if (ui_button(ui, (struct rect){x + w - 320, y + 4, 120, 28}, "Choose Disk…")) {
        static struct volume vols[16];
        static char labels[16][80];
        static const char *items[16];
        int n = vfs_volumes(vols, 16);
        for (int i = 0; i < n; i++) {
            ksnprintf(labels[i], sizeof(labels[i]), "%s (%s)", vols[i].label, vols[i].path);
            items[i] = labels[i];
        }
        if (n)
            ui_menu(ui->win, x + w - 320, y + 34, items, n, chosen);
        else
            str_copy(b->note, "Connect a disk or a USB stick first", sizeof(b->note));
    }
    if (folder && !job.running && ui_button_primary(ui, (struct rect){x + w - 190, y + 4, 130, 28}, "Back Up Now")) {
        b->note[0] = 0;
        int err = start_backup();
        if (err)
            ksnprintf(b->note, sizeof(b->note), "Cannot back up: %s", err_str(err));
    }
    if (ui_switch(ui, (struct rect){x + w - 46, y + 8, 46, 24}, &cfg.automatic))
        save_conf();
    y += 50;
    ui_label(ui, (struct rect){x + w - 220, y - 8, 220, 16}, "Every hour", &font_small, style.secondary, ALIGN_RIGHT);
    ui_separator(ui, x, y + 12, w);
    y += 22;

    /* the folder of the chosen backup */
    if (b->dir[0] && ui_symbol_button(ui, (struct rect){x, y, 28, 26}, SYM_LEFT, false)) {
        char *slash = strrchr(b->dir, '/');
        if (slash)
            *slash = 0;
        else
            b->dir[0] = 0;
        list_dir(b);
    }
    ksnprintf(line, sizeof(line), "Home%s%s", b->dir[0] ? "/" : "", b->dir);
    ui_label(ui, (struct rect){x + 36, y, w - 36, 26}, line, &font_bold, style.text, ALIGN_LEFT);
    y += 34;
    int list_h = H - y - 56;
    b->list.count = b->nrows;
    b->list.selected = b->row_sel;
    b->list.row_h = 28;
    int r = ui_list(ui, (struct rect){x, y, w, list_h}, &b->list, draw_row, b);
    b->row_sel = b->list.selected;
    int key = ui_key(ui);
    if (key == KEY_ENTER && !ui->consumed)
        r = LIST_ACTIVATE;
    if (key == KEY_BACKSPACE && b->dir[0] && !ui->consumed) { /* up a folder */
        char *slash = strrchr(b->dir, '/');
        if (slash)
            *slash = 0;
        else
            b->dir[0] = 0;
        list_dir(b);
    }
    if (r == LIST_ACTIVATE && b->nrows && b->snap.e[b->rows[b->row_sel]].type == 'd') {
        str_copy(b->dir, b->snap.e[b->rows[b->row_sel]].path, sizeof(b->dir));
        list_dir(b);
    }
    if (!b->nrows && b->count)
        ui_label(ui, (struct rect){x, y + list_h / 2 - 10, w, 20}, "Empty folder", &font_sans, style.tertiary,
                 ALIGN_CENTER);
    int by = H - 44;
    if (b->nrows && ui_button_primary(ui, (struct rect){x + w - 110, by, 110, 30}, "Restore"))
        restore_selected(b, false);
    if (b->nrows && ui_button(ui, (struct rect){x + w - 280, by, 160, 30}, "Restore to Desktop"))
        restore_selected(b, true);
    if (job.running)
        wm_invalidate(ui->win);
}

static void paint(struct window *w, struct canvas *c)
{
    struct backup_win *b = w->data;
    ui_run(w, &b->st, c, NULL, frame, b);
}

static void event(struct window *w, struct gui_event *e)
{
    struct backup_win *b = w->data;
    ui_run(w, &b->st, NULL, e, frame, b);
}

static void destroy(struct window *w)
{
    struct backup_win *b = w->data;
    snap_free(&b->snap);
    kfree(b->rows);
    kfree(b->names);
    kfree(b);
    if (backup_win == w)
        backup_win = NULL;
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    if (backup_win && wm_window_alive(backup_win)) {
        wm_show(backup_win);
        return;
    }
    struct backup_win *b = kzalloc(sizeof(*b));
    if (!b)
        return;
    b->names = kmalloc(sizeof(*b->names) * MAX_SNAPS);
    b->list.zebra = true;
    reload(b);
    backup_win = wm_open("Backups", ICON_BACKUP, 900, 560, &ops, b, WIN_RESIZABLE | WIN_FULLSIZE | WIN_NOTITLE);
    if (!backup_win) {
        kfree(b->names);
        kfree(b);
        return;
    }
    backup_win->min_w = 700;
    backup_win->min_h = 400;
}

/* the desktop's tick: a backup every hour while the disk is there; a running one goes on a little each tick */
static void tick(void)
{
    if (job.running) {
        bool more = job_step(hal_ticks_ms() + 15);
        if (!more && backup_win && wm_window_alive(backup_win)) {
            struct backup_win *b = backup_win->data;
            reload(b);
            b->loaded[0] = 0;
            wm_invalidate(backup_win);
        }
        return;
    }
    static uint64_t checked;
    uint64_t now_ms = hal_ticks_ms();
    if (now_ms - checked < 60000 && checked)
        return;
    checked = now_ms;
    load_conf();
    uint32_t now = time_now();
    if (!cfg.automatic || !cfg.folder[0] || (cfg.last && now - cfg.last < HOUR) || now - cfg.last_try < 10 * 60)
        return;
    cfg.last_try = now;
    if (folder_now())
        start_backup();
}

/* ---- the command ---- */

static int need_folder(struct shell *sh, const char **folder)
{
    *folder = folder_now();
    if (*folder)
        return 0;
    load_conf();
    return sh_error(sh, "backup", cfg.folder[0] ? "the backup disk %s is not connected" :
                                                  "no backup disk: backup setup <disk or folder>",
                    cfg.disk);
}

COMMAND(backup, "wbadmin", "files",
        "backup [status | setup <disk> | now | list | files <n> [folder] | restore <n> <path> [--to <folder>] | "
        "history <file> | only [folder...|all] | auto on|off | off]",
        "copies of your files on another disk, every hour (n: 1 = the newest backup, or 'latest')")
{
    const char *op = argc > 1 ? argv[1] : "status";
    const char *folder;
    load_conf();
    if (!strcmp(op, "status")) {
        if (!cfg.folder[0]) {
            sh_puts(sh, "no backup disk (backup setup <disk>)\n");
            return 0;
        }
        folder = folder_now();
        char when[64] = "never";
        if (cfg.last)
            time_format(cfg.last, when, sizeof(when));
        sh_printf(sh, "disk: %s (%s)\nfolder: %s\nbacked up: %s\nautomatic: %s\nlast backup: %s\n%s%s", cfg.disk,
                  folder ? "connected" : "not connected", cfg.folder, cfg.only[0] ? cfg.only : "all of /home",
                  cfg.automatic ? "every hour" : "off", when, cfg.status, cfg.status[0] ? "\n" : "");
        return 0;
    }
    if (!strcmp(op, "setup") && argc == 3) {
        char path[PATH_MAX_LEN];
        sh_resolve(sh, argv[2], path, sizeof(path));
        struct volume vols[16];
        const char *label = NULL;
        for (int i = 0, n = vfs_volumes(vols, 16); i < n && !label; i++)
            if (str_starts(path, vols[i].path) && (!path[strlen(vols[i].path)] || path[strlen(vols[i].path)] == '/'))
                label = vols[i].label;
        int err = set_target(path, label);
        if (err)
            return sh_error(sh, "backup", "%s: %s", path, err == E_INVAL ? "a backup cannot be inside /home" :
                                                                           err_str(err));
        sh_printf(sh, "backups go to %s\n", cfg.folder);
        return 0;
    }
    if (!strcmp(op, "off")) {
        cfg.folder[0] = cfg.id[0] = cfg.disk[0] = 0;
        save_conf();
        sh_puts(sh, "backups are off (the backups on the disk stay)\n");
        return 0;
    }
    if (!strcmp(op, "only")) { /* backup only [folder...|all] */
        if (argc == 2) {
            sh_printf(sh, "%s\n", cfg.only[0] ? cfg.only : "all of /home");
            return 0;
        }
        cfg.only[0] = 0;
        for (int i = 2; i < argc && strcmp(argv[i], "all"); i++) {
            char path[PATH_MAX_LEN];
            sh_resolve(sh, argv[i], path, sizeof(path));
            if (strncmp(path, "/home/", 6) || !vfs_is_dir(path))
                return sh_error(sh, "backup", "%s: not a folder in /home", argv[i]);
            size_t n = strlen(cfg.only);
            if (n + strlen(path) + 2 > sizeof(cfg.only))
                return sh_error(sh, "backup", "too many folders");
            ksnprintf(cfg.only + n, sizeof(cfg.only) - n, "%s%s", n ? ":" : "", path);
        }
        save_conf();
        return 0;
    }
    if (!strcmp(op, "auto") && argc == 3 && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
        cfg.automatic = !strcmp(argv[2], "on");
        save_conf();
        return 0;
    }
    if (need_folder(sh, &folder))
        return 1;
    if (!strcmp(op, "now")) {
        if (job.running)
            return sh_error(sh, "backup", "a backup is already being made");
        int err = backup_now();
        if (err)
            return sh_error(sh, "backup", "%s", cfg.status[0] ? cfg.status : err_str(err));
        sh_printf(sh, "backed up: %s\n", cfg.status);
        return 0;
    }
    if (!strcmp(op, "list")) {
        char (*names)[24] = kmalloc(sizeof(*names) * MAX_SNAPS);
        if (!names)
            return sh_error(sh, "backup", "%s", err_str(E_NOMEM));
        int n = snap_names(folder, names, MAX_SNAPS);
        for (int i = n - 1; i >= 0; i--) {
            char title[48];
            snap_title(names[i], title, sizeof(title));
            sh_printf(sh, "%3d  %s  %s\n", n - i, names[i], title);
        }
        if (!n)
            sh_puts(sh, "no backups yet\n");
        kfree(names);
        return 0;
    }
    char name[24];
    if ((!strcmp(op, "files") && (argc == 3 || argc == 4)) ||
        (!strcmp(op, "restore") && (argc == 4 || (argc == 6 && !strcmp(argv[4], "--to"))))) {
        if (!find_snap(folder, argv[2], name))
            return sh_error(sh, "backup", "no backup %s (backup list)", argv[2]);
        struct snapshot s;
        int err = snap_load(folder, name, &s);
        if (err)
            return sh_error(sh, "backup", "%s: %s", name, err_str(err));
        if (op[0] == 'f') {
            const char *dir = argc == 4 ? rel_of(argv[3]) : "";
            size_t len = strlen(dir);
            for (int i = 0; i < s.n; i++) {
                const char *p = s.e[i].path;
                if (len && (!str_starts(p, dir) || p[len] != '/'))
                    continue;
                if (strchr(p + (len ? len + 1 : 0), '/'))
                    continue;
                if (s.e[i].type == 'd')
                    sh_printf(sh, "%10s  %s/\n", "-", p + (len ? len + 1 : 0));
                else
                    sh_printf(sh, "%10u  %s\n", s.e[i].size, p + (len ? len + 1 : 0));
            }
        } else {
            char to[PATH_MAX_LEN];
            if (argc == 6)
                sh_resolve(sh, argv[5], to, sizeof(to));
            const char *rel = rel_of(argv[3]);
            int n = restore(folder, &s, rel, argc == 6 ? to : NULL, &err);
            if (!n && !err)
                err = E_NOENT;
            if (err)
                sh_error(sh, "backup", "%s: %s", argv[3], err_str(err));
            else
                sh_printf(sh, n == 1 ? "1 file restored\n" : "%d files restored\n", n);
        }
        snap_free(&s);
        return err ? 1 : 0;
    }
    if (!strcmp(op, "history") && argc == 3) {
        char path[PATH_MAX_LEN];
        sh_resolve(sh, argv[2], path, sizeof(path));
        const char *rel = rel_of(path);
        uint32_t times[20], sizes[20];
        int nv = versions_list(path, times, sizes, 20);
        for (int i = 0; i < nv; i++) { /* the minutes-old ones of Rewind, on this computer */
            char when[64];
            time_format(times[i], when, sizeof(when));
            sh_printf(sh, "rewind   %s  %u bytes  (versions %s restore %d)\n", when, sizes[i], argv[2], i + 1);
        }
        char (*names)[24] = kmalloc(sizeof(*names) * MAX_SNAPS);
        int n = names ? snap_names(folder, names, MAX_SNAPS) : 0, shown = 0;
        char last[33] = "";
        for (int i = n - 1; i >= 0; i--) { /* each content once, newest first */
            struct snapshot s;
            if (snap_load(folder, names[i], &s))
                continue;
            for (int k = 0; k < s.n; k++)
                if (s.e[k].type == 'f' && !strcmp(s.e[k].path, rel) && strcmp(s.e[k].hash, last)) {
                    str_copy(last, s.e[k].hash, sizeof(last));
                    sh_printf(sh, "backup   %s  %u bytes  (backup restore %d %s)\n", names[i], s.e[k].size, n - i,
                              rel);
                    shown++;
                }
            snap_free(&s);
        }
        kfree(names);
        if (!nv && !shown)
            sh_printf(sh, "no earlier versions of %s\n", argv[2]);
        return 0;
    }
    return command_usage(sh, command_find("backup"));
}

static const struct gui_app backup_app = {
    .name = "Backups", .description = "Copies of your files on another disk, every hour, and putting them back",
    .icon = ICON_BACKUP, .launch = launch};

static const struct command *const commands[] = {&cmddef_backup};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL, NULL};
GUI_APP_FULL(&backup_app, tick, &ext);
