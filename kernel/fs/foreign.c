/* exFAT (USB drives, SD cards), read and written, and NTFS (Windows disks), read only: nothing is ever written to an
   NTFS volume, so a Windows disk is never put at risk. 64-bit kernel only (size). */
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
    if (!count || at + count * 2u > size || (count - 1u) * v->sector > size)
        return E_IO;
    for (uint32_t i = 1; i < count; i++) {
        uint8_t *end = rec + i * v->sector - 2;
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

static const struct fs_impl ntfs_impl = {.list = nt_list, .open = nt_open, .read = nt_read, .drop = nt_drop};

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
    .description = "NTFS, read-only (Windows disks)",
    .mount = ntfs_mount,
    .statfs = ntfs_statfs,
    .label = label_of,
};
FS_TYPE(ntfs_type);
#endif
