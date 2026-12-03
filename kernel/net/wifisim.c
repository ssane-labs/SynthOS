/* A simulated Wi-Fi radio for testing the station without Wi-Fi hardware (QEMU has none). In its air are three
   access points: "SynthNet" (WPA2-Personal, password "correct horse", channel 6, and a weaker one on channel 1),
   "Cafe Guest" (open, channel 11) and "Neighbour 5G" (WPA3 only, channel 36). Each does what a home router does:
   beacons, probe answers, authentication and association, the authenticator side of the 4-way and group key
   handshakes (written apart from the station's, from the standard), CCMP, and behind it a router answering ARP, ping
   and DHCP. `wifi simulate` starts it, `wifi simulate rekey` sends a new group key. 64-bit kernel only. */
#ifdef __x86_64__
#include <synth/crypto.h>
#include <synth/error.h>
#include <synth/hal.h>
#include <synth/heap.h>
#include <synth/log.h>
#include <synth/string.h>
#include <synth/wifi.h>

#include "net.h"

#define QUEUE 64

struct ap {
    const char *ssid;
    uint8_t bssid[6], router[6];
    int channel, rssi;
    enum wifi_security security;
    const char *password;
    uint32_t net; /* the router is .1, the station gets .50 */
    uint64_t next_beacon;
    /* the one station */
    uint8_t sta[6];
    bool associated, keys;
    int stage; /* 1: message 1 sent, 3: message 3 sent, 4: done; 5: a group message sent */
    int resends;
    uint64_t resend_at;
    uint8_t pmk[32], anonce[32], kck[16], kek[16];
    struct aes tk;
    uint64_t replay, tx_pn, rx_pn, gpn;
    uint8_t gtk[16], next_gtk[16];
    uint8_t gtk_index;
    struct aes gtk_aes;
};

struct sim {
    struct wifi_radio radio;
    struct ap ap[4];
    int channel;
    uint8_t *queue[QUEUE];
    uint16_t length[QUEUE];
    int8_t rssi[QUEUE];
    int head, count;
};

static struct sim *sim;
static const uint8_t ieee_oui[3] = {0x00, 0x0f, 0xac};
static const uint8_t rsn_wpa2[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                                   1,  0,  0, 0x0f, 0xac, 2, 0, 0};
static const uint8_t rsn_wpa3[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
                                   1,  0,  0, 0x0f, 0xac, 8, 0xc0, 0};

static void air(const uint8_t *f, size_t n, int rssi)
{
    if (sim->count == QUEUE || n > 2400)
        return;
    uint8_t *copy = kmalloc(n);
    if (!copy)
        return;
    memcpy(copy, f, n);
    int at = (sim->head + sim->count) % QUEUE;
    sim->queue[at] = copy;
    sim->length[at] = (uint16_t)n;
    sim->rssi[at] = (int8_t)rssi;
    sim->count++;
}

static int header(uint8_t *f, uint8_t fc0, uint8_t fc1, const uint8_t *a1, const uint8_t *a2, const uint8_t *a3)
{
    f[0] = fc0;
    f[1] = fc1;
    f[2] = f[3] = 0;
    memcpy(f + 4, a1, 6);
    memcpy(f + 10, a2, 6);
    memcpy(f + 16, a3, 6);
    f[22] = f[23] = 0;
    return 24;
}

static void beacon(struct ap *a, uint8_t subtype, const uint8_t *to)
{
    uint8_t f[200];
    int n = header(f, (uint8_t)(subtype << 4), 0, to, a->bssid, a->bssid);
    memset(f + n, 0, 8); /* timestamp */
    n += 8;
    f[n++] = 100; /* beacon interval */
    f[n++] = 0;
    uint16_t cap = 0x0001 | (a->security != WIFI_OPEN ? 0x0010 : 0);
    f[n++] = (uint8_t)cap;
    f[n++] = (uint8_t)(cap >> 8);
    size_t len = strlen(a->ssid);
    f[n++] = 0;
    f[n++] = (uint8_t)len;
    memcpy(f + n, a->ssid, len);
    n += (int)len;
    static const uint8_t rates[] = {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
    memcpy(f + n, rates, sizeof(rates));
    n += (int)sizeof(rates);
    f[n++] = 3;
    f[n++] = 1;
    f[n++] = (uint8_t)a->channel;
    if (a->security == WIFI_WPA2 || a->security == WIFI_WPA3) {
        const uint8_t *ie = a->security == WIFI_WPA2 ? rsn_wpa2 : rsn_wpa3;
        memcpy(f + n, ie, 22);
        n += 22;
    }
    air(f, (size_t)n, a->rssi);
}

/* a data frame from the access point to the station (unicast: QoS data with the pairwise key; else the group key) */
static void ap_data(struct ap *a, const uint8_t *dst, const uint8_t *src, uint16_t type, const uint8_t *data,
                    size_t n, bool clear)
{
    uint8_t *f = kmalloc(26 + 8 + 8 + n + 8);
    if (!f)
        return;
    bool group = dst[0] & 1, sealed = a->security == WIFI_WPA2 && !clear;
    bool qos = !group;
    int h = header(f, qos ? 0x88 : 0x08, (uint8_t)(0x02 | (sealed ? 0x40 : 0)), dst, a->bssid, src);
    if (qos) {
        f[h++] = 0; /* TID 0 */
        f[h++] = 0;
    }
    uint8_t *body = f + h + (sealed ? 8 : 0);
    static const uint8_t llc[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
    memcpy(body, llc, 6);
    body[6] = (uint8_t)(type >> 8);
    body[7] = (uint8_t)type;
    memcpy(body + 8, data, n);
    size_t length = (size_t)h + 8 + n;
    if (sealed) {
        uint64_t pn = group ? ++a->gpn : ++a->tx_pn;
        uint8_t *c = f + h;
        c[0] = (uint8_t)pn;
        c[1] = (uint8_t)(pn >> 8);
        c[2] = 0;
        c[3] = (uint8_t)(0x20 | (group ? a->gtk_index << 6 : 0));
        for (int i = 0; i < 4; i++)
            c[4 + i] = (uint8_t)(pn >> (16 + 8 * i));
        uint8_t nonce[13], aad[24];
        nonce[0] = 0;
        memcpy(nonce + 1, a->bssid, 6);
        for (int i = 0; i < 6; i++)
            nonce[7 + i] = (uint8_t)(pn >> (8 * (5 - i)));
        aad[0] = f[0] & 0x8f;
        aad[1] = (f[1] & 0xc7) | 0x40;
        memcpy(aad + 2, f + 4, 18);
        aad[20] = 0;
        aad[21] = 0;
        size_t al = 22;
        if (qos) {
            aad[22] = 0;
            aad[23] = 0;
            al = 24;
        }
        ccm_seal(group ? &a->gtk_aes : &a->tk, nonce, aad, al, body, 8 + n, body, body + 8 + n);
        length += 16;
    }
    air(f, length, a->rssi);
    kfree(f);
}

static void arp_ask(struct ap *a);

/* ---- the authenticator */

static void ap_eapol(struct ap *a, uint16_t info, const uint8_t *key_data, size_t dlen, bool clear)
{
    uint8_t e[4 + 95 + 128];
    memset(e, 0, sizeof(e));
    size_t body = 95 + dlen;
    e[0] = 2;
    e[1] = 3;
    e[2] = (uint8_t)(body >> 8);
    e[3] = (uint8_t)body;
    uint8_t *k = e + 4;
    k[0] = 2;
    k[1] = (uint8_t)(info >> 8);
    k[2] = (uint8_t)info;
    k[4] = 16; /* key length */
    a->replay++;
    for (int i = 0; i < 8; i++)
        k[5 + i] = (uint8_t)(a->replay >> (8 * (7 - i)));
    if (info & 0x08)
        memcpy(k + 13, a->anonce, 32);
    k[93] = (uint8_t)(dlen >> 8);
    k[94] = (uint8_t)dlen;
    memcpy(k + 95, key_data, dlen);
    if (info & 0x100) {
        uint8_t mic[20];
        hmac(&hash_sha1, a->kck, 16, e, 4 + body, mic);
        memcpy(k + 77, mic, 16);
    }
    ap_data(a, a->sta, a->bssid, 0x888e, e, 4 + body, clear);
}

/* the key data with the group key, wrapped with the KEK; with_rsn: message 3 carries the RSN element too */
static size_t gtk_data(struct ap *a, const uint8_t *gtk, uint8_t index, bool with_rsn, uint8_t *out)
{
    uint8_t plain[80];
    size_t n = 0;
    if (with_rsn) {
        memcpy(plain, rsn_wpa2, sizeof(rsn_wpa2));
        n = sizeof(rsn_wpa2);
    }
    plain[n++] = 0xdd;
    plain[n++] = 22;
    memcpy(plain + n, ieee_oui, 3);
    plain[n + 3] = 1;
    plain[n + 4] = index;
    plain[n + 5] = 0;
    memcpy(plain + n + 6, gtk, 16);
    n += 22;
    if (n % 8) {
        plain[n++] = 0xdd;
        while (n % 8)
            plain[n++] = 0;
    }
    aes_wrap(a->kek, 16, plain, n / 8, out);
    return n + 8;
}

static void start_handshake(struct ap *a)
{
    random_bytes(a->anonce, 32);
    a->keys = false;
    a->stage = 1;
    a->resends = 0;
    a->resend_at = hal_ticks_ms() + 1000;
    ap_eapol(a, 0x008a, NULL, 0, true);
}

static bool ap_mic_ok(struct ap *a, const uint8_t *e, size_t n)
{
    uint8_t *copy = kmalloc(n), mic[20];
    if (!copy)
        return false;
    memcpy(copy, e, n);
    memset(copy + 4 + 77, 0, 16);
    hmac(&hash_sha1, a->kck, 16, copy, n, mic);
    kfree(copy);
    return crypto_equal(mic, e + 4 + 77, 16);
}

static void ap_eapol_in(struct ap *a, const uint8_t *e, size_t n)
{
    if (n < 99)
        return;
    const uint8_t *k = e + 4;
    uint16_t info = (uint16_t)(k[1] << 8 | k[2]);
    if (a->stage == 1 && (info & 0x108) == 0x108 && !(info & 0x200)) { /* message 2 */
        uint8_t data[76], ptk[48];
        const uint8_t *snonce = k + 13;
        bool a_first = memcmp(a->bssid, a->sta, 6) < 0, n_first = memcmp(a->anonce, snonce, 32) < 0;
        memcpy(data, a_first ? a->bssid : a->sta, 6);
        memcpy(data + 6, a_first ? a->sta : a->bssid, 6);
        memcpy(data + 12, n_first ? a->anonce : snonce, 32);
        memcpy(data + 44, n_first ? snonce : a->anonce, 32);
        wpa_prf(a->pmk, 32, "Pairwise key expansion", data, sizeof(data), ptk, sizeof(ptk));
        memcpy(a->kck, ptk, 16);
        memcpy(a->kek, ptk + 16, 16);
        if (!ap_mic_ok(a, e, n)) {
            klog("wifisim: %s: message 2 has a wrong MIC (wrong password)", a->ssid);
            return; /* like a router: wait, send message 1 again, give up */
        }
        aes_init(&a->tk, ptk + 32, 16);
        uint8_t wrapped[96];
        size_t dlen = gtk_data(a, a->gtk, a->gtk_index, true, wrapped);
        a->stage = 3;
        ap_eapol(a, 0x13ca, wrapped, dlen, true);
    } else if (a->stage == 3 && (info & 0x308) == 0x308 && ap_mic_ok(a, e, n)) { /* message 4 */
        a->keys = true;
        a->stage = 4;
        a->rx_pn = 0;
        klog("wifisim: %s: the 4-way handshake is done", a->ssid);
    } else if (a->stage == 5 && !(info & 0x08) && (info & 0x300) == 0x300 && ap_mic_ok(a, e, n)) {
        a->stage = 4; /* the group message answered: the new key is in use */
        memcpy(a->gtk, a->next_gtk, 16);
        a->gtk_index = a->gtk_index == 1 ? 2 : 1;
        aes_init(&a->gtk_aes, a->gtk, 16);
        a->gpn = 0;
        klog("wifisim: %s: group key %u in use", a->ssid, a->gtk_index);
        arp_ask(a);
    }
}

/* ---- the router behind it */

static void ip_reply(struct ap *a, const uint8_t *dst_mac, uint32_t dst, uint8_t proto, const uint8_t *payload,
                     size_t n)
{
    uint8_t *p = kzalloc(20 + n);
    if (!p)
        return;
    p[0] = 0x45;
    wr16(p + 2, (uint16_t)(20 + n));
    p[8] = 64;
    p[9] = proto;
    wr32(p + 12, a->net | 1);
    wr32(p + 16, dst);
    wr16(p + 10, net_checksum(p, 20, 0));
    memcpy(p + 20, payload, n);
    ap_data(a, dst_mac, a->router, 0x0800, p, 20 + n, false);
    kfree(p);
}

static void arp_ask(struct ap *a)
{
    /* a broadcast (sealed with the group key): who has the station's address */
    uint8_t p[28] = {0, 1, 8, 0, 6, 4, 0, 1};
    memcpy(p + 8, a->router, 6);
    wr32(p + 14, a->net | 1);
    wr32(p + 24, a->net | 50);
    static const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    ap_data(a, all, a->router, 0x0806, p, 28, false);
}

static void dhcp_answer(struct ap *a, const uint8_t *src, const uint8_t *b, size_t n)
{
    if (n < 240 || b[0] != 1)
        return;
    uint8_t type = 0;
    for (size_t i = 240; i + 2 <= n && b[i] != 255;) {
        if (b[i] == 0) {
            i++;
            continue;
        }
        if (b[i] == 53 && b[i + 1] >= 1 && i + 2 < n)
            type = b[i + 2];
        i += 2u + b[i + 1];
    }
    if (type != 1 && type != 3)
        return;
    uint8_t r[8 + 300];
    memset(r, 0, sizeof(r));
    uint8_t *d = r + 8;
    d[0] = 2;
    d[1] = 1;
    d[2] = 6;
    memcpy(d + 4, b + 4, 4); /* xid */
    wr32(d + 16, a->net | 50);
    wr32(d + 20, a->net | 1);
    memcpy(d + 28, b + 28, 16);
    wr32(d + 236, 0x63825363);
    uint8_t *o = d + 240;
    *o++ = 53, *o++ = 1, *o++ = type == 1 ? 2 : 5;
    *o++ = 54, *o++ = 4, wr32(o, a->net | 1), o += 4;
    *o++ = 51, *o++ = 4, wr32(o, 3600), o += 4;
    *o++ = 1, *o++ = 4, wr32(o, 0xffffff00), o += 4;
    *o++ = 3, *o++ = 4, wr32(o, a->net | 1), o += 4;
    *o++ = 6, *o++ = 4, wr32(o, a->net | 1), o += 4;
    *o++ = 255;
    size_t len = 8 + (size_t)(o - d);
    wr16(r, 67);
    wr16(r + 2, 68);
    wr16(r + 4, (uint16_t)len);
    static const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    ip_reply(a, all, 0xffffffff, 17, r, len);
    if (type == 3) {
        klog("wifisim: %s: %u.%u.%u.%u leased to the station", a->ssid, (unsigned)(a->net >> 24),
             (unsigned)(a->net >> 16 & 255), (unsigned)(a->net >> 8 & 255), 50u);
        arp_ask(a);
    }
    UNUSED(src);
}

static void router(struct ap *a, const uint8_t *src, uint16_t type, const uint8_t *p, size_t n)
{
    if (type == 0x0806 && n >= 28 && rd16(p + 6) == 1 && rd32(p + 24) == (a->net | 1)) {
        uint8_t r[28];
        memcpy(r, p, 8);
        r[7] = 2;
        memcpy(r + 8, a->router, 6);
        wr32(r + 14, a->net | 1);
        memcpy(r + 18, p + 8, 10);
        ap_data(a, src, a->router, 0x0806, r, 28, false);
    } else if (type == 0x0806 && n >= 28 && rd16(p + 6) == 2 && rd32(p + 14) == (a->net | 50)) {
        klog("wifisim: %s: the station answered a broadcast", a->ssid);
    } else if (type == 0x0800 && n >= 20 && (p[0] >> 4) == 4) {
        size_t hl = (size_t)(p[0] & 15) * 4, total = rd16(p + 2);
        if (total > n || hl < 20 || total < hl)
            return;
        const uint8_t *q = p + hl;
        size_t qn = total - hl;
        if (p[9] == 17 && qn >= 8 && rd16(q + 2) == 67)
            dhcp_answer(a, src, q + 8, qn - 8);
        else if (p[9] == 1 && qn >= 8 && q[0] == 8 && rd32(p + 16) == (a->net | 1)) {
            uint8_t *echo = kmalloc(qn);
            if (!echo)
                return;
            memcpy(echo, q, qn);
            echo[0] = 0;
            echo[2] = echo[3] = 0;
            wr16(echo + 2, net_checksum(echo, qn, 0));
            ip_reply(a, src, rd32(p + 12), 1, echo, qn);
            kfree(echo);
        }
    }
}

/* ---- what the station sends into the air */

static bool ap_open(struct ap *a, uint8_t *f, size_t n, size_t *plen)
{
    if (n < 24 + 16)
        return false;
    uint8_t *h = f + 24;
    uint64_t pn = (uint64_t)h[0] | (uint64_t)h[1] << 8 | (uint64_t)h[4] << 16 | (uint64_t)h[5] << 24 |
                  (uint64_t)h[6] << 32 | (uint64_t)h[7] << 40;
    if (pn <= a->rx_pn)
        return false;
    uint8_t nonce[13], aad[22];
    nonce[0] = 0;
    memcpy(nonce + 1, f + 10, 6);
    for (int i = 0; i < 6; i++)
        nonce[7 + i] = (uint8_t)(pn >> (8 * (5 - i)));
    aad[0] = f[0] & 0x8f;
    aad[1] = (f[1] & 0xc7) | 0x40;
    memcpy(aad + 2, f + 4, 18);
    aad[20] = f[22] & 15;
    aad[21] = 0;
    size_t length = n - 24 - 16;
    if (!ccm_open(&a->tk, nonce, aad, 22, h + 8, length, h + 8, f + n - 8))
        return false;
    a->rx_pn = pn;
    *plen = length;
    return true;
}

static void ap_frame(struct ap *a, uint8_t *f, size_t n)
{
    uint8_t type = (f[0] >> 2) & 3, subtype = f[0] >> 4;
    const uint8_t *from = f + 10;
    if (type == 0 && subtype == 4) { /* probe request */
        const uint8_t *ie = f + 24;
        if (n >= 26 && (ie[1] == 0 || (ie[1] == strlen(a->ssid) && !memcmp(ie + 2, a->ssid, ie[1]))))
            beacon(a, 5, from);
        return;
    }
    if (memcmp(f + 4, a->bssid, 6))
        return;
    if (type == 0 && subtype == 11 && n >= 30) { /* authentication */
        uint8_t r[30];
        header(r, 0xb0, 0, from, a->bssid, a->bssid);
        static const uint8_t body[6] = {0, 0, 2, 0, 0, 0};
        memcpy(r + 24, body, 6);
        memcpy(a->sta, from, 6);
        a->associated = a->keys = false;
        a->stage = 0;
        air(r, 30, a->rssi);
    } else if (type == 0 && subtype == 0 && n >= 28 && !memcmp(from, a->sta, 6)) { /* association */
        bool rsn = false;
        for (size_t at = 28; at + 2 <= n; at += 2u + f[at + 1])
            rsn |= f[at] == 48 && at + 2 + f[at + 1] <= n && f[at + 1] == 20 && !memcmp(f + at, rsn_wpa2, 22);
        uint16_t status = a->security == WIFI_WPA3 ? 43 : a->security == WIFI_WPA2 && !rsn ? 40 : 0;
        uint8_t r[30];
        header(r, 0x10, 0, from, a->bssid, a->bssid);
        r[24] = 1;
        r[25] = 0;
        r[26] = (uint8_t)status;
        r[27] = 0;
        r[28] = 1; /* AID 1 */
        r[29] = 0xc0;
        air(r, 30, a->rssi);
        a->associated = !status;
        if (!status && a->security == WIFI_WPA2)
            start_handshake(a);
    } else if (type == 0 && (subtype == 12 || subtype == 10)) {
        a->associated = a->keys = false;
        a->stage = 0;
    } else if (type == 2 && (f[1] & 3) == 1 && a->associated && !memcmp(from, a->sta, 6)) {
        size_t plen = n - 24;
        uint8_t *p = f + 24;
        if (f[1] & 0x40) {
            if (!a->keys || !ap_open(a, f, n, &plen))
                return;
            p += 8;
        }
        static const uint8_t llc[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
        if (plen < 8 || memcmp(p, llc, 6))
            return;
        uint16_t et = (uint16_t)(p[6] << 8 | p[7]);
        if (et == 0x888e)
            ap_eapol_in(a, p + 8, plen - 8);
        else if ((a->keys && (f[1] & 0x40)) || a->security == WIFI_OPEN)
            router(a, from, et, p + 8, plen - 8);
    }
}

static int sim_tx(struct wifi_radio *r, const void *frame, size_t n)
{
    UNUSED(r);
    if (n < 24 || n > 2400)
        return E_INVAL;
    uint8_t *f = kmalloc(n);
    if (!f)
        return E_NOMEM;
    for (int i = 0; i < 4; i++) {
        struct ap *a = &sim->ap[i];
        if (!a->ssid || a->channel != sim->channel)
            continue;
        memcpy(f, frame, n); /* each access point decrypts in place */
        ap_frame(a, f, n);
    }
    kfree(f);
    return 0;
}

static int sim_rx(struct wifi_radio *r, void *frame, size_t cap, int *rssi)
{
    UNUSED(r);
    uint64_t now = hal_ticks_ms();
    for (int i = 0; i < 4; i++) {
        struct ap *a = &sim->ap[i];
        if (!a->ssid || a->channel != sim->channel)
            continue;
        if (now >= a->next_beacon) {
            a->next_beacon = now + 102;
            static const uint8_t all[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
            beacon(a, 8, all);
        }
        if (a->stage == 1 && now >= a->resend_at) { /* no message 2 with the right MIC: again, then give up */
            if (++a->resends > 2) {
                uint8_t d[26];
                header(d, 0xc0, 0, a->sta, a->bssid, a->bssid);
                d[24] = 15; /* 4-way handshake timeout */
                d[25] = 0;
                air(d, 26, a->rssi);
                a->stage = 0;
                a->associated = false;
            } else {
                a->resend_at = now + 1000;
                ap_eapol(a, 0x008a, NULL, 0, true);
            }
        }
    }
    if (!sim->count)
        return 0;
    int at = sim->head;
    sim->head = (sim->head + 1) % QUEUE;
    sim->count--;
    int n = MIN((int)sim->length[at], (int)cap);
    memcpy(frame, sim->queue[at], (size_t)n);
    *rssi = sim->rssi[at];
    kfree(sim->queue[at]);
    return n;
}

static int sim_tune(struct wifi_radio *r, int channel)
{
    UNUSED(r);
    if (channel > 14 && channel != 36 && channel != 40 && channel != 44 && channel != 48)
        return E_INVAL; /* a radio with 5 GHz only on the low band */
    sim->channel = channel;
    return 0;
}

static void ap_init(struct ap *a, const char *ssid, uint8_t last, int channel, int rssi, enum wifi_security security,
                    const char *password, uint32_t net)
{
    a->ssid = ssid;
    static const uint8_t base[6] = {0x02, 0x53, 0x59, 0x4e, 0x41, 0};
    memcpy(a->bssid, base, 6);
    a->bssid[5] = last;
    memcpy(a->router, a->bssid, 6);
    a->router[4] = 0x52;
    a->channel = channel;
    a->rssi = rssi;
    a->security = security;
    a->password = password;
    a->net = net;
    if (password)
        pbkdf2(&hash_sha1, password, strlen(password), ssid, strlen(ssid), 4096, a->pmk, 32);
    random_bytes(a->gtk, 16);
    a->gtk_index = 1;
    aes_init(&a->gtk_aes, a->gtk, 16);
}

int wifisim_start(void)
{
    if (sim)
        return 0;
    sim = kzalloc(sizeof(*sim));
    if (!sim)
        return E_NOMEM;
    ap_init(&sim->ap[0], "SynthNet", 1, 6, -42, WIFI_WPA2, "correct horse", 0xc0a84d00);
    ap_init(&sim->ap[1], "SynthNet", 2, 1, -71, WIFI_WPA2, "correct horse", 0xc0a84e00);
    ap_init(&sim->ap[2], "Cafe Guest", 3, 11, -63, WIFI_OPEN, NULL, 0x0a090000);
    ap_init(&sim->ap[3], "Neighbour 5G", 4, 36, -80, WIFI_WPA3, NULL, 0);
    static const uint8_t mac[6] = {0x02, 0x53, 0x59, 0x4e, 0x57, 0x31};
    memcpy(sim->radio.mac, mac, 6);
    sim->radio.driver = "wifisim";
    sim->radio.tx = sim_tx;
    sim->radio.rx = sim_rx;
    sim->radio.tune = sim_tune;
    sim->channel = 1;
    wifi_register(&sim->radio);
    klog("wifisim: a simulated radio with 4 access points");
    return 0;
}

int wifisim_rekey(void)
{
    if (!sim)
        return E_NODEV;
    for (int i = 0; i < 4; i++) {
        struct ap *a = &sim->ap[i];
        if (a->security != WIFI_WPA2 || a->stage != 4)
            continue;
        random_bytes(a->next_gtk, 16);
        uint8_t wrapped[96];
        size_t dlen = gtk_data(a, a->next_gtk, a->gtk_index == 1 ? 2 : 1, false, wrapped);
        a->stage = 5;
        ap_eapol(a, 0x1382, wrapped, dlen, false);
        return 0;
    }
    return E_NOTCONN;
}
#endif
