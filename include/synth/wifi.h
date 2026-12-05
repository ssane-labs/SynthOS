#ifndef SYNTH_WIFI_H
#define SYNTH_WIFI_H

#include <synth/types.h>

/* A Wi-Fi radio as a driver gives it: 802.11 frames in and out (no FCS), on the channel it is tuned to. The station
   (kernel/net/wifi.c) does the rest in software: scanning, joining, WPA2-Personal and CCMP. 64-bit kernel only. */
struct wifi_radio {
    const char *driver;
    uint8_t mac[6];
    int (*tx)(struct wifi_radio *r, const void *frame, size_t length);
    /* the next frame heard, 0 when none; rssi in dBm */
    int (*rx)(struct wifi_radio *r, void *frame, size_t cap, int *rssi);
    int (*tune)(struct wifi_radio *r, int channel);
    void *priv;
};

enum wifi_security {
    WIFI_OPEN,
    WIFI_WPA2, /* WPA2-Personal (and WPA2/WPA3 transition networks) */
    WIFI_WPA3, /* WPA3-Personal only (SAE): not supported yet */
    WIFI_OLD,  /* WEP, WPA, TKIP or WPA2-Enterprise: not supported */
};

struct wifi_network {
    char ssid[33];
    uint8_t bssid[6];
    int channel, rssi;
    enum wifi_security security;
    bool known;
};

enum wifi_state {
    WIFI_NONE,         /* no radio */
    WIFI_OFF,          /* turned off */
    WIFI_IDLE,         /* on, not connected */
    WIFI_SCANNING,
    WIFI_JOINING,      /* authentication and association */
    WIFI_HANDSHAKE,    /* the WPA2 4-way handshake */
    WIFI_CONNECTED,
};

struct wifi_status {
    enum wifi_state state;
    char ssid[33];
    uint8_t bssid[6];
    int channel, rssi;
    enum wifi_security security;
    const char *driver;
    char ifname[16];
    char error[96];   /* why the last attempt failed */
    uint8_t group_key; /* the index of the group key in use */
    uint32_t rekeys;
};

void wifi_register(struct wifi_radio *r);
void wifi_get_status(struct wifi_status *st);
const char *wifi_security_name(enum wifi_security s);
/* starts a scan; wifi_results gives what it found once wifi_scanning is false */
int wifi_scan_start(void);
bool wifi_scanning(void);
int wifi_results(struct wifi_network *out, int max);
/* joins a network (password NULL for an open one, or a known one); not blocking: see wifi_get_status */
int wifi_connect(const char *ssid, const char *password);
void wifi_disconnect(void);
int wifi_forget(const char *ssid);
int wifi_known(char names[][33], int max);
bool wifi_enabled(void);

/* a simulated radio with access points behind it, for testing without Wi-Fi hardware (kernel/net/wifisim.c) */
int wifisim_start(void);
int wifisim_rekey(void);

#endif
