#include <synth/command.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/http.h>
#include <synth/keys.h>
#include <synth/module.h>
#include <synth/path.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/time.h>
#include <synth/users.h>
#include <synth/vfs.h>

#include "../internal.h"
#include "mail/base64.h"

/* Calendar: events kept as iCalendar files (RFC 5545), one VEVENT each, in ~/Calendar, shown as a month with the
   day's events beside it, with a notification ten minutes before each. With a CalDAV account (RFC 4791: Nextcloud,
   iCloud, Fastmail, Yandex, Radicale...) "Sync" sends new and deleted events to the server and brings its events
   here; ~/Calendar/state remembers which files came from the server and their ETags. Repeating events (RRULE
   with FREQ, INTERVAL, COUNT and UNTIL) are expanded; times with a TZID are taken as local time. */

#define MAX_EVENTS 512
#define DAY 86400u

enum { F_NONE, F_DAILY, F_WEEKLY, F_MONTHLY, F_YEARLY };

struct event {
    char file[72], title[96], where[64];
    uint32_t start, end; /* UTC seconds; an all-day event starts at local midnight */
    bool allday;
    uint8_t freq;
    uint16_t interval, count;
    uint32_t until;
};

struct dav {
    char url[256], user[96], password[128];
};

static struct event *events;
static int event_count;
static struct dav dav;
static bool dav_loaded;

static void cal_dir(char *out, size_t cap)
{
    path_join(user_home(), "Calendar", out, cap);
}

static void cal_path(const char *name, char *out, size_t cap)
{
    char d[PATH_MAX_LEN];
    cal_dir(d, sizeof(d));
    path_join(d, name, out, cap);
}

static int zone(void)
{
    return time_zone() * 60;
}

/* ---- iCalendar ---- */

/* the value of a property (unfolded, unescaped) and its parameters, or false */
static bool ics_prop(const char *ics, const char *name, char *params, size_t pcap, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = ics; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (str_ncasecmp(p, name, nl) || (p[nl] != ':' && p[nl] != ';'))
            continue;
        const char *q = p + nl, *colon = q;
        bool quoted = false;
        while (*colon && *colon != '\n' && (*colon != ':' || quoted)) { /* "a:b" in a parameter is not the value */
            if (*colon == '"')
                quoted = !quoted;
            colon++;
        }
        if (*colon != ':')
            continue;
        if (params)
            str_copy(params, q, MIN(pcap, (size_t)(colon - q) + 1));
        size_t o = 0;
        for (const char *v = colon + 1; *v && o + 1 < cap; v++) {
            if (*v == '\r')
                continue;
            if (*v == '\n') {
                if (v[1] == ' ' || v[1] == '\t') { /* a folded line goes on */
                    v++;
                    continue;
                }
                break;
            }
            if (*v == '\\' && v[1]) {
                v++;
                out[o++] = *v == 'n' || *v == 'N' ? '\n' : *v;
                continue;
            }
            out[o++] = *v;
        }
        out[o] = 0;
        return true;
    }
    return false;
}

static int digits(const char *s, int n)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (!is_digit(s[i]))
            return -1;
        v = v * 10 + s[i] - '0';
    }
    return v;
}

/* 20261204, 20261204T100000 (local) or 20261204T100000Z (UTC) -> UTC seconds */
static uint32_t ics_time(const char *v, bool *date_only)
{
    struct rtc_time t = {0};
    int y = digits(v, 4), mo = digits(v + 4, 2), d = digits(v + 6, 2);
    if (y < 1970 || mo < 1 || d < 1)
        return 0;
    t.year = (uint16_t)y;
    t.month = (uint8_t)mo;
    t.day = (uint8_t)d;
    bool has_time = v[8] == 'T';
    if (date_only)
        *date_only = !has_time;
    if (has_time) {
        t.hour = (uint8_t)MAX(0, digits(v + 9, 2));
        t.minute = (uint8_t)MAX(0, digits(v + 11, 2));
        t.second = (uint8_t)MAX(0, digits(v + 13, 2));
    }
    uint32_t when = time_from_rtc(&t);
    return has_time && v[15] == 'Z' ? when : when - (uint32_t)zone();
}

/* PT1H30M, P1D -> seconds */
static uint32_t ics_duration(const char *v)
{
    uint32_t total = 0, n = 0;
    for (; *v; v++) {
        if (is_digit(*v)) {
            n = n * 10 + (uint32_t)(*v - '0');
            continue;
        }
        total += *v == 'W' ? n * 7 * DAY : *v == 'D' ? n * DAY : *v == 'H' ? n * 3600 : *v == 'M' ? n * 60
                 : *v == 'S' ? n : 0;
        n = 0;
    }
    return total;
}

static bool parse_event(const char *ics, struct event *e)
{
    const char *ev = strstr(ics, "BEGIN:VEVENT");
    if (!ev)
        return false;
    char v[256], params[128];
    memset(e, 0, sizeof(*e));
    if (!ics_prop(ev, "DTSTART", params, sizeof(params), v, sizeof(v)) || !(e->start = ics_time(v, &e->allday)))
        return false;
    if (!ics_prop(ev, "SUMMARY", NULL, 0, e->title, sizeof(e->title)) || !e->title[0])
        str_copy(e->title, "(no title)", sizeof(e->title));
    ics_prop(ev, "LOCATION", NULL, 0, e->where, sizeof(e->where));
    if (ics_prop(ev, "DTEND", NULL, 0, v, sizeof(v)))
        e->end = ics_time(v, NULL);
    else if (ics_prop(ev, "DURATION", NULL, 0, v, sizeof(v)))
        e->end = e->start + ics_duration(v);
    if (e->end <= e->start)
        e->end = e->start + (e->allday ? DAY : 3600);
    if (ics_prop(ev, "RRULE", NULL, 0, v, sizeof(v))) {
        static const char *const freqs[] = {"", "DAILY", "WEEKLY", "MONTHLY", "YEARLY"};
        char f[16];
        e->interval = 1;
        for (char *part = v; part && *part;) {
            char *next = strchr(part, ';');
            if (next)
                *next++ = 0;
            if (str_starts(part, "FREQ=")) {
                str_copy(f, part + 5, sizeof(f));
                for (int i = 1; i < 5; i++)
                    if (!strcmp(f, freqs[i]))
                        e->freq = (uint8_t)i;
            } else if (str_starts(part, "INTERVAL=")) {
                e->interval = (uint16_t)MAX(1, str_to_long(part + 9, NULL, 10));
            } else if (str_starts(part, "COUNT=")) {
                e->count = (uint16_t)str_to_long(part + 6, NULL, 10);
            } else if (str_starts(part, "UNTIL=")) {
                e->until = ics_time(part + 6, NULL);
            }
            part = next;
        }
    }
    return true;
}

static void stamp(uint32_t when, char *out, size_t cap)
{
    struct rtc_time t;
    time_to_rtc(when, &t);
    ksnprintf(out, cap, "%04u%02u%02uT%02u%02u%02uZ", t.year, t.month, t.day, t.hour, t.minute, t.second);
}

/* a text value escaped for iCalendar */
static void ics_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 3 < cap; in++) {
        if (*in == '\n') {
            out[o++] = '\\';
            out[o++] = 'n';
            continue;
        }
        if (*in == ',' || *in == ';' || *in == '\\')
            out[o++] = '\\';
        out[o++] = *in;
    }
    out[o] = 0;
}

/* a new event as a file of its own; its name is returned in file */
static int write_event(const char *title, uint32_t start, uint32_t end, bool allday, char *file, size_t cap)
{
    char uid[64], text[1024], s[24], e[24], now[24], t[300];
    uint32_t n = time_now();
    ksnprintf(uid, sizeof(uid), "%u-%u@synthos", n, (uint32_t)hal_ticks_ms());
    stamp(n, now, sizeof(now));
    ics_escape(title, t, sizeof(t));
    if (allday) {
        struct rtc_time a, b;
        time_to_rtc(start + (uint32_t)zone(), &a);
        time_to_rtc(end + (uint32_t)zone(), &b);
        ksnprintf(s, sizeof(s), ";VALUE=DATE:%04u%02u%02u", a.year, a.month, a.day);
        ksnprintf(e, sizeof(e), ";VALUE=DATE:%04u%02u%02u", b.year, b.month, b.day);
    } else {
        s[0] = e[0] = ':';
        stamp(start, s + 1, sizeof(s) - 1);
        stamp(end, e + 1, sizeof(e) - 1);
    }
    ksnprintf(text, sizeof(text),
              "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//SynthOS//Calendar//EN\r\nBEGIN:VEVENT\r\nUID:%s\r\n"
              "DTSTAMP:%s\r\nDTSTART%s\r\nDTEND%s\r\nSUMMARY:%s\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n",
              uid, now, s, e, t);
    ksnprintf(file, cap, "%u-%u.ics", n, (uint32_t)hal_ticks_ms() % 100000);
    char d[PATH_MAX_LEN], path[PATH_MAX_LEN];
    cal_dir(d, sizeof(d));
    vfs_mkdirs(d);
    cal_path(file, path, sizeof(path));
    return vfs_write_all(path, text, strlen(text));
}

static int by_start(const struct event *a, const struct event *b)
{
    return a->start < b->start ? -1 : a->start > b->start;
}

static void load_events(void)
{
    if (!events && !(events = kmalloc(sizeof(struct event) * MAX_EVENTS)))
        return;
    event_count = 0;
    char d[PATH_MAX_LEN];
    cal_dir(d, sizeof(d));
    struct vdir dir;
    if (vfs_opendir(d, &dir))
        return;
    struct vfs_dirent de;
    while (event_count < MAX_EVENTS && !vfs_readdir(&dir, &de)) {
        if (!str_iends(de.name, ".ics"))
            continue;
        char path[PATH_MAX_LEN], *data;
        cal_path(de.name, path, sizeof(path));
        if (vfs_read_all(path, &data, NULL))
            continue;
        struct event *e = &events[event_count];
        if (parse_event(data, e)) {
            str_copy(e->file, de.name, sizeof(e->file));
            event_count++;
        }
        kfree(data);
    }
    vfs_closedir(&dir);
    for (int i = 1; i < event_count; i++)
        for (int j = i; j > 0 && by_start(&events[j - 1], &events[j]) > 0; j--) {
            struct event t = events[j];
            events[j] = events[j - 1];
            events[j - 1] = t;
        }
}

/* the next occurrence of a repeating event after the one at `at` */
static uint32_t next_time(const struct event *e, uint32_t at)
{
    if (e->freq == F_DAILY || e->freq == F_WEEKLY)
        return at + (uint32_t)e->interval * DAY * (e->freq == F_WEEKLY ? 7 : 1);
    struct rtc_time t;
    time_to_rtc(at + (uint32_t)zone(), &t);
    if (e->freq == F_MONTHLY) {
        int m = t.month - 1 + e->interval;
        t.year = (uint16_t)(t.year + m / 12);
        t.month = (uint8_t)(m % 12 + 1);
    } else {
        t.year = (uint16_t)(t.year + e->interval);
    }
    return time_from_rtc(&t) - (uint32_t)zone();
}

/* the start of the occurrence of e that overlaps [from, to), or 0 */
static uint32_t occurs(const struct event *e, uint32_t from, uint32_t to)
{
    uint32_t len = e->end - e->start, at = e->start;
    for (int n = 0; n < 4000 && at < to; n++) {
        if (at + len > from)
            return at;
        if (!e->freq || (e->count && n + 1 >= e->count))
            return 0;
        at = next_time(e, at);
        if (e->until && at > e->until)
            return 0;
    }
    return 0;
}

/* local midnight of y-m-d as UTC seconds */
static uint32_t day_start(int y, int m, int d)
{
    struct rtc_time t = {(uint16_t)y, (uint8_t)m, (uint8_t)d, 0, 0, 0};
    return time_from_rtc(&t) - (uint32_t)zone();
}

/* ---- CalDAV ---- */

static bool dav_load(void)
{
    char path[PATH_MAX_LEN], *data;
    cal_path("account.conf", path, sizeof(path));
    memset(&dav, 0, sizeof(dav));
    dav_loaded = false;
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
            if (!strcmp(k, "url"))
                str_copy(dav.url, v, sizeof(dav.url));
            else if (!strcmp(k, "user"))
                str_copy(dav.user, v, sizeof(dav.user));
            else if (!strcmp(k, "password"))
                str_copy(dav.password, v, sizeof(dav.password));
        }
        line = next;
    }
    kfree(data);
    return dav_loaded = dav.url[0] != 0;
}

static int dav_save(void)
{
    char d[PATH_MAX_LEN], path[PATH_MAX_LEN], text[600];
    cal_dir(d, sizeof(d));
    vfs_mkdirs(d);
    cal_path("account.conf", path, sizeof(path));
    ksnprintf(text, sizeof(text), "url = %s\nuser = %s\npassword = %s\n", dav.url, dav.user, dav.password);
    return vfs_write_all(path, text, strlen(text));
}

/* a request to the server with the account's login; the response is the caller's to free */
static int dav_request(const char *method, const char *url, const char *extra, const char *body,
                       struct http_response *resp)
{
    char login[240], b64[340], headers[600];
    ksnprintf(login, sizeof(login), "%s:%s", dav.user, dav.password);
    b64_encode(login, strlen(login), b64, sizeof(b64));
    ksnprintf(headers, sizeof(headers), "Authorization: Basic %s\r\n%s", b64, extra ? extra : "");
    struct http_request req = {.method = method, .url = url, .headers = headers, .body = body,
                               .body_len = body ? strlen(body) : 0, .flags = HTTP_NO_COOKIES,
                               .max_size = 16 * 1024 * 1024};
    memset(resp, 0, sizeof(*resp));
    return http_fetch(&req, resp);
}

/* the content of the next element with this local name (any namespace prefix) in [p, end) */
static const char *xml_find(const char *p, const char *end, const char *name, const char **close)
{
    size_t nl = strlen(name);
    for (; p && p < end; p++) {
        if (*p != '<' || p[1] == '/')
            continue;
        const char *n = p + 1, *colon = n;
        while (colon < end && *colon != ':' && *colon != '>' && *colon != ' ' && *colon != '/')
            colon++;
        if (*colon == ':')
            n = colon + 1;
        if (strncmp(n, name, nl) || (n[nl] != '>' && n[nl] != ' ' && n[nl] != '/'))
            continue;
        const char *gt = strchr(n, '>');
        if (!gt)
            return NULL;
        if (gt[-1] == '/') { /* <x/> */
            *close = gt + 1;
            return gt + 1;
        }
        const char *c = gt + 1;
        for (; c < end; c++) { /* its closing tag */
            if (c[0] != '<' || c[1] != '/')
                continue;
            const char *cn = c + 2, *cc = cn;
            while (cc < end && *cc != ':' && *cc != '>')
                cc++;
            if (*cc == ':')
                cn = cc + 1;
            if (!strncmp(cn, name, nl) && cn[nl] == '>')
                break;
        }
        *close = c;
        return gt + 1;
    }
    return NULL;
}

static size_t xml_unescape(const char *s, const char *end, char *out, size_t cap)
{
    size_t o = 0;
    if (end - s > 9 && !strncmp(s, "<![CDATA[", 9)) {
        s += 9;
        const char *e = strstr(s, "]]>");
        if (e && e < end)
            end = e;
    }
    while (s < end && o + 1 < cap) {
        static const struct {
            const char *ent;
            char ch;
        } ents[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''},
                    {"&#13;", '\r'}, {"&#xD;", '\r'}, {"&#xd;", '\r'}, {"&#10;", '\n'}};
        bool hit = false;
        for (size_t i = 0; i < ARRAY_SIZE(ents) && *s == '&' && !hit; i++) {
            size_t k = strlen(ents[i].ent);
            if (!strncmp(s, ents[i].ent, k)) {
                out[o++] = ents[i].ch;
                s += k;
                hit = true;
            }
        }
        if (!hit)
            out[o++] = *s++;
    }
    out[o] = 0;
    return o;
}

struct synced {
    char name[72], etag[72];
    bool seen;
};

static int state_load(struct synced *list, int max)
{
    char path[PATH_MAX_LEN], *data;
    cal_path("state", path, sizeof(path));
    int n = 0;
    if (vfs_read_all(path, &data, NULL))
        return 0;
    for (char *line = data; line && *line && n < max;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *sp = strchr(line, ' ');
        if (sp) {
            *sp = 0;
            str_copy(list[n].name, line, sizeof(list[n].name));
            str_copy(list[n].etag, sp + 1, sizeof(list[n].etag));
            list[n++].seen = false;
        }
        line = next;
    }
    kfree(data);
    return n;
}

static void state_save(const struct synced *list, int n)
{
    char path[PATH_MAX_LEN];
    cal_path("state", path, sizeof(path));
    char *text = kmalloc((size_t)n * 150 + 1);
    if (!text)
        return;
    size_t o = 0;
    text[0] = 0;
    for (int i = 0; i < n; i++)
        if (list[i].name[0])
            o += (size_t)ksnprintf(text + o, 150, "%s %s\n", list[i].name, list[i].etag[0] ? list[i].etag : "-");
    vfs_write_all(path, text, o);
    kfree(text);
}

/* the file name an href is kept under: its last part, made safe */
static void href_name(const char *href, char *out, size_t cap)
{
    const char *end = href + strlen(href);
    while (end > href && end[-1] == '/')
        end--;
    const char *base = end;
    while (base > href && base[-1] != '/')
        base--;
    size_t o = 0;
    for (const char *p = base; p < end && o + 5 < cap; p++)
        out[o++] = is_alnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '@' ? *p : '_';
    out[o] = 0;
    if (!str_iends(out, ".ics"))
        str_append(out, ".ics", cap);
}

static void collection_url(char *out, size_t cap, const char *name)
{
    str_copy(out, dav.url, cap);
    if (!str_ends(out, "/"))
        str_append(out, "/", cap);
    str_append(out, name, cap);
}

static const char report_body[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
    "<d:prop><d:getetag/><c:calendar-data/></d:prop>"
    "<c:filter><c:comp-filter name=\"VCALENDAR\"><c:comp-filter name=\"VEVENT\"/></c:comp-filter></c:filter>"
    "</c:calendar-query>";

/* local events up, deletions both ways, the server's events down; *got = events now from the server */
static int dav_sync(int *got, int *sent, char *err, size_t cap)
{
    *got = *sent = 0;
    if (!dav_loaded && !dav_load()) {
        str_copy(err, "no calendar account: events setup URL USER PASSWORD", cap);
        return E_NOENT;
    }
    struct synced *st = kmalloc(sizeof(struct synced) * MAX_EVENTS);
    if (!st)
        return E_NOMEM;
    int n = state_load(st, MAX_EVENTS), rc = 0;
    struct http_response r;
    char url[400], path[PATH_MAX_LEN], *data;
    load_events();
    /* new here: up with PUT */
    for (int i = 0; i < event_count && !rc; i++) {
        bool known = false;
        for (int k = 0; k < n && !known; k++)
            known = !strcmp(st[k].name, events[i].file);
        if (known)
            continue;
        cal_path(events[i].file, path, sizeof(path));
        if (vfs_read_all(path, &data, NULL))
            continue;
        collection_url(url, sizeof(url), events[i].file);
        rc = dav_request("PUT", url, "Content-Type: text/calendar; charset=utf-8\r\nIf-None-Match: *\r\n", data, &r);
        kfree(data);
        if (!rc && r.status / 100 != 2) {
            ksnprintf(err, cap, "the server refused %s: HTTP %d", events[i].file, r.status);
            rc = E_IO;
        }
        if (!rc && n < MAX_EVENTS) {
            str_copy(st[n].name, events[i].file, sizeof(st[n].name));
            if (!http_header(r.headers, "ETag", st[n].etag, sizeof(st[n].etag)))
                st[n].etag[0] = 0;
            n++;
            (*sent)++;
        }
        http_free(&r);
    }
    /* deleted here: DELETE there */
    for (int k = 0; k < n && !rc; k++) {
        cal_path(st[k].name, path, sizeof(path));
        if (vfs_exists(path))
            continue;
        collection_url(url, sizeof(url), st[k].name);
        rc = dav_request("DELETE", url, NULL, NULL, &r);
        if (!rc && r.status / 100 != 2 && r.status != 404) {
            ksnprintf(err, cap, "the server did not delete %s: HTTP %d", st[k].name, r.status);
            rc = E_IO;
        }
        http_free(&r);
        if (!rc) {
            st[k].name[0] = 0;
            (*sent)++;
        }
    }
    /* everything there: down with REPORT */
    if (!rc && !(rc = dav_request("REPORT", dav.url, "Depth: 1\r\nContent-Type: application/xml; charset=utf-8\r\n",
                                  report_body, &r))) {
        if (r.status == 401)
            str_copy(err, "the server did not accept the name or the password", cap), rc = E_PERM;
        else if (r.status != 207)
            ksnprintf(err, cap, "not a CalDAV calendar: HTTP %d from %s", r.status, dav.url), rc = E_IO;
        const char *end = r.body + r.length, *close;
        char *ics = rc ? NULL : kmalloc(r.length + 1);
        for (const char *p = r.body; ics && p && p < end;) {
            const char *resp = xml_find(p, end, "response", &close);
            if (!resp)
                break;
            const char *rend = close, *c2;
            p = close + 1;
            const char *href = xml_find(resp, rend, "href", &c2);
            const char *etag_at = xml_find(resp, rend, "getetag", &close);
            const char *etag_end = close;
            const char *cd = xml_find(resp, rend, "calendar-data", &close);
            if (!href || !cd)
                continue;
            char h[256], name[72], etag[72] = "";
            xml_unescape(href, c2, h, sizeof(h));
            href_name(h, name, sizeof(name));
            if (etag_at)
                xml_unescape(etag_at, etag_end, etag, sizeof(etag));
            size_t len = xml_unescape(cd, close, ics, r.length + 1);
            int k = 0;
            while (k < n && strcmp(st[k].name, name))
                k++;
            if (k < n && !strcmp(st[k].etag, etag) && etag[0]) { /* unchanged */
                st[k].seen = true;
                (*got)++;
                continue;
            }
            cal_path(name, path, sizeof(path));
            vfs_write_all(path, ics, len);
            if (k == n && n < MAX_EVENTS)
                n++;
            if (k < MAX_EVENTS) {
                str_copy(st[k].name, name, sizeof(st[k].name));
                str_copy(st[k].etag, etag, sizeof(st[k].etag));
                st[k].seen = true;
            }
            (*got)++;
        }
        kfree(ics);
        http_free(&r);
        /* known from before, gone from the server: deleted there */
        for (int k = 0; !rc && k < n; k++) {
            if (!st[k].name[0] || st[k].seen)
                continue;
            cal_path(st[k].name, path, sizeof(path));
            vfs_unlink(path);
            st[k].name[0] = 0;
        }
    } else if (rc && !err[0]) {
        ksnprintf(err, cap, "%s: %s", dav.url, err_str(rc));
    }
    state_save(st, n);
    kfree(st);
    load_events();
    return rc;
}

/* ---- the command ---- */

static void when_text(const struct event *e, uint32_t at, char *out, size_t cap)
{
    struct rtc_time t, u;
    time_to_rtc(at + (uint32_t)zone(), &t);
    time_to_rtc(at + (e->end - e->start) + (uint32_t)zone(), &u);
    if (e->allday)
        ksnprintf(out, cap, "%s %2u %.3s  all day    ", time_weekday_name(time_weekday(&t)), t.day,
                  time_month_name(t.month));
    else
        ksnprintf(out, cap, "%.3s %2u %.3s  %02u:%02u-%02u:%02u", time_weekday_name(time_weekday(&t)), t.day,
                  time_month_name(t.month), t.hour, t.minute, u.hour, u.minute);
}

/* "2026-12-24" or "24.12.2026" or "today"/"tomorrow" -> y m d */
static bool parse_date(const char *s, int *y, int *m, int *d)
{
    struct rtc_time now;
    time_local(&now);
    if (!strcmp(s, "today") || !strcmp(s, "tomorrow")) {
        uint32_t t = time_now() + (uint32_t)zone() + (!strcmp(s, "tomorrow") ? DAY : 0);
        struct rtc_time r;
        time_to_rtc(t, &r);
        *y = r.year, *m = r.month, *d = r.day;
        return true;
    }
    const char *p = s;
    long a = str_to_long(p, &p, 10);
    if (*p != '-' && *p != '.')
        return false;
    char sep = *p;
    long b = str_to_long(p + 1, &p, 10), c = *p == sep ? str_to_long(p + 1, &p, 10) : now.year;
    if (sep == '-')
        *y = (int)a, *m = (int)b, *d = (int)c;
    else
        *d = (int)a, *m = (int)b, *y = (int)c;
    return *y >= 1970 && *m >= 1 && *m <= 12 && *d >= 1 && *d <= 31;
}

static bool parse_clock(const char *s, int *h, int *mi)
{
    const char *p = s;
    *h = (int)str_to_long(p, &p, 10);
    *mi = *p == ':' ? (int)str_to_long(p + 1, &p, 10) : 0;
    return !*p && *h >= 0 && *h < 24 && *mi >= 0 && *mi < 60;
}

/* the occurrences in [from, to) in order of time: (event, start) pairs */
struct occ {
    int ev;
    uint32_t at;
};

static int occurrences(uint32_t from, uint32_t to, struct occ *out, int max)
{
    int n = 0;
    for (int i = 0; i < event_count; i++) {
        const struct event *e = &events[i];
        uint32_t lo = from;
        for (int k = 0; k < 400 && n < max; k++) {
            uint32_t at = occurs(e, lo, to);
            if (!at)
                break;
            out[n++] = (struct occ){i, at};
            lo = at + (e->end - e->start);
            if (!e->freq)
                break;
        }
    }
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && out[j - 1].at > out[j].at; j--) {
            struct occ t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

COMMAND(events, NULL, "system",
        "events [DAYS] | add DATE [HH:MM [MINUTES]] TITLE... | delete N | import FILE.ics | setup URL USER PASSWORD "
        "| sync",
        "the calendar: events of the next days (7 unless DAYS), add and delete them, CalDAV sync")
{
    const char *sub = argc > 1 ? argv[1] : "";
    char err[128] = "";
    if (!strcmp(sub, "setup")) {
        if (argc < 5)
            return sh_error(sh, "events", "usage: events setup https://server/path/to/calendar/ USER PASSWORD");
        str_copy(dav.url, argv[2], sizeof(dav.url));
        str_copy(dav.user, argv[3], sizeof(dav.user));
        str_copy(dav.password, argv[4], sizeof(dav.password));
        dav_loaded = true;
        int rc = dav_save();
        if (rc)
            return sh_error(sh, "events", "%s", err_str(rc));
        sub = "sync";
    }
    if (!strcmp(sub, "sync")) {
        int got, sent;
        if (dav_sync(&got, &sent, err, sizeof(err)))
            return sh_error(sh, "events", "%s", err);
        sh_printf(sh, "%d events on the server, %d changes sent\n", got, sent);
        return 0;
    }
    load_events();
    if (!strcmp(sub, "add")) {
        int y, m, d, h = 0, mi = 0, i = 3;
        long minutes = 60;
        if (argc < 4 || !parse_date(argv[2], &y, &m, &d))
            return sh_error(sh, "events", "usage: events add 2026-12-24 [18:00 [90]] TITLE");
        bool allday = !parse_clock(argv[3], &h, &mi);
        if (!allday) {
            i = 4;
            long v;
            if (i < argc - 1 && str_parse_long(argv[i], &v) && v > 0) {
                minutes = v;
                i++;
            }
        }
        char title[200] = "";
        for (; i < argc; i++) {
            if (title[0])
                str_append(title, " ", sizeof(title));
            str_append(title, argv[i], sizeof(title));
        }
        if (!title[0])
            return sh_error(sh, "events", "the event needs a title");
        uint32_t start = day_start(y, m, d) + (uint32_t)(h * 3600 + mi * 60);
        uint32_t end = allday ? start + DAY : start + (uint32_t)minutes * 60;
        char file[72];
        int rc = write_event(title, start, end, allday, file, sizeof(file));
        if (rc)
            return sh_error(sh, "events", "%s", err_str(rc));
        struct event e = {.start = start, .end = end, .allday = allday};
        char w[48];
        when_text(&e, start, w, sizeof(w));
        sh_printf(sh, "added: %s  %s\n", w, title);
        return 0;
    }
    if (!strcmp(sub, "import")) {
        if (argc < 3)
            return sh_error(sh, "events", "usage: events import FILE.ics");
        char path[160], *data;
        sh_resolve(sh, argv[2], path, sizeof(path));
        if (vfs_read_all(path, &data, NULL))
            return sh_error(sh, "events", "cannot read %s", argv[2]);
        int count = 0;
        for (char *p = data; (p = strstr(p, "BEGIN:VEVENT"));) { /* each event of the file on its own */
            char *e = strstr(p, "END:VEVENT");
            if (!e)
                break;
            e += 10;
            struct event ev;
            char save = *e;
            *e = 0;
            if (parse_event(p, &ev)) {
                char d[PATH_MAX_LEN], file[72], out[PATH_MAX_LEN];
                cal_dir(d, sizeof(d));
                vfs_mkdirs(d);
                ksnprintf(file, sizeof(file), "import-%u-%d.ics", time_now(), count);
                cal_path(file, out, sizeof(out));
                size_t cap = strlen(p) + 200;
                char *one = kmalloc(cap);
                if (one) {
                    ksnprintf(one, cap, "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//SynthOS//Calendar//EN\r\n%s\r\n"
                                        "END:VCALENDAR\r\n", p);
                    vfs_write_all(out, one, strlen(one));
                    kfree(one);
                    count++;
                }
            }
            *e = save;
            p = e;
        }
        kfree(data);
        sh_printf(sh, "imported %d event%s\n", count, count == 1 ? "" : "s");
        return 0;
    }
    long days = 7;
    if (sub[0] && strcmp(sub, "delete") && (!str_parse_long(sub, &days) || days < 1 || days > 3660))
        return sh_error(sh, "events", "unknown: %s (add, delete, import, setup, sync, or a number of days)", sub);
    if (!strcmp(sub, "delete"))
        days = 366;
    struct rtc_time now;
    time_local(&now);
    uint32_t from = day_start(now.year, now.month, now.day);
    struct occ *list = kmalloc(sizeof(struct occ) * 400);
    if (!list)
        return sh_error(sh, "events", "%s", err_str(E_NOMEM));
    int n = occurrences(from, from + (uint32_t)days * DAY, list, 400);
    if (!strcmp(sub, "delete")) {
        long k;
        if (argc < 3 || !str_parse_long(argv[2], &k) || k < 1 || k > n) {
            kfree(list);
            return sh_error(sh, "events", "usage: events delete N (N from the list of 'events 366')");
        }
        char path[PATH_MAX_LEN];
        cal_path(events[list[k - 1].ev].file, path, sizeof(path));
        vfs_unlink(path);
        sh_printf(sh, "deleted: %s%s\n", events[list[k - 1].ev].title,
                  events[list[k - 1].ev].freq ? " (every time it repeats)" : "");
        kfree(list);
        return 0;
    }
    if (!n)
        sh_printf(sh, "nothing in the next %ld days\n", days);
    for (int i = 0; i < n; i++) {
        const struct event *e = &events[list[i].ev];
        char w[48];
        when_text(e, list[i].at, w, sizeof(w));
        sh_printf(sh, "%3d  %s  %s%s%s\n", i + 1, w, e->title, e->where[0] ? " @ " : "", e->where);
    }
    kfree(list);
    return 0;
}

/* ---- the window ---- */

#define SIDE_W 300

struct calwin {
    struct ui_state st;
    int year, month, day; /* the month shown and the day picked */
    struct ui_text title, clock, minutes;
    struct ui_text url, user, password;
    bool account_form;
    char status[128];
    bool syncing;
};

static struct window *cal_win;
static uint64_t loaded_at;

static int days_in(int y, int m)
{
    static const uint8_t n[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return m == 2 && ((y % 4 == 0 && y % 100) || y % 400 == 0) ? 29 : n[m - 1];
}

/* 0 = Monday */
static int weekday_of(int y, int m, int d)
{
    struct rtc_time t = {(uint16_t)y, (uint8_t)m, (uint8_t)d, 12, 0, 0};
    return (time_weekday(&t) + 6) % 7;
}

static void cal_sync(struct calwin *s)
{
    int got, sent;
    char err[128] = "";
    if (dav_sync(&got, &sent, err, sizeof(err)))
        ksnprintf(s->status, sizeof(s->status), "Could not sync: %s", err);
    else
        ksnprintf(s->status, sizeof(s->status), "Synced: %d events on the server", got);
    loaded_at = hal_ticks_ms();
}

static void add_event(struct calwin *s)
{
    int h = 0, mi = 0;
    bool allday = !s->clock.len;
    if (!allday && !parse_clock(s->clock.buf, &h, &mi)) {
        str_copy(s->status, "The time is HH:MM, like 14:30, or empty for all day", sizeof(s->status));
        return;
    }
    long minutes = 60;
    if (s->minutes.len && (!str_parse_long(s->minutes.buf, &minutes) || minutes < 1))
        minutes = 60;
    uint32_t start = day_start(s->year, s->month, s->day) + (uint32_t)(h * 3600 + mi * 60);
    char file[72];
    if (write_event(s->title.buf, start, allday ? start + DAY : start + (uint32_t)minutes * 60, allday, file,
                    sizeof(file))) {
        str_copy(s->status, "Could not save the event", sizeof(s->status));
        return;
    }
    ui_text_set(&s->title, "");
    ui_text_set(&s->clock, "");
    ui_text_set(&s->minutes, "");
    s->status[0] = 0;
    load_events();
    loaded_at = hal_ticks_ms();
    if (dav_loaded) /* up to the server straight away */
        s->syncing = true, wm_set_timer(cal_win, 30);
}

static void month_step(struct calwin *s, int step)
{
    s->month += step;
    if (s->month < 1)
        s->month = 12, s->year--;
    if (s->month > 12)
        s->month = 1, s->year++;
    s->day = MIN(s->day, days_in(s->year, s->month));
}

static void side_panel(struct ui *ui, struct calwin *s, struct rect r)
{
    ui_panel(ui, r, style.window);
    int x = r.x + 16, w = r.w - 32, y = r.y + 12;
    if (s->account_form) {
        ui_label(ui, (struct rect){x, y, w, 24}, "CalDAV account", &font_title, style.text, ALIGN_LEFT);
        ui_label(ui, (struct rect){x, y + 28, w, 34}, "The address of a calendar on Nextcloud, iCloud, Fastmail, "
                 "Yandex or another CalDAV server", &font_small, style.secondary, ALIGN_LEFT);
        s->password.password = true;
        s->url.complete = COMPLETE_URL;
        ui_textbox_hint(ui, (struct rect){x, y + 70, w, 30}, &s->url, "https://server/calendars/me/home/");
        ui_textbox_hint(ui, (struct rect){x, y + 108, w, 30}, &s->user, "User name");
        ui_textbox_hint(ui, (struct rect){x, y + 146, w, 30}, &s->password, "Password (an app password)");
        if (ui_button(ui, (struct rect){x, y + 188, 90, 28}, "Cancel"))
            s->account_form = false;
        if (ui_button_primary(ui, (struct rect){x + w - 110, y + 188, 110, 28}, "Connect") && s->url.len) {
            str_copy(dav.url, s->url.buf, sizeof(dav.url));
            str_copy(dav.user, s->user.buf, sizeof(dav.user));
            str_copy(dav.password, s->password.buf, sizeof(dav.password));
            dav_loaded = true;
            dav_save();
            s->account_form = false;
            s->syncing = true;
            str_copy(s->status, "Syncing...", sizeof(s->status));
            wm_set_timer(ui->win, 30);
        }
        return;
    }
    char head[64];
    ksnprintf(head, sizeof(head), "%s, %d %s", time_weekday_name((weekday_of(s->year, s->month, s->day) + 1) % 7),
              s->day, time_month_name(s->month));
    ui_label(ui, (struct rect){x, y, w, 24}, head, &font_title, style.text, ALIGN_LEFT);
    y += 36;
    uint32_t from = day_start(s->year, s->month, s->day);
    struct occ list[24];
    int n = occurrences(from, from + DAY, list, 24);
    if (!n)
        ui_label(ui, (struct rect){x, y, w, 20}, "No events", &font_sans, style.secondary, ALIGN_LEFT);
    for (int i = 0; i < n && y < r.y + r.h - 230; i++, y += 50) {
        const struct event *e = &events[list[i].ev];
        struct rect row = {x - 6, y, w + 12, 46};
        if (ui->c)
            gfx_round(ui->c, row, 8, ALPHA(style.accent, 40));
        if (ui->c)
            gfx_fill(ui->c, (struct rect){row.x, row.y + 6, 3, row.h - 12}, style.accent);
        char t[32];
        if (e->allday) {
            str_copy(t, "All day", sizeof(t));
        } else {
            struct rtc_time a, b;
            time_to_rtc(list[i].at + (uint32_t)zone(), &a);
            time_to_rtc(list[i].at + e->end - e->start + (uint32_t)zone(), &b);
            ksnprintf(t, sizeof(t), "%02u:%02u - %02u:%02u", a.hour, a.minute, b.hour, b.minute);
        }
        ui_label(ui, (struct rect){x + 6, y + 4, w - 40, 20}, e->title, &font_bold, style.text, ALIGN_LEFT);
        ui_label(ui, (struct rect){x + 6, y + 24, w - 40, 18}, e->where[0] ? e->where : t, &font_small,
                 style.secondary, ALIGN_LEFT);
        if (e->where[0])
            ui_label(ui, (struct rect){x + 6, y + 24, w - 40, 18}, t, &font_small, style.secondary, ALIGN_RIGHT);
        if (ui_symbol_button(ui, (struct rect){x + w - 28, y + 9, 28, 28}, SYM_TRASH, false)) {
            char path[PATH_MAX_LEN];
            cal_path(e->file, path, sizeof(path));
            vfs_unlink(path);
            load_events();
            if (dav_loaded)
                s->syncing = true, wm_set_timer(ui->win, 30);
            return;
        }
    }
    int fy = r.y + r.h - 214;
    ui_separator(ui, x, fy, w);
    ui_label(ui, (struct rect){x, fy + 10, w, 20}, "New event", &font_bold, style.text, ALIGN_LEFT);
    ui_textbox_hint(ui, (struct rect){x, fy + 36, w, 30}, &s->title, "Title");
    ui_textbox_hint(ui, (struct rect){x, fy + 74, w / 2 - 4, 30}, &s->clock, "Time: 14:30");
    ui_textbox_hint(ui, (struct rect){x + w / 2 + 4, fy + 74, w / 2 - 4, 30}, &s->minutes, "Minutes: 60");
    bool enter = ui->st->focus && ui_key(ui) == KEY_ENTER;
    if ((ui_button_primary(ui, (struct rect){x + w - 90, fy + 114, 90, 28}, "Add") || enter) && s->title.len) {
        add_event(s);
        ui->consumed = true;
    }
    ui_label(ui, (struct rect){x, fy + 150, w, 40}, s->status, &font_small,
             !str_ncasecmp(s->status, "Could", 5) || s->status[0] == 'T' ? style.error : style.secondary,
             ALIGN_LEFT);
}

static void cal_frame(struct ui *ui, void *data)
{
    struct calwin *s = data;
    int W = ui->win->surface.w, H = ui->win->surface.h;
    if (ui->e && ui->e->type == EV_TIMER) {
        wm_set_timer(ui->win, 0);
        ui->consumed = true;
        if (s->syncing) {
            s->syncing = false;
            cal_sync(s);
        }
    }
    if (hal_ticks_ms() - loaded_at > 30000) { /* a sync or the terminal may have changed the files */
        load_events();
        loaded_at = hal_ticks_ms();
    }
    struct rtc_time today;
    time_local(&today);
    int key = ui_key(ui);
    if (!ui->st->focus && (key == KEY_PGUP || key == KEY_PGDN)) {
        month_step(s, key == KEY_PGUP ? -1 : 1);
        ui->consumed = true;
    }
    struct rect main = {0, 0, W - SIDE_W, H};
    ui_panel(ui, main, style.content);
    char title[40];
    ksnprintf(title, sizeof(title), "%s %d", time_month_name(s->month), s->year);
    ui_label(ui, (struct rect){90, 10, 300, 30}, title, &font_title, style.text, ALIGN_LEFT);
    if (ui_symbol_button(ui, (struct rect){main.w - 140, 12, 28, 28}, SYM_LEFT, false))
        month_step(s, -1);
    if (ui_button(ui, (struct rect){main.w - 108, 12, 64, 28}, "Today")) {
        s->year = today.year, s->month = today.month, s->day = today.day;
    }
    if (ui_symbol_button(ui, (struct rect){main.w - 40, 12, 28, 28}, SYM_RIGHT, false))
        month_step(s, 1);
    if (ui_button(ui, (struct rect){main.w - 250, 12, 100, 28}, dav_loaded ? "Sync" : "Add Account")) {
        if (dav_loaded) {
            s->syncing = true;
            str_copy(s->status, "Syncing...", sizeof(s->status));
            wm_set_timer(ui->win, 30);
        } else {
            s->account_form = true;
        }
    }
    static const char *const heads[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    int gx = 12, gy = TOOLBAR_HEIGHT + 24, gw = main.w - 24, cw = gw / 7;
    for (int i = 0; i < 7; i++)
        ui_label(ui, (struct rect){gx + i * cw, gy - 20, cw - 8, 16}, heads[i], &font_small, style.secondary,
                 ALIGN_RIGHT);
    int first = weekday_of(s->year, s->month, 1), count = days_in(s->year, s->month);
    int rows = (first + count + 6) / 7, ch = (H - gy - 12) / rows;
    uint32_t month_from = day_start(s->year, s->month, 1);
    struct occ *occ = kmalloc(sizeof(struct occ) * 256);
    int on = occ ? occurrences(month_from, month_from + (uint32_t)count * DAY, occ, 256) : 0;
    for (int day = 1; day <= count; day++) {
        int slot = first + day - 1;
        struct rect cell = {gx + (slot % 7) * cw, gy + (slot / 7) * ch, cw - 2, ch - 2};
        bool picked = day == s->day, is_today = day == today.day && s->month == today.month &&
                                                s->year == today.year;
        if (ui->c) {
            gfx_round(ui->c, cell, 6, picked ? ALPHA(style.accent, 50) : slot % 7 >= 5 ? style.zebra : style.group);
            if (picked)
                gfx_round_frame(ui->c, cell, 6, style.accent);
            char num[4];
            ksnprintf(num, sizeof(num), "%d", day);
            struct rect nr = {cell.x + cell.w - 30, cell.y + 4, 24, 22};
            if (is_today)
                gfx_circle(ui->c, nr.x + 12, nr.y + 11, 11, style.accent);
            gfx_text_box(ui->c, nr, &font_bold, num, is_today ? style.accent_text : style.text, ALIGN_CENTER);
            uint32_t ds = month_from + (uint32_t)(day - 1) * DAY;
            int shown = 0, more = 0;
            for (int i = 0; i < on; i++) {
                const struct event *e = &events[occ[i].ev];
                if (occ[i].at >= ds + DAY || occ[i].at + (e->end - e->start) <= ds)
                    continue;
                if (cell.y + 30 + (shown + 1) * 18 > cell.y + cell.h) {
                    more++;
                    continue;
                }
                struct rect chip = {cell.x + 4, cell.y + 28 + shown * 18, cell.w - 8, 16};
                gfx_round(ui->c, chip, 4, e->allday ? ALPHA(style.accent, 160) : ALPHA(style.accent, 60));
                gfx_text_box(ui->c, (struct rect){chip.x + 4, chip.y, chip.w - 6, chip.h}, &font_small, e->title,
                             e->allday ? style.accent_text : style.text, ALIGN_LEFT);
                shown++;
            }
            if (more) {
                char m[16];
                ksnprintf(m, sizeof(m), "+%d more", more);
                gfx_text_box(ui->c, (struct rect){cell.x + 6, cell.y + cell.h - 16, cell.w - 10, 14}, &font_small, m,
                             style.secondary, ALIGN_LEFT);
            }
        }
        if (ui->e && ui->e->type == EV_MOUSE_DOWN && rect_contains(cell, ui->e->x, ui->e->y)) {
            s->day = day;
            s->account_form = false;
            ui->consumed = true;
        }
    }
    kfree(occ);
    if (ui->e && ui->e->type == EV_WHEEL && ui->e->x < main.w) {
        month_step(s, ui->e->wheel > 0 ? -1 : 1);
        ui->consumed = true;
    }
    side_panel(ui, s, (struct rect){W - SIDE_W, 0, SIDE_W, H});
}

static void cal_paint(struct window *w, struct canvas *c)
{
    struct calwin *s = w->data;
    ui_run(w, &s->st, c, NULL, cal_frame, s);
}

static void cal_event(struct window *w, struct gui_event *e)
{
    struct calwin *s = w->data;
    ui_run(w, &s->st, NULL, e, cal_frame, s);
}

static void cal_destroy(struct window *w)
{
    if (cal_win == w)
        cal_win = NULL;
    kfree(w->data);
}

static const struct window_ops cal_ops = {cal_paint, cal_event, NULL, cal_destroy};

/* arg: a day to show, "YYYY-MM-DD" (the calendar in Notification Center), or none for today */
static bool parse_day(const char *arg, int *y, int *m, int *d)
{
    if (!arg || strlen(arg) < 10 || arg[4] != '-' || arg[7] != '-')
        return false;
    int v[3] = {0, 0, 0}, at[3] = {0, 5, 8}, len[3] = {4, 2, 2};
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < len[k]; i++) {
            char c = arg[at[k] + i];
            if (c < '0' || c > '9')
                return false;
            v[k] = v[k] * 10 + c - '0';
        }
    if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31)
        return false;
    *y = v[0], *m = v[1], *d = v[2];
    return true;
}

static void launch(const char *arg)
{
    int y, m, d;
    bool day = parse_day(arg, &y, &m, &d);
    if (cal_win && wm_window_alive(cal_win)) {
        if (day) {
            struct calwin *s = cal_win->data;
            s->year = y, s->month = m, s->day = d;
            wm_invalidate(cal_win);
        }
        wm_show(cal_win);
        return;
    }
    struct calwin *s = kzalloc(sizeof(*s));
    if (!s)
        return;
    struct rtc_time t;
    time_local(&t);
    s->year = t.year, s->month = t.month, s->day = t.day;
    if (day)
        s->year = y, s->month = m, s->day = d;
    if (!dav_loaded)
        dav_load();
    load_events();
    loaded_at = hal_ticks_ms();
    cal_win = wm_open("Calendar", ICON_CALENDAR, 1000, 660, &cal_ops, s, WIN_RESIZABLE | WIN_FULLSIZE | WIN_NOTITLE);
    if (!cal_win) {
        kfree(s);
        return;
    }
    cal_win->toolbar_h = TOOLBAR_HEIGHT;
}

/* reminders: a notification ten minutes before each event that has a time */
static void tick(void)
{
    static uint64_t next;
    static uint32_t told[16];
    static int told_n;
    uint64_t now_ms = hal_ticks_ms();
    if (now_ms < next)
        return;
    next = now_ms + 20000;
    if (!events || now_ms - loaded_at > 120000) {
        load_events();
        loaded_at = now_ms;
    }
    uint32_t now = time_now();
    struct occ list[8];
    int n = occurrences(now, now + 10 * 60 + 1, list, 8);
    for (int i = 0; i < n; i++) {
        const struct event *e = &events[list[i].ev];
        if (e->allday || list[i].at < now)
            continue;
        uint32_t key = list[i].at ^ (uint32_t)list[i].ev * 2654435761u;
        bool done = false;
        for (int k = 0; k < told_n && !done; k++)
            done = told[k] == key;
        if (done)
            continue;
        told[told_n++ % 16] = key;
        told_n = told_n > 16 ? 16 : told_n;
        char text[160];
        struct rtc_time t;
        time_to_rtc(list[i].at + (uint32_t)zone(), &t);
        ksnprintf(text, sizeof(text), "%s at %02u:%02u%s%s", e->title, t.hour, t.minute, e->where[0] ? ", " : "",
                  e->where);
        gui_notify("Calendar", text);
    }
}

static const struct command *const commands[] = {&cmddef_events};
static const struct module_ext ext = {commands, ARRAY_SIZE(commands), NULL, NULL, NULL, NULL, NULL, NULL, NULL};
static const struct gui_app calendar_app = {
    .name = "Calendar", .description = "Your events by month, with reminders and CalDAV sync",
    .icon = ICON_CALENDAR, .launch = launch};
GUI_APP_FULL(&calendar_app, tick, &ext);
