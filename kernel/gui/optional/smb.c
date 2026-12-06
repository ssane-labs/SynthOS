#include <stdarg.h>
#include <synth/command.h>
#include <synth/crypto.h>
#include <synth/codepage.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/keys.h>
#include <synth/module.h>
#include <synth/net.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/vfs.h>

#include "../internal.h"
#include "smb/ntlm.h"
#include "smb/proto.h"
#include "smb/rpc.h"

/* Network drives: shared folders of Windows, macOS, Samba and NAS boxes over SMB2/SMB3, attached under /mnt so Files,
   the shell and every program see them like a disk. `smb connect //server/share` (or `net use \\server\share`)
   attaches one, "Network Drives" does the same in a window; the ones saved in /etc/smb.conf come back by
   themselves once the network is up. A dropped connection is made again on the next file operation. */

#define CONF "/etc/smb.conf"
#define MAX_SHARES 8
#define LIST_FRESH_MS 2000

struct share {
    struct smb_conn c;
    char unc[200]; /* //host/share */
    char host[96], name[80], user[96], password[128], domain[64];
    char mount[PATH_MAX_LEN];
    int gen; /* handles of an older connection are gone */
    struct vnode *root;
};

struct dent {
    char name[NAME_MAX_LEN];
    struct smb_info info;
};

struct snode {
    struct vnode vn;
    struct share *sh;
    char path[PATH_MAX_LEN]; /* inside the share, "Docs/a.txt"; "" is the share itself */
    struct smb_info info;
    uint8_t fid[16];
    int fid_gen;
    int mode; /* 0 no handle, 1 read, 2 read and write */
    struct dent *list;
    int count, cap;
    uint64_t listed;
};

static struct share *shares[MAX_SHARES];
static struct share *mounting; /* the share fs_mount is attaching */
static const struct vnode_ops smb_ops;

/* ---- the connection, made again when it drops ---- */

static bool connection_lost(struct share *s, int err)
{
    uint32_t st = s->c.status;
    return err == E_CONNRESET || err == E_PIPE || err == E_NOTCONN || err == E_TIMEDOUT ||
           (err && (st == ST_NETWORK_SESSION_EXPIRED || st == ST_USER_SESSION_DELETED ||
                    st == ST_NETWORK_NAME_DELETED || st == ST_FILE_CLOSED || st == ST_INVALID_HANDLE));
}

static int reconnect(struct share *s)
{
    smb_disconnect(&s->c);
    int err = smb_connect(&s->c, s->host, s->name, s->user, s->password, s->domain);
    s->gen++;
    return err;
}

/* run op; when the connection was lost, connect again and run it once more */
#define RETRY(s, expr)                                                                                               \
    ({                                                                                                               \
        __typeof__(expr) r_ = (expr);                                                                                \
        if (r_ < 0 && connection_lost((s), (int)r_) && !reconnect(s))                                                \
            r_ = (expr);                                                                                             \
        r_;                                                                                                          \
    })

/* ---- the file system ---- */

static struct snode *node_of(struct vnode *vn)
{
    return (struct snode *)vn;
}

static struct snode *node_new(struct share *sh, const char *path, const struct smb_info *info)
{
    struct snode *n = kzalloc(sizeof(*n));
    if (!n)
        return NULL;
    n->vn.ops = &smb_ops;
    n->vn.priv = n;
    n->vn.type = info->dir ? VN_DIR : VN_FILE;
    n->vn.refs = 1;
    n->sh = sh;
    str_copy(n->path, path, sizeof(n->path));
    n->info = *info;
    return n;
}

static void join(const struct snode *dir, const char *name, char *out)
{
    if (dir->path[0])
        ksnprintf(out, PATH_MAX_LEN, "%s/%s", dir->path, name);
    else
        str_copy(out, name, PATH_MAX_LEN);
}

static void forget_list(struct snode *dir)
{
    dir->listed = 0;
}

static void list_add(void *ctx, const char *name, const struct smb_info *info)
{
    struct snode *d = ctx;
    if (d->count == d->cap) {
        int cap = d->cap ? d->cap * 2 : 32;
        struct dent *bigger = krealloc(d->list, sizeof(*bigger) * (size_t)cap);
        if (!bigger)
            return;
        d->list = bigger, d->cap = cap;
    }
    str_copy(d->list[d->count].name, name, NAME_MAX_LEN);
    d->list[d->count++].info = *info;
}

static int refresh_list(struct snode *d, bool force)
{
    if (!force && d->listed && hal_ticks_ms() - d->listed < LIST_FRESH_MS)
        return 0;
    d->count = 0;
    int err = RETRY(d->sh, (d->count = 0, smb_list(&d->sh->c, d->path, list_add, d)));
    d->listed = err ? 0 : hal_ticks_ms();
    return err;
}

static int close_handle(struct snode *n)
{
    int err = 0;
    if (n->mode && n->fid_gen == n->sh->gen)
        err = smb_close(&n->sh->c, n->fid);
    n->mode = 0;
    return err;
}

static int open_handle(struct snode *n, bool write)
{
    if (n->mode && n->fid_gen == n->sh->gen && (n->mode == 2 || !write))
        return 0;
    close_handle(n);
    uint32_t acc = ACC_READ | ACC_READ_ATTR | ACC_SYNC | (write ? ACC_WRITE | ACC_APPEND | ACC_WRITE_ATTR : 0);
    int err = smb_create(&n->sh->c, n->path, acc, DISP_OPEN, OPT_NON_DIRECTORY, n->fid, &n->info);
    if (err)
        return err;
    n->fid_gen = n->sh->gen;
    n->mode = write ? 2 : 1;
    return 0;
}

static int fs_lookup(struct vnode *dir, const char *name, struct vnode **out)
{
    struct snode *d = node_of(dir);
    char path[PATH_MAX_LEN];
    join(d, name, path);
    struct smb_info info;
    /* a folder listed a moment ago answers without asking the server (Files looks at every entry) */
    if (d->listed && hal_ticks_ms() - d->listed < LIST_FRESH_MS) {
        int i = 0;
        while (i < d->count && strcmp(d->list[i].name, name))
            i++;
        if (i == d->count)
            return E_NOENT;
        info = d->list[i].info;
    } else {
        uint8_t fid[16];
        int err = RETRY(d->sh, smb_create(&d->sh->c, path, ACC_READ_ATTR | ACC_SYNC, DISP_OPEN, 0, fid, &info));
        if (err)
            return err;
        smb_close(&d->sh->c, fid);
    }
    struct snode *n = node_new(d->sh, path, &info);
    if (!n)
        return E_NOMEM;
    *out = &n->vn;
    return 0;
}

static int fs_create(struct vnode *dir, const char *name, int type, struct vnode **out)
{
    struct snode *d = node_of(dir);
    char path[PATH_MAX_LEN];
    join(d, name, path);
    struct smb_info info = {type == VN_DIR, 0, time_now()};
    uint8_t fid[16];
    uint32_t acc = type == VN_DIR ? ACC_READ | ACC_READ_ATTR | ACC_SYNC
                                  : ACC_READ | ACC_WRITE | ACC_APPEND | ACC_READ_ATTR | ACC_WRITE_ATTR | ACC_SYNC;
    int err = RETRY(d->sh, smb_create(&d->sh->c, path, acc, DISP_CREATE,
                                      type == VN_DIR ? OPT_DIRECTORY : OPT_NON_DIRECTORY, fid, &info));
    if (err)
        return err;
    forget_list(d);
    struct snode *n = node_new(d->sh, path, &info);
    if (!n) {
        smb_close(&d->sh->c, fid);
        return E_NOMEM;
    }
    if (type == VN_DIR) {
        smb_close(&d->sh->c, fid);
    } else { /* the new file is written next: keep its handle */
        memcpy(n->fid, fid, 16);
        n->fid_gen = d->sh->gen;
        n->mode = 2;
    }
    if (out)
        *out = &n->vn;
    else
        vnode_put(&n->vn);
    return 0;
}

static int fs_unlink(struct vnode *dir, const char *name)
{
    struct snode *d = node_of(dir);
    char path[PATH_MAX_LEN];
    join(d, name, path);
    forget_list(d);
    return RETRY(d->sh, smb_delete(&d->sh->c, path));
}

static int fs_rename(struct vnode *odir, const char *oname, struct vnode *ndir, const char *nname)
{
    struct snode *a = node_of(odir), *b = node_of(ndir);
    if (a->sh != b->sh)
        return E_XDEV;
    char from[PATH_MAX_LEN], to[PATH_MAX_LEN];
    join(a, oname, from);
    join(b, nname, to);
    forget_list(a);
    forget_list(b);
    return RETRY(a->sh, smb_rename(&a->sh->c, from, to));
}

static int fs_readdir(struct vnode *dir, uint32_t index, struct vfs_dirent *out)
{
    struct snode *d = node_of(dir);
    int err = refresh_list(d, index == 0);
    if (err)
        return err;
    if (index >= (uint32_t)d->count)
        return E_NOENT;
    const struct dent *e = &d->list[index];
    str_copy(out->name, e->name, sizeof(out->name));
    out->type = e->info.dir ? VN_DIR : VN_FILE;
    out->size = e->info.size > 0xffffffffu ? 0xffffffffu : (uint32_t)e->info.size;
    return 0;
}

static int fs_lookup_nocase(struct vnode *dir, const char *name, char *real, size_t cap)
{
    struct snode *d = node_of(dir);
    int err = refresh_list(d, false);
    if (err)
        return err;
    for (int i = 0; i < d->count; i++)
        if (!str_casecmp(d->list[i].name, name)) {
            str_copy(real, d->list[i].name, cap);
            return 0;
        }
    return E_NOENT;
}

static long fs_read(struct vnode *vn, uint32_t off, void *buf, size_t n)
{
    struct snode *f = node_of(vn);
    if (vn->type == VN_DIR)
        return E_ISDIR;
    return RETRY(f->sh, open_handle(f, false) ? (long)open_handle(f, false)
                                              : smb_read(&f->sh->c, f->fid, off, buf, n));
}

static long fs_write(struct vnode *vn, uint32_t off, const void *buf, size_t n)
{
    struct snode *f = node_of(vn);
    if (vn->type == VN_DIR)
        return E_ISDIR;
    long k = RETRY(f->sh, open_handle(f, true) ? (long)open_handle(f, true)
                                               : smb_write(&f->sh->c, f->fid, off, buf, n));
    if (k > 0 && off + (uint64_t)k > f->info.size)
        f->info.size = off + (uint64_t)k;
    if (k > 0)
        f->info.mtime = time_now();
    return k;
}

static int fs_truncate(struct vnode *vn, uint32_t size)
{
    struct snode *f = node_of(vn);
    int err = RETRY(f->sh, open_handle(f, true) ? open_handle(f, true) : smb_set_size(&f->sh->c, f->fid, size));
    if (!err)
        f->info.size = size;
    return err;
}

static int fs_stat(struct vnode *vn, struct vstat *st)
{
    struct snode *n = node_of(vn);
    st->type = vn->type;
    st->size = n->info.size > 0xffffffffu ? 0xffffffffu : (uint32_t)n->info.size;
    st->mtime = n->info.mtime;
    uint32_t h = 2166136261u;
    for (const char *p = n->path; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    st->inode = h | 1;
    return 0;
}

static void share_free(struct share *s)
{
    for (int i = 0; i < MAX_SHARES; i++)
        if (shares[i] == s)
            shares[i] = NULL;
    smb_logoff(&s->c);
    kfree(s->c.buf);
    kfree(s);
}

static void fs_release(struct vnode *vn)
{
    struct snode *n = node_of(vn);
    close_handle(n);
    kfree(n->list);
    if (n->sh->root == vn) /* the share was detached */
        share_free(n->sh);
    kfree(n);
}

static const struct vnode_ops smb_ops = {fs_lookup, fs_create, fs_unlink, fs_rename, fs_readdir, fs_lookup_nocase,
                                         fs_read, fs_write, fs_truncate, fs_stat, fs_release};

static int fs_mount(const char *source, struct vnode **root)
{
    UNUSED(source);
    if (!mounting)
        return E_INVAL;
    struct smb_info info = {true, 0, time_now()};
    struct snode *n = node_new(mounting, "", &info);
    if (!n)
        return E_NOMEM;
    mounting->root = &n->vn;
    *root = &n->vn;
    return 0;
}

static int fs_statfs(struct vnode *root, uint64_t *total, uint64_t *avail)
{
    struct share *s = node_of(root)->sh;
    return RETRY(s, smb_space(&s->c, total, avail));
}

static int fs_label(struct vnode *root, char *out, size_t cap)
{
    struct share *s = node_of(root)->sh;
    ksnprintf(out, cap, "%s on %s", s->name, s->host);
    return 0;
}

static const struct fs_type smb_fs = {"smb", "SMB network share", fs_mount, fs_statfs, fs_label};

/* ---- attaching ---- */

/* //host/share, \\host\share, smb://[user@]host/share; false when it is none of them */
static bool parse_unc(const char *s, char *host, size_t hcap, char *share, size_t scap, char *user, size_t ucap)
{
    if (!str_ncasecmp(s, "smb://", 6))
        s += 6;
    else if ((s[0] == '/' || s[0] == '\\') && (s[1] == '/' || s[1] == '\\'))
        s += 2;
    else
        return false;
    const char *at = strchr(s, '@'), *sep = s;
    while (*sep && *sep != '/' && *sep != '\\')
        sep++;
    if (at && at < sep) {
        size_t n = MIN((size_t)(at - s), ucap - 1);
        memcpy(user, s, n);
        user[n] = 0;
        s = at + 1;
    }
    size_t hn = (size_t)(sep - s);
    if (!hn || hn >= hcap)
        return false;
    memcpy(host, s, hn);
    host[hn] = 0;
    if (!*sep) {
        share[0] = 0;
        return true;
    }
    s = sep + 1;
    size_t i = 0;
    while (*s && *s != '/' && *s != '\\' && i + 1 < scap)
        share[i++] = *s++;
    share[i] = 0;
    return true;
}

static struct share *find_share(const char *what)
{
    for (int i = 0; i < MAX_SHARES; i++) {
        struct share *s = shares[i];
        if (s && (!strcmp(s->mount, what) || !str_casecmp(s->unc, what) || !strcmp(s->mount + 5, what)))
            return s;
    }
    return NULL;
}

/* attach //host/share at /mnt/<as or the share's name>; the error text in why */
static int attach(const char *host, const char *name, const char *user, const char *password, const char *domain,
                  const char *as, char *why, size_t wcap)
{
    char unc[200];
    ksnprintf(unc, sizeof(unc), "//%s/%s", host, name);
    if (find_share(unc)) {
        ksnprintf(why, wcap, "%s is already connected", unc);
        return E_BUSY;
    }
    int slot = 0;
    while (slot < MAX_SHARES && shares[slot])
        slot++;
    if (slot == MAX_SHARES) {
        str_copy(why, "too many network drives", wcap);
        return E_MFILE;
    }
    struct share *s = kzalloc(sizeof(*s));
    if (!s)
        return E_NOMEM;
    s->c.sock = -1;
    str_copy(s->unc, unc, sizeof(s->unc));
    str_copy(s->host, host, sizeof(s->host));
    str_copy(s->name, name, sizeof(s->name));
    str_copy(s->user, user, sizeof(s->user));
    str_copy(s->password, password, sizeof(s->password));
    str_copy(s->domain, domain, sizeof(s->domain));
    int err = smb_connect(&s->c, host, name, user, password, domain);
    if (err) {
        str_copy(why, s->c.error[0] ? s->c.error : err_str(err), wcap);
        kfree(s->c.buf);
        kfree(s);
        return err;
    }
    /* a mount point of its own under /mnt */
    char base[64];
    size_t bn = 0;
    for (const char *p = as && as[0] ? as : name; *p && bn + 1 < sizeof(base); p++)
        base[bn++] = *p == '/' || *p == '$' || *p == ' ' ? '_' : *p;
    base[bn] = 0;
    ksnprintf(s->mount, sizeof(s->mount), "/mnt/%s", base);
    for (int k = 2; vfs_exists(s->mount) && k < 100; k++)
        ksnprintf(s->mount, sizeof(s->mount), "/mnt/%s-%d", base, k);
    vfs_mkdirs(s->mount);
    shares[slot] = s;
    mounting = s;
    err = vfs_mount_type(&smb_fs, unc, s->mount);
    mounting = NULL;
    if (err) {
        ksnprintf(why, wcap, "%s: %s", s->mount, err_str(err));
        vfs_unlink(s->mount);
        share_free(s);
    }
    return err;
}

static int detach(struct share *s)
{
    char path[PATH_MAX_LEN];
    str_copy(path, s->mount, sizeof(path));
    int err = vfs_umount(path); /* the root's release ends the session */
    if (!err)
        vfs_unlink(path);
    return err;
}

/* ---- saved connections ---- */

struct saved {
    char unc[200], user[96], password[128], domain[64], as[64];
};

#define MAX_SAVED 16

static void hex_encode(const char *s, char *out, size_t cap)
{
    static const char digits[] = "0123456789abcdef";
    size_t o = 0;
    for (; *s && o + 3 <= cap; s++) {
        out[o++] = digits[(uint8_t)*s >> 4];
        out[o++] = digits[(uint8_t)*s & 15];
    }
    out[o] = 0;
}

static void hex_decode(const char *s, char *out, size_t cap)
{
    size_t o = 0;
    for (; s[0] && s[1] && o + 1 < cap; s += 2) {
        int hi = s[0] <= '9' ? s[0] - '0' : (s[0] | 32) - 'a' + 10;
        int lo = s[1] <= '9' ? s[1] - '0' : (s[1] | 32) - 'a' + 10;
        out[o++] = (char)(hi << 4 | lo);
    }
    out[o] = 0;
}

/* /etc/smb.conf: one line per drive, "unc user domain mount password" with the password in hex */
static int load_saved(struct saved *out, int max)
{
    char *data;
    size_t size;
    if (vfs_read_all(CONF, &data, &size))
        return 0;
    int n = 0;
    char *line = data;
    while (line && *line && n < max) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *f[5] = {0};
        int k = 0;
        for (char *p = line; *p && k < 5;) {
            while (*p == ' ')
                p++;
            if (!*p)
                break;
            f[k++] = p;
            while (*p && *p != ' ')
                p++;
            if (*p)
                *p++ = 0;
        }
        if (k >= 4 && line[0] != '#') {
            struct saved *s = &out[n++];
            memset(s, 0, sizeof(*s));
            str_copy(s->unc, f[0], sizeof(s->unc));
            str_copy(s->user, strcmp(f[1], "-") ? f[1] : "", sizeof(s->user));
            str_copy(s->domain, strcmp(f[2], "-") ? f[2] : "", sizeof(s->domain));
            str_copy(s->as, f[3], sizeof(s->as));
            if (f[4])
                hex_decode(f[4], s->password, sizeof(s->password));
        }
        line = next;
    }
    kfree(data);
    return n;
}

static void store_saved(const struct saved *list, int n)
{
    size_t cap = (size_t)n * 700 + 128, len = 0; /* the header line is longer than 64 */
    char *text = kmalloc(cap);
    if (!text)
        return;
    len += (size_t)ksnprintf(text, cap, "# network drives connected at login: unc user domain name password\n");
    for (int i = 0; i < n; i++) {
        char pw[260];
        hex_encode(list[i].password, pw, sizeof(pw));
        len += (size_t)ksnprintf(text + len, cap - len, "%s %s %s %s %s\n", list[i].unc,
                                 list[i].user[0] ? list[i].user : "-", list[i].domain[0] ? list[i].domain : "-",
                                 list[i].as, pw);
    }
    vfs_write_all(CONF, text, MIN(len, cap - 1));
    kfree(text);
}

static void save_share(const struct share *s)
{
    struct saved *list = kmalloc(sizeof(*list) * MAX_SAVED);
    if (!list)
        return;
    int n = load_saved(list, MAX_SAVED), i = 0;
    while (i < n && str_casecmp(list[i].unc, s->unc))
        i++;
    if (i == n && n < MAX_SAVED)
        n++;
    if (i < n) {
        memset(&list[i], 0, sizeof(list[i]));
        str_copy(list[i].unc, s->unc, sizeof(list[i].unc));
        str_copy(list[i].user, s->user, sizeof(list[i].user));
        str_copy(list[i].domain, s->domain, sizeof(list[i].domain));
        str_copy(list[i].password, s->password, sizeof(list[i].password));
        str_copy(list[i].as, s->mount + 5, sizeof(list[i].as));
        store_saved(list, n);
    }
    kfree(list);
}

static bool forget_saved(const char *what)
{
    struct saved *list = kmalloc(sizeof(*list) * MAX_SAVED);
    if (!list)
        return false;
    int n = load_saved(list, MAX_SAVED);
    bool found = false;
    for (int i = 0; i < n; i++)
        if (!str_casecmp(list[i].unc, what) || !strcmp(list[i].as, what) ||
            (!strncmp(what, "/mnt/", 5) && !strcmp(list[i].as, what + 5))) {
            list[i--] = list[--n];
            found = true;
        }
    if (found)
        store_saved(list, n);
    kfree(list);
    return found;
}

static int attach_saved(const struct saved *s, char *why, size_t wcap)
{
    char host[96], name[80], user[96] = "";
    if (!parse_unc(s->unc, host, sizeof(host), name, sizeof(name), user, sizeof(user)) || !name[0]) {
        str_copy(why, "not a share", wcap);
        return E_INVAL;
    }
    return attach(host, name, s->user, s->password, s->domain, s->as, why, wcap);
}

/* the saved drives that are not attached yet: tried once the network is up, then every few minutes */
static void tick(void)
{
    static uint64_t next;
    uint64_t now = hal_ticks_ms();
    if (now < next)
        return;
    next = now + 5 * 60000;
    uint32_t ip, mask;
    if (!net_interface_addr(0, &ip, &mask) || !ip) {
        next = now + 5000;
        return;
    }
    struct saved *list = kmalloc(sizeof(*list) * MAX_SAVED);
    if (!list)
        return;
    int n = load_saved(list, MAX_SAVED);
    for (int i = 0; i < n; i++) {
        if (find_share(list[i].unc))
            continue;
        char why[120];
        attach_saved(&list[i], why, sizeof(why));
    }
    kfree(list);
}

/* the shares a computer offers */
static int list_shares(const char *host, const char *user, const char *password, const char *domain,
                       struct share_entry *out, int max, char *why, size_t wcap)
{
    struct smb_conn c = {0};
    c.sock = -1;
    int err = smb_connect(&c, host, "IPC$", user, password, domain);
    if (!err)
        err = rpc_shares(&c, out, max);
    if (err < 0)
        str_copy(why, c.error[0] ? c.error : err_str(err), wcap);
    smb_logoff(&c);
    kfree(c.buf);
    return err;
}

#include "smb/window.h"

/* ---- the command ---- */

static void print_drives(struct shell *sh)
{
    int shown = 0;
    for (int i = 0; i < MAX_SHARES; i++)
        if (shares[i]) {
            sh_printf(sh, "%-20s %s%s%s\n", shares[i]->mount, shares[i]->unc, shares[i]->user[0] ? "  as " : "",
                      shares[i]->user);
            shown++;
        }
    struct saved *list = kmalloc(sizeof(*list) * MAX_SAVED);
    int n = list ? load_saved(list, MAX_SAVED) : 0;
    for (int i = 0; i < n; i++)
        if (!find_share(list[i].unc)) {
            sh_printf(sh, "%-20s %s  (saved, not connected)\n", list[i].as, list[i].unc);
            shown++;
        }
    kfree(list);
    if (!shown)
        sh_printf(sh, "no network drives\n");
}

static int print_shares(struct shell *sh, const char *host, const char *user, const char *password,
                        const char *domain)
{
    struct share_entry *e = kmalloc(sizeof(*e) * 64);
    if (!e)
        return 1;
    char why[120];
    int n = list_shares(host, user, password, domain, e, 64, why, sizeof(why));
    if (n < 0) {
        sh_error(sh, "smb", "%s", why);
        kfree(e);
        return 1;
    }
    for (int i = 0; i < n; i++) {
        uint32_t t = e[i].type & 0xffff;
        if (t == 3)
            continue; /* IPC$ */
        sh_printf(sh, "%-20s %-8s %s\n", e[i].name, t == 1 ? "printer" : "disk", e[i].remark);
    }
    kfree(e);
    return 0;
}

COMMAND(smb, "net", "network",
        "smb [connect //server/share [name] [--user u] [--password p] [--domain d] [--save] | disconnect <name> | "
        "shares //server [--user u] [--password p] | forget <name>]  (also: net use, net view)",
        "network drives: shared folders of Windows, macOS and NAS boxes under /mnt")
{
    char user[96] = "", password[128] = "", domain[64] = "", as[64] = "";
    bool save = false, windows = !strcmp(argv[0], "net");
    const char *pos[4] = {0};
    int np = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--user") && i + 1 < argc)
            str_copy(user, argv[++i], sizeof(user));
        else if (!strcmp(a, "--password") && i + 1 < argc)
            str_copy(password, argv[++i], sizeof(password));
        else if (!strcmp(a, "--domain") && i + 1 < argc)
            str_copy(domain, argv[++i], sizeof(domain));
        else if (!strcmp(a, "--save") || !str_casecmp(a, "/persistent:yes") || !str_casecmp(a, "/p:yes"))
            save = true;
        else if (!str_ncasecmp(a, "/user:", 6) || !str_ncasecmp(a, "/u:", 3))
            str_copy(user, strchr(a, ':') + 1, sizeof(user));
        else if (!str_casecmp(a, "/delete") || !str_casecmp(a, "/d"))
            pos[np < 4 ? np++ : 3] = "/delete";
        else if (!str_ncasecmp(a, "/persistent:", 12))
            ;
        else if (np < 4)
            pos[np++] = a;
    }
    /* DOMAIN\user */
    char *bs = strchr(user, '\\');
    if (bs) {
        *bs = 0;
        str_copy(domain, user, sizeof(domain));
        memmove(user, bs + 1, strlen(bs + 1) + 1);
    }
    const char *op = np ? pos[0] : "";
    int at = 1;
    if (windows) { /* net use [\\server\share [password]] | net use <name> /delete | net view \\server */
        if (!str_casecmp(op, "view") && np >= 2) {
            op = "shares";
        } else if (!str_casecmp(op, "use")) {
            if (np == 1)
                op = "";
            else if (np >= 3 && !strcmp(pos[np - 1], "/delete"))
                op = "disconnect";
            else {
                op = "connect";
                if (np >= 3 && pos[2][0] != '/' && pos[2][0] != '\\' && !strchr(pos[2], ':'))
                    str_copy(password, pos[2], sizeof(password));
                if (np >= 2 && strchr(pos[1], ':') && !strchr(pos[1], '/') && !strchr(pos[1], '\\') && np >= 3) {
                    at = 2; /* net use Z: \\server\share */
                    if (np >= 4)
                        str_copy(password, pos[3], sizeof(password));
                    else
                        password[0] = password[0] ? password[0] : 0;
                }
            }
        } else {
            return command_usage(sh, command_find("smb"));
        }
    }
    if (!op[0]) {
        print_drives(sh);
        return 0;
    }
    char host[96], name[80], why[120];
    if (!strcmp(op, "connect") && np > at) {
        const char *target = pos[at];
        if (!parse_unc(target, host, sizeof(host), name, sizeof(name), user, sizeof(user)) || !name[0]) {
            sh_error(sh, "smb", "%s: write it as //server/share", target);
            return 1;
        }
        if (!windows && np > at + 1)
            str_copy(as, pos[at + 1], sizeof(as));
        int err = attach(host, name, user, password, domain, as, why, sizeof(why));
        if (err) {
            sh_error(sh, "smb", "%s", why);
            return 1;
        }
        struct share *s = find_share(name);
        for (int i = 0; i < MAX_SHARES && !s; i++)
            s = shares[i];
        char unc[200];
        ksnprintf(unc, sizeof(unc), "//%s/%s", host, name);
        s = find_share(unc);
        if (s && save)
            save_share(s);
        sh_printf(sh, "%s is at %s\n", unc, s ? s->mount : "?");
        return 0;
    }
    if (!strcmp(op, "disconnect") && np >= 2) {
        const char *what = pos[1];
        char unc[200];
        if (parse_unc(what, host, sizeof(host), name, sizeof(name), user, sizeof(user))) {
            ksnprintf(unc, sizeof(unc), "//%s/%s", host, name);
            what = unc;
        }
        struct share *s = find_share(what);
        if (!s) {
            sh_error(sh, "smb", "%s is not connected", pos[1]);
            return 1;
        }
        int err = detach(s);
        if (err) {
            sh_error(sh, "smb", "%s: %s", pos[1], err_str(err));
            return 1;
        }
        if (windows)
            forget_saved(what);
        sh_printf(sh, "disconnected\n");
        return 0;
    }
    if (!strcmp(op, "forget") && np >= 2) {
        if (!forget_saved(pos[1])) {
            sh_error(sh, "smb", "%s is not saved", pos[1]);
            return 1;
        }
        return 0;
    }
    if (!strcmp(op, "shares") && np >= 2) {
        if (!parse_unc(pos[1], host, sizeof(host), name, sizeof(name), user, sizeof(user))) {
            str_copy(host, pos[1], sizeof(host)); /* a bare name */
        }
        return print_shares(sh, host, user, password, domain);
    }
    return command_usage(sh, command_find("smb"));
}

static const struct command *const commands[] = {&cmddef_smb};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL, NULL};
GUI_APP_FULL(&smb_app, tick, &ext);
