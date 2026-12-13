/* fltmgr.sys: file-system minifilters. Antivirus scanners, backup and sync tools, encryption and data-loss
   products ship a minifilter: a driver that calls FltRegisterFilter and FltStartFiltering and then sees every
   file operation of every program (open, read, write, rename, delete, close) before and after it happens, and
   may refuse it, change it or answer it itself. Here the Windows programs' file calls (kernel/win32/files.c)
   pass through each started filter in the order they registered, on the one volume (\Device\HarddiskVolume1,
   C:); a filter's user-mode half talks to it through a communication port (fltlib.dll's
   FilterConnectCommunicationPort, FilterSendMessage, FilterGetMessage, FilterReplyMessage, in
   kernel/win32/filter.c). Contexts (instance, stream, stream-handle, file, volume) hang off our own objects;
   a file's stream (its FsContext) is shared by every open of the same file, as on NTFS. Included by ntk.c
   after ntextra.inc. */

#define FLT_MAGIC 0x52544c46u /* "FLTR" */
#define FLT_MAX_FILTERS 8
#define FLT_MAX_OPS 40
#define FLT_MAX_PORTS 8
#define FLT_MAX_CLIENTS 16
#define FLT_VOLUME_NAME "\\Device\\HarddiskVolume1"
#define STATUS_FLT_DO_NOT_ATTACH ((NTSTATUS)0xc01c000fu)
#define STATUS_FLT_INSTANCE_NOT_FOUND ((NTSTATUS)0xc01c0014u)
#define STATUS_FLT_CONTEXT_ALREADY_DEFINED ((NTSTATUS)0xc01c0002u)
#define STATUS_FLT_NO_HANDLER_DEFINED ((NTSTATUS)0xc01c0001u)
#define STATUS_FLT_DELETING_OBJECT ((NTSTATUS)0xc01c000bu)
#define STATUS_PORT_DISCONNECTED_ ((NTSTATUS)0xc0000037u)
#define STATUS_FLT_NOT_INITIALIZED ((NTSTATUS)0xc01c0007u)
#define STATUS_FLT_CONTEXT_ALLOCATION_NOT_FOUND_ ((NTSTATUS)0xc01c0016u)
#define STATUS_FLT_INSTANCE_ALTITUDE_COLLISION_ ((NTSTATUS)0xc01c0011u)
#define STATUS_FLT_DO_NOT_DETACH_ ((NTSTATUS)0xc01c0010u)
#define STATUS_FLT_FILTER_NOT_FOUND_ ((NTSTATUS)0xc01c0013u)
#define STATUS_NO_MORE_ENTRIES_ ((NTSTATUS)0x8000001au)
#define STATUS_CONNECTION_COUNT_LIMIT_ ((NTSTATUS)0xc0000246u)

#define FLT_PREOP_SUCCESS_WITH_CALLBACK 0
#define FLT_PREOP_SUCCESS_NO_CALLBACK 1
#define FLT_PREOP_PENDING 2
#define FLT_PREOP_DISALLOW_FASTIO 3
#define FLT_PREOP_COMPLETE 4
#define FLT_PREOP_SYNCHRONIZE 5
#define FLT_POSTOP_FINISHED_PROCESSING 0
#define FLT_POSTOP_MORE_PROCESSING_REQUIRED 1

#define FLTFL_CALLBACK_DATA_IRP_OPERATION 0x1u
#define FLTFL_CALLBACK_DATA_POST_OPERATION 0x40000000u
#define FLTFL_CALLBACK_DATA_DIRTY 0x80000000u

#define FLT_CONTEXT_VOLUME 0x1
#define FLT_CONTEXT_INSTANCE 0x2
#define FLT_CONTEXT_FILE 0x4
#define FLT_CONTEXT_STREAM 0x8
#define FLT_CONTEXT_STREAMHANDLE 0x10
#define FLT_CONTEXT_TRANSACTION 0x20
#define FLT_CONTEXT_SECTION 0x40
#define FLT_CONTEXT_END 0xffff

#define IRP_MJ_SET_INFORMATION 0x06
#define IRP_MJ_CLEANUP 0x12
#define IRP_MJ_OPERATION_END 0x80

/* the layouts drivers read */

struct flt_iopb { /* FLT_IO_PARAMETER_BLOCK */
    uint32_t irp_flags;
    uint8_t major, minor, op_flags, reserved;
    void *target_file, *target_instance;
    uint64_t params[6]; /* FLT_PARAMETERS: Create, Read, Write, SetFileInformation ... */
};
_Static_assert(__builtin_offsetof(struct flt_iopb, params) == 0x18, "FLT_IO_PARAMETER_BLOCK");

struct flt_data { /* FLT_CALLBACK_DATA */
    uint32_t flags, pad;
    void *thread;
    struct flt_iopb *iopb;
    struct iosb io;
    void *tag;
    void *filter_ctx[4];
    int8_t requestor_mode;
    uint8_t pad2[7];
};
_Static_assert(__builtin_offsetof(struct flt_data, io) == 0x18, "FLT_CALLBACK_DATA");
_Static_assert(__builtin_offsetof(struct flt_data, requestor_mode) == 0x50, "FLT_CALLBACK_DATA");

struct flt_related { /* FLT_RELATED_OBJECTS */
    uint16_t size, txn_ctx;
    uint32_t pad;
    void *filter, *volume, *instance, *file, *txn;
};
_Static_assert(sizeof(struct flt_related) == 0x30, "FLT_RELATED_OBJECTS");

struct flt_op_reg { /* FLT_OPERATION_REGISTRATION */
    uint8_t major, pad[3];
    uint32_t flags;
    void *pre, *post, *reserved;
};
_Static_assert(sizeof(struct flt_op_reg) == 0x20, "FLT_OPERATION_REGISTRATION");

struct flt_ctx_reg { /* FLT_CONTEXT_REGISTRATION */
    uint16_t type, flags;
    uint32_t pad;
    void *cleanup;
    size_t size;
    uint32_t tag, pad2;
    void *allocate, *free, *reserved;
};
_Static_assert(sizeof(struct flt_ctx_reg) == 0x38, "FLT_CONTEXT_REGISTRATION");

struct flt_registration { /* FLT_REGISTRATION */
    uint16_t size, version;
    uint32_t flags;
    const struct flt_ctx_reg *contexts;
    const struct flt_op_reg *ops;
    void *filter_unload, *instance_setup, *query_teardown, *teardown_start, *teardown_complete;
    void *gen_name, *normalize_component, *normalize_cleanup, *txn_notify, *normalize_component_ex,
        *section_notify;
};

struct flt_name_info { /* FLT_FILE_NAME_INFORMATION */
    uint16_t size, parsed;
    uint32_t format;
    struct ustr name, volume, share, extension, stream, final_component, parent_dir;
};
_Static_assert(sizeof(struct flt_name_info) == 0x78, "FLT_FILE_NAME_INFORMATION");

/* ours */

struct flt_volume {
    uint32_t magic;
    struct ustr name;
    struct dev_obj *disk;
};

struct flt_instance {
    uint32_t magic;
    struct flt_filter *filter;
    bool attached;
};

struct flt_filter {
    uint32_t magic;
    bool used, started, unloading;
    struct drv_obj *driver;
    struct flt_registration reg;
    struct flt_op_reg ops[FLT_MAX_OPS];
    int op_count;
    struct flt_ctx_reg contexts[16];
    int context_count;
    struct flt_instance instance;
};

struct flt_stream { /* what FsContext points at: one per file, shared by its opens */
    char vfs[PATH_MAX_LEN];
    char win[PATH_MAX_LEN]; /* C:\dir\file */
    int refs;
    bool deleted;
    struct flt_stream *next;
};

struct flt_file { /* a FILE_OBJECT, then ours */
    struct file_obj fo;
    uint32_t magic;
    struct flt_stream *stream;
    struct ustr *name; /* FileName: \dir\file */
    bool cancelled;
    struct file *f; /* FltReadFile and FltWriteFile on it */
};
#define FLT_FILE_NAME_OFFSET 0x58

struct flt_ctx { /* the header before a context's memory */
    uint32_t magic;
    uint16_t type;
    int refs;
    bool linked;
    struct flt_filter *filter;
    void *owner; /* the instance, volume, stream or file object it is set on */
    void *cleanup;
    struct flt_ctx *next;
    uint64_t align;
};

struct flt_op { /* a callback data block, its parameters and what we track from pre to post */
    struct flt_data data;
    struct flt_iopb iopb;
    struct {
        void *qos, *access_state;
        uint32_t desired, full_options;
    } sec;
    struct ntk_fop *fop;
    struct flt_filter *callers[FLT_MAX_FILTERS]; /* the filters whose post-operation runs, in pre order */
    void *ctxs[FLT_MAX_FILTERS];
    int count;
    bool pended, pend_done, post_pended, post_done;
    int pend_result;
    void *pend_ctx;
    uint8_t rename_buf[0x14 + PATH_MAX_LEN * 2];
};

static struct flt_filter flt_filters[FLT_MAX_FILTERS];
static int flt_order[FLT_MAX_FILTERS], flt_ordered; /* started filters, by registration */
static struct flt_volume flt_volume = {FLT_MAGIC, {0}, NULL};
static struct flt_stream *flt_streams;
static struct flt_ctx *flt_contexts;

uint32_t w32_ntk_yield(void); /* kernel/win32/filter.c: lets other programs run a moment */

/* ---- waiting inside a driver's call: other programs (a scanner answering a port) run meanwhile */

static void flt_run_deferred(void);

static void flt_yield(void)
{
    uint64_t gs = rdmsr_(0xc0000101u);
    uint32_t pid = caller_pid, tid = caller_tid;
    bool c32 = caller_32;
    flt_run_deferred();
    if (threads_live)
        run_threads();
    if (!w32_ntk_yield())
        hal_sleep_ms(1);
    wrmsr_(0xc0000101u, gs);
    caller_pid = pid, caller_tid = tid, caller_32 = c32;
}

static bool flt_wait(volatile bool *flag, uint64_t ms)
{
    uint64_t end = hal_ticks_ms() + ms;
    while (!*flag && hal_ticks_ms() < end)
        flt_yield();
    return *flag;
}

/* ---- deferred work: FltQueueDeferredIoWorkItem, FltQueueGenericWorkItem run after the callback returns */

struct flt_work {
    void *routine, *object, *context;
    bool generic, queued;
    struct flt_work *next;
};
static struct flt_work *flt_work_queue;

static void flt_run_deferred(void)
{
    while (flt_work_queue) {
        struct flt_work *w = flt_work_queue;
        flt_work_queue = w->next;
        w->queued = false;
        typedef void(MS * work_fn)(void *, void *, void *);
        DRIVER_CALL((((work_fn)w->routine)(w, w->object, w->context), 0));
    }
}

static MS void *FltAllocateDeferredIoWorkItem(void)
{
    return kzalloc(sizeof(struct flt_work));
}

static MS void *FltAllocateGenericWorkItem(void)
{
    return FltAllocateDeferredIoWorkItem();
}

static MS void FltFreeDeferredIoWorkItem(void *w)
{
    kfree(w);
}

static NTSTATUS flt_queue(struct flt_work *w, void *object, void *routine, void *context)
{
    if (!w || !routine)
        return STATUS_INVALID_PARAMETER;
    w->routine = routine, w->object = object, w->context = context, w->queued = true, w->next = NULL;
    struct flt_work **tail = &flt_work_queue;
    while (*tail)
        tail = &(*tail)->next;
    *tail = w;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltQueueDeferredIoWorkItem(void *w, void *data, void *routine, uint32_t type,
                                              void *context)
{
    (void)type;
    return flt_queue(w, data, routine, context);
}

static MS NTSTATUS FltQueueGenericWorkItem(void *w, void *object, void *routine, uint32_t type, void *context)
{
    (void)type;
    return flt_queue(w, object, routine, context);
}

/* ---- objects */

static struct flt_filter *flt_filter_of(void *p)
{
    struct flt_filter *f = p;
    return f && f >= flt_filters && f < flt_filters + FLT_MAX_FILTERS && f->used ? f : NULL;
}

static struct flt_filter *flt_of_instance(void *p)
{
    struct flt_instance *i = p;
    for (int k = 0; k < FLT_MAX_FILTERS; k++)
        if (flt_filters[k].used && &flt_filters[k].instance == i)
            return &flt_filters[k];
    return NULL;
}

static struct flt_file *flt_file_of(void *p)
{
    struct flt_file *f = p;
    return f && f->magic == FLT_MAGIC ? f : NULL;
}

static void flt_volume_init(void)
{
    if (!flt_volume.name.buf) {
        struct ustr *u = widen(FLT_VOLUME_NAME);
        if (u)
            flt_volume.name = *u;
    }
}

static void flt_related_for(struct flt_related *r, struct flt_filter *f, void *file)
{
    *r = (struct flt_related){
        .size = sizeof(*r), .filter = f, .volume = &flt_volume, .instance = &f->instance, .file = file};
}

/* ---- contexts */

static struct flt_ctx *flt_ctx_of(void *ctx)
{
    struct flt_ctx *c = ctx ? (struct flt_ctx *)ctx - 1 : NULL;
    return c && c->magic == FLT_MAGIC ? c : NULL;
}

static void flt_ctx_release(struct flt_ctx *c)
{
    if (!c || --c->refs > 0)
        return;
    if (c->cleanup) {
        typedef void(MS * cleanup_fn)(void *, uint16_t);
        DRIVER_CALL((((cleanup_fn)c->cleanup)(c + 1, c->type), 0));
    }
    c->magic = 0;
    kfree(c);
}

static void flt_ctx_unlink(struct flt_ctx *c)
{
    for (struct flt_ctx **pp = &flt_contexts; *pp; pp = &(*pp)->next)
        if (*pp == c) {
            *pp = c->next;
            c->linked = false;
            flt_ctx_release(c);
            return;
        }
}

/* the contexts on an object go with it: a stream closed for the last time, a filter unloading */
static void flt_ctx_drop(struct flt_filter *f, void *owner)
{
    for (struct flt_ctx **pp = &flt_contexts; *pp;) {
        struct flt_ctx *c = *pp;
        if ((f && c->filter != f) || (owner && c->owner != owner)) {
            pp = &c->next;
            continue;
        }
        *pp = c->next;
        c->linked = false;
        flt_ctx_release(c);
    }
}

static struct flt_ctx *flt_ctx_find(struct flt_filter *f, uint16_t type, void *owner)
{
    for (struct flt_ctx *c = flt_contexts; c; c = c->next)
        if (c->filter == f && c->type == type && c->owner == owner)
            return c;
    return NULL;
}

static MS NTSTATUS FltAllocateContext(void *filter, uint16_t type, size_t size, uint32_t pool, void **out)
{
    (void)pool;
    struct flt_filter *f = flt_filter_of(filter);
    if (!f || !out)
        return STATUS_INVALID_PARAMETER;
    const struct flt_ctx_reg *r = NULL;
    for (int i = 0; i < f->context_count && !r; i++)
        if (f->contexts[i].type == type)
            r = &f->contexts[i];
    if (!r)
        return STATUS_FLT_CONTEXT_ALLOCATION_NOT_FOUND_;
    struct flt_ctx *c = kzalloc(sizeof(*c) + MAX(size, (size_t)8));
    if (!c)
        return STATUS_INSUFFICIENT_RESOURCES;
    *c = (struct flt_ctx){.magic = FLT_MAGIC, .type = type, .refs = 1, .filter = f, .cleanup = r->cleanup};
    *out = c + 1;
    return STATUS_SUCCESS;
}

static MS void FltReleaseContext(void *ctx)
{
    flt_ctx_release(flt_ctx_of(ctx));
}

static MS void FltReferenceContext(void *ctx)
{
    struct flt_ctx *c = flt_ctx_of(ctx);
    if (c)
        c->refs++;
}

static MS void FltDeleteContext(void *ctx)
{
    struct flt_ctx *c = flt_ctx_of(ctx);
    if (c && c->linked)
        flt_ctx_unlink(c);
}

/* FLT_SET_CONTEXT_REPLACE_IF_EXISTS 0, FLT_SET_CONTEXT_KEEP_IF_EXISTS 1 */
static NTSTATUS flt_ctx_set(void *instance, uint16_t type, void *owner, uint32_t op, void *ctx, void **old)
{
    struct flt_filter *f = flt_of_instance(instance);
    struct flt_ctx *c = flt_ctx_of(ctx);
    if (old)
        *old = NULL;
    if (!f || !c || !owner || c->type != type)
        return STATUS_INVALID_PARAMETER;
    struct flt_ctx *have = flt_ctx_find(f, type, owner);
    if (have && op == 1) {
        if (old) {
            have->refs++;
            *old = have + 1;
        }
        return STATUS_FLT_CONTEXT_ALREADY_DEFINED;
    }
    if (have) {
        if (old) {
            have->refs++;
            *old = have + 1;
        }
        flt_ctx_unlink(have);
    }
    c->owner = owner;
    c->refs++; /* the link's */
    c->linked = true;
    c->next = flt_contexts;
    flt_contexts = c;
    return STATUS_SUCCESS;
}

static NTSTATUS flt_ctx_get(void *instance, uint16_t type, void *owner, void **out)
{
    struct flt_filter *f = flt_of_instance(instance);
    if (out)
        *out = NULL;
    if (!f || !out)
        return STATUS_INVALID_PARAMETER;
    struct flt_ctx *c = owner ? flt_ctx_find(f, type, owner) : NULL;
    if (!c)
        return STATUS_NOT_FOUND;
    c->refs++;
    *out = c + 1;
    return STATUS_SUCCESS;
}

static void *flt_stream_key(void *file)
{
    struct flt_file *ff = flt_file_of(file);
    return ff ? (void *)ff->stream : NULL;
}

static MS NTSTATUS FltSetInstanceContext(void *instance, uint32_t op, void *ctx, void **old)
{
    return flt_ctx_set(instance, FLT_CONTEXT_INSTANCE, instance, op, ctx, old);
}

static MS NTSTATUS FltGetInstanceContext(void *instance, void **out)
{
    return flt_ctx_get(instance, FLT_CONTEXT_INSTANCE, instance, out);
}

static MS NTSTATUS FltSetVolumeContext(void *volume, uint32_t op, void *ctx, void **old)
{
    struct flt_ctx *c = flt_ctx_of(ctx);
    return c ? flt_ctx_set(&c->filter->instance, FLT_CONTEXT_VOLUME, volume, op, ctx, old)
             : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FltGetVolumeContext(void *filter, void *volume, void **out)
{
    struct flt_filter *f = flt_filter_of(filter);
    return f ? flt_ctx_get(&f->instance, FLT_CONTEXT_VOLUME, volume, out) : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FltSetStreamContext(void *instance, void *file, uint32_t op, void *ctx, void **old)
{
    return flt_ctx_set(instance, FLT_CONTEXT_STREAM, flt_stream_key(file), op, ctx, old);
}

static MS NTSTATUS FltGetStreamContext(void *instance, void *file, void **out)
{
    return flt_ctx_get(instance, FLT_CONTEXT_STREAM, flt_stream_key(file), out);
}

static MS NTSTATUS FltSetFileContext(void *instance, void *file, uint32_t op, void *ctx, void **old)
{
    return flt_ctx_set(instance, FLT_CONTEXT_FILE, flt_stream_key(file), op, ctx, old);
}

static MS NTSTATUS FltGetFileContext(void *instance, void *file, void **out)
{
    return flt_ctx_get(instance, FLT_CONTEXT_FILE, flt_stream_key(file), out);
}

static MS NTSTATUS FltSetStreamHandleContext(void *instance, void *file, uint32_t op, void *ctx, void **old)
{
    return flt_ctx_set(instance, FLT_CONTEXT_STREAMHANDLE, flt_file_of(file), op, ctx, old);
}

static MS NTSTATUS FltGetStreamHandleContext(void *instance, void *file, void **out)
{
    return flt_ctx_get(instance, FLT_CONTEXT_STREAMHANDLE, flt_file_of(file), out);
}

static void flt_delete_one(void *instance, uint16_t type, void *owner, void **old)
{
    struct flt_filter *f = flt_of_instance(instance);
    struct flt_ctx *c = f && owner ? flt_ctx_find(f, type, owner) : NULL;
    if (old)
        *old = NULL;
    if (!c)
        return;
    if (old) {
        c->refs++;
        *old = c + 1;
    }
    flt_ctx_unlink(c);
}

static MS NTSTATUS FltDeleteStreamContext(void *instance, void *file, void **old)
{
    flt_delete_one(instance, FLT_CONTEXT_STREAM, flt_stream_key(file), old);
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltDeleteStreamHandleContext(void *instance, void *file, void **old)
{
    flt_delete_one(instance, FLT_CONTEXT_STREAMHANDLE, flt_file_of(file), old);
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltDeleteFileContext(void *instance, void *file, void **old)
{
    flt_delete_one(instance, FLT_CONTEXT_FILE, flt_stream_key(file), old);
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltDeleteInstanceContext(void *instance, void **old)
{
    flt_delete_one(instance, FLT_CONTEXT_INSTANCE, instance, old);
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltDeleteVolumeContext(void *filter, void *volume, void **old)
{
    struct flt_filter *f = flt_filter_of(filter);
    if (f)
        flt_delete_one(&f->instance, FLT_CONTEXT_VOLUME, volume, old);
    return STATUS_SUCCESS;
}

static MS uint8_t FltSupportsStreamContexts(void *file)
{
    return flt_file_of(file) != NULL;
}

static MS uint8_t FltSupportsStreamHandleContexts(void *file)
{
    return flt_file_of(file) != NULL;
}

static MS uint8_t FltSupportsFileContexts(void *file)
{
    return flt_file_of(file) != NULL;
}

static MS NTSTATUS FltSupportsFileContextsEx(void *file, void *instance)
{
    (void)instance;
    return flt_file_of(file) ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

/* ---- streams and file objects */

static struct flt_stream *flt_stream_get(const char *vfs, const char *win)
{
    for (struct flt_stream *s = flt_streams; s; s = s->next)
        if (!s->deleted && !str_casecmp(s->vfs, vfs)) {
            s->refs++;
            return s;
        }
    struct flt_stream *s = kzalloc(sizeof(*s));
    if (!s)
        return NULL;
    str_copy(s->vfs, vfs, sizeof(s->vfs));
    str_copy(s->win, win, sizeof(s->win));
    s->refs = 1;
    s->next = flt_streams;
    flt_streams = s;
    return s;
}

static void flt_stream_free(struct flt_stream *s)
{
    flt_ctx_drop(NULL, s); /* stream and file contexts */
    for (struct flt_stream **pp = &flt_streams; *pp; pp = &(*pp)->next)
        if (*pp == s) {
            *pp = s->next;
            break;
        }
    kfree(s);
}

/* The last close keeps the stream, with its contexts, for the next open of the same file, as NTFS keeps a
   closed file's FCB while it is cached: scanners count on a stream context outliving one handle. A deleted or
   renamed file's stream goes; past FLT_CACHED_STREAMS closed ones, the oldest goes. */
#define FLT_CACHED_STREAMS 32
static void flt_stream_put(struct flt_stream *s)
{
    if (!s || --s->refs > 0)
        return;
    if (s->deleted) {
        flt_stream_free(s);
        return;
    }
    int closed = 0;
    struct flt_stream *oldest =
        NULL; /* new streams go first, so the last closed one in the list is the oldest */
    for (struct flt_stream *t = flt_streams; t; t = t->next)
        if (!t->refs)
            closed++, oldest = t;
    if (closed > FLT_CACHED_STREAMS && oldest)
        flt_stream_free(oldest);
}

/* "C:\dir\file" past its drive: "\dir\file" */
static const char *flt_tail(const char *win)
{
    if (win[0] && win[1] == ':')
        win += 2;
    return *win ? win : "\\";
}

static struct flt_file *flt_file_new(const char *vfs, const char *win)
{
    struct flt_file *ff = kzalloc(sizeof(*ff));
    if (!ff)
        return NULL;
    ff->stream = flt_stream_get(vfs, win);
    ff->name = widen(flt_tail(win));
    if (!ff->stream || !ff->name) {
        flt_stream_put(ff->stream);
        kfree(ff->name);
        kfree(ff);
        return NULL;
    }
    ff->magic = FLT_MAGIC;
    ff->fo.type = 5; /* IO_TYPE_FILE */
    ff->fo.size = 0xd8;
    ff->fo.fs_context = ff->stream;
    memcpy((uint8_t *)&ff->fo + FLT_FILE_NAME_OFFSET, ff->name, sizeof(struct ustr));
    return ff;
}

static void flt_file_free(struct flt_file *ff)
{
    if (!ff)
        return;
    flt_ctx_drop(NULL, ff); /* stream-handle contexts */
    if (ff->f)
        vfs_close(ff->f);
    flt_stream_put(ff->stream);
    kfree(ff->name);
    ff->magic = 0;
    kfree(ff);
}

/* ---- names */

struct flt_name {
    struct flt_name_info info;
    int refs;
    uint16_t buf[];
};

static void flt_sub(struct ustr *u, const uint16_t *base, size_t from, size_t to)
{
    u->buf = (uint16_t *)base + from;
    u->len = u->max = (uint16_t)((to - from) * 2u);
}

static struct flt_name *flt_name_make(const char *device_path, uint32_t format)
{
    size_t n = strlen(device_path), vol = strlen(FLT_VOLUME_NAME);
    struct flt_name *nm = kzalloc(sizeof(*nm) + (n + 1) * 2);
    if (!nm)
        return NULL;
    for (size_t i = 0; i < n; i++)
        nm->buf[i] = (uint8_t)device_path[i];
    nm->refs = 1;
    struct flt_name_info *fi = &nm->info;
    fi->size = sizeof(*fi);
    fi->format = format & 0xff;
    flt_sub(&fi->name, nm->buf, 0, n);
    flt_sub(&fi->volume, nm->buf, 0, MIN(vol, n));
    size_t slash = n;
    while (slash > vol && nm->buf[slash - 1] != '\\')
        slash--;
    flt_sub(&fi->parent_dir, nm->buf, MIN(vol, n), MAX(slash, MIN(vol, n)));
    flt_sub(&fi->final_component, nm->buf, MAX(slash, MIN(vol, n)), n);
    size_t dot = n;
    while (dot > slash && nm->buf[dot - 1] != '.')
        dot--;
    flt_sub(&fi->extension, nm->buf, dot > slash ? dot : n, n);
    flt_sub(&fi->stream, nm->buf, n, n);
    flt_sub(&fi->share, nm->buf, n, n);
    return nm;
}

static struct flt_name *flt_name_of_win(const char *win, uint32_t format)
{
    char full[PATH_MAX_LEN + 32];
    ksnprintf(full, sizeof(full), "%s%s", FLT_VOLUME_NAME, flt_tail(win));
    size_t n = strlen(full);
    if (n > strlen(FLT_VOLUME_NAME) + 1 && full[n - 1] == '\\')
        full[n - 1] = 0;
    return flt_name_make(full, format);
}

static MS NTSTATUS FltGetFileNameInformationUnsafe(void *file, void *instance, uint32_t options, void **out)
{
    (void)instance;
    struct flt_file *ff = flt_file_of(file);
    if (out)
        *out = NULL;
    if (!ff || !out)
        return STATUS_INVALID_PARAMETER;
    struct flt_name *nm = flt_name_of_win(ff->stream->win, options);
    if (!nm)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = &nm->info;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetFileNameInformation(struct flt_data *data, uint32_t options, void **out)
{
    if (!data || !data->iopb)
        return STATUS_INVALID_PARAMETER;
    return FltGetFileNameInformationUnsafe(data->iopb->target_file, NULL, options, out);
}

static MS NTSTATUS FltGetTunneledName(struct flt_data *data, void *name, void **out)
{
    (void)data, (void)name;
    if (out)
        *out = NULL;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetDestinationFileNameInformation(void *instance, void *file, void *root,
                                                        const uint16_t *name, uint32_t len, uint32_t options,
                                                        void **out)
{
    (void)instance, (void)file, (void)root;
    if (out)
        *out = NULL;
    if (!name || !out)
        return STATUS_INVALID_PARAMETER;
    char win[PATH_MAX_LEN];
    utf8_of(name, len / 2u, win, sizeof(win));
    const char *p = win;
    if (!str_ncasecmp(p, "\\??\\", 4))
        p += 4;
    struct flt_name *nm = flt_name_of_win(p, options);
    if (!nm)
        return STATUS_INSUFFICIENT_RESOURCES;
    *out = &nm->info;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltParseFileNameInformation(struct flt_name_info *fi)
{
    if (!fi)
        return STATUS_INVALID_PARAMETER;
    fi->parsed = 0xf; /* final component, extension, stream, parent directory */
    return STATUS_SUCCESS;
}

static MS void FltReleaseFileNameInformation(struct flt_name_info *fi)
{
    struct flt_name *nm = (struct flt_name *)fi;
    if (nm && --nm->refs <= 0)
        kfree(nm);
}

static MS void FltReferenceFileNameInformation(struct flt_name_info *fi)
{
    if (fi)
        ((struct flt_name *)fi)->refs++;
}

/* FltParseFileName: the extension, stream and last component of a name */
static MS NTSTATUS FltParseFileName(const struct ustr *name, struct ustr *ext, struct ustr *stream,
                                    struct ustr *final)
{
    if (!name)
        return STATUS_INVALID_PARAMETER;
    size_t n = name->len / 2u, slash = n, dot;
    while (slash > 0 && name->buf[slash - 1] != '\\')
        slash--;
    size_t colon = n;
    for (size_t i = slash; i < n; i++)
        if (name->buf[i] == ':') {
            colon = i;
            break;
        }
    for (dot = colon; dot > slash && name->buf[dot - 1] != '.'; dot--)
        ;
    if (final)
        flt_sub(final, name->buf, slash, n);
    if (stream)
        flt_sub(stream, name->buf, colon, n);
    if (ext)
        flt_sub(ext, name->buf, dot > slash ? dot : colon, colon);
    return STATUS_SUCCESS;
}

/* ---- the volume and instances */

static MS NTSTATUS FltGetVolumeFromInstance(void *instance, void **out)
{
    if (out)
        *out = flt_of_instance(instance) ? &flt_volume : NULL;
    return out && *out ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FltGetFilterFromInstance(void *instance, void **out)
{
    struct flt_filter *f = flt_of_instance(instance);
    if (out)
        *out = f;
    return f ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS FltGetVolumeFromFileObject(void *filter, void *file, void **out)
{
    (void)filter, (void)file;
    if (out)
        *out = &flt_volume;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetVolumeFromName(void *filter, const struct ustr *name, void **out)
{
    (void)filter, (void)name;
    flt_volume_init();
    if (out)
        *out = &flt_volume;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetVolumeName(void *volume, struct ustr *out, uint32_t *needed)
{
    (void)volume;
    flt_volume_init();
    uint32_t len = flt_volume.name.len;
    if (needed)
        *needed = len;
    if (!out || out->max < len)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(out->buf, flt_volume.name.buf, len);
    out->len = (uint16_t)len;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetVolumeGuidName(void *volume, struct ustr *out, uint32_t *needed)
{
    (void)volume;
    static const char guid[] = "\\??\\Volume{53796e74-684f-5300-0000-000000000001}";
    uint32_t len = (uint32_t)(sizeof(guid) - 1) * 2;
    if (needed)
        *needed = len;
    if (!out || out->max < len)
        return STATUS_BUFFER_TOO_SMALL;
    for (uint32_t i = 0; i < len / 2; i++)
        out->buf[i] = (uint8_t)guid[i];
    out->len = (uint16_t)len;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetDiskDeviceObject(void *volume, void **out)
{
    (void)volume;
    if (!flt_volume.disk && (flt_volume.disk = kzalloc(sizeof(struct dev_obj))))
        flt_volume.disk->type = 3, flt_volume.disk->size = sizeof(struct dev_obj),
        flt_volume.disk->device_type = 7;
    if (out)
        *out = flt_volume.disk;
    if (flt_volume.disk)
        flt_volume.disk->refs++;
    return flt_volume.disk ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* FLT_VOLUME_PROPERTIES: an NTFS volume on a disk */
static MS NTSTATUS FltGetVolumeProperties(void *volume, uint8_t *out, uint32_t len, uint32_t *ret)
{
    (void)volume;
    static const char *const names[3] = {"\\FileSystem\\Ntfs", "\\Ntfs", FLT_VOLUME_NAME};
    uint32_t need = 0x48;
    for (int i = 0; i < 3; i++)
        need += (uint32_t)strlen(names[i]) * 2;
    if (ret)
        *ret = need;
    if (!out || len < 0x48)
        return STATUS_BUFFER_TOO_SMALL;
    memset(out, 0, 0x48);
    uint32_t v = 8; /* FILE_DEVICE_DISK_FILE_SYSTEM */
    memcpy(out, &v, 4);
    uint16_t sector = 512;
    memcpy(out + 0x10, &sector, 2);
    if (len < need)
        return STATUS_BUFFER_OVERFLOW;
    uint16_t *w = (uint16_t *)(out + 0x48);
    for (int i = 0; i < 3; i++) {
        struct ustr *u = (struct ustr *)(out + 0x18 + i * 0x10);
        size_t n = strlen(names[i]);
        u->buf = w, u->len = u->max = (uint16_t)(n * 2);
        for (size_t k = 0; k < n; k++)
            *w++ = (uint8_t)names[i][k];
    }
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltIsVolumeWritable(void *volume, uint8_t *writable)
{
    (void)volume;
    if (writable)
        *writable = 1;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetFileSystemType(void *object, uint32_t *type)
{
    (void)object;
    if (type)
        *type = 2; /* FLT_FSTYPE_NTFS */
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltGetTopInstance(void *volume, void **out)
{
    (void)volume;
    for (int i = flt_ordered - 1; i >= 0; i--)
        if (flt_filters[flt_order[i]].instance.attached) {
            if (out)
                *out = &flt_filters[flt_order[i]].instance;
            return STATUS_SUCCESS;
        }
    return STATUS_NO_MORE_ENTRIES_;
}

static MS NTSTATUS FltGetBottomInstance(void *volume, void **out)
{
    (void)volume;
    for (int i = 0; i < flt_ordered; i++)
        if (flt_filters[flt_order[i]].instance.attached) {
            if (out)
                *out = &flt_filters[flt_order[i]].instance;
            return STATUS_SUCCESS;
        }
    return STATUS_NO_MORE_ENTRIES_;
}

static MS NTSTATUS FltGetVolumeInstanceFromName(void *filter, void *volume, const struct ustr *name,
                                                void **out)
{
    (void)volume, (void)name;
    struct flt_filter *f = flt_filter_of(filter);
    if (!f || !f->instance.attached)
        return STATUS_FLT_INSTANCE_NOT_FOUND;
    if (out)
        *out = &f->instance;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltEnumerateVolumes(void *filter, void **list, uint32_t size, uint32_t *count)
{
    (void)filter;
    flt_volume_init();
    if (count)
        *count = 1;
    if (!list || size < 1)
        return STATUS_BUFFER_TOO_SMALL;
    list[0] = &flt_volume;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltEnumerateInstances(void *volume, void *filter, void **list, uint32_t size,
                                         uint32_t *count)
{
    (void)volume;
    uint32_t n = 0;
    for (int i = 0; i < flt_ordered; i++) {
        struct flt_filter *f = &flt_filters[flt_order[i]];
        if (!f->instance.attached || (filter && f != filter))
            continue;
        if (list && n < size)
            list[n] = &f->instance;
        n++;
    }
    if (count)
        *count = n;
    return list && n > size ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
}

static MS NTSTATUS FltObjectReference(void *object)
{
    (void)object;
    return STATUS_SUCCESS;
}

static MS void FltObjectDereference(void *object)
{
    (void)object;
}

static MS void FltFreeVolumeList(void)
{
}

/* ---- attaching */

static void flt_detach(struct flt_filter *f, uint32_t reason)
{
    if (!f->instance.attached)
        return;
    struct flt_related r;
    flt_related_for(&r, f, NULL);
    typedef void(MS * teardown_fn)(struct flt_related *, uint32_t);
    if (f->reg.teardown_start)
        DRIVER_CALL((((teardown_fn)f->reg.teardown_start)(&r, reason), 0));
    if (f->reg.teardown_complete)
        DRIVER_CALL((((teardown_fn)f->reg.teardown_complete)(&r, reason), 0));
    f->instance.attached = false;
    flt_ctx_drop(f, &f->instance);
}

static NTSTATUS flt_attach(struct flt_filter *f, uint32_t flags)
{
    if (f->instance.attached)
        return STATUS_FLT_INSTANCE_ALTITUDE_COLLISION_;
    flt_volume_init();
    NTSTATUS s = STATUS_SUCCESS;
    if (f->reg.instance_setup) {
        struct flt_related r;
        flt_related_for(&r, f, NULL);
        typedef NTSTATUS(MS * setup_fn)(struct flt_related *, uint32_t, uint32_t, uint32_t);
        /* a disk file system (FILE_DEVICE_DISK_FILE_SYSTEM), NTFS */
        s = DRIVER_CALL(((setup_fn)f->reg.instance_setup)(&r, flags, 8, 2));
    }
    f->instance.attached = s >= 0;
    return s;
}

static MS NTSTATUS FltAttachVolume(void *filter, void *volume, const struct ustr *name, void **out)
{
    (void)volume, (void)name;
    struct flt_filter *f = flt_filter_of(filter);
    if (!f)
        return STATUS_INVALID_PARAMETER;
    NTSTATUS s = flt_attach(f, 2); /* FLTFL_INSTANCE_SETUP_MANUAL_ATTACHMENT */
    if (s >= 0 && out)
        *out = &f->instance;
    return s;
}

static MS NTSTATUS FltAttachVolumeAtAltitude(void *filter, void *volume, const struct ustr *altitude,
                                             const struct ustr *name, void **out)
{
    (void)altitude;
    return FltAttachVolume(filter, volume, name, out);
}

static MS NTSTATUS FltDetachVolume(void *filter, void *volume, const struct ustr *name)
{
    (void)volume, (void)name;
    struct flt_filter *f = flt_filter_of(filter);
    if (!f || !f->instance.attached)
        return STATUS_FLT_INSTANCE_NOT_FOUND;
    flt_detach(f, 1); /* FLTFL_INSTANCE_TEARDOWN_MANUAL */
    return STATUS_SUCCESS;
}

/* ---- registering */

static MS NTSTATUS FltRegisterFilter(struct drv_obj *driver, const struct flt_registration *reg, void **out)
{
    if (!driver || !reg || !out)
        return STATUS_INVALID_PARAMETER;
    struct flt_filter *f = NULL;
    for (int i = 0; i < FLT_MAX_FILTERS && !f; i++)
        if (!flt_filters[i].used)
            f = &flt_filters[i];
    if (!f)
        return STATUS_INSUFFICIENT_RESOURCES;
    memset(f, 0, sizeof(*f));
    size_t size = MIN((size_t)reg->size, sizeof(f->reg));
    memcpy(&f->reg, reg, size < 0x48 ? sizeof(f->reg) : size);
    if (size < sizeof(f->reg))
        memset((uint8_t *)&f->reg + size, 0, sizeof(f->reg) - size);
    for (const struct flt_op_reg *op = reg->ops;
         op && op->major != IRP_MJ_OPERATION_END && f->op_count < FLT_MAX_OPS; op++)
        f->ops[f->op_count++] = *op;
    for (const struct flt_ctx_reg *c = reg->contexts;
         c && c->type != FLT_CONTEXT_END && f->context_count < 16; c++)
        f->contexts[f->context_count++] = *c;
    f->magic = FLT_MAGIC;
    f->driver = driver;
    f->used = true;
    f->instance.magic = FLT_MAGIC;
    f->instance.filter = f;
    klog("fltmgr: filter registered by %p: %d operations, %d contexts", (void *)driver, f->op_count,
         f->context_count);
    *out = f;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltStartFiltering(void *filter)
{
    struct flt_filter *f = flt_filter_of(filter);
    if (!f)
        return STATUS_INVALID_PARAMETER;
    if (f->started)
        return STATUS_SUCCESS;
    f->started = true;
    flt_order[flt_ordered++] = (int)(f - flt_filters);
    NTSTATUS s = flt_attach(f, 1); /* FLTFL_INSTANCE_SETUP_AUTOMATIC_ATTACHMENT */
    klog("fltmgr: filter started, instance %s (%x)", f->instance.attached ? "attached" : "not attached",
         (uint32_t)s);
    return STATUS_SUCCESS;
}

static void flt_ports_drop(struct flt_filter *f);

static MS void FltUnregisterFilter(void *filter)
{
    struct flt_filter *f = flt_filter_of(filter);
    if (!f)
        return;
    flt_detach(f, 4); /* FLTFL_INSTANCE_TEARDOWN_FILTER_UNLOAD */
    flt_ports_drop(f);
    flt_ctx_drop(f, NULL);
    for (int i = 0; i < flt_ordered; i++)
        if (flt_order[i] == (int)(f - flt_filters)) {
            memmove(&flt_order[i], &flt_order[i + 1], (size_t)(flt_ordered - i - 1) * sizeof(int));
            flt_ordered--;
            break;
        }
    f->used = false;
    f->magic = 0;
}

/* a driver whose filter has an unload routine unloads through it (fltmc unload, FilterUnload) */
static bool flt_unload_driver(struct drv_obj *driver, NTSTATUS *result)
{
    for (int i = 0; i < FLT_MAX_FILTERS; i++) {
        struct flt_filter *f = &flt_filters[i];
        if (!f->used || f->driver != driver)
            continue;
        if (!f->reg.filter_unload) {
            *result = STATUS_FLT_DO_NOT_DETACH_;
            return true;
        }
        typedef NTSTATUS(MS * unload_fn)(uint32_t);
        *result = DRIVER_CALL(((unload_fn)f->reg.filter_unload)(0));
        if (*result >= 0 && f->used && f->driver == driver)
            FltUnregisterFilter(f); /* in case it did not */
        return true;
    }
    return false;
}

/* ---- the operations */

bool ntk_filtering(void)
{
    for (int i = 0; i < flt_ordered; i++)
        if (flt_filters[flt_order[i]].instance.attached)
            return true;
    return false;
}

static const struct flt_op_reg *flt_op_for(struct flt_filter *f, uint8_t major)
{
    for (int i = 0; i < f->op_count; i++)
        if (f->ops[i].major == major)
            return &f->ops[i];
    return NULL;
}

/* NT dispositions from Windows ones: CREATE_NEW 1 -> FILE_CREATE 2, CREATE_ALWAYS 2 -> FILE_OVERWRITE_IF 5,
   OPEN_EXISTING 3 -> FILE_OPEN 1, OPEN_ALWAYS 4 -> FILE_OPEN_IF 3, TRUNCATE_EXISTING 5 -> FILE_OVERWRITE 4 */
static uint32_t flt_disposition(uint32_t d)
{
    static const uint8_t map[6] = {1, 2, 5, 1, 3, 4};
    return d < 6 ? map[d] : 1;
}

static void flt_fill(struct flt_op *op, struct ntk_fop *fop, struct flt_file *ff)
{
    struct flt_iopb *p = &op->iopb;
    op->data.flags = FLTFL_CALLBACK_DATA_IRP_OPERATION;
    op->data.thread = fake_thread;
    op->data.iopb = p;
    op->data.requestor_mode = 1; /* UserMode */
    op->data.io.status = 0, op->data.io.info = 0;
    p->major = fop->major;
    p->minor = 0;
    p->target_file = ff;
    op->fop = fop;
    memset(p->params, 0, sizeof(p->params));
    switch (fop->major) {
    case IRP_MJ_CREATE: {
        op->sec.desired = fop->access;
        op->sec.full_options = fop->options;
        p->params[0] = (uint64_t)(uintptr_t)&op->sec;
        uint32_t options = (flt_disposition(fop->disposition) << 24) | (fop->options & 0xffffffu);
        uint32_t share_attr = (fop->attributes & 0xffffu) | (fop->share & 0xffffu) << 16;
        p->params[1] = options | (uint64_t)share_attr << 32;
        break;
    }
    case IRP_MJ_READ:
    case IRP_MJ_WRITE:
        p->params[0] = fop->len;
        p->params[1] = fop->offset;
        p->params[2] = fop->buf;
        break;
    case IRP_MJ_SET_INFORMATION: {
        p->params[0] = (uint64_t)fop->info_class << 32;
        if (fop->info_class == 13 || fop->info_class == 64) { /* FileDisposition(Ex)Information */
            op->rename_buf[0] = 1;                            /* DeleteFile */
            p->params[0] |= 4;
        } else if (fop->info_class == 10 && fop->target) { /* FileRenameInformation */
            char nt[PATH_MAX_LEN + 8];
            ksnprintf(nt, sizeof(nt), "\\??\\%s", (const char *)(uintptr_t)fop->target);
            uint32_t n = (uint32_t)MIN(strlen(nt), (size_t)PATH_MAX_LEN);
            op->rename_buf[0] = fop->replace;
            memcpy(op->rename_buf + 0x10, &(uint32_t){n * 2}, 4);
            for (uint32_t i = 0; i < n; i++)
                ((uint16_t *)(op->rename_buf + 0x14))[i] = (uint8_t)nt[i];
            p->params[0] |= 0x14 + n * 2;
            p->params[2] = fop->replace;
        }
        p->params[3] = (uint64_t)(uintptr_t)op->rename_buf;
        break;
    }
    default:
        break;
    }
}

static void flt_post_all(struct flt_op *op)
{
    op->data.flags |= FLTFL_CALLBACK_DATA_POST_OPERATION;
    for (int i = op->count - 1; i >= 0; i--) {
        struct flt_filter *f = op->callers[i];
        const struct flt_op_reg *r = f->used ? flt_op_for(f, op->iopb.major) : NULL;
        if (!r || !r->post)
            continue;
        struct flt_related rel;
        flt_related_for(&rel, f, op->iopb.target_file);
        op->iopb.target_instance = &f->instance;
        op->post_pended = op->post_done = false;
        typedef int(MS * post_fn)(struct flt_data *, struct flt_related *, void *, uint32_t);
        int res = DRIVER_CALL(((post_fn)r->post)(&op->data, &rel, op->ctxs[i], 0));
        flt_run_deferred();
        if (res == FLT_POSTOP_MORE_PROCESSING_REQUIRED) {
            op->post_pended = true;
            flt_wait(&op->post_done, 120000);
        }
    }
    op->count = 0;
}

/* runs the pre-operation callbacks; false: a filter finished the operation itself (fop->status, fop->info) */
bool ntk_filter_pre(struct ntk_fop *fop)
{
    fop->ctx = 0;
    if (!ntk_filtering() || !world_init())
        return true;
    ntk_caller(fop->pid, fop->tid, fop->is32);
    struct flt_file *ff = flt_file_of((void *)(uintptr_t)fop->file);
    if (fop->major == IRP_MJ_CREATE) {
        ff = flt_file_new((const char *)(uintptr_t)(fop->vfs ? fop->vfs : fop->path),
                          (const char *)(uintptr_t)fop->path);
        fop->file = (uint64_t)(uintptr_t)ff;
    }
    if (!ff)
        return true;
    struct flt_op *op = kzalloc(sizeof(*op));
    if (!op)
        return true;
    flt_fill(op, fop, ff);
    bool go = true;
    for (int i = 0; i < flt_ordered && go; i++) {
        struct flt_filter *f = &flt_filters[flt_order[flt_ordered - 1 - i]]; /* the last started is on top */
        const struct flt_op_reg *r = f->instance.attached ? flt_op_for(f, fop->major) : NULL;
        if (!r || !r->pre)
            continue;
        struct flt_related rel;
        flt_related_for(&rel, f, ff);
        op->iopb.target_instance = &f->instance;
        void *ctx = NULL;
        op->pended = op->pend_done = false;
        typedef int(MS * pre_fn)(struct flt_data *, struct flt_related *, void **);
        int res = DRIVER_CALL(((pre_fn)r->pre)(&op->data, &rel, &ctx));
        flt_run_deferred();
        if (res == FLT_PREOP_PENDING) {
            op->pended = true;
            if (!flt_wait(&op->pend_done, 120000))
                op->pend_result = FLT_PREOP_SUCCESS_NO_CALLBACK;
            res = op->pend_result;
            ctx = op->pend_ctx;
        }
        if (res == FLT_PREOP_COMPLETE) {
            go = false;
        } else if ((res == FLT_PREOP_SUCCESS_WITH_CALLBACK || res == FLT_PREOP_SYNCHRONIZE) &&
                   op->count < FLT_MAX_FILTERS) {
            op->callers[op->count] = f;
            op->ctxs[op->count++] = ctx;
        }
    }
    if (op->data.flags & FLTFL_CALLBACK_DATA_DIRTY) { /* a filter changed the parameters */
        if (fop->major == IRP_MJ_READ || fop->major == IRP_MJ_WRITE) {
            fop->len = (uint32_t)op->iopb.params[0];
            fop->offset = op->iopb.params[1];
            fop->buf = op->iopb.params[2];
        }
        op->data.flags &= ~FLTFL_CALLBACK_DATA_DIRTY;
    }
    fop->ctx = (uint64_t)(uintptr_t)op;
    if (!go) {
        fop->status = (int32_t)op->data.io.status;
        fop->info = op->data.io.info;
        flt_post_all(op); /* the filters above the one that finished it */
        kfree(op);
        fop->ctx = 0;
        if (fop->major == IRP_MJ_CREATE && fop->status < 0) {
            flt_file_free(ff);
            fop->file = 0;
        }
    }
    return go;
}

/* runs the post-operation callbacks with the operation's result; a filter may change the result (an antivirus
   that cancels an open after scanning it) */
void ntk_filter_post(struct ntk_fop *fop)
{
    struct flt_op *op = (struct flt_op *)(uintptr_t)fop->ctx;
    struct flt_file *ff = flt_file_of((void *)(uintptr_t)fop->file);
    if (op) {
        op->data.io.status = fop->status;
        op->data.io.info = fop->info;
        flt_post_all(op);
        fop->status = (int32_t)op->data.io.status;
        fop->info = op->data.io.info;
        kfree(op);
        fop->ctx = 0;
    }
    if (fop->major == IRP_MJ_CREATE && ff && (fop->status < 0 || ff->cancelled)) {
        if (fop->status >= 0)
            fop->status = STATUS_ACCESS_DENIED;
        flt_file_free(ff);
        fop->file = 0;
    }
    if (fop->major == IRP_MJ_SET_INFORMATION && ff && fop->status >= 0 &&
        (fop->info_class == 13 || fop->info_class == 64 || fop->info_class == 10))
        ff->stream->deleted = true; /* gone from that name: the next open there is another file */
}

/* the handle closes: cleanup and close, then the file object goes */
void ntk_filter_release(uint64_t file, uint32_t pid, uint32_t tid, bool is32)
{
    struct flt_file *ff = flt_file_of((void *)(uintptr_t)file);
    if (!ff)
        return;
    static const uint8_t majors[2] = {IRP_MJ_CLEANUP, IRP_MJ_CLOSE};
    for (int i = 0; i < 2; i++) {
        struct ntk_fop fop = {.major = majors[i], .file = file, .pid = pid, .tid = tid, .is32 = is32};
        if (ntk_filter_pre(&fop))
            ntk_filter_post(&fop);
    }
    flt_file_free(ff);
}

static MS void FltCompletePendedPreOperation(struct flt_data *data, int result, void *ctx)
{
    struct flt_op *op = (struct flt_op *)data;
    if (!op)
        return;
    op->pend_result = result;
    op->pend_ctx = ctx;
    op->pend_done = true;
}

static MS void FltCompletePendedPostOperation(struct flt_data *data)
{
    struct flt_op *op = (struct flt_op *)data;
    if (op)
        op->post_done = true;
}

static MS void FltSetCallbackDataDirty(struct flt_data *data)
{
    if (data)
        data->flags |= FLTFL_CALLBACK_DATA_DIRTY;
}

static MS void FltClearCallbackDataDirty(struct flt_data *data)
{
    if (data)
        data->flags &= ~FLTFL_CALLBACK_DATA_DIRTY;
}

static MS uint8_t FltIsCallbackDataDirty(struct flt_data *data)
{
    return data && (data->flags & FLTFL_CALLBACK_DATA_DIRTY);
}

static MS uint8_t FltIsOperationSynchronous(struct flt_data *data)
{
    (void)data;
    return 1;
}

static MS uint8_t FltIsIoCanceled(struct flt_data *data)
{
    (void)data;
    return 0;
}

static MS uint32_t FltGetRequestorProcessId(struct flt_data *data)
{
    struct flt_op *op = (struct flt_op *)data;
    return op && op->fop ? op->fop->pid : caller_pid;
}

static MS uint64_t FltGetRequestorProcessIdEx(struct flt_data *data)
{
    return FltGetRequestorProcessId(data);
}

static MS void *FltGetRequestorProcess(struct flt_data *data)
{
    (void)data;
    return fake_process;
}

static MS uint8_t FltIs32bitProcess(struct flt_data *data)
{
    struct flt_op *op = (struct flt_op *)data;
    return op && op->fop ? op->fop->is32 : caller_32;
}

static MS void FltCancelFileOpen(void *instance, void *file)
{
    (void)instance;
    struct flt_file *ff = flt_file_of(file);
    if (ff)
        ff->cancelled = true;
}

static MS NTSTATUS FltLockUserBuffer(struct flt_data *data)
{
    (void)data;
    return STATUS_SUCCESS;
}

/* FltDecodeParameters: where the buffer, its length and its MDL are, for a read or a write */
static MS NTSTATUS FltDecodeParameters(struct flt_data *data, void ***mdl, void ***buf, uint32_t **len,
                                       uint8_t *access)
{
    if (!data || !data->iopb || (data->iopb->major != IRP_MJ_READ && data->iopb->major != IRP_MJ_WRITE))
        return STATUS_INVALID_PARAMETER;
    if (mdl)
        *mdl = (void **)&data->iopb->params[3];
    if (buf)
        *buf = (void **)&data->iopb->params[2];
    if (len)
        *len = (uint32_t *)&data->iopb->params[0];
    if (access)
        *access = data->iopb->major == IRP_MJ_READ ? 1 : 0; /* IoWriteAccess into the buffer for a read */
    return STATUS_SUCCESS;
}

static MS int FltCheckOplock(void *oplock, struct flt_data *data, void *ctx, void *wait, void *prepost)
{
    (void)oplock, (void)data, (void)ctx, (void)wait, (void)prepost;
    return FLT_PREOP_SUCCESS_WITH_CALLBACK;
}

static MS int FltCheckOplockEx(void *oplock, struct flt_data *data, uint32_t flags, void *ctx, void *wait,
                               void *prepost)
{
    (void)flags;
    return FltCheckOplock(oplock, data, ctx, wait, prepost);
}

static MS uint8_t FltOplockIsFastIoPossible(void *oplock)
{
    (void)oplock;
    return 1;
}

/* ---- I/O a filter does on its own: below every filter, on the file itself */

static struct file *flt_vfs(struct flt_file *ff, bool write)
{
    if (ff->f && (!write || (ff->f->flags & VFS_WRITE)))
        return ff->f;
    if (ff->f)
        vfs_close(ff->f), ff->f = NULL;
    vfs_open(ff->stream->vfs, VFS_READ | (write ? VFS_WRITE : 0u), &ff->f);
    return ff->f;
}

static MS NTSTATUS FltReadFile(void *instance, void *file, const int64_t *offset, uint32_t len, void *buf,
                               uint32_t flags, uint32_t *done, void *callback, void *ctx)
{
    (void)instance, (void)flags, (void)callback, (void)ctx;
    struct flt_file *ff = flt_file_of(file);
    if (done)
        *done = 0;
    if (!ff)
        return STATUS_INVALID_PARAMETER;
    struct file *f = flt_vfs(ff, false);
    if (!f)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (vfs_seek(f, offset ? (long)*offset : 0, 0) < 0)
        return STATUS_END_OF_FILE;
    long got = len ? vfs_read(f, buf, len) : 0;
    if (got < 0)
        return status_of((int)got);
    if (!got && len)
        return STATUS_END_OF_FILE;
    if (done)
        *done = (uint32_t)got;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltReadFileEx(void *instance, void *file, const int64_t *offset, uint32_t len, void *buf,
                                 uint32_t flags, uint32_t *done, void *callback, void *ctx, void *key,
                                 void *mdl)
{
    (void)key, (void)mdl;
    return FltReadFile(instance, file, offset, len, buf, flags, done, callback, ctx);
}

static MS NTSTATUS FltWriteFile(void *instance, void *file, const int64_t *offset, uint32_t len,
                                const void *buf, uint32_t flags, uint32_t *done, void *callback, void *ctx)
{
    (void)instance, (void)flags, (void)callback, (void)ctx;
    struct flt_file *ff = flt_file_of(file);
    if (done)
        *done = 0;
    if (!ff)
        return STATUS_INVALID_PARAMETER;
    struct file *f = flt_vfs(ff, true);
    if (!f)
        return STATUS_ACCESS_DENIED;
    if (vfs_seek(f, offset && *offset >= 0 ? (long)*offset : 0, offset && *offset == -1 ? 2 : 0) < 0)
        return STATUS_INVALID_PARAMETER;
    long put = vfs_write(f, buf, len);
    if (put < 0)
        return status_of((int)put);
    if (done)
        *done = (uint32_t)put;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltWriteFileEx(void *instance, void *file, const int64_t *offset, uint32_t len,
                                  const void *buf, uint32_t flags, uint32_t *done, void *callback, void *ctx,
                                  void *key, void *mdl)
{
    (void)key, (void)mdl;
    return FltWriteFile(instance, file, offset, len, buf, flags, done, callback, ctx);
}

static MS NTSTATUS FltFlushBuffers(void *instance, void *file)
{
    (void)instance, (void)file;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltFlushBuffers2(void *instance, void *file, uint32_t flags, void *ctx)
{
    (void)instance, (void)file, (void)flags, (void)ctx;
    return STATUS_SUCCESS;
}

/* FltQueryInformationFile: basic (4), standard (5), internal (6), position (14), network open (34) */
static MS NTSTATUS FltQueryInformationFile(void *instance, void *file, void *out, uint32_t len, uint32_t cls,
                                           uint32_t *ret)
{
    (void)instance;
    struct flt_file *ff = flt_file_of(file);
    if (ret)
        *ret = 0;
    if (!ff || !out)
        return STATUS_INVALID_PARAMETER;
    struct vstat st;
    if (vfs_stat(ff->stream->vfs, &st) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    bool dir = st.type == VN_DIR;
    uint64_t when = ((uint64_t)st.mtime + 11644473600ull) * 10000000ull, size = dir ? 0 : st.size;
    uint32_t attrs = dir ? 0x10 : 0x20;
    uint8_t b[56] = {0};
    uint32_t need;
    switch (cls) {
    case 4: /* FILE_BASIC_INFORMATION */
        for (int i = 0; i < 4; i++)
            memcpy(b + i * 8, &when, 8);
        memcpy(b + 32, &attrs, 4);
        need = 40;
        break;
    case 5: /* FILE_STANDARD_INFORMATION */
        memcpy(b, &size, 8);
        memcpy(b + 8, &size, 8);
        b[16] = 1, b[20] = ff->stream->deleted, b[21] = dir;
        need = 24;
        break;
    case 6: { /* FILE_INTERNAL_INFORMATION: the file id */
        uint64_t id = st.inode;
        memcpy(b, &id, 8);
        need = 8;
        break;
    }
    case 14: /* FILE_POSITION_INFORMATION */
        need = 8;
        break;
    case 34: /* FILE_NETWORK_OPEN_INFORMATION */
        for (int i = 0; i < 4; i++)
            memcpy(b + i * 8, &when, 8);
        memcpy(b + 32, &size, 8);
        memcpy(b + 40, &size, 8);
        memcpy(b + 48, &attrs, 4);
        need = 56;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }
    if (len < need)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(out, b, need);
    if (ret)
        *ret = need;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltSetInformationFile(void *instance, void *file, const void *in, uint32_t len,
                                         uint32_t cls)
{
    (void)instance, (void)len;
    struct flt_file *ff = flt_file_of(file);
    if (!ff)
        return STATUS_INVALID_PARAMETER;
    if ((cls == 13 || cls == 64) && in && *(const uint8_t *)in) {
        if (ff->f)
            vfs_close(ff->f), ff->f = NULL;
        int err = vfs_unlink(ff->stream->vfs);
        if (!err)
            ff->stream->deleted = true;
        return status_of(err);
    }
    return STATUS_SUCCESS;
}

static MS uint8_t FltIsDirectory(void *file, void *instance, uint8_t *dir)
{
    (void)instance;
    struct flt_file *ff = flt_file_of(file);
    bool d = ff && vfs_is_dir(ff->stream->vfs);
    if (dir)
        *dir = d;
    return STATUS_SUCCESS;
}

static struct flt_file *flt_own[16]; /* file objects of FltCreateFileEx, freed by FltClose */

/* a filter opening a file itself: an ntproc.inc handle, with a file object for the other Flt calls */
static MS NTSTATUS FltCreateFileEx(void *filter, void *instance, void **h, void **file_out, uint32_t access,
                                   const struct obj_attr *oa, struct iosb *io, const int64_t *alloc,
                                   uint32_t attrs, uint32_t share, uint32_t disposition, uint32_t options,
                                   void *ea, uint32_t ea_len, uint32_t flags)
{
    (void)filter, (void)instance, (void)flags;
    if (file_out)
        *file_out = NULL;
    NTSTATUS s = ZwCreateFile(h, access, oa, io, alloc, attrs, share, disposition, options, ea, ea_len);
    if (s < 0 || !file_out)
        return s;
    struct nt_file *nf = file_of_handle(*h);
    char win[PATH_MAX_LEN];
    utf8_of(oa->name->buf, oa->name->len / 2u, win, sizeof(win));
    const char *w = win;
    if (!str_ncasecmp(w, "\\??\\", 4) || !str_ncasecmp(w, "\\DosDevices\\", 12))
        w = strchr(w + 1, '\\') + 1;
    struct flt_file *ff = flt_file_new(nf->path, w);
    for (int i = 0; ff && i < (int)ARRAY_SIZE(flt_own); i++)
        if (!flt_own[i]) {
            ff->fo.fs_context2 = *h; /* goes with the handle */
            flt_own[i] = ff;
            break;
        }
    if (ff && !ff->fo.fs_context2) {
        flt_file_free(ff);
        ff = NULL;
    }
    *file_out = ff;
    return STATUS_SUCCESS;
}

static MS NTSTATUS FltCreateFile(void *filter, void *instance, void **h, uint32_t access,
                                 const struct obj_attr *oa, struct iosb *io, const int64_t *alloc,
                                 uint32_t attrs, uint32_t share, uint32_t disposition, uint32_t options,
                                 void *ea, uint32_t ea_len, uint32_t flags)
{
    return FltCreateFileEx(filter, instance, h, NULL, access, oa, io, alloc, attrs, share, disposition,
                           options, ea, ea_len, flags);
}

static MS NTSTATUS FltCreateFileEx2(void *filter, void *instance, void **h, void **file_out, uint32_t access,
                                    const struct obj_attr *oa, struct iosb *io, const int64_t *alloc,
                                    uint32_t attrs, uint32_t share, uint32_t disposition, uint32_t options,
                                    void *ea, uint32_t ea_len, uint32_t flags, void *driver_ctx)
{
    (void)driver_ctx;
    return FltCreateFileEx(filter, instance, h, file_out, access, oa, io, alloc, attrs, share, disposition,
                           options, ea, ea_len, flags);
}

static MS NTSTATUS FltClose(void *h)
{
    for (int i = 0; i < (int)ARRAY_SIZE(flt_own); i++)
        if (flt_own[i] && flt_own[i]->fo.fs_context2 == h) {
            flt_file_free(flt_own[i]);
            flt_own[i] = NULL;
        }
    return ZwClose(h);
}

/* ---- memory and locks: one processor at a time runs a driver's code to the end */

static MS void *FltAllocatePoolAlignedWithTag(void *instance, uint32_t type, size_t size, uint32_t tag)
{
    (void)instance;
    return ExAllocatePoolWithTag(type, size, tag);
}

static MS void FltFreePoolAlignedWithTag(void *instance, void *p, uint32_t tag)
{
    (void)instance;
    ExFreePoolWithTag(p, tag);
}

static MS NTSTATUS FltBuildDefaultSecurityDescriptor(void **sd, uint32_t access)
{
    (void)access;
    if (!sd)
        return STATUS_INVALID_PARAMETER;
    *sd = kzalloc(64);
    if (!*sd)
        return STATUS_INSUFFICIENT_RESOURCES;
    ((uint8_t *)*sd)[0] = 1;                /* Revision */
    ((uint16_t *)*sd)[1] = 0x8004 | 0x0004; /* self-relative, DACL present (empty: everyone may) */
    return STATUS_SUCCESS;
}

static MS void FltFreeSecurityDescriptor(void *sd)
{
    kfree(sd);
}

static MS void *FltGetRoutineAddress(const char *name)
{
    return name ? lookup(name) : NULL;
}

static MS NTSTATUS FltGetFilterFromName(const struct ustr *name, void **out)
{
    (void)name;
    if (out)
        *out = NULL;
    return STATUS_FLT_FILTER_NOT_FOUND_;
}

static MS uint8_t FltIsFltMgrVolumeDeviceObject(void *dev)
{
    (void)dev;
    return 0;
}

/* FltGetIrpName: the name of a major function, for logs */
static MS const char *FltGetIrpName(uint8_t major)
{
    static const char *const names[] = {
        "IRP_MJ_CREATE", "IRP_MJ_CREATE_NAMED_PIPE", "IRP_MJ_CLOSE",          "IRP_MJ_READ",
        "IRP_MJ_WRITE",  "IRP_MJ_QUERY_INFORMATION", "IRP_MJ_SET_INFORMATION"};
    if (major < ARRAY_SIZE(names))
        return names[major];
    return major == IRP_MJ_CLEANUP ? "IRP_MJ_CLEANUP" : "IRP_MJ_UNKNOWN";
}

/* ---- communication ports */

struct flt_msg {
    uint64_t id;
    uint8_t *data;
    uint32_t len, reply_cap;
    bool wants_reply;
    volatile bool taken, replied;
    uint8_t *reply;
    uint32_t reply_len;
    struct flt_msg *next;
};

struct flt_server {
    bool used;
    char name[128];
    struct flt_filter *filter;
    void *cookie, *connect, *disconnect, *message;
    int max, connected;
};

struct flt_client { /* PFLT_PORT for the client end */
    uint32_t magic;
    bool used;
    struct flt_server *server;
    void *cookie; /* ConnectionPortCookie */
    uint32_t pid;
    struct flt_msg *queue;
};

static struct flt_server flt_servers[FLT_MAX_PORTS];
static struct flt_client flt_clients[FLT_MAX_CLIENTS];
static uint64_t flt_msg_id;
static struct flt_msg *flt_waiting; /* taken by the program, waiting for its reply */

static MS NTSTATUS FltCreateCommunicationPort(void *filter, void **server_port, const struct obj_attr *oa,
                                              void *cookie, void *connect, void *disconnect, void *message,
                                              int32_t max)
{
    struct flt_filter *f = flt_filter_of(filter);
    if (!f || !server_port || !oa || !oa->name)
        return STATUS_INVALID_PARAMETER;
    char name[128];
    narrow(oa->name, name, sizeof(name));
    for (int i = 0; i < FLT_MAX_PORTS; i++)
        if (flt_servers[i].used && !str_casecmp(flt_servers[i].name, name))
            return STATUS_OBJECT_NAME_COLLISION;
    for (int i = 0; i < FLT_MAX_PORTS; i++)
        if (!flt_servers[i].used) {
            flt_servers[i] = (struct flt_server){true, "", f, cookie, connect, disconnect, message, max, 0};
            str_copy(flt_servers[i].name, name, sizeof(flt_servers[i].name));
            *server_port = &flt_servers[i];
            klog("fltmgr: port %s", name);
            return STATUS_SUCCESS;
        }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static void flt_client_drop(struct flt_client *c, bool notify)
{
    if (!c->used)
        return;
    c->used = false;
    for (struct flt_msg *m = c->queue; m;) { /* a sender waiting on a reply hears the port went */
        struct flt_msg *next = m->next;
        m->replied = m->taken = true; /* the sender frees it */
        m->reply_len = 0;
        m = next;
    }
    c->queue = NULL;
    if (c->server && c->server->used) {
        c->server->connected--;
        if (notify && c->server->disconnect) {
            typedef void(MS * disconnect_fn)(void *);
            DRIVER_CALL((((disconnect_fn)c->server->disconnect)(c->cookie), 0));
        }
    }
    c->magic = 0;
}

static MS void FltCloseCommunicationPort(void *server_port)
{
    struct flt_server *s = server_port;
    if (s >= flt_servers && s < flt_servers + FLT_MAX_PORTS)
        s->used = false; /* clients already connected stay until closed */
}

static MS void FltCloseClientPort(void *filter, void **client_port)
{
    (void)filter;
    struct flt_client *c = client_port ? *client_port : NULL;
    if (c >= flt_clients && c < flt_clients + FLT_MAX_CLIENTS && c->used) {
        c->server = NULL; /* closed by the filter: no disconnect callback */
        flt_client_drop(c, false);
    }
    if (client_port)
        *client_port = NULL;
}

static void flt_ports_drop(struct flt_filter *f)
{
    for (int i = 0; i < FLT_MAX_CLIENTS; i++)
        if (flt_clients[i].used && flt_clients[i].server && flt_clients[i].server->filter == f)
            flt_client_drop(&flt_clients[i], false);
    for (int i = 0; i < FLT_MAX_PORTS; i++)
        if (flt_servers[i].filter == f)
            flt_servers[i].used = false;
}

static struct flt_client *flt_client_of(void *p)
{
    struct flt_client *c = p;
    return c >= flt_clients && c < flt_clients + FLT_MAX_CLIENTS && c->used ? c : NULL;
}

/* FltSendMessage: queued for the program's FilterGetMessage; with a reply buffer, waits for
 * FilterReplyMessage */
static MS NTSTATUS FltSendMessage(void *filter, void **client_port, const void *in, uint32_t in_len,
                                  void *reply, uint32_t *reply_len, const int64_t *timeout)
{
    (void)filter;
    struct flt_client *c = flt_client_of(client_port ? *client_port : NULL);
    if (!c)
        return STATUS_PORT_DISCONNECTED_;
    struct flt_msg *m = kzalloc(sizeof(*m));
    uint8_t *copy = kmalloc(MAX(in_len, 1u));
    if (!m || !copy) {
        kfree(m);
        kfree(copy);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    memcpy(copy, in, in_len);
    *m = (struct flt_msg){.id = ++flt_msg_id, .data = copy, .len = in_len};
    m->wants_reply = reply && reply_len;
    m->reply_cap = m->wants_reply ? *reply_len : 0;
    struct flt_msg **tail = &c->queue;
    while (*tail)
        tail = &(*tail)->next;
    *tail = m;
    uint64_t ms = 120000;
    if (timeout && *timeout < 0)
        ms = (uint64_t)(-*timeout) / 10000u;
    else if (timeout && *timeout == 0)
        ms = 0;
    volatile bool *done = m->wants_reply ? &m->replied : &m->taken;
    if (!flt_wait(done, ms)) {
        bool still = false;
        for (struct flt_msg **pp = c->used ? &c->queue : NULL; pp && *pp; pp = &(*pp)->next)
            if (*pp == m) {
                *pp = m->next, still = true;
                break;
            }
        if (still ||
            m->wants_reply) { /* never taken, or taken but not answered: the reply would find nothing */
            if (!still)
                m->wants_reply = false, m->reply_cap = 0; /* FilterReplyMessage frees it */
            else {
                kfree(m->data);
                kfree(m);
            }
            return STATUS_TIMEOUT;
        }
    }
    NTSTATUS s = STATUS_SUCCESS;
    if (!m->wants_reply) { /* taken: ours to free */
        kfree(m->data);
        kfree(m);
    } else {
        if (!c->used && !m->reply) {
            s = STATUS_PORT_DISCONNECTED_;
        } else {
            memcpy(reply, m->reply, MIN(m->reply_len, *reply_len));
            *reply_len = MIN(m->reply_len, *reply_len);
        }
        kfree(m->reply);
        kfree(m->data);
        kfree(m);
    }
    return s;
}

/* the program's end (kernel/win32/filter.c) */

int ntk_port_connect(const char *name, uint64_t ctx, uint32_t ctx_len, uint32_t pid)
{
    if (!world_init())
        return STATUS_INSUFFICIENT_RESOURCES;
    struct flt_server *s = NULL;
    for (int i = 0; i < FLT_MAX_PORTS && !s; i++)
        if (flt_servers[i].used && !str_casecmp(flt_servers[i].name, name))
            s = &flt_servers[i];
    if (!s)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (s->max > 0 && s->connected >= s->max)
        return STATUS_CONNECTION_COUNT_LIMIT_;
    int slot = -1;
    for (int i = 0; i < FLT_MAX_CLIENTS && slot < 0; i++)
        if (!flt_clients[i].used)
            slot = i;
    if (slot < 0)
        return STATUS_INSUFFICIENT_RESOURCES;
    struct flt_client *c = &flt_clients[slot];
    *c = (struct flt_client){.magic = FLT_MAGIC, .used = true, .server = s, .pid = pid};
    s->connected++;
    if (s->connect) {
        void *copy = ctx_len ? kmalloc(ctx_len) : NULL;
        if (copy)
            memcpy(copy, (const void *)(uintptr_t)ctx, ctx_len);
        typedef NTSTATUS(MS * connect_fn)(void *, void *, void *, uint32_t, void **);
        uint32_t was_pid = caller_pid;
        caller_pid = pid; /* ConnectNotify runs in the connecting program, as on Windows */
        NTSTATUS st = DRIVER_CALL(((connect_fn)s->connect)(c, s->cookie, copy, ctx_len, &c->cookie));
        caller_pid = was_pid;
        kfree(copy);
        if (st < 0) {
            c->used = false;
            s->connected--;
            return st;
        }
    }
    return slot + 1;
}

void ntk_port_close(int h)
{
    if (h >= 1 && h <= FLT_MAX_CLIENTS)
        flt_client_drop(&flt_clients[h - 1], true);
}

int ntk_port_send(int h, uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len, uint32_t *ret)
{
    if (ret)
        *ret = 0;
    if (h < 1 || h > FLT_MAX_CLIENTS || !flt_clients[h - 1].used || !flt_clients[h - 1].server)
        return STATUS_PORT_DISCONNECTED_;
    struct flt_client *c = &flt_clients[h - 1];
    if (!c->server->message)
        return STATUS_FLT_NO_HANDLER_DEFINED;
    uint32_t got = 0;
    typedef NTSTATUS(MS * message_fn)(void *, const void *, uint32_t, void *, uint32_t, uint32_t *);
    NTSTATUS s = DRIVER_CALL(((message_fn)c->server->message)(c->cookie, (const void *)(uintptr_t)in, in_len,
                                                              (void *)(uintptr_t)out, out_len, &got));
    if (ret)
        *ret = MIN(got, out_len);
    return s;
}

/* FILTER_MESSAGE_HEADER {ULONG ReplyLength; ULONGLONG MessageId;} then the message: STATUS_PENDING when there
   is none yet */
int ntk_port_get(int h, uint64_t buf, uint32_t size)
{
    if (h < 1 || h > FLT_MAX_CLIENTS || !flt_clients[h - 1].used)
        return STATUS_PORT_DISCONNECTED_;
    struct flt_client *c = &flt_clients[h - 1];
    struct flt_msg *m = c->queue;
    if (!m)
        return STATUS_PENDING;
    if (size < 16)
        return STATUS_BUFFER_TOO_SMALL;
    c->queue = m->next;
    uint8_t *b = (uint8_t *)(uintptr_t)buf;
    uint32_t reply_len = m->wants_reply ? m->reply_cap + 16 : 0;
    memcpy(b, &reply_len, 4);
    memset(b + 4, 0, 4);
    memcpy(b + 8, &m->id, 8);
    memcpy(b + 16, m->data, MIN(m->len, size - 16));
    NTSTATUS s = m->len > size - 16 ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
    m->taken = true;
    if (m->wants_reply) { /* the sender still holds it; FilterReplyMessage finds it by id */
        m->next = flt_waiting;
        flt_waiting = m;
    } /* otherwise the sender, waiting on taken, frees it */
    return s;
}

/* FILTER_REPLY_HEADER {NTSTATUS Status; ULONGLONG MessageId;} then the reply */
int ntk_port_reply(int h, uint64_t buf_, uint32_t size)
{
    if (h < 1 || h > FLT_MAX_CLIENTS || !flt_clients[h - 1].used)
        return STATUS_PORT_DISCONNECTED_;
    if (size < 16)
        return STATUS_INVALID_PARAMETER;
    const uint8_t *buf = (const uint8_t *)(uintptr_t)buf_;
    uint64_t id;
    memcpy(&id, buf + 8, 8);
    for (struct flt_msg **pp = &flt_waiting; *pp; pp = &(*pp)->next) {
        struct flt_msg *m = *pp;
        if (m->id != id)
            continue;
        *pp = m->next;
        if (!m->wants_reply) { /* the sender stopped waiting */
            kfree(m->data);
            kfree(m);
            return STATUS_SUCCESS;
        }
        uint32_t n = MIN(size - 16, m->reply_cap);
        m->reply = kmalloc(MAX(n, 1u));
        if (m->reply)
            memcpy(m->reply, buf + 16, n);
        m->reply_len = m->reply ? n : 0;
        m->replied = true;
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_PARAMETER;
}

#define NTFLT_EXPORTS                                                                                        \
    E(FltRegisterFilter), E(FltStartFiltering), E(FltUnregisterFilter), E(FltAllocateContext),               \
        E(FltReleaseContext), E(FltReferenceContext), E(FltDeleteContext), E(FltSetInstanceContext),         \
        E(FltGetInstanceContext), E(FltSetVolumeContext), E(FltGetVolumeContext), E(FltSetStreamContext),    \
        E(FltGetStreamContext), E(FltSetFileContext), E(FltGetFileContext), E(FltSetStreamHandleContext),    \
        E(FltGetStreamHandleContext), E(FltDeleteStreamContext), E(FltDeleteStreamHandleContext),            \
        E(FltDeleteFileContext), E(FltDeleteInstanceContext), E(FltDeleteVolumeContext),                     \
        E(FltSupportsStreamContexts), E(FltSupportsStreamHandleContexts), E(FltSupportsFileContexts),        \
        E(FltSupportsFileContextsEx), E(FltGetFileNameInformation), E(FltGetFileNameInformationUnsafe),      \
        E(FltGetTunneledName), E(FltGetDestinationFileNameInformation), E(FltParseFileNameInformation),      \
        E(FltReleaseFileNameInformation), E(FltReferenceFileNameInformation), E(FltParseFileName),           \
        E(FltGetVolumeFromInstance), E(FltGetFilterFromInstance), E(FltGetVolumeFromFileObject),             \
        E(FltGetVolumeFromName), E(FltGetVolumeName), E(FltGetVolumeGuidName), E(FltGetDiskDeviceObject),    \
        E(FltGetVolumeProperties), E(FltIsVolumeWritable), E(FltGetFileSystemType), E(FltGetTopInstance),    \
        E(FltGetBottomInstance), E(FltGetVolumeInstanceFromName), E(FltEnumerateVolumes),                    \
        E(FltEnumerateInstances), E(FltObjectReference), E(FltObjectDereference),                            \
        A("FltFreeVolumeList", FltFreeVolumeList), E(FltAttachVolume), E(FltAttachVolumeAtAltitude),         \
        E(FltDetachVolume), E(FltCompletePendedPreOperation), E(FltCompletePendedPostOperation),             \
        E(FltSetCallbackDataDirty), E(FltClearCallbackDataDirty), E(FltIsCallbackDataDirty),                 \
        E(FltIsOperationSynchronous), E(FltIsIoCanceled), E(FltGetRequestorProcessId),                       \
        E(FltGetRequestorProcessIdEx), E(FltGetRequestorProcess), E(FltIs32bitProcess),                      \
        E(FltCancelFileOpen), E(FltLockUserBuffer), E(FltDecodeParameters), E(FltCheckOplock),               \
        E(FltCheckOplockEx), E(FltOplockIsFastIoPossible), E(FltReadFile), E(FltReadFileEx),                 \
        E(FltWriteFile), E(FltWriteFileEx), E(FltFlushBuffers), E(FltFlushBuffers2),                         \
        E(FltQueryInformationFile), E(FltSetInformationFile), E(FltIsDirectory), E(FltCreateFile),           \
        E(FltCreateFileEx), E(FltCreateFileEx2), E(FltClose), E(FltAllocatePoolAlignedWithTag),              \
        E(FltFreePoolAlignedWithTag), E(FltBuildDefaultSecurityDescriptor), E(FltFreeSecurityDescriptor),    \
        E(FltGetRoutineAddress), E(FltGetFilterFromName), E(FltIsFltMgrVolumeDeviceObject),                  \
        E(FltGetIrpName), E(FltCreateCommunicationPort), E(FltCloseCommunicationPort),                       \
        E(FltCloseClientPort), E(FltSendMessage), E(FltAllocateDeferredIoWorkItem),                          \
        E(FltAllocateGenericWorkItem), E(FltFreeDeferredIoWorkItem),                                         \
        A("FltFreeGenericWorkItem", FltFreeDeferredIoWorkItem), E(FltQueueDeferredIoWorkItem),               \
        E(FltQueueGenericWorkItem), A("FltInitializePushLock", nothing), A("FltDeletePushLock", nothing),    \
        A("FltAcquirePushLockExclusive", nothing), A("FltAcquirePushLockShared", nothing),                   \
        A("FltAcquirePushLockExclusiveEx", nothing), A("FltAcquirePushLockSharedEx", nothing),               \
        A("FltReleasePushLock", nothing), A("FltReleasePushLockEx", nothing),                                \
        A("FltAcquireResourceExclusive", nothing), A("FltAcquireResourceShared", nothing),                   \
        A("FltReleaseResource", nothing), A("FltInitializeOplock", nothing),                                 \
        A("FltUninitializeOplock", nothing), A("FltReleaseContexts", nothing)
