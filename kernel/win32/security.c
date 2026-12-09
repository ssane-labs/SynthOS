#include <synth/config.h>
#include <synth/fmt.h>
#include <synth/sha256.h>
#include <synth/string.h>

#include "win32.h"

#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_NO_TOKEN 1008
#define ERROR_NOT_FOUND 1168u

struct sid {
    uint8_t revision, count;
    uint8_t authority[6];
    uint32_t sub[8];
};

static const struct sid user_sid = {1, 5, {0, 0, 0, 0, 0, 5}, {21, 1000, 2000, 3000, 1001}};
static const struct sid admins_sid = {1, 2, {0, 0, 0, 0, 0, 5}, {32, 544}};
static const struct sid system_sid = {1, 1, {0, 0, 0, 0, 0, 5}, {18}};
static const struct sid world_sid = {1, 1, {0, 0, 0, 0, 0, 1}, {0}};

static DWORD sid_size(const struct sid *s)
{
    return 8u + 4u * s->count;
}

static bool sid_equal(const struct sid *a, const struct sid *b)
{
    return a && b && a->count == b->count && !memcmp(a, b, sid_size(a));
}

static void *local_alloc(SIZE_T n)
{
    void *(WINAPI *fn)(UINT, SIZE_T) = (void *(WINAPI *)(UINT, SIZE_T))w32_builtin_lookup("kernel32.dll", "LocalAlloc");
    return fn ? fn(0x40, n) : NULL;
}

static BOOL WINAPI AllocateAndInitializeSid(const uint8_t *authority, DWORD count_arg, DWORD s0, DWORD s1,
                                            DWORD s2, DWORD s3, DWORD s4, DWORD s5, DWORD s6, DWORD s7,
                                            struct sid **out)
{
    uint8_t count = (uint8_t)count_arg;
    if (!authority || !out || count > 8) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    struct sid *s = local_alloc(sizeof(*s));
    if (!s) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    const DWORD sub[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    s->revision = 1;
    s->count = count;
    memcpy(s->authority, authority, 6);
    memcpy(s->sub, sub, sizeof(sub));
    *out = s;
    return TRUE;
}

static void *WINAPI FreeSid(struct sid *s)
{
    void *(WINAPI *fn)(void *) = (void *(WINAPI *)(void *))w32_builtin_lookup("kernel32.dll", "LocalFree");
    if (fn && s)
        fn(s);
    return NULL;
}

static DWORD WINAPI GetLengthSid(const struct sid *s)
{
    return s ? sid_size(s) : 0;
}

static BOOL WINAPI IsValidSid(const struct sid *s)
{
    return s && s->revision == 1 && s->count <= 15;
}

static BOOL WINAPI EqualSid(const struct sid *a, const struct sid *b)
{
    return sid_equal(a, b);
}

static BOOL WINAPI CopySid(DWORD len, struct sid *dst, const struct sid *src)
{
    if (!src || len < sid_size(src)) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(dst, src, sid_size(src));
    return TRUE;
}

static BOOL WINAPI IsWellKnownSid(const struct sid *s, int type)
{
    switch (type) {
    case 1: return sid_equal(s, &world_sid);
    case 22: return sid_equal(s, &system_sid);
    case 26: return sid_equal(s, &admins_sid);
    default: return FALSE;
    }
}

static BOOL WINAPI CheckTokenMembership(HANDLE token, const struct sid *s, BOOL *is_member)
{
    UNUSED(token);
    if (!is_member) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *is_member = sid_equal(s, &admins_sid) || sid_equal(s, &user_sid) || sid_equal(s, &world_sid);
    return TRUE;
}

static BOOL WINAPI ConvertSidToStringSidA(const struct sid *s, char **out)
{
    if (!IsValidSid(s) || !out) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    char *str = local_alloc(16 + 11u * s->count);
    if (!str) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    int n = ksnprintf(str, 16, "S-1-%u", s->authority[5]);
    for (int i = 0; i < s->count; i++)
        n += ksnprintf(str + n, 12, "-%u", s->sub[i]);
    *out = str;
    return TRUE;
}

static BOOL WINAPI LookupAccountSidA(LPCSTR system, const struct sid *s, char *name, DWORD *name_len, char *domain,
                                     DWORD *domain_len, int *use)
{
    UNUSED(system);
    const char *n = sid_equal(s, &admins_sid) ? "Administrators" : sid_equal(s, &system_sid) ? "SYSTEM" : CONFIG_USER;
    const char *d = sid_equal(s, &admins_sid) ? "BUILTIN" : sid_equal(s, &system_sid) ? "NT AUTHORITY" : "SYNTHOS";
    DWORD nl = (DWORD)strlen(n), dl = (DWORD)strlen(d);
    if (!name || !domain || *name_len <= nl || *domain_len <= dl) {
        *name_len = nl + 1;
        *domain_len = dl + 1;
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(name, n, nl + 1);
    memcpy(domain, d, dl + 1);
    *name_len = nl;
    *domain_len = dl;
    if (use)
        *use = sid_equal(s, &user_sid) ? 1 : 4;
    return TRUE;
}

static DWORD WINAPI GetNamedSecurityInfoW(LPCWSTR name, int type, DWORD info, struct sid **owner, struct sid **group,
                                          void **dacl, void **sacl, void **descriptor)
{
    UNUSED(name);
    UNUSED(type);
    UNUSED(info);
    uint8_t *sd = local_alloc(20 + 2 * sizeof(struct sid) + 8);
    if (!sd)
        return ERROR_NOT_ENOUGH_MEMORY;
    struct sid *o = (struct sid *)(sd + 20), *g = o + 1;
    *o = user_sid;
    *g = user_sid;
    sd[0] = 1;
    if (owner)
        *owner = o;
    if (group)
        *group = g;
    if (dacl)
        *dacl = NULL;
    if (sacl)
        *sacl = NULL;
    if (descriptor)
        *descriptor = sd;
    return 0;
}

static BOOL WINAPI InitializeSecurityDescriptor(uint8_t *sd, DWORD revision)
{
    if (!sd)
        return FALSE;
    memset(sd, 0, 20);
    sd[0] = (uint8_t)revision;
    return TRUE;
}

static BOOL WINAPI SetSecurityDescriptorDacl(void *sd, BOOL present, void *dacl, BOOL defaulted)
{
    UNUSED(sd);
    UNUSED(present);
    UNUSED(dacl);
    UNUSED(defaulted);
    return TRUE;
}

static DWORD WINAPI SetEntriesInAclA(ULONG count, void *entries, void *old, void **out)
{
    UNUSED(count);
    UNUSED(entries);
    UNUSED(old);
    uint8_t *acl = local_alloc(8);
    if (!acl)
        return ERROR_NOT_ENOUGH_MEMORY;
    acl[0] = 2;
    acl[2] = 8;
    *out = acl;
    return 0;
}

#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
/* The service control manager opens, and lists no services: none are installed, so none can be opened. */
#define ERROR_SERVICE_DOES_NOT_EXIST 1060

static HANDLE WINAPI OpenSCManagerW(const WCHAR *machine, const WCHAR *db, DWORD access)
{
    UNUSED(db);
    UNUSED(access);
    if (machine && *machine) {
        w32_set_error(1722);
        return NULL;
    }
    HANDLE h = w32_handle_new(WH_SCM);
    if (!h)
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
    return h;
}

static HANDLE WINAPI OpenSCManagerA(LPCSTR machine, LPCSTR db, DWORD access)
{
    UNUSED(db);
    if (machine && *machine) {
        w32_set_error(1722);
        return NULL;
    }
    return OpenSCManagerW(NULL, NULL, access);
}

static bool is_scm(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (o && o->type == WH_SCM)
        return true;
    w32_set_error(ERROR_INVALID_HANDLE);
    return false;
}

static HANDLE WINAPI OpenServiceW(HANDLE scm, const void *name, DWORD access)
{
    UNUSED(access);
    if (is_scm(scm))
        w32_set_error(name ? ERROR_SERVICE_DOES_NOT_EXIST : ERROR_INVALID_PARAMETER);
    return NULL;
}

static BOOL WINAPI CloseServiceHandle(HANDLE h)
{
    return is_scm(h) && w32_handle_close(h);
}

static BOOL WINAPI QueryServiceStatusEx(HANDLE h, int level, void *buf, DWORD size, DWORD *needed)
{
    UNUSED(level);
    UNUSED(buf);
    UNUSED(size);
    UNUSED(needed);
    w32_set_error(ERROR_INVALID_HANDLE);
    UNUSED(h);
    return FALSE;
}

static BOOL WINAPI EnumServicesStatusW(HANDLE scm, DWORD type, DWORD state, void *buf, DWORD size, DWORD *needed,
                                       DWORD *count, DWORD *resume)
{
    UNUSED(type);
    UNUSED(state);
    UNUSED(buf);
    UNUSED(size);
    if (!is_scm(scm))
        return FALSE;
    if (!needed || !count) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *needed = *count = 0;
    if (resume)
        *resume = 0;
    return TRUE;
}

static BOOL WINAPI EnumServicesStatusExW(HANDLE scm, int level, DWORD type, DWORD state, void *buf, DWORD size,
                                         DWORD *needed, DWORD *count, DWORD *resume, const void *group)
{
    UNUSED(level);
    UNUSED(group);
    return EnumServicesStatusW(scm, type, state, buf, size, needed, count, resume);
}

static HANDLE WINAPI CreateServiceW(HANDLE scm, const void *name, const void *display, DWORD access, DWORD type,
                                    DWORD start, DWORD error, const void *path, const void *group, DWORD *tag,
                                    const void *deps, const void *user, const void *password)
{
    UNUSED(name);
    UNUSED(display);
    UNUSED(access);
    UNUSED(type);
    UNUSED(start);
    UNUSED(error);
    UNUSED(path);
    UNUSED(group);
    UNUSED(tag);
    UNUSED(deps);
    UNUSED(user);
    UNUSED(password);
    if (is_scm(scm))
        w32_set_error(ERROR_ACCESS_DENIED);
    return NULL;
}

#endif

#ifdef __x86_64__
/* A service's security: a descriptor with no DACL, which lets everyone in; setting one is accepted and kept
   by no one (installers such as Steam's give their service to users this way) */
static BOOL WINAPI QueryServiceObjectSecurity(HANDLE h, DWORD info, uint8_t *sd, DWORD size, DWORD *needed)
{
    UNUSED(h);
    UNUSED(info);
    if (needed)
        *needed = 20;
    if (!sd || size < 20) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memset(sd, 0, 20);
    sd[0] = 1;    /* revision */
    sd[2] = 0x04; /* DACL present (a null one) */
    sd[3] = 0x80; /* self-relative */
    return TRUE;
}
#endif

/* A token object: value holds the type (1 primary, 2 impersonation) and the impersonation level, max the integrity
   RID, owner whether it was restricted. Nothing is enforced; a program sees what it set up. */
static HANDLE token_new(uint32_t type, uint32_t level, uint32_t rid, uint32_t flags)
{
    HANDLE h = w32_handle_new(WH_TOKEN);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    o->value = type | level << 8;
    o->max = rid;
    o->owner = flags;
    return h;
}

static struct w32_object *token_get(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_TOKEN) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return o;
}

static BOOL WINAPI OpenProcessToken(HANDLE process, DWORD access, HANDLE *out)
{
    UNUSED(process);
    UNUSED(access);
    *out = token_new(1, 0, 0x2000, 0);
    return *out != NULL;
}

static struct w32_thread *token_thread(HANDLE thread)
{
    if (thread == W32_PSEUDO_THREAD)
        return w32->current;
    struct w32_object *o = w32_handle_get(thread);
    return o && o->type == WH_THREAD && (!o->child || !o->child->done) ? o->thread : NULL;
}

static BOOL WINAPI OpenThreadToken(HANDLE thread, DWORD access, BOOL self, HANDLE *out)
{
    UNUSED(access);
    UNUSED(self);
    struct w32_thread *t = token_thread(thread);
    *out = NULL;
    if (!t || !t->token[0]) {
        w32_set_error(t ? ERROR_NO_TOKEN : ERROR_INVALID_HANDLE);
        return FALSE;
    }
    *out = token_new(t->token[0] & 0xff, t->token[0] >> 8, t->token[1], t->token[2]);
    return *out != NULL;
}

/* a thread keeps a copy of the token it impersonates, not the handle */
static void thread_token_set(struct w32_thread *t, const struct w32_object *o)
{
    t->token[0] = o ? o->value : 0;
    t->token[1] = o ? o->max : 0;
    t->token[2] = o ? o->owner : 0;
}

static BOOL WINAPI SetThreadToken(HANDLE *thread, HANDLE token)
{
    struct w32_thread *t = token_thread(thread ? *thread : W32_PSEUDO_THREAD);
    struct w32_object *o = token ? token_get(token) : NULL;
    if (!t || (token && !o)) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    thread_token_set(t, o);
    return TRUE;
}

static BOOL WINAPI ImpersonateLoggedOnUser(HANDLE token)
{
    return SetThreadToken(NULL, token);
}

/* the anonymous logon token: an impersonation token at untrusted integrity */
static BOOL WINAPI ImpersonateAnonymousToken(HANDLE thread)
{
    struct w32_thread *t = token_thread(thread);
    if (!t) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    t->token[0] = 2 | 2u << 8;
    t->token[1] = 0;
    t->token[2] = 1;
    return TRUE;
}

static DWORD WINAPI NtImpersonateAnonymousToken(HANDLE thread)
{
    return ImpersonateAnonymousToken(thread) ? 0 : 0xc0000008u;
}

static BOOL WINAPI RevertToSelf(void)
{
    thread_token_set(w32->current, NULL);
    return TRUE;
}

static BOOL WINAPI DuplicateTokenEx(HANDLE token, DWORD access, void *sa, int level, int type, HANDLE *out)
{
    UNUSED(access);
    UNUSED(sa);
    struct w32_object *o = token_get(token);
    if (!o)
        return FALSE;
    *out = token_new((uint32_t)type, type == 2 ? (uint32_t)level : 0, o->max, o->owner);
    return *out != NULL;
}

static BOOL WINAPI DuplicateToken(HANDLE token, int level, HANDLE *out)
{
    return DuplicateTokenEx(token, 0, NULL, level, 2, out);
}

static BOOL WINAPI CreateRestrictedToken(HANDLE token, DWORD flags, DWORD ndisable, void *disable, DWORD ndelete,
                                         void *privileges, DWORD nrestrict, void *restrict_sids, HANDLE *out)
{
    UNUSED(flags);
    UNUSED(ndisable);
    UNUSED(disable);
    UNUSED(ndelete);
    UNUSED(privileges);
    UNUSED(restrict_sids);
    struct w32_object *o = token_get(token);
    if (!o)
        return FALSE;
    *out = token_new(o->value & 0xff, o->value >> 8, o->max, o->owner | (nrestrict ? 1 : 0));
    return *out != NULL;
}

/* TOKEN_MANDATORY_LABEL {SID_AND_ATTRIBUTES Label}: the integrity is the SID's last sub-authority */
static BOOL WINAPI SetTokenInformation(HANDLE token, int cls, const void *buf, DWORD len)
{
    struct w32_object *o = token_get(token);
    if (!o)
        return FALSE;
    if (cls == 25) {
        const struct sid *label = buf && len >= 8 ? *(const struct sid *const *)buf : NULL;
        if (!label || !IsValidSid(label) || !label->count) {
            w32_set_error(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        o->max = label->sub[label->count - 1];
    }
    return TRUE;
}

static BOOL WINAPI AdjustTokenPrivileges(HANDLE token, BOOL disable_all, void *state, DWORD len, void *previous,
                                         DWORD *ret)
{
    UNUSED(disable_all);
    UNUSED(state);
    UNUSED(len);
    UNUSED(previous);
    if (!token_get(token))
        return FALSE;
    if (ret)
        *ret = 0;
    w32_set_error(0);
    return TRUE;
}

/* What a program may ask about a token: the user, its groups, owner and primary group, what was set on the token
   (type, impersonation level, integrity) and fixed answers for the rest (elevated, no privileges, session 1). */
static BOOL WINAPI GetTokenInformation(HANDLE token, int cls, uint8_t *buf, DWORD len, DWORD *ret)
{
    struct sid label = {1, 1, {0, 0, 0, 0, 0, 16}, {0x2000}};
    struct w32_object *o = token_get(token);
    if (!o)
        return FALSE;
    label.sub[0] = o->max;
    const struct sid *sid = NULL;
    DWORD head, need;
    switch (cls) {
    case 1: sid = &user_sid, head = 8; break;
    case 2: sid = &admins_sid, head = 12; break;
    case 4:
    case 5: sid = &user_sid, head = 4; break;
    case 25: sid = &label, head = 8; break;
    case 10: head = 56; break;
    case 3: /* TOKEN_PRIVILEGES: the count and room for one entry */
    case 7:
    case 17: head = 16; break;
    case 6:
    case 8:
    case 9:
    case 11:
    case 12:
    case 15:
    case 18:
    case 20:
    case 23:
    case 24:
    case 26:
    case 27:
    case 29:
    case 30:
    case 31: head = 4; break;
    case 28:
    case 19: w32_set_error(ERROR_NOT_FOUND); return FALSE;
    default: w32_set_error(ERROR_INVALID_PARAMETER); return FALSE;
    }
    need = head + (sid ? sid_size(sid) : 0);
    if (ret)
        *ret = need;
    if (!buf || len < need) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memset(buf, 0, need);
    uint32_t *w = (uint32_t *)buf;
    uint32_t type = o->value & 0xff, level = o->value >> 8;
    if (sid) {
        memcpy(buf + head, sid, sid_size(sid));
        /* TOKEN_GROUPS starts with the count, the others with the SID pointer */
        w[cls == 2] = (uint32_t)(uintptr_t)(buf + head);
        if (cls == 2)
            w[0] = 1, w[2] = 7;
        else if (cls == 25)
            w[1] = 0x20;
    } else if (cls == 8) {
        w[0] = type;
    } else if (cls == 9) {
        w[0] = level;
    } else if (cls == 10) {
        w[0] = (uint32_t)(uintptr_t)o;
        w[2] = 0x3e7 + 0x1000;
        w[6] = type;
        w[7] = level;
    } else if (cls == 7) {
        memcpy(buf, "User32  ", 8);
    } else if (cls == 12 || cls == 18 || cls == 20 || cls == 27) {
        w[0] = 1;
    }
    return TRUE;
}

static WCHAR *local_wide(const char *s)
{
    size_t n = strlen(s);
    WCHAR *w = local_alloc((n + 1) * sizeof(WCHAR));
    if (w)
        for (size_t i = 0; i <= n; i++)
            w[i] = (uint8_t)s[i];
    return w;
}

static int sid_format(const struct sid *s, char *out, size_t size)
{
    int n = ksnprintf(out, size, "S-1-%u", s->authority[5]);
    for (int i = 0; i < s->count && (size_t)n < size; i++)
        n += ksnprintf(out + n, size - (size_t)n, "-%u", s->sub[i]);
    return n;
}

static BOOL WINAPI ConvertSidToStringSidW(const struct sid *s, WCHAR **out)
{
    char buf[128];
    if (!IsValidSid(s) || !out) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    sid_format(s, buf, sizeof(buf));
    *out = local_wide(buf);
    return *out != NULL;
}

static const struct sid *sid_alias(const char *s)
{
    static const struct {
        char name[3];
        const struct sid *sid;
    } aliases[] = {{"BA", &admins_sid}, {"SY", &system_sid}, {"WD", &world_sid}, {"OW", &user_sid}, {"CO", &user_sid}};
    for (size_t i = 0; i < ARRAY_SIZE(aliases); i++)
        if (!strcmp(s, aliases[i].name))
            return aliases[i].sid;
    return NULL;
}

static bool sid_parse(const char *s, struct sid *out)
{
    const struct sid *alias = sid_alias(s);
    if (alias) {
        *out = *alias;
        return true;
    }
    if ((s[0] != 'S' && s[0] != 's') || s[1] != '-')
        return false;
    s += 2;
    uint32_t parts[10];
    int n = 0;
    while (*s && n < 10) {
        if (*s < '0' || *s > '9')
            return false;
        uint32_t v = 0;
        while (*s >= '0' && *s <= '9')
            v = v * 10 + (uint32_t)(*s++ - '0');
        parts[n++] = v;
        if (*s == '-')
            s++;
        else if (*s)
            return false;
    }
    if (n < 2 || parts[0] != 1 || n - 2 > 8)
        return false;
    memset(out, 0, sizeof(*out));
    out->revision = 1;
    out->count = (uint8_t)(n - 2);
    out->authority[5] = (uint8_t)parts[1];
    for (int i = 2; i < n; i++)
        out->sub[i - 2] = parts[i];
    return true;
}

static BOOL WINAPI ConvertStringSidToSidW(const WCHAR *text, struct sid **out)
{
    char buf[128];
    size_t i = 0;
    for (; text && text[i] && i < sizeof(buf) - 1; i++)
        buf[i] = (char)text[i];
    buf[i] = 0;
    struct sid s;
    if (!text || !out || !sid_parse(buf, &s)) {
        w32_set_error(1337);
        return FALSE;
    }
    *out = local_alloc(sizeof(s));
    if (!*out)
        return FALSE;
    memcpy(*out, &s, sizeof(s));
    return TRUE;
}

static BOOL WINAPI ConvertStringSidToSidA(const char *text, struct sid **out)
{
    struct sid s;
    if (!text || !out || !sid_parse(text, &s)) {
        w32_set_error(1337);
        return FALSE;
    }
    *out = local_alloc(sizeof(s));
    if (!*out)
        return FALSE;
    memcpy(*out, &s, sizeof(s));
    return TRUE;
}

static DWORD *WINAPI GetSidSubAuthority(struct sid *s, DWORD n)
{
    return &s->sub[n & 7];
}

static uint8_t *WINAPI GetSidSubAuthorityCount(struct sid *s)
{
    return &s->count;
}

static uint8_t *WINAPI GetSidIdentifierAuthority(struct sid *s)
{
    return s->authority;
}

static DWORD WINAPI GetSidLengthRequired(DWORD count_arg)
{
    uint8_t count = (uint8_t)count_arg;
    return 8u + 4u * count;
}

static BOOL WINAPI InitializeSid(struct sid *s, const uint8_t *authority, DWORD count_arg)
{
    uint8_t count = (uint8_t)count_arg;
    if (!s || !authority || count > 15)
        return FALSE;
    s->revision = 1;
    s->count = count;
    memcpy(s->authority, authority, 6);
    memset(s->sub, 0, 4u * MIN(count, (uint8_t)8));
    return TRUE;
}

static BOOL WINAPI CreateWellKnownSid(int type, const struct sid *domain, struct sid *out, DWORD *size)
{
    UNUSED(domain);
    static const struct {
        int type;
        struct sid sid;
    } known[] = {
        {1, {1, 1, {0, 0, 0, 0, 0, 1}, {0}}},         {3, {1, 1, {0, 0, 0, 0, 0, 3}, {0}}},
        {11, {1, 1, {0, 0, 0, 0, 0, 5}, {4}}},        {17, {1, 1, {0, 0, 0, 0, 0, 5}, {11}}},
        {22, {1, 1, {0, 0, 0, 0, 0, 5}, {18}}},       {23, {1, 1, {0, 0, 0, 0, 0, 5}, {19}}},
        {24, {1, 1, {0, 0, 0, 0, 0, 5}, {20}}},       {26, {1, 2, {0, 0, 0, 0, 0, 5}, {32, 544}}},
        {27, {1, 2, {0, 0, 0, 0, 0, 5}, {32, 545}}},  {84, {1, 2, {0, 0, 0, 0, 0, 15}, {2, 1}}},
        {66, {1, 1, {0, 0, 0, 0, 0, 16}, {4096}}},    {67, {1, 1, {0, 0, 0, 0, 0, 16}, {8192}}},
        {68, {1, 1, {0, 0, 0, 0, 0, 16}, {12288}}},   {65, {1, 1, {0, 0, 0, 0, 0, 16}, {0}}},
    };
    for (size_t i = 0; i < ARRAY_SIZE(known); i++) {
        if (known[i].type != type)
            continue;
        DWORD need = sid_size(&known[i].sid);
        if (!size || !out || *size < need) {
            if (size)
                *size = need;
            w32_set_error(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        memcpy(out, &known[i].sid, need);
        *size = need;
        return TRUE;
    }
    w32_set_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static BOOL WINAPI LookupAccountSidW(const WCHAR *system, const struct sid *s, WCHAR *name, DWORD *name_len,
                                     WCHAR *domain, DWORD *domain_len, int *use)
{
    UNUSED(system);
    char n[64], d[64];
    DWORD nl = sizeof(n), dl = sizeof(d);
    if (!LookupAccountSidA(NULL, s, n, &nl, d, &dl, use))
        return FALSE;
    if (!name || !domain || *name_len <= nl || *domain_len <= dl) {
        *name_len = nl + 1;
        *domain_len = dl + 1;
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    for (DWORD i = 0; i <= nl; i++)
        name[i] = (uint8_t)n[i];
    for (DWORD i = 0; i <= dl; i++)
        domain[i] = (uint8_t)d[i];
    *name_len = nl;
    *domain_len = dl;
    return TRUE;
}

static LONG WINAPI RegUnLoadKeyW(HANDLE key, const WCHAR *sub)
{
    UNUSED(key);
    UNUSED(sub);
    return ERROR_ACCESS_DENIED;
}

static BOOL WINAPI LookupAccountNameW(const WCHAR *system, const WCHAR *name, struct sid *sid, DWORD *sid_len,
                                      WCHAR *domain, DWORD *domain_len, int *use)
{
    UNUSED(system);
    UNUSED(name);
    static const char dom[] = "SYNTHOS";
    DWORD need = sid_size(&user_sid);
    if (!sid || !sid_len || *sid_len < need || !domain || !domain_len || *domain_len < sizeof(dom)) {
        if (sid_len)
            *sid_len = need;
        if (domain_len)
            *domain_len = sizeof(dom);
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(sid, &user_sid, need);
    for (size_t i = 0; i < sizeof(dom); i++)
        domain[i] = (uint8_t)dom[i];
    *domain_len = sizeof(dom) - 1;
    if (use)
        *use = 1;
    return TRUE;
}

struct acl {
    uint8_t revision, pad;
    uint16_t size, count, pad2;
};

static BOOL WINAPI InitializeAcl(struct acl *acl, DWORD len, DWORD revision)
{
    if (!acl || len < sizeof(*acl)) {
        w32_set_error(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    *acl = (struct acl){(uint8_t)revision, 0, (uint16_t)len, 0, 0};
    return TRUE;
}

static BOOL WINAPI GetAclInformation(struct acl *acl, void *info, DWORD len, int cls)
{
    DWORD *out = info;
    if (!acl || !info || (cls == 1 && len < 4) || (cls == 2 && len < 12) || (cls != 1 && cls != 2)) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (cls == 1) {
        out[0] = acl->revision;
    } else {
        out[0] = acl->count;
        out[1] = sizeof(*acl);
        out[2] = acl->size > sizeof(*acl) ? acl->size - (DWORD)sizeof(*acl) : 0;
    }
    return TRUE;
}

static BOOL WINAPI GetAce(struct acl *acl, DWORD index, void **ace)
{
    UNUSED(acl);
    UNUSED(index);
    *ace = NULL;
    w32_set_error(ERROR_INVALID_PARAMETER);
    return FALSE;
}

static BOOL WINAPI GetSecurityDescriptorControl(void *sd, uint16_t *control, DWORD *revision)
{
    UNUSED(sd);
    *control = 0;
    *revision = 1;
    return TRUE;
}

static BOOL WINAPI GetSecurityDescriptorAcl(void *sd, BOOL *present, void **acl, BOOL *defaulted)
{
    UNUSED(sd);
    *present = FALSE;
    *acl = NULL;
    if (defaulted)
        *defaulted = FALSE;
    return TRUE;
}

static BOOL WINAPI GetSecurityDescriptorSid(void *sd, const struct sid **sid, BOOL *defaulted)
{
    UNUSED(sd);
    *sid = &user_sid;
    if (defaulted)
        *defaulted = FALSE;
    return TRUE;
}

static DWORD WINAPI GetSecurityInfo(HANDLE h, int type, DWORD info, struct sid **owner, struct sid **group, void **dacl,
                                    void **sacl, void **descriptor)
{
    UNUSED(h);
    return GetNamedSecurityInfoW(NULL, type, info, owner, group, dacl, sacl, descriptor);
}

static DWORD WINAPI BuildSecurityDescriptorW(void *owner, void *group, ULONG naccess, void *access, ULONG naudit,
                                             void *audit, void *old, ULONG *size, void **out)
{
    UNUSED(owner);
    UNUSED(group);
    UNUSED(naccess);
    UNUSED(access);
    UNUSED(naudit);
    UNUSED(audit);
    UNUSED(old);
    uint8_t *sd = local_alloc(20);
    if (!sd)
        return ERROR_NOT_ENOUGH_MEMORY;
    sd[0] = 1;
    sd[3] = 0x80;
    *size = 20;
    *out = sd;
    return 0;
}

static BOOL WINAPI ConvertSecurityDescriptorToStringSecurityDescriptorW(void *sd, DWORD revision, DWORD info,
                                                                         WCHAR **out, ULONG *len)
{
    UNUSED(sd);
    UNUSED(revision);
    char buf[160] = "";
    int n = 0;
    if (info & 1) {
        n += ksnprintf(buf + n, sizeof(buf) - (size_t)n, "O:");
        n += sid_format(&user_sid, buf + n, sizeof(buf) - (size_t)n);
    }
    if (info & 4)
        ksnprintf(buf + n, sizeof(buf) - (size_t)n, "D:");
    *out = local_wide(buf);
    if (len)
        *len = (ULONG)strlen(buf) + 1;
    return *out != NULL;
}

struct trustee {
    void *multiple;
    int op, form, type;
    void *name;
};

struct explicit_access {
    DWORD permissions;
    int mode;
    DWORD inheritance;
    struct trustee trustee;
};

static void WINAPI BuildTrusteeWithSidW(struct trustee *t, void *sid)
{
    *t = (struct trustee){NULL, 0, 0, 0, sid};
}

static void WINAPI BuildExplicitAccessWithNameW(struct explicit_access *e, WCHAR *name, DWORD permissions, int mode,
                                                DWORD inheritance)
{
    *e = (struct explicit_access){permissions, mode, inheritance, {NULL, 0, 1, 0, name}};
}

static BOOL WINAPI AccessCheck(void *sd, HANDLE token, DWORD desired, void *mapping, void *privileges, DWORD *plen,
                               DWORD *granted, BOOL *status)
{
    UNUSED(sd);
    UNUSED(token);
    UNUSED(mapping);
    UNUSED(privileges);
    UNUSED(plen);
    *granted = desired;
    *status = TRUE;
    return TRUE;
}

static void WINAPI MapGenericMask(DWORD *mask, const DWORD *mapping)
{
    static const DWORD generic[4] = {0x80000000u, 0x40000000u, 0x20000000u, 0x10000000u};
    for (int i = 0; i < 4; i++)
        if (*mask & generic[i])
            *mask |= mapping[i];
    *mask &= 0x0fffffffu;
}

static BOOL WINAPI AllocateLocallyUniqueId(uint32_t *luid)
{
    static uint32_t next = 0x10000;
    luid[0] = __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
    luid[1] = 0;
    return TRUE;
}

static DWORD WINAPI LsaNtStatusToWinError(DWORD status)
{
    switch (status) {
    case 0: return 0;
    case 0xc0000022u: return ERROR_ACCESS_DENIED;
    case 0xc0000034u: return 2;
    case 0xc0000017u: return ERROR_NOT_ENOUGH_MEMORY;
    default: return 317;
    }
}

static DWORD WINAPI lsa_denied4(DWORD a, DWORD b, DWORD c, DWORD d)
{
    UNUSED(a);
    UNUSED(b);
    UNUSED(c);
    UNUSED(d);
    return 0xc0000022u;
}

static DWORD WINAPI LsaQueryInformationPolicy(HANDLE policy, DWORD cls, void **out)
{
    UNUSED(policy);
    UNUSED(cls);
    *out = NULL;
    return 0xc0000022u;
}

static DWORD WINAPI LsaFreeMemory(void *p)
{
    w32_free(p);
    return 0;
}

/* software restriction policies: there are none, so no level is defined */
static BOOL WINAPI SaferCreateLevel(DWORD scope, DWORD level, DWORD flags, HANDLE *out, void *reserved)
{
    UNUSED(scope);
    UNUSED(level);
    UNUSED(flags);
    UNUSED(reserved);
    *out = NULL;
    w32_set_error(ERROR_NOT_SUPPORTED);
    return FALSE;
}

static BOOL WINAPI SaferIdentifyLevel(DWORD count, void *paths, HANDLE *out, void *reserved)
{
    UNUSED(count);
    UNUSED(paths);
    UNUSED(reserved);
    *out = NULL;
    w32_set_error(ERROR_NOT_SUPPORTED);
    return FALSE;
}

static DWORD WINAPI EventRegister(const void *guid, void *callback, void *context, uint64_t *handle)
{
    UNUSED(guid);
    UNUSED(callback);
    UNUSED(context);
    *handle = 1;
    return 0;
}

static DWORD WINAPI RegisterTraceGuidsW(void *request, void *context, const void *guid, ULONG count, void *regs,
                                        const WCHAR *mof, const WCHAR *resource, uint64_t *handle)
{
    UNUSED(request);
    UNUSED(context);
    UNUSED(guid);
    UNUSED(count);
    UNUSED(regs);
    UNUSED(mof);
    UNUSED(resource);
    *handle = 1;
    return 0;
}

/* event tracing sessions: none can be started, so there is none to stop, query or read */
#define ERROR_WMI_INSTANCE_NOT_FOUND 4201

static ULONG WINAPI StartTraceW(uint64_t *handle, const void *name, void *props)
{
    UNUSED(name);
    UNUSED(props);
    if (handle)
        *handle = 0;
    return ERROR_ACCESS_DENIED;
}

static ULONG WINAPI StopTraceW(uint64_t handle, const void *name, void *props)
{
    UNUSED(handle);
    UNUSED(name);
    UNUSED(props);
    return ERROR_WMI_INSTANCE_NOT_FOUND;
}

static ULONG WINAPI ControlTraceW(uint64_t handle, const void *name, void *props, ULONG code)
{
    UNUSED(code);
    return StopTraceW(handle, name, props);
}

static ULONG WINAPI QueryAllTracesW(void **props, ULONG count, ULONG *sessions)
{
    UNUSED(props);
    UNUSED(count);
    if (sessions)
        *sessions = 0;
    return 0;
}

static ULONG WINAPI EnableTraceEx2(uint64_t handle, const void *guid, ULONG control, DWORD level_arg,
                                   uint64_t any, uint64_t all, ULONG timeout, void *params)
{
    uint8_t level = (uint8_t)level_arg;
    UNUSED(handle);
    UNUSED(guid);
    UNUSED(control);
    UNUSED(level);
    UNUSED(any);
    UNUSED(all);
    UNUSED(timeout);
    UNUSED(params);
    return ERROR_INVALID_HANDLE;
}

static uint64_t WINAPI OpenTraceW(void *logfile)
{
    UNUSED(logfile);
    w32_set_error(ERROR_ACCESS_DENIED);
    return ~0ull;
}

static ULONG WINAPI ProcessTrace(uint64_t *handles, ULONG count, void *start, void *end)
{
    UNUSED(handles);
    UNUSED(count);
    UNUSED(start);
    UNUSED(end);
    return ERROR_INVALID_HANDLE;
}

static ULONG WINAPI CloseTrace(uint64_t handle)
{
    UNUSED(handle);
    return ERROR_INVALID_HANDLE;
}

static uint64_t WINAPI GetTraceLoggerHandle(void *buffer)
{
    UNUSED(buffer);
    w32_set_error(ERROR_INVALID_HANDLE);
    return ~0ull;
}

/* UTF-16 text has a byte-order mark or mostly zero high bytes */
static BOOL WINAPI IsTextUnicode(const void *buf, int len, int *result)
{
    const uint8_t *b = buf;
    int zeros = 0, pairs = len / 2;
    for (int i = 0; i < pairs; i++)
        zeros += b[i * 2 + 1] == 0;
    BOOL yes = len >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (pairs && zeros * 4 >= pairs * 3));
    if (result)
        *result = yes ? 1 : 0;
    return yes;
}

static const struct w32_export security_exports[] = {
    W32_FN(ConvertSidToStringSidW),
    W32_FN(ConvertStringSidToSidW),
    W32_FN(ConvertStringSidToSidA),
    W32_FN(GetSidSubAuthority),
    W32_FN(GetSidSubAuthorityCount),
    W32_FN(LookupAccountNameW),
    W32_FN(InitializeAcl),
    W32_AS("IsValidAcl", w32_one1),
    W32_AS("IsValidSecurityDescriptor", w32_one1),
    W32_FN(GetAce),
    W32_FN(GetAclInformation),
    W32_AS("AddAce", w32_one5),
    W32_FN(GetSidIdentifierAuthority),
    W32_FN(GetSidLengthRequired),
    W32_FN(InitializeSid),
    W32_FN(CreateWellKnownSid),
    W32_FN(LookupAccountSidW),
    W32_FN(RegUnLoadKeyW),
    W32_AS("RegUnLoadKeyA", RegUnLoadKeyW),
    W32_AS("GetKernelObjectSecurity", w32_fail5),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("ChangeServiceConfigA", w32_fail11),
#endif
    W32_AS("CreateProcessWithLogonW", w32_fail11),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(CreateServiceW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("CreateServiceA", CreateServiceW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("DeleteService", w32_fail1),
#endif
#ifdef __x86_64__
    W32_FN(QueryServiceObjectSecurity),
    W32_AS("SetServiceObjectSecurity", w32_one3),
#else
    W32_AS("QueryServiceObjectSecurity", w32_fail5),
    W32_AS("SetServiceObjectSecurity", w32_fail3),
#endif
    W32_FN(IsTextUnicode),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("ChangeServiceConfig2W", w32_fail3),
#endif
    W32_FN(ImpersonateLoggedOnUser),
    W32_AS("MakeAbsoluteSD", w32_fail11),
    W32_AS("SetSecurityDescriptorOwner", w32_one3),
    W32_AS("SetSecurityDescriptorGroup", w32_one3),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("StartServiceCtrlDispatcherW", w32_fail1),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("RegisterServiceCtrlHandlerW", w32_fail2),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("SetServiceStatus", w32_fail2),
#endif
    W32_AS("AddMandatoryAce", w32_one5),
    W32_AS("AddConditionalAce", w32_one8),
    W32_AS("AddAccessAllowedAce", w32_one4),
    W32_AS("AddAccessAllowedAceEx", w32_one5),
    W32_FN(GetSecurityDescriptorControl),
    W32_AS("GetSecurityDescriptorDacl", GetSecurityDescriptorAcl),
    W32_AS("GetSecurityDescriptorSacl", GetSecurityDescriptorAcl),
    W32_AS("GetSecurityDescriptorOwner", GetSecurityDescriptorSid),
    W32_AS("GetSecurityDescriptorGroup", GetSecurityDescriptorSid),
    W32_FN(GetSecurityInfo),
    W32_AS("SetSecurityInfo", w32_zero7),
    W32_AS("SetNamedSecurityInfoW", w32_zero7),
    W32_AS("SetFileSecurityW", w32_one3),
    W32_AS("SetEntriesInAclW", SetEntriesInAclA),
    W32_FN(BuildSecurityDescriptorW),
    W32_FN(ConvertSecurityDescriptorToStringSecurityDescriptorW),
    W32_FN(BuildTrusteeWithSidW),
    W32_FN(BuildExplicitAccessWithNameW),
    W32_FN(AccessCheck),
    W32_FN(MapGenericMask),
    W32_FN(AllocateLocallyUniqueId),
    W32_FN(LsaNtStatusToWinError),
    W32_AS("LsaOpenPolicy", lsa_denied4),
    W32_AS("LsaAddAccountRights", lsa_denied4),
    W32_AS("LsaClose", w32_zero1),
    W32_FN(LsaQueryInformationPolicy),
    W32_FN(LsaFreeMemory),
    W32_FN(SaferCreateLevel),
    W32_FN(SaferIdentifyLevel),
    W32_AS("SaferCloseLevel", w32_one1),
    W32_AS("SaferComputeTokenFromLevel", w32_zero5),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("ChangeServiceConfigW", w32_fail11),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("QueryServiceConfigW", w32_fail4),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("QueryServiceStatus", w32_fail2),
#endif
    W32_AS("CryptGetProvParam", w32_fail5),
    W32_AS("CryptSetHashParam", w32_fail4),
    W32_AS("CryptSignHashW", w32_fail6),
    W32_AS("RegDisablePredefinedCache", w32_zero0),
    W32_FN(EventRegister),
    W32_AS("EventUnregister", w32_zero2),
    W32_AS("EventSetInformation", w32_zero5),
    W32_AS("EventWrite", w32_zero5),
    W32_AS("EventWriteTransfer", w32_zero7),
    W32_AS("EventEnabled", w32_zero3),
    W32_AS("EventProviderEnabled", w32_zero5),
    W32_FN(RegisterTraceGuidsW),
    W32_FN(StartTraceW),
    W32_AS("StartTraceA", StartTraceW),
    W32_FN(StopTraceW),
    W32_AS("StopTraceA", StopTraceW),
    W32_FN(ControlTraceW),
    W32_AS("ControlTraceA", ControlTraceW),
    W32_AS("FlushTraceW", StopTraceW),
    W32_AS("FlushTraceA", StopTraceW),
    W32_FN(QueryAllTracesW),
    W32_AS("QueryAllTracesA", QueryAllTracesW),
    W32_FN(EnableTraceEx2),
    W32_FN(OpenTraceW),
    W32_AS("OpenTraceA", OpenTraceW),
    W32_FN(ProcessTrace),
    W32_FN(CloseTrace),
    W32_AS("UnregisterTraceGuids", w32_zero2),
    W32_AS("TraceEvent", w32_zero3),
    W32_AS("GetTraceEnableFlags", w32_zero2),
    W32_AS("GetTraceEnableLevel", w32_zero2),
    W32_FN(GetTraceLoggerHandle),
    W32_AS("LogonUserW", w32_fail6),
    W32_AS("CreateProcessWithTokenW", w32_fail9),
    W32_FN(CreateRestrictedToken),
    W32_FN(DuplicateTokenEx),
    W32_FN(DuplicateToken),
    W32_FN(SetTokenInformation),
    W32_FN(SetThreadToken),
    W32_FN(AdjustTokenPrivileges),
    W32_FN(ImpersonateAnonymousToken),
    W32_AS("ImpersonateNamedPipeClient", w32_fail1),
    W32_FN(RevertToSelf),
    W32_FN(AllocateAndInitializeSid),
    W32_FN(FreeSid),
    W32_FN(GetLengthSid),
    W32_FN(IsValidSid),
    W32_FN(EqualSid),
    W32_FN(CopySid),
    W32_FN(IsWellKnownSid),
    W32_FN(CheckTokenMembership),
    W32_FN(ConvertSidToStringSidA),
    W32_FN(LookupAccountSidA),
    W32_FN(GetNamedSecurityInfoW),
    W32_FN(InitializeSecurityDescriptor),
    W32_FN(SetSecurityDescriptorDacl),
    W32_FN(SetEntriesInAclA),
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(OpenSCManagerA),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(OpenSCManagerW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("OpenServiceA", OpenServiceW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(OpenServiceW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(EnumServicesStatusW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("EnumServicesStatusA", EnumServicesStatusW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(EnumServicesStatusExW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_AS("EnumServicesStatusExA", EnumServicesStatusExW),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(CloseServiceHandle),
#endif
#if !defined(SYNTH_X32) && !defined(SYNTH_W32SIG) /* services.c */
    W32_FN(QueryServiceStatusEx),
#endif
    W32_FN(OpenProcessToken),
    W32_FN(OpenThreadToken),
    W32_FN(GetTokenInformation),
};

W32_EXPORTS(security_module, "advapi32.dll", security_exports);

/* AppContainers (Chromium's network service runs in one): the SIDs Windows derives from names. The name, lowercased,
   is hashed with SHA-256: an AppContainer is S-1-15-2 and the first seven words of the hash, a capability
   S-1-15-3-1024 and all eight, its group S-1-5-32 and all eight. */
static struct sid *derived_sid(const WCHAR *name, uint8_t authority, const DWORD *head, uint8_t nhead, uint8_t words)
{
    size_t n = name ? w32_wcslen(name) : 0;
    WCHAR *lower = w32_alloc((n + 1) * sizeof(WCHAR));
    if (!lower)
        return NULL;
    for (size_t i = 0; i < n; i++)
        lower[i] = w32_towlower(name[i]);
    uint8_t hash[32];
    sha256(lower, n * sizeof(WCHAR), hash);
    w32_free(lower);
    uint8_t count = (uint8_t)(nhead + words);
    struct sid *s = local_alloc(8u + 4u * count);
    if (!s)
        return NULL;
    s->revision = 1;
    s->count = count;
    memset(s->authority, 0, 6);
    s->authority[5] = authority;
    uint32_t *sub = (uint32_t *)((uint8_t *)s + 8);
    for (uint8_t i = 0; i < nhead; i++)
        sub[i] = head[i];
    memcpy(sub + nhead, hash, 4u * words);
    return s;
}

static DWORD WINAPI DeriveAppContainerSidFromAppContainerName(const WCHAR *name, struct sid **sid)
{
    static const DWORD head[] = {2};
    if (!name || !sid)
        return 0x80070057u;
    *sid = derived_sid(name, 15, head, 1, 7);
    return *sid ? 0 : 0x8007000eu;
}

static DWORD WINAPI CreateAppContainerProfile(const WCHAR *name, const WCHAR *display, const WCHAR *description,
                                              const void *capabilities, DWORD count, struct sid **sid)
{
    UNUSED(display);
    UNUSED(description);
    UNUSED(capabilities);
    UNUSED(count);
    return DeriveAppContainerSidFromAppContainerName(name, sid);
}

static DWORD WINAPI DeleteAppContainerProfile(const WCHAR *name)
{
    UNUSED(name);
    return 0;
}

static BOOL WINAPI DeriveCapabilitySidsFromName(const WCHAR *name, struct sid ***groups, DWORD *group_count,
                                                struct sid ***sids, DWORD *sid_count)
{
    static const DWORD group_head[] = {32}, cap_head[] = {3, 1024};
    struct sid **g = local_alloc(sizeof(*g)), **c = local_alloc(sizeof(*c));
    if (g)
        g[0] = derived_sid(name, 5, group_head, 1, 8);
    if (c)
        c[0] = derived_sid(name, 15, cap_head, 2, 8);
    if (!g || !c || !g[0] || !c[0]) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    *groups = g;
    *group_count = 1;
    *sids = c;
    *sid_count = 1;
    return TRUE;
}

/* the monikers registered for AppContainer SIDs, for AppContainerLookupMoniker */
#define MONIKERS 16
static W32_STATE struct {
    uint8_t sid[8 + 4 * 15];
    WCHAR name[64];
} monikers[MONIKERS];

static BOOL WINAPI AppContainerRegisterSid(const struct sid *sid, const WCHAR *moniker, const WCHAR *display)
{
    UNUSED(display);
    if (!sid || !moniker || sid->count > 15) {
        w32_set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    int slot = -1;
    for (int i = 0; i < MONIKERS && slot < 0; i++)
        if (!monikers[i].name[0] || !memcmp(monikers[i].sid, sid, sid_size(sid)))
            slot = i;
    if (slot < 0)
        slot = 0;
    memcpy(monikers[slot].sid, sid, sid_size(sid));
    size_t n = MIN(w32_wcslen(moniker), ARRAY_SIZE(monikers[slot].name) - 1);
    memcpy(monikers[slot].name, moniker, n * sizeof(WCHAR));
    monikers[slot].name[n] = 0;
    return TRUE;
}

static BOOL WINAPI AppContainerUnregisterSid(const struct sid *sid)
{
    for (int i = 0; sid && i < MONIKERS; i++)
        if (monikers[i].name[0] && !memcmp(monikers[i].sid, sid, sid_size(sid)))
            monikers[i].name[0] = 0;
    return TRUE;
}

static BOOL WINAPI AppContainerLookupMoniker(const struct sid *sid, WCHAR **moniker)
{
    for (int i = 0; sid && moniker && i < MONIKERS; i++)
        if (monikers[i].name[0] && !memcmp(monikers[i].sid, sid, sid_size(sid))) {
            size_t n = w32_wcslen(monikers[i].name) + 1;
            if (!(*moniker = local_alloc(n * sizeof(WCHAR)))) {
                w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
                return FALSE;
            }
            memcpy(*moniker, monikers[i].name, n * sizeof(WCHAR));
            return TRUE;
        }
    w32_set_error(ERROR_NOT_FOUND);
    return FALSE;
}

static BOOL WINAPI AppContainerFreeMemory(void *p)
{
    FreeSid(p);
    return TRUE;
}

/* the token an AppContainer process starts with: a low-integrity copy (owner bit 2 marks the AppContainer) */
static BOOL WINAPI CreateAppContainerToken(HANDLE token, const void *capabilities, HANDLE *out)
{
    UNUSED(capabilities);
    struct w32_object *o = token ? token_get(token) : NULL;
    if (token && !o)
        return FALSE;
    *out = token_new(1, 0, 0x1000, (o ? o->owner : 0) | 2);
    return *out != NULL;
}

static DWORD WINAPI NtCreateLowBoxToken(HANDLE *out, HANDLE token, DWORD access, void *attributes,
                                        const void *package, DWORD ncaps, void *caps, DWORD nhandles, void *handles)
{
    UNUSED(access);
    UNUSED(attributes);
    UNUSED(package);
    UNUSED(ncaps);
    UNUSED(caps);
    UNUSED(nhandles);
    UNUSED(handles);
    return CreateAppContainerToken(token, NULL, out) ? 0 : 0xc0000008u;
}

static const struct w32_export appcontainer_ntdll[] = {
    W32_FN(NtCreateLowBoxToken),
    W32_FN(NtImpersonateAnonymousToken),
    W32_AS("ZwImpersonateAnonymousToken", NtImpersonateAnonymousToken),
};

W32_EXPORTS(appcontainer_ntdll_module, "ntdll.dll", appcontainer_ntdll);

static const struct w32_export appcontainer_kernelbase[] = {
    W32_FN(CreateAppContainerToken),
    W32_FN(DeriveCapabilitySidsFromName),
    W32_FN(AppContainerRegisterSid),
    W32_FN(AppContainerUnregisterSid),
    W32_FN(AppContainerLookupMoniker),
    W32_FN(AppContainerFreeMemory),
};

static const struct w32_export appcontainer_userenv[] = {
    W32_FN(DeriveAppContainerSidFromAppContainerName),
    W32_FN(CreateAppContainerProfile),
    W32_FN(DeleteAppContainerProfile),
};

W32_EXPORTS(appcontainer_module, "advapi32.dll", appcontainer_kernelbase);
W32_EXPORTS(appcontainer_userenv_module, "userenv.dll", appcontainer_userenv);
