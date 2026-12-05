#include <stdarg.h>
#include <synth/codepage.h>
#include <synth/command.h>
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
#include <synth/tls.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "../internal.h"
#include "mail/conn.h"
#include "mail/mime.h"

/* Mail: one account read with IMAP and written with SMTP, over TLS (or STARTTLS, or plain for a server on the local
   network). The newest messages of a folder are kept in ~/Mail/<folder>/<uid>.eml with an index of who, what and
   when, so the window and `mail list` work without the network; `mail sync` and "Get Mail" bring the folder up to
   date (new messages in, flags and deletions from other devices out). The account is ~/Mail/account.conf; for the
   big providers the servers are known from the address. */

#define KEEP 60 /* newest messages of a folder kept */
#define MAX_MSGS 200
#define MAX_FOLDERS 24
#define MSG_MAX (8 * 1024 * 1024)
#define TEXT_MAX (256 * 1024)

struct account {
    char address[96], name[64], user[96], password[128];
    char imap[96], smtp[96];
    uint16_t imap_port, smtp_port;
    uint8_t imap_sec, smtp_sec;
    bool insecure; /* certificates not checked (a test server) */
};

struct msg {
    uint32_t uid, date;
    bool seen;
    char from[64], subject[128];
};

struct folder {
    char name[64];
    struct msg list[MAX_MSGS];
    int count;
};

static struct account acct;
static bool acct_loaded;
static char sent_folder[64]; /* the server's folder for sent mail (LIST \Sent), "" when it has none */

static int read_folders(char names[][64], int max);

/* the Sent folder kept only here, for a server without one */
static bool local_only(const char *folder)
{
    return !strcmp(folder, "Sent") && !sent_folder[0];
}

/* ---- files ---- */

static void mail_dir(const char *folder, char *out, size_t cap)
{
    char base[PATH_MAX_LEN], safe[64];
    path_join(user_home(), "Mail", base, sizeof(base));
    if (!folder) {
        str_copy(out, base, cap);
        return;
    }
    size_t i = 0;
    for (; folder[i] && i + 1 < sizeof(safe); i++)
        safe[i] = folder[i] == '/' || folder[i] == '\\' ? '.' : folder[i];
    safe[i] = 0;
    path_join(base, safe, out, cap);
}

static void msg_path(const char *folder, uint32_t uid, char *out, size_t cap)
{
    char d[PATH_MAX_LEN], f[20];
    mail_dir(folder, d, sizeof(d));
    ksnprintf(f, sizeof(f), "%u.eml", uid);
    path_join(d, f, out, cap);
}

static const char *const sec_names[] = {"tls", "starttls", "none"};

static bool account_load(void)
{
    char path[PATH_MAX_LEN], d[PATH_MAX_LEN], *data;
    mail_dir(NULL, d, sizeof(d));
    path_join(d, "account.conf", path, sizeof(path));
    memset(&acct, 0, sizeof(acct));
    acct_loaded = false;
    if (vfs_read_all(path, &data, NULL))
        return false;
    for (char *line = data; line && *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = 0;
            char *k = str_trim(line), *v = str_trim(eq + 1);
            if (!strcmp(k, "address")) str_copy(acct.address, v, sizeof(acct.address));
            else if (!strcmp(k, "name")) str_copy(acct.name, v, sizeof(acct.name));
            else if (!strcmp(k, "user")) str_copy(acct.user, v, sizeof(acct.user));
            else if (!strcmp(k, "password")) str_copy(acct.password, v, sizeof(acct.password));
            else if (!strcmp(k, "imap")) str_copy(acct.imap, v, sizeof(acct.imap));
            else if (!strcmp(k, "smtp")) str_copy(acct.smtp, v, sizeof(acct.smtp));
            else if (!strcmp(k, "imap_port")) acct.imap_port = (uint16_t)str_to_long(v, NULL, 10);
            else if (!strcmp(k, "smtp_port")) acct.smtp_port = (uint16_t)str_to_long(v, NULL, 10);
            else if (!strcmp(k, "insecure")) acct.insecure = !strcmp(v, "yes");
            for (int i = 0; i < 3; i++) {
                if (!strcmp(k, "imap_security") && !strcmp(v, sec_names[i]))
                    acct.imap_sec = (uint8_t)i;
                if (!strcmp(k, "smtp_security") && !strcmp(v, sec_names[i]))
                    acct.smtp_sec = (uint8_t)i;
            }
        }
        line = next;
    }
    kfree(data);
    acct_loaded = acct.address[0] && acct.imap[0];
    char names[MAX_FOLDERS][64];
    read_folders(names, MAX_FOLDERS);
    return acct_loaded;
}

static int account_save(void)
{
    char path[PATH_MAX_LEN], d[PATH_MAX_LEN], text[1024];
    mail_dir(NULL, d, sizeof(d));
    vfs_mkdirs(d);
    path_join(d, "account.conf", path, sizeof(path));
    ksnprintf(text, sizeof(text),
              "address = %s\nname = %s\nuser = %s\npassword = %s\nimap = %s\nimap_port = %u\nimap_security = %s\n"
              "smtp = %s\nsmtp_port = %u\nsmtp_security = %s\ninsecure = %s\n",
              acct.address, acct.name, acct.user, acct.password, acct.imap, acct.imap_port,
              sec_names[acct.imap_sec], acct.smtp, acct.smtp_port, sec_names[acct.smtp_sec],
              acct.insecure ? "yes" : "no");
    return vfs_write_all(path, text, strlen(text));
}

/* the servers of the big providers; others are guessed as imap.<domain> and smtp.<domain> */
static void guess_servers(const char *address)
{
    static const struct {
        const char *domains, *imap, *smtp;
        uint16_t smtp_port;
    } known[] = {
        {"gmail.com googlemail.com", "imap.gmail.com", "smtp.gmail.com", 465},
        {"outlook.com hotmail.com live.com msn.com", "outlook.office365.com", "smtp.office365.com", 587},
        {"yahoo.com", "imap.mail.yahoo.com", "smtp.mail.yahoo.com", 465},
        {"icloud.com me.com mac.com", "imap.mail.me.com", "smtp.mail.me.com", 587},
        {"yandex.ru yandex.com ya.ru", "imap.yandex.ru", "smtp.yandex.ru", 465},
        {"mail.ru inbox.ru list.ru bk.ru", "imap.mail.ru", "smtp.mail.ru", 465},
        {"gmx.com gmx.net gmx.de", "imap.gmx.net", "mail.gmx.net", 587},
        {"proton.me protonmail.com", "127.0.0.1", "127.0.0.1", 1025}, /* Proton Mail Bridge */
        {"fastmail.com", "imap.fastmail.com", "smtp.fastmail.com", 465},
    };
    const char *at = strchr(address, '@');
    const char *domain = at ? at + 1 : address;
    acct.imap_port = 993;
    acct.imap_sec = SEC_TLS;
    for (size_t i = 0; i < ARRAY_SIZE(known); i++) {
        if (!str_in_list(domain, known[i].domains))
            continue;
        str_copy(acct.imap, known[i].imap, sizeof(acct.imap));
        str_copy(acct.smtp, known[i].smtp, sizeof(acct.smtp));
        acct.smtp_port = known[i].smtp_port;
        acct.smtp_sec = known[i].smtp_port == 465 ? SEC_TLS : SEC_STARTTLS;
        if (known[i].smtp_port == 1025) {
            acct.imap_port = 1143;
            acct.imap_sec = acct.smtp_sec = SEC_STARTTLS;
            acct.insecure = true;
        }
        return;
    }
    ksnprintf(acct.imap, sizeof(acct.imap), "imap.%s", domain);
    ksnprintf(acct.smtp, sizeof(acct.smtp), "smtp.%s", domain);
    acct.smtp_port = 465;
    acct.smtp_sec = SEC_TLS;
}

/* "host" or "host:port" into a server; the port says the security unless plain is asked for */
static void set_server(const char *spec, char *host, size_t cap, uint16_t *port, uint8_t *sec, bool plain)
{
    int scheme = -1; /* imaps:// and smtps:// say TLS, imap:// and smtp:// STARTTLS, whatever the port */
    if (str_starts(spec, "imaps://") || str_starts(spec, "smtps://"))
        scheme = SEC_TLS;
    else if (str_starts(spec, "imap://") || str_starts(spec, "smtp://"))
        scheme = SEC_STARTTLS;
    const char *slashes = strstr(spec, "://");
    if (slashes)
        spec = slashes + 3;
    str_copy(host, spec, cap);
    char *colon = strrchr(host, ':');
    if (colon) {
        *colon = 0;
        *port = (uint16_t)str_to_long(colon + 1, NULL, 10);
    }
    *sec = plain ? SEC_NONE : scheme >= 0 ? (uint8_t)scheme : (*port == 993 || *port == 465) ? SEC_TLS : SEC_STARTTLS;
}

/* ---- the index of a folder: "uid flags date\tfrom\tsubject" a line, newest last ---- */

static void index_load(struct folder *f, const char *name)
{
    char d[PATH_MAX_LEN], path[PATH_MAX_LEN], *data;
    str_copy(f->name, name, sizeof(f->name));
    f->count = 0;
    mail_dir(name, d, sizeof(d));
    path_join(d, "index", path, sizeof(path));
    if (vfs_read_all(path, &data, NULL))
        return;
    for (char *line = data; line && *line && f->count < MAX_MSGS;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        struct msg *m = &f->list[f->count];
        const char *p = line;
        m->uid = (uint32_t)str_to_long(p, &p, 10);
        while (*p == ' ')
            p++;
        m->seen = *p == 'S';
        while (*p && *p != ' ')
            p++;
        m->date = (uint32_t)str_to_long(p, &p, 10);
        char *tab = strchr(p, '\t'), *tab2 = tab ? strchr(tab + 1, '\t') : NULL;
        if (m->uid && tab && tab2) {
            *tab2 = 0;
            str_copy(m->from, tab + 1, sizeof(m->from));
            str_copy(m->subject, tab2 + 1, sizeof(m->subject));
            f->count++;
        }
        line = next;
    }
    kfree(data);
}

static void index_save(const struct folder *f)
{
    char d[PATH_MAX_LEN], path[PATH_MAX_LEN];
    mail_dir(f->name, d, sizeof(d));
    vfs_mkdirs(d);
    path_join(d, "index", path, sizeof(path));
    size_t cap = (size_t)f->count * 220 + 1, n = 0;
    char *text = kmalloc(cap);
    if (!text)
        return;
    text[0] = 0;
    for (int i = 0; i < f->count; i++) {
        const struct msg *m = &f->list[i];
        n += (size_t)ksnprintf(text + n, cap - n, "%u %s %u\t%s\t%s\n", m->uid, m->seen ? "S" : "-", m->date, m->from,
                               m->subject);
    }
    vfs_write_all(path, text, n);
    kfree(text);
}

/* who, what and when of a message file, with tabs and line breaks out of the way */
static void describe(struct msg *m, const char *data, size_t len)
{
    char from[256];
    mime_header(data, len, "From", from, sizeof(from));
    mime_who(from, m->from, sizeof(m->from));
    if (!mime_header(data, len, "Subject", m->subject, sizeof(m->subject)) || !m->subject[0])
        str_copy(m->subject, "(no subject)", sizeof(m->subject));
    char date[96];
    m->date = mime_header(data, len, "Date", date, sizeof(date)) ? mime_date(date) : 0;
    for (char *p = m->from; *p; p++)
        if (*p == '\t' || *p == '\n' || *p == '\r')
            *p = ' ';
    for (char *p = m->subject; *p; p++)
        if (*p == '\t' || *p == '\n' || *p == '\r')
            *p = ' ';
}

/* ---- IMAP (RFC 9051, the parts every server has had since RFC 3501) ---- */

struct imap {
    struct conn c;
    int tag;
    char line[1024];
};

/* "a7 CMD..." and the lines up to its own answer; each untagged line goes to fn, literals with it */
static int imap_cmd(struct imap *s, void (*fn)(void *ctx, const char *line, const char *lit, size_t n), void *ctx,
                    const char *fmt, ...)
{
    char cmd[600];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    char tag[12];
    ksnprintf(tag, sizeof(tag), "a%d", ++s->tag);
    int err = conn_print(&s->c, "%s %s\r\n", tag, cmd);
    if (err)
        return err;
    size_t tl = strlen(tag);
    for (;;) {
        if ((err = conn_line(&s->c, s->line, sizeof(s->line))))
            return err;
        if (!strncmp(s->line, tag, tl) && s->line[tl] == ' ') {
            if (!str_ncasecmp(s->line + tl + 1, "OK", 2))
                return 0;
            ksnprintf(s->c.error, sizeof(s->c.error), "%s", s->line + tl + 1);
            return E_IO;
        }
        size_t ll = strlen(s->line);
        char *lit = NULL;
        size_t n = 0;
        if (ll > 2 && s->line[ll - 1] == '}') { /* a literal: {n} and then n bytes */
            char *open = strrchr(s->line, '{');
            n = open ? (size_t)str_to_long(open + 1, NULL, 10) : 0;
            if (n > MSG_MAX)
                return conn_fail(&s->c, E_RANGE, "message too big");
            lit = kmalloc(n + 1);
            if (!lit)
                return E_NOMEM;
            if ((err = conn_bytes(&s->c, lit, n))) {
                kfree(lit);
                return err;
            }
            lit[n] = 0;
            char head[512]; /* the rest of the response (") " or more items) after the literal */
            str_copy(head, s->line, sizeof(head));
            if ((err = conn_line(&s->c, s->line, sizeof(s->line)))) {
                kfree(lit);
                return err;
            }
            str_append(head, " ", sizeof(head));
            str_append(head, s->line, sizeof(head));
            if (fn)
                fn(ctx, head, lit, n);
            kfree(lit);
            continue;
        }
        if (fn)
            fn(ctx, s->line, NULL, 0);
    }
}

/* a quoted IMAP string */
static void quote(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    out[o++] = '"';
    for (; *in && o + 3 < cap; in++) {
        if (*in == '"' || *in == '\\')
            out[o++] = '\\';
        out[o++] = *in;
    }
    out[o++] = '"';
    out[o] = 0;
}

static int imap_open(struct imap *s)
{
    memset(s, 0, sizeof(*s));
    bool verify = !acct.insecure;
    int err = conn_open(&s->c, acct.imap, acct.imap_port, acct.imap_sec == SEC_TLS, verify);
    if (err)
        return err;
    if ((err = conn_line(&s->c, s->line, sizeof(s->line))))
        return err;
    if (str_ncasecmp(s->line, "* OK", 4) && str_ncasecmp(s->line, "* PREAUTH", 9))
        return conn_fail(&s->c, E_IO, "not an IMAP server");
    if (acct.imap_sec == SEC_STARTTLS) {
        if ((err = imap_cmd(s, NULL, NULL, "STARTTLS")) || (err = conn_secure(&s->c, acct.imap, verify)))
            return err;
    }
    char user[200], pass[260];
    quote(acct.user[0] ? acct.user : acct.address, user, sizeof(user));
    quote(acct.password, pass, sizeof(pass));
    if ((err = imap_cmd(s, NULL, NULL, "LOGIN %s %s", user, pass))) {
        if (!s->c.error[0] || strstr(s->c.error, "NO"))
            ksnprintf(s->c.error, sizeof(s->c.error), "the server did not accept the name or the password");
        return err;
    }
    return 0;
}

static void imap_close(struct imap *s)
{
    if (s->c.sock >= 0 && !s->c.error[0])
        imap_cmd(s, NULL, NULL, "LOGOUT");
    conn_close(&s->c);
}

struct uids {
    uint32_t *v;
    int n, cap;
};

static void on_search(void *ctx, const char *line, const char *lit, size_t n)
{
    UNUSED(lit);
    UNUSED(n);
    struct uids *u = ctx;
    if (str_ncasecmp(line, "* SEARCH", 8))
        return;
    for (const char *p = line + 8; *p;) {
        while (*p == ' ')
            p++;
        if (!is_digit(*p))
            break;
        uint32_t uid = (uint32_t)str_to_long(p, &p, 10);
        if (u->n == u->cap) {
            int cap = u->cap ? u->cap * 2 : 256;
            uint32_t *g = krealloc(u->v, (size_t)cap * sizeof(uint32_t));
            if (!g)
                return;
            u->v = g;
            u->cap = cap;
        }
        u->v[u->n++] = uid;
    }
}

/* "UID 12" and "\Seen" in a FETCH response */
static uint32_t fetch_uid(const char *line)
{
    const char *p = strstr(line, "UID ");
    return p ? (uint32_t)str_to_long(p + 4, NULL, 10) : 0;
}

struct sync_ctx {
    struct folder *f;
    int added;
};

static void on_flags(void *ctx, const char *line, const char *lit, size_t n)
{
    UNUSED(lit);
    UNUSED(n);
    struct sync_ctx *sc = ctx;
    uint32_t uid = fetch_uid(line);
    for (int i = 0; uid && i < sc->f->count; i++)
        if (sc->f->list[i].uid == uid)
            sc->f->list[i].seen = strstr(line, "\\Seen") != NULL;
}

static int by_uid(const void *a, const void *b)
{
    uint32_t x = ((const struct msg *)a)->uid, y = ((const struct msg *)b)->uid;
    return x < y ? -1 : x > y;
}

static void on_body(void *ctx, const char *line, const char *lit, size_t n)
{
    struct sync_ctx *sc = ctx;
    uint32_t uid = fetch_uid(line);
    if (!lit || !uid || sc->f->count >= MAX_MSGS)
        return;
    char path[PATH_MAX_LEN];
    msg_path(sc->f->name, uid, path, sizeof(path));
    vfs_write_all(path, lit, n);
    struct msg *m = &sc->f->list[sc->f->count++];
    memset(m, 0, sizeof(*m));
    m->uid = uid;
    m->seen = strstr(line, "\\Seen") != NULL;
    describe(m, lit, n);
    sc->added++;
}

static void sort_msgs(struct folder *f)
{
    for (int i = 1; i < f->count; i++) /* few, nearly in order: insertion */
        for (int j = i; j > 0 && by_uid(&f->list[j - 1], &f->list[j]) > 0; j--) {
            struct msg t = f->list[j];
            f->list[j] = f->list[j - 1];
            f->list[j - 1] = t;
        }
}

/* the folder brought up to date; *added = new messages; error text in err (cap 96) */
static int sync_folder(const char *name, int *added, char *err, size_t cap)
{
    *added = 0;
    err[0] = 0;
    if (!acct_loaded && !account_load()) {
        str_copy(err, "no mail account: mail setup ADDRESS PASSWORD", cap);
        return E_NOENT;
    }
    if (local_only(name))
        return 0;
    struct folder *f = kmalloc(sizeof(*f));
    struct imap *s = kmalloc(sizeof(*s));
    struct uids u = {0};
    int rc = E_NOMEM;
    if (!f || !s)
        goto out;
    index_load(f, name);
    char d[PATH_MAX_LEN], q[140];
    mail_dir(name, d, sizeof(d));
    vfs_mkdirs(d);
    if ((rc = imap_open(s)))
        goto fail;
    quote(name, q, sizeof(q));
    if ((rc = imap_cmd(s, NULL, NULL, "SELECT %s", q)) || (rc = imap_cmd(s, on_search, &u, "UID SEARCH ALL")))
        goto fail;
    int from = MAX(0, u.n - KEEP);
    /* gone from the server (or too old): out of the folder here too */
    int kept = 0;
    for (int i = 0; i < f->count; i++) {
        bool there = false;
        for (int k = from; k < u.n && !there; k++)
            there = u.v[k] == f->list[i].uid;
        if (there) {
            f->list[kept++] = f->list[i];
        } else {
            char path[PATH_MAX_LEN];
            msg_path(name, f->list[i].uid, path, sizeof(path));
            vfs_unlink(path);
        }
    }
    f->count = kept;
    if (f->count && (rc = imap_cmd(s, on_flags, &(struct sync_ctx){f, 0}, "UID FETCH %u:* (UID FLAGS)",
                                   f->list[0].uid)))
        goto fail;
    struct sync_ctx sc = {f, 0};
    for (int k = from; k < u.n; k++) {
        bool have = false;
        for (int i = 0; i < f->count && !have; i++)
            have = f->list[i].uid == u.v[k];
        if (!have && (rc = imap_cmd(s, on_body, &sc, "UID FETCH %u (UID FLAGS BODY.PEEK[])", u.v[k])))
            goto fail;
    }
    sort_msgs(f);
    index_save(f);
    *added = sc.added;
    imap_close(s);
    rc = 0;
    goto out;
fail:
    str_copy(err, s->c.error[0] ? s->c.error : err_str(rc), cap);
    conn_close(&s->c);
    if (f->count) /* what came before the failure is kept */
        index_save(f);
out:
    kfree(u.v);
    kfree(s);
    kfree(f);
    return rc;
}

static void on_list(void *ctx, const char *line, const char *lit, size_t n)
{
    UNUSED(n);
    struct folder *names = ctx; /* name[] of each used as a list of names */
    if (str_ncasecmp(line, "* LIST", 6) || strstr(line, "\\Noselect") || strstr(line, "\\NonExistent"))
        return;
    int *count = &names[0].count;
    if (*count >= MAX_FOLDERS)
        return;
    bool sent = strstr(line, "\\Sent") != NULL;
    char name[64];
    if (lit) {
        str_copy(name, lit, sizeof(name));
    } else {
        const char *end = line + strlen(line);
        const char *p = end;
        if (end > line && end[-1] == '"') {
            p = end - 1;
            while (p > line && !(p[-1] == '"' && (p - 1 == line || p[-2] != '\\')))
                p--;
            str_copy(name, p, MIN(sizeof(name), (size_t)(end - p)));
        } else {
            while (p > line && p[-1] != ' ')
                p--;
            str_copy(name, p, sizeof(name));
        }
    }
    if (sent || (!sent_folder[0] && !str_casecmp(name, "Sent")))
        str_copy(sent_folder, name, sizeof(sent_folder));
    str_copy(names[(*count)++].name, name, sizeof(names[0].name));
}

/* the folders of the account into ~/Mail/folders, a name a line */
static int sync_folders(char *err, size_t cap)
{
    struct imap *s = kmalloc(sizeof(*s));
    struct folder *names = kzalloc(sizeof(struct folder) * MAX_FOLDERS);
    int rc = E_NOMEM;
    sent_folder[0] = 0;
    if (s && names && !(rc = imap_open(s)) && !(rc = imap_cmd(s, on_list, names, "LIST \"\" \"*\""))) {
        char d[PATH_MAX_LEN], path[PATH_MAX_LEN], text[MAX_FOLDERS * 66];
        size_t n = 0;
        text[0] = 0;
        for (int i = 0; i < names[0].count; i++)
            n += (size_t)ksnprintf(text + n, sizeof(text) - n, "%s%s\n",
                                   !strcmp(names[i].name, sent_folder) ? "sent:" : "", names[i].name);
        mail_dir(NULL, d, sizeof(d));
        path_join(d, "folders", path, sizeof(path));
        vfs_write_all(path, text, n);
        imap_close(s);
    } else if (s) {
        str_copy(err, s->c.error[0] ? s->c.error : err_str(rc), cap);
        conn_close(&s->c);
    }
    kfree(names);
    kfree(s);
    return rc;
}

/* +FLAGS (\Seen) or +FLAGS (\Deleted) and EXPUNGE, on the server */
static int imap_flag(const char *folder, uint32_t uid, bool remove, char *err, size_t cap)
{
    struct imap *s = kmalloc(sizeof(*s));
    if (!s)
        return E_NOMEM;
    char q[140];
    quote(folder, q, sizeof(q));
    int rc = imap_open(s);
    if (!rc)
        rc = imap_cmd(s, NULL, NULL, "SELECT %s", q);
    if (!rc)
        rc = imap_cmd(s, NULL, NULL, "UID STORE %u +FLAGS (%s)", uid, remove ? "\\Deleted" : "\\Seen");
    if (!rc && remove)
        rc = imap_cmd(s, NULL, NULL, "EXPUNGE");
    if (rc) {
        str_copy(err, s->c.error[0] ? s->c.error : err_str(rc), cap);
        conn_close(&s->c);
    } else {
        imap_close(s);
    }
    kfree(s);
    return rc;
}

/* ---- SMTP (RFC 5321) ---- */

/* the reply code, after its continuation lines */
static int smtp_reply(struct conn *c, char *line, size_t cap)
{
    do {
        int err = conn_line(c, line, cap);
        if (err)
            return -1;
    } while (strlen(line) > 3 && line[3] == '-');
    return (int)str_to_long(line, NULL, 10);
}

static int smtp_expect(struct conn *c, int want, const char *what)
{
    char line[512];
    int code = smtp_reply(c, line, sizeof(line));
    if (code / 100 == want / 100)
        return 0;
    if (!c->error[0])
        ksnprintf(c->error, sizeof(c->error), "%s: %s", what, code < 0 ? "no answer" : line);
    return E_IO;
}

static bool is_ascii(const char *s)
{
    for (; *s; s++)
        if ((uint8_t)*s >= 0x80)
            return false;
    return true;
}

/* a header value as =?UTF-8?B?...?= when it is not plain ASCII */
static void encode_word(const char *in, char *out, size_t cap)
{
    if (is_ascii(in)) {
        str_copy(out, in, cap);
        return;
    }
    str_copy(out, "=?UTF-8?B?", cap);
    size_t o = strlen(out);
    o += b64_encode(in, strlen(in), out + o, cap - o - 3);
    str_append(out, "?=", cap);
}

/* the addresses of "a@b, Name <c@d>" one at a time */
static const char *next_address(const char *p, char *out, size_t cap)
{
    while (*p == ' ' || *p == ',' || *p == ';')
        p++;
    if (!*p)
        return NULL;
    const char *end = p;
    while (*end && *end != ',' && *end != ';')
        end++;
    char one[160];
    str_copy(one, p, MIN(sizeof(one), (size_t)(end - p) + 1));
    const char *lt = strchr(one, '<'), *gt = lt ? strchr(lt, '>') : NULL;
    if (lt && gt)
        str_copy(out, lt + 1, MIN(cap, (size_t)(gt - lt)));
    else
        str_copy(out, str_trim(one), cap);
    return end;
}

/* the message as sent, for the Sent folder */
static char *compose(const char *to, const char *subject, const char *body, size_t *len)
{
    struct rtc_time t;
    uint32_t now = time_now();
    time_to_rtc(now, &t);
    char date[64], subj[400], from[200], name[160];
    ksnprintf(date, sizeof(date), "%.3s, %02u %s %u %02u:%02u:%02u +0000",
              time_weekday_name(time_weekday(&t)), t.day, month_abbr[CLAMP(t.month, 1, 12) - 1], t.year, t.hour,
              t.minute, t.second);
    encode_word(subject, subj, sizeof(subj));
    encode_word(acct.name, name, sizeof(name));
    if (acct.name[0])
        ksnprintf(from, sizeof(from), "%s <%s>", name, acct.address);
    else
        str_copy(from, acct.address, sizeof(from));
    size_t cap = strlen(body) * 2 + 1200;
    char *m = kmalloc(cap);
    if (!m)
        return NULL;
    size_t n = (size_t)ksnprintf(m, cap,
                                 "From: %s\r\nTo: %s\r\nSubject: %s\r\nDate: %s\r\nMessage-ID: <%u.%u@synthos>\r\n"
                                 "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=utf-8\r\n"
                                 "Content-Transfer-Encoding: 8bit\r\nUser-Agent: SynthOS Mail\r\n\r\n",
                                 from, to, subj, date, now, (uint32_t)hal_ticks_ms());
    bool line_start = true;
    for (const char *p = body; *p && n + 4 < cap; p++) { /* LF -> CRLF, a dot at the start of a line doubled */
        if (line_start && *p == '.')
            m[n++] = '.';
        if (*p == '\n')
            m[n++] = '\r';
        m[n++] = *p;
        line_start = *p == '\n';
    }
    if (n && m[n - 1] != '\n') {
        m[n++] = '\r';
        m[n++] = '\n';
    }
    m[n] = 0;
    *len = n;
    return m;
}

/* the sent message into the server's Sent folder: APPEND with a literal the server first agrees to take */
static int imap_append(const char *folder, const char *data, size_t len)
{
    struct imap *s = kmalloc(sizeof(*s));
    if (!s)
        return E_NOMEM;
    char q[140];
    quote(folder, q, sizeof(q));
    int rc = imap_open(s);
    if (!rc)
        rc = conn_print(&s->c, "a%d APPEND %s (\\Seen) {%u}\r\n", ++s->tag, q, (unsigned)len);
    if (!rc && !(rc = conn_line(&s->c, s->line, sizeof(s->line))) && s->line[0] != '+')
        rc = E_IO;
    if (!rc)
        rc = conn_send(&s->c, data, len) ?: conn_print(&s->c, "\r\n");
    char tag[12];
    ksnprintf(tag, sizeof(tag), "a%d ", s->tag);
    while (!rc && !(rc = conn_line(&s->c, s->line, sizeof(s->line))) && strncmp(s->line, tag, strlen(tag)))
        ;
    if (!rc && str_ncasecmp(s->line + strlen(tag), "OK", 2))
        rc = E_IO;
    if (rc)
        conn_close(&s->c);
    else
        imap_close(s);
    kfree(s);
    return rc;
}

/* the folders of ~/Mail/folders (the Sent one marked "sent:") into names; INBOX when there is no list yet */
static int read_folders(char names[][64], int max)
{
    char d[PATH_MAX_LEN], path[PATH_MAX_LEN], *data;
    mail_dir(NULL, d, sizeof(d));
    path_join(d, "folders", path, sizeof(path));
    int n = 0;
    sent_folder[0] = 0;
    if (!vfs_read_all(path, &data, NULL)) {
        for (char *line = data; line && *line && n < max;) {
            char *next = strchr(line, '\n');
            if (next)
                *next++ = 0;
            if (str_starts(line, "sent:")) {
                line += 5;
                str_copy(sent_folder, line, sizeof(sent_folder));
            }
            if (*line)
                str_copy(names[n++], line, 64);
            line = next;
        }
        kfree(data);
    }
    bool inbox = false, local_sent = false;
    for (int i = 0; i < n; i++) {
        inbox |= !str_casecmp(names[i], "INBOX");
        local_sent |= !strcmp(names[i], "Sent");
    }
    if (!inbox && n < max) {
        memmove(names[1], names[0], (size_t)n * 64);
        str_copy(names[0], "INBOX", 64);
        n++;
    }
    if (!sent_folder[0] && !local_sent && n < max) /* sent mail kept here when the server has no folder for it */
        str_copy(names[n++], "Sent", 64);
    return n;
}

static void save_sent(const char *data, size_t len)
{
    char names[MAX_FOLDERS][64];
    read_folders(names, MAX_FOLDERS);
    if (sent_folder[0] && !imap_append(sent_folder, data, len))
        return;
    struct folder *f = kmalloc(sizeof(*f));
    if (!f)
        return;
    index_load(f, "Sent");
    uint32_t uid = f->count ? f->list[f->count - 1].uid + 1 : 1;
    if (f->count == MAX_MSGS) {
        memmove(f->list, f->list + 1, sizeof(f->list[0]) * (MAX_MSGS - 1));
        f->count--;
    }
    char d[PATH_MAX_LEN], path[PATH_MAX_LEN];
    mail_dir("Sent", d, sizeof(d));
    vfs_mkdirs(d);
    msg_path("Sent", uid, path, sizeof(path));
    vfs_write_all(path, data, len);
    struct msg *m = &f->list[f->count++];
    memset(m, 0, sizeof(*m));
    m->uid = uid;
    m->seen = true;
    describe(m, data, len);
    index_save(f);
    kfree(f);
}

static int send_mail(const char *to, const char *subject, const char *body, char *err, size_t cap)
{
    err[0] = 0;
    if (!acct_loaded && !account_load()) {
        str_copy(err, "no mail account: mail setup ADDRESS PASSWORD", cap);
        return E_NOENT;
    }
    size_t len;
    char *data = compose(to, subject, body, &len);
    if (!data)
        return E_NOMEM;
    struct conn *c = kmalloc(sizeof(*c));
    int rc = c ? 0 : E_NOMEM;
    bool verify = !acct.insecure;
    char line[512], who[160];
    if (!rc)
        rc = conn_open(c, acct.smtp, acct.smtp_port, acct.smtp_sec == SEC_TLS, verify);
    if (!rc)
        rc = smtp_expect(c, 220, "greeting");
    if (!rc)
        rc = conn_print(c, "EHLO synthos\r\n") ?: smtp_expect(c, 250, "EHLO");
    if (!rc && acct.smtp_sec == SEC_STARTTLS) {
        rc = conn_print(c, "STARTTLS\r\n") ?: smtp_expect(c, 220, "STARTTLS");
        if (!rc)
            rc = conn_secure(c, acct.smtp, verify);
        if (!rc)
            rc = conn_print(c, "EHLO synthos\r\n") ?: smtp_expect(c, 250, "EHLO");
    }
    if (!rc && acct.password[0]) {
        char plain[300], b64[420];
        const char *user = acct.user[0] ? acct.user : acct.address;
        size_t ul = strlen(user), pl = strlen(acct.password);
        plain[0] = 0;
        memcpy(plain + 1, user, ul);
        plain[ul + 1] = 0;
        memcpy(plain + ul + 2, acct.password, pl);
        b64_encode(plain, ul + pl + 2, b64, sizeof(b64));
        rc = conn_print(c, "AUTH PLAIN %s\r\n", b64) ?: smtp_expect(c, 235, "login");
    }
    if (!rc)
        rc = conn_print(c, "MAIL FROM:<%s>\r\n", acct.address) ?: smtp_expect(c, 250, "sender");
    int rcpts = 0;
    for (const char *p = to; !rc && (p = next_address(p, who, sizeof(who)));) {
        if (!who[0])
            continue;
        rc = conn_print(c, "RCPT TO:<%s>\r\n", who) ?: smtp_expect(c, 250, who);
        rcpts++;
    }
    if (!rc && !rcpts) {
        str_copy(c->error, "no address to send to", sizeof(c->error));
        rc = E_INVAL;
    }
    if (!rc)
        rc = conn_print(c, "DATA\r\n") ?: smtp_expect(c, 354, "DATA");
    if (!rc)
        rc = conn_send(c, data, len) ?: conn_print(c, ".\r\n") ?: smtp_expect(c, 250, "the message");
    if (!rc) {
        conn_print(c, "QUIT\r\n");
        smtp_reply(c, line, sizeof(line));
        save_sent(data, len);
    }
    if (rc && c)
        str_copy(err, c->error[0] ? c->error : err_str(rc), cap);
    if (c)
        conn_close(c);
    kfree(c);
    kfree(data);
    return rc;
}

/* ---- reading a message ---- */

struct opened {
    char from[256], to[256], subject[256], date[96];
    struct mime_out body;
};

static bool open_msg(const char *folder, uint32_t uid, struct opened *o)
{
    char path[PATH_MAX_LEN], *data;
    size_t len;
    msg_path(folder, uid, path, sizeof(path));
    kfree(o->body.text);
    memset(o, 0, sizeof(*o));
    if (vfs_read_all(path, &data, &len))
        return false;
    mime_header(data, len, "From", o->from, sizeof(o->from));
    mime_header(data, len, "To", o->to, sizeof(o->to));
    mime_header(data, len, "Subject", o->subject, sizeof(o->subject));
    mime_header(data, len, "Date", o->date, sizeof(o->date));
    o->body.cap = MIN(len * 3 + 16, (size_t)TEXT_MAX);
    o->body.text = kmalloc(o->body.cap);
    if (o->body.text) {
        o->body.text[0] = 0;
        mime_part(data, len, &o->body, 0);
    }
    kfree(data);
    return o->body.text != NULL;
}

/* ---- the command ---- */

static void date_text(uint32_t when, char *out, size_t cap)
{
    if (!when) {
        str_copy(out, "", cap);
        return;
    }
    struct rtc_time t, now;
    time_to_rtc(when + (uint32_t)(time_zone() * 60), &t);
    time_local(&now);
    if (t.year == now.year && t.month == now.month && t.day == now.day)
        ksnprintf(out, cap, "%02u:%02u", t.hour, t.minute);
    else
        ksnprintf(out, cap, "%u %s", t.day, month_abbr[CLAMP(t.month, 1, 12) - 1]);
}

static int mark_seen(const char *folder, uint32_t uid)
{
    struct folder *f = kmalloc(sizeof(*f));
    if (!f)
        return E_NOMEM;
    index_load(f, folder);
    bool changed = false;
    for (int i = 0; i < f->count; i++)
        if (f->list[i].uid == uid && !f->list[i].seen)
            changed = f->list[i].seen = true;
    if (changed)
        index_save(f);
    kfree(f);
    char err[96];
    return changed && !local_only(folder) ? imap_flag(folder, uid, false, err, sizeof(err)) : 0;
}

static int delete_msg(const char *folder, uint32_t uid, char *err, size_t cap)
{
    int rc = !local_only(folder) ? imap_flag(folder, uid, true, err, cap) : 0;
    if (rc)
        return rc;
    struct folder *f = kmalloc(sizeof(*f));
    if (!f)
        return E_NOMEM;
    index_load(f, folder);
    int k = 0;
    for (int i = 0; i < f->count; i++)
        if (f->list[i].uid != uid)
            f->list[k++] = f->list[i];
    f->count = k;
    index_save(f);
    kfree(f);
    char path[PATH_MAX_LEN];
    msg_path(folder, uid, path, sizeof(path));
    vfs_unlink(path);
    return 0;
}

COMMAND(mail, NULL, "net",
        "mail setup ADDRESS PASSWORD [--imap [imaps://]HOST[:PORT]] [--smtp [smtps://]HOST[:PORT]] [--user NAME] "
        "[--name \"FULL NAME\"] "
        "[--plain] [--insecure] | sync [FOLDER] | list [FOLDER] | read N [FOLDER] | delete N [FOLDER] | "
        "send TO SUBJECT TEXT... | folders | account",
        "e-mail with IMAP and SMTP: set up the account, get new mail, read, delete and send")
{
    const char *sub = argc > 1 ? argv[1] : "list";
    char err[96] = "";
    if (!strcmp(sub, "setup")) {
        if (argc < 4)
            return sh_error(sh, "mail", "usage: mail setup ADDRESS PASSWORD [--imap HOST[:PORT]] [--smtp ...]");
        memset(&acct, 0, sizeof(acct));
        str_copy(acct.address, argv[2], sizeof(acct.address));
        str_copy(acct.password, argv[3], sizeof(acct.password));
        guess_servers(acct.address);
        bool plain = false;
        const char *imap = NULL, *smtp = NULL;
        for (int i = 4; i < argc; i++) {
            if (!strcmp(argv[i], "--plain"))
                plain = true;
            else if (!strcmp(argv[i], "--insecure"))
                acct.insecure = true;
            else if (!strcmp(argv[i], "--imap") && i + 1 < argc)
                imap = argv[++i];
            else if (!strcmp(argv[i], "--smtp") && i + 1 < argc)
                smtp = argv[++i];
            else if (!strcmp(argv[i], "--user") && i + 1 < argc)
                str_copy(acct.user, argv[++i], sizeof(acct.user));
            else if (!strcmp(argv[i], "--name") && i + 1 < argc)
                str_copy(acct.name, argv[++i], sizeof(acct.name));
            else
                return sh_error(sh, "mail", "unknown option %s", argv[i]);
        }
        if (plain) {
            acct.imap_port = 143;
            acct.smtp_port = 25;
        }
        set_server(imap ? imap : acct.imap, acct.imap, sizeof(acct.imap), &acct.imap_port, &acct.imap_sec, plain);
        set_server(smtp ? smtp : acct.smtp, acct.smtp, sizeof(acct.smtp), &acct.smtp_port, &acct.smtp_sec, plain);
        int rc = account_save();
        if (rc)
            return sh_error(sh, "mail", "%s", err_str(rc));
        acct_loaded = true;
        sh_printf(sh, "%s: IMAP %s:%u (%s), SMTP %s:%u (%s)\n", acct.address, acct.imap, acct.imap_port,
                  sec_names[acct.imap_sec], acct.smtp, acct.smtp_port, sec_names[acct.smtp_sec]);
        if (sync_folders(err, sizeof(err)))
            return sh_error(sh, "mail", "%s", err);
        sh_printf(sh, "signed in\n");
        return 0;
    }
    if (!acct_loaded && !account_load())
        return sh_error(sh, "mail", "no mail account: mail setup ADDRESS PASSWORD");
    if (!strcmp(sub, "account")) {
        sh_printf(sh, "%s%s%s\nIMAP %s:%u (%s)\nSMTP %s:%u (%s)%s\n", acct.address, acct.name[0] ? ", " : "",
                  acct.name, acct.imap, acct.imap_port, sec_names[acct.imap_sec], acct.smtp, acct.smtp_port,
                  sec_names[acct.smtp_sec], acct.insecure ? "\ncertificates are not checked" : "");
        return 0;
    }
    if (!strcmp(sub, "folders")) {
        if (sync_folders(err, sizeof(err)))
            return sh_error(sh, "mail", "%s", err);
        char d[PATH_MAX_LEN], path[PATH_MAX_LEN], *data;
        mail_dir(NULL, d, sizeof(d));
        path_join(d, "folders", path, sizeof(path));
        if (!vfs_read_all(path, &data, NULL)) {
            sh_printf(sh, "%s", data);
            kfree(data);
        }
        return 0;
    }
    if (!strcmp(sub, "sync")) {
        const char *folder = argc > 2 ? argv[2] : "INBOX";
        int added;
        if (sync_folder(folder, &added, err, sizeof(err)))
            return sh_error(sh, "mail", "%s", err);
        struct folder *f = kmalloc(sizeof(*f));
        if (f) {
            index_load(f, folder);
            int unread = 0;
            for (int i = 0; i < f->count; i++)
                unread += !f->list[i].seen;
            sh_printf(sh, "%s: %d messages, %d new, %d unread\n", folder, f->count, added, unread);
            kfree(f);
        }
        return 0;
    }
    if (!strcmp(sub, "send")) {
        if (argc < 5)
            return sh_error(sh, "mail", "usage: mail send TO SUBJECT TEXT...");
        char body[2048] = "";
        for (int i = 4; i < argc; i++) {
            if (i > 4)
                str_append(body, " ", sizeof(body));
            str_append(body, argv[i], sizeof(body));
        }
        for (char *p = body; (p = strstr(p, "\\n")); p++) { /* \n in the text: a new line */
            *p = '\n';
            memmove(p + 1, p + 2, strlen(p + 2) + 1);
        }
        if (send_mail(argv[2], argv[3], body, err, sizeof(err)))
            return sh_error(sh, "mail", "%s", err);
        sh_printf(sh, "sent to %s\n", argv[2]);
        return 0;
    }
    bool read = !strcmp(sub, "read"), del = !strcmp(sub, "delete");
    if (read || del) {
        if (argc < 3)
            return sh_error(sh, "mail", "usage: mail %s N [FOLDER]", sub);
        const char *folder = argc > 3 ? argv[3] : "INBOX";
        struct folder *f = kmalloc(sizeof(*f));
        if (!f)
            return sh_error(sh, "mail", "%s", err_str(E_NOMEM));
        index_load(f, folder);
        long n = str_to_long(argv[2], NULL, 10);
        if (n < 1 || n > f->count) {
            kfree(f);
            return sh_error(sh, "mail", "no message %s in %s (mail list %s)", argv[2], folder, folder);
        }
        uint32_t uid = f->list[f->count - n].uid; /* 1 is the newest */
        kfree(f);
        if (del) {
            if (delete_msg(folder, uid, err, sizeof(err)))
                return sh_error(sh, "mail", "%s", err);
            sh_printf(sh, "deleted\n");
            return 0;
        }
        struct opened *o = kzalloc(sizeof(*o));
        if (!o || !open_msg(folder, uid, o)) {
            kfree(o);
            return sh_error(sh, "mail", "cannot read the message");
        }
        sh_printf(sh, "From: %s\nTo: %s\nDate: %s\nSubject: %s\n", o->from, o->to, o->date, o->subject);
        if (o->body.attachments[0])
            sh_printf(sh, "Attached: %s\n", o->body.attachments);
        sh_printf(sh, "\n%s\n", o->body.text);
        kfree(o->body.text);
        kfree(o);
        mark_seen(folder, uid);
        return 0;
    }
    if (!strcmp(sub, "list")) {
        const char *folder = argc > 2 ? argv[2] : "INBOX";
        struct folder *f = kmalloc(sizeof(*f));
        if (!f)
            return sh_error(sh, "mail", "%s", err_str(E_NOMEM));
        index_load(f, folder);
        if (!f->count)
            sh_printf(sh, "%s is empty here: mail sync %s\n", folder, folder);
        for (int i = f->count - 1, k = 1; i >= 0; i--, k++) {
            const struct msg *m = &f->list[i];
            char date[16];
            date_text(m->date, date, sizeof(date));
            sh_printf(sh, "%3d %c %-6s  %-20.20s  %s\n", k, m->seen ? ' ' : '*', date, m->from, m->subject);
        }
        kfree(f);
        return 0;
    }
    return sh_error(sh, "mail", "unknown: %s (setup, sync, list, read, delete, send, folders, account)", sub);
}

/* ---- the window ---- */

#define SIDE 190
#define LIST_W 300
#define ROW_H 56

enum job { JOB_NONE, JOB_SYNC, JOB_SIGNIN, JOB_DELETE, JOB_SEND };

struct mailwin {
    struct ui_state st;
    char folders[MAX_FOLDERS][64];
    int nfolders, folder;
    struct folder *f;
    struct ui_list list;
    struct opened open;
    uint32_t open_uid;
    int *lines, nlines, wrap_w, scroll;
    char status[128];
    struct ui_text email, password, imap, smtp;
    enum job job;
    uint64_t last_sync;
};

struct compose_win {
    struct ui_state st;
    struct ui_text to, subject;
    char *body;
    int len, cursor, scroll;
    char status[128];
    bool sending;
    int want;                /* the field that takes the typing when the window opens: 1 To, 2 the text */
    int to_id, subject_id;   /* their ids in the last frame */
};

static struct window *mail_win;

/* line starts of text wrapped to width */
static int wrap(const struct ui_font *f, const char *text, int width, int **out)
{
    int cap = 64, n = 0;
    int *v = kmalloc((size_t)cap * sizeof(int));
    if (!v)
        return 0;
    int len = (int)strlen(text), start = 0;
    while (start <= len) {
        int end = start, space = -1, w = 0;
        while (end < len && text[end] != '\n') {
            int cw = gfx_text_width_n(f, text + end, 1);
            if (w + cw > width && end > start)
                break;
            if (text[end] == ' ')
                space = end;
            w += cw;
            end++;
        }
        if (end < len && text[end] != '\n' && space > start)
            end = space + 1;
        else if (end < len && text[end] != '\n') /* inside a UTF-8 letter: back to its start */
            while (end > start + 1 && ((uint8_t)text[end] & 0xc0) == 0x80)
                end--;
        if (n + 1 >= cap) {
            int *g = krealloc(v, (size_t)(cap *= 2) * sizeof(int));
            if (!g)
                break;
            v = g;
        }
        v[n++] = start;
        start = end < len && text[end] == '\n' ? end + 1 : end;
        if (end >= len)
            break;
    }
    v[n] = len;
    kfree(*out);
    *out = v;
    return n;
}

static void load_folder(struct mailwin *s)
{
    index_load(s->f, s->folders[s->folder]);
    s->list.count = s->f->count;
    s->list.selected = -1;
    s->list.scroll = 0;
    s->open_uid = 0;
    kfree(s->open.body.text);
    memset(&s->open, 0, sizeof(s->open));
}

static void select_msg(struct mailwin *s, int row)
{
    if (row < 0 || row >= s->f->count)
        return;
    struct msg *m = &s->f->list[s->f->count - 1 - row]; /* newest on top */
    s->open_uid = m->uid;
    open_msg(s->folders[s->folder], m->uid, &s->open);
    s->wrap_w = 0;
    s->scroll = 0;
    if (!m->seen) {
        m->seen = true;
        index_save(s->f);
        s->job = JOB_NONE;
    }
}

static void start(struct mailwin *s, enum job job, const char *status)
{
    s->job = job;
    str_copy(s->status, status, sizeof(s->status));
    wm_set_timer(mail_win, 30); /* the status shows before the network work starts */
}

static void run_job(struct mailwin *s)
{
    enum job job = s->job;
    s->job = JOB_NONE;
    char err[96] = "";
    int added = 0;
    if (job == JOB_SIGNIN) {
        memset(&acct, 0, sizeof(acct));
        str_copy(acct.address, s->email.buf, sizeof(acct.address));
        str_copy(acct.password, s->password.buf, sizeof(acct.password));
        guess_servers(acct.address);
        if (s->imap.len)
            set_server(s->imap.buf, acct.imap, sizeof(acct.imap), &acct.imap_port, &acct.imap_sec, false);
        if (s->smtp.len)
            set_server(s->smtp.buf, acct.smtp, sizeof(acct.smtp), &acct.smtp_port, &acct.smtp_sec, false);
        acct_loaded = true;
        if (sync_folders(err, sizeof(err))) {
            acct_loaded = false;
            ksnprintf(s->status, sizeof(s->status), "Could not sign in: %s", err);
            return;
        }
        account_save();
        s->nfolders = read_folders(s->folders, MAX_FOLDERS);
        s->folder = 0;
        job = JOB_SYNC;
    }
    if (job == JOB_SYNC) {
        if (sync_folder(s->folders[s->folder], &added, err, sizeof(err))) {
            ksnprintf(s->status, sizeof(s->status), "Could not get mail: %s", err);
        } else {
            s->last_sync = hal_ticks_ms();
            uint32_t keep = s->open_uid;
            load_folder(s);
            s->status[0] = 0;
            for (int i = 0; keep && i < s->f->count; i++)
                if (s->f->list[s->f->count - 1 - i].uid == keep) {
                    s->list.selected = i;
                    select_msg(s, i);
                }
            if (added && s->folder == 0) {
                char text[96];
                ksnprintf(text, sizeof(text), "%d new message%s", added, added == 1 ? "" : "s");
                gui_notify("Mail", text);
            }
        }
    }
    if (job == JOB_DELETE && s->open_uid) {
        if (delete_msg(s->folders[s->folder], s->open_uid, err, sizeof(err)))
            ksnprintf(s->status, sizeof(s->status), "Could not delete: %s", err);
        else {
            load_folder(s);
            s->status[0] = 0;
        }
    }
}

static void draw_row(struct canvas *c, struct rect r, int index, bool selected, void *ctx)
{
    struct mailwin *s = ctx;
    const struct msg *m = &s->f->list[s->f->count - 1 - index];
    uint32_t ink = selected ? style.accent_text : style.text, soft = selected ? style.accent_text : style.secondary;
    char date[16];
    date_text(m->date, date, sizeof(date));
    int dw = gfx_text_width(&font_small, date);
    if (!m->seen)
        gfx_circle(c, r.x + 10, r.y + 17, 4, selected ? style.accent_text : style.accent);
    gfx_text_box(c, (struct rect){r.x + 20, r.y + 6, r.w - 34 - dw, 20}, &font_bold, m->from, ink, ALIGN_LEFT);
    gfx_text_box(c, (struct rect){r.x + r.w - 10 - dw, r.y + 8, dw, 18}, &font_small, date, soft, ALIGN_LEFT);
    gfx_text_box(c, (struct rect){r.x + 20, r.y + 28, r.w - 30, 20}, &font_sans, m->subject, soft, ALIGN_LEFT);
}

static void open_compose(const char *to, const char *subject, const char *quoted);

static void signin_frame(struct ui *ui, struct mailwin *s, int W, int H)
{
    ui_panel(ui, (struct rect){0, 0, W, H}, style.window);
    int x = W / 2 - 170, y = H / 2 - 170;
    ui_label(ui, (struct rect){x, y, 340, 30}, "Add a mail account", &font_title, style.text, ALIGN_CENTER);
    ui_label(ui, (struct rect){x, y + 34, 340, 20}, "Gmail, Outlook, iCloud, Yandex, Mail.ru or any IMAP server",
             &font_small, style.secondary, ALIGN_CENTER);
    s->password.password = true;
    ui_textbox_hint(ui, (struct rect){x, y + 70, 340, 30}, &s->email, "name@example.com");
    ui_textbox_hint(ui, (struct rect){x, y + 110, 340, 30}, &s->password, "Password (an app password for Gmail)");
    ui_textbox_hint(ui, (struct rect){x, y + 160, 340, 30}, &s->imap, "IMAP server (found from the address)");
    ui_textbox_hint(ui, (struct rect){x, y + 200, 340, 30}, &s->smtp, "SMTP server (found from the address)");
    if (ui_button_primary(ui, (struct rect){x + 220, y + 246, 120, 30}, "Sign In") && s->email.len &&
        strchr(s->email.buf, '@') && !s->job)
        start(s, JOB_SIGNIN, "Signing in...");
    ui_label(ui, (struct rect){x - 60, y + 290, 460, 40}, s->status, &font_small,
             !str_ncasecmp(s->status, "Could", 5) ? style.error : style.secondary, ALIGN_CENTER);
}

static enum symbol_id folder_symbol(const char *name)
{
    if (!str_casecmp(name, "INBOX"))
        return SYM_DOWNLOAD;
    if (strstr(name, "Trash") || strstr(name, "Deleted") || strstr(name, "Bin"))
        return SYM_TRASH;
    if (strstr(name, "Draft"))
        return SYM_PENCIL;
    if (strstr(name, "Sent") || !strcmp(name, sent_folder))
        return SYM_UP;
    if (strstr(name, "Junk") || strstr(name, "Spam"))
        return SYM_CLOSE;
    return SYM_FOLDER;
}

static void reply(struct mailwin *s)
{
    if (!s->open_uid)
        return;
    char subject[300], to[256];
    ksnprintf(subject, sizeof(subject), "%s%s", str_ncasecmp(s->open.subject, "Re:", 3) ? "Re: " : "",
              s->open.subject);
    const char *lt = strchr(s->open.from, '<');
    str_copy(to, lt ? lt + 1 : s->open.from, sizeof(to));
    char *gt = strchr(to, '>');
    if (gt)
        *gt = 0;
    open_compose(to, subject, s->open.body.text);
}

static void frame(struct ui *ui, void *data)
{
    struct mailwin *s = data;
    int W = ui->win->surface.w, H = ui->win->surface.h;
    if (ui->e && ui->e->type == EV_TIMER) {
        wm_set_timer(ui->win, 0);
        if (s->job)
            run_job(s);
        ui->consumed = true;
        ui->changed = true;
    }
    if (!acct_loaded) {
        signin_frame(ui, s, W, H);
        return;
    }
    if (!s->job && s->last_sync && hal_ticks_ms() - s->last_sync > 5 * 60 * 1000) /* every five minutes */
        start(s, JOB_SYNC, "Getting mail...");
    int key = ui_key(ui);
    if (key == KEY_CTRL('n') || key == KEY_COMMAND('n')) {
        open_compose("", "", NULL);
        ui->consumed = true;
    } else if (key == KEY_CTRL('r') || key == KEY_COMMAND('r')) {
        reply(s);
        ui->consumed = true;
    } else if ((key == KEY_DELETE || key == KEY_BACKSPACE) && s->open_uid && !s->job) {
        start(s, JOB_DELETE, "Deleting...");
        ui->consumed = true;
    }
    ui_sidebar_panel(ui, SIDE, H, style.window);
    ui_sidebar_header(ui, (struct rect){14, 44, SIDE - 28, 20}, acct.address);
    for (int i = 0; i < s->nfolders; i++) {
        const char *name = s->folders[i];
        if (ui_sidebar_item(ui, (struct rect){8, 68 + i * 30, SIDE - 16, 28}, folder_symbol(name),
                            !str_casecmp(name, "INBOX") ? "Inbox" : name, i == s->folder) &&
            i != s->folder) {
            s->folder = i;
            load_folder(s);
            if (!s->f->count && !local_only(name))
                start(s, JOB_SYNC, "Getting mail...");
        }
    }
    /* the list */
    struct rect lr = {SIDE, 0, LIST_W, H};
    ui_panel(ui, lr, style.content);
    if (ui_symbol_button(ui, (struct rect){SIDE + 12, 10, 30, 28}, SYM_RESTART, false) && !s->job)
        start(s, JOB_SYNC, "Getting mail...");
    if (ui_symbol_button(ui, (struct rect){SIDE + LIST_W - 42, 10, 30, 28}, SYM_PENCIL, false))
        open_compose("", "", NULL);
    const char *fname = !str_casecmp(s->folders[s->folder], "INBOX") ? "Inbox" : s->folders[s->folder];
    ui_label(ui, (struct rect){SIDE + 48, 8, LIST_W - 96, 20}, fname, &font_bold, style.text, ALIGN_CENTER);
    char sub[96];
    int unread = 0;
    for (int i = 0; i < s->f->count; i++)
        unread += !s->f->list[i].seen;
    if (s->status[0])
        str_copy(sub, s->status, sizeof(sub));
    else
        ksnprintf(sub, sizeof(sub), "%d messages, %d unread", s->f->count, unread);
    ui_label(ui, (struct rect){SIDE + 48, 26, LIST_W - 96, 16}, sub, &font_small,
             !str_ncasecmp(s->status, "Could", 5) ? style.error : style.secondary, ALIGN_CENTER);
    s->list.row_h = ROW_H;
    s->list.count = s->f->count;
    int before = s->list.selected;
    ui_list(ui, (struct rect){SIDE, TOOLBAR_HEIGHT, LIST_W, H - TOOLBAR_HEIGHT}, &s->list, draw_row, s);
    if (s->list.selected != before)
        select_msg(s, s->list.selected);
    if (!s->f->count)
        ui_label(ui, (struct rect){SIDE, H / 2 - 10, LIST_W, 20}, "No messages", &font_sans, style.secondary,
                 ALIGN_CENTER);
    /* the message */
    struct rect page = {SIDE + LIST_W + 1, 0, W - SIDE - LIST_W - 1, H};
    ui_panel(ui, page, style.content);
    if (!s->open_uid) {
        ui_label(ui, page, "No message selected", &font_sans, style.secondary, ALIGN_CENTER);
        return;
    }
    if (ui_button(ui, (struct rect){page.x + 16, 10, 70, 28}, "Reply"))
        reply(s);
    if (ui_button(ui, (struct rect){page.x + 92, 10, 70, 28}, "Delete") && !s->job)
        start(s, JOB_DELETE, "Deleting...");
    int x = page.x + 24, y = TOOLBAR_HEIGHT + 8, w = page.w - 48;
    ui_label(ui, (struct rect){x, y, w, 26}, s->open.subject, &font_title, style.text, ALIGN_LEFT);
    char line[300];
    ksnprintf(line, sizeof(line), "From %s", s->open.from);
    ui_label(ui, (struct rect){x, y + 30, w, 18}, line, &font_sans, style.text, ALIGN_LEFT);
    ksnprintf(line, sizeof(line), "To %s  -  %s", s->open.to, s->open.date);
    ui_label(ui, (struct rect){x, y + 50, w, 18}, line, &font_small, style.secondary, ALIGN_LEFT);
    int top = y + 76;
    if (s->open.body.attachments[0]) {
        ksnprintf(line, sizeof(line), "Attached: %s", s->open.body.attachments);
        ui_label(ui, (struct rect){x, top, w, 18}, line, &font_small, style.accent, ALIGN_LEFT);
        top += 22;
    }
    ui_separator(ui, x, top, w);
    struct rect area = {x, top + 10, w, H - top - 20};
    const struct ui_font *f = &font_sans;
    int lh = f->height + 4;
    if (s->wrap_w != area.w && s->open.body.text) {
        s->nlines = wrap(f, s->open.body.text, area.w, &s->lines);
        s->wrap_w = area.w;
    }
    if (ui->e && ui->e->type == EV_WHEEL && ui->e->x >= page.x) {
        s->scroll -= ui->e->wheel * lh * 3;
        ui->consumed = true;
    }
    if (key == KEY_PGDN || key == ' ')
        s->scroll += area.h - lh;
    if (key == KEY_PGUP)
        s->scroll -= area.h - lh;
    s->scroll = CLAMP(s->scroll, 0, MAX(0, s->nlines * lh - area.h));
    if (!ui->c || !s->lines)
        return;
    struct canvas clip = *ui->c;
    clip.clip = rect_intersect(ui->c->clip, area);
    for (int i = s->scroll / lh; i < s->nlines; i++) {
        int ly = area.y + i * lh - s->scroll;
        if (ly > area.y + area.h)
            break;
        int n = s->lines[i + 1] - s->lines[i];
        const char *t = s->open.body.text + s->lines[i];
        while (n && (t[n - 1] == '\n' || t[n - 1] == ' '))
            n--;
        bool quoted = n && t[0] == '>';
        gfx_text_n(&clip, area.x, ly, f, t, (size_t)n, quoted ? style.secondary : style.text);
    }
}

static void paint(struct window *w, struct canvas *c)
{
    struct mailwin *s = w->data;
    ui_run(w, &s->st, c, NULL, frame, s);
}

static void event(struct window *w, struct gui_event *e)
{
    struct mailwin *s = w->data;
    ui_run(w, &s->st, NULL, e, frame, s);
}

static void destroy(struct window *w)
{
    struct mailwin *s = w->data;
    if (mail_win == w)
        mail_win = NULL;
    kfree(s->open.body.text);
    kfree(s->lines);
    kfree(s->f);
    kfree(s);
}

static const struct window_ops ops = {paint, event, NULL, destroy};

static void launch(const char *arg)
{
    UNUSED(arg);
    if (mail_win && wm_window_alive(mail_win)) {
        wm_show(mail_win);
        return;
    }
    struct mailwin *s = kzalloc(sizeof(*s));
    if (!s || !(s->f = kzalloc(sizeof(*s->f)))) {
        kfree(s);
        return;
    }
    s->list.selected = -1;
    if (acct_loaded || account_load()) {
        s->nfolders = read_folders(s->folders, MAX_FOLDERS);
        load_folder(s);
    }
    mail_win = wm_open("Mail", ICON_MAIL, 1040, 640, &ops, s, WIN_RESIZABLE | WIN_FULLSIZE | WIN_GLASS | WIN_NOTITLE);
    if (!mail_win) {
        kfree(s->f);
        kfree(s);
        return;
    }
    mail_win->toolbar_h = TOOLBAR_HEIGHT;
    if (acct_loaded)
        start(s, JOB_SYNC, "Getting mail...");
}

/* ---- writing a message ---- */

static void body_insert(struct compose_win *c, const char *t, int n)
{
    if (c->len + n >= TEXT_MAX - 1)
        return;
    memmove(c->body + c->cursor + n, c->body + c->cursor, (size_t)(c->len - c->cursor + 1));
    memcpy(c->body + c->cursor, t, (size_t)n);
    c->len += n;
    c->cursor += n;
}

static void compose_frame(struct ui *ui, void *data)
{
    struct compose_win *c = data;
    int W = ui->win->surface.w, H = ui->win->surface.h;
    if (ui->e && ui->e->type == EV_TIMER) {
        wm_set_timer(ui->win, 0);
        ui->consumed = true;
        if (c->sending) {
            char err[96];
            c->sending = false;
            if (send_mail(c->to.buf, c->subject.buf, c->body, err, sizeof(err))) {
                ksnprintf(c->status, sizeof(c->status), "Not sent: %s", err);
            } else {
                gui_notify("Mail", "Message sent");
                wm_close(ui->win);
                return;
            }
        }
    }
    int key = ui_key(ui);
    if (key == KEY_TAB && c->subject_id && ui->st->focus == c->subject_id) { /* from Subject to the text */
        ui->st->focus = 0;
        ui->tab = 0;
        ui->consumed = true;
        key = KEY_NONE;
    }
    ui_panel(ui, (struct rect){0, 0, W, H}, style.content);
    if (ui_button_primary(ui, (struct rect){W - 96, 10, 80, 28}, "Send") && !c->sending) {
        if (!strchr(c->to.buf, '@')) {
            str_copy(c->status, "Who is it for? Type an address in To", sizeof(c->status));
        } else {
            c->sending = true;
            str_copy(c->status, "Sending...", sizeof(c->status));
            wm_set_timer(ui->win, 30);
        }
    }
    ui_label(ui, (struct rect){16, 14, W - 130, 20}, c->status, &font_small,
             !str_ncasecmp(c->status, "Not", 3) || c->status[0] == 'W' ? style.error : style.secondary,
             ALIGN_LEFT);
    ui_label(ui, (struct rect){16, 54, 60, 28}, "To:", &font_sans, style.secondary, ALIGN_LEFT);
    c->to.complete = COMPLETE_OFF;
    c->to_id = ui->id + 1;
    if (c->want == 1)
        ui->st->focus = c->to_id;
    c->want = 0;
    ui_textbox_hint(ui, (struct rect){80, 52, W - 96, 30}, &c->to, "name@example.com");
    ui_label(ui, (struct rect){16, 92, 60, 28}, "Subject:", &font_sans, style.secondary, ALIGN_LEFT);
    c->subject_id = ui->id + 1;
    ui_textbox(ui, (struct rect){80, 90, W - 96, 30}, &c->subject);
    ui_separator(ui, 16, 132, W - 32);
    struct rect area = {20, 144, W - 40, H - 160};
    const struct ui_font *f = &font_sans;
    int lh = f->height + 4;
    bool body_focus = !ui->st->focus;
    if (ui->e && ui->e->type == EV_MOUSE_DOWN && rect_contains(area, ui->e->x, ui->e->y)) {
        ui->st->focus = 0; /* the text fields let go */
        body_focus = true;
    }
    if (body_focus && key != KEY_NONE && !ui->consumed && !(key & (KEY_MOD_SUPER | KEY_MOD_ALT))) {
        if (KEY_IS_TEXT(key) || (key >= ' ' && key < 0x7f)) {
            char u[4];
            uint32_t cp = KEY_IS_TEXT(key) ? KEY_TEXT_CP(key) : (uint32_t)key;
            body_insert(c, u, (int)utf8_encode(cp, u));
        } else if (key == KEY_ENTER) {
            body_insert(c, "\n", 1);
        } else if (key == KEY_BACKSPACE && c->cursor) {
            int from = c->cursor - 1;
            while (from && ((uint8_t)c->body[from] & 0xc0) == 0x80)
                from--;
            memmove(c->body + from, c->body + c->cursor, (size_t)(c->len - c->cursor + 1));
            c->len -= c->cursor - from;
            c->cursor = from;
        } else if (key == KEY_LEFT && c->cursor) {
            do
                c->cursor--;
            while (c->cursor && ((uint8_t)c->body[c->cursor] & 0xc0) == 0x80);
        } else if (key == KEY_RIGHT && c->cursor < c->len) {
            do
                c->cursor++;
            while (c->cursor < c->len && ((uint8_t)c->body[c->cursor] & 0xc0) == 0x80);
        } else if (key == KEY_UP || key == KEY_HOME) {
            while (c->cursor && c->body[c->cursor - 1] != '\n')
                c->cursor--;
            if (key == KEY_UP && c->cursor)
                for (c->cursor--; c->cursor && c->body[c->cursor - 1] != '\n'; c->cursor--)
                    ;
        } else if (key == KEY_DOWN || key == KEY_END) {
            while (c->cursor < c->len && c->body[c->cursor] != '\n')
                c->cursor++;
            if (key == KEY_DOWN && c->cursor < c->len)
                c->cursor++;
        }
        ui->consumed = true;
    }
    if (!ui->c)
        return;
    int *lines = NULL;
    int n = wrap(f, c->body, area.w, &lines);
    int cl = 0;
    for (int i = 0; i < n; i++)
        if (lines[i] <= c->cursor)
            cl = i;
    if (cl * lh < c->scroll)
        c->scroll = cl * lh;
    if ((cl + 1) * lh > c->scroll + area.h)
        c->scroll = (cl + 1) * lh - area.h;
    struct canvas clip = *ui->c;
    clip.clip = rect_intersect(ui->c->clip, area);
    for (int i = 0; i < n; i++) {
        int ly = area.y + i * lh - c->scroll, k = lines[i + 1] - lines[i];
        const char *t = c->body + lines[i];
        while (k && t[k - 1] == '\n')
            k--;
        gfx_text_n(&clip, area.x, ly, f, t, (size_t)k, style.text);
        gui_spell_marks(&clip, area.x, ly, f, t, (size_t)k, (size_t)-1);
    }
    if (body_focus && ui->win == wm_focused() && lines) {
        int cx = area.x + gfx_text_width_n(f, c->body + lines[cl], (size_t)(c->cursor - lines[cl]));
        gfx_fill(&clip, (struct rect){cx, area.y + cl * lh - c->scroll, 2, f->height + 2}, style.accent);
    }
    kfree(lines);
}

static void compose_paint(struct window *w, struct canvas *cv)
{
    struct compose_win *c = w->data;
    ui_run(w, &c->st, cv, NULL, compose_frame, c);
}

static void compose_event(struct window *w, struct gui_event *e)
{
    struct compose_win *c = w->data;
    ui_run(w, &c->st, NULL, e, compose_frame, c);
}

static void compose_destroy(struct window *w)
{
    struct compose_win *c = w->data;
    kfree(c->body);
    kfree(c);
}

static const struct window_ops compose_ops = {compose_paint, compose_event, NULL, compose_destroy};

static void open_compose(const char *to, const char *subject, const char *quoted)
{
    struct compose_win *c = kzalloc(sizeof(*c));
    if (!c || !(c->body = kmalloc(TEXT_MAX))) {
        kfree(c);
        return;
    }
    c->body[0] = 0;
    c->want = to[0] ? 2 : 1;
    ui_text_set(&c->to, to);
    ui_text_set(&c->subject, subject);
    if (quoted) { /* the reply goes above the letter it answers, each of its lines after "> " */
        body_insert(c, "\n\n", 2);
        for (const char *p = quoted; *p && c->len < TEXT_MAX / 2;) {
            const char *e = strchr(p, '\n');
            int n = e ? (int)(e - p) : (int)strlen(p);
            body_insert(c, "> ", 2);
            body_insert(c, p, n);
            body_insert(c, "\n", 1);
            p += n + (e != NULL);
        }
        c->cursor = 0;
    }
    struct window *w = wm_open(subject[0] ? subject : "New Message", ICON_MAIL, 640, 520, &compose_ops, c,
                               WIN_RESIZABLE);
    if (!w) {
        kfree(c->body);
        kfree(c);
        return;
    }
    if (mail_win && wm_window_alive(mail_win))
        w->app = mail_win->app; /* the menu bar says Mail */
}

static const struct command *const commands[] = {&cmddef_mail};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL, NULL};
static const struct gui_app mail_app = {
    .name = "Mail", .description = "E-mail with IMAP and SMTP: Gmail, Outlook, iCloud, Yandex and others",
    .icon = ICON_MAIL, .launch = launch};
GUI_APP_FULL(&mail_app, NULL, &ext);
