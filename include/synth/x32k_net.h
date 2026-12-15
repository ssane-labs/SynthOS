#ifndef SYNTH_X32K_NET_H
#define SYNTH_X32K_NET_H

#include <synth/types.h>

/* One network interface as the Windows layer (x32 code, kernel/win32) reads it from the 64-bit kernel
   (arch/x86/64/w32abi.c): fixed-size fields only, so both sides lay it out the same. Kept in this one place
   because every reader must agree on its size. */
struct x32k_net_info {
    uint32_t ip, mask, gateway, dns;
    uint8_t mac[6];
    uint8_t wireless, up, dhcp, configured;
    uint64_t rx_bytes, tx_bytes;
    char name[16];
    char desc[64]; /* the adapter's description from a Windows driver's INF; empty for the built-in ones */
};

bool x32k_net_info(int index, struct x32k_net_info *out);
bool x32k_net_set(int index, uint32_t ip, uint32_t mask); /* AddIPAddress, DeleteIPAddress (ip 0) */
int x32k_net_ping(uint32_t ip, uint32_t seq, uint32_t size, uint32_t timeout_ms, uint32_t *rtt_ms,
                  uint8_t *ttl);

#endif
