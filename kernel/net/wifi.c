/* The Wi-Fi station: finds networks (beacons and probe answers on every channel), joins one (open system
   authentication and association), does the WPA2-Personal 4-way and group key handshakes and seals and opens every
   data frame with CCMP. To the rest of the network stack it is an Ethernet card called wlanN: DHCP, ARP, IPv6 and TCP
   run on it unchanged. Drivers only move 802.11 frames (struct wifi_radio). Networks joined once are remembered in
   /home/etc/wifi.conf (the name and the key made from the password, never the password) and joined again by
   themselves. 64-bit kernel only. */
#ifdef __x86_64__
#include <synth/command.h>
#include <synth/crypto.h>
#include <synth/error.h>
#include <synth/fmt.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/net.h>
#include <synth/shell.h>
#include <synth/string.h>
#include <synth/vfs.h>
#include <synth/wifi.h>

#include "net.h"

#define KNOWN_FILE "/home/etc/wifi.conf"
#define MAX_BSS 32
#define MAX_KNOWN 16
#define FRAME_MAX 2400
#define BEACON_LOSS_MS 8000
#define AUTO_JOIN_MS 60000

enum { STEP_AUTH, STEP_ASSOC };

struct known {
    char ssid[33];
    uint8_t pmk[32];
    bool open;
};

static struct wifi_radio *radio;
static struct netdev dev;
static bool off;
static enum wifi_state state = WIFI_NONE;
static int tuned;
static uint16_t seq;
static char error[96];

static struct wifi_network bss[MAX_BSS];
static int bss_count;

static const uint8_t channels[] = {1,   2,   3,   4,   5,   6,   7,   8,   9,   10,  11,  12,  13,  36,
                                   40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116, 120, 124,
                                   128, 132, 136, 140, 149, 153, 157, 161, 165};
static unsigned scan_at;
static uint64_t dwell_until;
static bool scan_then_join, scan_here;

/* the network being joined or joined */
static struct wifi_network cur;
static char want[33];
static uint8_t pmk[32];
static bool want_open, user_left;
static int step, tries;
static uint64_t step_until, last_beacon, next_auto;
static int handshake; /* the last message of the 4-way handshake sent: 0, 2 or 4 */

/* keys */
static uint8_t kck[16], kek[16], anonce[32], snonce[32];
static struct aes tk, gtk[4];
static bool tk_ok, gtk_ok[4];
static uint8_t gtk_index;
static uint64_t tx_pn, rx_pn[17], rx_gpn[4], replay;
static bool replay_seen;
static uint32_t rekeys;

static struct known known[MAX_KNOWN];
static int known_count;
static bool known_loaded;

static uint8_t rxbuf[FRAME_MAX];

static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
static const uint8_t ieee_oui[3] = {0x00, 0x0f, 0xac};
static const uint8_t rsn_ie[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                                 1,  0,  0, 0x0f, 0xac, 2, 0, 0}; /* CCMP for both, PSK */
static const uint8_t rates_24[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6c};
static const uint8_t rates_5[] = {1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};

const char *wifi_security_name(enum wifi_security s)
{
    return s == WIFI_OPEN ? "open" : s == WIFI_WPA2 ? "WPA2" : s == WIFI_WPA3 ? "WPA3 only" : "WEP/WPA/Enterprise";
}

static bool usable(enum wifi_security s)
{
    return s == WIFI_OPEN || s == WIFI_WPA2;
}

static uint64_t now_ms(void)
{
    return hal_ticks_ms();
}

/* ---- remembered networks */

static uint8_t hexval(char c)
{
    return (uint8_t)(c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
}

static void known_load(void)
{
    if (known_loaded)
        return;
    known_loaded = true;
    char *text;
    size_t size;
    if (vfs_read_all(KNOWN_FILE, &text, &size))
        return;
    /* a line a network: the name in hex, a space, then the key in hex or "open" */
    for (char *line = text; line && *line && known_count < MAX_KNOWN;) {
        char *end = strchr(line, '\n');
        if (end)
            *end++ = 0;
        char *space = strchr(line, ' ');
        size_t n = space ? (size_t)(space - line) / 2 : 0;
        if (space && n && n <= 32 && line[0] != '#') {
            struct known *k = &known[known_count];
            memset(k, 0, sizeof(*k));
            for (size_t i = 0; i < n; i++)
                k->ssid[i] = (char)(hexval(line[2 * i]) << 4 | hexval(line[2 * i + 1]));
            k->open = !strncmp(space + 1, "open", 4);
            if (!k->open && strlen(space + 1) >= 64)
                for (int i = 0; i < 32; i++)
                    k->pmk[i] = (uint8_t)(hexval(space[1 + 2 * i]) << 4 | hexval(space[2 + 2 * i]));
            if (k->open || strlen(space + 1) >= 64)
                known_count++;
        }
        line = end;
    }
    kfree(text);
}

static void known_save(void)
{
    char *text = kmalloc((size_t)MAX_KNOWN * 140 + 64);
    if (!text)
        return;
    size_t at = (size_t)ksnprintf(text, 64, "# Wi-Fi networks SynthOS joins by itself\n");
    for (int i = 0; i < known_count; i++) {
        for (const char *p = known[i].ssid; *p; p++)
            at += (size_t)ksnprintf(text + at, 3, "%02x", (uint8_t)*p);
        text[at++] = ' ';
        if (known[i].open)
            at += (size_t)ksnprintf(text + at, 8, "open");
        else
            for (int k = 0; k < 32; k++)
                at += (size_t)ksnprintf(text + at, 3, "%02x", known[i].pmk[k]);
        text[at++] = '\n';
    }
    vfs_mkdirs("/home/etc");
    vfs_write_all(KNOWN_FILE, text, at);
    kfree(text);
}

static struct known *known_find(const char *ssid)
{
    known_load();
    for (int i = 0; i < known_count; i++)
        if (!strcmp(known[i].ssid, ssid))
            return &known[i];
    return NULL;
}

static void known_add(const char *ssid, const uint8_t *key, bool open)
{
    struct known *k = known_find(ssid);
    if (!k) {
        if (known_count == MAX_KNOWN)
            memmove(known, known + 1, sizeof(known[0]) * (MAX_KNOWN - 1));
        else
            known_count++;
        k = &known[known_count - 1];
    }
    memset(k, 0, sizeof(*k));
    str_copy(k->ssid, ssid, sizeof(k->ssid));
    k->open = open;
    if (!open)
        memcpy(k->pmk, key, 32);
    known_save();
}

int wifi_forget(const char *ssid)
{
    struct known *k = known_find(ssid);
    if (!k)
        return E_NOENT;
    memmove(k, k + 1, sizeof(*k) * (size_t)(known + known_count - k - 1));
    known_count--;
    known_save();
    return 0;
}

int wifi_known(char names[][33], int max)
{
    known_load();
    int n = MIN(max, known_count);
    for (int i = 0; i < n; i++)
        str_copy(names[i], known[i].ssid, 33);
    return n;
}

/* ---- frames out */

static int header(uint8_t *f, uint8_t fc0, uint8_t fc1, const uint8_t *a1, const uint8_t *a3)
{
    f[0] = fc0;
    f[1] = fc1;
    f[2] = f[3] = 0;
    memcpy(f + 4, a1, 6);
    memcpy(f + 10, radio->mac, 6);
    memcpy(f + 16, a3, 6);
    uint16_t sc = (uint16_t)((seq++ & 0xfff) << 4);
    f[22] = (uint8_t)sc;
    f[23] = (uint8_t)(sc >> 8);
    return 24;
}

static int put_ie(uint8_t *p, uint8_t id, const void *data, size_t n)
{
    p[0] = id;
    p[1] = (uint8_t)n;
    memcpy(p + 2, data, n);
    return (int)n + 2;
}

static int put_rates(uint8_t *p, int channel)
{
    const uint8_t *r = channel > 14 ? rates_5 : rates_24;
    size_t n = channel > 14 ? sizeof(rates_5) : sizeof(rates_24);
    memcpy(p, r, n);
    return (int)n;
}

static void send_probe(const char *ssid)
{
    uint8_t f[128];
    int n = header(f, 0x40, 0, broadcast, broadcast);
    n += put_ie(f + n, 0, ssid, ssid ? strlen(ssid) : 0);
    n += put_rates(f + n, tuned);
    radio->tx(radio, f, (size_t)n);
}

static void send_auth(void)
{
    uint8_t f[32];
    int n = header(f, 0xb0, 0, cur.bssid, cur.bssid);
    static const uint8_t body[6] = {0, 0, 1, 0, 0, 0}; /* open system, sequence 1 */
    memcpy(f + n, body, 6);
    radio->tx(radio, f, (size_t)n + 6);
}

static void send_assoc(void)
{
    uint8_t f[160];
    int n = header(f, 0x00, 0, cur.bssid, cur.bssid);
    uint16_t cap = 0x0001 | 0x0020 | (cur.security != WIFI_OPEN ? 0x0010 : 0); /* ESS, short preamble, privacy */
    f[n++] = (uint8_t)cap;
    f[n++] = (uint8_t)(cap >> 8);
    f[n++] = 10; /* listen interval */
    f[n++] = 0;
    n += put_ie(f + n, 0, cur.ssid, strlen(cur.ssid));
    n += put_rates(f + n, cur.channel);
    if (cur.security == WIFI_WPA2) {
        memcpy(f + n, rsn_ie, sizeof(rsn_ie));
        n += (int)sizeof(rsn_ie);
    }
    radio->tx(radio, f, (size_t)n);
}

static void send_deauth(uint16_t reason)
{
    uint8_t f[32];
    int n = header(f, 0xc0, 0, cur.bssid, cur.bssid);
    f[n++] = (uint8_t)reason;
    f[n++] = (uint8_t)(reason >> 8);
    radio->tx(radio, f, (size_t)n);
}

/* CCMP: the nonce and the authenticated header of a data frame */
static void ccmp_nonce(uint8_t nonce[13], uint8_t priority, const uint8_t *a2, uint64_t pn)
{
    nonce[0] = priority;
    memcpy(nonce + 1, a2, 6);
    for (int i = 0; i < 6; i++)
        nonce[7 + i] = (uint8_t)(pn >> (8 * (5 - i)));
}

static size_t ccmp_aad(const uint8_t *f, bool qos, uint8_t *a)
{
    a[0] = f[0] & 0x8f;            /* subtype bits 4-6 masked */
    a[1] = (f[1] & 0xc7) | 0x40;   /* retry, power management and more data masked; protected */
    memcpy(a + 2, f + 4, 18);
    a[20] = f[22] & 0x0f;          /* the fragment number only */
    a[21] = 0;
    if (!qos)
        return 22;
    a[22] = f[24] & 0x0f;
    a[23] = 0;
    return 24;
}

static int data_out(const uint8_t *dst, uint16_t type, const void *data, size_t n)
{
    if (n > NET_MTU + 64)
        return E_INVAL;
    uint8_t *f = kmalloc(24 + 8 + 8 + n + 8);
    if (!f)
        return E_NOMEM;
    bool sealed = tk_ok;
    int h = header(f, 0x08, (uint8_t)(0x01 | (sealed ? 0x40 : 0)), cur.bssid, dst);
    uint8_t *body = f + h + (sealed ? 8 : 0);
    static const uint8_t llc[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
    memcpy(body, llc, 6);
    body[6] = (uint8_t)(type >> 8);
    body[7] = (uint8_t)type;
    memcpy(body + 8, data, n);
    size_t length = (size_t)h + 8 + n;
    if (sealed) {
        uint64_t pn = ++tx_pn;
        uint8_t *c = f + h;
        c[0] = (uint8_t)pn;
        c[1] = (uint8_t)(pn >> 8);
        c[2] = 0;
        c[3] = 0x20; /* extended IV, key 0 */
        for (int i = 0; i < 4; i++)
            c[4 + i] = (uint8_t)(pn >> (16 + 8 * i));
        uint8_t nonce[13], aad[24];
        ccmp_nonce(nonce, 0, radio->mac, pn);
        size_t al = ccmp_aad(f, false, aad);
        ccm_seal(&tk, nonce, aad, al, body, 8 + n, body, body + 8 + n);
        length += 8 + 8;
    }
    int err = radio->tx(radio, f, length);
    kfree(f);
    return err < 0 ? err : 0;
}

/* ---- state changes */

static void forget_keys(void)
{
    tk_ok = false;
    memset(gtk_ok, 0, sizeof(gtk_ok));
    memset(kck, 0, sizeof(kck));
    memset(kek, 0, sizeof(kek));
    memset(&tk, 0, sizeof(tk));
    memset(gtk, 0, sizeof(gtk));
    tx_pn = replay = 0;
    memset(rx_pn, 0, sizeof(rx_pn));
    memset(rx_gpn, 0, sizeof(rx_gpn));
    replay_seen = false;
    handshake = 0;
}

static void unconfigure(void)
{
    struct net_iface *ifc = net_iface_of(&dev);
    if (ifc && ifc->configured)
        net_configure(ifc, 0, 0, 0, 0);
}

/* the attempt or the connection ended; why goes to the status (NULL: asked for) */
static void stop(const char *why)
{
    bool was = state == WIFI_CONNECTED;
    forget_keys();
    unconfigure();
    state = off ? WIFI_OFF : WIFI_IDLE;
    if (why) {
        str_copy(error, why, sizeof(error));
        klog("wifi: %s", why);
    }
    if (was && why)
        next_auto = now_ms() + 3000; /* lost: try again soon */
}

static void connected(void)
{
    state = WIFI_CONNECTED;
    last_beacon = now_ms();
    error[0] = 0;
    user_left = false;
    klog("wifi: %s joined %s (%s, channel %d)", dev.name, cur.ssid, wifi_security_name(cur.security), cur.channel);
    if (!want_open || cur.security == WIFI_OPEN)
        known_add(cur.ssid, pmk, cur.security == WIFI_OPEN);
    struct net_iface *ifc = net_iface_of(&dev);
    if (ifc) {
        net_dhcp_start(ifc);
        ip6_start(ifc);
    }
}

static void join_start(const struct wifi_network *n)
{
    cur = *n;
    forget_keys();
    rekeys = 0;
    gtk_index = 0;
    if (radio->tune(radio, cur.channel) == 0)
        tuned = cur.channel;
    state = WIFI_JOINING;
    step = STEP_AUTH;
    tries = 0;
    step_until = now_ms() + 300;
    send_auth();
}

/* the strongest network called want (or, for want "", the strongest remembered one) */
static struct wifi_network *pick(void)
{
    struct wifi_network *best = NULL;
    for (int i = 0; i < bss_count; i++) {
        struct wifi_network *b = &bss[i];
        bool match = want[0] ? !strcmp(b->ssid, want) : known_find(b->ssid) != NULL;
        if (match && usable(b->security) && (!best || b->rssi > best->rssi))
            best = b;
    }
    return best;
}

static void join_picked(void)
{
    struct wifi_network *n = pick();
    if (!n) {
        if (want[0]) {
            bool there = false;
            for (int i = 0; i < bss_count; i++)
                there |= !strcmp(bss[i].ssid, want);
            char why[96];
            ksnprintf(why, sizeof(why), there ? "%s uses security SynthOS does not support yet (WPA3 only, WEP, "
                                                "WPA or Enterprise)"
                                              : "no network called %s is in range", want);
            stop(why);
        }
        return;
    }
    if (!want[0]) {
        struct known *k = known_find(n->ssid);
        memcpy(pmk, k->pmk, 32);
        want_open = k->open;
    } else if (n->security == WIFI_WPA2 && want_open) {
        struct known *k = known_find(n->ssid);
        if (!k || k->open) {
            char why[96];
            ksnprintf(why, sizeof(why), "%s needs a password", n->ssid);
            stop(why);
            return;
        }
        memcpy(pmk, k->pmk, 32);
    }
    join_start(n);
}

/* ---- scanning */

static bool passive(int ch)
{
    return ch >= 52 && ch <= 144; /* radar channels: only listen */
}

static void scan_begin(bool join_after)
{
    scan_then_join = join_after;
    scan_here = state == WIFI_CONNECTED;
    if (!scan_here) {
        bss_count = 0;
        state = WIFI_SCANNING;
    }
    scan_at = 0;
    dwell_until = 0;
}

static void scan_step(uint64_t now)
{
    if (now < dwell_until)
        return;
    if (scan_here) { /* connected: listen on its channel only */
        if (scan_at++ == 0) {
            send_probe(NULL);
            dwell_until = now + 120;
            return;
        }
        scan_here = false;
        dwell_until = 0;
        scan_at = sizeof(channels);
        return;
    }
    while (scan_at < sizeof(channels)) {
        int ch = channels[scan_at++];
        if (radio->tune(radio, ch))
            continue; /* the radio does not have it */
        tuned = ch;
        if (!passive(ch))
            send_probe(NULL);
        dwell_until = now + (passive(ch) ? 110 : 45);
        return;
    }
    state = off ? WIFI_OFF : WIFI_IDLE;
    dwell_until = 0;
    if (scan_then_join)
        join_picked();
}

/* a security from an RSN element */
static enum wifi_security rsn_security(const uint8_t *d, size_t len)
{
    if (len < 2 || (d[0] | d[1] << 8) != 1)
        return WIFI_OLD;
    size_t at = 2;
    uint8_t group = 4;
    if (at + 4 <= len) {
        if (memcmp(d + at, ieee_oui, 3))
            return WIFI_OLD;
        group = d[at + 3];
        at += 4;
    }
    bool ccmp = true, psk = false, sae = false;
    if (at + 2 <= len) {
        int n = d[at] | d[at + 1] << 8;
        at += 2;
        ccmp = false;
        for (int i = 0; i < n && at + 4 <= len; i++, at += 4)
            ccmp |= !memcmp(d + at, ieee_oui, 3) && d[at + 3] == 4;
    }
    if (at + 2 > len)
        return WIFI_OLD; /* no key management given means 802.1X */
    int n = d[at] | d[at + 1] << 8;
    at += 2;
    for (int i = 0; i < n && at + 4 <= len; i++, at += 4) {
        psk |= !memcmp(d + at, ieee_oui, 3) && d[at + 3] == 2;
        sae |= !memcmp(d + at, ieee_oui, 3) && d[at + 3] == 8;
    }
    uint16_t caps = at + 2 <= len ? (uint16_t)(d[at] | d[at + 1] << 8) : 0;
    if (group != 4 || !ccmp)
        return WIFI_OLD;
    if (psk && !(caps & 0x40)) /* management frame protection not required */
        return WIFI_WPA2;
    return sae ? WIFI_WPA3 : WIFI_OLD;
}

static void heard(const uint8_t *f, size_t n, int rssi)
{
    if (n < 36)
        return;
    uint16_t cap = (uint16_t)(f[34] | f[35] << 8);
    char ssid[33] = "";
    int ch = 0;
    enum wifi_security sec = cap & 0x10 ? WIFI_OLD : WIFI_OPEN;
    for (size_t at = 36; at + 2 <= n;) {
        uint8_t id = f[at], len = f[at + 1];
        if (at + 2 + len > n)
            break;
        const uint8_t *d = f + at + 2;
        if (id == 0 && len <= 32) {
            memcpy(ssid, d, len);
            ssid[len] = 0;
        } else if (id == 3 && len >= 1) {
            ch = d[0];
        } else if (id == 48) {
            sec = rsn_security(d, len);
        }
        at += 2u + len;
    }
    const uint8_t *bssid = f + 16;
    if (state == WIFI_CONNECTED && !memcmp(bssid, cur.bssid, 6)) {
        last_beacon = now_ms();
        cur.rssi = rssi;
    }
    if (!ssid[0])
        return; /* hidden */
    struct wifi_network *b = NULL;
    for (int i = 0; i < bss_count && !b; i++)
        if (!memcmp(bss[i].bssid, bssid, 6))
            b = &bss[i];
    if (!b) {
        if (bss_count == MAX_BSS)
            return;
        b = &bss[bss_count++];
    }
    str_copy(b->ssid, ssid, sizeof(b->ssid));
    memcpy(b->bssid, bssid, 6);
    b->channel = ch ? ch : tuned;
    b->rssi = rssi;
    b->security = sec;
}

/* ---- WPA2: the supplicant side of the 4-way and group key handshakes */

static uint64_t be64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

static void eapol_send(uint16_t info, uint64_t counter, const uint8_t *nonce, const uint8_t *data, size_t dlen)
{
    uint8_t e[4 + 95 + 64];
    memset(e, 0, sizeof(e));
    size_t body = 95 + dlen;
    e[0] = 1; /* 802.1X-2001 */
    e[1] = 3; /* key */
    e[2] = (uint8_t)(body >> 8);
    e[3] = (uint8_t)body;
    uint8_t *k = e + 4;
    k[0] = 2; /* RSN */
    k[1] = (uint8_t)(info >> 8);
    k[2] = (uint8_t)info;
    for (int i = 0; i < 8; i++)
        k[5 + i] = (uint8_t)(counter >> (8 * (7 - i)));
    if (nonce)
        memcpy(k + 13, nonce, 32);
    k[93] = (uint8_t)(dlen >> 8);
    k[94] = (uint8_t)dlen;
    if (dlen)
        memcpy(k + 95, data, dlen);
    uint8_t mic[20];
    hmac(&hash_sha1, kck, 16, e, 4 + body, mic);
    memcpy(k + 77, mic, 16);
    data_out(cur.bssid, 0x888e, e, 4 + body);
}

static bool mic_ok(const uint8_t *e, size_t n)
{
    uint8_t *copy = kmalloc(n), mic[20];
    if (!copy)
        return false;
    memcpy(copy, e, n);
    memset(copy + 4 + 77, 0, 16);
    hmac(&hash_sha1, kck, 16, copy, n, mic);
    kfree(copy);
    return crypto_equal(mic, e + 4 + 77, 16);
}

static void derive_ptk(void)
{
    uint8_t data[76], ptk[48];
    const uint8_t *aa = cur.bssid, *spa = radio->mac;
    bool a_first = memcmp(aa, spa, 6) < 0, n_first = memcmp(anonce, snonce, 32) < 0;
    memcpy(data, a_first ? aa : spa, 6);
    memcpy(data + 6, a_first ? spa : aa, 6);
    memcpy(data + 12, n_first ? anonce : snonce, 32);
    memcpy(data + 44, n_first ? snonce : anonce, 32);
    wpa_prf(pmk, 32, "Pairwise key expansion", data, sizeof(data), ptk, sizeof(ptk));
    memcpy(kck, ptk, 16);
    memcpy(kek, ptk + 16, 16);
    aes_init(&tk, ptk + 32, 16);
    memset(ptk, 0, sizeof(ptk));
}

/* the group key from the key data of message 3 or of a group message (encrypted with the KEK) */
static bool take_gtk(const uint8_t *k, const uint8_t *data, size_t dlen)
{
    if (dlen < 24 || dlen % 8 || dlen > 512)
        return false;
    uint8_t *plain = kmalloc(dlen);
    if (!plain || !aes_unwrap(kek, 16, data, dlen / 8 - 1, plain)) {
        kfree(plain);
        return false;
    }
    bool got = false;
    size_t n = dlen - 8;
    for (size_t at = 0; at + 2 <= n;) {
        uint8_t id = plain[at], len = plain[at + 1];
        if (id == 0xdd && len == 0)
            break; /* padding */
        if (at + 2 + len > n)
            break;
        const uint8_t *d = plain + at + 2;
        if (id == 0xdd && len >= 6 + 16 && !memcmp(d, ieee_oui, 3) && d[3] == 1) {
            uint8_t index = d[4] & 3;
            aes_init(&gtk[index], d + 6, 16);
            gtk_ok[index] = true;
            gtk_index = index;
            uint64_t rsc = 0;
            for (int i = 5; i >= 0; i--)
                rsc = rsc << 8 | k[61 + i];
            rx_gpn[index] = rsc ? rsc - 1 : 0;
            got = true;
        }
        at += 2u + len;
    }
    memset(plain, 0, dlen);
    kfree(plain);
    return got;
}

static void eapol_in(const uint8_t *e, size_t n)
{
    if (n < 4 + 95 || e[1] != 3 || cur.security != WIFI_WPA2)
        return;
    size_t body = (size_t)(e[2] << 8 | e[3]);
    if (4 + body > n || body < 95)
        return;
    n = 4 + body;
    const uint8_t *k = e + 4;
    uint16_t info = (uint16_t)(k[1] << 8 | k[2]);
    size_t dlen = (size_t)(k[93] << 8 | k[94]);
    if (k[0] != 2 || (info & 7) != 2 || 95 + dlen > body)
        return;
    uint64_t counter = be64(k + 5);
    if (replay_seen && counter <= replay)
        return;
    bool pairwise = info & 0x08, ack = info & 0x80, mic = info & 0x100, install = info & 0x40;
    if (pairwise && ack && !mic) { /* message 1: the authenticator's nonce */
        memcpy(anonce, k + 13, 32);
        random_bytes(snonce, 32);
        derive_ptk();
        replay = counter;
        replay_seen = true;
        eapol_send(0x010a, counter, snonce, rsn_ie, sizeof(rsn_ie));
        handshake = 2;
        state = WIFI_HANDSHAKE;
        step_until = now_ms() + 3000;
        return;
    }
    if (!mic || !mic_ok(e, n))
        return; /* a forged or damaged message: as if it never came */
    if (pairwise && ack && install) { /* message 3: the group key, install */
        if (handshake < 2 || memcmp(anonce, k + 13, 32) || !(info & 0x1000) || !take_gtk(k, k + 95, dlen))
            return;
        replay = counter;
        eapol_send(0x030a, counter, NULL, NULL, 0); /* message 4, still in the clear */
        handshake = 4;
        tk_ok = true;
        connected();
    } else if (!pairwise && ack && (info & 0x1000) && state == WIFI_CONNECTED) { /* a new group key */
        if (!take_gtk(k, k + 95, dlen))
            return;
        replay = counter;
        rekeys++;
        eapol_send(0x0302, counter, NULL, NULL, 0);
    }
}

/* ---- frames in */

static bool ccmp_open_frame(uint8_t *f, size_t hl, size_t n, bool qos, size_t *plen)
{
    if (n < hl + 16)
        return false;
    uint8_t *h = f + hl;
    if (!(h[3] & 0x20))
        return false;
    uint8_t index = h[3] >> 6;
    uint64_t pn = (uint64_t)h[0] | (uint64_t)h[1] << 8 | (uint64_t)h[4] << 16 | (uint64_t)h[5] << 24 |
                  (uint64_t)h[6] << 32 | (uint64_t)h[7] << 40;
    bool group = f[4] & 1;
    uint8_t tid = qos ? f[24] & 0x0f : 16;
    struct aes *key = group ? (gtk_ok[index] ? &gtk[index] : NULL) : (tk_ok ? &tk : NULL);
    uint64_t *last = group ? &rx_gpn[index] : &rx_pn[tid];
    if (!key || pn <= *last)
        return false;
    uint8_t nonce[13], aad[24];
    ccmp_nonce(nonce, qos ? tid : 0, f + 10, pn);
    size_t al = ccmp_aad(f, qos, aad), length = n - hl - 16;
    if (!ccm_open(key, nonce, aad, al, h + 8, length, h + 8, f + n - 8))
        return false;
    *last = pn;
    *plen = length;
    return true;
}

/* a data frame from the access point: to the network stack as Ethernet (its length), or 0 */
static int data_in(uint8_t *f, size_t n, uint8_t *out, size_t cap)
{
    if ((f[1] & 3) != 2 || memcmp(f + 10, cur.bssid, 6) || (f[0] & 0x40) || n < 24)
        return 0; /* not from our access point, or no data in it */
    if (!memcmp(f + 16, radio->mac, 6))
        return 0; /* our own broadcast, sent back to everyone */
    bool qos = f[0] & 0x80;
    size_t hl = qos ? 26 : 24, plen = n - hl;
    uint8_t *p = f + hl;
    if (f[1] & 0x40) {
        if (!ccmp_open_frame(f, hl, n, qos, &plen))
            return 0;
        p += 8;
    }
    static const uint8_t llc[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
    if (plen < 8 || memcmp(p, llc, 6))
        return 0;
    uint16_t type = (uint16_t)(p[6] << 8 | p[7]);
    if (type == 0x888e) {
        eapol_in(p + 8, plen - 8);
        return 0;
    }
    if (state != WIFI_CONNECTED || (!(f[1] & 0x40) && cur.security != WIFI_OPEN))
        return 0; /* unsealed data on a protected network is dropped */
    size_t len = 14 + plen - 8;
    if (len > cap)
        return 0;
    memcpy(out, f + 4, 6);       /* destination */
    memcpy(out + 6, f + 16, 6);  /* source */
    memcpy(out + 12, p + 6, 2);
    memcpy(out + 14, p + 8, plen - 8);
    return (int)len;
}

static void mgmt_in(const uint8_t *f, size_t n, int rssi)
{
    uint8_t subtype = f[0] >> 4;
    if (subtype == 8 || subtype == 5) {
        heard(f, n, rssi);
        return;
    }
    if (memcmp(f + 4, radio->mac, 6) || memcmp(f + 16, cur.bssid, 6) || n < 26)
        return;
    const uint8_t *b = f + 24;
    if (subtype == 11 && state == WIFI_JOINING && step == STEP_AUTH && n >= 30) {
        uint16_t number = (uint16_t)(b[2] | b[3] << 8), status = (uint16_t)(b[4] | b[5] << 8);
        if (number != 2)
            return;
        if (status) {
            char why[96];
            ksnprintf(why, sizeof(why), "%s refused to let SynthOS in (status %u)", cur.ssid, status);
            stop(why);
            return;
        }
        step = STEP_ASSOC;
        tries = 0;
        step_until = now_ms() + 300;
        send_assoc();
    } else if (subtype == 1 && state == WIFI_JOINING && step == STEP_ASSOC && n >= 30) {
        uint16_t status = (uint16_t)(b[2] | b[3] << 8);
        if (status) {
            char why[96];
            ksnprintf(why, sizeof(why), "%s refused the association (status %u)", cur.ssid, status);
            stop(why);
            return;
        }
        if (cur.security == WIFI_OPEN) {
            connected();
        } else {
            state = WIFI_HANDSHAKE;
            step_until = now_ms() + 3000;
        }
    } else if ((subtype == 12 || subtype == 10) && state >= WIFI_JOINING) {
        uint16_t reason = (uint16_t)(b[0] | b[1] << 8);
        char why[96];
        if (state == WIFI_HANDSHAKE && handshake >= 2)
            ksnprintf(why, sizeof(why), "the password for %s is wrong", cur.ssid);
        else
            ksnprintf(why, sizeof(why), "%s ended the connection (reason %u)", cur.ssid, reason);
        stop(why);
    }
}

static void tick(uint64_t now)
{
    switch (state) {
    case WIFI_SCANNING:
        scan_step(now);
        break;
    case WIFI_JOINING:
        if (now < step_until)
            break;
        if (++tries >= 4) {
            char why[96];
            ksnprintf(why, sizeof(why), "%s does not answer", cur.ssid);
            stop(why);
            break;
        }
        step_until = now + 300;
        if (step == STEP_AUTH)
            send_auth();
        else
            send_assoc();
        break;
    case WIFI_HANDSHAKE:
        if (now >= step_until) {
            char why[96];
            ksnprintf(why, sizeof(why), handshake >= 2 ? "the password for %s is wrong" : "%s did not start WPA2",
                      cur.ssid);
            send_deauth(handshake >= 2 ? 15 : 2);
            stop(why);
        }
        break;
    case WIFI_CONNECTED:
        if (scan_here)
            scan_step(now);
        if (now - last_beacon > BEACON_LOSS_MS) {
            char why[96];
            ksnprintf(why, sizeof(why), "lost the signal of %s", cur.ssid);
            stop(why);
        }
        break;
    case WIFI_IDLE:
        if (!user_left && now >= next_auto) {
            next_auto = now + AUTO_JOIN_MS;
            known_load();
            if (known_count) {
                want[0] = 0;
                scan_begin(true);
            }
        }
        break;
    default:
        break;
    }
}

/* ---- the Ethernet face */

static int wl_send(struct netdev *d, const void *frame, size_t length)
{
    UNUSED(d);
    const uint8_t *e = frame;
    if (state != WIFI_CONNECTED)
        return E_NOTCONN;
    if (length < 14)
        return E_INVAL;
    return data_out(e, (uint16_t)(e[12] << 8 | e[13]), e + 14, length - 14);
}

static int wl_receive(struct netdev *d, void *frame, size_t cap)
{
    UNUSED(d);
    tick(now_ms());
    for (int budget = 0; budget < 32; budget++) {
        int rssi = -90;
        int n = radio->rx(radio, rxbuf, sizeof(rxbuf), &rssi);
        if (n <= 0)
            return 0;
        if (off || n < 24)
            continue;
        uint8_t type = (rxbuf[0] >> 2) & 3;
        if (type == 0)
            mgmt_in(rxbuf, (size_t)n, rssi);
        else if (type == 2 && state >= WIFI_HANDSHAKE) {
            int got = data_in(rxbuf, (size_t)n, frame, cap);
            if (got > 0)
                return got;
        }
    }
    return 0;
}

static bool wl_link(struct netdev *d)
{
    UNUSED(d);
    return state == WIFI_CONNECTED;
}

void wifi_register(struct wifi_radio *r)
{
    if (radio)
        return; /* one radio for now */
    radio = r;
    str_copy(dev.name, "wlan", sizeof(dev.name));
    dev.driver = r->driver;
    memcpy(dev.mac, r->mac, 6);
    dev.send = wl_send;
    dev.receive = wl_receive;
    dev.link = wl_link;
    dev.wireless = true;
    net_register(&dev);
    state = off ? WIFI_OFF : WIFI_IDLE;
    next_auto = now_ms() + 500;
    struct net_iface *ifc = net_iface_of(&dev);
    if (ifc)
        ifc->dhcp = true;
}

/* ---- for the shell, Settings and the menu bar */

void wifi_get_status(struct wifi_status *st)
{
    memset(st, 0, sizeof(*st));
    st->state = state;
    if (!radio)
        return;
    st->driver = radio->driver;
    str_copy(st->ifname, dev.name, sizeof(st->ifname));
    str_copy(st->error, error, sizeof(st->error));
    if (state >= WIFI_JOINING) {
        str_copy(st->ssid, cur.ssid, sizeof(st->ssid));
        memcpy(st->bssid, cur.bssid, 6);
        st->channel = cur.channel;
        st->rssi = cur.rssi;
        st->security = cur.security;
    }
    st->group_key = gtk_index;
    st->rekeys = rekeys;
}

bool wifi_enabled(void)
{
    return radio && !off;
}

int wifi_scan_start(void)
{
    if (!radio)
        return E_NODEV;
    if (off)
        return E_NOTCONN;
    if (state == WIFI_JOINING || state == WIFI_HANDSHAKE || state == WIFI_SCANNING)
        return E_BUSY;
    scan_begin(false);
    return 0;
}

bool wifi_scanning(void)
{
    return state == WIFI_SCANNING || (state == WIFI_CONNECTED && scan_here);
}

int wifi_results(struct wifi_network *out, int max)
{
    int n = 0;
    for (int i = 0; i < bss_count && n < max; i++) {
        /* one line a name: its strongest access point */
        int same = -1;
        for (int k = 0; k < n; k++)
            if (!strcmp(out[k].ssid, bss[i].ssid))
                same = k;
        if (same >= 0) {
            if (bss[i].rssi > out[same].rssi)
                out[same] = bss[i];
            continue;
        }
        out[n++] = bss[i];
    }
    for (int i = 0; i < n; i++)
        out[i].known = known_find(out[i].ssid) != NULL;
    for (int i = 1; i < n; i++) /* strongest first */
        for (int k = i; k > 0 && out[k].rssi > out[k - 1].rssi; k--) {
            struct wifi_network t = out[k];
            out[k] = out[k - 1];
            out[k - 1] = t;
        }
    return n;
}

int wifi_connect(const char *ssid, const char *password)
{
    if (!radio)
        return E_NODEV;
    if (off)
        return E_NOTCONN;
    size_t len = strlen(ssid);
    if (!len || len > 32)
        return E_INVAL;
    if (password && (strlen(password) < 8 || strlen(password) > 63))
        return E_RANGE;
    if (state == WIFI_CONNECTED || state == WIFI_JOINING || state == WIFI_HANDSHAKE) {
        if (state >= WIFI_JOINING)
            send_deauth(3);
        stop(NULL);
    }
    error[0] = 0;
    str_copy(want, ssid, sizeof(want));
    want_open = !password;
    if (password)
        pbkdf2(&hash_sha1, password, strlen(password), ssid, len, 4096, pmk, 32);
    user_left = false;
    scan_begin(true);
    return 0;
}

void wifi_disconnect(void)
{
    if (!radio)
        return;
    if (state >= WIFI_JOINING)
        send_deauth(3); /* leaving */
    user_left = true;
    stop(NULL);
    error[0] = 0;
}

static void get_wifi(char *buf, size_t cap)
{
    setting_flag_get(!off, buf, cap);
}

static int set_wifi(struct shell *sh, const char *value)
{
    UNUSED(sh);
    bool on;
    int err = setting_flag(value, &on);
    if (err || on == !off)
        return err;
    if (!on) {
        wifi_disconnect();
        off = true;
        if (radio)
            state = WIFI_OFF;
    } else {
        off = false;
        user_left = false;
        next_auto = 0;
        if (radio)
            state = WIFI_IDLE;
    }
    return 0;
}

static const struct setting s_wifi = {"wifi", "on|off", "Wi-Fi on, or off", get_wifi, set_wifi};
SETTING(s_wifi);

static const char *state_name(enum wifi_state s)
{
    static const char *const names[] = {"no Wi-Fi adapter", "off", "not connected", "looking for networks",
                                        "joining", "checking the password", "connected"};
    return names[s];
}

static void wait_while(bool (*busy)(void), int ms)
{
    uint64_t end = now_ms() + (uint64_t)ms;
    while (busy() && now_ms() < end)
        net_wait(5);
}

static bool joining(void)
{
    return state == WIFI_SCANNING || state == WIFI_JOINING || state == WIFI_HANDSHAKE;
}

static bool no_address(void)
{
    struct net_iface *ifc = net_iface_of(&dev);
    return state == WIFI_CONNECTED && ifc && !ifc->configured;
}

static void print_status(struct shell *sh)
{
    struct wifi_status st;
    wifi_get_status(&st);
    if (st.state == WIFI_NONE) {
        const char *unknown = hal_net_unsupported();
        sh_puts(sh, "wifi: no Wi-Fi adapter SynthOS has a driver for\n");
        if (unknown[0])
            sh_printf(sh, "found without a driver: %s\n", unknown);
        return;
    }
    sh_printf(sh, "%s (%s): %s", st.ifname, st.driver, state_name(st.state));
    if (st.state >= WIFI_JOINING)
        sh_printf(sh, " %s %s, channel %d, %d dBm", st.state == WIFI_CONNECTED ? "to" : "", st.ssid, st.channel,
                  st.rssi);
    if (st.state == WIFI_CONNECTED) {
        sh_printf(sh, ", %s", wifi_security_name(st.security));
        struct net_iface *ifc = net_iface_of(&dev);
        if (ifc && ifc->configured) {
            char ip[16];
            net_format_ip(ifc->ip, ip, sizeof(ip));
            sh_printf(sh, ", address %s", ip);
        }
        if (st.security == WIFI_WPA2)
            sh_printf(sh, ", group key %u (%u new)", st.group_key, (unsigned)st.rekeys);
    }
    sh_puts(sh, "\n");
    if (st.error[0] && st.state != WIFI_CONNECTED)
        sh_printf(sh, "last attempt: %s\n", st.error);
}

COMMAND(wifi, NULL, "system",
        "wifi [scan | connect NAME [PASSWORD] | disconnect | known | forget NAME | on | off | simulate [rekey]]",
        "Wi-Fi: find networks, join one (WPA2-Personal or open), see the connection")
{
    const char *op = argc > 1 ? argv[1] : "status";
    if (!strcmp(op, "simulate")) {
        int err = argc > 2 && !strcmp(argv[2], "rekey") ? wifisim_rekey() : wifisim_start();
        if (err)
            return sh_error(sh, "wifi", "simulate: %s", err_str(err));
        if (argc > 2) {
            uint32_t before = rekeys;
            uint64_t end = now_ms() + 2000;
            while (rekeys == before && now_ms() < end)
                net_wait(5);
        }
        print_status(sh);
        return 0;
    }
    if (!strcmp(op, "on") || !strcmp(op, "off"))
        return set_wifi(sh, op) ? command_usage(sh, command_find("wifi")) : 0;
    if (!strcmp(op, "status")) {
        print_status(sh);
        return 0;
    }
    if (!strcmp(op, "known")) {
        char names[MAX_KNOWN][33];
        int n = wifi_known(names, MAX_KNOWN);
        if (!n)
            sh_puts(sh, "no networks remembered yet\n");
        for (int i = 0; i < n; i++)
            sh_printf(sh, "%s\n", names[i]);
        return 0;
    }
    if (!strcmp(op, "forget") && argc > 2) {
        if (wifi_forget(argv[2]))
            return sh_error(sh, "wifi", "%s is not remembered", argv[2]);
        sh_printf(sh, "forgot %s\n", argv[2]);
        return 0;
    }
    if (!radio)
        return sh_error(sh, "wifi", "no Wi-Fi adapter SynthOS has a driver for");
    if (!strcmp(op, "disconnect")) {
        wifi_disconnect();
        print_status(sh);
        return 0;
    }
    if (!strcmp(op, "scan")) {
        int err = wifi_scan_start();
        if (err)
            return sh_error(sh, "wifi", "scan: %s", err == E_NOTCONN ? "Wi-Fi is off" : err_str(err));
        wait_while(wifi_scanning, 10000);
        struct wifi_network nets[MAX_BSS];
        int n = wifi_results(nets, MAX_BSS);
        if (!n)
            sh_puts(sh, "no networks found\n");
        for (int i = 0; i < n; i++)
            sh_printf(sh, "%-32s  channel %3d  %4d dBm  %s%s\n", nets[i].ssid, nets[i].channel, nets[i].rssi,
                      wifi_security_name(nets[i].security), nets[i].known ? ", remembered" : "");
        return 0;
    }
    if (!strcmp(op, "connect") && argc > 2) {
        int err = wifi_connect(argv[2], argc > 3 ? argv[3] : NULL);
        if (err == E_RANGE)
            return sh_error(sh, "wifi", "a WPA2 password has 8 to 63 characters");
        if (err)
            return sh_error(sh, "wifi", "connect: %s", err == E_NOTCONN ? "Wi-Fi is off" : err_str(err));
        wait_while(joining, 20000);
        if (state != WIFI_CONNECTED)
            return sh_error(sh, "wifi", "%s", error[0] ? error : "could not join");
        wait_while(no_address, 8000);
        print_status(sh);
        return 0;
    }
    return command_usage(sh, command_find("wifi"));
}
#endif
