/* The service control manager. A service's configuration is its key under
   HKLM\SYSTEM\CurrentControlSet\Services (Type, Start, ErrorControl, ImagePath, DisplayName, Description), as
   on Windows, so installers that write it directly are seen too. StartService runs ImagePath as a process;
   when that process calls StartServiceCtrlDispatcher, each ServiceMain runs on a thread of its own and the
   dispatcher passes on controls (ControlService from any process) to the handler the service registered. The
   running state of every service is shared by all processes. Kernel drivers are recorded but never started.
 */

#include <synth/arch_win32.h>
#include <synth/fmt.h>
#include <synth/log.h>
#include <synth/ntk.h>
#include <synth/string.h>

#include "win64.h"

#if defined(SYNTH_X32) || defined(SYNTH_W32SIG) /* the 32-bit kernel keeps the stubs in security.c */

#define SERVICES_KEY "HKLM\\SYSTEM\\CurrentControlSet\\Services\\"
#define MAX_SERVICES 32
#define CP_UTF8 65001

enum {
    STOPPED = 1,
    START_PENDING = 2,
    STOP_PENDING = 3,
    RUNNING = 4,
    ERR_INVALID_PARAMETER = 87,
    ERR_INSUFFICIENT_BUFFER = 122,
    ERR_MORE_DATA = 234,
    ERR_DEPENDENT_SERVICES_RUNNING = 1051,
    ERR_INVALID_SERVICE_CONTROL = 1052,
    ERR_SERVICE_REQUEST_TIMEOUT = 1053,
    ERR_SERVICE_ALREADY_RUNNING = 1056,
    ERR_SERVICE_DISABLED = 1058,
    ERR_SERVICE_DOES_NOT_EXIST = 1060,
    ERR_SERVICE_NOT_ACTIVE = 1062,
    ERR_FAILED_SERVICE_CONTROLLER_CONNECT = 1063,
    ERR_SERVICE_EXISTS = 1073,
    ERR_SERVICE_MARKED_FOR_DELETE = 1072,
    ERR_NOT_SUPPORTED = 50,
};

/* the running state of one service; its configuration stays in the registry */
struct service {
    char name[64];
    uint32_t pid,
        status[7]; /* SERVICE_STATUS: type, state, controls accepted, exit code, specific, checkpoint, hint */
    uint32_t control; /* a control waiting for the dispatcher, 0 when none */
    bool dispatched, deleted;
    uint64_t handler,
        context; /* the program's handler, and whether it takes (control, type, data, context) */
    bool handler_ex, win64;
    bool driver; /* a kernel driver running in the driver host */
};

static struct service services[MAX_SERVICES];

static void key_of(const char *name, char *out, size_t cap)
{
    ksnprintf(out, cap, SERVICES_KEY "%s", name);
}

static uint32_t config_dword(const char *name, const char *value, uint32_t fallback)
{
    char key[128], text[16];
    key_of(name, key, sizeof(key));
    return w32_reg_read(key, value, text, sizeof(text)) && text[0] ? (uint32_t)str_to_long(text, NULL, 10)
                                                                   : fallback;
}

static bool configured(const char *name)
{
    char key[128], text[8];
    key_of(name, key, sizeof(key));
    return name[0] && strlen(name) < 64 && !strchr(name, '\\') && !strchr(name, '/') &&
           (w32_reg_read(key, "ImagePath", text, sizeof(text)) ||
            w32_reg_read(key, "Type", text, sizeof(text)));
}

/* a service still marked running whose process has gone is stopped */
static void refresh(struct service *s)
{
    if (s->pid && s->status[1] != STOPPED && !w32_process_by_pid(s->pid)) {
        s->status[1] = STOPPED;
        s->status[2] = 0;
        s->pid = 0;
        s->dispatched = false;
        s->control = 0;
    }
}

static struct service *find(const char *name, bool create)
{
    struct service *free_slot = NULL;
    for (int i = 0; i < MAX_SERVICES; i++) {
        struct service *s = &services[i];
        if (s->name[0] && !str_casecmp(s->name, name)) {
            refresh(s);
            return s;
        }
        if (!s->name[0] && !free_slot)
            free_slot = s;
    }
    if (!create || !free_slot || !configured(name))
        return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    str_copy(free_slot->name, name, sizeof(free_slot->name));
    free_slot->status[0] = config_dword(name, "Type", 0x10);
    free_slot->status[1] = STOPPED;
    return free_slot;
}

/* handles: the manager is WH_SCM with value 0, a service WH_SCM with its slot + 1 */
static struct service *service_of(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_SCM || !o->value || o->value > MAX_SERVICES || !services[o->value - 1].name[0]) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return NULL;
    }
    struct service *s = &services[o->value - 1];
    refresh(s);
    return s;
}

static bool is_manager(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (o && o->type == WH_SCM && !o->value)
        return true;
    w32_set_error(ERROR_INVALID_HANDLE);
    return false;
}

static HANDLE open_handle(struct service *s)
{
    HANDLE h = w32_handle_new(WH_SCM);
    struct w32_object *o = w32_handle_get(h);
    if (!o) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    o->value = s ? (uint32_t)(s - services) + 1 : 0;
    return h;
}

static char *narrow_or_null(const WCHAR *w)
{
    return w ? w32_narrow(w) : NULL;
}

/* ---- the manager */

static HANDLE WINAPI OpenSCManagerW(const WCHAR *machine, const WCHAR *db, DWORD access)
{
    UNUSED(db);
    UNUSED(access);
    if (machine && *machine) {
        w32_set_error(1722);
        return NULL;
    }
    return open_handle(NULL);
}

static HANDLE WINAPI OpenSCManagerA(const char *machine, const char *db, DWORD access)
{
    UNUSED(db);
    static const WCHAR remote[] = {'x', 0};
    return OpenSCManagerW(machine && *machine ? remote : NULL, NULL, access);
}

static HANDLE open_service(HANDLE scm, const char *name)
{
    if (!is_manager(scm))
        return NULL;
    struct service *s = name ? find(name, true) : NULL;
    if (!s || s->deleted) {
        w32_set_error(!name ? ERR_INVALID_PARAMETER
                      : s   ? ERR_SERVICE_MARKED_FOR_DELETE
                            : ERR_SERVICE_DOES_NOT_EXIST);
        return NULL;
    }
    return open_handle(s);
}

static HANDLE WINAPI OpenServiceW(HANDLE scm, const WCHAR *name, DWORD access)
{
    UNUSED(access);
    char *n = narrow_or_null(name);
    HANDLE h = open_service(scm, n);
    w32_free(n);
    return h;
}

static HANDLE WINAPI OpenServiceA(HANDLE scm, const char *name, DWORD access)
{
    UNUSED(access);
    return open_service(scm, name);
}

static BOOL WINAPI CloseServiceHandle(HANDLE h)
{
    struct w32_object *o = w32_handle_get(h);
    if (!o || o->type != WH_SCM) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    return w32_handle_close(h);
}

static void set_text(const char *key, const char *name, uint32_t type, const char *text)
{
    WCHAR *w = w32_widen(text ? text : "");
    if (w)
        w32_reg_set(key, name, type, w, (uint32_t)(w32_wcslen(w) + 1) * 2);
    w32_free(w);
}

static void set_dword(const char *key, const char *name, uint32_t v)
{
    w32_reg_set(key, name, 4, &v, 4);
}

/* dependencies: a list of names each ending in NUL, the list in another NUL */
static void set_multi(const char *key, const char *name, const WCHAR *list)
{
    size_t n = 0;
    while (list && list[n])
        n += w32_wcslen(list + n) + 1;
    WCHAR empty[2] = {0, 0};
    w32_reg_set(key, name, 7, list ? list : empty, (uint32_t)(n + 1) * 2);
}

static HANDLE create_service(HANDLE scm, const char *name, const char *display, DWORD type, DWORD start,
                             DWORD error, const char *path, const char *group, const WCHAR *deps,
                             const char *user)
{
    if (!is_manager(scm))
        return NULL;
    if (!name || !*name || strlen(name) >= 64 || strchr(name, '\\') || strchr(name, '/') || !path || !*path) {
        w32_set_error(ERR_INVALID_PARAMETER);
        return NULL;
    }
    if (configured(name)) {
        w32_set_error(ERR_SERVICE_EXISTS);
        return NULL;
    }
    char key[128];
    key_of(name, key, sizeof(key));
    set_dword(key, "Type", type);
    set_dword(key, "Start", start);
    set_dword(key, "ErrorControl", error);
    set_text(key, "ImagePath", 2, path);
    set_text(key, "DisplayName", 1, display && *display ? display : name);
    set_text(key, "ObjectName", 1, user && *user ? user : "LocalSystem");
    if (group && *group)
        set_text(key, "Group", 1, group);
    if (deps && *deps)
        set_multi(key, "DependOnService", deps);
    struct service *s = find(name, true);
    if (!s) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    klog("services: created %s (%s)", name, path);
    return open_handle(s);
}

static HANDLE WINAPI CreateServiceW(HANDLE scm, const WCHAR *name, const WCHAR *display, DWORD access,
                                    DWORD type, DWORD start, DWORD error, const WCHAR *path,
                                    const WCHAR *group, DWORD *tag, const WCHAR *deps, const WCHAR *user,
                                    const WCHAR *password)
{
    UNUSED(access);
    UNUSED(password);
    if (tag)
        *tag = 0;
    char *n = narrow_or_null(name), *d = narrow_or_null(display), *p = narrow_or_null(path);
    char *g = narrow_or_null(group), *u = narrow_or_null(user);
    HANDLE h = create_service(scm, n, d, type, start, error, p, g, deps, u);
    w32_free(n);
    w32_free(d);
    w32_free(p);
    w32_free(g);
    w32_free(u);
    return h;
}

static HANDLE WINAPI CreateServiceA(HANDLE scm, const char *name, const char *display, DWORD access,
                                    DWORD type, DWORD start, DWORD error, const char *path, const char *group,
                                    DWORD *tag, const char *deps, const char *user, const char *password)
{
    UNUSED(access);
    UNUSED(password);
    UNUSED(deps);
    if (tag)
        *tag = 0;
    return create_service(scm, name, display, type, start, error, path, group, NULL, user);
}

static BOOL WINAPI DeleteService(HANDLE h)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    if (s->deleted) {
        w32_set_error(ERR_SERVICE_MARKED_FOR_DELETE);
        return FALSE;
    }
    char key[128];
    key_of(s->name, key, sizeof(key));
    w32_reg_delete_key(key);
    s->deleted = true;
    if (s->status[1] == STOPPED)
        s->name[0] = 0;
    return TRUE;
}

/* a configuration value left as SERVICE_NO_CHANGE (~0, or NULL for strings) keeps what the service had */
static BOOL WINAPI ChangeServiceConfigW(HANDLE h, DWORD type, DWORD start, DWORD error, const WCHAR *path,
                                        const WCHAR *group, DWORD *tag, const WCHAR *deps, const WCHAR *user,
                                        const WCHAR *password, const WCHAR *display)
{
    UNUSED(password);
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    char key[128];
    key_of(s->name, key, sizeof(key));
    if (type != ~0u)
        set_dword(key, "Type", s->status[0] = type);
    if (start != ~0u)
        set_dword(key, "Start", start);
    if (error != ~0u)
        set_dword(key, "ErrorControl", error);
    const WCHAR *texts[] = {path, group, user, display};
    static const char *const names[] = {"ImagePath", "Group", "ObjectName", "DisplayName"};
    for (int i = 0; i < 4; i++)
        if (texts[i]) {
            char *t = w32_narrow(texts[i]);
            set_text(key, names[i], i == 0 ? 2 : 1, t);
            w32_free(t);
        }
    if (deps)
        set_multi(key, "DependOnService", deps);
    if (tag)
        *tag = 0;
    return TRUE;
}

static BOOL WINAPI ChangeServiceConfigA(HANDLE h, DWORD type, DWORD start, DWORD error, const char *path,
                                        const char *group, DWORD *tag, const char *deps, const char *user,
                                        const char *password, const char *display)
{
    UNUSED(deps);
    UNUSED(password);
    WCHAR *p = path ? w32_widen(path) : NULL, *g = group ? w32_widen(group) : NULL;
    WCHAR *u = user ? w32_widen(user) : NULL, *d = display ? w32_widen(display) : NULL;
    BOOL ok = ChangeServiceConfigW(h, type, start, error, p, g, tag, NULL, u, NULL, d);
    w32_free(p);
    w32_free(g);
    w32_free(u);
    w32_free(d);
    return ok;
}

/* level 1 is the description, a structure holding one string; the others (failure actions, delayed start) are
   accepted and not kept */
static BOOL change_config2(HANDLE h, DWORD level, const WCHAR *description)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    if (level == 1) {
        char key[128];
        key_of(s->name, key, sizeof(key));
        char *t = description ? w32_narrow(description) : NULL;
        set_text(key, "Description", 1, t);
        w32_free(t);
    }
    return TRUE;
}

static BOOL WINAPI ChangeServiceConfig2W(HANDLE h, DWORD level, void *info)
{
    return change_config2(h, level, level == 1 && info ? *(const WCHAR **)info : NULL);
}

/* ---- status */

static void put_status(const struct service *s, uint32_t *out, bool process)
{
    memcpy(out, s->status, sizeof(s->status));
    if (process) {
        out[7] = s->status[1] == STOPPED ? 0 : s->pid;
        out[8] = 0;
    }
}

static BOOL WINAPI QueryServiceStatus(HANDLE h, uint32_t *status)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    if (!status) {
        w32_set_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    put_status(s, status, false);
    return TRUE;
}

static BOOL WINAPI QueryServiceStatusEx(HANDLE h, DWORD level, uint32_t *buf, DWORD size, DWORD *needed)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    if (needed)
        *needed = 36;
    if (level != 0) {
        w32_set_error(124);
        return FALSE;
    }
    if (!buf || size < 36) {
        w32_set_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    put_status(s, buf, true);
    return TRUE;
}

/* ---- starting and controlling */

/* %SystemRoot% and %windir% in an ImagePath */
static void expand_path(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    while (*in && n + 1 < cap) {
        if (!str_ncasecmp(in, "%SystemRoot%", 12) || !str_ncasecmp(in, "%windir%", 8)) {
            n += (size_t)ksnprintf(out + n, cap - n, "C:\\Windows");
            in += in[1] == 'S' || in[1] == 's' ? 12 : 8;
            continue;
        }
        out[n++] = *in++;
    }
    out[MIN(n, cap - 1)] = 0;
}

/* ImagePath of a driver: \\??\\C:\\..., \\SystemRoot\\..., System32\\drivers\\x.sys or %SystemRoot%\\... */
static bool driver_path(const char *raw, char *path, size_t cap)
{
    char full[300];
    if (!str_ncasecmp(raw, "\\??\\", 4))
        raw += 4;
    if (!str_ncasecmp(raw, "\\SystemRoot\\", 12))
        ksnprintf(full, sizeof(full), "C:\\Windows\\%s", raw + 12);
    else if (raw[0] && raw[1] == ':')
        expand_path(raw, full, sizeof(full));
    else if (raw[0] == '%')
        expand_path(raw, full, sizeof(full));
    else
        ksnprintf(full, sizeof(full), "C:\\Windows\\%s", raw[0] == '\\' ? raw + 1 : raw);
    return w32_path(full, path, cap) == 0;
}

#ifdef __x86_64__
/* loads the driver of a service: an NTSTATUS */
static int load_driver(struct service *s)
{
    char key[128], raw[260], path[300];
    key_of(s->name, key, sizeof(key));
    if (!w32_reg_read(key, "ImagePath", raw, sizeof(raw)))
        ksnprintf(raw, sizeof(raw), "System32\\drivers\\%s.sys", s->name);
    if (!driver_path(raw, path, sizeof(path)))
        return (int)0xc000003au; /* STATUS_OBJECT_PATH_NOT_FOUND */
    int st = ntk_load(s->name, path);
    if (st < 0) {
        klog("services: driver %s (%s) did not start: %x", s->name, path, (unsigned)st);
        return st;
    }
    s->driver = true;
    s->pid = 0;
    s->status[0] = config_dword(s->name, "Type", 1);
    s->status[1] = RUNNING;
    s->status[2] = 1; /* SERVICE_ACCEPT_STOP */
    s->status[3] = 0;
    s->dispatched = true;
    klog("services: started driver %s", s->name);
    return 0;
}

static int unload_driver(struct service *s)
{
    int st = ntk_unload(s->name);
    if (st < 0)
        return st;
    s->driver = false;
    s->dispatched = false;
    s->status[1] = STOPPED;
    s->status[2] = 0;
    return 0;
}

/* NtLoadDriver / NtUnloadDriver: \Registry\Machine\System\CurrentControlSet\Services\Name */
uint32_t w32_nt_load_driver(const char *registry_path, bool load)
{
    const char *name = registry_path ? strrchr(registry_path, '\\') : NULL;
    name = name ? name + 1 : registry_path;
    struct service *s = name && *name ? find(name, true) : NULL;
    if (!s)
        return 0xc0000034u; /* STATUS_OBJECT_NAME_NOT_FOUND */
    if (load) {
        if (s->status[1] != STOPPED)
            return 0xc000010eu; /* STATUS_IMAGE_ALREADY_LOADED */
        return (uint32_t)load_driver(s);
    }
    if (!s->driver || s->status[1] != RUNNING)
        return 0xc00000e5u; /* STATUS_INTERNAL_ERROR, as an unload of a driver not loaded */
    return (uint32_t)unload_driver(s);
}
#endif

static bool start_driver(struct service *s)
{
#ifdef __x86_64__
    int st = load_driver(s);
    if (st < 0) {
        switch ((uint32_t)st) {
        case 0xc00000bbu: /* not supported: a WDF or display miniport driver */
            w32_set_error(ERR_NOT_SUPPORTED);
            break;
        case 0xc0000034u:
        case 0xc000003au: /* also the path ImagePath names */
        case 0xc000000fu:
            w32_set_error(ERROR_FILE_NOT_FOUND);
            break;
        case 0xc000007bu: /* bad image format */
            w32_set_error(193);
            break;
        case 0xc0000428u: /* invalid image hash: unsigned */
            w32_set_error(577);
            break;
        default:
            w32_set_error(w32_kdev_error(st));
        }
        return false;
    }
    return true;
#else
    UNUSED(s);
    UNUSED(driver_path);
    w32_set_error(ERR_NOT_SUPPORTED);
    return false;
#endif
}

static bool start_service(struct service *s)
{
    if (s->status[1] != STOPPED) {
        w32_set_error(ERR_SERVICE_ALREADY_RUNNING);
        return false;
    }
    if (s->deleted) {
        w32_set_error(ERR_SERVICE_MARKED_FOR_DELETE);
        return false;
    }
    if (config_dword(s->name, "Start", 3) == 4) {
        w32_set_error(ERR_SERVICE_DISABLED);
        return false;
    }
    if (config_dword(s->name, "Type", 0x10) & 0x0b) /* kernel and file-system drivers */
        return start_driver(s);
    char key[128], raw[260], path[300];
    key_of(s->name, key, sizeof(key));
    if (!w32_reg_read(key, "ImagePath", raw, sizeof(raw))) {
        w32_set_error(ERROR_FILE_NOT_FOUND);
        return false;
    }
    expand_path(raw, path, sizeof(path));
    uint32_t info[4] = {0};
    s->status[1] = START_PENDING;
    s->status[2] = 0;
    s->status[3] = 0;
    s->dispatched = false;
    s->control = 0;
    s->pid = 0;
    if (!w32_create_process(path, NULL, info)) {
        s->status[1] = STOPPED;
        s->pid = 0;
        klog("services: %s: cannot start %s", s->name, path);
        return false;
    }
    s->pid = info[2];
    w32_handle_close((HANDLE)(uintptr_t)info[0]);
    w32_handle_close((HANDLE)(uintptr_t)info[1]);
    klog("services: started %s (pid %u)", s->name, s->pid);
    /* as on Windows, StartService returns once the process has connected its dispatcher */
    for (int waited = 0; waited < 30000 && !s->dispatched; waited += 20) {
        w32_sleep(20);
        refresh(s);
        if (s->status[1] == STOPPED)
            break;
    }
    if (!s->dispatched) {
        w32_set_error(ERR_SERVICE_REQUEST_TIMEOUT);
        return false;
    }
    return true;
}

/* for inf.c: a kernel driver just installed for a device starts at once, as Plug and Play starts it on Windows; one
   already running is given the new device */
void w32_driver_for_device(const char *name)
{
    struct service *s = find(name, true); /* an INF may have just made it */
    if (!s || !(config_dword(s->name, "Type", 0x10) & 0x0b))
        return;
#ifdef __x86_64__
    if (s->status[1] == STOPPED) {
        if (config_dword(s->name, "Start", 3) != 4)
            start_driver(s);
    } else if (s->driver) {
        ntk_pnp_add(s->name);
    }
#endif
}

static BOOL WINAPI StartServiceW(HANDLE h, DWORD argc, const WCHAR **argv)
{
    UNUSED(argc);
    UNUSED(argv);
    struct service *s = service_of(h);
    return s && start_service(s);
}

static BOOL WINAPI ControlService(HANDLE h, DWORD control, uint32_t *status)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
#ifdef __x86_64__
    if (s->driver && s->status[1] == RUNNING && control == 1) {
        int st = unload_driver(s);
        if (st < 0) {
            w32_set_error(st == (int)0xc0000010u ? 1052 : w32_kdev_error(st)); /* 1052: control not valid */
            return FALSE;
        }
        if (status)
            put_status(s, status, false);
        return TRUE;
    }
    if (s->driver && s->status[1] == RUNNING && control == 4) {
        if (status)
            put_status(s, status, false);
        return TRUE;
    }
#endif
    if (s->status[1] == STOPPED || !s->dispatched) {
        if (status)
            put_status(s, status, false);
        w32_set_error(ERR_SERVICE_NOT_ACTIVE);
        return FALSE;
    }
    static const uint32_t needs[] = {0, 1, 2, 2, 0, 4};
    if (control != 4 && (control >= ARRAY_SIZE(needs) ? control < 128 : !(s->status[2] & needs[control]))) {
        w32_set_error(ERR_INVALID_SERVICE_CONTROL);
        return FALSE;
    }
    s->control = control;
    for (int waited = 0; waited < 5000 && s->control; waited += 10) {
        w32_sleep(10);
        refresh(s);
    }
    if (status)
        put_status(s, status, false);
    return TRUE;
}

static BOOL WINAPI ControlServiceExW(HANDLE h, DWORD control, DWORD level, void *params)
{
    UNUSED(level);
    UNUSED(params);
    return ControlService(h, control, NULL);
}

/* ---- inside the service process */

struct main_start {
    uint64_t fn, argv;
    uint32_t argc;
    bool win64;
};

static DWORD WINAPI service_thread(void *p)
{
    struct main_start *m = p;
    if (m->win64) {
        uint64_t args[2] = {m->argc, m->argv};
        arch_w64_call((uint32_t)m->fn, 2, args);
    } else {
        typedef void WINAPI (*main_fn)(DWORD, void *);
        W32_CALL(main_fn, (uintptr_t)m->fn, m->argc, (void *)(uintptr_t)m->argv);
    }
    return 0;
}

/* the service this process was started for; the process may reach its dispatcher before StartService has its
 * pid */
static struct service *own_service(void)
{
    uint32_t pid = w32_current_pid();
    struct service *waiting = NULL;
    for (int i = 0; i < MAX_SERVICES; i++) {
        struct service *s = &services[i];
        if (s->name[0] && s->pid == pid && s->status[1] != STOPPED)
            return s;
        if (s->name[0] && !s->pid && s->status[1] == START_PENDING && !s->dispatched)
            waiting = s;
    }
    if (waiting)
        waiting->pid = pid;
    return waiting;
}

static void call_handler(struct service *s, uint32_t control)
{
    if (!s->handler)
        return;
    if (s->win64) {
        uint64_t args[4] = {control, 0, 0, s->context};
        arch_w64_call((uint32_t)s->handler, s->handler_ex ? 4 : 1, args);
    } else if (s->handler_ex) {
        typedef DWORD WINAPI (*handler_ex_fn)(DWORD, DWORD, void *, void *);
        W32_CALL(handler_ex_fn, (uintptr_t)s->handler, control, 0, NULL, (void *)(uintptr_t)s->context);
    } else {
        typedef void WINAPI (*handler_fn)(DWORD);
        W32_CALL(handler_fn, (uintptr_t)s->handler, control);
    }
}

/* table: {name, ServiceMain} pairs ending in a NULL name, pointers of the program's size */
static BOOL dispatch(const uint8_t *table, bool win64)
{
    struct service *s = own_service();
    if (!s || !table) {
        w32_set_error(s ? ERR_INVALID_PARAMETER : ERR_FAILED_SERVICE_CONTROLLER_CONNECT);
        return FALSE;
    }
    int ptr = win64 ? 8 : 4;
    uint64_t name = 0, fn = 0;
    memcpy(&name, table, (size_t)ptr);
    memcpy(&fn, table + ptr, (size_t)ptr);
    if (!fn) {
        w32_set_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    /* argv[0] is the service's name, as the manager passes it */
    WCHAR *wname = w32_widen(s->name);
    uint8_t *argv = w32_zalloc(16);
    struct main_start *m = w32_zalloc(sizeof(*m));
    if (!wname || !argv || !m) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    uint64_t wp = (uintptr_t)wname;
    memcpy(argv, &wp, (size_t)ptr);
    *m = (struct main_start){fn, (uintptr_t)argv, 1, win64};
    s->win64 = win64;
    s->dispatched = true;
    DWORD id;
    HANDLE t = w32_create_thread(0, (void *)service_thread, m, 0, &id);
    if (!t) {
        s->dispatched = false;
        return FALSE;
    }
    w32_handle_close(t);
    while (s->status[1] != STOPPED && s->pid == w32_current_pid()) {
        uint32_t control = s->control;
        if (control) {
            call_handler(s, control);
            s->control = 0;
        }
        w32_sleep(control ? 0 : 20);
    }
    return TRUE;
}

static BOOL WINAPI StartServiceCtrlDispatcherW(const uint8_t *table)
{
    return dispatch(table, false);
}

static HANDLE register_handler(const char *name, uint64_t fn, uint64_t context, bool ex, bool win64)
{
    struct service *s = own_service();
    if (!s || !fn || (name && str_casecmp(name, s->name) && (s->status[0] & 0x20) == 0)) {
        w32_set_error(s ? ERR_INVALID_PARAMETER : ERR_SERVICE_DOES_NOT_EXIST);
        return NULL;
    }
    s->handler = fn;
    s->context = context;
    s->handler_ex = ex;
    s->win64 = win64;
    return (HANDLE)(uintptr_t)(0x5e70000u + (uint32_t)(s - services));
}

static HANDLE register_w(const WCHAR *name, uint64_t fn, uint64_t context, bool ex, bool win64)
{
    char *n = narrow_or_null(name);
    HANDLE h = register_handler(n, fn, context, ex, win64);
    w32_free(n);
    return h;
}

static HANDLE WINAPI RegisterServiceCtrlHandlerW(const WCHAR *name, void *fn)
{
    return register_w(name, (uintptr_t)fn, 0, false, false);
}

static HANDLE WINAPI RegisterServiceCtrlHandlerA(const char *name, void *fn)
{
    return register_handler(name, (uintptr_t)fn, 0, false, false);
}

static HANDLE WINAPI RegisterServiceCtrlHandlerExW(const WCHAR *name, void *fn, void *context)
{
    return register_w(name, (uintptr_t)fn, (uintptr_t)context, true, false);
}

static HANDLE WINAPI RegisterServiceCtrlHandlerExA(const char *name, void *fn, void *context)
{
    return register_handler(name, (uintptr_t)fn, (uintptr_t)context, true, false);
}

static BOOL WINAPI SetServiceStatus(HANDLE h, const uint32_t *status)
{
    uint32_t i = (uint32_t)(uintptr_t)h - 0x5e70000u;
    if (i >= MAX_SERVICES || !services[i].name[0] || !status) {
        w32_set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    struct service *s = &services[i];
    memcpy(s->status, status, sizeof(s->status));
    if (s->status[1] == STOPPED) {
        s->status[2] = 0;
        if (s->deleted)
            s->name[0] = 0;
    }
    return TRUE;
}

/* ---- listing and configuration queries, in the 32- or 64-bit layout */

struct names {
    char list[MAX_SERVICES + 32][64];
    int count;
};

static void collect(const char *name, void *ctx)
{
    struct names *n = ctx;
    if (n->count < (int)ARRAY_SIZE(n->list) && configured(name))
        str_copy(n->list[n->count++], name, sizeof(n->list[0]));
}

static void put_ptr(uint8_t *p, uint64_t v, bool win64)
{
    memcpy(p, &v, win64 ? 8 : 4);
}

static uint32_t put_wide(uint8_t *buf, uint32_t at, const char *text)
{
    WCHAR *w = (WCHAR *)(buf + at);
    size_t n = w32_cp_to_wide(text, (int)strlen(text), w, 512, CP_UTF8);
    w[n] = 0;
    return at + (uint32_t)(n + 1) * 2;
}

static uint32_t put_text(uint8_t *buf, uint32_t at, const char *text, bool ansi)
{
    if (!ansi)
        return put_wide(buf, at, text);
    size_t n = strlen(text) + 1;
    memcpy(buf + at, text, n);
    return at + (uint32_t)n;
}

static uint32_t text_size(const char *text, bool ansi)
{
    return (uint32_t)(strlen(text) + 1) * (ansi ? 1 : 2);
}

/* ENUM_SERVICE_STATUS(_PROCESS)W/A: name and display pointers, then the status; the strings follow the array
 */
static BOOL enum_services(HANDLE scm, DWORD type, DWORD state, uint8_t *buf, DWORD size, DWORD *needed,
                          DWORD *count, DWORD *resume, bool process, bool win64, bool ansi)
{
    if (!is_manager(scm))
        return FALSE;
    if (!needed || !count) {
        w32_set_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    struct names *n = kzalloc(sizeof(*n));
    if (!n) {
        w32_set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    w32_reg_subkeys("HKLM\\SYSTEM\\CurrentControlSet\\Services", collect, n);
    uint32_t entry = win64 ? (process ? 56 : 48) : (process ? 44 : 36), skip = resume ? *resume : 0;
    uint32_t total = 0, fit = 0, used = 0;
    char display[128], key[128];
    for (int i = (int)skip; i < n->count; i++) {
        struct service *s = find(n->list[i], true);
        uint32_t st = s ? s->status[1] : STOPPED, t = config_dword(n->list[i], "Type", 0x10);
        if (!(t & type) || (state == 1 && st == STOPPED) || (state == 2 && st != STOPPED))
            continue;
        key_of(n->list[i], key, sizeof(key));
        if (!w32_reg_read(key, "DisplayName", display, sizeof(display)) || !display[0])
            str_copy(display, n->list[i], sizeof(display));
        uint32_t need = entry + text_size(n->list[i], ansi) + text_size(display, ansi);
        total += need;
        if (used + need > size || !buf)
            continue;
        used += need;
        fit++;
    }
    /* entries first, then the strings, packed from the end of what fits */
    uint32_t strings = fit * entry, k = 0;
    for (int i = (int)skip; buf && i < n->count && k < fit; i++) {
        struct service *s = find(n->list[i], true);
        uint32_t st = s ? s->status[1] : STOPPED, t = config_dword(n->list[i], "Type", 0x10);
        if (!(t & type) || (state == 1 && st == STOPPED) || (state == 2 && st != STOPPED))
            continue;
        key_of(n->list[i], key, sizeof(key));
        if (!w32_reg_read(key, "DisplayName", display, sizeof(display)) || !display[0])
            str_copy(display, n->list[i], sizeof(display));
        uint8_t *e = buf + k * entry;
        int ptr = win64 ? 8 : 4;
        put_ptr(e, (uintptr_t)(buf + strings), win64);
        strings = put_text(buf, strings, n->list[i], ansi);
        put_ptr(e + ptr, (uintptr_t)(buf + strings), win64);
        strings = put_text(buf, strings, display, ansi);
        uint32_t status[9] = {t, st, 0, 0, 0, 0, 0, 0, 0};
        if (s)
            put_status(s, status, true);
        memcpy(e + 2 * ptr, status, process ? 36 : 28);
        k++;
    }
    kfree(n);
    *count = fit;
    *needed = total - (buf ? used : 0);
    if (resume)
        *resume = fit < total / MAX(entry, 1u) && *needed ? skip + fit : 0;
    if (buf && *needed) {
        w32_set_error(ERR_MORE_DATA);
        return FALSE;
    }
    if (!buf && total) {
        w32_set_error(ERR_MORE_DATA);
        return FALSE;
    }
    return TRUE;
}

static BOOL WINAPI EnumServicesStatusW(HANDLE scm, DWORD type, DWORD state, uint8_t *buf, DWORD size,
                                       DWORD *needed, DWORD *count, DWORD *resume)
{
    return enum_services(scm, type, state, buf, size, needed, count, resume, false, false, false);
}

static BOOL WINAPI EnumServicesStatusA(HANDLE scm, DWORD type, DWORD state, uint8_t *buf, DWORD size,
                                       DWORD *needed, DWORD *count, DWORD *resume)
{
    return enum_services(scm, type, state, buf, size, needed, count, resume, false, false, true);
}

static BOOL WINAPI EnumServicesStatusExA(HANDLE scm, DWORD level, DWORD type, DWORD state, uint8_t *buf,
                                         DWORD size, DWORD *needed, DWORD *count, DWORD *resume,
                                         const char *group)
{
    UNUSED(level);
    UNUSED(group);
    return enum_services(scm, type, state, buf, size, needed, count, resume, true, false, true);
}

static BOOL WINAPI EnumServicesStatusExW(HANDLE scm, DWORD level, DWORD type, DWORD state, uint8_t *buf,
                                         DWORD size, DWORD *needed, DWORD *count, DWORD *resume,
                                         const WCHAR *group)
{
    UNUSED(level);
    UNUSED(group);
    return enum_services(scm, type, state, buf, size, needed, count, resume, true, false, false);
}

/* QUERY_SERVICE_CONFIGW: type, start, error control, path, group, tag, dependencies, account, display name */
static BOOL query_config(HANDLE h, uint8_t *buf, DWORD size, DWORD *needed, bool win64)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    char key[128], text[5][260];
    static const char *const names[] = {"ImagePath", "Group", "DependOnService", "ObjectName", "DisplayName"};
    key_of(s->name, key, sizeof(key));
    uint32_t total = win64 ? 64 : 36;
    for (int i = 0; i < 5; i++) {
        if (!w32_reg_read(key, names[i], text[i], sizeof(text[i])))
            text[i][0] = 0;
        total += text_size(text[i], false) + (i == 2 ? 2 : 0);
    }
    if (needed)
        *needed = total;
    if (!buf || size < total) {
        w32_set_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memset(buf, 0, total);
    uint32_t head[3] = {config_dword(s->name, "Type", 0x10), config_dword(s->name, "Start", 3),
                        config_dword(s->name, "ErrorControl", 1)};
    memcpy(buf, head, 12);
    static const int at32[] = {12, 16, 24, 28, 32}, at64[] = {16, 24, 40, 48, 56};
    uint32_t strings = win64 ? 64 : 36;
    for (int i = 0; i < 5; i++) {
        put_ptr(buf + (win64 ? at64[i] : at32[i]), (uintptr_t)(buf + strings), win64);
        strings = put_wide(buf, strings, text[i]);
        if (i == 2)
            strings += 2; /* the dependency list ends in a second NUL */
    }
    return TRUE;
}

static BOOL WINAPI QueryServiceConfigW(HANDLE h, uint8_t *buf, DWORD size, DWORD *needed)
{
    return query_config(h, buf, size, needed, false);
}

/* level 1 (SERVICE_DESCRIPTION) is one string pointer; the other levels come back zeroed */
static BOOL query_config2(HANDLE h, DWORD level, uint8_t *buf, DWORD size, DWORD *needed, bool win64)
{
    struct service *s = service_of(h);
    if (!s)
        return FALSE;
    char key[128], text[260] = "";
    key_of(s->name, key, sizeof(key));
    int ptr = win64 ? 8 : 4;
    uint32_t total = level == 1 ? (uint32_t)ptr : 32;
    if (level == 1 && w32_reg_read(key, "Description", text, sizeof(text)) && text[0])
        total += text_size(text, false);
    if (needed)
        *needed = total;
    if (!buf || size < total) {
        w32_set_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memset(buf, 0, total);
    if (level == 1 && text[0]) {
        put_ptr(buf, (uintptr_t)(buf + ptr), win64);
        put_wide(buf, (uint32_t)ptr, text);
    }
    return TRUE;
}

static BOOL WINAPI QueryServiceConfig2W(HANDLE h, DWORD level, uint8_t *buf, DWORD size, DWORD *needed)
{
    return query_config2(h, level, buf, size, needed, false);
}

static BOOL WINAPI GetServiceDisplayNameW(HANDLE scm, const WCHAR *name, WCHAR *out, DWORD *len)
{
    if (!is_manager(scm) || !name || !len)
        return FALSE;
    char *n = w32_narrow(name), key[128], display[128];
    bool ok = n && configured(n);
    if (ok) {
        key_of(n, key, sizeof(key));
        if (!w32_reg_read(key, "DisplayName", display, sizeof(display)) || !display[0])
            str_copy(display, n, sizeof(display));
    }
    w32_free(n);
    if (!ok) {
        w32_set_error(ERR_SERVICE_DOES_NOT_EXIST);
        return FALSE;
    }
    uint32_t need = (uint32_t)strlen(display);
    if (!out || *len <= need) {
        *len = need;
        w32_set_error(ERR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    put_wide((uint8_t *)out, 0, display);
    *len = need;
    return TRUE;
}

static const struct w32_export services_exports[] = {
    W32_FN(OpenSCManagerW),
    W32_FN(OpenSCManagerA),
    W32_FN(OpenServiceW),
    W32_FN(OpenServiceA),
    W32_FN(CloseServiceHandle),
    W32_FN(CreateServiceW),
    W32_FN(CreateServiceA),
    W32_FN(DeleteService),
    W32_FN(ChangeServiceConfigW),
    W32_FN(ChangeServiceConfigA),
    W32_FN(ChangeServiceConfig2W),
    W32_FN(QueryServiceStatus),
    W32_FN(QueryServiceStatusEx),
    W32_FN(StartServiceW),
    W32_AS("StartServiceA", StartServiceW),
    W32_FN(ControlService),
    W32_FN(ControlServiceExW),
    W32_FN(StartServiceCtrlDispatcherW),
    W32_AS("StartServiceCtrlDispatcherA", StartServiceCtrlDispatcherW),
    W32_FN(RegisterServiceCtrlHandlerW),
    W32_FN(RegisterServiceCtrlHandlerA),
    W32_FN(RegisterServiceCtrlHandlerExW),
    W32_FN(RegisterServiceCtrlHandlerExA),
    W32_FN(SetServiceStatus),
    W32_FN(EnumServicesStatusW),
    W32_FN(EnumServicesStatusExW),
    W32_FN(EnumServicesStatusA),
    W32_FN(EnumServicesStatusExA),
    W32_FN(QueryServiceConfigW),
    W32_FN(QueryServiceConfig2W),
    W32_FN(GetServiceDisplayNameW),
};

W32_EXPORTS(services_module, "advapi32.dll", services_exports);

/* ---- 64-bit programs: the structures with pointers, and the handler context kept whole */

static uint64_t h_dispatcher(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return (uint64_t)dispatch(w64_ptr(a[0]), true);
}

static uint64_t h_register_plain(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return (uint64_t)(uintptr_t)register_w(w64_ptr(a[0]), a[1], 0, false, true);
}

static uint64_t h_register_ex(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return (uint64_t)(uintptr_t)register_w(w64_ptr(a[0]), a[1], a[2], true, true);
}

static uint64_t enum64(const uint64_t *a, bool ansi)
{
    return (uint64_t)enum_services((HANDLE)(uintptr_t)a[0], (DWORD)a[1], (DWORD)a[2], w64_ptr(a[3]),
                                   (DWORD)a[4], w64_ptr(a[5]), w64_ptr(a[6]), w64_ptr(a[7]), false, true,
                                   ansi);
}

static uint64_t enum64_ex(const uint64_t *a, bool ansi)
{
    return (uint64_t)enum_services((HANDLE)(uintptr_t)a[0], (DWORD)a[2], (DWORD)a[3], w64_ptr(a[4]),
                                   (DWORD)a[5], w64_ptr(a[6]), w64_ptr(a[7]), w64_ptr(a[8]), true, true,
                                   ansi);
}

static uint64_t h_enum(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return enum64(a, false);
}

static uint64_t h_enum_a(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return enum64(a, true);
}

static uint64_t h_enum_ex(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return enum64_ex(a, false);
}

static uint64_t h_enum_ex_a(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return enum64_ex(a, true);
}

static uint64_t h_query_config(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return (uint64_t)query_config((HANDLE)(uintptr_t)a[0], w64_ptr(a[1]), (DWORD)a[2], w64_ptr(a[3]), true);
}

static uint64_t h_query_config2(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    return (uint64_t)query_config2((HANDLE)(uintptr_t)a[0], (DWORD)a[1], w64_ptr(a[2]), (DWORD)a[3],
                                   w64_ptr(a[4]), true);
}

static uint64_t h_change_config2(uint64_t *a, const uint64_t *f, void *t)
{
    UNUSED(f);
    UNUSED(t);
    const uint8_t *info = w64_ptr(a[2]);
    uint64_t text = 0;
    if (a[1] == 1 && info)
        memcpy(&text, info, 8);
    return (uint64_t)change_config2((HANDLE)(uintptr_t)a[0], (DWORD)a[1], text ? w64_ptr(text) : NULL);
}

static const struct w64_export services64_exports[] = {
    W64_FN("StartServiceCtrlDispatcherW", h_dispatcher),
    W64_FN("StartServiceCtrlDispatcherA", h_dispatcher),
    W64_FN("RegisterServiceCtrlHandlerW", h_register_plain),
    W64_FN("RegisterServiceCtrlHandlerExW", h_register_ex),
    W64_FN("EnumServicesStatusW", h_enum),
    W64_FN("EnumServicesStatusExW", h_enum_ex),
    W64_FN("EnumServicesStatusA", h_enum_a),
    W64_FN("EnumServicesStatusExA", h_enum_ex_a),
    W64_FN("QueryServiceConfigW", h_query_config),
    W64_FN("QueryServiceConfig2W", h_query_config2),
    W64_FN("ChangeServiceConfig2W", h_change_config2),
};

W64_EXPORTS(services64_module, "advapi32.dll", services64_exports);

#endif
