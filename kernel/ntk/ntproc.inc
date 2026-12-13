/* Files and programs for drivers. Files: ZwCreateFile and the calls on its handles, on the SynthOS file system
   through the Windows path rules (\??\C:\..., \SystemRoot\...), for drivers that read firmware, settings or logs
   and write their own. Programs: a process object for every running program, so drivers that look one up by id
   (PsLookupProcessByProcessId), attach to it (KeStackAttachProcess), copy its memory (MmCopyVirtualMemory), or
   ask about it (ZwQueryInformationProcess, PsGetProcessImageFileName) work: the kind of driver that hardware
   monitors, debuggers and game tools install. Memory in the calling program (ZwAllocateVirtualMemory and
   friends) too. Included by ntk.c after ntmore.inc; the programs themselves are reached through
   kernel/win32/virtual.c's w32_ntk_* calls. */

#define STATUS_END_OF_FILE ((NTSTATUS)0xc0000011u)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xc000000fu)
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)0xc000003au)
#define STATUS_FILE_IS_A_DIRECTORY ((NTSTATUS)0xc00000bau)
#define STATUS_NOT_A_DIRECTORY ((NTSTATUS)0xc0000103u)
#define STATUS_DISK_FULL ((NTSTATUS)0xc000007fu)
#define STATUS_INVALID_CID ((NTSTATUS)0xc000000bu)
#define STATUS_PARTIAL_COPY ((NTSTATUS)0x8000000du)
#define STATUS_PROCESS_IS_TERMINATING ((NTSTATUS)0xc000010au)
#define STATUS_TOO_MANY_OPENED_FILES ((NTSTATUS)0xc000011fu)
#define STATUS_OBJECT_NAME_INVALID ((NTSTATUS)0xc0000033u)

uint32_t w32_ntk_process(uint32_t pid, char *name, uint32_t cap, uint32_t *wide);
uint32_t w32_ntk_peb(uint32_t pid);
uint32_t w32_ntk_enter(uint32_t pid);
void w32_ntk_leave(uint32_t prev);
uint32_t w32_ntk_copy(uint32_t pid, uint32_t remote, uint32_t local, uint32_t n, uint32_t write);
uint32_t w32_ntk_alloc(uint32_t base, uint32_t size, uint32_t type, uint32_t protect);
uint32_t w32_ntk_free(uint32_t base, uint32_t size, uint32_t type);
uint32_t w32_ntk_query(uint32_t addr, uint32_t *out);
uint32_t w32_ntk_protect(uint32_t base, uint32_t size, uint32_t protect, uint32_t *old);

struct iosb { /* IO_STATUS_BLOCK */
    int64_t status;
    uint64_t info;
};

static void set_iosb(struct iosb *io, NTSTATUS st, uint64_t info)
{
    if (io)
        io->status = st, io->info = info;
}

/* UTF-16 to UTF-8, for names with letters outside ASCII */
static void utf8_of(const uint16_t *w, size_t len, char *out, size_t cap)
{
    size_t n = 0;
    for (size_t i = 0; i < len && w; i++) {
        uint32_t c = w[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < len && w[i + 1] >= 0xdc00 && w[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (w[++i] - 0xdc00);
        uint8_t b[4];
        int k = 0;
        if (c < 0x80)
            b[k++] = (uint8_t)c;
        else if (c < 0x800)
            b[k++] = (uint8_t)(0xc0 | c >> 6), b[k++] = (uint8_t)(0x80 | (c & 63));
        else if (c < 0x10000)
            b[k++] = (uint8_t)(0xe0 | c >> 12), b[k++] = (uint8_t)(0x80 | ((c >> 6) & 63)),
            b[k++] = (uint8_t)(0x80 | (c & 63));
        else
            b[k++] = (uint8_t)(0xf0 | c >> 18), b[k++] = (uint8_t)(0x80 | ((c >> 12) & 63)),
            b[k++] = (uint8_t)(0x80 | ((c >> 6) & 63)), b[k++] = (uint8_t)(0x80 | (c & 63));
        if (n + (size_t)k + 1 > cap)
            break;
        memcpy(out + n, b, (size_t)k);
        n += (size_t)k;
    }
    if (cap)
        out[n] = 0;
}

/* ---- files */

#define FILE_HANDLE_BASE 0x7a000000u
#define MAX_FILES 32

struct nt_file {
    bool used, dir, delete_on_close;
    struct file *f;
    uint64_t pos;
    char path[PATH_MAX_LEN];
};

static struct nt_file nt_files[MAX_FILES];

static struct nt_file *file_of_handle(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (v < FILE_HANDLE_BASE || v >= FILE_HANDLE_BASE + MAX_FILES * 4u || (v & 3))
        return NULL;
    struct nt_file *f = &nt_files[(v - FILE_HANDLE_BASE) / 4];
    return f->used ? f : NULL;
}

static bool close_file_handle(void *h)
{
    struct nt_file *f = file_of_handle(h);
    if (!f)
        return false;
    if (f->f)
        vfs_close(f->f);
    if (f->delete_on_close)
        f->dir ? (void)vfs_remove_tree(f->path) : (void)vfs_unlink(f->path);
    memset(f, 0, sizeof(*f));
    return true;
}

static bool str_prefix_nocase(const char *s, const char *p, size_t *n)
{
    size_t l = strlen(p);
    char head[64];
    if (l >= sizeof(head) || strlen(s) < l)
        return false;
    memcpy(head, s, l);
    head[l] = 0;
    if (str_casecmp(head, p))
        return false;
    *n = l;
    return true;
}

/* an NT file name (with its root directory handle, if any) as a SynthOS path */
static NTSTATUS file_path(const struct obj_attr *oa, char *out, size_t cap)
{
    if (!oa || !oa->name || !oa->name->buf)
        return STATUS_OBJECT_NAME_INVALID;
    char name[PATH_MAX_LEN], win[PATH_MAX_LEN];
    utf8_of(oa->name->buf, oa->name->len / 2u, name, sizeof(name));
    if (oa->root) {
        struct nt_file *dir = file_of_handle(oa->root);
        if (!dir || !dir->dir)
            return STATUS_INVALID_HANDLE;
        ksnprintf(out, cap, "%s/%s", dir->path, name);
        for (char *c = out; *c; c++)
            if (*c == '\\')
                *c = '/';
        return STATUS_SUCCESS;
    }
    static const char *const dos[] = {"\\??\\Global\\", "\\??\\", "\\DosDevices\\Global\\", "\\DosDevices\\",
                                      "\\GLOBAL??\\"};
    size_t n = 0;
    const char *rest = NULL;
    for (size_t i = 0; i < ARRAY_SIZE(dos) && !rest; i++)
        if (str_prefix_nocase(name, dos[i], &n))
            rest = name + n;
    if (rest) {
        str_copy(win, rest, sizeof(win));
    } else if (str_prefix_nocase(name, "\\SystemRoot", &n) && (!name[n] || name[n] == '\\')) {
        ksnprintf(win, sizeof(win), "C:\\Windows%s", name + n);
    } else {
        return STATUS_OBJECT_PATH_NOT_FOUND; /* \Device\... and other object names are not files here */
    }
    char vfs[PATH_MAX_LEN];
    if (winpath_to_vfs("/", win, vfs, sizeof(vfs)))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (vfs_resolve_nocase(vfs, out, cap))
        str_copy(out, vfs, cap);
    return STATUS_SUCCESS;
}

static NTSTATUS status_of(int err)
{
    switch (err) {
    case 0:
        return STATUS_SUCCESS;
    case E_NOENT:
        return STATUS_OBJECT_NAME_NOT_FOUND;
    case E_EXIST:
        return STATUS_OBJECT_NAME_COLLISION;
    case E_PERM:
        return STATUS_ACCESS_DENIED;
    case E_ISDIR:
        return STATUS_FILE_IS_A_DIRECTORY;
    case E_NOMEM:
        return STATUS_INSUFFICIENT_RESOURCES;
    default:
        return STATUS_DISK_FULL;
    }
}

#define FILE_DIRECTORY_FILE 0x1u
#define FILE_NON_DIRECTORY_FILE 0x40u
#define FILE_DELETE_ON_CLOSE 0x1000u

/* dispositions: supersede 0, open 1, create 2, open-if 3, overwrite 4, overwrite-if 5; Information comes back
   as superseded 0, opened 1, created 2 or overwritten 3 */
static MS NTSTATUS ZwCreateFile(void **h, uint32_t access, const struct obj_attr *oa, struct iosb *io,
                                const int64_t *alloc, uint32_t attrs, uint32_t share, uint32_t disposition,
                                uint32_t options, void *ea, uint32_t ea_len)
{
    (void)alloc, (void)attrs, (void)share, (void)ea, (void)ea_len;
    if (!h || disposition > 5)
        return STATUS_INVALID_PARAMETER;
    int slot = -1;
    for (int i = 0; i < MAX_FILES && slot < 0; i++)
        if (!nt_files[i].used)
            slot = i;
    if (slot < 0)
        return STATUS_TOO_MANY_OPENED_FILES;
    struct nt_file *nf = &nt_files[slot];
    NTSTATUS st = file_path(oa, nf->path, sizeof(nf->path));
    if (st) {
        set_iosb(io, st, 0);
        return st;
    }
    bool exists = vfs_exists(nf->path), is_dir = exists && vfs_is_dir(nf->path);
    uint64_t info = 1;
    if (exists && disposition == 2)
        st = STATUS_OBJECT_NAME_COLLISION;
    else if (!exists && (disposition == 1 || disposition == 4))
        st = STATUS_OBJECT_NAME_NOT_FOUND;
    else if (is_dir && (options & FILE_NON_DIRECTORY_FILE))
        st = STATUS_FILE_IS_A_DIRECTORY;
    else if (exists && !is_dir && (options & FILE_DIRECTORY_FILE))
        st = STATUS_NOT_A_DIRECTORY;
    if (!st && (options & FILE_DIRECTORY_FILE)) {
        if (!exists) {
            st = status_of(vfs_mkdir(nf->path));
            info = 2;
        }
        nf->dir = true;
    } else if (!st && is_dir) {
        nf->dir = true;
    } else if (!st) {
        bool writes = access & (0x40000000u | 0x10000000u | 0x2u | 0x4u | 0x100u); /* GENERIC_WRITE/ALL, data */
        unsigned flags = VFS_READ | (writes || disposition != 1 ? VFS_WRITE : 0u);
        if (!exists)
            flags |= VFS_CREATE, info = 2;
        else if (disposition == 0 || disposition == 4 || disposition == 5)
            flags |= VFS_TRUNC | VFS_WRITE, info = disposition == 0 ? 0 : 3;
        int err = vfs_open(nf->path, flags, &nf->f);
        if (err == E_PERM && !(flags & (VFS_CREATE | VFS_TRUNC)) && !writes)
            err = vfs_open(nf->path, VFS_READ, &nf->f);
        st = status_of(err);
    }
    if (st) {
        memset(nf, 0, sizeof(*nf));
        set_iosb(io, st, 0);
        return st;
    }
    nf->used = true;
    nf->delete_on_close = options & FILE_DELETE_ON_CLOSE;
    *h = (void *)(uintptr_t)(FILE_HANDLE_BASE + (uint32_t)slot * 4u);
    set_iosb(io, STATUS_SUCCESS, info);
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwOpenFile(void **h, uint32_t access, const struct obj_attr *oa, struct iosb *io, uint32_t share,
                              uint32_t options)
{
    return ZwCreateFile(h, access, oa, io, NULL, 0, share, 1, options, NULL, 0);
}

/* the offset a read or write starts at: its own, or the file's position (-2), or for a write the end (-1) */
static uint64_t start_of(struct nt_file *f, const int64_t *offset, bool write)
{
    if (!offset || *offset == -2)
        return f->pos;
    if (*offset == -1 && write) {
        struct vstat s;
        return vfs_fstat(f->f, &s) ? f->pos : s.size;
    }
    return (uint64_t)*offset;
}

static MS NTSTATUS ZwReadFile(void *h, void *event, void *apc, void *apc_ctx, struct iosb *io, void *buf, uint32_t len,
                              const int64_t *offset, const uint32_t *key)
{
    (void)event, (void)apc, (void)apc_ctx, (void)key;
    struct nt_file *f = file_of_handle(h);
    if (!f || !f->f)
        return f ? STATUS_INVALID_DEVICE_REQUEST : STATUS_INVALID_HANDLE;
    uint64_t at = start_of(f, offset, false);
    if (at > 0xffffffffu || vfs_seek(f->f, (long)at, 0) < 0) {
        set_iosb(io, STATUS_END_OF_FILE, 0);
        return STATUS_END_OF_FILE;
    }
    long got = len ? vfs_read(f->f, buf, len) : 0;
    if (got < 0) {
        set_iosb(io, status_of((int)got), 0);
        return status_of((int)got);
    }
    if (!got && len) {
        set_iosb(io, STATUS_END_OF_FILE, 0);
        return STATUS_END_OF_FILE;
    }
    f->pos = at + (uint64_t)got;
    set_iosb(io, STATUS_SUCCESS, (uint64_t)got);
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwWriteFile(void *h, void *event, void *apc, void *apc_ctx, struct iosb *io, const void *buf,
                               uint32_t len, const int64_t *offset, const uint32_t *key)
{
    (void)event, (void)apc, (void)apc_ctx, (void)key;
    struct nt_file *f = file_of_handle(h);
    if (!f || !f->f)
        return f ? STATUS_INVALID_DEVICE_REQUEST : STATUS_INVALID_HANDLE;
    if (!(f->f->flags & VFS_WRITE))
        return STATUS_ACCESS_DENIED;
    uint64_t at = start_of(f, offset, true);
    if (at > 0xffffffffu)
        return STATUS_DISK_FULL;
    struct vstat s;
    if (!vfs_fstat(f->f, &s) && at > s.size) { /* past the end: the gap reads as zeros */
        static const uint8_t zeros[256];
        vfs_seek(f->f, (long)s.size, 0);
        for (uint64_t gap = at - s.size; gap;) {
            uint32_t n = (uint32_t)MIN(gap, sizeof(zeros));
            if (vfs_write(f->f, zeros, n) != (long)n)
                return STATUS_DISK_FULL;
            gap -= n;
        }
    }
    vfs_seek(f->f, (long)at, 0);
    long put = len ? vfs_write(f->f, buf, len) : 0;
    if (put < 0 || (uint32_t)put != len) {
        NTSTATUS st = put < 0 ? status_of((int)put) : STATUS_DISK_FULL;
        set_iosb(io, st, put > 0 ? (uint64_t)put : 0);
        return st;
    }
    f->pos = at + (uint64_t)put;
    set_iosb(io, STATUS_SUCCESS, (uint64_t)put);
    return STATUS_SUCCESS;
}

static uint64_t file_time(uint32_t secs)
{
    return ((uint64_t)secs + 11644473600ull) * 10000000ull;
}

static MS NTSTATUS ZwQueryInformationFile(void *h, struct iosb *io, void *out, uint32_t len, uint32_t cls)
{
    struct nt_file *f = file_of_handle(h);
    if (!f)
        return STATUS_INVALID_HANDLE;
    struct vstat s = {0};
    if (f->f ? vfs_fstat(f->f, &s) : vfs_stat(f->path, &s))
        memset(&s, 0, sizeof(s));
    uint64_t t = file_time(s.mtime), size = f->dir ? 0 : s.size, alloc = (size + 4095) & ~4095ull;
    uint32_t attrs = f->dir ? 0x10u : 0x80u; /* directory or normal */
    uint8_t b[64] = {0};
    uint32_t need;
    switch (cls) {
    case 4: /* FileBasicInformation */
        for (int i = 0; i < 4; i++)
            memcpy(b + 8 * i, &t, 8);
        memcpy(b + 32, &attrs, 4);
        need = 40;
        break;
    case 5: /* FileStandardInformation */
        memcpy(b, &alloc, 8);
        memcpy(b + 8, &size, 8);
        b[16] = 1, b[20] = f->delete_on_close, b[21] = f->dir;
        need = 24;
        break;
    case 14: /* FilePositionInformation */
        memcpy(b, &f->pos, 8);
        need = 8;
        break;
    case 34: /* FileNetworkOpenInformation */
        for (int i = 0; i < 4; i++)
            memcpy(b + 8 * i, &t, 8);
        memcpy(b + 32, &alloc, 8);
        memcpy(b + 40, &size, 8);
        memcpy(b + 48, &attrs, 4);
        need = 56;
        break;
    default:
        set_iosb(io, STATUS_INVALID_INFO_CLASS, 0);
        return STATUS_INVALID_INFO_CLASS;
    }
    if (len < need) {
        set_iosb(io, STATUS_INFO_LENGTH_MISMATCH, 0);
        return STATUS_INFO_LENGTH_MISMATCH;
    }
    memcpy(out, b, need);
    set_iosb(io, STATUS_SUCCESS, need);
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwSetInformationFile(void *h, struct iosb *io, const void *in, uint32_t len, uint32_t cls)
{
    struct nt_file *f = file_of_handle(h);
    if (!f)
        return STATUS_INVALID_HANDLE;
    const uint8_t *b = in;
    NTSTATUS st = STATUS_SUCCESS;
    switch (cls) {
    case 14: /* FilePositionInformation */
        if (len < 8)
            st = STATUS_INFO_LENGTH_MISMATCH;
        else
            memcpy(&f->pos, b, 8);
        break;
    case 13: /* FileDispositionInformation */
        if (len < 1)
            st = STATUS_INFO_LENGTH_MISMATCH;
        else
            f->delete_on_close = b[0] != 0;
        break;
    case 19: /* FileAllocationInformation: nothing to reserve */
        break;
    case 20: { /* FileEndOfFileInformation */
        uint64_t end;
        if (len < 8 || f->dir) {
            st = len < 8 ? STATUS_INFO_LENGTH_MISMATCH : STATUS_INVALID_PARAMETER;
            break;
        }
        memcpy(&end, b, 8);
        struct vstat s;
        if (end > 0xffffffffu || !f->f || vfs_fstat(f->f, &s)) {
            st = STATUS_DISK_FULL;
        } else if (end < s.size) {
            st = status_of(vfs_truncate(f->path, (uint32_t)end));
        } else if (end > s.size) {
            static const uint8_t zeros[256];
            vfs_seek(f->f, (long)s.size, 0);
            for (uint64_t gap = end - s.size; gap && !st;) {
                uint32_t n = (uint32_t)MIN(gap, sizeof(zeros));
                st = vfs_write(f->f, zeros, n) == (long)n ? STATUS_SUCCESS : STATUS_DISK_FULL;
                gap -= n;
            }
        }
        break;
    }
    case 10: { /* FileRenameInformation: ReplaceIfExists, RootDirectory, FileNameLength, FileName */
        if (len < 24) {
            st = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        uint32_t name_len;
        memcpy(&name_len, b + 16, 4);
        if (20u + name_len > len) {
            st = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        struct ustr u = {(uint16_t)name_len, (uint16_t)name_len, 0, (uint16_t *)(b + 20)};
        void *root;
        memcpy(&root, b + 8, 8);
        struct obj_attr oa = {sizeof(oa), 0, root, &u, 0};
        char to[PATH_MAX_LEN];
        st = file_path(&oa, to, sizeof(to));
        if (!st && vfs_exists(to)) {
            if (!b[0])
                st = STATUS_OBJECT_NAME_COLLISION;
            else
                vfs_unlink(to);
        }
        if (!st)
            st = status_of(vfs_rename(f->path, to));
        if (!st)
            str_copy(f->path, to, sizeof(f->path));
        break;
    }
    default:
        st = STATUS_INVALID_INFO_CLASS;
    }
    set_iosb(io, st, 0);
    return st;
}

static MS NTSTATUS ZwDeleteFile(const struct obj_attr *oa)
{
    char path[PATH_MAX_LEN];
    NTSTATUS st = file_path(oa, path, sizeof(path));
    if (st)
        return st;
    if (!vfs_exists(path))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    return status_of(vfs_is_dir(path) ? vfs_remove_tree(path) : vfs_unlink(path));
}

/* FILE_NETWORK_OPEN_INFORMATION for a name, without opening it */
static MS NTSTATUS ZwQueryFullAttributesFile(const struct obj_attr *oa, void *out)
{
    void *h;
    struct iosb io;
    NTSTATUS st = ZwCreateFile(&h, 0x80, oa, &io, NULL, 0, 7, 1, 0, NULL, 0);
    if (st)
        return st;
    st = ZwQueryInformationFile(h, &io, out, 56, 34);
    close_file_handle(h);
    return st;
}

/* ---- programs */

#define MAX_PROCS 32
#define PROC_NAME_AT 0x5a8 /* EPROCESS.ImageFileName in Windows 10 */
#define PROC_PID_AT 0x440  /* EPROCESS.UniqueProcessId in Windows 10 */

struct proc_entry {
    uint32_t pid;
    uint8_t *obj;
};

static struct proc_entry procs[MAX_PROCS];
static uint8_t *system_process;
static void *v_initial_system_process;

static uint8_t *new_process_object(uint32_t pid, const char *name)
{
    uint8_t *o = kzalloc(0x800);
    if (!o)
        return NULL;
    o[0] = 3; /* DISPATCHER_HEADER.Type: ProcessObject */
    uint64_t id = pid;
    memcpy(o + PROC_PID_AT, &id, 8);
    str_copy((char *)o + PROC_NAME_AT, name, 15);
    return o;
}

static void procs_init(void)
{
    if (!system_process) {
        system_process = new_process_object(4, "System");
        v_initial_system_process = system_process;
    }
}

/* the id of a process object: the System process, the program a request came from, or one looked up */
static uint32_t pid_of_process(const void *p)
{
    if (!p || p == fake_process)
        return caller_pid;
    if (p == system_process)
        return 4;
    for (int i = 0; i < MAX_PROCS; i++)
        if (procs[i].obj == p)
            return procs[i].pid;
    return caller_pid;
}

static MS uint64_t PsGetProcessId(void *p)
{
    return pid_of_process(p);
}

static MS NTSTATUS PsLookupProcessByProcessId(uint64_t pid, void **out)
{
    procs_init();
    if (!out)
        return STATUS_INVALID_PARAMETER;
    if (pid == 4) {
        *out = system_process;
        return system_process ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
    }
    char name[64];
    if (pid > 0xffffffffu || !w32_ntk_process((uint32_t)pid, name, sizeof(name), NULL))
        return STATUS_INVALID_CID;
    if (pid == caller_pid && !running) {
        str_copy((char *)fake_process + PROC_NAME_AT, name, 15);
        *out = fake_process;
        return STATUS_SUCCESS;
    }
    int free_slot = -1;
    for (int i = 0; i < MAX_PROCS; i++) {
        if (procs[i].obj && procs[i].pid == pid) {
            str_copy((char *)procs[i].obj + PROC_NAME_AT, name, 15);
            *out = procs[i].obj;
            return STATUS_SUCCESS;
        }
        if (free_slot < 0 && (!procs[i].obj || !w32_ntk_process(procs[i].pid, NULL, 0, NULL)))
            free_slot = i;
    }
    if (free_slot < 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    /* a slot whose program has ended is reused; its object stays, since a driver may still hold it */
    struct proc_entry *e = &procs[free_slot];
    if (!e->obj)
        e->obj = new_process_object((uint32_t)pid, name);
    if (!e->obj)
        return STATUS_INSUFFICIENT_RESOURCES;
    e->pid = (uint32_t)pid;
    uint64_t id = pid;
    memcpy(e->obj + PROC_PID_AT, &id, 8);
    str_copy((char *)e->obj + PROC_NAME_AT, name, 15);
    *out = e->obj;
    return STATUS_SUCCESS;
}

static MS char *PsGetProcessImageFileName(void *p)
{
    procs_init();
    uint8_t *o = p ? p : fake_process;
    if (o == fake_process)
        w32_ntk_process(caller_pid, (char *)o + PROC_NAME_AT, 15, NULL);
    return (char *)o + PROC_NAME_AT;
}

static MS void *PsGetProcessPeb(void *p)
{
    uint32_t pid = pid_of_process(p);
    return pid == 4 ? NULL : (void *)(uintptr_t)w32_ntk_peb(pid);
}

static MS NTSTATUS PsGetProcessExitStatus(void *p)
{
    uint32_t pid = pid_of_process(p);
    return pid == 4 || w32_ntk_process(pid, NULL, 0, NULL) ? (NTSTATUS)STATUS_PENDING : STATUS_SUCCESS;
}

static MS uint8_t PsIsProcessBeingDebugged(void *p)
{
    (void)p;
    return 0;
}

static MS uint8_t PsIsSystemProcess(void *p)
{
    return p && p == system_process;
}

static MS void *PsGetProcessWow64Process(void *p)
{
    uint32_t wide = 1, pid = pid_of_process(p);
    if (pid == 4 || !w32_ntk_process(pid, NULL, 0, &wide) || wide)
        return NULL;
    return (void *)(uintptr_t)w32_ntk_peb(pid); /* a 32-bit program: its 32-bit PEB */
}

/* KAPC_STATE (0x30 bytes) keeps what to go back to */
struct apc_state {
    uint32_t magic, prev;
    uint64_t pid;
};

static MS void KeStackAttachProcess(void *p, struct apc_state *s)
{
    uint32_t pid = pid_of_process(p);
    s->magic = 0x41505341, s->pid = pid, s->prev = 0;
    if (p == system_process || (pid == caller_pid && p == fake_process))
        return; /* the kernel is in every address space, and the caller's is the one we are in */
    s->prev = w32_ntk_enter(pid);
}

static MS void KeUnstackDetachProcess(struct apc_state *s)
{
    if (s && s->magic == 0x41505341)
        w32_ntk_leave(s->prev);
    if (s)
        s->magic = 0, s->prev = 0;
}

static struct apc_state attach_state;

static MS void KeAttachProcess(void *p)
{
    KeStackAttachProcess(p, &attach_state);
}

static MS void KeDetachProcess(void)
{
    KeUnstackDetachProcess(&attach_state);
}

/* user addresses are below 4 GiB for every program; the kernel's (heap, driver images) too, and are the same
   in every address space */
static bool in_program(uint64_t a, uint64_t n, bool kernel)
{
    return !kernel && a + n >= a && a + n <= 0xb0000000u;
}

static MS NTSTATUS MmCopyVirtualMemory(void *from_proc, const void *from, void *to_proc, void *to, uint64_t n,
                                       int8_t mode, uint64_t *done)
{
    (void)mode;
    uint32_t src = pid_of_process(from_proc), dst = pid_of_process(to_proc);
    bool src_here = from_proc == system_process || src == caller_pid,
         dst_here = to_proc == system_process || dst == caller_pid;
    if (done)
        *done = 0;
    if (!n)
        return STATUS_SUCCESS;
    if ((uint64_t)(uintptr_t)from + n > 0xffffffffull || (uint64_t)(uintptr_t)to + n > 0xffffffffull)
        return STATUS_ACCESS_DENIED;
    uint8_t *bounce = kmalloc(4096);
    if (!bounce)
        return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS st = STATUS_SUCCESS;
    uint64_t moved = 0;
    while (moved < n && !st) {
        uint32_t chunk = (uint32_t)MIN(n - moved, 4096u);
        uint32_t a = (uint32_t)(uintptr_t)from + (uint32_t)moved, b = (uint32_t)(uintptr_t)to + (uint32_t)moved;
        if (src_here || !in_program(a, chunk, false))
            memcpy(bounce, (const void *)(uintptr_t)a, chunk);
        else if (w32_ntk_copy(src, a, (uint32_t)(uintptr_t)bounce, chunk, 0) != chunk)
            st = STATUS_PARTIAL_COPY;
        if (st)
            break;
        if (dst_here || !in_program(b, chunk, false))
            memcpy((void *)(uintptr_t)b, bounce, chunk);
        else if (w32_ntk_copy(dst, b, (uint32_t)(uintptr_t)bounce, chunk, 1) != chunk)
            st = STATUS_PARTIAL_COPY;
        if (!st)
            moved += chunk;
    }
    kfree(bounce);
    if (done)
        *done = moved;
    return st;
}

struct client_id {
    uint64_t process, thread;
};

static MS NTSTATUS ZwOpenProcess(void **h, uint32_t access, const struct obj_attr *oa, const struct client_id *cid)
{
    (void)access, (void)oa;
    void *p;
    if (!h || !cid)
        return STATUS_INVALID_PARAMETER;
    NTSTATUS st = PsLookupProcessByProcessId(cid->process, &p);
    return st ? st : ObOpenObjectByPointer(p, 0, NULL, access, NULL, 0, h);
}

/* NtCurrentProcess() or a handle from ZwOpenProcess / ObOpenObjectByPointer */
static void *process_of_handle(void *h)
{
    if ((intptr_t)h == -1)
        return fake_process;
    void *o = object_of_handle(h);
    if (o == fake_process || o == system_process)
        return o;
    for (int i = 0; i < MAX_PROCS; i++)
        if (o && procs[i].obj == o)
            return o;
    return NULL;
}

static MS NTSTATUS ZwQueryInformationProcess(void *h, uint32_t cls, void *out, uint32_t len, uint32_t *ret)
{
    void *p = process_of_handle(h);
    if (!p)
        return STATUS_INVALID_HANDLE;
    uint32_t pid = pid_of_process(p), wide = 1;
    char name[64] = "System";
    if (pid != 4 && !w32_ntk_process(pid, name, sizeof(name), &wide))
        return STATUS_PROCESS_IS_TERMINATING;
    uint8_t b[600] = {0};
    uint32_t need;
    switch (cls) {
    case 0: { /* ProcessBasicInformation */
        uint64_t peb = pid == 4 ? 0 : w32_ntk_peb(pid), id = pid, mask = 1, prio = 8;
        int32_t exit = STATUS_PENDING;
        memcpy(b, &exit, 4);
        memcpy(b + 8, &peb, 8);
        memcpy(b + 16, &mask, 8);
        memcpy(b + 24, &prio, 4);
        memcpy(b + 32, &id, 8);
        need = 48;
        break;
    }
    case 26: { /* ProcessWow64Information: the 32-bit PEB of a 32-bit program */
        uint64_t peb = pid != 4 && !wide ? w32_ntk_peb(pid) : 0;
        memcpy(b, &peb, 8);
        need = 8;
        break;
    }
    case 27:   /* ProcessImageFileName: a UNICODE_STRING and its text */
    case 43: { /* ProcessImageFileNameWin32 */
        char path[300];
        ksnprintf(path, sizeof(path), cls == 27 ? "\\Device\\HarddiskVolume1\\%s" : "C:\\%s", name);
        size_t n = strlen(path);
        struct ustr *u = (struct ustr *)b;
        u->len = (uint16_t)(n * 2), u->max = (uint16_t)(n * 2 + 2);
        uint16_t *w = (uint16_t *)(b + 16);
        for (size_t i = 0; i < n; i++)
            w[i] = (uint8_t)path[i];
        need = 16 + (uint32_t)n * 2 + 2;
        if (len >= need)
            u->buf = (uint16_t *)((uint8_t *)out + 16);
        break;
    }
    case 36: /* ProcessBreakOnTermination */
    case 7:  /* ProcessDebugPort */
    case 30: /* ProcessDebugObjectHandle */
        need = cls == 36 ? 4 : 8;
        break;
    default:
        return STATUS_INVALID_INFO_CLASS;
    }
    if (ret)
        *ret = need;
    if (len < need)
        return STATUS_INFO_LENGTH_MISMATCH;
    memcpy(out, b, need);
    if (cls == 30)
        return (NTSTATUS)0xc0000353u; /* STATUS_PORT_NOT_SET: no debugger */
    return STATUS_SUCCESS;
}

/* ---- memory in the calling program (NtCurrentProcess() only) */

static MS NTSTATUS ZwAllocateVirtualMemory(void *h, void **base, uint64_t zero_bits, uint64_t *size, uint32_t type,
                                           uint32_t protect)
{
    (void)zero_bits;
    if ((intptr_t)h != -1 && process_of_handle(h) != fake_process)
        return STATUS_NOT_SUPPORTED;
    if (!base || !size || !*size || *size > 0xffffffffu || (uint64_t)(uintptr_t)*base > 0xffffffffu)
        return STATUS_INVALID_PARAMETER;
    uint32_t want = (uint32_t)(uintptr_t)*base, n = (uint32_t)*size;
    uint32_t at = w32_ntk_alloc(want, n, type, protect);
    if (!at)
        return (NTSTATUS)0xc0000017u; /* STATUS_NO_MEMORY */
    uint32_t start = want ? want & ~4095u : at, end = want ? (want + n + 4095u) & ~4095u : at + ((n + 4095u) & ~4095u);
    *base = (void *)(uintptr_t)start;
    *size = end - start;
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwFreeVirtualMemory(void *h, void **base, uint64_t *size, uint32_t type)
{
    if ((intptr_t)h != -1 && process_of_handle(h) != fake_process)
        return STATUS_NOT_SUPPORTED;
    if (!base || !size)
        return STATUS_INVALID_PARAMETER;
    return w32_ntk_free((uint32_t)(uintptr_t)*base, (uint32_t)*size, type) ? STATUS_SUCCESS
                                                                            : (NTSTATUS)0xc000009fu;
}

/* MemoryBasicInformation (class 0) in the 64-bit layout */
static MS NTSTATUS ZwQueryVirtualMemory(void *h, const void *addr, uint32_t cls, void *out, uint64_t len,
                                        uint64_t *ret)
{
    if ((intptr_t)h != -1 && process_of_handle(h) != fake_process)
        return STATUS_NOT_SUPPORTED;
    if (cls != 0)
        return STATUS_INVALID_INFO_CLASS;
    if (len < 48)
        return STATUS_INFO_LENGTH_MISMATCH;
    uint32_t m[7];
    if ((uint64_t)(uintptr_t)addr > 0xffffffffu || !w32_ntk_query((uint32_t)(uintptr_t)addr, m))
        return STATUS_INVALID_PARAMETER;
    uint8_t *b = out;
    memset(b, 0, 48);
    uint64_t base = m[0], alloc = m[1], size = m[3];
    memcpy(b, &base, 8);
    memcpy(b + 8, &alloc, 8);
    memcpy(b + 16, &m[2], 4);
    memcpy(b + 24, &size, 8);
    memcpy(b + 32, &m[4], 4);
    memcpy(b + 36, &m[5], 4);
    memcpy(b + 40, &m[6], 4);
    if (ret)
        *ret = 48;
    return STATUS_SUCCESS;
}

/* the processor's floating point and vector state. A driver runs as a call from the program (whose ABI already
   treats the vector registers it may touch as clobbered) or on a driver thread or in an ISR, both of which the
   host saves and restores whole, so there is nothing more to keep here */
static MS NTSTATUS KeSaveExtendedProcessorState(uint64_t mask, void *save)
{
    (void)mask;
    memset(save, 0, 0x20);
    return STATUS_SUCCESS;
}

static MS void KeRestoreExtendedProcessorState(void *save)
{
    (void)save;
}

static MS NTSTATUS KeSaveFloatingPointState(void *save)
{
    (void)save;
    return STATUS_SUCCESS;
}

#define NTPROC_EXPORTS                                                                                       \
    E(ZwCreateFile), E(ZwOpenFile), E(ZwReadFile), E(ZwWriteFile), E(ZwQueryInformationFile),                 \
        E(ZwSetInformationFile), E(ZwDeleteFile), E(ZwQueryFullAttributesFile),                               \
        A("ZwFlushBuffersFile", status_ok), A("NtCreateFile", ZwCreateFile), A("NtReadFile", ZwReadFile),     \
        A("NtWriteFile", ZwWriteFile), A("NtQueryInformationFile", ZwQueryInformationFile),                   \
        A("NtSetInformationFile", ZwSetInformationFile), A("NtClose", ZwClose), E(PsGetProcessId),           \
        E(PsLookupProcessByProcessId), E(PsGetProcessImageFileName), E(PsGetProcessPeb),                     \
        E(PsGetProcessExitStatus), E(PsIsProcessBeingDebugged), E(PsIsSystemProcess),                       \
        E(PsGetProcessWow64Process), E(KeStackAttachProcess), E(KeUnstackDetachProcess), E(KeAttachProcess), \
        E(KeDetachProcess), E(MmCopyVirtualMemory), E(ZwOpenProcess), A("NtOpenProcess", ZwOpenProcess),     \
        E(ZwQueryInformationProcess), A("NtQueryInformationProcess", ZwQueryInformationProcess),             \
        E(ZwAllocateVirtualMemory), E(ZwFreeVirtualMemory), E(ZwQueryVirtualMemory),                         \
        A("PsInitialSystemProcess", &v_initial_system_process), E(KeSaveExtendedProcessorState),             \
        E(KeRestoreExtendedProcessorState), E(KeSaveFloatingPointState),                                     \
        A("KeRestoreFloatingPointState", status_ok)
