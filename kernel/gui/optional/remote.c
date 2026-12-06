#include <stdarg.h>
#include <synth/command.h>
#include <synth/config.h>
#include <synth/crypto.h>
#include <synth/error.h>
#include <synth/hal.h>
#include <synth/log.h>
#include <synth/module.h>
#include <synth/net.h>
#include <synth/path.h>
#include <synth/picture.h>
#include <synth/trash.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "systool.h"

/* Remote Access: when it is on, this computer serves a web page on the local network. A phone (or any device
   with a browser) opens it, signs in with an account of this computer and its password, and then
     - browses, views, downloads and uploads files (only its own home folder unless the account is an
   administrator),
     - runs commands (administrators), asks the Assistant (the same conversation as on this screen),
     - sees the screen and works on it with the mouse and the keyboard (the account signed in here, or an
       administrator).
   It is plain HTTP for the local network: the server runs from the desktop's loop, a few connections at a
   time, each request handled when it has fully arrived and the answer sent in pieces. Everyone who signs in
   is shown in a notification and in this app, where they can be sent away. */

#define APP "remote"
#define DEFAULT_PORT 8080
#define PAGE "/system/remote/index.html"
#define CONNS 8
#define SESSIONS 6
#define HEAD_MAX 8192
#define BODY_MAX (1u << 20)
#define UPLOAD_MAX (512u << 20)
#define CHUNK 32768
#define IDLE_MS 30000
#define SESSION_MS (2u * 3600 * 1000)
#define FRAME_WAIT_MS 1500

struct buf {
    char *p;
    size_t n, cap;
    bool failed;
};

struct session {
    bool used;
    char token[33];
    char user[USER_NAME_MAX];
    char home[PATH_MAX_LEN];
    char device[32];
    bool admin;
    uint32_t ip;
    uint64_t last, since;
    unsigned buttons;
    uint32_t *prev; /* the screen as last sent, at the scale asked for */
    int pw, ph, scale;
};

struct conn {
    int sock; /* -1: free */
    uint32_t ip;
    char *in;
    size_t in_len, in_cap, head_len, body_len;
    struct buf out;
    size_t out_sent;
    struct file *send_file; /* the rest of the answer comes from this file */
    struct file *upload;    /* the body goes into this file as it arrives */
    size_t upload_got;
    char upload_path[PATH_MAX_LEN];
    bool close_after, handled;
    bool closing; /* sent all, FIN sent: waiting for the other side to close */
    uint64_t last;
    int frame_session; /* waiting for the screen to change: answered from the tick */
    int frame_scale;
    uint64_t frame_since, frame_checked;
};

static struct {
    bool on;
    int port;
    int listener;
    char error[96];
    struct conn conns[CONNS];
    struct session sessions[SESSIONS];
    struct shell *shells[SESSIONS];
    int fails;
    uint64_t fail_at;
    struct window *win;
} rs = {.listener = -1, .port = DEFAULT_PORT};

/* ---- a growing buffer ---- */

static void buf_reserve(struct buf *b, size_t more)
{
    if (b->failed || b->n + more + 1 <= b->cap)
        return;
    size_t cap = MAX(b->cap * 2, b->n + more + 256);
    char *p = kmalloc(cap);
    if (!p) {
        b->failed = true;
        return;
    }
    if (b->p)
        memcpy(p, b->p, b->n);
    kfree(b->p);
    b->p = p;
    b->cap = cap;
}

static void buf_put(struct buf *b, const void *data, size_t n)
{
    buf_reserve(b, n);
    if (b->failed)
        return;
    memcpy(b->p + b->n, data, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void buf_str(struct buf *b, const char *s)
{
    buf_put(b, s, strlen(s));
}

__attribute__((format(printf, 2, 3))) static void buf_fmt(struct buf *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    buf_put(b, tmp, (size_t)MIN(n, (int)sizeof(tmp) - 1));
}

/* a JSON string, quotes included */
static void buf_json(struct buf *b, const char *s)
{
    buf_put(b, "\"", 1);
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') {
            char e[2] = {'\\', (char)ch};
            buf_put(b, e, 2);
        } else if (ch == '\n') {
            buf_str(b, "\\n");
        } else if (ch == '\t') {
            buf_str(b, "\\t");
        } else if (ch < 0x20) {
            buf_fmt(b, "\\u%04x", ch);
        } else {
            buf_put(b, s, 1);
        }
    }
    buf_put(b, "\"", 1);
}

static void buf_free(struct buf *b)
{
    kfree(b->p);
    *b = (struct buf){0};
}

/* ---- the settings ---- */

static void load_settings(void)
{
    rs.on = app_state_on(APP, "on", false);
    rs.port = (int)CLAMP(app_state_number(APP, "port", DEFAULT_PORT), 1, 65535);
}

static void stop_server(void);
static int start_server(void);

static int set_on(bool on)
{
    rs.on = on;
    app_state_set_on(APP, "on", on);
    if (!on) {
        stop_server();
        return 0;
    }
    return start_server();
}

/* the address to type on the phone */
static bool address(char *out, size_t cap)
{
    for (int i = 0; i < net_interface_count(); i++) {
        struct net_iface *ifc = net_interface(i);
        if (ifc && ifc->configured && ifc->ip) {
            char ip[48];
            net_format_ip(ifc->ip, ip, sizeof(ip));
            if (rs.port == 80)
                ksnprintf(out, cap, "http://%s", ip);
            else
                ksnprintf(out, cap, "http://%s:%d", ip, rs.port);
            return true;
        }
    }
    str_copy(out, "no network yet", cap);
    return false;
}

static void invalidate(void)
{
    if (rs.win && wm_window_alive(rs.win))
        wm_invalidate(rs.win);
}

/* ---- connections ---- */

static void conn_close(struct conn *c)
{
    if (c->sock < 0)
        return;
    net_shutdown(c->sock);
    net_close(c->sock);
    c->sock = -1;
    kfree(c->in);
    c->in = NULL;
    c->in_len = c->in_cap = c->head_len = c->body_len = 0;
    buf_free(&c->out);
    c->out_sent = 0;
    if (c->send_file)
        vfs_close(c->send_file);
    c->send_file = NULL;
    if (c->upload) {
        vfs_close(c->upload);
        vfs_unlink(c->upload_path); /* cut off: no half file */
    }
    c->upload = NULL;
    c->frame_session = -1;
    c->closing = false;
}

static void stop_server(void)
{
    for (int i = 0; i < CONNS; i++)
        conn_close(&rs.conns[i]);
    if (rs.listener >= 0)
        net_close(rs.listener);
    rs.listener = -1;
    for (int i = 0; i < SESSIONS; i++) {
        kfree(rs.sessions[i].prev);
        rs.sessions[i] = (struct session){0};
    }
    invalidate();
}

static int start_server(void)
{
    if (rs.listener >= 0)
        return 0;
    rs.error[0] = 0;
    for (int i = 0; i < CONNS; i++) {
        rs.conns[i].sock = -1;
        rs.conns[i].frame_session = -1;
    }
    int s = net_socket(NET_TCP), err = s < 0 ? s : net_bind(s, 0, (uint16_t)rs.port);
    if (!err)
        err = net_listen(s, 8);
    if (err) {
        if (s >= 0)
            net_close(s);
        ksnprintf(rs.error, sizeof(rs.error), "Port %d: %s", rs.port, err_str(err));
        invalidate();
        return err;
    }
    rs.listener = s;
    invalidate();
    return 0;
}

/* ---- answers ---- */

static const char *reason(int status)
{
    switch (status) {
    case 200:
        return "OK";
    case 204:
        return "No Content";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 409:
        return "Conflict";
    case 413:
        return "Payload Too Large";
    case 429:
        return "Too Many Requests";
    case 503:
        return "Service Unavailable";
    default:
        return "Error";
    }
}

static void head(struct conn *c, int status, const char *type, size_t length, const char *extra)
{
    buf_fmt(&c->out,
            "HTTP/1.1 %d %s\r\nServer: SynthOS\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: "
            "no-store\r\n"
            "X-Content-Type-Options: nosniff\r\nConnection: %s\r\n%s\r\n",
            status, reason(status), type, (unsigned)length, c->close_after ? "close" : "keep-alive",
            extra ? extra : "");
}

static void reply(struct conn *c, int status, const char *type, const void *body, size_t length,
                  const char *extra)
{
    head(c, status, type, length, extra);
    buf_put(&c->out, body, length);
}

static void reply_json(struct conn *c, struct buf *b)
{
    reply(c, b->failed ? 503 : 200, "application/json; charset=utf-8", b->p ? b->p : "{}", b->p ? b->n : 2,
          NULL);
    buf_free(b);
}

static void reply_error(struct conn *c, int status, const char *message)
{
    struct buf b = {0};
    buf_str(&b, "{\"error\":");
    buf_json(&b, message);
    buf_str(&b, "}");
    reply(c, status, "application/json; charset=utf-8", b.p ? b.p : "{}", b.p ? b.n : 2, NULL);
    buf_free(&b);
}

/* ---- reading a request ---- */

/* the value of a header, or NULL */
static const char *header(const struct conn *c, const char *name, char *out, size_t cap)
{
    size_t n = strlen(name);
    for (const char *p = strstr(c->in, "\r\n"); p && (size_t)(p - c->in) < c->head_len;
         p = strstr(p + 2, "\r\n")) {
        const char *line = p + 2;
        if (!str_ncasecmp(line, name, n) && line[n] == ':') {
            line += n + 1;
            while (*line == ' ')
                line++;
            size_t k = 0;
            while (line[k] && line[k] != '\r' && k + 1 < cap)
                k++;
            memcpy(out, line, k);
            out[k] = 0;
            return out;
        }
    }
    return NULL;
}

static int hex(char ch)
{
    return ch >= '0' && ch <= '9'   ? ch - '0'
           : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
           : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10
                                    : -1;
}

/* key=value&... (a query or a form): the decoded value of key */
static bool form_get(const char *s, size_t len, const char *key, char *out, size_t cap)
{
    size_t kn = strlen(key);
    for (size_t i = 0; i < len;) {
        size_t end = i;
        while (end < len && s[end] != '&')
            end++;
        if (end - i > kn && !memcmp(s + i, key, kn) && s[i + kn] == '=') {
            size_t k = 0;
            for (size_t j = i + kn + 1; j < end && k + 1 < cap; j++) {
                char ch = s[j];
                if (ch == '+')
                    ch = ' ';
                else if (ch == '%' && j + 2 < end && hex(s[j + 1]) >= 0 && hex(s[j + 2]) >= 0) {
                    ch = (char)(hex(s[j + 1]) << 4 | hex(s[j + 2]));
                    j += 2;
                }
                out[k++] = ch;
            }
            out[k] = 0;
            return true;
        }
        i = end + 1;
    }
    out[0] = 0;
    return false;
}

struct request {
    char method[8];
    char path[128];
    const char *query;
    size_t query_len;
    const char *body;
    size_t body_len;
    struct session *s;
};

static bool arg(const struct request *r, const char *key, char *out, size_t cap)
{
    return form_get(r->query, r->query_len, key, out, cap) || form_get(r->body, r->body_len, key, out, cap);
}

static long arg_number(const struct request *r, const char *key, long fallback)
{
    char v[24];
    return arg(r, key, v, sizeof(v)) && v[0] ? str_to_long(v, NULL, 10) : fallback;
}

/* ---- sessions ---- */

static struct session *session_of(const struct conn *c)
{
    char cookie[256];
    if (!header(c, "Cookie", cookie, sizeof(cookie)))
        return NULL;
    const char *sid = strstr(cookie, "sid=");
    if (!sid || strlen(sid + 4) < 32)
        return NULL;
    uint64_t now = hal_ticks_ms();
    for (int i = 0; i < SESSIONS; i++) {
        struct session *s = &rs.sessions[i];
        if (s->used && !memcmp(s->token, sid + 4, 32) && now - s->last < SESSION_MS && user_find(s->user)) {
            s->last = now;
            return s;
        }
    }
    return NULL;
}

static void session_end(struct session *s)
{
    kfree(s->prev);
    *s = (struct session){0};
    invalidate();
}

static const char *device_name(const struct conn *c, char *out, size_t cap)
{
    char ua[256] = "";
    header(c, "User-Agent", ua, sizeof(ua));
    const char *name = strstr(ua, "iPhone")    ? "iPhone"
                       : strstr(ua, "iPad")    ? "iPad"
                       : strstr(ua, "Android") ? "Android"
                       : strstr(ua, "Windows") ? "Windows PC"
                       : strstr(ua, "Mac OS")  ? "Mac"
                       : strstr(ua, "Linux")   ? "Linux PC"
                       : strstr(ua, "SynthOS") ? "SynthOS"
                                               : "Browser";
    str_copy(out, name, cap);
    return out;
}

/* the screen and the Assistant act as the person at this computer */
static bool may_control(const struct session *s)
{
    const struct user *u = user_current();
    return s->admin || (u && !strcmp(u->name, s->user));
}

static struct shell *session_shell(struct session *s)
{
    int i = (int)(s - rs.sessions);
    if (!rs.shells[i])
        rs.shells[i] = shell_create();
    struct shell *sh = rs.shells[i];
    if (sh && (!sh_get(sh, "USER") || strcmp(sh_get(sh, "USER"), s->user))) {
        sh_set(sh, "USER", s->user);
        sh_set(sh, "HOME", s->home);
        sh_chdir(sh, s->home);
    }
    return sh;
}

/* a path the session may see: absolute, no "..", and inside the home folder unless an administrator */
static bool allowed(const struct session *s, const char *path)
{
    if (path[0] != '/' || strstr(path, "/../") || str_ends(path, "/.."))
        return false;
    if (s->admin)
        return true;
    size_t n = strlen(s->home);
    return !strncmp(path, s->home, n) && (path[n] == 0 || path[n] == '/' || !strcmp(s->home, "/"));
}

static void api_login(struct conn *c, const struct request *r)
{
    uint64_t now = hal_ticks_ms();
    if (rs.fails >= 5 && now - rs.fail_at < 60000) {
        reply_error(c, 429, "Too many attempts: wait a minute");
        return;
    }
    char name[USER_NAME_MAX], pass[128];
    arg(r, "user", name, sizeof(name));
    arg(r, "pass", pass, sizeof(pass));
    const struct user *u = user_find(name);
    if (u && !u->has_password) {
        reply_error(c, 403, "This account has no password. Set one on the computer first (Settings, Users).");
        return;
    }
    if (!u || !user_check(name, pass)) {
        if (now - rs.fail_at > 60000)
            rs.fails = 0;
        rs.fails++;
        rs.fail_at = now;
        reply_error(c, 401, "Wrong name or password");
        return;
    }
    rs.fails = 0;
    memset(pass, 0, sizeof(pass));
    struct session *s = NULL;
    for (int i = 0; i < SESSIONS && !s; i++)
        if (!rs.sessions[i].used || now - rs.sessions[i].last >= SESSION_MS)
            s = &rs.sessions[i];
    for (int i = 0; i < SESSIONS && !s; i++) /* full: the one unused the longest goes */
        if (!s || rs.sessions[i].last < s->last)
            s = &rs.sessions[i];
    if (!s)
        s = &rs.sessions[0];
    session_end(s);
    uint8_t raw[16];
    random_bytes(raw, sizeof(raw));
    for (int i = 0; i < 16; i++)
        ksnprintf(s->token + i * 2, 3, "%02x", raw[i]);
    s->used = true;
    str_copy(s->user, u->name, sizeof(s->user));
    str_copy(s->home, u->home, sizeof(s->home));
    s->admin = u->admin;
    s->ip = c->ip;
    s->last = s->since = now;
    device_name(c, s->device, sizeof(s->device));
    char from[48], text[160];
    net_format_ip(c->ip, from, sizeof(from));
    ksnprintf(text, sizeof(text), "%s signed in from %s (%s)", u->name, s->device, from);
    gui_notify("Remote Access", text);
    char cookie[96];
    ksnprintf(cookie, sizeof(cookie), "Set-Cookie: sid=%s; Path=/; HttpOnly; SameSite=Strict\r\n", s->token);
    struct buf b = {0};
    buf_str(&b, "{\"ok\":true}");
    reply(c, 200, "application/json", b.p ? b.p : "{}", b.p ? b.n : 2, cookie);
    buf_free(&b);
    invalidate();
}

static void api_me(struct conn *c, struct session *s)
{
    const struct user *u = user_find(s->user);
    const struct assistant_service *a = assistant();
    struct rect scr = wm_screen_rect(0);
    struct buf b = {0};
    buf_str(&b, "{\"user\":");
    buf_json(&b, s->user);
    buf_str(&b, ",\"full\":");
    buf_json(&b, u ? u->full : "");
    buf_str(&b, ",\"home\":");
    buf_json(&b, s->home);
    buf_fmt(&b, ",\"admin\":%s,\"control\":%s,\"assistant\":%s,\"w\":%d,\"h\":%d,\"system\":",
            s->admin ? "true" : "false", may_control(s) ? "true" : "false",
            a && a->remote_send ? "true" : "false", scr.w, scr.h);
    buf_json(&b, SYNTH_NAME " " SYNTH_VERSION);
    buf_str(&b, "}");
    reply_json(c, &b);
}

/* ---- files ---- */

static const char *mime(const char *name)
{
    static const char *const types[][2] = {
        {".html", "text/html; charset=utf-8"},
        {".htm", "text/html; charset=utf-8"},
        {".txt", "text/plain; charset=utf-8"},
        {".md", "text/plain; charset=utf-8"},
        {".c", "text/plain; charset=utf-8"},
        {".h", "text/plain; charset=utf-8"},
        {".py", "text/plain; charset=utf-8"},
        {".sh", "text/plain; charset=utf-8"},
        {".log", "text/plain; charset=utf-8"},
        {".conf", "text/plain; charset=utf-8"},
        {".csv", "text/csv; charset=utf-8"},
        {".json", "application/json"},
        {".png", "image/png"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".gif", "image/gif"},
        {".bmp", "image/bmp"},
        {".webp", "image/webp"},
        {".svg", "image/svg+xml"},
        {".pdf", "application/pdf"},
        {".mp3", "audio/mpeg"},
        {".wav", "audio/wav"},
        {".ogg", "audio/ogg"},
        {".flac", "audio/flac"},
        {".mp4", "video/mp4"},
        {".webm", "video/webm"},
        {".zip", "application/zip"},
    };
    for (size_t i = 0; i < ARRAY_SIZE(types); i++)
        if (str_iends(name, types[i][0]))
            return types[i][1];
    return "application/octet-stream";
}

static void api_list(struct conn *c, const struct request *r)
{
    char path[PATH_MAX_LEN];
    if (!arg(r, "path", path, sizeof(path)) || !path[0])
        str_copy(path, r->s->home, sizeof(path));
    if (!allowed(r->s, path)) {
        reply_error(c, 403, "Not allowed for this account");
        return;
    }
    struct vdir dir;
    if (vfs_opendir(path, &dir)) {
        reply_error(c, 404, "No such folder");
        return;
    }
    struct buf b = {0};
    buf_str(&b, "{\"path\":");
    buf_json(&b, path);
    buf_str(&b, ",\"entries\":[");
    struct vfs_dirent e;
    int n = 0;
    while (vfs_readdir(&dir, &e) == 0 && n < 2000) {
        if (!strcmp(e.name, ".") || !strcmp(e.name, ".."))
            continue;
        char full[PATH_MAX_LEN];
        path_join(path, e.name, full, sizeof(full));
        struct vstat st = {0};
        vfs_stat(full, &st);
        buf_str(&b, n++ ? ",{\"n\":" : "{\"n\":");
        buf_json(&b, e.name);
        buf_fmt(&b, ",\"d\":%d,\"s\":%u,\"t\":%u}", st.type == VN_DIR || e.type == VN_DIR ? 1 : 0,
                (unsigned)st.size, (unsigned)st.mtime);
    }
    vfs_closedir(&dir);
    buf_str(&b, "]}");
    reply_json(c, &b);
}

static void api_file(struct conn *c, const struct request *r)
{
    char path[PATH_MAX_LEN];
    arg(r, "path", path, sizeof(path));
    if (!allowed(r->s, path)) {
        reply_error(c, 403, "Not allowed for this account");
        return;
    }
    struct vstat st;
    struct file *f;
    if (vfs_stat(path, &st) || st.type == VN_DIR || vfs_open(path, VFS_READ, &f)) {
        reply_error(c, 404, "No such file");
        return;
    }
    char extra[PATH_MAX_LEN + 64] = "";
    if (arg_number(r, "dl", 0)) {
        char name[NAME_MAX_LEN];
        str_copy(name, path_basename(path), sizeof(name));
        for (char *p = name; *p; p++)
            if (*p == '"' || (unsigned char)*p < 0x20)
                *p = '_';
        ksnprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s\"\r\n", name);
    }
    head(c, 200, mime(path), st.size, extra);
    c->send_file = f;
}

static void api_action_file(struct conn *c, const struct request *r, const char *what)
{
    char path[PATH_MAX_LEN], msg[PATH_MAX_LEN + 32];
    arg(r, "path", path, sizeof(path));
    if (!allowed(r->s, path) || !strcmp(path, r->s->home) || !strcmp(path, "/")) {
        reply_error(c, 403, "Not allowed for this account");
        return;
    }
    int err = 0;
    if (!strcmp(what, "mkdir")) {
        err = vfs_exists(path) ? E_EXIST : vfs_mkdir(path);
    } else if (!strcmp(what, "trash")) {
        err = trash_put(path, msg, sizeof(msg));
    } else if (!strcmp(what, "rename")) {
        char to[PATH_MAX_LEN];
        arg(r, "to", to, sizeof(to));
        err = !allowed(r->s, to) ? E_PERM : vfs_exists(to) ? E_EXIST : vfs_rename(path, to);
    } else if (!strcmp(what, "open")) {
        err = may_control(r->s) ? (gui_open_file(path) ? 0 : E_NOENT) : E_PERM;
    }
    if (err) {
        reply_error(c, err == E_PERM ? 403 : 409, err_str(err));
        return;
    }
    struct buf b = {0};
    buf_str(&b, "{\"ok\":true}");
    reply_json(c, &b);
}

/* the upload's file is opened as soon as the headers are in: the body is written as it arrives */
static bool upload_begin(struct conn *c, const struct request *r)
{
    char dir[PATH_MAX_LEN], name[NAME_MAX_LEN];
    arg(r, "dir", dir, sizeof(dir));
    arg(r, "name", name, sizeof(name));
    if (!name[0] || strchr(name, '/') || !strcmp(name, "..") || !strcmp(name, ".")) {
        reply_error(c, 400, "Bad file name");
        return false;
    }
    path_join(dir, name, c->upload_path, sizeof(c->upload_path));
    if (!allowed(r->s, dir) || !allowed(r->s, c->upload_path) || !vfs_is_dir(dir)) {
        reply_error(c, 403, "Not allowed for this account");
        return false;
    }
    if (c->body_len > UPLOAD_MAX) {
        reply_error(c, 413, "The file is too big");
        return false;
    }
    int err = vfs_open(c->upload_path, VFS_WRITE | VFS_CREATE | VFS_TRUNC, &c->upload);
    if (err) {
        c->upload = NULL;
        reply_error(c, 409, err_str(err));
        return false;
    }
    c->upload_got = 0;
    return true;
}

/* ---- commands and the Assistant ---- */

static void api_run(struct conn *c, const struct request *r)
{
    if (!r->s->admin) {
        reply_error(c, 403, "Only administrators can run commands");
        return;
    }
    char line[1024];
    arg(r, "cmd", line, sizeof(line));
    struct shell *sh = session_shell(r->s);
    char *text = NULL;
    int status = sh ? shell_capture(sh, line, &text) : E_NOMEM;
    struct buf b = {0};
    buf_fmt(&b, "{\"status\":%d,\"cwd\":", status);
    buf_json(&b, sh ? sh_get(sh, "PWD") : "");
    buf_str(&b, ",\"out\":");
    buf_json(&b, text ? text : "");
    buf_str(&b, "}");
    kfree(text);
    reply_json(c, &b);
}

static void api_chat(struct conn *c, const struct request *r, const char *what)
{
    const struct assistant_service *a = assistant();
    if (!may_control(r->s)) {
        reply_error(c, 403, "The Assistant answers the person signed in on the computer");
        return;
    }
    if (!a || !a->remote_send) {
        reply_error(c, 503, "The Assistant is off or not installed on the computer");
        return;
    }
    if (!strcmp(what, "ask")) {
        char q[2048];
        arg(r, "q", q, sizeof(q));
        if (!q[0] || !a->remote_send(q)) {
            reply_error(c, 409, "The Assistant is busy or has no model yet");
            return;
        }
    } else if (!strcmp(what, "approve")) {
        a->remote_approve(arg_number(r, "allow", 0) != 0);
    }
    static char text[6000];
    char label[160];
    int state = a->remote_state(text, sizeof(text), label, sizeof(label));
    struct buf b = {0};
    buf_fmt(&b, "{\"state\":%d,\"label\":", state);
    buf_json(&b, label);
    buf_str(&b, ",\"text\":");
    buf_json(&b, text);
    buf_str(&b, "}");
    reply_json(c, &b);
}

/* ---- the screen ---- */

/* the screen at 1/scale, in a fresh buffer */
static uint32_t *grab(int scale, int *w, int *h)
{
    struct rect r = wm_screen_rect(0);
    struct canvas cv;
    if (!wm_capture(r, &cv))
        return NULL;
    *w = cv.w / scale;
    *h = cv.h / scale;
    uint32_t *px = kmalloc((size_t)*w * (size_t)*h * 4);
    if (px) {
        for (int y = 0; y < *h; y++)
            for (int x = 0; x < *w; x++) {
                if (scale == 1) {
                    px[y * *w + x] = cv.px[y * cv.stride + x] & 0xffffff;
                    continue;
                }
                uint32_t rr = 0, gg = 0, bb = 0;
                for (int dy = 0; dy < scale; dy++)
                    for (int dx = 0; dx < scale; dx++) {
                        uint32_t p = cv.px[(y * scale + dy) * cv.stride + x * scale + dx];
                        rr += p >> 16 & 0xff, gg += p >> 8 & 0xff, bb += p & 0xff;
                    }
                int n = scale * scale;
                px[y * *w + x] = (rr / (uint32_t)n) << 16 | (gg / (uint32_t)n) << 8 | bb / (uint32_t)n;
            }
    }
    canvas_free(&cv);
    return px;
}

/* sends what changed since the last frame of this session as a PNG of that rectangle; false: nothing changed
 */
static bool send_frame(struct conn *c, struct session *s, int scale, bool full)
{
    int w, h;
    uint32_t *px = grab(scale, &w, &h);
    if (!px) {
        reply_error(c, 503, "No screen");
        return true;
    }
    if (full || !s->prev || s->pw != w || s->ph != h || s->scale != scale) {
        kfree(s->prev);
        s->prev = NULL;
    }
    int x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (s->prev) {
        x0 = w, y0 = h, x1 = 0, y1 = 0;
        for (int y = 0; y < h; y++) {
            const uint32_t *a = px + y * w, *b = s->prev + y * w;
            if (!memcmp(a, b, (size_t)w * 4))
                continue;
            int l = 0, rr = w - 1;
            while (a[l] == b[l])
                l++;
            while (a[rr] == b[rr])
                rr--;
            x0 = MIN(x0, l), x1 = MAX(x1, rr + 1), y0 = MIN(y0, y), y1 = MAX(y1, y + 1);
        }
        if (x1 <= x0) {
            kfree(px);
            return false;
        }
    }
    uint8_t *png;
    size_t len;
    int err = png_encode(px + y0 * w + x0, x1 - x0, y1 - y0, w, &png, &len);
    kfree(s->prev);
    s->prev = px;
    s->pw = w, s->ph = h, s->scale = scale;
    if (err) {
        reply_error(c, 503, err_str(err));
        return true;
    }
    char extra[160];
    ksnprintf(extra, sizeof(extra), "X-Rect: %d %d %d %d %d %d\r\nAccess-Control-Expose-Headers: X-Rect\r\n",
              x0, y0, x1 - x0, y1 - y0, w, h);
    reply(c, 200, "image/png", png, len, extra);
    kfree(png);
    return true;
}

static void api_frame(struct conn *c, const struct request *r)
{
    if (!may_control(r->s)) {
        reply_error(c, 403,
                    "Only the person signed in on the computer (or an administrator) sees its screen");
        return;
    }
    int scale = (int)CLAMP(arg_number(r, "scale", 1), 1, 4);
    if (send_frame(c, r->s, scale, arg_number(r, "full", 0) != 0))
        return;
    c->frame_session = (int)(r->s - rs.sessions); /* nothing new: answered when the screen changes */
    c->frame_scale = scale;
    c->frame_since = c->frame_checked = hal_ticks_ms();
}

struct key_name {
    const char *name;
    int key;
};

static int key_code(const char *name)
{
    static const struct key_name keys[] = {
        {"Enter", KEY_ENTER},       {"Backspace", KEY_BACKSPACE}, {"Tab", KEY_TAB},
        {"Escape", KEY_ESC},        {"ArrowUp", KEY_UP},          {"ArrowDown", KEY_DOWN},
        {"ArrowLeft", KEY_LEFT},    {"ArrowRight", KEY_RIGHT},    {"Home", KEY_HOME},
        {"End", KEY_END},           {"PageUp", KEY_PGUP},         {"PageDown", KEY_PGDN},
        {"Insert", KEY_INSERT},     {"Delete", KEY_DELETE},       {"Meta", KEY_SUPER},
        {"PrintScreen", KEY_PRINT},
    };
    for (size_t i = 0; i < ARRAY_SIZE(keys); i++)
        if (!strcmp(name, keys[i].name))
            return keys[i].key;
    if (name[0] == 'F' && name[1] >= '1' && name[1] <= '9') {
        long n = str_to_long(name + 1, NULL, 10);
        if (n >= 1 && n <= 12)
            return KEY_F1 + (int)n - 1;
    }
    return 0;
}

/* the next code point of UTF-8 text */
static uint32_t next_cp(const char **p)
{
    const unsigned char *s = (const unsigned char *)*p;
    uint32_t cp = *s++;
    int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : cp >= 0xc0 ? 1 : 0;
    if (more)
        cp &= 0x3fu >> more;
    while (more-- && (*s & 0xc0) == 0x80)
        cp = cp << 6 | (*s++ & 0x3f);
    *p = (const char *)s;
    return cp;
}

static void api_input(struct conn *c, const struct request *r)
{
    struct session *s = r->s;
    if (!may_control(s)) {
        reply_error(c, 403, "Only the person signed in on the computer (or an administrator) controls it");
        return;
    }
    char type[12];
    arg(r, "t", type, sizeof(type));
    struct rect scr = wm_screen_rect(0);
    int x = (int)CLAMP(arg_number(r, "x", 0), 0, scr.w - 1) + scr.x,
        y = (int)CLAMP(arg_number(r, "y", 0), 0, scr.h - 1) + scr.y;
    unsigned button = 1u << CLAMP(arg_number(r, "b", 0), 0, 2);
    int mods = (int)arg_number(r, "m", 0);
    int mod_bits = (mods & 1 ? KEY_MOD_SHIFT : 0) | (mods & 2 ? KEY_MOD_CTRL : 0) |
                   (mods & 4 ? KEY_MOD_ALT : 0) | (mods & 8 ? KEY_MOD_SUPER : 0);
    if (!strcmp(type, "move") || !strcmp(type, "down") || !strcmp(type, "up") || !strcmp(type, "wheel")) {
        if (!strcmp(type, "down"))
            s->buttons |= button;
        else if (!strcmp(type, "up"))
            s->buttons &= ~button;
        struct pointer_event ev = {.placed = true, .x = x, .y = y, .buttons = s->buttons};
        if (!strcmp(type, "wheel"))
            ev.wheel = (int)CLAMP(arg_number(r, "d", 0), -20, 20);
        wm_pointer(&ev);
    } else if (!strcmp(type, "key")) {
        char name[24];
        arg(r, "k", name, sizeof(name));
        /* as the keyboard driver makes them: Ctrl+letter is a control code, Shift only shows on Tab */
        int key = key_code(name);
        if (!key && name[0] && !name[1] && (unsigned char)name[0] >= 0x20 && (unsigned char)name[0] < 0x7f)
            key = (unsigned char)name[0];
        if (key >= KEY_UP && key != KEY_SUPER) {
            key |= mod_bits;
        } else if (key && key != KEY_SUPER) {
            char ch = (char)key;
            if ((mod_bits & KEY_MOD_CTRL) && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                                              ch == '[' || ch == ']' || ch == '\\'))
                key = KEY_CTRL(ch);
            else if ((mod_bits & KEY_MOD_CTRL) &&
                     (key == KEY_BACKSPACE || key == KEY_TAB || key == ' ' || key == ',' || key == '.'))
                key |= KEY_MOD_CTRL;
            key |= mod_bits & (KEY_MOD_ALT | KEY_MOD_SUPER);
            if (ch == KEY_TAB && (mod_bits & KEY_MOD_SHIFT))
                key |= KEY_MOD_SHIFT;
        }
        if (key)
            gui_key_inject(key);
    } else if (!strcmp(type, "text")) {
        char text[512];
        arg(r, "s", text, sizeof(text));
        for (const char *p = text; *p;) {
            uint32_t cp = next_cp(&p);
            if (cp == '\n' || cp == '\r')
                gui_key_inject(KEY_ENTER);
            else if (cp >= 0x20 && cp < 0x10000)
                gui_key_inject(KEY_TEXT_CHAR(cp, cp < 0x80 ? cp : 0));
        }
    } else {
        reply_error(c, 400, "Unknown input");
        return;
    }
    reply(c, 204, "text/plain", "", 0, NULL);
}

static void api_action(struct conn *c, const struct request *r)
{
    char what[16], text[256];
    arg(r, "a", what, sizeof(what));
    if (!may_control(r->s)) {
        reply_error(c, 403, "Only the person signed in on the computer (or an administrator) can do this");
        return;
    }
    if (!strcmp(what, "lock")) {
        gui_lock();
    } else if (!strcmp(what, "note")) {
        arg(r, "text", text, sizeof(text));
        gui_notify("Message from your phone", text[0] ? text : "(empty)");
    } else {
        reply_error(c, 400, "Unknown action");
        return;
    }
    struct buf b = {0};
    buf_str(&b, "{\"ok\":true}");
    reply_json(c, &b);
}

/* ---- dispatch ---- */

static void serve_page(struct conn *c)
{
    char *data;
    size_t size;
    if (vfs_read_all(PAGE, &data, &size)) {
        reply_error(c, 404, "The page is missing from /system/remote");
        return;
    }
    reply(c, 200, "text/html; charset=utf-8", data, size,
          "Content-Security-Policy: default-src 'self' 'unsafe-inline' blob: data:; frame-ancestors "
          "'none'\r\n");
    kfree(data);
}

static bool parse_line(struct conn *c, struct request *r)
{
    const char *sp = strchr(c->in, ' ');
    if (!sp || sp - c->in >= (long)sizeof(r->method))
        return false;
    memcpy(r->method, c->in, (size_t)(sp - c->in));
    r->method[sp - c->in] = 0;
    const char *target = sp + 1, *end = strchr(target, ' ');
    if (!end)
        return false;
    const char *q = memchr(target, '?', (size_t)(end - target));
    size_t plen = (size_t)((q ? q : end) - target);
    if (plen >= sizeof(r->path))
        return false;
    memcpy(r->path, target, plen);
    r->path[plen] = 0;
    r->query = q ? q + 1 : "";
    r->query_len = q ? (size_t)(end - q - 1) : 0;
    return true;
}

static void handle(struct conn *c)
{
    struct request r = {0};
    if (!parse_line(c, &r)) {
        c->close_after = true;
        reply_error(c, 400, "Bad request");
        return;
    }
    r.body = c->in + c->head_len;
    r.body_len = c->upload ? 0 : c->body_len;
    bool get = !strcmp(r.method, "GET"), post = !strcmp(r.method, "POST");
    if (get && (!strcmp(r.path, "/") || !strcmp(r.path, "/index.html"))) {
        serve_page(c);
        return;
    }
    if (post && !strcmp(r.path, "/api/login")) {
        api_login(c, &r);
        return;
    }
    r.s = session_of(c);
    if (!r.s) {
        reply_error(c, 401, "Sign in first");
        return;
    }
    if (c->upload) { /* the body is all in the file */
        vfs_close(c->upload);
        c->upload = NULL;
        struct buf b = {0};
        buf_str(&b, "{\"ok\":true}");
        reply_json(c, &b);
        return;
    }
    if (get && !strcmp(r.path, "/api/me"))
        api_me(c, r.s);
    else if (post && !strcmp(r.path, "/api/logout")) {
        session_end(r.s);
        reply(c, 204, "text/plain", "", 0, "Set-Cookie: sid=; Path=/; Max-Age=0\r\n");
    } else if (get && !strcmp(r.path, "/api/list"))
        api_list(c, &r);
    else if (get && !strcmp(r.path, "/api/file"))
        api_file(c, &r);
    else if (post && !strcmp(r.path, "/api/mkdir"))
        api_action_file(c, &r, "mkdir");
    else if (post && !strcmp(r.path, "/api/trash"))
        api_action_file(c, &r, "trash");
    else if (post && !strcmp(r.path, "/api/rename"))
        api_action_file(c, &r, "rename");
    else if (post && !strcmp(r.path, "/api/open"))
        api_action_file(c, &r, "open");
    else if (post && !strcmp(r.path, "/api/run"))
        api_run(c, &r);
    else if (get && !strcmp(r.path, "/api/chat"))
        api_chat(c, &r, "state");
    else if (post && !strcmp(r.path, "/api/ask"))
        api_chat(c, &r, "ask");
    else if (post && !strcmp(r.path, "/api/approve"))
        api_chat(c, &r, "approve");
    else if (get && !strcmp(r.path, "/api/frame"))
        api_frame(c, &r);
    else if (post && !strcmp(r.path, "/api/input"))
        api_input(c, &r);
    else if (post && !strcmp(r.path, "/api/action"))
        api_action(c, &r);
    else
        reply_error(c, 404, "No such page");
}

/* the headers are in: how much body follows, and whether it goes straight to a file */
static bool headers_done(struct conn *c)
{
    char v[32];
    c->body_len = header(c, "Content-Length", v, sizeof(v)) ? (size_t)str_to_long(v, NULL, 10) : 0;
    c->close_after = header(c, "Connection", v, sizeof(v)) && !str_casecmp(v, "close");
    if (str_starts(c->in, "POST /api/upload")) {
        struct request r = {0};
        parse_line(c, &r);
        r.s = session_of(c);
        if (!r.s) {
            reply_error(c, 401, "Sign in first");
            return false;
        }
        return upload_begin(c, &r);
    }
    if (c->body_len > BODY_MAX) {
        reply_error(c, 413, "Too big");
        return false;
    }
    return true;
}

static void conn_read(struct conn *c)
{
    for (int rounds = 0; rounds < 16; rounds++) {
        if (c->out.n > c->out_sent || c->send_file || c->frame_session >= 0)
            return; /* one answer at a time */
        if (c->upload) {
            char tmp[CHUNK];
            size_t want = MIN(sizeof(tmp), c->body_len - c->upload_got);
            /* what came with the headers first */
            size_t have = c->in_len - c->head_len;
            if (have) {
                size_t n = MIN(have, c->body_len - c->upload_got);
                vfs_write(c->upload, c->in + c->head_len, n);
                c->upload_got += n;
                c->in_len = c->head_len;
            }
            long n = c->upload_got < c->body_len ? net_recv(c->sock, tmp, want) : 0;
            if (n > 0) {
                if (vfs_write(c->upload, tmp, (size_t)n) != n) {
                    vfs_close(c->upload);
                    vfs_unlink(c->upload_path);
                    c->upload = NULL;
                    c->close_after = true;
                    reply_error(c, 507, "The disk is full");
                    return;
                }
                c->upload_got += (size_t)n;
                c->last = hal_ticks_ms();
            } else if (n < 0 && n != E_AGAIN) {
                conn_close(c);
                return;
            }
            if (c->upload_got < c->body_len)
                return;
            c->close_after = true; /* simplest: one upload per connection */
            handle(c);
            return;
        }
        if (c->head_len && c->in_len >= c->head_len + c->body_len) {
            char keep = c->in[c->head_len + c->body_len];
            c->in[c->head_len + c->body_len] = 0;
            handle(c);
            /* a following request on the same connection moves up */
            size_t used = c->head_len + c->body_len;
            c->in[used] = keep;
            memmove(c->in, c->in + used, c->in_len - used + 1);
            c->in_len -= used;
            c->head_len = c->body_len = 0;
            continue;
        }
        if (c->in_cap - c->in_len < 4096) {
            size_t cap = MIN(MAX(c->in_cap * 2, (size_t)8192), (size_t)HEAD_MAX + BODY_MAX + 1);
            if (cap <= c->in_cap) {
                conn_close(c);
                return;
            }
            char *in = kmalloc(cap);
            if (!in) {
                conn_close(c);
                return;
            }
            if (c->in)
                memcpy(in, c->in, c->in_len + 1);
            kfree(c->in);
            c->in = in;
            c->in_cap = cap;
        }
        long n = net_recv(c->sock, c->in + c->in_len, c->in_cap - c->in_len - 1);
        if (n == E_AGAIN || n == 0) {
            if (n == 0 && !net_readable(c->sock) && !net_connected(c->sock))
                conn_close(c);
            return;
        }
        if (n < 0) {
            conn_close(c);
            return;
        }
        c->in_len += (size_t)n;
        c->in[c->in_len] = 0;
        c->last = hal_ticks_ms();
        if (!c->head_len) {
            char *end = strstr(c->in, "\r\n\r\n");
            if (!end) {
                if (c->in_len > HEAD_MAX)
                    conn_close(c);
                continue;
            }
            c->head_len = (size_t)(end + 4 - c->in);
            if (!headers_done(c)) {
                c->close_after = true;
                c->in_len = c->head_len = c->body_len = 0;
                return;
            }
        }
    }
}

static void conn_write(struct conn *c)
{
    for (int rounds = 0; rounds < 64; rounds++) {
        if (c->out_sent == c->out.n && c->send_file) {
            c->out.n = c->out_sent = 0;
            buf_reserve(&c->out, CHUNK);
            long n = c->out.failed ? -1 : vfs_read(c->send_file, c->out.p, CHUNK);
            if (n <= 0) {
                vfs_close(c->send_file);
                c->send_file = NULL;
                if (n < 0)
                    c->close_after = true;
            } else {
                c->out.n = (size_t)n;
            }
        }
        if (c->out_sent == c->out.n) {
            if (c->out.n) {
                c->out.n = c->out_sent = 0;
                if (c->close_after) {
                    net_shutdown(c->sock);
                    c->closing = true;
                    c->last = hal_ticks_ms();
                }
            }
            return;
        }
        long n = net_send(c->sock, c->out.p + c->out_sent, c->out.n - c->out_sent);
        if (n == E_AGAIN || n == 0)
            return;
        if (n < 0) {
            conn_close(c);
            return;
        }
        c->out_sent += (size_t)n;
        c->last = hal_ticks_ms();
    }
}

static void accept_new(void)
{
    for (;;) {
        uint32_t ip;
        uint16_t port;
        int s = net_accept(rs.listener, &ip, &port);
        if (s < 0)
            return;
        struct conn *c = NULL;
        for (int i = 0; i < CONNS && !c; i++)
            if (rs.conns[i].sock < 0)
                c = &rs.conns[i];
        if (!c) { /* full: the one quiet the longest makes room */
            for (int i = 0; i < CONNS; i++)
                if (rs.conns[i].frame_session < 0 && (!c || rs.conns[i].last < c->last))
                    c = &rs.conns[i];
            if (!c) {
                net_close(s);
                continue;
            }
            conn_close(c);
        }
        *c = (struct conn){.sock = s, .ip = ip, .last = hal_ticks_ms(), .frame_session = -1};
    }
}

static void tick(void)
{
    static bool loaded;
    if (!loaded) {
        loaded = true;
        load_settings();
    }
    if (!rs.on)
        return;
    if (rs.listener < 0) {
        static uint64_t tried;
        if (hal_ticks_ms() - tried < 5000)
            return;
        tried = hal_ticks_ms();
        if (start_server())
            return;
    }
    net_poll();
    accept_new();
    uint64_t now = hal_ticks_ms();
    for (int i = 0; i < CONNS; i++) {
        struct conn *c = &rs.conns[i];
        if (c->sock < 0)
            continue;
        if (c->closing) { /* what still comes is read and dropped: unread data would turn the close into a
                             reset */
            char tmp[512];
            long n = net_recv(c->sock, tmp, sizeof(tmp));
            if ((n < 0 && n != E_AGAIN) || (n == 0 && !net_connected(c->sock)) || now - c->last > 3000)
                conn_close(c);
            continue;
        }
        if (c->frame_session >= 0 && now - c->frame_checked >= 80) { /* looking costs a copy of the screen */
            c->frame_checked = now;
            struct session *s = &rs.sessions[c->frame_session];
            if (!s->used) {
                c->frame_session = -1;
                reply_error(c, 401, "Signed out");
            } else if (send_frame(c, s, c->frame_scale, false)) {
                c->frame_session = -1;
            } else if (now - c->frame_since > FRAME_WAIT_MS) {
                c->frame_session = -1;
                reply(c, 204, "text/plain", "", 0, NULL);
            }
        }
        conn_write(c);
        if (c->sock >= 0)
            conn_read(c);
        if (c->sock >= 0)
            conn_write(c);
        if (c->sock >= 0 && c->frame_session < 0 && !c->upload && now - c->last > IDLE_MS)
            conn_close(c);
    }
    static uint64_t last_paint;
    if (rs.win && now - last_paint > 1000) {
        last_paint = now;
        invalidate();
    }
}

/* ---- the app ---- */

static void frame(struct ui *ui, void *data)
{
    UNUSED(data);
    int W = ui->win->surface.w, x = 24, w = W - 48, y = 20;
    if (ui->e && ui->e->type == EV_TIMER)
        ui->consumed = true;
    if (ui->c)
        gfx_icon(ui->c, x, y, ICON_MONITOR, 48);
    ui_label(ui, (struct rect){x + 64, y + 2, w - 64, 26}, "Remote Access", &font_title, style.text,
             ALIGN_LEFT);
    ui_label(ui, (struct rect){x + 64, y + 28, w - 64, 18},
             "Use this computer from a phone or another device", &font_small, style.secondary, ALIGN_LEFT);
    y += 72;
    struct rect g = ui_group(ui, x, y, w, 2, 40);
    ui_group_label(ui, (struct rect){g.x, g.y, g.w, 40}, "Remote Access", NULL, false);
    bool on = rs.on;
    if (ui_switch(ui, (struct rect){g.x + g.w - 58, g.y + 9, 42, 22}, &on))
        set_on(on);
    char addr[64], port[16];
    address(addr, sizeof(addr));
    ksnprintf(port, sizeof(port), "%d", rs.port);
    ui_group_label(ui, (struct rect){g.x, g.y + 40, g.w, 40}, "Port", port, true);
    y = g.y + g.h + 18;
    if (rs.on) {
        bool ok = rs.listener >= 0;
        ui_label(ui, (struct rect){x, y, w, 18},
                 ok ? "On the phone, open this address in the browser:" : rs.error, &font_small,
                 ok ? style.secondary : RGB(255, 59, 48), ALIGN_LEFT);
        if (ok)
            ui_label(ui, (struct rect){x, y + 22, w, 30}, addr, &font_title, style.accent, ALIGN_LEFT);
        ui_wrap_text(
            ui->c, (struct rect){x, y + 58, w, 40}, &font_small,
            "Sign in with an account of this computer and its password. The phone must be on the same "
            "network.",
            style.tertiary);
        y += 104;
        ui_label(ui, (struct rect){x, y, w, 18}, "Signed in", &font_small, style.secondary, ALIGN_LEFT);
        y += 24;
        int n = 0;
        for (int i = 0; i < SESSIONS; i++)
            n += rs.sessions[i].used;
        if (!n) {
            ui_label(ui, (struct rect){x, y, w, 20}, "Nobody yet", &font_sans, style.tertiary, ALIGN_LEFT);
            return;
        }
        struct rect list = ui_group(ui, x, y, w, n, 44);
        int row = 0;
        for (int i = 0; i < SESSIONS; i++) {
            struct session *s = &rs.sessions[i];
            if (!s->used)
                continue;
            struct rect rr = {list.x, list.y + row * 44, list.w, 44};
            char from[48], detail[96];
            net_format_ip(s->ip, from, sizeof(from));
            unsigned mins = (unsigned)((hal_ticks_ms() - s->last) / 60000);
            ksnprintf(detail, sizeof(detail), "%s, %s  -  %s", s->device, from, mins ? "a while ago" : "now");
            ui_group_label(ui, rr, s->user, detail, ++row == n);
            if (ui_button(ui, (struct rect){rr.x + rr.w - 220, rr.y + 8, 100, 28}, "Disconnect"))
                session_end(s);
        }
    } else {
        ui_wrap_text(
            ui->c, (struct rect){x, y, w, 60}, &font_small,
            "When it is on, a phone on the same network can open a page of this computer: its files, the "
            "terminal, the Assistant and the screen with the mouse and keyboard.",
            style.secondary);
    }
}

static struct ui_state ui_st;

static void paint(struct window *w, struct canvas *c)
{
    ui_run(w, &ui_st, c, NULL, frame, NULL);
}

static void event(struct window *w, struct gui_event *e)
{
    ui_run(w, &ui_st, NULL, e, frame, NULL);
}

static void destroy(struct window *w)
{
    if (rs.win == w)
        rs.win = NULL;
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    if (rs.win && wm_window_alive(rs.win)) {
        wm_show(rs.win);
        return;
    }
    load_settings();
    rs.win = wm_open("Remote Access", ICON_MONITOR, 560, 520, &ops, NULL, 0);
    if (rs.win)
        wm_set_timer(rs.win, 1000);
}

COMMAND(remote, NULL, "network", "remote [on|off|port <number>|status]",
        "use this computer from a phone's browser on the same network")
{
    load_settings();
    const char *sub = argc > 1 ? argv[1] : "status";
    if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
        int err = set_on(sub[1] == 'n');
        if (err)
            return sh_error(sh, "remote", "%s", rs.error);
    } else if (!strcmp(sub, "port") && argc > 2) {
        long port = str_to_long(argv[2], NULL, 10);
        if (port < 1 || port > 65535)
            return sh_error(sh, "remote", "%s: not a port", argv[2]);
        rs.port = (int)port;
        app_state_set_number(APP, "port", port);
        if (rs.listener >= 0) {
            stop_server();
            start_server();
        }
    } else if (strcmp(sub, "status")) {
        return sh_error(sh, "remote", "usage: remote [on|off|port <number>|status]");
    }
    char addr[64];
    address(addr, sizeof(addr));
    if (!rs.on)
        sh_printf(sh, "Remote Access is off (port %d)\n", rs.port);
    else if (rs.listener < 0)
        sh_printf(sh, "Remote Access is on, not listening yet%s%s\n", rs.error[0] ? ": " : "", rs.error);
    else
        sh_printf(sh, "Remote Access is on: %s\n", addr);
    for (int i = 0; i < SESSIONS; i++)
        if (rs.sessions[i].used) {
            char from[48];
            net_format_ip(rs.sessions[i].ip, from, sizeof(from));
            sh_printf(sh, "  %s from %s (%s)\n", rs.sessions[i].user, from, rs.sessions[i].device);
        }
    return 0;
}

static const struct command *const commands[] = {&cmddef_remote};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL,
                                      NULL};
static const struct gui_app remote_app = {.name = "Remote Access",
                                          .description = "Use this computer from a phone or another device",
                                          .icon = ICON_MONITOR,
                                          .launch = launch};
GUI_APP_FULL(&remote_app, tick, &ext);
