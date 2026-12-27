#ifndef MEGLER_WP81_DNS_H
#define MEGLER_WP81_DNS_H

/* Boundary between the Windows resolver and the phone's WinRT HTTP host. */
#ifdef __cplusplus
extern "C" {
#endif
enum { MEGLER_DNS_DEFAULT, MEGLER_DNS_OK, MEGLER_DNS_MISSING, MEGLER_DNS_EMPTY, MEGLER_DNS_FAILED };
typedef struct megler_dns_result {
    unsigned char v4[16][4], v6[16][16];
    int count4, count6;
    char canonical[256];
} megler_dns_result;

int mg_wp81_doh_enabled(void);
int mg_wp81_dns_lookup(const char *name, int ipv4, int ipv6, megler_dns_result *out);
#ifdef __cplusplus
}
#endif
#endif
