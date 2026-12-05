/* Reading a message (RFC 5322 and MIME): headers unfolded and their =?charset?B/Q?...?= words decoded, the text of the
   body found in its parts (plain text first, HTML without its tags otherwise), base64 and quoted-printable undone, and
   the text turned into UTF-8 from UTF-8, ASCII, Latin-1, Windows-1251 or KOI8-R. Attachments are listed by name. */

static const uint16_t cp1251_high[64] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409, 0x2039, 0x040A,
    0x040C, 0x040B, 0x040F, 0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x0020, 0x2122,
    0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F, 0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6,
    0x00A7, 0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407, 0x00B0, 0x00B1, 0x0406, 0x0456,
    0x0491, 0x00B5, 0x00B6, 0x00B7, 0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457};

/* KOI8-R 0xC0..0xDF: the small Cyrillic letters in its own order; 0xE0..0xFF are the same letters in capitals */
static const uint16_t koi8_small[32] = {
    0x044E, 0x0430, 0x0431, 0x0446, 0x0434, 0x0435, 0x0444, 0x0433, 0x0445, 0x0438, 0x0439, 0x043A, 0x043B,
    0x043C, 0x043D, 0x043E, 0x043F, 0x044F, 0x0440, 0x0441, 0x0442, 0x0443, 0x0436, 0x0432, 0x044C, 0x044B,
    0x0437, 0x0448, 0x044D, 0x0449, 0x0447, 0x044A};

enum charset { CS_UTF8, CS_LATIN1, CS_CP1251, CS_KOI8 };

static enum charset charset_of(const char *name)
{
    if (!str_ncasecmp(name, "windows-1251", 12) || !str_ncasecmp(name, "cp1251", 6))
        return CS_CP1251;
    if (!str_ncasecmp(name, "koi8", 4))
        return CS_KOI8;
    if (!str_ncasecmp(name, "iso-8859-1", 10) || !str_ncasecmp(name, "latin1", 6) ||
        !str_ncasecmp(name, "windows-1252", 12))
        return CS_LATIN1;
    return CS_UTF8;
}

static uint32_t koi8_char(uint8_t b)
{
    uint32_t cp = koi8_small[b & 31];
    return b >= 0xe0 ? cp - 0x20 : cp;
}

/* bytes in charset cs -> UTF-8 appended at out[*o] */
static void to_utf8(enum charset cs, const uint8_t *in, size_t n, char *out, size_t *o, size_t cap)
{
    for (size_t i = 0; i < n && *o + 4 < cap; i++) {
        uint8_t b = in[i];
        if (b < 0x80 || cs == CS_UTF8) {
            out[(*o)++] = (char)b;
            continue;
        }
        uint32_t cp = b;
        if (cs == CS_CP1251)
            cp = b >= 0xc0 ? 0x410 + (b - 0xc0u) : cp1251_high[b - 0x80];
        else if (cs == CS_KOI8)
            cp = b >= 0xc0 ? koi8_char(b) : b == 0xa3 ? 0x451 : b == 0xb3 ? 0x401 : '?';
        *o += utf8_encode(cp, out + *o);
    }
    out[*o] = 0;
}

static int hex_val(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                                                                       : -1;
}

/* quoted-printable; underscores are spaces in headers */
static size_t qp_decode(const char *in, size_t n, uint8_t *out, bool header)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '=' && i + 2 < n + 1) {
            if (i + 1 < n && (in[i + 1] == '\r' || in[i + 1] == '\n')) { /* soft line break */
                i += in[i + 1] == '\r' && i + 2 < n && in[i + 2] == '\n' ? 2 : 1;
                continue;
            }
            int h = i + 2 < n ? hex_val(in[i + 1]) : -1, l = i + 2 < n ? hex_val(in[i + 2]) : -1;
            if (h >= 0 && l >= 0) {
                out[o++] = (uint8_t)(h << 4 | l);
                i += 2;
                continue;
            }
        }
        out[o++] = header && in[i] == '_' ? ' ' : (uint8_t)in[i];
    }
    return o;
}

/* a header's value: unfolded, encoded words decoded, into UTF-8 */
static bool mime_header(const char *msg, size_t len, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name), i = 0;
    out[0] = 0;
    while (i < len) {
        if (msg[i] == '\r' || msg[i] == '\n') /* the blank line: the headers end */
            return false;
        bool hit = i + nl < len && !str_ncasecmp(msg + i, name, nl) && msg[i + nl] == ':';
        if (!hit) {
            while (i < len && msg[i] != '\n')
                i++;
            i++;
            continue;
        }
        i += nl + 1;
        char raw[1024];
        size_t r = 0;
        while (i < len && r + 1 < sizeof(raw)) { /* unfold: a line starting with a space goes on */
            if (msg[i] == '\r') {
                i++;
                continue;
            }
            if (msg[i] == '\n') {
                if (i + 1 < len && (msg[i + 1] == ' ' || msg[i + 1] == '\t')) {
                    i++;
                    continue;
                }
                break;
            }
            raw[r++] = msg[i++];
        }
        raw[r] = 0;
        size_t o = 0;
        const char *p = raw;
        while (*p == ' ' || *p == '\t')
            p++;
        bool after_word = false;
        while (*p && o + 4 < cap) {
            const char *q, *e;
            if (p[0] == '=' && p[1] == '?' && (q = strchr(p + 2, '?')) && (q[1] == 'B' || q[1] == 'b' || q[1] == 'Q' ||
                q[1] == 'q') && q[2] == '?' && (e = strstr(q + 3, "?="))) {
                char cs[24];
                str_copy(cs, p + 2, MIN(sizeof(cs), (size_t)(q - p - 1)));
                uint8_t dec[512];
                size_t dn = (size_t)(e - q - 3);
                dn = MIN(dn, sizeof(dec) - 1);
                dn = q[1] == 'B' || q[1] == 'b' ? b64_decode(q + 3, dn, dec) : qp_decode(q + 3, dn, dec, true);
                to_utf8(charset_of(cs), dec, dn, out, &o, cap);
                p = e + 2;
                after_word = true;
                const char *s = p; /* spaces between two encoded words are dropped */
                while (*s == ' ' || *s == '\t')
                    s++;
                if (s[0] == '=' && s[1] == '?')
                    p = s;
                continue;
            }
            after_word = false;
            out[o++] = *p++;
        }
        UNUSED(after_word);
        out[o] = 0;
        return true;
    }
    return false;
}

/* a parameter of a header value: charset="utf-8" -> utf-8 */
static bool mime_param(const char *value, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name);
    for (const char *p = value; *p; p++) {
        if ((p == value || p[-1] == ';' || p[-1] == ' ' || p[-1] == '\t') && !str_ncasecmp(p, name, nl) &&
            p[nl] == '=') {
            p += nl + 1;
            bool quoted = *p == '"';
            p += quoted;
            size_t o = 0;
            while (*p && o + 1 < cap && (quoted ? *p != '"' : (*p != ';' && *p != ' ')))
                out[o++] = *p++;
            out[o] = 0;
            return true;
        }
    }
    out[0] = 0;
    return false;
}

static size_t body_start(const char *msg, size_t len)
{
    for (size_t i = 0; i + 1 < len; i++) {
        if (msg[i] == '\n' && msg[i + 1] == '\n')
            return i + 2;
        if (msg[i] == '\n' && msg[i + 1] == '\r' && i + 2 < len && msg[i + 2] == '\n')
            return i + 3;
    }
    return len;
}

/* HTML to text: tags dropped, <br> and </p> as line breaks, a few entities, <style> and <script> skipped */
static size_t html_text(char *s, size_t n)
{
    size_t o = 0;
    bool space = false;
    for (size_t i = 0; i < n;) {
        if (s[i] == '<') {
            bool brk = !str_ncasecmp(s + i, "<br", 3) || !str_ncasecmp(s + i, "</p", 3) ||
                       !str_ncasecmp(s + i, "</div", 5) || !str_ncasecmp(s + i, "</tr", 4) ||
                       !str_ncasecmp(s + i, "</h", 3) || !str_ncasecmp(s + i, "<li", 3);
            const char *skip = !str_ncasecmp(s + i, "<style", 6) ? "</style" : !str_ncasecmp(s + i, "<script", 7)
                                                                                   ? "</script" : NULL;
            if (skip) {
                size_t k = strlen(skip);
                while (i < n && str_ncasecmp(s + i, skip, k))
                    i++;
            }
            while (i < n && s[i] != '>')
                i++;
            i++;
            if (brk && o && s[o - 1] != '\n')
                s[o++] = '\n';
            space = false;
            continue;
        }
        char c = s[i];
        if (c == '&') {
            static const struct {
                const char *name;
                char ch;
            } ents[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}, {"&nbsp;", ' '}};
            bool hit = false;
            for (size_t e = 0; e < ARRAY_SIZE(ents) && !hit; e++) {
                size_t k = strlen(ents[e].name);
                if (!str_ncasecmp(s + i, ents[e].name, k)) {
                    c = ents[e].ch;
                    i += k;
                    hit = true;
                }
            }
            if (!hit)
                i++;
        } else {
            i++;
        }
        if (c == '\r')
            continue;
        if (c == ' ' || c == '\t' || c == '\n') {
            if (!space && o && s[o - 1] != '\n')
                s[o++] = ' ';
            space = true;
            continue;
        }
        space = false;
        s[o++] = c;
    }
    s[o] = 0;
    return o;
}

struct mime_out {
    char *text;
    size_t len, cap;
    bool html; /* the text came from HTML */
    char attachments[256]; /* names, ", " between */
};

/* one part (headers + body) into m: text parts decoded, multiparts walked */
static void mime_part(const char *part, size_t len, struct mime_out *m, int depth)
{
    char type[256], enc[40], disp[256], name[96];
    if (!mime_header(part, len, "Content-Type", type, sizeof(type)))
        str_copy(type, "text/plain", sizeof(type));
    mime_header(part, len, "Content-Transfer-Encoding", enc, sizeof(enc));
    mime_header(part, len, "Content-Disposition", disp, sizeof(disp));
    size_t at = body_start(part, len);
    const char *body = part + at;
    size_t blen = len - at;
    if (!str_ncasecmp(type, "multipart/", 10) && depth < 6) {
        char boundary[100], mark[104];
        if (!mime_param(type, "boundary", boundary, sizeof(boundary)))
            return;
        ksnprintf(mark, sizeof(mark), "--%s", boundary);
        size_t ml = strlen(mark);
        bool alternative = !str_ncasecmp(type, "multipart/alternative", 21);
        const char *p = body, *end = body + blen;
        const char *start = NULL;
        while (p + ml <= end) {
            if ((p == body || p[-1] == '\n') && !strncmp(p, mark, ml)) {
                if (start) {
                    size_t before = m->len;
                    bool was_html = m->html;
                    mime_part(start, (size_t)(p - start), m, depth + 1);
                    if (alternative && m->len > before && !m->html) /* the plain version is enough */
                        return;
                    if (alternative && m->len > before && m->html && !was_html && before) {
                        m->len = before; /* keep the plain one already there */
                        m->text[before] = 0;
                        m->html = false;
                    }
                }
                if (p + ml + 1 < end && p[ml] == '-' && p[ml + 1] == '-')
                    return;
                while (p < end && *p != '\n')
                    p++;
                start = ++p;
                continue;
            }
            p++;
        }
        return;
    }
    bool attached = !str_ncasecmp(disp, "attachment", 10);
    if (mime_param(disp, "filename", name, sizeof(name)) || mime_param(type, "name", name, sizeof(name)))
        attached = attached || str_ncasecmp(type, "text/", 5);
    if (attached || (str_ncasecmp(type, "text/plain", 10) && str_ncasecmp(type, "text/html", 9))) {
        if (!name[0] || !attached)
            str_copy(name, str_ncasecmp(type, "text/", 5) ? "(attachment)" : "", sizeof(name));
        if (name[0]) {
            if (m->attachments[0])
                str_append(m->attachments, ", ", sizeof(m->attachments));
            str_append(m->attachments, name, sizeof(m->attachments));
        }
        return;
    }
    bool html = !str_ncasecmp(type, "text/html", 9);
    if (m->len && html) /* a plain text is there already */
        return;
    uint8_t *raw = kmalloc(blen + 1);
    if (!raw)
        return;
    size_t n = !str_casecmp(enc, "base64") ? b64_decode(body, blen, raw)
               : !str_casecmp(enc, "quoted-printable") ? qp_decode(body, blen, raw, false)
                                                       : (memcpy(raw, body, blen), blen);
    char cs[32];
    mime_param(type, "charset", cs, sizeof(cs));
    size_t from = m->len;
    to_utf8(charset_of(cs), raw, n, m->text, &m->len, m->cap);
    kfree(raw);
    if (html) {
        m->len = from + html_text(m->text + from, m->len - from);
        m->html = true;
    } else { /* CRLF -> LF */
        size_t o = from;
        for (size_t i = from; i < m->len; i++)
            if (m->text[i] != '\r')
                m->text[o++] = m->text[i];
        m->len = o;
        m->text[o] = 0;
    }
}

static const char *const month_abbr[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

/* "Thu, 4 Dec 2026 10:20:30 +0300" -> seconds since 1970 UTC, or 0 */
static uint32_t mime_date(const char *s)
{
    const char *p = strchr(s, ',');
    p = p ? p + 1 : s;
    while (*p == ' ')
        p++;
    struct rtc_time t = {0};
    t.day = (uint8_t)str_to_long(p, &p, 10);
    while (*p == ' ')
        p++;
    for (int i = 0; i < 12; i++)
        if (!str_ncasecmp(p, month_abbr[i], 3))
            t.month = (uint8_t)(i + 1);
    while (*p && *p != ' ')
        p++;
    t.year = (uint16_t)str_to_long(p, &p, 10);
    t.hour = (uint8_t)str_to_long(p, &p, 10);
    if (*p == ':')
        t.minute = (uint8_t)str_to_long(p + 1, &p, 10);
    if (*p == ':')
        t.second = (uint8_t)str_to_long(p + 1, &p, 10);
    if (!t.month || !t.day || t.year < 1970)
        return 0;
    uint32_t when = time_from_rtc(&t);
    while (*p == ' ')
        p++;
    if (*p == '+' || *p == '-') {
        long z = str_to_long(p + 1, NULL, 10);
        long secs = (z / 100 * 60 + z % 100) * 60;
        when = *p == '+' ? when - (uint32_t)secs : when + (uint32_t)secs;
    }
    return when;
}

/* "Name <a@b>" -> Name, or the address when there is no name */
static void mime_who(const char *from, char *out, size_t cap)
{
    const char *lt = strchr(from, '<');
    if (lt && lt > from) {
        size_t n = (size_t)(lt - from);
        while (n && (from[n - 1] == ' ' || from[n - 1] == '"'))
            n--;
        const char *s = from;
        while (*s == '"' && n) {
            s++;
            n--;
        }
        str_copy(out, s, MIN(cap, n + 1));
        if (out[0])
            return;
    }
    if (lt) {
        const char *gt = strchr(lt, '>');
        str_copy(out, lt + 1, MIN(cap, gt ? (size_t)(gt - lt) : cap));
        return;
    }
    str_copy(out, from, cap);
}
