/* exFAT (USB drives, SD cards) and NTFS (Windows disks), read and written; NTFS only when Windows shut it down
   cleanly (see "NTFS writing"). 64-bit kernel only (size). */
#ifdef __x86_64__
#include <synth/block.h>
#include <synth/codepage.h>
#include <synth/error.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/vfs.h>

#define SS 512u
#define LIST_LIMIT (64u << 20)

/* ---- shared: byte-addressed volume reads, names, directory listings ---- */

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static int vread(struct blockdev *dev, uint64_t off, void *buf, size_t n)
{
    uint8_t *o = buf, tmp[SS];
    while (n) {
        uint64_t lba = off / SS;
        uint32_t in = (uint32_t)(off % SS);
        if (lba >= dev->sectors)
            return E_IO;
        if (!in && n >= SS) {
            uint32_t cnt = (uint32_t)MIN(n / SS, (size_t)256);
            cnt = (uint32_t)MIN((uint64_t)cnt, dev->sectors - lba);
            int err = block_read(dev, (uint32_t)lba, cnt, o);
            if (err)
                return err;
            o += cnt * SS;
            off += cnt * SS;
            n -= cnt * SS;
            continue;
        }
        int err = block_read(dev, (uint32_t)lba, 1, tmp);
        if (err)
            return err;
        size_t k = MIN(n, (size_t)(SS - in));
        memcpy(o, tmp + in, k);
        o += k;
        off += k;
        n -= k;
    }
    return 0;
}

/* UTF-16LE to UTF-8 */
static void name16(const uint8_t *p, int chars, char *out, size_t cap)
{
    size_t n = 0;
    for (int i = 0; i < chars; i++) {
        uint32_t c = le16(p + i * 2);
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < chars) {
            uint32_t lo = le16(p + i * 2 + 2);
            if (lo >= 0xdc00 && lo < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                i++;
            }
        }
        char u[4];
        size_t k = utf8_encode(c ? c : '_', u);
        if (n + k >= cap)
            break;
        memcpy(out + n, u, k);
        n += k;
    }
    out[n] = 0;
}

struct item {
    uint32_t name; /* offset in the pool */
    uint8_t type, flags;
    uint32_t mtime;
    uint64_t key, size, valid;
    uint64_t entry; /* exFAT: where the entry set starts in the directory */
};

struct listing {
    struct item *items;
    uint32_t count, cap;
    char *pool;
    uint32_t used, room;
};

static bool add(struct listing *l, const char *name, const struct item *it)
{
    size_t len = strlen(name) + 1;
    if (!name[0] || (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))))
        return true;
    if (l->count == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2 : 32;
        struct item *n = krealloc(l->items, cap * sizeof(*n));
        if (!n)
            return false;
        l->items = n;
        l->cap = cap;
    }
    if (l->used + len > l->room) {
        uint32_t room = MAX(l->room * 2, 4096u);
        while (room < l->used + len)
            room *= 2;
        char *p = krealloc(l->pool, room);
        if (!p)
            return false;
        l->pool = p;
        l->room = room;
    }
    memcpy(l->pool + l->used, name, len);
    l->items[l->count] = *it;
    l->items[l->count++].name = l->used;
    l->used += (uint32_t)len;
    return true;
}

static void listing_free(struct listing *l)
{
    if (l) {
        kfree(l->items);
        kfree(l->pool);
        kfree(l);
    }
}

static bool same_name(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y)
            return false;
    }
    return *a == *b;
}

struct fvol;
struct fnode;

struct fs_impl {
    int (*list)(struct fnode *dir, struct listing *out);
    int (*open)(struct fnode *f);
    long (*read)(struct fnode *f, uint64_t off, uint8_t *buf, size_t n);
    void (*drop)(struct fnode *f);
    /* writing (exFAT only) */
    int (*create)(struct fnode *dir, const char *name, int type, struct fnode **out);
    int (*unlink)(struct fnode *dir, const char *name);
    int (*rename)(struct fnode *odir, const char *oname, struct fnode *ndir, const char *nname);
    long (*write)(struct fnode *f, uint64_t off, const uint8_t *buf, size_t n);
    int (*truncate)(struct fnode *f, uint64_t size);
    void (*close)(struct fnode *f); /* after the last use */
};

struct fvol {
    struct blockdev *dev;
    const struct fs_impl *impl;
    uint32_t cluster;   /* bytes */
    uint64_t total, free;
    bool free_known;
    char label[64];
    /* exFAT */
    uint64_t fat_off, heap_off;
    uint32_t clusters, root, bitmap_first;
    uint64_t bitmap_len;
    uint64_t fat_lba;
    uint8_t fat_cache[SS];
    bool fat_valid;
    uint32_t upcase_first;
    uint64_t upcase_len;
    uint8_t fats, percent_in_use;
    uint32_t sector_size;
    uint8_t *bitmap;   /* the allocation bitmap, once something is written */
    uint16_t *upcase;  /* 65536 entries, for the name hashes */
    uint32_t hint;     /* where to look for a free cluster */
    uint32_t gen;      /* changes with every write to a directory */
    /* NTFS */
    uint32_t record, index, sector;
    struct run *mft;
    uint32_t mft_runs;
    uint8_t nt_state;      /* writing: 0 not tried yet, 1 allowed, 2 refused */
    struct run *bm, *mbm;  /* $Bitmap and the $MFT bitmap */
    uint32_t bm_runs, mbm_runs;
    uint64_t bm_bytes, mbm_bytes, mft_records, lcn_hint;
};

struct fnode {
    struct vnode vn;
    struct fvol *v;
    uint64_t key, size, valid;
    uint32_t mtime;
    uint8_t flags;
    bool opened;
    struct listing *list;
    uint32_t list_gen;
    /* exFAT: the entry set (none for the root) and the directory it is in */
    bool has_entry;
    uint64_t entry;
    uint64_t dir_key, dir_size;
    uint8_t dir_flags;
    uint64_t walk_i, walk_c; /* exFAT: the last cluster reached in a chain */
    void *data;              /* NTFS: resident bytes or runs */
    uint32_t runs;
    bool resident, unreadable;
    bool dirty; /* NTFS: written since its directory entry was brought up to date */
};

static const struct vnode_ops fops;

static struct fnode *fnode(struct vnode *vn)
{
    return vn->priv;
}

static struct fnode *node_make(struct fvol *v, struct mount *m, const struct item *it)
{
    struct fnode *n = kzalloc(sizeof(*n));
    if (!n)
        return NULL;
    n->vn.ops = &fops;
    n->vn.type = it->type;
    n->vn.mount = m;
    n->vn.refs = 1;
    n->vn.priv = n;
    n->v = v;
    n->key = it->key;
    n->size = it->size;
    n->valid = it->valid;
    n->mtime = it->mtime;
    n->flags = it->flags;
    return n;
}

static int listed(struct fnode *d)
{
    if (d->list && d->list_gen == d->v->gen)
        return 0;
    listing_free(d->list);
    d->list = NULL;
    struct listing *l = kzalloc(sizeof(*l));
    if (!l)
        return E_NOMEM;
    int err = d->v->impl->list(d, l);
    if (err) {
        listing_free(l);
        return err;
    }
    d->list = l;
    d->list_gen = d->v->gen;
    return 0;
}

static const struct item *find(struct fnode *d, const char *name, int *err)
{
    *err = listed(d);
    if (*err)
        return NULL;
    for (uint32_t i = 0; i < d->list->count; i++)
        if (same_name(d->list->pool + d->list->items[i].name, name))
            return &d->list->items[i];
    *err = E_NOENT;
    return NULL;
}

static int f_lookup(struct vnode *dir, const char *name, struct vnode **out)
{
    struct fnode *d = fnode(dir);
    int err;
    const struct item *it = find(d, name, &err);
    if (!it)
        return err;
    struct fnode *n = node_make(d->v, dir->mount, it);
    if (!n)
        return E_NOMEM;
    n->has_entry = true;
    n->entry = it->entry;
    n->dir_key = d->key;
    n->dir_size = d->size;
    n->dir_flags = d->flags;
    *out = &n->vn;
    return 0;
}

static int f_lookup_nocase(struct vnode *dir, const char *name, char *real, size_t cap)
{
    struct fnode *d = fnode(dir);
    int err;
    const struct item *it = find(d, name, &err);
    if (it)
        str_copy(real, d->list->pool + it->name, cap);
    return it ? 0 : err;
}

static int f_readdir(struct vnode *dir, uint32_t index, struct vfs_dirent *out)
{
    struct fnode *d = fnode(dir);
    int err = listed(d);
    if (err)
        return err;
    if (index >= d->list->count)
        return E_NOENT;
    const struct item *it = &d->list->items[index];
    str_copy(out->name, d->list->pool + it->name, sizeof(out->name));
    out->type = it->type;
    out->size = it->type == VN_DIR ? 0 : (uint32_t)MIN(it->size, (uint64_t)0xffffffffu);
    return 0;
}

static int opened(struct fnode *f)
{
    if (f->opened || !f->v->impl->open)
        return 0;
    int err = f->v->impl->open(f);
    if (!err)
        f->opened = true;
    return err;
}

static long f_read(struct vnode *vn, uint32_t off, void *buf, size_t n)
{
    struct fnode *f = fnode(vn);
    if (vn->type != VN_FILE)
        return E_ISDIR;
    int err = opened(f);
    if (err)
        return err;
    if (off >= f->size)
        return 0;
    n = (size_t)MIN((uint64_t)n, f->size - off);
    size_t real = off >= f->valid ? 0 : (size_t)MIN((uint64_t)n, f->valid - off);
    long got = real ? f->v->impl->read(f, off, buf, real) : 0;
    if (got < 0)
        return got;
    if ((size_t)got == real && real < n) {
        memset((uint8_t *)buf + real, 0, n - real);
        got = (long)n;
    }
    return got;
}

static int f_stat(struct vnode *vn, struct vstat *st)
{
    struct fnode *f = fnode(vn);
    if (vn->type == VN_FILE)
        opened(f);
    st->size = vn->type == VN_DIR ? 0 : (uint32_t)MIN(f->size, (uint64_t)0xffffffffu);
    st->mtime = f->mtime;
    st->inode = (uint32_t)f->key;
    return 0;
}

static void f_release(struct vnode *vn)
{
    struct fnode *f = fnode(vn);
    listing_free(f->list);
    if (f->v->impl->close)
        f->v->impl->close(f);
    if (f->v->impl->drop)
        f->v->impl->drop(f);
    kfree(f);
}

static int f_create(struct vnode *dir, const char *name, int type, struct vnode **out)
{
    struct fnode *d = fnode(dir), *n;
    if (!d->v->impl->create)
        return E_PERM;
    int err = d->v->impl->create(d, name, type, &n);
    if (err)
        return err;
    n->vn.mount = dir->mount;
    *out = &n->vn;
    return 0;
}

static int f_unlink(struct vnode *dir, const char *name)
{
    struct fnode *d = fnode(dir);
    return d->v->impl->unlink ? d->v->impl->unlink(d, name) : E_PERM;
}

static int f_rename(struct vnode *odir, const char *oname, struct vnode *ndir, const char *nname)
{
    struct fnode *o = fnode(odir);
    return o->v->impl->rename ? o->v->impl->rename(o, oname, fnode(ndir), nname) : E_PERM;
}

static long f_write(struct vnode *vn, uint32_t off, const void *buf, size_t n)
{
    struct fnode *f = fnode(vn);
    if (vn->type != VN_FILE)
        return E_ISDIR;
    return f->v->impl->write ? f->v->impl->write(f, off, buf, n) : E_PERM;
}

static int f_truncate(struct vnode *vn, uint32_t size)
{
    struct fnode *f = fnode(vn);
    return f->v->impl->truncate ? f->v->impl->truncate(f, size) : E_PERM;
}

static const struct vnode_ops fops = {
    .lookup = f_lookup,
    .create = f_create,
    .unlink = f_unlink,
    .rename = f_rename,
    .readdir = f_readdir,
    .lookup_nocase = f_lookup_nocase,
    .read = f_read,
    .write = f_write,
    .truncate = f_truncate,
    .stat = f_stat,
    .release = f_release,
};

static int mount_with(const char *source, struct vnode **root, struct fvol *(*open)(struct blockdev *dev),
                      const struct item *top, const char *what)
{
    struct blockdev *dev = source ? block_find(source) : NULL;
    if (!dev)
        return E_NOENT;
    struct fvol *v = open(dev);
    if (!v)
        return E_INVAL;
    struct item it = *top;
    if (!it.key)
        it.key = v->root;
    struct fnode *n = node_make(v, NULL, &it);
    if (!n) {
        kfree(v);
        return E_NOMEM;
    }
    *root = &n->vn;
    klog("%s: %s, clusters of %u bytes, %s", what, dev->name, (unsigned)v->cluster,
         v->impl->write ? "read-write" : "read-only");
    return 0;
}

static int label_of(struct vnode *root, char *out, size_t cap)
{
    str_copy(out, fnode(root)->v->label, cap);
    return 0;
}

static uint32_t bits_clear(const uint8_t *p, size_t n)
{
    uint32_t c = 0;
    for (size_t i = 0; i < n; i++)
        for (uint8_t b = (uint8_t)~p[i]; b; b &= (uint8_t)(b - 1))
            c++;
    return c;
}

/* ---- exFAT ---- */

static uint64_t cluster_at(struct fvol *v, uint64_t c)
{
    return v->heap_off + (c - 2) * v->cluster;
}

static int fat_next(struct fvol *v, uint64_t c, uint64_t *next)
{
    uint64_t off = v->fat_off + c * 4, lba = off / SS;
    if (!v->fat_valid || v->fat_lba != lba) {
        int err = vread(v->dev, lba * SS, v->fat_cache, SS);
        if (err)
            return err;
        v->fat_lba = lba;
        v->fat_valid = true;
    }
    *next = le32(v->fat_cache + off % SS);
    return 0;
}

static bool good(struct fvol *v, uint64_t c)
{
    return c >= 2 && c < (uint64_t)v->clusters + 2;
}

/* the cluster holding byte `off` of a stream, and how many clusters run on contiguously from it (at most `want`) */
static int ex_map(struct fnode *f, uint64_t first, bool contiguous, uint64_t off, uint64_t want, uint64_t *c,
                  uint64_t *run)
{
    struct fvol *v = f->v;
    uint64_t i = off / v->cluster;
    if (contiguous) {
        *c = first + i;
        *run = want;
        return good(v, *c) ? 0 : E_IO;
    }
    uint64_t at = first, k = 0;
    if (f->walk_c && f->walk_i <= i) {
        at = f->walk_c;
        k = f->walk_i;
    }
    while (k < i) {
        if (!good(v, at))
            return E_IO;
        int err = fat_next(v, at, &at);
        if (err)
            return err;
        k++;
    }
    if (!good(v, at))
        return E_IO;
    f->walk_i = i;
    f->walk_c = at;
    *c = at;
    *run = 1;
    uint64_t cur = at, nx;
    while (*run < want && !fat_next(v, cur, &nx) && nx == cur + 1) {
        cur = nx;
        (*run)++;
    }
    return 0;
}

static long ex_read_stream(struct fnode *f, uint64_t first, bool contiguous, uint64_t off, uint8_t *buf, size_t n)
{
    struct fvol *v = f->v;
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, in = pos % v->cluster, c, run;
        uint64_t want = (in + (n - done) + v->cluster - 1) / v->cluster;
        int err = ex_map(f, first, contiguous, pos, want, &c, &run);
        if (err)
            return done ? (long)done : err;
        size_t k = (size_t)MIN((uint64_t)(n - done), run * v->cluster - in);
        err = vread(v->dev, cluster_at(v, c) + in, buf + done, k);
        if (err)
            return done ? (long)done : err;
        done += k;
    }
    return (long)done;
}

static long ex_read(struct fnode *f, uint64_t off, uint8_t *buf, size_t n)
{
    return ex_read_stream(f, f->key, f->flags & 2, off, buf, n);
}

static uint32_t ex_time(uint32_t t)
{
    struct rtc_time r = {
        .year = (uint16_t)(1980 + (t >> 25)),
        .month = (uint8_t)MAX((t >> 21) & 15, 1u),
        .day = (uint8_t)MAX((t >> 16) & 31, 1u),
        .hour = (uint8_t)((t >> 11) & 31),
        .minute = (uint8_t)((t >> 5) & 63),
        .second = (uint8_t)((t & 31) * 2),
    };
    return time_from_rtc(&r);
}

/* a directory's raw entries: the root follows its chain, other directories have a known length */
static int ex_dir_bytes(struct fnode *d, uint8_t **out, size_t *len)
{
    struct fvol *v = d->v;
    uint64_t size = d->size;
    if (!size) {
        uint64_t c = d->key;
        while (good(v, c) && size < LIST_LIMIT) {
            size += v->cluster;
            int err = fat_next(v, c, &c);
            if (err)
                return err;
        }
    }
    if (!size || size > LIST_LIMIT)
        return E_IO;
    uint8_t *b = kmalloc((size_t)size);
    if (!b)
        return E_NOMEM;
    long got = ex_read_stream(d, d->key, d->flags & 2, 0, b, (size_t)size);
    if (got < 0) {
        kfree(b);
        return (int)got;
    }
    *out = b;
    *len = (size_t)got;
    return 0;
}

static int ex_list(struct fnode *d, struct listing *l)
{
    uint8_t *b;
    size_t len;
    int err = ex_dir_bytes(d, &b, &len);
    if (err)
        return err;
    for (size_t i = 0; i + 32 <= len; i += 32) {
        const uint8_t *e = b + i;
        if (!e[0])
            break;
        if (e[0] != 0x85)
            continue;
        int count = e[1];
        if (count < 2 || i + 32 * (size_t)(count + 1) > len || b[i + 32] != 0xc0)
            continue;
        const uint8_t *s = e + 32;
        int chars = s[3];
        uint8_t wide[255 * 2];
        int got = 0;
        for (int k = 2; k <= count && got < chars; k++) {
            const uint8_t *nm = e + 32 * k;
            if (nm[0] != 0xc1)
                break;
            int take = MIN(15, chars - got);
            memcpy(wide + got * 2, nm + 2, (size_t)take * 2);
            got += take;
        }
        char name[NAME_MAX_LEN];
        name16(wide, got, name, sizeof(name));
        struct item it = {
            .type = (le16(e + 4) & 0x10) ? VN_DIR : VN_FILE,
            .flags = s[1],
            .mtime = ex_time(le32(e + 12)),
            .key = le32(s + 20),
            .size = le64(s + 24),
            .valid = le64(s + 8),
            .entry = i,
        };
        if (!add(l, name, &it)) {
            kfree(b);
            return E_NOMEM;
        }
        i += 32 * (size_t)count;
    }
    kfree(b);
    return 0;
}

/* ---- exFAT writing: clusters from the allocation bitmap, files contiguous while they can be (NoFatChain) and
   chained in the FAT once they cannot, entry sets with their checksum and the name hash of the up-case table ---- */

#define EX_EOF 0xffffffffu
#define EX_ALLOC 1u     /* stream flags: AllocationPossible */
#define EX_NO_CHAIN 2u  /* NoFatChain */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static int vwrite(struct blockdev *dev, uint64_t off, const void *buf, size_t n)
{
    const uint8_t *in = buf;
    uint8_t tmp[SS];
    while (n) {
        uint64_t lba = off / SS;
        uint32_t at = (uint32_t)(off % SS);
        if (lba >= dev->sectors)
            return E_IO;
        if (!at && n >= SS) {
            uint32_t cnt = (uint32_t)MIN((uint64_t)MIN(n / SS, (size_t)256), dev->sectors - lba);
            int err = block_write(dev, (uint32_t)lba, cnt, in);
            if (err)
                return err;
            in += cnt * SS;
            off += cnt * SS;
            n -= cnt * SS;
            continue;
        }
        size_t k = MIN(n, (size_t)(SS - at));
        int err = block_read(dev, (uint32_t)lba, 1, tmp);
        if (err)
            return err;
        memcpy(tmp + at, in, k);
        if ((err = block_write(dev, (uint32_t)lba, 1, tmp)))
            return err;
        in += k;
        off += k;
        n -= k;
    }
    return 0;
}

static long ex_write_stream(struct fnode *f, uint64_t first, bool contiguous, uint64_t off, const uint8_t *buf,
                            size_t n)
{
    struct fvol *v = f->v;
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, in = pos % v->cluster, c, run;
        uint64_t want = (in + (n - done) + v->cluster - 1) / v->cluster;
        int err = ex_map(f, first, contiguous, pos, want, &c, &run);
        if (err)
            return err;
        size_t k = (size_t)MIN((uint64_t)(n - done), run * v->cluster - in);
        if ((err = vwrite(v->dev, cluster_at(v, c) + in, buf + done, k)))
            return err;
        done += k;
    }
    return (long)done;
}

static int fat_set(struct fvol *v, uint64_t c, uint32_t value)
{
    uint8_t b[4];
    put32(b, value);
    uint64_t off = v->fat_off + c * 4;
    if (v->fat_valid && v->fat_lba == off / SS)
        memcpy(v->fat_cache + off % SS, b, 4);
    return vwrite(v->dev, off, b, 4);
}

/* the up-case table, unpacked (a run of identities is 0xffff and its length); ASCII rules without one */
static uint16_t upcase(struct fvol *v, uint16_t c)
{
    if (v->upcase)
        return v->upcase[c];
    return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32) : c;
}

static void upcase_load(struct fvol *v)
{
    if (v->upcase || !v->upcase_first || v->upcase_len < 2 || v->upcase_len > 0x40000)
        return;
    uint8_t *raw = kmalloc((size_t)v->upcase_len);
    uint16_t *t = kmalloc(65536 * sizeof(*t));
    struct fnode tmp = {.v = v};
    if (raw && t && ex_read_stream(&tmp, v->upcase_first, false, 0, raw, (size_t)v->upcase_len) ==
                        (long)v->upcase_len) {
        uint32_t c = 0;
        for (size_t i = 0; i + 1 < v->upcase_len && c < 65536; i += 2) {
            uint16_t u = le16(raw + i);
            if (u == 0xffff && i + 3 < v->upcase_len) {
                for (uint32_t k = le16(raw + i + 2); k-- && c < 65536; c++)
                    t[c] = (uint16_t)c;
                i += 2;
            } else {
                t[c++] = u;
            }
        }
        for (; c < 65536; c++)
            t[c] = (uint16_t)c;
        v->upcase = t;
        t = NULL;
    }
    kfree(t);
    kfree(raw);
}

/* the bitmap in memory; false when the volume cannot be written (no bitmap, or TexFAT's two FATs) */
static bool ex_writable(struct fvol *v)
{
    if (v->bitmap)
        return true;
    if (v->fats != 1 || !v->bitmap_first || v->bitmap_len < (v->clusters + 7u) / 8 || v->bitmap_len > LIST_LIMIT)
        return false;
    uint8_t *b = kmalloc((size_t)v->bitmap_len);
    struct fnode tmp = {.v = v};
    if (!b || ex_read_stream(&tmp, v->bitmap_first, false, 0, b, (size_t)v->bitmap_len) != (long)v->bitmap_len) {
        kfree(b);
        return false;
    }
    v->bitmap = b;
    uint32_t used = 0;
    for (uint32_t c = 0; c < v->clusters; c++)
        used += b[c / 8] >> (c % 8) & 1;
    v->free = (uint64_t)(v->clusters - used) * v->cluster;
    v->free_known = true;
    upcase_load(v);
    if (v->percent_in_use != 0xff) { /* "not known": the count would have to follow every change */
        uint8_t ff = 0xff;
        vwrite(v->dev, 112, &ff, 1);
        vwrite(v->dev, 12ull * v->sector_size + 112, &ff, 1);
        v->percent_in_use = 0xff;
    }
    return true;
}

static int bitmap_put(struct fvol *v, uint64_t c, bool used)
{
    uint32_t bit = (uint32_t)(c - 2);
    uint8_t *byte = &v->bitmap[bit / 8], mask = (uint8_t)(1u << (bit % 8));
    if (!!(*byte & mask) == used)
        return 0;
    *byte = used ? (uint8_t)(*byte | mask) : (uint8_t)(*byte & ~mask);
    v->free = used ? v->free - v->cluster : v->free + v->cluster;
    struct fnode tmp = {.v = v};
    long put = ex_write_stream(&tmp, v->bitmap_first, false, bit / 8, byte, 1);
    return put < 0 ? (int)put : 0;
}

/* a free cluster, near `near` when it can be; 0 when the volume is full */
static uint64_t cluster_alloc(struct fvol *v, uint64_t near)
{
    uint32_t start = good(v, near) ? (uint32_t)(near - 2) : v->hint;
    for (uint32_t k = 0; k < v->clusters; k++) {
        uint32_t bit = (start + k) % v->clusters;
        if (!(v->bitmap[bit / 8] >> (bit % 8) & 1)) {
            if (bitmap_put(v, bit + 2u, true))
                return 0;
            v->hint = bit + 1;
            return bit + 2u;
        }
    }
    return 0;
}

/* the last cluster of a stream of `count` clusters */
static int last_cluster(struct fnode *f, uint64_t first, bool contiguous, uint64_t count, uint64_t *out)
{
    uint64_t run;
    return ex_map(f, first, contiguous, (count - 1) * f->v->cluster, 1, out, &run);
}

/* grows a stream (first, flags) of `have` clusters to `need`; new clusters are zeroed when `zero` */
static int stream_grow(struct fnode *f, uint64_t *first, uint8_t *flags, uint64_t have, uint64_t need, bool zero)
{
    struct fvol *v = f->v;
    static const uint8_t zeros[SS];
    uint64_t last = 0;
    if (have) {
        int err = last_cluster(f, *first, *flags & EX_NO_CHAIN, have, &last);
        if (err)
            return err;
    }
    for (; have < need; have++) {
        uint64_t c = cluster_alloc(v, last ? last + 1 : 0);
        if (!c)
            return E_NOSPC;
        if (!have) {
            *first = c;
            *flags = EX_ALLOC | EX_NO_CHAIN;
        } else if ((*flags & EX_NO_CHAIN) && c != last + 1) {
            /* no longer contiguous: the clusters so far go into the FAT as a chain */
            for (uint64_t k = *first; k < last; k++)
                if (fat_set(v, k, (uint32_t)(k + 1)))
                    return E_IO;
            *flags = EX_ALLOC;
        }
        if (!(*flags & EX_NO_CHAIN)) {
            if ((have && fat_set(v, last, (uint32_t)c)) || fat_set(v, c, EX_EOF))
                return E_IO;
        }
        for (uint32_t k = 0; zero && k < v->cluster; k += SS)
            if (vwrite(v->dev, cluster_at(v, c) + k, zeros, SS))
                return E_IO;
        last = c;
    }
    return 0;
}

/* frees the clusters of a stream from cluster index `keep` on */
static int stream_free(struct fnode *f, uint64_t first, bool contiguous, uint64_t count, uint64_t keep)
{
    struct fvol *v = f->v;
    uint64_t c = first;
    for (uint64_t i = 0; i < count && good(v, c); i++) {
        uint64_t next = c + 1;
        if (!contiguous && fat_next(v, c, &next))
            return E_IO;
        if (i >= keep && bitmap_put(v, c, false))
            return E_IO;
        if (i + 1 == keep && !contiguous && fat_set(v, c, EX_EOF))
            return E_IO;
        c = next;
    }
    f->walk_c = f->walk_i = 0;
    return 0;
}

static uint16_t set_checksum(const uint8_t *set, int bytes)
{
    uint16_t sum = 0;
    for (int i = 0; i < bytes; i++)
        if (i != 2 && i != 3)
            sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + set[i]);
    return sum;
}

static uint32_t ex_now(void)
{
    struct rtc_time t;
    time_local(&t);
    return (uint32_t)(t.year - 1980) << 25 | (uint32_t)t.month << 21 | (uint32_t)t.day << 16 |
           (uint32_t)t.hour << 11 | (uint32_t)t.minute << 5 | (uint32_t)t.second / 2;
}

/* UTF-8 to UTF-16; the number of units, or -1 for a name exFAT does not take */
static int name_units(const char *name, uint16_t *out)
{
    int n = 0;
    for (const uint8_t *p = (const uint8_t *)name; *p;) {
        uint32_t c = *p++;
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (more)
            c &= 0x3fu >> more;
        for (; more; more--) {
            if ((*p & 0xc0) != 0x80)
                return -1;
            c = c << 6 | (*p++ & 0x3fu);
        }
        if (c < 0x20 || strchr("\"*/:<>?\\|", (int)c) || c > 0x10ffff)
            return -1;
        if (c >= 0x10000) {
            if (n + 2 > 255)
                return -1;
            out[n++] = (uint16_t)(0xd800 + ((c - 0x10000) >> 10));
            out[n++] = (uint16_t)(0xdc00 + ((c - 0x10000) & 0x3ff));
        } else {
            if (n + 1 > 255)
                return -1;
            out[n++] = (uint16_t)c;
        }
    }
    return n && !(n == 1 && out[0] == '.') && !(n == 2 && out[0] == '.' && out[1] == '.') ? n : -1;
}

/* a whole entry set: file entry (attributes, times), stream extension, names; `stream` gives the allocation */
static int make_set(struct fvol *v, uint8_t *set, const uint16_t *units, int n, uint16_t attr, const uint8_t *file,
                    const uint8_t *stream)
{
    int names = (n + 14) / 15, count = 2 + names;
    memset(set, 0, (size_t)count * 32);
    if (file)
        memcpy(set, file, 32);
    set[0] = 0x85;
    set[1] = (uint8_t)(count - 1);
    if (!file) {
        uint32_t now = ex_now();
        put16(set + 4, attr);
        put32(set + 8, now);
        put32(set + 12, now);
        put32(set + 16, now);
    }
    uint8_t *s = set + 32;
    if (stream)
        memcpy(s, stream, 32);
    s[0] = 0xc0;
    s[3] = (uint8_t)n;
    uint16_t hash = 0;
    for (int i = 0; i < n; i++) {
        uint16_t u = upcase(v, units[i]);
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (u & 0xff));
        hash = (uint16_t)(((hash & 1) ? 0x8000 : 0) + (hash >> 1) + (u >> 8));
    }
    put16(s + 4, hash);
    for (int k = 0; k < names; k++) {
        uint8_t *e = set + 64 + 32 * k;
        e[0] = 0xc1;
        for (int i = 0; i < 15 && k * 15 + i < n; i++)
            put16(e + 2 + 2 * i, units[k * 15 + i]);
    }
    put16(set + 2, set_checksum(set, count * 32));
    return count;
}

/* the directory a node is in, as a node of its own for reading and writing its entries */
static void dir_of(const struct fnode *f, struct fnode *d)
{
    memset(d, 0, sizeof(*d));
    d->v = f->v;
    d->key = f->dir_key;
    d->size = f->dir_size;
    d->flags = f->dir_flags;
}

static long dir_rw(struct fnode *d, uint64_t off, void *buf, size_t n, bool write)
{
    bool contiguous = d->size && (d->flags & EX_NO_CHAIN);
    return write ? ex_write_stream(d, d->key, contiguous, off, buf, n)
                 : ex_read_stream(d, d->key, contiguous, off, buf, n);
}

/* the stream extension of a node written back: size, allocation, modification time */
static int ex_update(struct fnode *f, bool touch)
{
    if (!f->has_entry)
        return 0;
    struct fnode d;
    dir_of(f, &d);
    uint8_t set[19 * 32];
    if (dir_rw(&d, f->entry, set, 64, false) != 64 || set[0] != 0x85 || set[1] < 2 || set[1] > 18)
        return E_IO;
    int bytes = (set[1] + 1) * 32;
    if (dir_rw(&d, f->entry, set, (size_t)bytes, false) != bytes)
        return E_IO;
    uint8_t *s = set + 32;
    s[1] = f->flags;
    put64(s + 8, f->valid);
    put32(s + 20, (uint32_t)f->key);
    put64(s + 24, f->size);
    if (touch) {
        put32(set + 12, ex_now());
        put32(set + 16, ex_now());
        set[21] = 0;
        f->mtime = ex_time(le32(set + 12));
    }
    put16(set + 2, set_checksum(set, bytes));
    return dir_rw(&d, f->entry, set, (size_t)bytes, true) == bytes ? 0 : E_IO;
}

/* a place for `count` entries in a directory, growing it by a cluster when it is full */
static int dir_slot(struct fnode *dir, int count, uint64_t *where)
{
    struct fvol *v = dir->v;
    uint8_t *b;
    size_t len;
    int err = ex_dir_bytes(dir, &b, &len);
    if (err)
        return err;
    size_t run = 0;
    for (size_t i = 0; i + 32 <= len; i += 32) {
        run = b[i] & 0x80 ? 0 : run + 1;
        if (run == (size_t)count) {
            *where = i + 32 - run * 32;
            kfree(b);
            return 0;
        }
    }
    kfree(b);
    /* the free entries at the end, if any, go on into the new cluster */
    uint64_t have = len / v->cluster, first = dir->key;
    uint8_t flags = dir->has_entry ? dir->flags : EX_ALLOC;
    if ((err = stream_grow(dir, &first, &flags, have, have + 1, true)))
        return err;
    *where = len - run * 32;
    if (dir->has_entry) {
        dir->key = first;
        dir->flags = flags;
        dir->size = dir->valid = len + v->cluster;
        if ((err = ex_update(dir, false)))
            return err;
    }
    return 0;
}

static int ex_create(struct fnode *dir, const char *name, int type, struct fnode **out)
{
    struct fvol *v = dir->v;
    uint16_t units[255];
    int n = name_units(name, units);
    if (n < 0)
        return E_INVAL;
    if (!ex_writable(v))
        return E_PERM;
    int err;
    if (find(dir, name, &err))
        return E_EXIST;
    if (err != E_NOENT)
        return err;
    err = 0;
    struct item it = {.type = (uint8_t)type, .flags = EX_ALLOC};
    struct fnode tmp = {.v = v};
    if (type == VN_DIR) {
        uint64_t first = 0;
        uint8_t flags = 0;
        if ((err = stream_grow(&tmp, &first, &flags, 0, 1, true)))
            return err;
        it.key = first;
        it.flags = flags;
        it.size = it.valid = v->cluster;
    }
    uint8_t set[19 * 32], stream[32] = {0};
    stream[1] = it.flags;
    put64(stream + 8, it.valid);
    put32(stream + 20, (uint32_t)it.key);
    put64(stream + 24, it.size);
    int count = make_set(v, set, units, n, type == VN_DIR ? 0x10 : 0x20, NULL, stream);
    uint64_t where;
    if (!err)
        err = dir_slot(dir, count, &where);
    if (!err && dir_rw(dir, where, set, (size_t)count * 32, true) != count * 32)
        err = E_IO;
    if (err) {
        if (it.key)
            stream_free(&tmp, it.key, true, 1, 0);
        return err;
    }
    v->gen++;
    it.entry = where;
    it.mtime = ex_time(le32(set + 12));
    struct fnode *f = node_make(v, NULL, &it);
    if (!f)
        return E_NOMEM;
    f->has_entry = true;
    f->entry = where;
    f->dir_key = dir->key;
    f->dir_size = dir->size;
    f->dir_flags = dir->flags;
    *out = f;
    return 0;
}

static long ex_write(struct fnode *f, uint64_t off, const uint8_t *buf, size_t n)
{
    struct fvol *v = f->v;
    if (!ex_writable(v))
        return E_PERM;
    if (!n)
        return 0;
    uint64_t end = off + n, have = (f->size + v->cluster - 1) / v->cluster;
    uint64_t need = (end + v->cluster - 1) / v->cluster, first = f->key;
    int err = 0;
    if (need > have) {
        if ((need - have) * v->cluster > v->free)
            return E_NOSPC;
        err = stream_grow(f, &first, &f->flags, have, need, false);
        f->key = first;
        if (err)
            return err;
    }
    /* bytes between the valid length and the write read as zeros: they are written so */
    static const uint8_t zeros[4096];
    while (f->valid < off) {
        size_t k = (size_t)MIN(off - f->valid, (uint64_t)sizeof(zeros));
        long put = ex_write_stream(f, f->key, f->flags & EX_NO_CHAIN, f->valid, zeros, k);
        if (put < 0)
            return put;
        f->valid += k;
    }
    long put = ex_write_stream(f, f->key, f->flags & EX_NO_CHAIN, off, buf, n);
    if (put < 0)
        return put;
    f->size = MAX(f->size, end);
    f->valid = MAX(f->valid, end);
    if ((err = ex_update(f, true)))
        return err;
    v->gen++;
    return put;
}

static int ex_truncate(struct fnode *f, uint64_t size)
{
    struct fvol *v = f->v;
    if (!ex_writable(v))
        return E_PERM;
    uint64_t have = (f->size + v->cluster - 1) / v->cluster, need = (size + v->cluster - 1) / v->cluster;
    int err = 0;
    if (need < have) {
        err = stream_free(f, f->key, f->flags & EX_NO_CHAIN, have, need);
        if (!need) {
            f->key = 0;
            f->flags = EX_ALLOC;
        }
    } else if (need > have) {
        if ((need - have) * v->cluster > v->free)
            return E_NOSPC;
        uint64_t first = f->key;
        err = stream_grow(f, &first, &f->flags, have, need, false);
        f->key = first;
    }
    if (err)
        return err;
    f->size = size;
    f->valid = MIN(f->valid, size);
    if ((err = ex_update(f, true)))
        return err;
    v->gen++;
    return 0;
}

/* marks the entry set at `where` unused; its clusters stay as they are */
static int set_drop(struct fnode *dir, uint64_t where)
{
    uint8_t set[19 * 32];
    if (dir_rw(dir, where, set, 32, false) != 32 || set[0] != 0x85 || set[1] > 18)
        return E_IO;
    int bytes = (set[1] + 1) * 32;
    if (dir_rw(dir, where, set, (size_t)bytes, false) != bytes)
        return E_IO;
    for (int i = 0; i < bytes; i += 32)
        set[i] &= 0x7f;
    return dir_rw(dir, where, set, (size_t)bytes, true) == bytes ? 0 : E_IO;
}

static int ex_unlink(struct fnode *dir, const char *name)
{
    struct fvol *v = dir->v;
    if (!ex_writable(v))
        return E_PERM;
    int err;
    const struct item *it = find(dir, name, &err);
    if (!it)
        return err;
    struct item gone = *it;
    struct fnode tmp = {.v = v, .key = gone.key, .size = gone.size, .flags = gone.flags};
    if (gone.type == VN_DIR) {
        struct listing l = {0};
        err = ex_list(&tmp, &l);
        uint32_t entries = l.count;
        kfree(l.items);
        kfree(l.pool);
        if (err)
            return err;
        if (entries)
            return E_NOTEMPTY;
    }
    if ((err = set_drop(dir, gone.entry)))
        return err;
    uint64_t clusters = (gone.size + v->cluster - 1) / v->cluster;
    if (gone.key && clusters)
        err = stream_free(&tmp, gone.key, gone.flags & EX_NO_CHAIN, clusters, 0);
    v->gen++;
    return err;
}

static int ex_rename(struct fnode *odir, const char *oname, struct fnode *ndir, const char *nname)
{
    struct fvol *v = odir->v;
    uint16_t units[255];
    int n = name_units(nname, units);
    if (n < 0)
        return E_INVAL;
    if (!ex_writable(v))
        return E_PERM;
    int err;
    const struct item *it = find(odir, oname, &err);
    if (!it)
        return err;
    uint64_t from = it->entry;
    const struct item *there = find(ndir, nname, &err);
    if (there) {
        if (odir->key == ndir->key && there->entry == from) {
            if (!strcmp(oname, nname))
                return 0;
        } else {
            if (there->type == VN_DIR)
                return E_ISDIR;
            if ((err = ex_unlink(ndir, nname)))
                return err;
        }
    }
    uint8_t old[19 * 32], set[19 * 32];
    if (dir_rw(odir, from, old, 64, false) != 64 || old[0] != 0x85 || old[32] != 0xc0)
        return E_IO;
    int count = make_set(v, set, units, n, 0, old, old + 32), where_err;
    uint64_t where;
    if ((where_err = dir_slot(ndir, count, &where)))
        return where_err;
    if (dir_rw(ndir, where, set, (size_t)count * 32, true) != count * 32)
        return E_IO;
    err = set_drop(odir, from); /* (the new set never lands on the old one: that is still in use) */
    v->gen++;
    return err;
}

static const struct fs_impl exfat_impl = {
    .list = ex_list,
    .read = ex_read,
    .create = ex_create,
    .unlink = ex_unlink,
    .rename = ex_rename,
    .write = ex_write,
    .truncate = ex_truncate,
};

static bool ex_boot(struct blockdev *dev, uint8_t *b)
{
    if (vread(dev, 0, b, SS) || memcmp(b + 3, "EXFAT   ", 8) || b[510] != 0x55 || b[511] != 0xaa)
        return false;
    return b[108] >= 9 && b[108] <= 12 && b[108] + b[109] <= 25 && le32(b + 92) >= 1;
}

bool exfat_detect(struct blockdev *dev)
{
    uint8_t b[SS];
    return ex_boot(dev, b);
}

static struct fvol *ex_open(struct blockdev *dev)
{
    uint8_t b[SS];
    if (!ex_boot(dev, b))
        return NULL;
    struct fvol *v = kzalloc(sizeof(*v));
    if (!v)
        return NULL;
    uint32_t ss = 1u << b[108];
    v->dev = dev;
    v->impl = &exfat_impl;
    v->cluster = ss << b[109];
    v->fat_off = (uint64_t)le32(b + 80) * ss;
    v->heap_off = (uint64_t)le32(b + 88) * ss;
    v->clusters = le32(b + 92);
    v->root = le32(b + 96);
    v->total = (uint64_t)v->clusters * v->cluster;
    v->fats = b[110];
    v->percent_in_use = b[112];
    v->sector_size = ss;
    /* the label and the allocation bitmap are entries of the root */
    struct fnode tmp = {.v = v, .key = v->root};
    uint8_t *raw;
    size_t len;
    if (!ex_dir_bytes(&tmp, &raw, &len)) {
        for (size_t i = 0; i + 32 <= len && raw[i]; i += 32) {
            if (raw[i] == 0x83)
                name16(raw + i + 2, MIN(raw[i + 1], 11), v->label, sizeof(v->label));
            else if (raw[i] == 0x81 && !(raw[i + 1] & 1)) {
                v->bitmap_first = le32(raw + i + 20);
                v->bitmap_len = le64(raw + i + 24);
            } else if (raw[i] == 0x82) {
                v->upcase_first = le32(raw + i + 20);
                v->upcase_len = le64(raw + i + 24);
            }
        }
        kfree(raw);
    }
    return v;
}

static int exfat_mount(const char *source, struct vnode **root)
{
    static const struct item top = {.type = VN_DIR};
    return mount_with(source, root, ex_open, &top, "exfat");
}

static int exfat_statfs(struct vnode *root, uint64_t *total, uint64_t *free)
{
    struct fvol *v = fnode(root)->v;
    if (!v->free_known && !v->bitmap && v->bitmap_first && v->bitmap_len <= LIST_LIMIT) {
        uint8_t *b = kmalloc((size_t)v->bitmap_len);
        struct fnode tmp = {.v = v};
        if (b && ex_read_stream(&tmp, v->bitmap_first, false, 0, b, (size_t)v->bitmap_len) ==
                     (long)v->bitmap_len) {
            size_t bytes = MIN((size_t)v->bitmap_len, ((size_t)v->clusters + 7) / 8);
            uint32_t clear = bits_clear(b, bytes);
            uint32_t pad = (uint32_t)(bytes * 8 - v->clusters);
            v->free = (uint64_t)(clear - MIN(clear, pad)) * v->cluster;
            v->free_known = true;
        }
        kfree(b);
    }
    *total = v->total;
    *free = v->free;
    return 0;
}

static const struct fs_type exfat_type = {
    .name = "exfat",
    .description = "exFAT (USB drives, SD cards)",
    .mount = exfat_mount,
    .statfs = exfat_statfs,
    .label = label_of,
};
FS_TYPE(exfat_type);

/* ---- NTFS ---- */

struct run {
    uint64_t vcn, lcn, len; /* lcn ~0: sparse */
};

#define SPARSE (~(uint64_t)0)

static int fixup(struct fvol *v, uint8_t *rec, uint32_t size)
{
    uint16_t at = le16(rec + 4), count = le16(rec + 6);
    (void)v;
    if (!count || at + count * 2u > size || (count - 1u) * SS > size)
        return E_IO;
    for (uint32_t i = 1; i < count; i++) { /* every 512 bytes, whatever the sector size */
        uint8_t *end = rec + i * SS - 2;
        if (end[0] != rec[at] || end[1] != rec[at + 1])
            return E_IO;
        end[0] = rec[at + i * 2];
        end[1] = rec[at + i * 2 + 1];
    }
    return 0;
}

static bool runs_add(struct run **runs, uint32_t *count, struct run r)
{
    if (!(*count & 15)) {
        struct run *n = krealloc(*runs, (*count + 16) * sizeof(*n));
        if (!n)
            return false;
        *runs = n;
    }
    (*runs)[(*count)++] = r;
    return true;
}

/* the data runs of a non-resident attribute */
static int decode_runs(const uint8_t *attr, uint32_t alen, struct run **runs, uint32_t *count)
{
    uint64_t vcn = le64(attr + 16);
    int64_t lcn = 0;
    uint32_t p = le16(attr + 32);
    while (p < alen && attr[p]) {
        uint8_t h = attr[p], ls = h & 15, os = h >> 4;
        if (!ls || ls > 8 || os > 8 || p + 1 + ls + os > alen)
            return E_IO;
        uint64_t len = 0;
        for (int i = ls - 1; i >= 0; i--)
            len = len << 8 | attr[p + 1 + i];
        struct run r = {.vcn = vcn, .len = len, .lcn = SPARSE};
        if (os) {
            int64_t d = (int8_t)attr[p + ls + os];
            for (int i = os - 2; i >= 0; i--)
                d = d * 256 + attr[p + 1 + ls + i];
            lcn += d;
            r.lcn = (uint64_t)lcn;
        }
        if (!runs_add(runs, count, r))
            return E_NOMEM;
        vcn += len;
        p += 1u + ls + os;
    }
    return 0;
}

static long runs_read(struct fvol *v, const struct run *runs, uint32_t count, uint64_t off, uint8_t *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, vcn = pos / v->cluster;
        const struct run *r = NULL;
        for (uint32_t i = 0; i < count; i++)
            if (vcn >= runs[i].vcn && vcn < runs[i].vcn + runs[i].len) {
                r = &runs[i];
                break;
            }
        if (!r)
            return done ? (long)done : E_IO;
        uint64_t end = (r->vcn + r->len) * v->cluster;
        size_t k = (size_t)MIN((uint64_t)(n - done), end - pos);
        if (r->lcn == SPARSE) {
            memset(buf + done, 0, k);
        } else {
            int err = vread(v->dev, (r->lcn + vcn - r->vcn) * v->cluster + pos % v->cluster, buf + done, k);
            if (err)
                return done ? (long)done : err;
        }
        done += k;
    }
    return (long)done;
}

static int read_record(struct fvol *v, uint64_t n, uint8_t *rec)
{
    if (runs_read(v, v->mft, v->mft_runs, n * v->record, rec, v->record) != (long)v->record)
        return E_IO;
    if (memcmp(rec, "FILE", 4) || !(le16(rec + 22) & 1))
        return E_NOENT;
    return fixup(v, rec, v->record);
}

/* the first attribute of a type in a record (with no name, or the directory index "$I30") */
static const uint8_t *attr_find(struct fvol *v, const uint8_t *rec, uint32_t type, bool named, uint32_t *len)
{
    uint32_t p = le16(rec + 20);
    while (p + 16 <= v->record) {
        uint32_t t = le32(rec + p), l = le32(rec + p + 4);
        if (t == 0xffffffffu || l < 16 || p + l > v->record)
            break;
        if (t == type && (named || !rec[p + 9])) {
            *len = l;
            return rec + p;
        }
        p += l;
    }
    return NULL;
}

/* the runs of an attribute, gathered from every record its attribute list names when it is split */
static int attr_runs(struct fvol *v, uint64_t ref, const uint8_t *rec, uint32_t type, bool named, struct run **runs,
                     uint32_t *count, uint64_t *size, uint64_t *init, const uint8_t **resident, uint32_t *rlen,
                     uint16_t *flags)
{
    uint32_t len;
    const uint8_t *a = attr_find(v, rec, type, named, &len);
    if (a) {
        *flags = le16(a + 12);
        if (!a[8]) {
            *resident = a + le16(a + 20);
            *rlen = le32(a + 16);
            *size = *init = *rlen;
            return 0;
        }
        *size = le64(a + 48);
        *init = le64(a + 56);
        int err = decode_runs(a, len, runs, count);
        if (err || le64(a + 24) + 1 >= (*size + v->cluster - 1) / v->cluster)
            return err;
    }
    const uint8_t *list = attr_find(v, rec, 0x20, true, &len);
    if (!list || list[8])
        return a ? 0 : E_NOENT; /* a non-resident attribute list is not read */
    const uint8_t *e = list + le16(list + 20), *end = e + le32(list + 16);
    uint8_t *other = kmalloc(v->record);
    if (!other)
        return E_NOMEM;
    bool found = a != NULL;
    for (; e + 26 <= end && le16(e + 4) >= 26; e += le16(e + 4)) {
        uint64_t at = le64(e + 16) & 0xffffffffffffull;
        if (le32(e) != type || (!named && e[6]) || at == ref)
            continue;
        if (read_record(v, at, other))
            continue;
        uint32_t olen;
        const uint8_t *oa = attr_find(v, other, type, named, &olen);
        if (!oa || !oa[8])
            continue;
        if (!found || !le64(oa + 16)) {
            *size = le64(oa + 48) ? le64(oa + 48) : *size;
            *init = le64(oa + 56) ? le64(oa + 56) : *init;
            *flags = le16(oa + 12);
        }
        found = true;
        decode_runs(oa, olen, runs, count);
    }
    kfree(other);
    return found ? 0 : E_NOENT;
}

static uint32_t nt_time(uint64_t ft)
{
    uint64_t s = ft / 10000000u;
    return s > 11644473600ull ? (uint32_t)(s - 11644473600ull) : 0;
}

static int nt_index_entries(struct listing *l, const uint8_t *p, const uint8_t *end)
{
    while (p + 16 <= end) {
        uint16_t len = le16(p + 8), klen = le16(p + 10), fl = le16(p + 12);
        if (fl & 2 || len < 16)
            break;
        const uint8_t *k = p + 16;
        if (klen >= 66 && k + 66 + k[64] * 2 <= end) {
            uint64_t ref = le64(p) & 0xffffffffffffull;
            if (k[65] != 2 && ref >= 24) {
                char name[NAME_MAX_LEN];
                name16(k + 66, k[64], name, sizeof(name));
                struct item it = {
                    .type = (le32(k + 56) & 0x10000000u) ? VN_DIR : VN_FILE,
                    .mtime = nt_time(le64(k + 16)),
                    .key = ref,
                    .size = le64(k + 48),
                };
                it.valid = it.size;
                if (!add(l, name, &it))
                    return E_NOMEM;
            }
        }
        p += len;
    }
    return 0;
}

static int nt_list(struct fnode *d, struct listing *l)
{
    struct fvol *v = d->v;
    uint8_t *rec = kmalloc(v->record);
    if (!rec)
        return E_NOMEM;
    int err = read_record(v, d->key, rec);
    uint32_t len;
    const uint8_t *root = err ? NULL : attr_find(v, rec, 0x90, true, &len);
    if (!root || root[8]) {
        kfree(rec);
        return err ? err : 0; /* a reparse point (junction) lists as empty */
    }
    const uint8_t *val = root + le16(root + 20), *hdr = val + 16;
    err = nt_index_entries(l, hdr + le32(hdr), hdr + le32(hdr + 4));
    struct run *runs = NULL;
    uint32_t count = 0;
    uint64_t size = 0, init = 0;
    const uint8_t *res = NULL, *bres = NULL;
    uint32_t rlen = 0, blen = 0;
    uint16_t flags;
    if (!err && (le32(hdr + 12) & 1) &&
        !attr_runs(v, d->key, rec, 0xa0, true, &runs, &count, &size, &init, &res, &rlen, &flags) && size &&
        size <= LIST_LIMIT) {
        uint8_t *bits = NULL;
        uint64_t bsize = 0, binit;
        struct run *bruns = NULL;
        uint32_t bcount = 0;
        if (!attr_runs(v, d->key, rec, 0xb0, true, &bruns, &bcount, &bsize, &binit, &bres, &blen, &flags)) {
            if (bres) {
                bits = kmalloc(blen ? blen : 1);
                if (bits)
                    memcpy(bits, bres, blen);
            } else if (bsize <= (1u << 20) && (bits = kmalloc((size_t)bsize + 1))) {
                runs_read(v, bruns, bcount, 0, bits, (size_t)bsize);
            }
        }
        kfree(bruns);
        uint8_t *block = kmalloc(v->index);
        for (uint64_t at = 0, i = 0; block && !err && at + v->index <= size; at += v->index, i++) {
            if (bits && i / 8 >= (bres ? blen : bsize))
                break;
            if (bits && !(bits[i / 8] >> (i % 8) & 1))
                continue;
            if (runs_read(v, runs, count, at, block, v->index) != (long)v->index || memcmp(block, "INDX", 4) ||
                fixup(v, block, v->index))
                continue;
            const uint8_t *h = block + 24;
            if (le32(h + 4) > v->index - 24)
                continue;
            err = nt_index_entries(l, h + le32(h), h + le32(h + 4));
        }
        kfree(block);
        kfree(bits);
    }
    kfree(runs);
    kfree(rec);
    return err;
}

static int nt_open(struct fnode *f)
{
    struct fvol *v = f->v;
    uint8_t *rec = kmalloc(v->record);
    if (!rec)
        return E_NOMEM;
    int err = read_record(v, f->key, rec);
    struct run *runs = NULL;
    uint32_t count = 0, rlen = 0;
    uint64_t size = 0, init = 0;
    const uint8_t *res = NULL;
    uint16_t flags = 0;
    if (!err)
        err = attr_runs(v, f->key, rec, 0x80, false, &runs, &count, &size, &init, &res, &rlen, &flags);
    if (!err) {
        f->size = size;
        f->valid = MIN(init, size);
        f->unreadable = (flags & 0x4001) != 0; /* compressed or encrypted */
        if (res) {
            f->data = kmalloc(rlen ? rlen : 1);
            if (!f->data)
                err = E_NOMEM;
            else
                memcpy(f->data, res, rlen);
            f->resident = true;
            kfree(runs);
        } else {
            f->data = runs;
            f->runs = count;
        }
    } else {
        kfree(runs);
    }
    if (err == E_NOENT) { /* no data stream: an empty file */
        f->size = f->valid = 0;
        err = 0;
    }
    kfree(rec);
    return err;
}

static long nt_read(struct fnode *f, uint64_t off, uint8_t *buf, size_t n)
{
    if (f->unreadable)
        return E_IO;
    if (f->resident) {
        memcpy(buf, (uint8_t *)f->data + off, n);
        return (long)n;
    }
    return runs_read(f->v, f->data, f->runs, off, buf, n);
}

static void nt_drop(struct fnode *f)
{
    kfree(f->data);
}

/* ---- NTFS writing ----
   What ntfs-3g does, in a smaller compass. A volume Windows left hibernated (Fast Startup), unclean or marked for
   chkdsk is not touched. Before the first change the $LogFile is reset, so Windows never replays an old journal
   over what was written here. The MFT, its bitmap and the system files never change size (a full MFT is "no
   space"). A directory's index is rebuilt as a whole balanced B-tree after each change to it. Files spread over
   several records (an attribute list), compressed, encrypted or sparse files, reparse points, objects with IDs and
   hard links are left as they are. */

#define NT_IN_USE 1u
#define NT_DIR 2u
#define NT_DEPTH 8
#define NT_POSIX 0

static uint64_t nt_now(void)
{
    return ((uint64_t)time_now() + 11644473600ull) * 10000000ull;
}

static uint32_t align8(uint32_t n)
{
    return (n + 7) & ~7u;
}

static long runs_write(struct fvol *v, const struct run *runs, uint32_t count, uint64_t off, const uint8_t *buf,
                       size_t n)
{
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, vcn = pos / v->cluster;
        const struct run *r = NULL;
        for (uint32_t i = 0; i < count; i++)
            if (vcn >= runs[i].vcn && vcn < runs[i].vcn + runs[i].len) {
                r = &runs[i];
                break;
            }
        if (!r || r->lcn == SPARSE)
            return E_IO;
        uint64_t end = (r->vcn + r->len) * v->cluster;
        size_t k = (size_t)MIN((uint64_t)(n - done), end - pos);
        int err = vwrite(v->dev, (r->lcn + vcn - r->vcn) * v->cluster + pos % v->cluster, buf + done, k);
        if (err)
            return err;
        done += k;
    }
    return (long)done;
}

/* writes a record or index block with its update sequence (the last two bytes of every 512 go to the array) */
static int write_fixed(struct fvol *v, const struct run *runs, uint32_t count, uint64_t off, uint8_t *data,
                       uint32_t size)
{
    uint8_t *tmp = kmalloc(size);
    if (!tmp)
        return E_NOMEM;
    memcpy(tmp, data, size);
    uint16_t at = le16(tmp + 4), n = le16(tmp + 6), usn = (uint16_t)(le16(tmp + at) + 1);
    if (!usn || usn == 0xffff)
        usn = 1;
    put16(data + at, usn);
    put16(tmp + at, usn);
    for (uint32_t i = 1; i < n; i++) {
        uint8_t *end = tmp + i * SS - 2;
        tmp[at + i * 2] = end[0];
        tmp[at + i * 2 + 1] = end[1];
        put16(end, usn);
    }
    long done = runs_write(v, runs, count, off, tmp, size);
    kfree(tmp);
    return done == (long)size ? 0 : done < 0 ? (int)done : E_IO;
}

static int write_record(struct fvol *v, uint64_t n, uint8_t *rec)
{
    if (n < 4) /* $MFT, $MFTMirr, $LogFile and $Volume are mirrored: never written */
        return E_PERM;
    return write_fixed(v, v->mft, v->mft_runs, n * v->record, rec, v->record);
}

/* sets or clears `n` bits from `first` in a bitmap kept in clusters */
static int bits_set(struct fvol *v, const struct run *runs, uint32_t count, uint64_t bytes, uint64_t first,
                    uint64_t n, bool value)
{
    uint8_t *buf = kmalloc(4096);
    if (!buf)
        return E_NOMEM;
    int err = 0;
    while (n && !err) {
        uint64_t chunk = first / 8 & ~4095ull;
        if (chunk >= bytes) {
            err = E_IO;
            break;
        }
        size_t len = (size_t)MIN((uint64_t)4096, bytes - chunk);
        if (runs_read(v, runs, count, chunk, buf, len) != (long)len) {
            err = E_IO;
            break;
        }
        for (; n && first / 8 < chunk + len; first++, n--) {
            uint8_t *b = buf + (first / 8 - chunk), bit = (uint8_t)(1u << (first % 8));
            *b = value ? *b | bit : *b & ~bit;
        }
        if (runs_write(v, runs, count, chunk, buf, len) != (long)len)
            err = E_IO;
    }
    kfree(buf);
    return err;
}

static int clusters_free(struct fvol *v, const struct run *runs, uint32_t count, uint64_t from_vcn)
{
    int err = 0;
    for (uint32_t i = 0; i < count && !err; i++) {
        const struct run *r = &runs[i];
        if (r->lcn == SPARSE || r->vcn + r->len <= from_vcn)
            continue;
        uint64_t skip = from_vcn > r->vcn ? from_vcn - r->vcn : 0;
        err = bits_set(v, v->bm, v->bm_runs, v->bm_bytes, r->lcn + skip, r->len - skip, false);
        if (!err && v->free_known)
            v->free += (r->len - skip) * v->cluster;
    }
    return err;
}

/* takes free clusters in [lo, hi) for the stream whose next cluster is *vcn */
static int alloc_range(struct fvol *v, uint64_t lo, uint64_t hi, uint64_t *want, struct run **runs, uint32_t *count,
                       uint64_t *vcn)
{
    uint8_t *buf = kmalloc(4096);
    if (!buf)
        return E_NOMEM;
    int err = 0;
    for (uint64_t c = lo; c < hi && *want && !err;) {
        uint64_t chunk = c / 8 & ~4095ull;
        size_t len = (size_t)MIN((uint64_t)4096, v->bm_bytes - chunk);
        if (runs_read(v, v->bm, v->bm_runs, chunk, buf, len) != (long)len) {
            err = E_IO;
            break;
        }
        bool dirty = false;
        uint64_t stop = MIN(hi, (chunk + len) * 8);
        for (; c < stop && *want; c++) {
            uint8_t *b = buf + (c / 8 - chunk);
            if (*b == 0xff && !(c & 7)) {
                c += 7;
                continue;
            }
            if (*b >> (c & 7) & 1)
                continue;
            *b |= (uint8_t)(1u << (c & 7));
            dirty = true;
            (*want)--;
            struct run *last = *count ? &(*runs)[*count - 1] : NULL;
            if (last && last->lcn != SPARSE && last->lcn + last->len == c && last->vcn + last->len == *vcn)
                last->len++;
            else if (!runs_add(runs, count, (struct run){.vcn = *vcn, .lcn = c, .len = 1}))
                err = E_NOMEM;
            (*vcn)++;
            if (v->free_known)
                v->free -= v->cluster;
            v->lcn_hint = c + 1;
        }
        if (dirty && runs_write(v, v->bm, v->bm_runs, chunk, buf, len) != (long)len)
            err = E_IO;
    }
    kfree(buf);
    return err;
}

/* `want` more clusters at the end of a stream of `have` clusters, near its last one */
static int clusters_take(struct fvol *v, uint64_t want, struct run **runs, uint32_t *count, uint64_t have)
{
    uint64_t total = v->total / v->cluster, near = v->lcn_hint % (total ? total : 1), vcn = have;
    if (*count && (*runs)[*count - 1].lcn != SPARSE)
        near = (*runs)[*count - 1].lcn + (*runs)[*count - 1].len;
    uint32_t before = *count;
    uint64_t left = want, last_len = before ? (*runs)[before - 1].len : 0;
    int err = alloc_range(v, near, total, &left, runs, count, &vcn);
    if (!err && left)
        err = alloc_range(v, 0, near, &left, runs, count, &vcn);
    if (!err && left)
        err = E_NOSPC;
    if (err) { /* give back what was taken */
        if (before && (*runs)[before - 1].len > last_len) {
            struct run *r = &(*runs)[before - 1];
            bits_set(v, v->bm, v->bm_runs, v->bm_bytes, r->lcn + last_len, r->len - last_len, false);
            r->len = last_len;
        }
        clusters_free(v, *runs + before, *count - before, 0);
        *count = before;
    }
    return err;
}

/* the first free MFT record after the reserved ones, marked used */
static int mft_take(struct fvol *v, uint64_t *out)
{
    uint8_t *buf = kmalloc(4096);
    if (!buf)
        return E_NOMEM;
    int err = E_NOSPC;
    for (uint64_t n = 24; n < v->mft_records && err == E_NOSPC; n = (n / 8 & ~4095ull) * 8 + 4096 * 8) {
        uint64_t chunk = n / 8 & ~4095ull;
        size_t len = (size_t)MIN((uint64_t)4096, v->mbm_bytes - MIN(chunk, v->mbm_bytes));
        if (!len || runs_read(v, v->mbm, v->mbm_runs, chunk, buf, len) != (long)len) {
            err = len ? E_IO : E_NOSPC;
            break;
        }
        for (; n < v->mft_records && n / 8 < chunk + len; n++)
            if (!(buf[n / 8 - chunk] >> (n % 8) & 1)) {
                *out = n;
                err = bits_set(v, v->mbm, v->mbm_runs, v->mbm_bytes, n, 1, true);
                break;
            }
    }
    kfree(buf);
    return err;
}

/* ---- attributes inside a record (the record as read, update sequence undone) ---- */

static uint8_t *attr_get(struct fvol *v, uint8_t *rec, uint32_t type, bool named, uint32_t *len)
{
    return (uint8_t *)attr_find(v, rec, type, named, len);
}

/* changes the length of the `oldlen` bytes at `at` (an attribute, or 0 bytes where one goes) to `newlen` */
static int rec_resize(uint8_t *rec, uint8_t *at, uint32_t oldlen, uint32_t newlen)
{
    uint32_t used = le32(rec + 24), alloc = le32(rec + 28), pos = (uint32_t)(at - rec);
    if (used - oldlen + newlen > alloc || pos + oldlen > used)
        return E_NOSPC;
    memmove(at + newlen, at + oldlen, used - pos - oldlen);
    if (newlen > oldlen)
        memset(at + oldlen, 0, newlen - oldlen);
    put32(rec + 24, used - oldlen + newlen);
    return 0;
}

/* puts an attribute in its place by type, with the record's next instance number */
static int attr_insert(uint8_t *rec, const uint8_t *a, uint32_t len)
{
    uint32_t p = le16(rec + 20), type = le32(a);
    while (le32(rec + p) != 0xffffffffu && le32(rec + p) <= type && le32(rec + p + 4) >= 16)
        p += le32(rec + p + 4);
    int err = rec_resize(rec, rec + p, 0, len);
    if (err)
        return err;
    memcpy(rec + p, a, len);
    put16(rec + p + 14, le16(rec + 40));
    put16(rec + 40, (uint16_t)(le16(rec + 40) + 1));
    return 0;
}

/* replaces the attribute at `old`, keeping its instance number */
static int attr_replace(uint8_t *rec, uint8_t *old, const uint8_t *a, uint32_t len)
{
    uint16_t id = le16(old + 14);
    int err = rec_resize(rec, old, le32(old + 4), len);
    if (err)
        return err;
    memcpy(old, a, len);
    put16(old + 14, id);
    return 0;
}

static void attr_remove(uint8_t *rec, uint8_t *a)
{
    rec_resize(rec, a, le32(a + 4), 0);
}

static const uint8_t I30[8] = {'$', 0, 'I', 0, '3', 0, '0', 0};

static uint32_t make_resident(uint8_t *a, uint32_t type, bool i30, const void *value, uint32_t vlen, bool indexed)
{
    uint32_t off = align8(24 + (i30 ? 8 : 0)), len = align8(off + vlen);
    memset(a, 0, len);
    put32(a, type);
    put32(a + 4, len);
    a[9] = i30 ? 4 : 0;
    put16(a + 10, 24);
    if (i30)
        memcpy(a + 24, I30, 8);
    put32(a + 16, vlen);
    put16(a + 20, (uint16_t)off);
    a[22] = indexed;
    memcpy(a + off, value, vlen);
    return len;
}

static int signed_bytes(int64_t d)
{
    for (int k = 1; k < 8; k++)
        if (d >= -((int64_t)1 << (8 * k - 1)) && d < ((int64_t)1 << (8 * k - 1)))
            return k;
    return 8;
}

/* the mapping pairs of a run list; its length, or -1 past `cap` */
static int encode_runs(const struct run *runs, uint32_t count, uint8_t *out, int cap)
{
    int p = 0;
    int64_t prev = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t len = runs[i].len;
        int ls = signed_bytes((int64_t)len); /* read back as signed by some: keep its top bit clear */
        int64_t d = runs[i].lcn == SPARSE ? 0 : (int64_t)runs[i].lcn - prev;
        int os = runs[i].lcn == SPARSE ? 0 : signed_bytes(d);
        if (p + 2 + ls + os > cap)
            return -1;
        out[p++] = (uint8_t)(ls | os << 4);
        for (int k = 0; k < ls; k++)
            out[p++] = (uint8_t)(len >> (8 * k));
        for (int k = 0; k < os; k++)
            out[p++] = (uint8_t)((uint64_t)d >> (8 * k));
        if (runs[i].lcn != SPARSE)
            prev = (int64_t)runs[i].lcn;
    }
    out[p++] = 0;
    return p;
}

/* a non-resident attribute; its length, or 0 when its runs need more than `cap` bytes */
static uint32_t make_nonresident(uint8_t *a, uint32_t cap, uint32_t type, bool i30, const struct run *runs,
                                 uint32_t count, uint64_t size, uint64_t init, uint32_t cluster)
{
    uint32_t off = align8(64 + (i30 ? 8 : 0));
    if (cap < off + 8)
        return 0;
    memset(a, 0, off);
    int mp = encode_runs(runs, count, a + off, (int)(cap - off));
    if (mp < 0 || off + align8((uint32_t)mp) > cap)
        return 0;
    uint32_t len = align8(off + (uint32_t)mp);
    memset(a + off + mp, 0, len - off - (uint32_t)mp);
    uint64_t clusters = count ? runs[count - 1].vcn + runs[count - 1].len : 0;
    put32(a, type);
    put32(a + 4, len);
    a[8] = 1;
    a[9] = i30 ? 4 : 0;
    put16(a + 10, 64);
    if (i30)
        memcpy(a + 64, I30, 8);
    put64(a + 16, 0);
    put64(a + 24, clusters - 1);
    put16(a + 32, (uint16_t)off);
    put64(a + 40, clusters * cluster);
    put64(a + 48, size);
    put64(a + 56, init);
    return len;
}

/* refuses records spread over others and the kinds of file this driver does not change */
static int nt_editable(struct fvol *v, uint8_t *rec)
{
    uint32_t len;
    if (le64(rec + 32) || attr_get(v, rec, 0x20, true, &len))
        return E_PERM;
    return 0;
}

static void nt_touch(struct fvol *v, uint8_t *rec)
{
    uint32_t len;
    uint8_t *si = attr_get(v, rec, 0x10, false, &len);
    if (si && !si[8] && le32(si + 16) >= 32) {
        uint8_t *val = si + le16(si + 20);
        uint64_t now = nt_now();
        put64(val + 8, now);
        put64(val + 16, now);
        put64(val + 24, now);
    }
}

/* ---- a file's data stream ---- */

struct ntdata {
    bool resident;
    uint8_t *value;
    uint32_t vlen;
    struct run *runs;
    uint32_t count;
    uint64_t size, init;
};

static uint64_t data_clusters(const struct ntdata *d)
{
    return d->count ? d->runs[d->count - 1].vcn + d->runs[d->count - 1].len : 0;
}

static void data_free(struct ntdata *d)
{
    kfree(d->value);
    kfree(d->runs);
}

static int data_get(struct fvol *v, uint8_t *rec, struct ntdata *d)
{
    memset(d, 0, sizeof(*d));
    uint32_t len;
    uint8_t *a = attr_get(v, rec, 0x80, false, &len);
    d->resident = true;
    if (!a)
        return 0;
    if (le16(a + 12) & 0xc0ffu) /* compressed, encrypted, sparse */
        return E_PERM;
    if (!a[8]) {
        d->vlen = le32(a + 16);
        d->value = kmalloc(d->vlen + 1);
        if (!d->value)
            return E_NOMEM;
        memcpy(d->value, a + le16(a + 20), d->vlen);
        d->size = d->init = d->vlen;
        return 0;
    }
    d->resident = false;
    d->size = le64(a + 48);
    d->init = le64(a + 56);
    int err = decode_runs(a, len, &d->runs, &d->count);
    if (!err && (le64(a + 16) || data_clusters(d) * v->cluster != le64(a + 40)))
        err = E_PERM;
    for (uint32_t i = 0; !err && i < d->count; i++)
        if (d->runs[i].lcn == SPARSE)
            err = E_PERM;
    return err;
}

/* puts the stream back in the record */
static int data_put(struct fvol *v, uint8_t *rec, const struct ntdata *d)
{
    uint8_t *a = kmalloc(v->record);
    if (!a)
        return E_NOMEM;
    uint32_t len = d->resident ? make_resident(a, 0x80, false, d->value, d->vlen, false)
                               : make_nonresident(a, v->record / 2, 0x80, false, d->runs, d->count, d->size,
                                                  d->init, v->cluster);
    uint32_t olen;
    uint8_t *old = attr_get(v, rec, 0x80, false, &olen);
    int err = !len ? E_NOSPC : old ? attr_replace(rec, old, a, len) : attr_insert(rec, a, len);
    kfree(a);
    return err;
}

/* moves resident data out to clusters */
static int data_unresident(struct fvol *v, struct ntdata *d)
{
    uint64_t want = (d->vlen + v->cluster - 1) / v->cluster;
    int err = want ? clusters_take(v, want, &d->runs, &d->count, 0) : 0;
    if (err)
        return err;
    if (d->vlen) {
        uint8_t *pad = kzalloc((size_t)want * v->cluster);
        if (!pad)
            return E_NOMEM;
        memcpy(pad, d->value, d->vlen);
        long done = runs_write(v, d->runs, d->count, 0, pad, (size_t)want * v->cluster);
        kfree(pad);
        if (done != (long)(want * v->cluster))
            return E_IO;
    }
    d->resident = false;
    d->size = d->init = d->vlen;
    return 0;
}

static int zero_fill(struct fvol *v, struct ntdata *d, uint64_t from, uint64_t to)
{
    uint8_t *z = kzalloc(4096);
    if (!z)
        return E_NOMEM;
    int err = 0;
    while (from < to && !err) {
        size_t k = (size_t)MIN((uint64_t)4096, to - from);
        if (runs_write(v, d->runs, d->count, from, z, k) != (long)k)
            err = E_IO;
        from += k;
    }
    kfree(z);
    return err;
}

/* makes the stream `size` bytes long (`end` bytes of it to be written, the rest left as it reads) */
static int data_size(struct fvol *v, uint8_t *rec, struct ntdata *d, uint64_t size, bool writing)
{
    if (d->resident) {
        uint32_t used = le32(rec + 24);
        if (size <= d->vlen || (size < v->record && used + align8((uint32_t)size) - align8(d->vlen) + 8 <=
                                                        le32(rec + 28))) {
            uint8_t *val = krealloc(d->value, (size_t)size + 1);
            if (!val)
                return E_NOMEM;
            if (size > d->vlen)
                memset(val + d->vlen, 0, (size_t)size - d->vlen);
            d->value = val;
            d->vlen = (uint32_t)size;
            d->size = d->init = size;
            int err = data_put(v, rec, d);
            if (err != E_NOSPC)
                return err;
        }
        int err = data_unresident(v, d);
        if (err)
            return err;
    }
    uint64_t have = data_clusters(d), need = (size + v->cluster - 1) / v->cluster;
    int err = 0;
    if (need > have) {
        if ((err = clusters_take(v, need - have, &d->runs, &d->count, have)))
            return err;
    } else if (need < have) {
        if ((err = clusters_free(v, d->runs, d->count, need)))
            return err;
        uint32_t keep = 0;
        while (keep < d->count && d->runs[keep].vcn < need)
            keep++;
        d->count = keep;
        if (keep)
            d->runs[keep - 1].len = need - d->runs[keep - 1].vcn;
    }
    d->size = size;
    if (!writing && d->init > size)
        d->init = size;
    if (!d->count) { /* nothing left out of the record: back in it */
        d->resident = true;
        kfree(d->value);
        d->value = NULL;
        d->vlen = 0;
        d->size = d->init = 0;
    }
    err = data_put(v, rec, d);
    if (err == E_NOSPC && need > have) /* the runs no longer fit in the record */
        clusters_free(v, d->runs, d->count, have);
    return err;
}

/* ---- directory indexes ---- */

/* entries of an index in order, each as a leaf entry: reference, length, key length, flags 0, key */
struct ixlist {
    uint8_t *buf;
    uint32_t used, cap;
    uint32_t *at;
    uint32_t count, room;
};

static void ix_free(struct ixlist *l)
{
    kfree(l->buf);
    kfree(l->at);
}

static int ix_put(struct ixlist *l, uint32_t pos, uint64_t ref, const uint8_t *key, uint32_t klen)
{
    uint32_t len = align8(16 + klen);
    if (l->used + len > l->cap) {
        uint32_t cap = MAX(l->cap * 2, 8192u);
        while (cap < l->used + len)
            cap *= 2;
        uint8_t *b = krealloc(l->buf, cap);
        if (!b)
            return E_NOMEM;
        l->buf = b;
        l->cap = cap;
    }
    if (l->count == l->room) {
        uint32_t room = MAX(l->room * 2, 64u);
        uint32_t *a = krealloc(l->at, room * sizeof(*a));
        if (!a)
            return E_NOMEM;
        l->at = a;
        l->room = room;
    }
    uint8_t *e = l->buf + l->used;
    memset(e, 0, len);
    put64(e, ref);
    put16(e + 8, (uint16_t)len);
    put16(e + 10, (uint16_t)klen);
    memcpy(e + 16, key, klen);
    memmove(l->at + pos + 1, l->at + pos, (l->count - pos) * sizeof(*l->at));
    l->at[pos] = l->used;
    l->count++;
    l->used += len;
    return 0;
}

static const uint8_t *ix_entry(const struct ixlist *l, uint32_t i)
{
    return l->buf + l->at[i];
}

struct ixtree {
    struct fvol *v;
    struct run *runs; /* $INDEX_ALLOCATION */
    uint32_t count;
    uint64_t size;
    uint32_t vcn_size;
};

static int ix_block(struct ixtree *t, uint64_t vcn, uint8_t *blk)
{
    struct fvol *v = t->v;
    uint64_t off = vcn * t->vcn_size;
    if (off + v->index > t->size || runs_read(v, t->runs, t->count, off, blk, v->index) != (long)v->index ||
        memcmp(blk, "INDX", 4) || fixup(v, blk, v->index) || le64(blk + 16) != vcn)
        return E_IO;
    return 0;
}

static int ix_walk(struct ixtree *t, const uint8_t *hdr, const uint8_t *limit, int depth, struct ixlist *out)
{
    if (depth > NT_DEPTH)
        return E_IO;
    const uint8_t *p = hdr + le32(hdr), *end = hdr + le32(hdr + 4);
    if (end > limit)
        return E_IO;
    while (p + 16 <= end) {
        uint16_t len = le16(p + 8), klen = le16(p + 10), fl = le16(p + 12);
        if (len < 16 || p + len > end || 16u + klen + (fl & 1 ? 8u : 0u) > len)
            return E_IO;
        if (fl & 1) {
            uint8_t *blk = kmalloc(t->v->index);
            if (!blk)
                return E_NOMEM;
            int err = ix_block(t, le64(p + len - 8), blk);
            if (!err)
                err = ix_walk(t, blk + 0x18, blk + t->v->index, depth + 1, out);
            kfree(blk);
            if (err)
                return err;
        }
        if (fl & 2)
            return 0;
        int err = ix_put(out, out->count, le64(p), p + 16, klen);
        if (err)
            return err;
        p += len;
    }
    return E_IO;
}

static int ix_tree(struct fvol *v, uint8_t *rec, struct ixtree *t)
{
    memset(t, 0, sizeof(*t));
    t->v = v;
    t->vcn_size = v->index >= v->cluster ? v->cluster : SS;
    uint32_t len;
    uint8_t *a = attr_get(v, rec, 0xa0, true, &len);
    if (!a)
        return 0;
    if (!a[8])
        return E_IO;
    t->size = le64(a + 48);
    return decode_runs(a, len, &t->runs, &t->count);
}

/* every entry of a directory, in order */
static int ix_collect(struct fvol *v, uint8_t *rec, struct ixtree *t, struct ixlist *out)
{
    uint32_t len;
    uint8_t *root = attr_get(v, rec, 0x90, true, &len);
    if (!root || root[8] || le32(root + 16) < 32)
        return E_PERM; /* not a directory (a reparse point, perhaps) */
    uint8_t *val = root + le16(root + 20);
    return ix_walk(t, val + 16, val + le32(root + 16), 0, out);
}

/* NTFS's order of names: by the volume's up-case table, then as they are */
static int nt_collate(struct fvol *v, const uint8_t *a, const uint8_t *b)
{
    int na = a[64], nb = b[64], n = MIN(na, nb);
    for (int i = 0; i < n; i++) {
        uint16_t x = upcase(v, le16(a + 66 + i * 2)), y = upcase(v, le16(b + 66 + i * 2));
        if (x != y)
            return x < y ? -1 : 1;
    }
    if (na != nb)
        return na < nb ? -1 : 1;
    for (int i = 0; i < n; i++) {
        uint16_t x = le16(a + 66 + i * 2), y = le16(b + 66 + i * 2);
        if (x != y)
            return x < y ? -1 : 1;
    }
    return 0;
}

struct ixnode {
    uint32_t ent, ents; /* in the entry pool: indexes into the list */
    uint32_t kid;       /* in the kid pool, ents + 1 of them; ~0 for a leaf */
};

struct ixplan {
    struct ixnode *nodes;
    uint32_t nodes_n, nodes_cap;
    uint32_t *pool;
    uint32_t pool_n, pool_cap;
};

static int plan_push(struct ixplan *p, uint32_t value)
{
    if (p->pool_n == p->pool_cap) {
        uint32_t cap = MAX(p->pool_cap * 2, 256u);
        uint32_t *n = krealloc(p->pool, cap * sizeof(*n));
        if (!n)
            return E_NOMEM;
        p->pool = n;
        p->pool_cap = cap;
    }
    p->pool[p->pool_n++] = value;
    return 0;
}

static int plan_node(struct ixplan *p, struct ixnode node)
{
    if (p->nodes_n == p->nodes_cap) {
        uint32_t cap = MAX(p->nodes_cap * 2, 16u);
        struct ixnode *n = krealloc(p->nodes, cap * sizeof(*n));
        if (!n)
            return E_NOMEM;
        p->nodes = n;
        p->nodes_cap = cap;
    }
    p->nodes[p->nodes_n++] = node;
    return 0;
}

/* packs one level (entries ents[0..n), children kids[0..n] or none) into blocks; what goes up to the level above
   is left in *up_ents / *up_kids, positions in the pool */
static int plan_level(struct ixplan *p, const struct ixlist *l, uint32_t ents, uint32_t n, uint32_t kids,
                      bool internal, uint32_t cap, uint32_t *up_ents, uint32_t *up_n, uint32_t *up_kids)
{
    /* the level above: separators first (up to n of them), then n + 1 children; reserved now so that the pool
       does not move under the indexes kept */
    uint32_t start_n = p->pool_n;
    for (uint32_t i = 0; i < 2 * n + 2; i++)
        if (plan_push(p, 0))
            return E_NOMEM;
    uint32_t seps = start_n, kid_out = start_n + n, nseps = 0, nkids = 0;
    uint32_t extra = internal ? 8 : 0, end = internal ? 24 : 16, i = 0;
    do {
        uint32_t first = i, bytes = 0;
        while (i < n && bytes + le16(ix_entry(l, p->pool[ents + i]) + 8) + extra + end <= cap) {
            bytes += le16(ix_entry(l, p->pool[ents + i]) + 8) + extra;
            i++;
        }
        if (i == first && i < n)
            i++; /* an entry bigger than a block cannot be: names are at most 255 characters */
        if (i + 1 == n && i - first > 1)
            i--; /* leave the last entry a block of its own rather than an empty one */
        struct ixnode node = {.ent = ents + first, .ents = i - first, .kid = internal ? kids + first : ~0u};
        if (plan_node(p, node))
            return E_NOMEM;
        p->pool[kid_out + nkids++] = p->nodes_n - 1;
        if (i < n)
            p->pool[seps + nseps++] = p->pool[ents + i++];
    } while (i < n);
    /* make the children follow the separators directly */
    memmove(p->pool + seps + nseps, p->pool + kid_out, nkids * sizeof(uint32_t));
    *up_ents = seps;
    *up_n = nseps;
    *up_kids = seps + nseps;
    return 0;
}

static uint32_t level_bytes(const struct ixplan *p, const struct ixlist *l, uint32_t ents, uint32_t n, bool internal)
{
    uint32_t bytes = internal ? 24 : 16;
    for (uint32_t i = 0; i < n; i++)
        bytes += le16(ix_entry(l, p->pool[ents + i]) + 8) + (internal ? 8 : 0);
    return bytes;
}

/* writes entries (with children's blocks when internal) and the end entry; their length */
static uint32_t put_entries(const struct ixplan *p, const struct ixlist *l, uint8_t *out, uint32_t ents, uint32_t n,
                            uint32_t kids, bool internal, uint32_t per_block)
{
    uint32_t at = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = ix_entry(l, p->pool[ents + i]);
        uint32_t len = le16(e + 8);
        memcpy(out + at, e, len);
        if (internal) {
            put16(out + at + 8, (uint16_t)(len + 8));
            put16(out + at + 12, 1);
            put64(out + at + len, (uint64_t)p->pool[kids + i] * per_block);
            len += 8;
        }
        at += len;
    }
    memset(out + at, 0, internal ? 24 : 16);
    put16(out + at + 8, internal ? 24 : 16);
    put16(out + at + 12, internal ? 3 : 2);
    if (internal)
        put64(out + at + 16, (uint64_t)p->pool[kids + n] * per_block);
    return at + (internal ? 24 : 16);
}

/* the space an attribute of `len` bytes may take if the record keeps everything else */
static uint32_t rec_room(uint8_t *rec, uint8_t *a)
{
    return le32(rec + 28) - (le32(rec + 24) - (a ? le32(a + 4) : 0));
}

/* writes `l` as the directory's whole index: in its root when it fits there and the directory has no blocks yet,
   otherwise as a balanced B-tree of blocks under a root holding the top level only */
static int ix_store(struct fvol *v, uint64_t dirn, uint8_t *rec, struct ixtree *t, const struct ixlist *l)
{
    uint32_t rlen, alen, blen;
    uint8_t *root = attr_get(v, rec, 0x90, true, &rlen);
    if (!root || root[8])
        return E_PERM;
    uint8_t head[16];
    memcpy(head, root + le16(root + 20), 16);
    uint8_t *alloc = attr_get(v, rec, 0xa0, true, &alen), *bitmap = attr_get(v, rec, 0xb0, true, &blen);
    uint32_t leaf = 16;
    for (uint32_t i = 0; i < l->count; i++)
        leaf += le16(ix_entry(l, i) + 8);
    uint8_t *buf = kmalloc(MAX(v->index, v->record));
    if (!buf)
        return E_NOMEM;
    int err = 0;
    if (!alloc && 32 + 32 + leaf <= rec_room(rec, root)) {
        memcpy(buf, head, 16);
        memset(buf + 16, 0, 16);
        uint32_t at = 32;
        for (uint32_t i = 0; i < l->count; i++) {
            memcpy(buf + at, ix_entry(l, i), le16(ix_entry(l, i) + 8));
            at += le16(ix_entry(l, i) + 8);
        }
        memset(buf + at, 0, 16);
        put16(buf + at + 8, 16);
        put16(buf + at + 12, 2);
        at += 16;
        put32(buf + 16, 16);
        put32(buf + 20, at - 16);
        put32(buf + 24, at - 16);
        uint8_t *a = kmalloc(v->record);
        uint32_t len = a ? make_resident(a, 0x90, true, buf, at, false) : 0;
        err = !a ? E_NOMEM : attr_replace(rec, root, a, len);
        kfree(a);
        if (!err)
            err = write_record(v, dirn, rec);
        kfree(buf);
        return err;
    }
    if (bitmap && bitmap[8]) { /* a big directory with its block bitmap out of the record: left alone */
        kfree(buf);
        return E_NOSPC;
    }
    /* plan the tree: the root's room once the allocation and bitmap attributes have grown a little */
    uint32_t usa = v->index / SS + 1, first = align8(0x28 + usa * 2) - 0x18;
    uint32_t cap = v->index - 0x18 - first;
    uint32_t room = rec_room(rec, root), reserve = 64 + (alloc ? 24 : 104) + (bitmap ? 16 : 48);
    room = room > reserve ? room - reserve : 0;
    struct ixplan p = {0};
    for (uint32_t i = 0; i < l->count && !err; i++)
        err = plan_push(&p, i);
    uint32_t ents = 0, n = l->count, kids = 0;
    bool internal = false;
    int levels = 0;
    if (room < 64)
        err = E_NOSPC;
    do {
        uint32_t ue = 0, un = 0, uk = 0;
        if (!err)
            err = plan_level(&p, l, ents, n, kids, internal, cap, &ue, &un, &uk);
        ents = ue;
        n = un;
        kids = uk;
        internal = true;
        if (!err && ++levels > NT_DEPTH)
            err = E_NOSPC;
    } while (!err && level_bytes(&p, l, ents, n, true) > room);
    uint32_t blocks = p.nodes_n, per_block = v->index / t->vcn_size;
    /* the root shrinks to an end entry first, so that the allocation and bitmap attributes find room */
    if (!err) {
        uint8_t small[56] = {0};
        memcpy(small, head, 16);
        put32(small + 16, 16);
        put32(small + 20, 40);
        put32(small + 24, 40);
        small[28] = 1;
        put16(small + 32 + 8, 24);
        put16(small + 32 + 12, 3);
        uint8_t *a = kmalloc(v->record);
        uint32_t len = a ? make_resident(a, 0x90, true, small, 56, false) : 0;
        root = attr_get(v, rec, 0x90, true, &rlen);
        err = !a ? E_NOMEM : attr_replace(rec, root, a, len);
        kfree(a);
    }
    /* blocks: as many as the plan has, in the allocation (grown when short) */
    uint64_t have = t->size / v->index;
    if (!err && blocks > have) {
        uint64_t bytes = (uint64_t)blocks * v->index, clusters = (bytes + v->cluster - 1) / v->cluster;
        uint64_t got = t->count ? t->runs[t->count - 1].vcn + t->runs[t->count - 1].len : 0;
        if (clusters > got)
            err = clusters_take(v, clusters - got, &t->runs, &t->count, got);
        bool took = !err && clusters > got;
        if (!err) {
            uint8_t *a = kmalloc(v->record);
            uint32_t len = a ? make_nonresident(a, v->record / 2, 0xa0, true, t->runs, t->count, bytes, bytes,
                                                v->cluster)
                             : 0;
            alloc = attr_get(v, rec, 0xa0, true, &alen);
            err = !a ? E_NOMEM : !len ? E_NOSPC : alloc ? attr_replace(rec, alloc, a, len) : attr_insert(rec, a, len);
            kfree(a);
            t->size = bytes;
            have = blocks;
        }
        if (err && took)
            clusters_free(v, t->runs, t->count, got);
    }
    /* the block bitmap: one bit for every block in the allocation, a multiple of 8 bytes */
    if (!err) {
        uint32_t bytes = align8((uint32_t)((have + 7) / 8));
        uint8_t *bits = kzalloc(bytes + 8);
        uint8_t *a = kmalloc(v->record);
        if (!bits || !a) {
            err = E_NOMEM;
        } else {
            for (uint32_t b = 0; b < blocks; b++)
                bits[b / 8] |= (uint8_t)(1u << (b % 8));
            uint32_t len = make_resident(a, 0xb0, true, bits, bytes, false);
            bitmap = attr_get(v, rec, 0xb0, true, &blen);
            err = bitmap ? attr_replace(rec, bitmap, a, len) : attr_insert(rec, a, len);
        }
        kfree(bits);
        kfree(a);
    }
    /* the blocks */
    for (uint32_t b = 0; b < blocks && !err; b++) {
        struct ixnode *node = &p.nodes[b];
        bool inner = node->kid != ~0u;
        memset(buf, 0, v->index);
        uint64_t vcn = (uint64_t)b * per_block;
        if (runs_read(v, t->runs, t->count, vcn * t->vcn_size, buf, 0x2a) == 0x2a && !memcmp(buf, "INDX", 4))
            memset(buf + 4, 0, 4); /* keeps the old update sequence number at 0x28 */
        else
            memset(buf, 0, 0x2a);
        memset(buf + 0x2a, 0, v->index - 0x2a);
        memcpy(buf, "INDX", 4);
        put16(buf + 4, 0x28);
        put16(buf + 6, (uint16_t)usa);
        memset(buf + 8, 0, 8);
        put64(buf + 16, vcn);
        uint32_t len = put_entries(&p, l, buf + 0x18 + first, node->ent, node->ents, node->kid, inner, per_block);
        put32(buf + 0x18, first);
        put32(buf + 0x1c, first + len);
        put32(buf + 0x20, v->index - 0x18);
        buf[0x24] = inner ? 1 : 0;
        err = write_fixed(v, t->runs, t->count, vcn * t->vcn_size, buf, v->index);
    }
    /* the root: the top level */
    if (!err) {
        memcpy(buf, head, 16);
        memset(buf + 16, 0, 16);
        uint32_t len = put_entries(&p, l, buf + 32, ents, n, kids, true, per_block);
        put32(buf + 16, 16);
        put32(buf + 20, 16 + len);
        put32(buf + 24, 16 + len);
        buf[28] = 1;
        uint8_t *a = kmalloc(v->record);
        uint32_t alen2 = a ? make_resident(a, 0x90, true, buf, 32 + len, false) : 0;
        root = attr_get(v, rec, 0x90, true, &rlen);
        err = !a ? E_NOMEM : attr_replace(rec, root, a, alen2);
        kfree(a);
    }
    if (!err)
        err = write_record(v, dirn, rec);
    kfree(p.nodes);
    kfree(p.pool);
    kfree(buf);
    return err;
}

/* changes a directory's index: drops the entries of record `drop` (0: none) and adds `key` for `ref` */
static int ix_change(struct fvol *v, uint64_t dirn, uint64_t drop, const uint8_t *key, uint32_t klen, uint64_t ref)
{
    uint8_t *rec = kmalloc(v->record);
    if (!rec)
        return E_NOMEM;
    struct ixtree t;
    struct ixlist l = {0};
    int err = read_record(v, dirn, rec);
    if (!err)
        err = nt_editable(v, rec);
    if (!err)
        err = ix_tree(v, rec, &t);
    if (!err)
        err = ix_collect(v, rec, &t, &l);
    if (!err && drop) {
        uint32_t k = 0;
        for (uint32_t i = 0; i < l.count; i++)
            if ((le64(ix_entry(&l, i)) & 0xffffffffffffull) != drop)
                l.at[k++] = l.at[i];
        l.count = k;
    }
    if (!err && key) {
        uint32_t pos = 0;
        while (pos < l.count && nt_collate(v, ix_entry(&l, pos) + 16, key) < 0)
            pos++;
        if (pos < l.count && !nt_collate(v, ix_entry(&l, pos) + 16, key))
            err = E_EXIST;
        else
            err = ix_put(&l, pos, ref, key, klen);
    }
    if (!err)
        err = ix_store(v, dirn, rec, &t, &l);
    ix_free(&l);
    kfree(t.runs);
    kfree(rec);
    v->gen++;
    return err;
}

/* updates the copies of a file's sizes and times in its directory's entries for it */
static int ix_refresh(struct fvol *v, uint64_t dirn, uint64_t ref, const uint8_t *name, uint64_t alloc, uint64_t size,
                      uint64_t mtime)
{
    uint8_t *rec = kmalloc(v->record), *blk = kmalloc(v->index);
    struct ixtree t = {0};
    int err = !rec || !blk ? E_NOMEM : read_record(v, dirn, rec);
    if (!err)
        err = ix_tree(v, rec, &t);
    uint32_t len;
    uint8_t *root = err ? NULL : attr_get(v, rec, 0x90, true, &len);
    if (!err && (!root || root[8]))
        err = E_PERM;
    uint8_t *hdr = err ? NULL : root + le16(root + 20) + 16, *limit = err ? NULL : root + len;
    bool in_root = true;
    uint64_t vcn = 0;
    for (int depth = 0; !err && depth <= NT_DEPTH; depth++) {
        uint8_t *p = hdr + le32(hdr), *end = hdr + le32(hdr + 4);
        if (end > limit) {
            err = E_IO;
            break;
        }
        uint8_t *next = NULL;
        while (p + 16 <= end && le16(p + 8) >= 16) {
            uint16_t elen = le16(p + 8), fl = le16(p + 12);
            int c = fl & 2 ? -1 : nt_collate(v, name, p + 16);
            if (!c && (le64(p) & 0xffffffffffffull) == ref) {
                put64(p + 16 + 16, mtime);
                put64(p + 16 + 24, mtime);
                put64(p + 16 + 40, alloc);
                put64(p + 16 + 48, size);
                err = in_root ? write_record(v, dirn, rec)
                              : write_fixed(v, t.runs, t.count, vcn * t.vcn_size, blk, v->index);
                goto out;
            }
            if (c <= 0) {
                if (fl & 1)
                    next = p;
                break;
            }
            p += elen;
        }
        if (!next)
            break;
        vcn = le64(next + le16(next + 8) - 8);
        if ((err = ix_block(&t, vcn, blk)))
            break;
        in_root = false;
        hdr = blk + 0x18;
        limit = blk + v->index;
    }
out:
    kfree(t.runs);
    kfree(rec);
    kfree(blk);
    return err;
}

/* ---- the volume ---- */

static const char *nt_prepare(struct fvol *v)
{
    uint8_t *rec = kmalloc(v->record);
    if (!rec)
        return "out of memory";
    const char *why = NULL;
    uint32_t len;
    /* $Volume: version and the "needs chkdsk" flag */
    const uint8_t *a = read_record(v, 3, rec) ? NULL : attr_find(v, rec, 0x70, false, &len);
    if (!a || a[8] || le32(a + 16) < 12)
        why = "no volume information";
    else if (a[le16(a + 20) + 8] != 3)
        why = "an NTFS version before 3.0";
    else if (le16(a + le16(a + 20) + 10) & 1)
        why = "Windows marked it for checking: run chkdsk there";
    /* $MFT: its size and its bitmap */
    if (!why && read_record(v, 0, rec))
        why = "the MFT cannot be read";
    if (!why) {
        const uint8_t *data = attr_find(v, rec, 0x80, false, &len);
        a = attr_find(v, rec, 0xb0, false, &len);
        if (!data || !data[8] || !a || !a[8] || decode_runs(a, len, &v->mbm, &v->mbm_runs))
            why = "the MFT bitmap cannot be read";
        else {
            v->mft_records = le64(data + 48) / v->record;
            v->mbm_bytes = le64(a + 48);
        }
    }
    /* $Bitmap */
    if (!why) {
        a = read_record(v, 6, rec) ? NULL : attr_find(v, rec, 0x80, false, &len);
        if (!a || !a[8] || decode_runs(a, len, &v->bm, &v->bm_runs) ||
            (v->bm_bytes = le64(a + 48)) * 8 < v->total / v->cluster)
            why = "the cluster bitmap cannot be read";
    }
    /* $UpCase */
    if (!why) {
        struct fnode f = {.v = v, .key = 10};
        v->upcase = kmalloc(0x20000);
        if (!v->upcase || nt_open(&f) || f.size != 0x20000 || nt_read(&f, 0, (uint8_t *)v->upcase, 0x20000) !=
                                                                 0x20000)
            why = "no up-case table";
        nt_drop(&f);
        for (uint32_t i = 0; !why && i < 0x10000; i++)
            v->upcase[i] = le16((uint8_t *)&v->upcase[i]);
    }
    /* hiberfil.sys: Windows hibernated, or shut down with Fast Startup, keeps the volume open */
    if (!why) {
        struct fnode top = {.v = v, .key = 5};
        struct listing l = {0};
        if (!nt_list(&top, &l))
            for (uint32_t i = 0; i < l.count; i++)
                if (same_name(l.pool + l.items[i].name, "hiberfil.sys")) {
                    struct fnode h = {.v = v, .key = l.items[i].key};
                    uint8_t m[4] = {0};
                    if (!nt_open(&h) && h.valid >= 4)
                        nt_read(&h, 0, m, 4);
                    nt_drop(&h);
                    for (int k = 0; k < 4; k++)
                        m[k] = (uint8_t)(m[k] | 0x20);
                    if (!memcmp(m, "hibr", 4) || !memcmp(m, "wake", 4))
                        why = "Windows is hibernated or used Fast Startup: shut it down fully (Restart) first";
                }
        kfree(l.items);
        kfree(l.pool);
    }
    /* $LogFile: clean (nothing to replay) or already reset; then reset */
    if (!why) {
        struct fnode f = {.v = v, .key = 2};
        uint8_t *page = kmalloc(65536);
        if (!page || nt_open(&f) || f.resident || f.size < 8192)
            why = "no journal ($LogFile)";
        uint32_t size = 4096;
        for (uint64_t at = 0; !why && at < 2; at++) {
            uint64_t off = at * size;
            uint32_t ps = 0;
            if (nt_read(&f, off, page, 32) != 32)
                why = "the journal cannot be read";
            else if (le32(page) == 0xffffffffu)
                continue; /* reset already */
            else if (!memcmp(page, "CHKD", 4))
                why = "chkdsk did not finish: run it in Windows";
            else if (memcmp(page, "RSTR", 4) || (ps = le32(page + 16)) < 512 || ps > 65536 || (ps & (ps - 1)) ||
                     (at && ps != size))
                why = "an unknown journal";
            if (why)
                break;
            size = ps;
            uint16_t n = 0, uat = 0;
            if (nt_read(&f, off, page, size) != (long)size || memcmp(page, "RSTR", 4) ||
                (n = le16(page + 6)) != size / SS + 1 || (uat = le16(page + 4)) + n * 2u > size)
                why = "the journal cannot be read";
            for (uint32_t i = 1; !why && i < n; i++) {
                uint8_t *end = page + i * SS - 2;
                if (end[0] != page[uat] || end[1] != page[uat + 1])
                    why = "the journal is torn";
                end[0] = page[uat + i * 2];
                end[1] = page[uat + i * 2 + 1];
            }
            uint16_t ra = why ? 0 : le16(page + 0x18);
            if (!why && (ra + 16u > size || (le16(page + ra + 12) != 0xffff && !(le16(page + ra + 14) & 2))))
                why = "Windows did not shut down cleanly: start it and shut it down";
        }
        if (!why) {
            memset(page, 0xff, 65536);
            for (uint64_t off = 0; !why && off < f.size; off += 65536) {
                size_t k = (size_t)MIN((uint64_t)65536, f.size - off);
                if (runs_write(v, f.data, f.runs, off, page, k) != (long)k)
                    why = "the journal cannot be written";
            }
        }
        nt_drop(&f);
        kfree(page);
    }
    kfree(rec);
    return why;
}

static int nt_writable(struct fvol *v)
{
    if (v->nt_state)
        return v->nt_state == 1 ? 0 : E_PERM;
    v->nt_state = 2;
    const char *why = nt_prepare(v);
    if (why) {
        klog("ntfs: %s stays read-only: %s", v->dev->name, why);
        return E_PERM;
    }
    v->nt_state = 1;
    klog("ntfs: %s is written to (its journal was reset)", v->dev->name);
    return 0;
}

/* ---- files ---- */

static void nt_reopen(struct fnode *f, const struct ntdata *d)
{
    if (f->opened)
        nt_drop(f);
    f->data = NULL;
    f->runs = 0;
    f->resident = false;
    f->opened = false;
    f->size = d->size;
    f->valid = MIN(d->init, d->size);
    f->dirty = true;
}

static int nt_file(struct fnode *f, uint8_t **rec, struct ntdata *d)
{
    struct fvol *v = f->v;
    int err = nt_writable(v);
    if (err)
        return err;
    *rec = kmalloc(v->record);
    if (!*rec)
        return E_NOMEM;
    uint32_t len;
    err = read_record(v, f->key, *rec);
    if (!err)
        err = nt_editable(v, *rec);
    if (!err && attr_get(v, *rec, 0xc0, true, &len))
        err = E_PERM; /* a reparse point: a link, a cloud placeholder, a deduplicated file */
    if (!err)
        err = data_get(v, *rec, d);
    return err;
}

static long nt_write(struct fnode *f, uint64_t off, const uint8_t *buf, size_t n)
{
    struct fvol *v = f->v;
    uint8_t *rec = NULL;
    struct ntdata d;
    memset(&d, 0, sizeof(d));
    int err = nt_file(f, &rec, &d);
    uint64_t end = off + n, init = d.init;
    if (!err && n && end > d.size)
        err = data_size(v, rec, &d, end, true);
    if (!err && n && d.resident) {
        memcpy(d.value + off, buf, n);
        err = data_put(v, rec, &d);
    } else if (!err && n) {
        if (off > init)
            err = zero_fill(v, &d, init, off);
        if (!err && runs_write(v, d.runs, d.count, off, buf, n) != (long)n)
            err = E_IO;
        if (!err && end > d.init) {
            d.init = end;
            err = data_put(v, rec, &d);
        }
    }
    if (!err) {
        nt_touch(v, rec);
        err = write_record(v, f->key, rec);
    }
    if (!err)
        nt_reopen(f, &d);
    data_free(&d);
    kfree(rec);
    return err ? err : (long)n;
}

static int nt_truncate(struct fnode *f, uint64_t size)
{
    struct fvol *v = f->v;
    uint8_t *rec = NULL;
    struct ntdata d;
    memset(&d, 0, sizeof(d));
    int err = nt_file(f, &rec, &d);
    if (!err && size != d.size) {
        err = data_size(v, rec, &d, size, false);
        if (!err) {
            nt_touch(v, rec);
            err = write_record(v, f->key, rec);
        }
        if (!err)
            nt_reopen(f, &d);
    }
    data_free(&d);
    kfree(rec);
    return err;
}

/* after the last use of a file that was written: its directory's copies of its sizes and times */
static void nt_close(struct fnode *f)
{
    struct fvol *v = f->v;
    if (!f->dirty)
        return;
    uint8_t *rec = kmalloc(v->record);
    struct ntdata d;
    memset(&d, 0, sizeof(d));
    if (rec && !read_record(v, f->key, rec) && !data_get(v, rec, &d)) {
        uint64_t alloc = d.resident ? align8(d.vlen) : data_clusters(&d) * v->cluster, mtime = nt_now();
        uint32_t len;
        uint8_t *si = attr_get(v, rec, 0x10, false, &len);
        if (si && !si[8])
            mtime = le64(si + le16(si + 20) + 8);
        for (uint32_t p = le16(rec + 20); p + 24 < v->record && le32(rec + p) != 0xffffffffu &&
                                          le32(rec + p + 4) >= 24;
             p += le32(rec + p + 4)) {
            const uint8_t *a = rec + p;
            if (le32(a) == 0x30 && !a[8]) {
                const uint8_t *fn = a + le16(a + 20);
                ix_refresh(v, le64(fn) & 0xffffffffffffull, f->key, fn, alloc, d.size, mtime);
            }
        }
    }
    data_free(&d);
    kfree(rec);
    f->dirty = false;
}

/* a FILE_NAME value: parent, times, sizes, flags, name */
static uint32_t make_name(uint8_t *fn, uint64_t parent, const uint8_t *times, uint64_t alloc, uint64_t size,
                          uint32_t flags, const uint16_t *units, int n)
{
    memset(fn, 0, 66);
    put64(fn, parent);
    if (times) {
        memcpy(fn + 8, times, 32);
    } else {
        uint64_t now = nt_now();
        for (int i = 0; i < 4; i++)
            put64(fn + 8 + i * 8, now);
    }
    put64(fn + 40, alloc);
    put64(fn + 48, size);
    put32(fn + 56, flags);
    fn[64] = (uint8_t)n;
    fn[65] = NT_POSIX;
    for (int i = 0; i < n; i++)
        put16(fn + 66 + i * 2, units[i]);
    return 66 + (uint32_t)n * 2;
}

static int nt_create(struct fnode *dir, const char *name, int type, struct fnode **out)
{
    struct fvol *v = dir->v;
    uint16_t units[255];
    int n = name_units(name, units), err = n < 0 ? E_INVAL : nt_writable(v);
    if (err)
        return err;
    if (find(dir, name, &err))
        return E_EXIST;
    if (err != E_NOENT)
        return err;
    uint8_t *prec = kmalloc(v->record), *rec = kmalloc(v->record), *a = kmalloc(v->record);
    uint8_t fn[66 + 510];
    uint64_t num = 0;
    bool taken = false, written = false;
    err = !prec || !rec || !a ? E_NOMEM : read_record(v, dir->key, prec);
    uint32_t len;
    uint8_t *proot = err ? NULL : attr_get(v, prec, 0x90, true, &len);
    if (!err && (!proot || proot[8]))
        err = E_PERM;
    if (!err && !(err = mft_take(v, &num)))
        taken = true;
    uint16_t seq = 1;
    if (!err && runs_read(v, v->mft, v->mft_runs, num * v->record, rec, 24) == 24 && !memcmp(rec, "FILE", 4)) {
        if (le16(rec + 22) & NT_IN_USE)
            err = E_IO; /* the bitmap says free, the record says in use: leave both */
        seq = (uint16_t)(le16(rec + 16) + 1);
        if (!seq)
            seq = 1;
    }
    if (!err) {
        uint32_t usa = v->record / SS + 1, first = align8(0x30 + usa * 2);
        memset(rec, 0, v->record);
        memcpy(rec, "FILE", 4);
        put16(rec + 4, 0x30);
        put16(rec + 6, (uint16_t)usa);
        put16(rec + 16, seq);
        put16(rec + 18, 1);
        put16(rec + 20, (uint16_t)first);
        put16(rec + 22, (uint16_t)(NT_IN_USE | (type == VN_DIR ? NT_DIR : 0)));
        put32(rec + 24, first + 8);
        put32(rec + 28, v->record);
        put32(rec + 44, (uint32_t)num);
        put32(rec + first, 0xffffffffu);
        /* standard information: times, attributes, the parent's security */
        uint8_t si[72] = {0};
        uint64_t now = nt_now();
        for (int i = 0; i < 4; i++)
            put64(si + i * 8, now);
        put32(si + 32, type == VN_DIR ? 0 : 0x20);
        uint8_t *psi = attr_get(v, prec, 0x10, false, &len);
        if (psi && !psi[8] && le32(psi + 16) >= 72)
            memcpy(si + 48, psi + le16(psi + 20) + 48, 8);
        err = attr_insert(rec, a, make_resident(a, 0x10, false, si, 72, false));
    }
    uint32_t klen = 0;
    if (!err) {
        klen = make_name(fn, dir->key | (uint64_t)le16(prec + 16) << 48, NULL, 0, 0,
                         type == VN_DIR ? 0x10000000u : 0x20u, units, n);
        err = attr_insert(rec, a, make_resident(a, 0x30, false, fn, klen, true));
    }
    if (!err && type == VN_DIR) {
        uint8_t root[48] = {0};
        memcpy(root, proot + le16(proot + 20), 16);
        put32(root + 16, 16);
        put32(root + 20, 32);
        put32(root + 24, 32);
        put16(root + 32 + 8, 16);
        put16(root + 32 + 12, 2);
        err = attr_insert(rec, a, make_resident(a, 0x90, true, root, 48, false));
    } else if (!err) {
        err = attr_insert(rec, a, make_resident(a, 0x80, false, "", 0, false));
    }
    if (!err && !(err = write_record(v, num, rec)))
        written = true;
    if (!err)
        err = ix_change(v, dir->key, 0, fn, klen, num | (uint64_t)seq << 48);
    if (err && taken) {
        if (written) {
            put16(rec + 22, 0);
            write_record(v, num, rec);
        }
        bits_set(v, v->mbm, v->mbm_runs, v->mbm_bytes, num, 1, false);
    }
    kfree(prec);
    kfree(rec);
    kfree(a);
    if (err)
        return err;
    struct item it = {.type = (uint8_t)type, .key = num, .mtime = time_now()};
    struct fnode *f = node_make(v, NULL, &it);
    if (!f)
        return E_NOMEM;
    *out = f;
    return 0;
}

/* the names a record has (DOS names apart); more than one is a hard link */
static int nt_names(struct fvol *v, uint8_t *rec, const uint8_t **first)
{
    int count = 0;
    *first = NULL;
    for (uint32_t p = le16(rec + 20); p + 24 < v->record && le32(rec + p) != 0xffffffffu && le32(rec + p + 4) >= 24;
         p += le32(rec + p + 4)) {
        const uint8_t *a = rec + p;
        if (le32(a) == 0x30 && !a[8] && a[le16(a + 20) + 65] != 2) {
            if (!count)
                *first = a + le16(a + 20);
            count++;
        }
    }
    return count;
}

static int nt_unlink(struct fnode *dir, const char *name)
{
    struct fvol *v = dir->v;
    int err = nt_writable(v);
    if (err)
        return err;
    const struct item *it = find(dir, name, &err);
    if (!it)
        return err;
    uint64_t num = it->key;
    uint8_t *rec = kmalloc(v->record);
    const uint8_t *fn;
    uint32_t len;
    err = !rec ? E_NOMEM : read_record(v, num, rec);
    if (!err)
        err = nt_editable(v, rec);
    if (!err && (num < 24 || attr_get(v, rec, 0xc0, true, &len) || attr_get(v, rec, 0x40, true, &len) ||
                 nt_names(v, rec, &fn) != 1))
        err = E_PERM; /* system files, reparse points, objects with IDs and hard links stay */
    if (!err && le16(rec + 22) & NT_DIR) {
        struct ixtree t;
        struct ixlist l = {0};
        err = ix_tree(v, rec, &t);
        if (!err)
            err = ix_collect(v, rec, &t, &l);
        if (!err && l.count)
            err = E_NOTEMPTY;
        ix_free(&l);
        kfree(t.runs);
    }
    if (!err)
        err = ix_change(v, dir->key, num, NULL, 0, 0);
    /* every cluster the record holds goes back, then the record */
    for (uint32_t p = le16(rec + 20); !err && p + 24 < v->record && le32(rec + p) != 0xffffffffu &&
                                      le32(rec + p + 4) >= 24;
         p += le32(rec + p + 4)) {
        if (!rec[p + 8])
            continue;
        struct run *runs = NULL;
        uint32_t count = 0;
        if (!decode_runs(rec + p, le32(rec + p + 4), &runs, &count))
            clusters_free(v, runs, count, 0);
        kfree(runs);
    }
    if (!err) {
        put16(rec + 22, (uint16_t)(le16(rec + 22) & ~NT_IN_USE));
        uint16_t seq = (uint16_t)(le16(rec + 16) + 1);
        put16(rec + 16, seq ? seq : 1);
        put16(rec + 18, 0);
        err = write_record(v, num, rec);
    }
    if (!err)
        err = bits_set(v, v->mbm, v->mbm_runs, v->mbm_bytes, num, 1, false);
    kfree(rec);
    v->gen++;
    return err;
}

static int nt_rename(struct fnode *odir, const char *oname, struct fnode *ndir, const char *nname)
{
    struct fvol *v = odir->v;
    uint16_t units[255];
    int n = name_units(nname, units), err = n < 0 ? E_INVAL : nt_writable(v);
    if (err)
        return err;
    const struct item *it = find(odir, oname, &err);
    if (!it)
        return err;
    uint64_t num = it->key;
    const struct item *there = find(ndir, nname, &err);
    if (there && there->key != num) {
        if (there->type == VN_DIR)
            return E_ISDIR;
        if ((err = nt_unlink(ndir, nname)))
            return err;
    } else if (there && odir->key == ndir->key && !strcmp(oname, nname)) {
        return 0;
    }
    uint8_t *rec = kmalloc(v->record), *prec = kmalloc(v->record), *a = kmalloc(v->record);
    uint8_t fn[66 + 510];
    const uint8_t *old;
    uint32_t len, klen = 0;
    err = !rec || !prec || !a ? E_NOMEM : read_record(v, num, rec);
    if (!err)
        err = nt_editable(v, rec);
    if (!err && (num < 24 || nt_names(v, rec, &old) != 1))
        err = E_PERM;
    if (!err)
        err = read_record(v, ndir->key, prec);
    struct ntdata d;
    memset(&d, 0, sizeof(d));
    bool sized = !err && !(le16(rec + 22) & NT_DIR) && !data_get(v, rec, &d); /* else the old name's sizes */
    if (!err) {
        uint64_t alloc = !sized ? le64(old + 40) : d.resident ? align8(d.vlen) : data_clusters(&d) * v->cluster;
        klen = make_name(fn, ndir->key | (uint64_t)le16(prec + 16) << 48, old + 8, alloc,
                         sized ? d.size : le64(old + 48), le32(old + 56), units, n);
        uint8_t *f;
        while ((f = attr_get(v, rec, 0x30, false, &len)))
            attr_remove(rec, f);
        err = attr_insert(rec, a, make_resident(a, 0x30, false, fn, klen, true));
        put16(rec + 18, 1);
    }
    if (!err)
        err = write_record(v, num, rec);
    uint64_t ref = num | (uint64_t)le16(rec + 16) << 48;
    if (!err && odir->key == ndir->key) {
        err = ix_change(v, odir->key, num, fn, klen, ref);
    } else if (!err) {
        err = ix_change(v, ndir->key, 0, fn, klen, ref);
        if (!err)
            err = ix_change(v, odir->key, num, NULL, 0, 0);
    }
    data_free(&d);
    kfree(rec);
    kfree(prec);
    kfree(a);
    v->gen++;
    return err;
}

static const struct fs_impl ntfs_impl = {
    .list = nt_list,
    .open = nt_open,
    .read = nt_read,
    .drop = nt_drop,
    .create = nt_create,
    .unlink = nt_unlink,
    .rename = nt_rename,
    .write = nt_write,
    .truncate = nt_truncate,
    .close = nt_close,
};

static bool nt_boot(struct blockdev *dev, uint8_t *b)
{
    if (vread(dev, 0, b, SS) || memcmp(b + 3, "NTFS    ", 8) || b[510] != 0x55 || b[511] != 0xaa)
        return false;
    uint16_t bps = le16(b + 11);
    return bps >= 512 && bps <= 4096 && !(bps & (bps - 1)) && b[13];
}

bool ntfs_detect(struct blockdev *dev)
{
    uint8_t b[SS];
    return nt_boot(dev, b);
}

static uint32_t nt_size(int8_t x, uint32_t cluster)
{
    return x > 0 ? (uint32_t)x * cluster : 1u << -x;
}

static struct fvol *nt_open_volume(struct blockdev *dev)
{
    uint8_t b[SS];
    if (!nt_boot(dev, b))
        return NULL;
    struct fvol *v = kzalloc(sizeof(*v));
    if (!v)
        return NULL;
    uint32_t spc = b[13] > 0x80 ? 1u << (256 - b[13]) : b[13];
    v->dev = dev;
    v->impl = &ntfs_impl;
    v->sector = le16(b + 11);
    v->cluster = v->sector * spc;
    v->record = nt_size((int8_t)b[64], v->cluster);
    v->index = nt_size((int8_t)b[68], v->cluster);
    v->total = le64(b + 40) * v->sector;
    v->root = 5;
    uint8_t *rec = v->record >= 1024 && v->record <= 4096 && v->index >= 1024 && v->index <= 65536
                       ? kmalloc(v->record)
                       : NULL;
    /* record 0 is the MFT itself: its runs say where every other record is */
    struct run first = {.vcn = 0, .lcn = le64(b + 48), .len = (v->record + v->cluster - 1) / v->cluster};
    v->mft = &first;
    v->mft_runs = 1;
    bool ok = rec && read_record(v, 0, rec) == 0;
    v->mft = NULL;
    v->mft_runs = 0;
    uint32_t len;
    const uint8_t *data = ok ? attr_find(v, rec, 0x80, false, &len) : NULL;
    ok = data && data[8] && decode_runs(data, len, &v->mft, &v->mft_runs) == 0 && v->mft_runs;
    if (ok && read_record(v, 3, rec) == 0) {
        const uint8_t *nm = attr_find(v, rec, 0x60, true, &len);
        if (nm && !nm[8])
            name16(nm + le16(nm + 20), (int)(le32(nm + 16) / 2), v->label, sizeof(v->label));
    }
    kfree(rec);
    if (!ok) {
        kfree(v->mft);
        kfree(v);
        return NULL;
    }
    return v;
}

static int ntfs_mount(const char *source, struct vnode **root)
{
    static const struct item top = {.type = VN_DIR, .key = 5};
    return mount_with(source, root, nt_open_volume, &top, "ntfs");
}

static int ntfs_statfs(struct vnode *root, uint64_t *total, uint64_t *free)
{
    struct fvol *v = fnode(root)->v;
    if (!v->free_known) {
        struct fnode f = {.v = v, .key = 6};
        if (!nt_open(&f) && !f.resident && f.size <= LIST_LIMIT) {
            uint8_t *bits = kmalloc((size_t)f.size + 1);
            uint64_t clusters = v->total / v->cluster;
            if (bits && runs_read(v, f.data, f.runs, 0, bits, (size_t)f.size) == (long)f.size) {
                size_t bytes = (size_t)MIN(f.size, (clusters + 7) / 8);
                uint32_t clear = bits_clear(bits, bytes);
                uint32_t pad = (uint32_t)(bytes * 8 - MIN((uint64_t)bytes * 8, clusters));
                v->free = (uint64_t)(clear - MIN(clear, pad)) * v->cluster;
            }
            kfree(bits);
        }
        nt_drop(&f);
        v->free_known = true;
    }
    *total = v->total;
    *free = v->free;
    return 0;
}

static const struct fs_type ntfs_type = {
    .name = "ntfs",
    .description = "NTFS (Windows disks)",
    .mount = ntfs_mount,
    .statfs = ntfs_statfs,
    .label = label_of,
};
FS_TYPE(ntfs_type);
#endif
