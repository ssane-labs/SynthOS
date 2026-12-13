/* More of the NT kernel interface, the parts third-party drivers use most that the rest of ntk.c leaves out:
   security descriptors (wdmsec.lib's IoCreateDeviceSecure, linked into most vendor drivers, builds one from SDDL
   and sets it on the device: every call on the way has to succeed), lookaside lists and interlocked lists,
   physical memory handed to programs (\Device\PhysicalMemory views, MDLs mapped in user mode, pages for an MDL),
   ZwQuerySystemInformation with the module list, generic DPCs, tracing (ETW, WPP and its recorder) and the small
   runtime helpers. Included by ntk.c after everything it calls. There is no access control: security
   descriptors are kept as data, and every check passes. */

#define STATUS_BUFFER_OVERFLOW_ ((NTSTATUS)0x80000005u)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xc0000004u)
#define STATUS_INVALID_INFO_CLASS ((NTSTATUS)0xc0000003u)
#define STATUS_UNKNOWN_REVISION ((NTSTATUS)0xc0000058u)
#define STATUS_INVALID_SID ((NTSTATUS)0xc0000078u)
#define STATUS_INVALID_SECURITY_DESCR ((NTSTATUS)0xc0000079u)
#define STATUS_ALLOTTED_SPACE_EXCEEDED ((NTSTATUS)0xc0000099u)
#define STATUS_BAD_DESCRIPTOR_FORMAT ((NTSTATUS)0xc00000e7u)
#define STATUS_INVALID_ACL ((NTSTATUS)0xc0000077u)
#define STATUS_CONFLICTING_ADDRESSES ((NTSTATUS)0xc0000018u)

uint32_t w32_vm_map_phys(const uint64_t *frames, uint32_t count, uint32_t uncached);
bool w32_vm_unmap_shared(uint32_t base);

static uint64_t irq_off(void)
{
    uint64_t f;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f)::"memory");
    return f;
}

static void irq_on(uint64_t f)
{
    if (f & 0x200)
        __asm__ volatile("sti" ::: "memory");
}

/* ---- handles for objects drivers open by pointer (ObOpenObjectByPointer), closed by ZwClose */

#define OBJ_HANDLE_BASE 0x7c000000u
#define MAX_OBJ_HANDLES 64
#define SECTION_HANDLE ((void *)(uintptr_t)0x7b000004u)

static void *obj_handles[MAX_OBJ_HANDLES];
static uint8_t phys_section[64]; /* the section object of \Device\PhysicalMemory */

static void *object_of_handle(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (h == SECTION_HANDLE)
        return phys_section;
    if (v < OBJ_HANDLE_BASE || v >= OBJ_HANDLE_BASE + MAX_OBJ_HANDLES * 4u || (v & 3))
        return NULL;
    return obj_handles[(v - OBJ_HANDLE_BASE) / 4];
}

static bool close_file_handle(void *h); /* in ntproc.inc */
static bool close_link_handle(void *h); /* in ntextra.inc */

static bool close_object_handle(void *h)
{
    uintptr_t v = (uintptr_t)h;
    if (close_file_handle(h) || close_link_handle(h))
        return true;
    if (h == SECTION_HANDLE)
        return true;
    if (!object_of_handle(h))
        return false;
    obj_handles[(v - OBJ_HANDLE_BASE) / 4] = NULL;
    return true;
}

static MS NTSTATUS ObOpenObjectByPointer(void *obj, uint32_t attrs, void *access_state, uint32_t access,
                                         void *type, int8_t mode, void **out)
{
    (void)attrs, (void)access_state, (void)access, (void)type, (void)mode;
    if (!obj || !out)
        return STATUS_INVALID_PARAMETER;
    if (obj == phys_section) {
        *out = SECTION_HANDLE;
        return STATUS_SUCCESS;
    }
    for (int i = 0; i < MAX_OBJ_HANDLES; i++)
        if (!obj_handles[i]) {
            obj_handles[i] = obj;
            *out = (void *)(uintptr_t)(OBJ_HANDLE_BASE + (uint32_t)i * 4u);
            return STATUS_SUCCESS;
        }
    return STATUS_INSUFFICIENT_RESOURCES;
}

static MS NTSTATUS ObReferenceObjectByPointer(void *obj, uint32_t access, void *type, int8_t mode)
{
    (void)access, (void)type, (void)mode;
    return obj ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

/* ---- SIDs, ACLs and security descriptors, in their Windows layouts */

struct sid {
    uint8_t rev, count, auth[6];
    uint32_t sub[];
};

struct acl {
    uint8_t rev, sbz1;
    uint16_t size, count, sbz2;
};

struct sd_abs { /* SECURITY_DESCRIPTOR */
    uint8_t rev, sbz1;
    uint16_t control;
    uint32_t pad;
    void *part[4]; /* owner, group, SACL, DACL */
};

struct sd_rel { /* SECURITY_DESCRIPTOR_RELATIVE */
    uint8_t rev, sbz1;
    uint16_t control;
    uint32_t part[4];
};

#define SE_OWNER_DEFAULTED 0x0001
#define SE_GROUP_DEFAULTED 0x0002
#define SE_DACL_PRESENT 0x0004
#define SE_DACL_DEFAULTED 0x0008
#define SE_SACL_PRESENT 0x0010
#define SE_SACL_DEFAULTED 0x0020
#define SE_SELF_RELATIVE 0x8000
enum { SD_OWNER, SD_GROUP, SD_SACL, SD_DACL };

static MS uint32_t RtlLengthSid(const struct sid *s)
{
    return 8u + 4u * s->count;
}

static MS uint32_t RtlLengthRequiredSid(uint32_t n)
{
    return 8u + 4u * n;
}

static MS uint8_t RtlValidSid(const struct sid *s)
{
    return s && s->rev == 1 && s->count <= 15;
}

static MS uint8_t RtlEqualSid(const struct sid *a, const struct sid *b)
{
    return RtlValidSid(a) && RtlValidSid(b) && a->count == b->count && !memcmp(a, b, RtlLengthSid(a));
}

static MS NTSTATUS RtlCopySid(uint32_t len, struct sid *dst, const struct sid *src)
{
    if (len < RtlLengthSid(src))
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(dst, src, RtlLengthSid(src));
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlInitializeSid(struct sid *s, const uint8_t *auth, uint8_t count)
{
    if (count > 15)
        return STATUS_INVALID_PARAMETER;
    s->rev = 1, s->count = count;
    memcpy(s->auth, auth, 6);
    return STATUS_SUCCESS;
}

static MS uint32_t *RtlSubAuthoritySid(struct sid *s, uint32_t i)
{
    return &s->sub[i];
}

static MS uint8_t *RtlSubAuthorityCountSid(struct sid *s)
{
    return &s->count;
}

static MS uint8_t *RtlIdentifierAuthoritySid(struct sid *s)
{
    return s->auth;
}

/* S-1-auth-sub...: "S-1-5-32-544" */
static MS NTSTATUS RtlConvertSidToUnicodeString(struct ustr *out, const struct sid *s, uint8_t alloc)
{
    if (!RtlValidSid(s))
        return STATUS_INVALID_SID;
    char text[160];
    uint64_t auth = 0;
    for (int i = 0; i < 6; i++)
        auth = auth << 8 | s->auth[i];
    size_t n = ksnprintf(text, sizeof(text), "S-1-%llu", (unsigned long long)auth);
    for (int i = 0; i < s->count; i++)
        n += ksnprintf(text + n, sizeof(text) - n, "-%u", s->sub[i]);
    if (alloc) {
        out->buf = kmalloc(n * 2 + 2);
        if (!out->buf)
            return STATUS_INSUFFICIENT_RESOURCES;
        out->max = (uint16_t)(n * 2 + 2);
    } else if (out->max < n * 2) {
        return STATUS_BUFFER_OVERFLOW_;
    }
    for (size_t i = 0; i < n; i++)
        out->buf[i] = (uint8_t)text[i];
    if (out->max > n * 2)
        out->buf[n] = 0;
    out->len = (uint16_t)(n * 2);
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlCreateAcl(struct acl *a, uint32_t len, uint32_t rev)
{
    if (len < sizeof(*a))
        return STATUS_BUFFER_TOO_SMALL;
    if (rev < 2 || rev > 4 || len > 0xffff)
        return STATUS_INVALID_PARAMETER;
    memset(a, 0, sizeof(*a));
    a->rev = (uint8_t)rev;
    a->size = (uint16_t)(len & ~3u);
    return STATUS_SUCCESS;
}

static MS uint8_t RtlValidAcl(const struct acl *a)
{
    return a && a->rev >= 2 && a->rev <= 4 && a->size >= sizeof(*a);
}

static uint8_t *acl_end(struct acl *a)
{
    uint8_t *p = (uint8_t *)(a + 1);
    for (int i = 0; i < a->count; i++)
        p += *(uint16_t *)(p + 2);
    return p;
}

/* an ACE with a mask and a SID: ACCESS_ALLOWED (0), ACCESS_DENIED (1) or SYSTEM_AUDIT (2) */
static NTSTATUS add_ace(struct acl *a, uint8_t type, uint8_t flags, uint32_t mask, const struct sid *s)
{
    if (!RtlValidAcl(a))
        return STATUS_INVALID_ACL;
    if (!RtlValidSid(s))
        return STATUS_INVALID_SID;
    uint32_t n = 8 + RtlLengthSid(s);
    uint8_t *p = acl_end(a);
    if (p + n > (uint8_t *)a + a->size)
        return STATUS_ALLOTTED_SPACE_EXCEEDED;
    p[0] = type, p[1] = flags;
    *(uint16_t *)(p + 2) = (uint16_t)n;
    memcpy(p + 4, &mask, 4);
    memcpy(p + 8, s, RtlLengthSid(s));
    a->count++;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlAddAccessAllowedAce(struct acl *a, uint32_t rev, uint32_t mask, const struct sid *s)
{
    (void)rev;
    return add_ace(a, 0, 0, mask, s);
}

static MS NTSTATUS RtlAddAccessAllowedAceEx(struct acl *a, uint32_t rev, uint32_t flags, uint32_t mask,
                                            const struct sid *s)
{
    (void)rev;
    return add_ace(a, 0, (uint8_t)flags, mask, s);
}

static MS NTSTATUS RtlAddAccessDeniedAce(struct acl *a, uint32_t rev, uint32_t mask, const struct sid *s)
{
    (void)rev;
    return add_ace(a, 1, 0, mask, s);
}

static MS NTSTATUS RtlGetAce(struct acl *a, uint32_t index, void **ace)
{
    if (!RtlValidAcl(a) || index >= a->count)
        return STATUS_INVALID_PARAMETER;
    uint8_t *p = (uint8_t *)(a + 1);
    for (uint32_t i = 0; i < index; i++)
        p += *(uint16_t *)(p + 2);
    *ace = p;
    return STATUS_SUCCESS;
}

static void *sd_part(const void *sd, int which)
{
    const struct sd_abs *a = sd;
    if (a->control & SE_SELF_RELATIVE) {
        uint32_t off = ((const struct sd_rel *)sd)->part[which];
        return off ? (uint8_t *)sd + off : NULL;
    }
    return a->part[which];
}

static MS NTSTATUS RtlCreateSecurityDescriptor(struct sd_abs *sd, uint32_t rev)
{
    if (rev != 1)
        return STATUS_UNKNOWN_REVISION;
    memset(sd, 0, sizeof(*sd));
    sd->rev = 1;
    return STATUS_SUCCESS;
}

static MS uint8_t RtlValidSecurityDescriptor(const struct sd_abs *sd)
{
    return sd && sd->rev == 1;
}

static NTSTATUS sd_set(struct sd_abs *sd, int which, void *p, uint16_t present, uint16_t defaulted_bit,
                       uint8_t present_on, uint8_t defaulted)
{
    if (sd->rev != 1)
        return STATUS_UNKNOWN_REVISION;
    if (sd->control & SE_SELF_RELATIVE)
        return STATUS_INVALID_SECURITY_DESCR;
    sd->control &= (uint16_t) ~(present | defaulted_bit);
    sd->part[which] = present_on ? p : NULL;
    if (present_on)
        sd->control |= present | (defaulted ? defaulted_bit : 0);
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlSetDaclSecurityDescriptor(struct sd_abs *sd, uint8_t present, struct acl *dacl,
                                                uint8_t defaulted)
{
    return sd_set(sd, SD_DACL, dacl, SE_DACL_PRESENT, SE_DACL_DEFAULTED, present, defaulted);
}

static MS NTSTATUS RtlSetSaclSecurityDescriptor(struct sd_abs *sd, uint8_t present, struct acl *sacl,
                                                uint8_t defaulted)
{
    return sd_set(sd, SD_SACL, sacl, SE_SACL_PRESENT, SE_SACL_DEFAULTED, present, defaulted);
}

static MS NTSTATUS RtlSetOwnerSecurityDescriptor(struct sd_abs *sd, struct sid *owner, uint8_t defaulted)
{
    return sd_set(sd, SD_OWNER, owner, 0, SE_OWNER_DEFAULTED, 1, defaulted);
}

static MS NTSTATUS RtlSetGroupSecurityDescriptor(struct sd_abs *sd, struct sid *group, uint8_t defaulted)
{
    return sd_set(sd, SD_GROUP, group, 0, SE_GROUP_DEFAULTED, 1, defaulted);
}

static NTSTATUS sd_get_acl(const struct sd_abs *sd, int which, uint16_t present_bit, uint16_t defaulted_bit,
                           uint8_t *present, struct acl **acl, uint8_t *defaulted)
{
    if (sd->rev != 1)
        return STATUS_UNKNOWN_REVISION;
    *present = (sd->control & present_bit) != 0;
    if (*present) {
        *acl = sd_part(sd, which);
        *defaulted = (sd->control & defaulted_bit) != 0;
    }
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlGetDaclSecurityDescriptor(const struct sd_abs *sd, uint8_t *present, struct acl **dacl,
                                                uint8_t *defaulted)
{
    return sd_get_acl(sd, SD_DACL, SE_DACL_PRESENT, SE_DACL_DEFAULTED, present, dacl, defaulted);
}

static MS NTSTATUS RtlGetSaclSecurityDescriptor(const struct sd_abs *sd, uint8_t *present, struct acl **sacl,
                                                uint8_t *defaulted)
{
    return sd_get_acl(sd, SD_SACL, SE_SACL_PRESENT, SE_SACL_DEFAULTED, present, sacl, defaulted);
}

static MS NTSTATUS RtlGetOwnerSecurityDescriptor(const struct sd_abs *sd, struct sid **owner, uint8_t *defaulted)
{
    if (sd->rev != 1)
        return STATUS_UNKNOWN_REVISION;
    *owner = sd_part(sd, SD_OWNER);
    *defaulted = (sd->control & SE_OWNER_DEFAULTED) != 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlGetGroupSecurityDescriptor(const struct sd_abs *sd, struct sid **group, uint8_t *defaulted)
{
    if (sd->rev != 1)
        return STATUS_UNKNOWN_REVISION;
    *group = sd_part(sd, SD_GROUP);
    *defaulted = (sd->control & SE_GROUP_DEFAULTED) != 0;
    return STATUS_SUCCESS;
}

static uint32_t part_len(const void *sd, int which)
{
    void *p = sd_part(sd, which);
    if (!p)
        return 0;
    uint32_t n = which <= SD_GROUP ? RtlLengthSid(p) : ((struct acl *)p)->size;
    return (n + 3) & ~3u;
}

static MS uint32_t RtlLengthSecurityDescriptor(const void *sd)
{
    return (uint32_t)sizeof(struct sd_rel) + part_len(sd, SD_OWNER) + part_len(sd, SD_GROUP) +
           part_len(sd, SD_SACL) + part_len(sd, SD_DACL);
}

static MS NTSTATUS RtlAbsoluteToSelfRelativeSD(const struct sd_abs *abs, struct sd_rel *rel, uint32_t *len)
{
    if (abs->control & SE_SELF_RELATIVE)
        return STATUS_BAD_DESCRIPTOR_FORMAT;
    uint32_t need = RtlLengthSecurityDescriptor(abs);
    if (*len < need) {
        *len = need;
        return STATUS_BUFFER_TOO_SMALL;
    }
    memset(rel, 0, need);
    rel->rev = abs->rev;
    rel->control = abs->control | SE_SELF_RELATIVE;
    uint32_t at = sizeof(*rel);
    static const int order[4] = {SD_SACL, SD_DACL, SD_OWNER, SD_GROUP};
    for (int i = 0; i < 4; i++) {
        int w = order[i];
        uint32_t n = part_len(abs, w);
        if (!n)
            continue;
        memcpy((uint8_t *)rel + at, abs->part[w],
               w <= SD_GROUP ? RtlLengthSid(abs->part[w]) : ((struct acl *)abs->part[w])->size);
        rel->part[w] = at;
        at += n;
    }
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlMakeSelfRelativeSD(const struct sd_abs *abs, struct sd_rel *rel, uint32_t *len)
{
    if (abs->control & SE_SELF_RELATIVE) {
        uint32_t need = RtlLengthSecurityDescriptor(abs);
        if (*len < need) {
            *len = need;
            return STATUS_BUFFER_TOO_SMALL;
        }
        memcpy(rel, abs, need);
        return STATUS_SUCCESS;
    }
    return RtlAbsoluteToSelfRelativeSD(abs, rel, len);
}

/* a self-relative copy in pool memory, which SeReleaseSecurityDescriptor frees */
static MS NTSTATUS SeCaptureSecurityDescriptor(const struct sd_abs *src, int8_t mode, uint32_t pool,
                                               uint8_t force, void **out)
{
    (void)mode, (void)pool, (void)force;
    if (!src) {
        *out = NULL;
        return STATUS_SUCCESS;
    }
    if (src->rev != 1)
        return STATUS_UNKNOWN_REVISION;
    uint32_t n = RtlLengthSecurityDescriptor(src);
    void *copy = kmalloc(n);
    if (!copy)
        return STATUS_INSUFFICIENT_RESOURCES;
    NTSTATUS st = RtlMakeSelfRelativeSD(src, copy, &n);
    if (st != STATUS_SUCCESS) {
        kfree(copy);
        return st;
    }
    *out = copy;
    return STATUS_SUCCESS;
}

static MS void SeReleaseSecurityDescriptor(void *sd, int8_t mode, uint8_t force)
{
    (void)mode, (void)force;
    kfree(sd);
}

static MS NTSTATUS ObGetObjectSecurity(void *obj, void **sd, uint8_t *allocated)
{
    (void)obj;
    *sd = NULL; /* an object with no security descriptor: everyone has access */
    *allocated = 0;
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwSetSecurityObject(void *h, uint32_t info, void *sd)
{
    (void)info, (void)sd;
    return h ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

static MS NTSTATUS ObSetSecurityObjectByPointer(void *obj, uint32_t info, void *sd)
{
    (void)info, (void)sd;
    return obj ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static MS uint8_t SeAccessCheck(void *sd, void *subject, uint8_t locked, uint32_t desired, uint32_t previous,
                                void **privileges, const uint32_t *mapping, int8_t mode, uint32_t *granted,
                                NTSTATUS *status)
{
    (void)sd, (void)subject, (void)locked, (void)mode;
    if (privileges)
        *privileges = NULL;
    if (desired & 0x02000000u) /* MAXIMUM_ALLOWED: the mapping's GenericAll */
        desired = (desired & ~0x02000000u) | (mapping ? mapping[3] : 0x1f01ffu);
    *granted = desired | previous;
    *status = STATUS_SUCCESS;
    return 1;
}

static MS void SeCaptureSubjectContext(void *ctx)
{
    memset(ctx, 0, 32);
}

/* SE_EXPORTS: the privileges' LUIDs and the well-known SIDs, in the order of Windows 10's structure */
static uint64_t v_se_exports[96];
static void *v_se_exports_ptr = v_se_exports; /* SeExports is a PSE_EXPORTS variable */
static uint8_t se_sids[40][16];

static void *make_sid(int i, uint8_t auth, int n, uint32_t a, uint32_t b)
{
    struct sid *s = (struct sid *)se_sids[i];
    s->rev = 1, s->count = (uint8_t)n, s->auth[5] = auth;
    s->sub[0] = a;
    if (n > 1)
        s->sub[1] = b;
    return s;
}

static void se_exports_init(void)
{
    if (v_se_exports[0])
        return;
    static const uint8_t first[23] = {2,  3,  4,  5,  6,  7,  8,  9,  10, 15, 14, 11,
                                      12, 13, 16, 17, 18, 19, 20, 21, 22, 23, 24};
    for (int i = 0; i < 23; i++)
        v_se_exports[i] = first[i];
    void *world = make_sid(1, 1, 1, 0, 0);
    void *sids[22] = {
        make_sid(0, 0, 1, 0, 0),    world,
        make_sid(2, 2, 1, 0, 0),    make_sid(3, 3, 1, 0, 0),
        make_sid(4, 3, 1, 1, 0),    make_sid(5, 5, 0, 0, 0),
        make_sid(6, 5, 1, 1, 0),    make_sid(7, 5, 1, 2, 0),
        make_sid(8, 5, 1, 3, 0),    make_sid(9, 5, 1, 4, 0),
        make_sid(10, 5, 1, 18, 0),  make_sid(11, 5, 2, 32, 544),
        make_sid(12, 5, 2, 32, 545), make_sid(13, 5, 2, 32, 546),
        make_sid(14, 5, 2, 32, 547), make_sid(15, 5, 2, 32, 548),
        make_sid(16, 5, 2, 32, 549), make_sid(17, 5, 2, 32, 550),
        make_sid(18, 5, 2, 32, 551), make_sid(19, 5, 1, 11, 0),
        make_sid(20, 5, 1, 12, 0),  make_sid(21, 5, 1, 7, 0),
    };
    for (int i = 0; i < 22; i++)
        v_se_exports[23 + i] = (uint64_t)(uintptr_t)sids[i];
    v_se_exports[45] = 25, v_se_exports[46] = 26, v_se_exports[47] = 27;
    v_se_exports[48] = (uint64_t)(uintptr_t)make_sid(22, 5, 1, 19, 0);
    v_se_exports[49] = (uint64_t)(uintptr_t)make_sid(23, 5, 1, 20, 0);
    for (int i = 0; i < 8; i++)
        v_se_exports[50 + i] = 28u + (uint32_t)i;
    v_se_exports[58] = (uint64_t)(uintptr_t)make_sid(24, 5, 1, 17, 0);
    static const uint32_t levels[5] = {0, 4096, 8192, 12288, 16384};
    for (int i = 0; i < 5; i++)
        v_se_exports[59 + i] = (uint64_t)(uintptr_t)make_sid(25 + i, 16, 1, levels[i], 0);
    v_se_exports[64] = (uint64_t)(uintptr_t)make_sid(30, 3, 1, 4, 0);
    for (int i = 65; i < 96; i++) /* newer SIDs (app packages, user-mode drivers...): a valid SID each */
        v_se_exports[i] = (uint64_t)(uintptr_t)world;
}

/* ---- singly linked lists the processor updates atomically (SLIST_HEADER), here with interrupts off */

struct slist {
    uint64_t q0; /* depth (16 bits), sequence */
    uint64_t q1; /* header type (bit 0), next entry (bits 4-63) */
};

static void *slist_first(const struct slist *h)
{
    return (void *)(uintptr_t)(h->q1 & ~0xfull);
}

static void slist_set(struct slist *h, void *first, int delta)
{
    uint64_t depth = (h->q0 + (uint64_t)(int64_t)delta) & 0xffff, seq = (h->q0 >> 16) + 1;
    h->q0 = seq << 16 | depth;
    h->q1 = first ? ((uint64_t)(uintptr_t)first & ~0xfull) | 1 : 0;
}

static MS void *ExpInterlockedPushEntrySList(struct slist *h, void **entry)
{
    uint64_t f = irq_off();
    void *old = slist_first(h);
    *entry = old;
    slist_set(h, entry, 1);
    irq_on(f);
    return old;
}

static MS void *ExpInterlockedPopEntrySList(struct slist *h)
{
    uint64_t f = irq_off();
    void **first = slist_first(h);
    if (first)
        slist_set(h, *first, -1);
    irq_on(f);
    return first;
}

static MS void *ExpInterlockedFlushSList(struct slist *h)
{
    uint64_t f = irq_off();
    void *first = slist_first(h);
    h->q0 = (h->q0 >> 16) + 1;
    h->q0 <<= 16;
    h->q1 = 0;
    irq_on(f);
    return first;
}

static MS void *ExInterlockedPushEntrySList(struct slist *h, void **entry, void *lock)
{
    (void)lock;
    return ExpInterlockedPushEntrySList(h, entry);
}

static MS void *ExInterlockedPopEntrySList(struct slist *h, void *lock)
{
    (void)lock;
    return ExpInterlockedPopEntrySList(h);
}

static MS uint16_t ExQueryDepthSList(const struct slist *h)
{
    return (uint16_t)h->q0;
}

static MS void *RtlFirstEntrySList(const struct slist *h)
{
    return slist_first(h);
}

static MS void InitializeSListHead(struct slist *h)
{
    h->q0 = h->q1 = 0;
}

/* LIST_ENTRY and SINGLE_LIST_ENTRY under a spin lock */
struct list_entry {
    struct list_entry *f, *b;
};

static MS struct list_entry *ExInterlockedInsertHeadList(struct list_entry *head, struct list_entry *e, void *lock)
{
    (void)lock;
    uint64_t fl = irq_off();
    struct list_entry *first = head->f;
    e->f = first, e->b = head;
    first->b = e, head->f = e;
    irq_on(fl);
    return first == head ? NULL : first;
}

static MS struct list_entry *ExInterlockedRemoveHeadList(struct list_entry *head, void *lock)
{
    (void)lock;
    uint64_t fl = irq_off();
    struct list_entry *e = head->f;
    if (e == head) {
        irq_on(fl);
        return NULL;
    }
    head->f = e->f;
    e->f->b = head;
    irq_on(fl);
    return e;
}

static MS void *ExInterlockedPushEntryList(void **head, void **e, void *lock)
{
    (void)lock;
    uint64_t fl = irq_off();
    void *old = *head;
    *e = old;
    *head = e;
    irq_on(fl);
    return old;
}

static MS void *ExInterlockedPopEntryList(void **head, void *lock)
{
    (void)lock;
    uint64_t fl = irq_off();
    void **first = *head;
    if (first)
        *head = *first;
    irq_on(fl);
    return first;
}

/* ---- lookaside lists: GENERAL_LOOKASIDE, which drivers' inline ExAllocateFrom...LookasideList code reads */

typedef void *(MS *la_alloc_fn)(uint32_t type, size_t size, uint32_t tag);
typedef void(MS *la_free_fn)(void *p);
typedef void *(MS *la_alloc_ex_fn)(uint32_t type, size_t size, uint32_t tag, void *list);
typedef void(MS *la_free_ex_fn)(void *p, void *list);

struct lookaside {
    struct slist head;                                 /* 0x00 */
    uint16_t depth, max_depth;                         /* 0x10 */
    uint32_t total_allocs, alloc_misses, total_frees;  /* 0x14 */
    uint32_t free_misses, type, tag, size;             /* 0x20 */
    void *alloc, *free;                                /* 0x30 */
    struct list_entry entry;                           /* 0x40 */
    uint32_t last_total, last_misses, future[2];       /* 0x50 */
};
_Static_assert(sizeof(struct lookaside) == 0x60, "GENERAL_LOOKASIDE_POOL");

static MS void *la_default_alloc_ex(uint32_t type, size_t size, uint32_t tag, void *list)
{
    (void)list;
    return ExAllocatePoolWithTag(type, size, tag);
}

static MS void la_default_free_ex(void *p, void *list)
{
    (void)list;
    ExFreePool(p);
}

static void la_init(struct lookaside *l, void *alloc, void *free, uint32_t type, size_t size, uint32_t tag,
                    uint16_t depth)
{
    memset(l, 0, sizeof(*l));
    l->depth = depth ? depth : 32;
    l->max_depth = 256;
    l->type = type, l->tag = tag, l->size = (uint32_t)size;
    l->alloc = alloc, l->free = free;
    l->entry.f = l->entry.b = &l->entry;
}

static MS void ExInitializeNPagedLookasideList(struct lookaside *l, la_alloc_fn alloc, la_free_fn free,
                                               uint32_t flags, size_t size, uint32_t tag, uint16_t depth)
{
    (void)flags;
    la_init(l, alloc ? (void *)alloc : (void *)ExAllocatePoolWithTag, free ? (void *)free : (void *)ExFreePool, 0,
            size, tag, depth);
}

static MS void ExInitializePagedLookasideList(struct lookaside *l, la_alloc_fn alloc, la_free_fn free,
                                              uint32_t flags, size_t size, uint32_t tag, uint16_t depth)
{
    (void)flags;
    la_init(l, alloc ? (void *)alloc : (void *)ExAllocatePoolWithTag, free ? (void *)free : (void *)ExFreePool, 1,
            size, tag, depth);
}

static MS void ExDeleteNPagedLookasideList(struct lookaside *l)
{
    void *e;
    while ((e = ExpInterlockedPopEntrySList(&l->head)))
        ((la_free_fn)l->free)(e);
}

static MS void *ExAllocateFromNPagedLookasideList(struct lookaside *l)
{
    l->total_allocs++;
    void *e = ExpInterlockedPopEntrySList(&l->head);
    if (!e) {
        l->alloc_misses++;
        e = ((la_alloc_fn)l->alloc)(l->type, l->size, l->tag);
    }
    return e;
}

static MS void ExFreeToNPagedLookasideList(struct lookaside *l, void *e)
{
    l->total_frees++;
    if (ExQueryDepthSList(&l->head) >= l->depth) {
        l->free_misses++;
        ((la_free_fn)l->free)(e);
    } else {
        ExpInterlockedPushEntrySList(&l->head, e);
    }
}

static MS NTSTATUS ExInitializeLookasideListEx(struct lookaside *l, la_alloc_ex_fn alloc, la_free_ex_fn free,
                                               uint32_t type, uint32_t flags, size_t size, uint32_t tag,
                                               uint16_t depth)
{
    (void)flags;
    la_init(l, alloc ? (void *)alloc : (void *)la_default_alloc_ex, free ? (void *)free : (void *)la_default_free_ex,
            type, size, tag, depth);
    return STATUS_SUCCESS;
}

static MS void ExFlushLookasideListEx(struct lookaside *l)
{
    void *e;
    while ((e = ExpInterlockedPopEntrySList(&l->head)))
        ((la_free_ex_fn)l->free)(e, l);
}

static MS void *ExAllocateFromLookasideListEx(struct lookaside *l)
{
    l->total_allocs++;
    void *e = ExpInterlockedPopEntrySList(&l->head);
    if (!e) {
        l->alloc_misses++;
        e = ((la_alloc_ex_fn)l->alloc)(l->type, l->size, l->tag, l);
    }
    return e;
}

static MS void ExFreeToLookasideListEx(struct lookaside *l, void *e)
{
    l->total_frees++;
    if (ExQueryDepthSList(&l->head) >= l->depth) {
        l->free_misses++;
        ((la_free_ex_fn)l->free)(e, l);
    } else {
        ExpInterlockedPushEntrySList(&l->head, e);
    }
}

/* ---- physical memory for programs */

#define PAGE_NOCACHE_ 0x200u
#define PAGE_WRITECOMBINE_ 0x400u

static MS NTSTATUS ZwOpenSection(void **h, uint32_t access, const struct obj_attr *oa)
{
    (void)access;
    char name[96];
    narrow(oa ? oa->name : NULL, name, sizeof(name));
    if (str_casecmp(name, "\\Device\\PhysicalMemory"))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *h = SECTION_HANDLE;
    return STATUS_SUCCESS;
}

/* frames mapped into the calling program, or for a request with no program behind it into the kernel */
static void *map_frames(const uint64_t *frames, uint32_t n, bool uncached, bool user)
{
    if (user) {
        uint32_t at = w32_vm_map_phys(frames, n, uncached);
        if (at)
            return (void *)(uintptr_t)at;
    }
    for (uint32_t i = 1; i < n; i++)
        if (frames[i] != frames[0] + i)
            return NULL;
    return uncached ? vmm_map_uncached(frames[0] << 12, n * 4096u) : vmm_map_phys64(frames[0] << 12, n * 4096u);
}

/* \Device\PhysicalMemory: the view starts at the page holding the offset; offset and size come back rounded */
static MS NTSTATUS ZwMapViewOfSection(void *h, void *process, void **base, uint64_t zero_bits, size_t commit,
                                      int64_t *offset, size_t *size, uint32_t inherit, uint32_t type,
                                      uint32_t protect)
{
    (void)zero_bits, (void)commit, (void)inherit, (void)type;
    if (h != SECTION_HANDLE)
        return STATUS_INVALID_HANDLE;
    if (!base || !size || !*size)
        return STATUS_INVALID_PARAMETER;
    if (*base)
        return STATUS_CONFLICTING_ADDRESSES; /* a view at an address the driver chooses is not kept */
    uint64_t at = offset ? (uint64_t)*offset : 0, first = at & ~0xfffull;
    uint64_t span = ((at + *size + 0xfff) & ~0xfffull) - first;
    if (span > (256u << 20))
        return STATUS_INVALID_PARAMETER;
    uint32_t n = (uint32_t)(span >> 12);
    uint64_t *frames = kmalloc(n * 8u);
    if (!frames)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (uint32_t i = 0; i < n; i++)
        frames[i] = (first >> 12) + i;
    bool uncached = (protect & (PAGE_NOCACHE_ | PAGE_WRITECOMBINE_)) != 0;
    void *v = map_frames(frames, n, uncached, (intptr_t)process == -1 || process == fake_process);
    kfree(frames);
    if (!v)
        return STATUS_INSUFFICIENT_RESOURCES;
    *base = v;
    *size = (size_t)span;
    if (offset)
        *offset = (int64_t)first;
    return STATUS_SUCCESS;
}

static MS NTSTATUS ZwUnmapViewOfSection(void *process, void *base)
{
    (void)process;
    uintptr_t v = (uintptr_t)base;
    if (v < 0x100000000ull)
        w32_vm_unmap_shared((uint32_t)v & ~0xfffu); /* a program's view; kernel views stay */
    return STATUS_SUCCESS;
}

static MS void *MmMapLockedPagesSpecifyCache(struct mdl *m, int mode, int cache, void *at, uint32_t bug,
                                             uint32_t prio)
{
    (void)at, (void)bug, (void)prio;
    if (mode == 1) { /* UserMode: the MDL's pages in the calling program */
        uint32_t n = (uint32_t)((m->offset + m->count + 0xfffu) >> 12);
        uint8_t *v = map_frames((uint64_t *)(m + 1), n, cache != 1 /* MmCached */, true);
        return v && (uintptr_t)v < 0x100000000ull ? v + m->offset : NULL;
    }
    m->flags |= MDL_MAPPED_TO_SYSTEM_VA;
    return m->mapped = (uint8_t *)m->start + m->offset;
}

static MS void *MmMapLockedPages(struct mdl *m, int mode)
{
    return MmMapLockedPagesSpecifyCache(m, mode, 1, NULL, 0, 0);
}

static MS void MmUnmapLockedPages(void *base, struct mdl *m)
{
    (void)m;
    uintptr_t v = (uintptr_t)base;
    if (v < 0x100000000ull)
        w32_vm_unmap_shared((uint32_t)v & ~0xfffu);
}

#define MDL_OWNS_PAGES 0x4000 /* our own flag: the pages came from MmAllocatePagesForMdl */

static MS struct mdl *MmAllocatePagesForMdlEx(uint64_t low, uint64_t high, uint64_t skip, size_t total,
                                              int cache, uint32_t flags)
{
    (void)skip, (void)cache, (void)flags;
    size_t size = (total + 0xfff) & ~(size_t)0xfff;
    if (!size || size > (64u << 20))
        return NULL;
    uint8_t *pages = kmalloc_pages(size);
    if (!pages)
        return NULL;
    memset(pages, 0, size);
    struct mdl *m = IoAllocateMdl(pages, (uint32_t)size, 0, 0, NULL);
    if (!m) {
        kfree_pages(pages);
        return NULL;
    }
    mdl_pages(m, false, false);
    uint64_t *pfn = (uint64_t *)(m + 1);
    for (size_t i = 0; i < size >> 12; i++)
        if (pfn[i] << 12 < low || pfn[i] << 12 > high) { /* outside what the caller can reach */
            kfree_pages(pages);
            kfree(m);
            return NULL;
        }
    m->flags |= MDL_PAGES_LOCKED | MDL_OWNS_PAGES;
    m->mapped = NULL;
    return m;
}

static MS struct mdl *MmAllocatePagesForMdl(uint64_t low, uint64_t high, uint64_t skip, size_t total)
{
    return MmAllocatePagesForMdlEx(low, high, skip, total, 1, 0);
}

static MS void MmFreePagesFromMdl(struct mdl *m)
{
    if (m && (m->flags & MDL_OWNS_PAGES)) {
        kfree_pages(m->start);
        m->flags &= (int16_t)~MDL_OWNS_PAGES;
    }
}

/* ---- ZwQuerySystemInformation */

/* the image ZwQuerySystemInformation gives for ntoskrnl.exe: headers and an export directory whose entries
   jump to what ntk_exports has, for drivers that look up kernel functions by walking ntoskrnl's exports */
static uint8_t *kernel_image;
static uint32_t kernel_image_size;
static void *lookup(const char *name);
static const struct ntk_export *more_exports;
static size_t more_export_count;

static void sort_names(const char **v, size_t n)
{
    for (size_t gap = n / 2; gap; gap /= 2)
        for (size_t i = gap; i < n; i++)
            for (size_t j = i; j >= gap && strcmp(v[j - gap], v[j]) > 0; j -= gap) {
                const char *t = v[j];
                v[j] = v[j - gap], v[j - gap] = t;
            }
}

static void put16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, 2);
}

static void put32_(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static void build_kernel_image(void)
{
    if (kernel_image || !more_exports)
        return;
    size_t n = 0, names = 0;
    const char **sorted = kmalloc(more_export_count * sizeof(*sorted));
    if (!sorted)
        return;
    for (size_t i = 0; i < more_export_count; i++) {
        bool dup = false;
        for (size_t j = 0; j < n && !dup; j++)
            dup = !strcmp(sorted[j], more_exports[i].name);
        if (!dup) {
            sorted[n++] = more_exports[i].name;
            names += strlen(more_exports[i].name) + 1;
        }
    }
    sort_names(sorted, n);
    /* headers (0x400), export directory (0x28), address/name/ordinal tables, names, then 16-byte thunks */
    uint32_t dir = 0x400, funcs = dir + 0x28, name_ptrs = funcs + 4 * (uint32_t)n,
             ords = name_ptrs + 4 * (uint32_t)n, strs = ords + 2 * (uint32_t)n,
             thunks = (strs + (uint32_t)names + 32 + 15) & ~15u, end = thunks + 16 * (uint32_t)n;
    uint32_t size = (end + 0xfff) & ~0xfffu;
    uint8_t *img = kmalloc_pages(size);
    if (!img) {
        kfree(sorted);
        return;
    }
    memset(img, 0, size);
    img[0] = 'M', img[1] = 'Z';
    put32_(img + 0x3c, 0x80);
    uint8_t *nt = img + 0x80;
    memcpy(nt, "PE\0\0", 4);
    put16(nt + 4, 0x8664);
    put16(nt + 6, 1);
    put16(nt + 20, 0xf0); /* SizeOfOptionalHeader */
    put16(nt + 22, 0x2022);
    uint8_t *opt = nt + 24;
    put16(opt, 0x20b);
    memcpy(opt + 24, &(uint64_t){(uint64_t)(uintptr_t)img}, 8); /* ImageBase */
    put32_(opt + 32, 0x1000), put32_(opt + 36, 0x200);
    put16(opt + 40, 10);
    put32_(opt + 56, size), put32_(opt + 60, 0x400);
    put16(opt + 68, 1);   /* native */
    put32_(opt + 108, 16); /* NumberOfRvaAndSizes */
    put32_(opt + 112, dir), put32_(opt + 116, end - dir);
    uint8_t *sec = opt + 0xf0;
    memcpy(sec, ".text", 5);
    put32_(sec + 8, size - 0x400), put32_(sec + 12, 0x400);
    put32_(sec + 16, size - 0x400), put32_(sec + 20, 0x400);
    put32_(sec + 36, 0x60000020u);
    uint8_t *d = img + dir;
    uint32_t name_at = strs;
    memcpy(img + name_at, "ntoskrnl.exe", 13);
    put32_(d + 12, name_at);
    name_at += 13;
    put32_(d + 16, 1);
    put32_(d + 20, (uint32_t)n), put32_(d + 24, (uint32_t)n);
    put32_(d + 28, funcs), put32_(d + 32, name_ptrs), put32_(d + 36, ords);
    for (size_t i = 0; i < n; i++) {
        uint8_t *t = img + thunks + 16 * i; /* jmp [rip+0]; dq target */
        t[0] = 0xff, t[1] = 0x25;
        uint64_t target = (uint64_t)(uintptr_t)lookup(sorted[i]);
        memcpy(t + 6, &target, 8);
        put32_(img + funcs + 4 * i, thunks + 16 * (uint32_t)i);
        put32_(img + name_ptrs + 4 * i, name_at);
        put16(img + ords + 2 * i, (uint16_t)i);
        size_t l = strlen(sorted[i]) + 1;
        memcpy(img + name_at, sorted[i], l);
        name_at += (uint32_t)l;
    }
    kfree(sorted);
    kernel_image = img;
    kernel_image_size = size;
}

/* RTL_PROCESS_MODULES: ntoskrnl.exe, hal.dll, then the drivers loaded, in the layout of a 64-bit or a
   32-bit caller; the size needed */
uint32_t ntk_modules(void *out, uint32_t len, bool wide)
{
    build_kernel_image();
    uint32_t head = wide ? 8 : 4, entry = wide ? 296 : 284, count = 2;
    for (int i = 0; i < MAX_DRIVERS; i++)
        count += drivers[i].used;
    uint32_t need = head + count * entry;
    if (!out || len < need)
        return need;
    uint8_t *buf = out;
    memset(buf, 0, need);
    put32_(buf, count);
    uint8_t *e = buf + head;
    for (int i = -2; i < MAX_DRIVERS; i++) {
        if (i >= 0 && !drivers[i].used)
            continue;
        char path[256];
        uint64_t base;
        uint32_t size;
        if (i == -2)
            ksnprintf(path, sizeof(path), "\\SystemRoot\\system32\\ntoskrnl.exe"), base = (uintptr_t)kernel_image,
                                                                                  size = kernel_image_size;
        else if (i == -1)
            ksnprintf(path, sizeof(path), "\\SystemRoot\\system32\\hal.dll"), base = (uintptr_t)kernel_image,
                                                                             size = kernel_image_size;
        else
            ksnprintf(path, sizeof(path), "\\SystemRoot\\System32\\drivers\\%s.sys", drivers[i].name),
                base = (uintptr_t)drivers[i].image, size = drivers[i].size;
        uint32_t idx = (uint32_t)(e - buf - head) / entry;
        if (wide) {
            memcpy(e + 16, &base, 8);
            put32_(e + 24, size);
            put32_(e + 28, 0x08804000u); /* LDRP_ENTRY_PROCESSED | LDRP_IMAGE_DLL... as Windows reports */
            put16(e + 32, (uint16_t)idx), put16(e + 34, 0), put16(e + 36, 1);
        } else {
            put32_(e + 8, (uint32_t)base);
            put32_(e + 12, size);
            put32_(e + 16, 0x08804000u);
            put16(e + 20, (uint16_t)idx), put16(e + 22, 0), put16(e + 24, 1);
        }
        size_t l = strlen(path);
        const char *slash = strrchr(path, '\\');
        put16(e + (wide ? 38 : 26), (uint16_t)(slash ? slash - path + 1 : 0));
        memcpy(e + (wide ? 40 : 28), path, l < 255 ? l : 255);
        e += entry;
    }
    return need;
}

static MS NTSTATUS ZwQuerySystemInformation(uint32_t cls, void *out, uint32_t len, uint32_t *ret)
{
    uint8_t *buf = out;
    uint32_t need;
    switch (cls) {
    case 0: /* SystemBasicInformation */
        need = 64;
        break;
    case 1: /* SystemProcessorInformation */
        need = 12;
        break;
    case 3: /* SystemTimeOfDayInformation */
        need = 48;
        break;
    case 11: /* SystemModuleInformation */
        need = ntk_modules(NULL, 0, true);
        break;
    case 35: /* SystemKernelDebuggerInformation */
        need = 2;
        break;
    default:
        if (ret)
            *ret = 0;
        return STATUS_INVALID_INFO_CLASS;
    }
    if (ret)
        *ret = need;
    if (!buf || len < need)
        return STATUS_INFO_LENGTH_MISMATCH;
    memset(buf, 0, need);
    struct heap_stats hs;
    heap_get_stats(&hs);
    uint64_t now;
    switch (cls) {
    case 0:
        put32_(buf + 4, 156250);
        put32_(buf + 8, 4096);
        put32_(buf + 12, (uint32_t)(hs.total / 4096 + vmm_high_total_pages()));
        put32_(buf + 16, 1);
        put32_(buf + 20, (uint32_t)(hs.total / 4096 + vmm_high_total_pages()));
        put32_(buf + 24, 0x10000);
        memcpy(buf + 32, &(uint64_t){0x10000}, 8);
        memcpy(buf + 40, &(uint64_t){0x7ffffffeffffull}, 8);
        memcpy(buf + 48, &(uint64_t){KeQueryActiveProcessors()}, 8);
        buf[56] = (uint8_t)MIN(hal_cpu_count(), 64);
        break;
    case 1:
        buf[0] = 9; /* PROCESSOR_ARCHITECTURE_AMD64 */
        buf[2] = 6;
        put16(buf + 6, (uint16_t)hal_cpu_count());
        break;
    case 3:
        KeQuerySystemTimePrecise(&now);
        memcpy(buf, &(uint64_t){now - KeQueryInterruptTime()}, 8);
        memcpy(buf + 8, &now, 8);
        break;
    case 11:
        ntk_modules(buf, len, true);
        break;
    case 35:
        buf[0] = v_kd_enabled, buf[1] = v_kd_not_present;
        break;
    }
    return STATUS_SUCCESS;
}

/* ---- a routine run on every processor (KeGenericCallDpc); drivers run on one processor here */

struct call_dpc_sync {
    volatile int32_t waiting;
};

static MS void KeGenericCallDpc(void(MS *fn)(void *dpc, void *ctx, void *arg1, void *arg2), void *ctx)
{
    uint8_t dpc[64] = {0};
    struct call_dpc_sync s = {1};
    fn(dpc, ctx, &s, &s);
}

static MS void KeSignalCallDpcDone(struct call_dpc_sync *s)
{
    s->waiting--;
}

static MS uint8_t KeSignalCallDpcSynchronize(struct call_dpc_sync *s)
{
    (void)s;
    return 1; /* the last processor to arrive */
}

static MS NTSTATUS KeGetProcessorNumberFromIndex(uint32_t index, uint8_t *number)
{
    if (index >= (uint32_t)hal_cpu_count())
        return STATUS_INVALID_PARAMETER;
    memset(number, 0, 4);
    number[2] = (uint8_t)index;
    return STATUS_SUCCESS;
}

static MS uint32_t KeGetProcessorIndexFromNumber(const uint8_t *number)
{
    return number[2];
}

/* ---- tracing: ETW providers registered and never enabled; WPP and its in-flight recorder */

static MS NTSTATUS EtwRegister(const void *guid, void *cb, void *ctx, uint64_t *handle)
{
    (void)guid, (void)cb, (void)ctx;
    static uint64_t next = 1;
    *handle = next++;
    return STATUS_SUCCESS;
}

static MS void *WppAutoLogGetDefaultHandle(void)
{
    return NULL;
}

/* ---- callbacks drivers register and that never fire here */

static uint8_t callback_object[32];

static MS NTSTATUS ExCreateCallback(void **obj, const struct obj_attr *oa, uint8_t create, uint8_t multiple)
{
    (void)oa, (void)create, (void)multiple;
    *obj = callback_object;
    return STATUS_SUCCESS;
}

static MS void *ExRegisterCallback(void *obj, void *fn, void *ctx)
{
    (void)fn, (void)ctx;
    return obj ? callback_object + 16 : NULL;
}

static MS NTSTATUS PoRegisterPowerSettingCallback(void *dev, const void *guid, void *fn, void *ctx, void **handle)
{
    (void)dev, (void)guid, (void)fn, (void)ctx;
    if (handle)
        *handle = callback_object + 8;
    return STATUS_SUCCESS;
}

static MS NTSTATUS IoRegisterPlugPlayNotification(uint32_t category, uint32_t flags, void *data, void *drv,
                                                  void *fn, void *ctx, void **entry)
{
    (void)category, (void)flags, (void)data, (void)drv, (void)fn, (void)ctx;
    *entry = callback_object + 24;
    return STATUS_SUCCESS;
}

/* an empty list: no other driver's interfaces are known here */
static MS NTSTATUS IoGetDeviceInterfaces(const void *guid, void *pdo, uint32_t flags, uint16_t **list)
{
    (void)guid, (void)pdo, (void)flags;
    *list = kzalloc(4);
    return *list ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* ---- runtime helpers */

static MS void *IoAllocateErrorLogEntry(void *obj, uint8_t size)
{
    (void)obj, (void)size;
    return NULL; /* no event log: drivers skip the entry */
}

static MS void RtlAssert(const char *what, const char *file, uint32_t line, const char *msg)
{
    klog("ntk: a driver's assertion failed: %s (%s:%u) %s", what ? what : "", file ? file : "", line,
         msg ? msg : "");
}

static MS void IoGetStackLimits(uint64_t *low, uint64_t *high)
{
    uint64_t sp = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    *low = (sp & ~0xfffull) - 0x4000;
    *high = (sp | 0xfff) + 1;
}

static MS uint32_t RtlRandomEx(uint32_t *seed)
{
    *seed = (uint32_t)(((uint64_t)*seed * 0x7fffffedu + 0x7fffffc3u) % 0x7fffffffu);
    return *seed;
}

static MS void ExSystemTimeToLocalTime(const int64_t *sys, int64_t *local)
{
    *local = *sys; /* the system clock keeps local time as UTC */
}

struct time_fields {
    int16_t year, month, day, hour, minute, second, ms, weekday;
};

static MS void RtlTimeToTimeFields(const int64_t *t, struct time_fields *f)
{
    int64_t ms = *t / 10000, days = ms / 86400000;
    int64_t rem = ms % 86400000;
    f->ms = (int16_t)(rem % 1000), rem /= 1000;
    f->second = (int16_t)(rem % 60), rem /= 60;
    f->minute = (int16_t)(rem % 60);
    f->hour = (int16_t)(rem / 60);
    f->weekday = (int16_t)((days + 1) % 7); /* 1601-01-01 was a Monday */
    int64_t z = days - 134774 + 719468; /* days since 1970-03-01, as in civil_from_days */
    int64_t era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    f->day = (int16_t)(doy - (153 * mp + 2) / 5 + 1);
    f->month = (int16_t)(mp < 10 ? mp + 3 : mp - 9);
    f->year = (int16_t)(yoe + era * 400 + (f->month <= 2));
}

static MS uint8_t RtlTimeFieldsToTime(const struct time_fields *f, int64_t *t)
{
    if (f->month < 1 || f->month > 12 || f->day < 1 || f->day > 31 || f->year < 1601)
        return 0;
    int64_t y = f->year - (f->month <= 2), era = y / 400, yoe = y - era * 400;
    int64_t doy = (153 * (f->month + (f->month > 2 ? -3 : 9)) + 2) / 5 + f->day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468 + 134774;
    *t = (((days * 24 + f->hour) * 60 + f->minute) * 60 + f->second) * 10000000ll + f->ms * 10000ll;
    return 1;
}

static MS NTSTATUS ExUuidCreate(uint8_t *g)
{
    static uint64_t state;
    if (!state)
        state = __builtin_ia32_rdtsc() | 1;
    for (int i = 0; i < 16; i += 8) {
        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        uint64_t v = state ^ __builtin_ia32_rdtsc();
        memcpy(g + i, &v, 8);
    }
    g[7] = (uint8_t)((g[7] & 0x0f) | 0x40); /* version 4: Data3's high nibble */
    g[8] = (uint8_t)((g[8] & 0x3f) | 0x80);
    return STATUS_SUCCESS;
}

static MS NTSTATUS RtlGUIDFromString(const struct ustr *text, uint8_t *g)
{
    char s[48];
    narrow(text, s, sizeof(s));
    return guid_of_link(s, g) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

static MS NTSTATUS RtlStringFromGUID(const uint8_t *g, struct ustr *out)
{
    char s[40];
    uint32_t d1;
    uint16_t d2, d3;
    memcpy(&d1, g, 4), memcpy(&d2, g + 4, 2), memcpy(&d3, g + 6, 2);
    ksnprintf(s, sizeof(s), "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", d1, d2, d3, g[8], g[9], g[10],
              g[11], g[12], g[13], g[14], g[15]);
    out->buf = kmalloc(39 * 2);
    if (!out->buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (int i = 0; i < 39; i++)
        out->buf[i] = (uint8_t)s[i];
    out->len = 38 * 2, out->max = 39 * 2;
    return STATUS_SUCCESS;
}

static MS uint8_t IoIsWdmVersionAvailable(uint8_t major, uint8_t minor)
{
    (void)minor;
    return major <= 6;
}

static MS uint8_t ntk_true(void)
{
    return 1;
}

static MS NTSTATUS not_supported(void)
{
    return STATUS_NOT_SUPPORTED;
}

static void more_init(const struct ntk_export *exports, size_t count)
{
    more_exports = exports, more_export_count = count;
    se_exports_init();
}

#define NTMORE_EXPORTS                                                                                       \
    E(ObOpenObjectByPointer), E(ObReferenceObjectByPointer), E(RtlLengthSid), E(RtlLengthRequiredSid),       \
        E(RtlValidSid), E(RtlEqualSid), E(RtlCopySid), E(RtlInitializeSid), E(RtlSubAuthoritySid),           \
        E(RtlSubAuthorityCountSid), E(RtlIdentifierAuthoritySid), E(RtlConvertSidToUnicodeString),           \
        E(RtlCreateAcl), E(RtlValidAcl), E(RtlAddAccessAllowedAce), E(RtlAddAccessAllowedAceEx),             \
        E(RtlAddAccessDeniedAce), E(RtlGetAce), E(RtlCreateSecurityDescriptor),                              \
        E(RtlValidSecurityDescriptor), E(RtlSetDaclSecurityDescriptor), E(RtlSetSaclSecurityDescriptor),     \
        E(RtlSetOwnerSecurityDescriptor), E(RtlSetGroupSecurityDescriptor), E(RtlGetDaclSecurityDescriptor), \
        E(RtlGetSaclSecurityDescriptor), E(RtlGetOwnerSecurityDescriptor),                                   \
        E(RtlGetGroupSecurityDescriptor), E(RtlLengthSecurityDescriptor), E(RtlAbsoluteToSelfRelativeSD),    \
        E(RtlMakeSelfRelativeSD), E(SeCaptureSecurityDescriptor), E(SeReleaseSecurityDescriptor),            \
        E(ObGetObjectSecurity), A("ObReleaseObjectSecurity", nothing), E(ZwSetSecurityObject),               \
        A("NtSetSecurityObject", ZwSetSecurityObject), E(ObSetSecurityObjectByPointer), E(SeAccessCheck),    \
        A("SeSinglePrivilegeCheck", ntk_true), A("SeTokenIsAdmin", ntk_true), E(SeCaptureSubjectContext),     \
        A("SeReleaseSubjectContext", nothing), A("SeLockSubjectContext", nothing),                           \
        A("SeUnlockSubjectContext", nothing), E(ExpInterlockedPushEntrySList),                               \
        E(ExpInterlockedPopEntrySList), E(ExpInterlockedFlushSList),                                         \
        A("InterlockedPushEntrySList", ExpInterlockedPushEntrySList),                                        \
        A("InterlockedPopEntrySList", ExpInterlockedPopEntrySList),                                          \
        A("InterlockedFlushSList", ExpInterlockedFlushSList),                                                \
        A("RtlInterlockedPushEntrySList", ExpInterlockedPushEntrySList),                                     \
        A("RtlInterlockedPopEntrySList", ExpInterlockedPopEntrySList),                                       \
        A("RtlInterlockedFlushSList", ExpInterlockedFlushSList), E(ExInterlockedPushEntrySList),             \
        E(ExInterlockedPopEntrySList), A("ExInterlockedFlushSList", ExpInterlockedFlushSList),               \
        E(ExQueryDepthSList), A("RtlQueryDepthSList", ExQueryDepthSList), E(RtlFirstEntrySList),             \
        E(InitializeSListHead), A("RtlInitializeSListHead", InitializeSListHead),                            \
        E(ExInterlockedInsertHeadList), E(ExInterlockedRemoveHeadList), E(ExInterlockedPushEntryList),       \
        E(ExInterlockedPopEntryList), E(ExInitializeNPagedLookasideList), E(ExInitializePagedLookasideList), \
        E(ExDeleteNPagedLookasideList), A("ExDeletePagedLookasideList", ExDeleteNPagedLookasideList),        \
        E(ExAllocateFromNPagedLookasideList), E(ExFreeToNPagedLookasideList),                                \
        A("ExAllocateFromPagedLookasideList", ExAllocateFromNPagedLookasideList),                            \
        A("ExFreeToPagedLookasideList", ExFreeToNPagedLookasideList), E(ExInitializeLookasideListEx),        \
        E(ExFlushLookasideListEx), A("ExDeleteLookasideListEx", ExFlushLookasideListEx),                     \
        E(ExAllocateFromLookasideListEx), E(ExFreeToLookasideListEx), E(ZwOpenSection),                      \
        E(ZwMapViewOfSection), E(ZwUnmapViewOfSection), E(MmMapLockedPagesSpecifyCache),                    \
        E(MmMapLockedPages), E(MmUnmapLockedPages), E(MmAllocatePagesForMdl), E(MmAllocatePagesForMdlEx),    \
        E(MmFreePagesFromMdl), E(ZwQuerySystemInformation),                                                  \
        A("NtQuerySystemInformation", ZwQuerySystemInformation), E(KeGenericCallDpc),                       \
        E(KeSignalCallDpcDone), E(KeSignalCallDpcSynchronize), E(KeGetProcessorNumberFromIndex),            \
        E(KeGetProcessorIndexFromNumber), E(EtwRegister), A("EtwUnregister", status_ok),                     \
        A("EtwEventEnabled", no), A("EtwProviderEnabled", no), A("EtwWrite", status_ok),                     \
        A("EtwWriteEx", status_ok), A("EtwWriteTransfer", status_ok), A("EtwWriteString", status_ok),        \
        A("EtwSetInformation", status_ok), A("EtwActivityIdControl", status_ok),                             \
        A("WmiTraceMessage", status_ok), A("WmiTraceMessageVa", status_ok),                                  \
        A("WmiQueryTraceInformation", not_supported), A("WppAutoLogStart", nothing),                         \
        A("WppAutoLogStop", nothing), A("WppAutoLogTrace", nothing), E(WppAutoLogGetDefaultHandle),          \
        A("imp_WppRecorderReplay", nothing), A("WppRecorderIsDefaultLogAvailable", no),                      \
        A("WppRecorderLogGetDefault", WppAutoLogGetDefaultHandle), A("WppRecorderLogCreate", not_supported), \
        A("WppRecorderLogDelete", nothing), A("WppRecorderLogSetIdentifier", status_ok),                     \
        A("WppRecorderDumpLiveDriverData", not_supported), A("WppRecorderConfigure", status_ok),             \
        E(ExCreateCallback), E(ExRegisterCallback), A("ExUnregisterCallback", nothing),                      \
        A("ExNotifyCallback", nothing), E(PoRegisterPowerSettingCallback),                                   \
        A("PoUnregisterPowerSettingCallback", status_ok), A("KeRegisterBugCheckCallback", ntk_true),          \
        A("KeDeregisterBugCheckCallback", ntk_true), A("KeRegisterBugCheckReasonCallback", ntk_true),         \
        A("KeDeregisterBugCheckReasonCallback", ntk_true), E(IoRegisterPlugPlayNotification),                \
        A("IoUnregisterPlugPlayNotification", status_ok), A("IoUnregisterPlugPlayNotificationEx", status_ok), \
        E(IoGetDeviceInterfaces), E(IoAllocateErrorLogEntry),                           \
        A("IoWriteErrorLogEntry", nothing), A("IoFreeErrorLogEntry", nothing), E(RtlAssert),                 \
        E(IoGetStackLimits), E(RtlRandomEx), A("RtlRandom", RtlRandomEx), E(ExSystemTimeToLocalTime),        \
        A("ExLocalTimeToSystemTime", ExSystemTimeToLocalTime), E(RtlTimeToTimeFields),                       \
        E(RtlTimeFieldsToTime), E(ExUuidCreate), E(RtlGUIDFromString), E(RtlStringFromGUID),                 \
        E(IoIsWdmVersionAvailable)
