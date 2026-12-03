/* Encrypted volumes: a partition (`crypt`) or a file in /home (`vault`, mounted at /home/Vault) holds a header and
   then sectors encrypted with AES-256-XTS. The key of the sectors is random; the header keeps it twice, wrapped
   (AES key wrap) with a key made from the password (PBKDF2-SHA256, 100000 rounds) and with one made from a recovery
   key shown once when the volume is made, for when the password is forgotten. Changing the password rewraps the key
   and leaves the data as it is. Inside is an SFS volume. 64-bit kernel only. */
#ifdef __x86_64__
#include <synth/block.h>
#include <synth/command.h>
#include <synth/crypto.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/users.h>
#include <synth/vfs.h>

#define MAGIC "SYNTHOS CRYPT v1"
#define HEADER_SECTORS 8
#define KEY_BYTES 64
#define PASSWORD_ROUNDS 100000
#define RECOVERY_ROUNDS 1000
#define CHUNK 32 /* sectors encrypted at a time on the way out */
#define VAULT_FILE "/home/.vault"
#define VAULT_DIR "/home/Vault"
#define MAX_OPEN 4

struct slot {
    uint32_t used, rounds;
    uint8_t salt[32];
    uint8_t wrapped[KEY_BYTES + 8];
    uint8_t pad[16];
};

struct header {
    char magic[16];
    uint32_t data_offset, key_bytes;
    struct slot slot[2]; /* 0: the password, 1: the recovery key */
};

struct cryptdev {
    struct blockdev dev;
    struct blockdev *back;
    struct xts xts;
    uint8_t *chunk;
    char back_name[16];
};

static struct cryptdev *open_devs[MAX_OPEN];

/* ---- a file as a disk (the vault) */

static int file_read(struct blockdev *d, uint32_t lba, uint32_t count, void *buf)
{
    struct file *f = d->priv;
    if (vfs_seek(f, (long)lba * BLOCK_SIZE, 0) < 0)
        return E_IO;
    long n = vfs_read(f, buf, (size_t)count * BLOCK_SIZE);
    return n == (long)count * BLOCK_SIZE ? 0 : E_IO;
}

static int file_write(struct blockdev *d, uint32_t lba, uint32_t count, const void *buf)
{
    struct file *f = d->priv;
    if (vfs_seek(f, (long)lba * BLOCK_SIZE, 0) < 0)
        return E_IO;
    long n = vfs_write(f, buf, (size_t)count * BLOCK_SIZE);
    return n == (long)count * BLOCK_SIZE ? 0 : E_IO;
}

static struct blockdev *file_disk(const char *path, int *err)
{
    struct vstat st;
    if ((*err = vfs_stat(path, &st)))
        return NULL;
    struct blockdev *d = kzalloc(sizeof(*d));
    struct file *f = NULL;
    if (!d || (*err = vfs_open(path, VFS_READ | VFS_WRITE, &f))) {
        kfree(d);
        *err = *err ? *err : E_NOMEM;
        return NULL;
    }
    str_copy(d->name, "vaultfile", sizeof(d->name));
    d->sectors = (uint32_t)(st.size / BLOCK_SIZE);
    d->read = file_read;
    d->write = file_write;
    d->priv = f;
    return d;
}

static void file_disk_close(struct blockdev *d)
{
    if (!d)
        return;
    vfs_close(d->priv);
    kfree(d);
}

/* ---- the decrypted disk */

static int cd_read(struct blockdev *d, uint32_t lba, uint32_t count, void *buf)
{
    struct cryptdev *c = d->priv;
    int err = block_read(c->back, HEADER_SECTORS + lba, count, buf);
    if (!err)
        xts_decrypt(&c->xts, lba, count, buf, buf);
    return err;
}

static int cd_write(struct blockdev *d, uint32_t lba, uint32_t count, const void *buf)
{
    struct cryptdev *c = d->priv;
    while (count) {
        uint32_t n = MIN(count, (uint32_t)CHUNK);
        xts_encrypt(&c->xts, lba, n, buf, c->chunk);
        int err = block_write(c->back, HEADER_SECTORS + lba, n, c->chunk);
        if (err)
            return err;
        lba += n;
        count -= n;
        buf = (const uint8_t *)buf + n * BLOCK_SIZE;
    }
    return 0;
}

static void derive(const char *secret, const struct slot *s, uint8_t kek[32])
{
    pbkdf2(&hash_sha256, secret, strlen(secret), s->salt, sizeof(s->salt), s->rounds, kek, 32);
}

static void seal_slot(struct slot *s, const char *secret, uint32_t rounds, const uint8_t key[KEY_BYTES])
{
    uint8_t kek[32];
    s->used = 1;
    s->rounds = rounds;
    random_bytes(s->salt, sizeof(s->salt));
    derive(secret, s, kek);
    aes_wrap(kek, 32, key, KEY_BYTES / 8, s->wrapped);
    memset(kek, 0, sizeof(kek));
}

static bool open_slot(const struct slot *s, const char *secret, uint8_t key[KEY_BYTES])
{
    if (!s->used || s->rounds > 10000000)
        return false;
    uint8_t kek[32];
    derive(secret, s, kek);
    bool ok = aes_unwrap(kek, 32, s->wrapped, KEY_BYTES / 8, key);
    memset(kek, 0, sizeof(kek));
    return ok;
}

static int header_read(struct blockdev *back, uint8_t *sector)
{
    int err = block_read(back, 0, 1, sector);
    if (err)
        return err;
    const struct header *h = (const struct header *)sector;
    if (memcmp(h->magic, MAGIC, 16) || h->data_offset != HEADER_SECTORS || h->key_bytes != KEY_BYTES)
        return E_INVAL;
    return 0;
}

bool crypt_detect(struct blockdev *dev)
{
    uint8_t *sector = kmalloc(BLOCK_SIZE);
    bool yes = sector && !header_read(dev, sector);
    kfree(sector);
    return yes;
}

/* the recovery key: 40 hex digits in groups of five */
static void make_recovery(char out[48])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t r[20];
    random_bytes(r, sizeof(r));
    size_t at = 0;
    for (int i = 0; i < 40; i++) {
        if (i && i % 5 == 0)
            out[at++] = '-';
        out[at++] = hex[(r[i / 2] >> (i % 2 ? 0 : 4)) & 15];
    }
    out[at] = 0;
    memset(r, 0, sizeof(r));
}

/* the recovery key as typed: dashes, spaces and case do not matter */
static void normal_recovery(const char *in, char *out, size_t cap)
{
    size_t at = 0;
    for (; *in && at + 1 < cap; in++)
        if (is_alnum(*in))
            out[at++] = (char)(*in >= 'A' && *in <= 'Z' ? *in + 32 : *in);
    out[at] = 0;
}

static int crypt_make(struct blockdev *back, const char *password, char recovery[48])
{
    if (back->sectors < HEADER_SECTORS + 2048)
        return E_NOSPC; /* at least a megabyte inside */
    uint8_t key[KEY_BYTES], *head = kzalloc(HEADER_SECTORS * BLOCK_SIZE);
    if (!head)
        return E_NOMEM;
    struct header *h = (struct header *)head;
    memcpy(h->magic, MAGIC, 16);
    h->data_offset = HEADER_SECTORS;
    h->key_bytes = KEY_BYTES;
    random_bytes(key, sizeof(key));
    char plain[48];
    make_recovery(recovery);
    normal_recovery(recovery, plain, sizeof(plain));
    seal_slot(&h->slot[0], password, PASSWORD_ROUNDS, key);
    seal_slot(&h->slot[1], plain, RECOVERY_ROUNDS, key);
    int err = block_write(back, 0, HEADER_SECTORS, head);
    memset(key, 0, sizeof(key));
    memset(plain, 0, sizeof(plain));
    kfree(head);
    return err;
}

static struct cryptdev *crypt_unlock(struct blockdev *back, const char *secret, bool recovery, const char *name,
                                     int *err)
{
    uint8_t *sector = kmalloc(BLOCK_SIZE), key[KEY_BYTES];
    struct cryptdev *c = kzalloc(sizeof(*c));
    if (c)
        c->chunk = kmalloc(CHUNK * BLOCK_SIZE);
    if (!sector || !c || !c->chunk) {
        *err = E_NOMEM;
        goto fail;
    }
    if ((*err = header_read(back, sector)))
        goto fail;
    const struct header *h = (const struct header *)sector;
    char plain[64];
    if (recovery)
        normal_recovery(secret, plain, sizeof(plain));
    bool ok = open_slot(&h->slot[recovery ? 1 : 0], recovery ? plain : secret, key);
    memset(plain, 0, sizeof(plain));
    if (!ok) {
        *err = E_PERM;
        goto fail;
    }
    xts_init(&c->xts, key, KEY_BYTES);
    memset(key, 0, sizeof(key));
    c->back = back;
    str_copy(c->back_name, back->name, sizeof(c->back_name));
    str_copy(c->dev.name, name, sizeof(c->dev.name));
    ksnprintf(c->dev.model, sizeof(c->dev.model), "encrypted %s", back->name);
    c->dev.sectors = back->sectors - HEADER_SECTORS;
    c->dev.read = cd_read;
    c->dev.write = cd_write;
    c->dev.priv = c;
    kfree(sector);
    return c;
fail:
    kfree(sector);
    if (c)
        kfree(c->chunk);
    kfree(c);
    return NULL;
}

static void crypt_forget(struct cryptdev *c)
{
    memset(&c->xts, 0, sizeof(c->xts));
    kfree(c->chunk);
    kfree(c);
}

static int crypt_rekey(struct blockdev *back, const char *old, bool recovery, const char *password)
{
    uint8_t *sector = kmalloc(BLOCK_SIZE), key[KEY_BYTES];
    if (!sector)
        return E_NOMEM;
    int err = header_read(back, sector);
    struct header *h = (struct header *)sector;
    char plain[64];
    if (recovery)
        normal_recovery(old, plain, sizeof(plain));
    if (!err && !open_slot(&h->slot[recovery ? 1 : 0], recovery ? plain : old, key))
        err = E_PERM;
    if (!err) {
        seal_slot(&h->slot[0], password, PASSWORD_ROUNDS, key);
        err = block_write(back, 0, 1, sector);
    }
    memset(key, 0, sizeof(key));
    memset(plain, 0, sizeof(plain));
    kfree(sector);
    return err;
}

/* ---- the vault */

static struct cryptdev *vault;

static int vault_unlock(const char *secret, bool recovery)
{
    if (vault)
        return 0;
    int err;
    struct blockdev *file = file_disk(VAULT_FILE, &err);
    if (!file)
        return err;
    struct cryptdev *c = crypt_unlock(file, secret, recovery, "vault", &err);
    if (!c) {
        file_disk_close(file);
        return err;
    }
    c->dev.manual = true;
    block_register(&c->dev);
    vfs_mkdirs(VAULT_DIR);
    if ((err = vfs_mount("sfs", "vault", VAULT_DIR))) {
        block_unregister(&c->dev);
        crypt_forget(c);
        file_disk_close(file);
        return err;
    }
    vault = c;
    return 0;
}

static int vault_lock(void)
{
    if (!vault)
        return 0;
    int err = vfs_umount(VAULT_DIR);
    if (err)
        return err; /* something in it is open */
    vfs_unlink(VAULT_DIR);
    block_unregister(&vault->dev);
    struct blockdev *file = vault->back;
    crypt_forget(vault);
    vault = NULL;
    file_disk_close(file);
    return 0;
}

static int vault_create(uint32_t mb, const char *password, char recovery[48])
{
    if (vfs_exists(VAULT_FILE))
        return E_EXIST;
    struct file *f;
    int err = vfs_open(VAULT_FILE, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &f);
    if (err)
        return err;
    uint8_t *zero = kzalloc(65536);
    if (!zero) {
        vfs_close(f);
        return E_NOMEM;
    }
    uint64_t total = (uint64_t)mb << 20, done = 0;
    while (done < total && !err) {
        long n = vfs_write(f, zero, 65536);
        if (n != 65536)
            err = n < 0 ? (int)n : E_NOSPC;
        done += 65536;
    }
    kfree(zero);
    vfs_close(f);
    struct blockdev *file = err ? NULL : file_disk(VAULT_FILE, &err);
    if (file) {
        err = crypt_make(file, password, recovery);
        struct cryptdev *c = err ? NULL : crypt_unlock(file, password, false, "vaultnew", &err);
        if (c) {
            err = sfs_format(&c->dev);
            crypt_forget(c);
        }
        file_disk_close(file);
    }
    if (err) {
        vfs_unlink(VAULT_FILE);
        return err;
    }
    return vault_unlock(password, false);
}

int vault_state(void)
{
    return vault ? 1 : vfs_exists(VAULT_FILE) ? 0 : -1;
}

int vault_open(const char *password)
{
    return vault_unlock(password, false);
}

int vault_close(void)
{
    return vault_lock();
}

int vault_make(uint32_t mb, const char *password, char recovery[48])
{
    return strlen(password) < 4 ? E_RANGE : vault_create(mb, password, recovery);
}

/* ---- the shell */

static bool ask(const char *prompt, char *buf, size_t cap)
{
    return user_read_password(prompt, buf, cap) == 0 && buf[0];
}

static int show_recovery(struct shell *sh, const char *what, const char *recovery)
{
    sh_printf(sh, "%s\nrecovery key: %s\n", what, recovery);
    sh_puts(sh, "Write the recovery key down and keep it apart from the computer: it opens the data when the password "
                "is forgotten, and nothing else can.\n");
    return 0;
}

static const char *why(int err)
{
    return err == E_PERM ? "wrong password or recovery key" : err == E_INVAL ? "not an encrypted volume" : err_str(err);
}

COMMAND(vault, NULL, "files",
        "vault [create MB [PASSWORD] | unlock [PASSWORD] | unlock --recovery KEY | lock | password [OLD NEW]]",
        "an encrypted folder: /home/Vault, opened with a password")
{
    const char *op = argc > 1 ? argv[1] : "status";
    char a[128] = "", b[128] = "";
    int err = 0;
    if (!strcmp(op, "status")) {
        struct vstat st;
        if (vfs_stat(VAULT_FILE, &st))
            sh_puts(sh, "no vault yet: vault create MB\n");
        else
            sh_printf(sh, "vault: %u MB, %s\n", (unsigned)(st.size >> 20),
                      vault ? "unlocked at " VAULT_DIR : "locked");
        return 0;
    }
    if (!strcmp(op, "create") && argc > 2) {
        uint32_t mb = (uint32_t)str_to_long(argv[2], NULL, 10);
        if (mb < 2 || mb > 4000)
            return sh_error(sh, "vault", "the size is 2 to 4000 MB");
        if (argc > 3)
            str_copy(a, argv[3], sizeof(a));
        else if (!ask("New vault password: ", a, sizeof(a)))
            return 1;
        if (strlen(a) < 4)
            return sh_error(sh, "vault", "the password needs at least 4 characters");
        char recovery[48];
        err = vault_create(mb, a, recovery);
        memset(a, 0, sizeof(a));
        if (err)
            return sh_error(sh, "vault", "%s", err == E_EXIST ? "there is a vault already" : err_str(err));
        return show_recovery(sh, "vault created and unlocked at " VAULT_DIR, recovery);
    }
    if (!strcmp(op, "unlock")) {
        bool recovery = argc > 2 && !strcmp(argv[2], "--recovery");
        int at = recovery ? 3 : 2;
        if (argc > at)
            str_copy(a, argv[at], sizeof(a));
        else if (!ask(recovery ? "Recovery key: " : "Vault password: ", a, sizeof(a)))
            return 1;
        err = vault_unlock(a, recovery);
        memset(a, 0, sizeof(a));
        if (err)
            return sh_error(sh, "vault", "%s", err == E_NOENT ? "no vault yet" : why(err));
        sh_puts(sh, "vault unlocked at " VAULT_DIR "\n");
        return 0;
    }
    if (!strcmp(op, "lock")) {
        if ((err = vault_lock()))
            return sh_error(sh, "vault", "a file in it is still open (%s)", err_str(err));
        sh_puts(sh, "vault locked\n");
        return 0;
    }
    if (!strcmp(op, "password")) {
        if (argc > 3) {
            str_copy(a, argv[2], sizeof(a));
            str_copy(b, argv[3], sizeof(b));
        } else if (!ask("Current password: ", a, sizeof(a)) || !ask("New password: ", b, sizeof(b))) {
            return 1;
        }
        int e2;
        struct blockdev *file = file_disk(VAULT_FILE, &e2);
        err = !file ? e2 : strlen(b) < 4 ? E_RANGE : crypt_rekey(file, a, false, b);
        file_disk_close(file);
        memset(a, 0, sizeof(a));
        memset(b, 0, sizeof(b));
        if (err)
            return sh_error(sh, "vault", "%s", err == E_RANGE ? "the password needs at least 4 characters" : why(err));
        sh_puts(sh, "vault password changed\n");
        return 0;
    }
    return command_usage(sh, command_find("vault"));
}

static bool mounted(const char *dev)
{
    for (struct mount *m = vfs_mounts(); m; m = m->next)
        if (!strcmp(m->source, dev))
            return true;
    return false;
}

COMMAND(crypt, NULL, "system",
        "crypt [format DEV [PASSWORD] --yes | open DEV [PASSWORD] | open DEV --recovery KEY | close NAME | "
        "password DEV [OLD NEW]]",
        "encrypted partitions and disks (AES-256-XTS), opened as cryptN at /mnt/cryptN")
{
    const char *op = argc > 1 ? argv[1] : "list";
    char a[128] = "", b[128] = "";
    if (!strcmp(op, "list")) {
        int n = 0;
        for (int i = 0; i < MAX_OPEN; i++)
            if (open_devs[i]) {
                sh_printf(sh, "%s: %s, %u MB\n", open_devs[i]->dev.name, open_devs[i]->back_name,
                          (unsigned)(open_devs[i]->dev.sectors / 2048));
                n++;
            }
        for (struct blockdev *d = block_list(); d; d = d->next)
            if (!d->manual && strncmp(d->name, "crypt", 5) && crypt_detect(d)) {
                bool is_open = false;
                for (int i = 0; i < MAX_OPEN; i++)
                    is_open |= open_devs[i] && !strcmp(open_devs[i]->back_name, d->name);
                if (!is_open) {
                    sh_printf(sh, "%s: encrypted, closed (crypt open %s)\n", d->name, d->name);
                    n++;
                }
            }
        if (!n)
            sh_puts(sh, "no encrypted volumes\n");
        return 0;
    }
    if (argc < 3)
        return command_usage(sh, command_find("crypt"));
    struct blockdev *dev = block_find(argv[2]);
    if (!strcmp(op, "close")) {
        for (int i = 0; i < MAX_OPEN; i++) {
            struct cryptdev *c = open_devs[i];
            if (!c || (strcmp(c->dev.name, argv[2]) && strcmp(c->back_name, argv[2])))
                continue;
            for (struct mount *m = vfs_mounts(); m; m = m->next)
                if (!strcmp(m->source, c->dev.name)) {
                    char path[PATH_MAX_LEN];
                    str_copy(path, m->path, sizeof(path));
                    if (vfs_umount(path))
                        return sh_error(sh, "crypt", "%s is in use", path);
                    vfs_unlink(path);
                    break;
                }
            block_unregister(&c->dev);
            sh_printf(sh, "%s closed\n", c->dev.name);
            crypt_forget(c);
            open_devs[i] = NULL;
            return 0;
        }
        return sh_error(sh, "crypt", "%s is not open", argv[2]);
    }
    if (!dev)
        return sh_error(sh, "crypt", "%s: no such disk", argv[2]);
    if (!strcmp(op, "format")) {
        bool yes = false;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "--yes"))
                yes = true;
            else
                str_copy(a, argv[i], sizeof(a));
        }
        if (!yes)
            return sh_error(sh, "crypt", "this erases everything on %s; add --yes", dev->name);
        if (mounted(dev->name) || !dev->write)
            return sh_error(sh, "crypt", "%s is in use or read-only", dev->name);
        for (struct blockdev *d = block_list(); d; d = d->next)
            if (d->parent == dev)
                return sh_error(sh, "crypt", "%s has partitions: encrypt one of them", dev->name);
        if (!a[0] && !ask("New password: ", a, sizeof(a)))
            return 1;
        if (strlen(a) < 4)
            return sh_error(sh, "crypt", "the password needs at least 4 characters");
        char recovery[48];
        int err = crypt_make(dev, a, recovery);
        struct cryptdev *c = err ? NULL : crypt_unlock(dev, a, false, "cryptnew", &err);
        memset(a, 0, sizeof(a));
        if (c) {
            err = sfs_format(&c->dev);
            crypt_forget(c);
        }
        if (err)
            return sh_error(sh, "crypt", "%s: %s", dev->name, err_str(err));
        char what[96];
        ksnprintf(what, sizeof(what), "%s is encrypted (empty SFS inside): crypt open %s", dev->name, dev->name);
        return show_recovery(sh, what, recovery);
    }
    if (!strcmp(op, "open")) {
        bool recovery = argc > 3 && !strcmp(argv[3], "--recovery");
        int at = recovery ? 4 : 3;
        if (argc > at)
            str_copy(a, argv[at], sizeof(a));
        else if (!ask(recovery ? "Recovery key: " : "Password: ", a, sizeof(a)))
            return 1;
        int slot = -1;
        for (int i = 0; i < MAX_OPEN; i++) {
            if (open_devs[i] && !strcmp(open_devs[i]->back_name, dev->name))
                return sh_error(sh, "crypt", "%s is open already as %s", dev->name, open_devs[i]->dev.name);
            if (!open_devs[i] && slot < 0)
                slot = i;
        }
        if (slot < 0)
            return sh_error(sh, "crypt", "too many open");
        char name[16];
        ksnprintf(name, sizeof(name), "crypt%d", slot);
        int err;
        struct cryptdev *c = crypt_unlock(dev, a, recovery, name, &err);
        memset(a, 0, sizeof(a));
        if (!c)
            return sh_error(sh, "crypt", "%s: %s", dev->name, why(err));
        open_devs[slot] = c;
        c->dev.manual = true;
        block_register(&c->dev);
        char path[24];
        ksnprintf(path, sizeof(path), "/mnt/%s", name);
        vfs_mkdirs(path);
        if ((err = vfs_mount("sfs", name, path))) {
            vfs_unlink(path);
            sh_printf(sh, "%s is open as %s (not mounted: %s)\n", dev->name, name, err_str(err));
        } else {
            sh_printf(sh, "%s is open as %s, mounted at %s\n", dev->name, name, path);
        }
        return 0;
    }
    if (!strcmp(op, "password")) {
        if (argc > 4) {
            str_copy(a, argv[3], sizeof(a));
            str_copy(b, argv[4], sizeof(b));
        } else if (!ask("Current password or recovery key: ", a, sizeof(a)) || !ask("New password: ", b, sizeof(b))) {
            return 1;
        }
        int err = strlen(b) < 4 ? E_RANGE : crypt_rekey(dev, a, false, b);
        if (err == E_PERM)
            err = crypt_rekey(dev, a, true, b); /* the recovery key sets a new password too */
        memset(a, 0, sizeof(a));
        memset(b, 0, sizeof(b));
        if (err)
            return sh_error(sh, "crypt", "%s", err == E_RANGE ? "the password needs at least 4 characters" : why(err));
        sh_printf(sh, "%s: password changed\n", dev->name);
        return 0;
    }
    return command_usage(sh, command_find("crypt"));
}
#endif
