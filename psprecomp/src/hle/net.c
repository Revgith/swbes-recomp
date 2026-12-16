/* psprecomp -- ad hoc wireless over the LAN: sceNet, sceNetAdhoc (PDP), sceNetAdhocctl, sceWlan.
 *
 * A PSP in ad hoc mode joins a named group and swaps datagrams ("PDP") with the other PSPs
 * in it, addressed by MAC and port. Here each running copy is one PSP: it gets a random MAC
 * per launch, and its datagrams travel as UDP between PCs.
 *
 * Nothing listens until the game connects (sceNetAdhocctlConnect); the socket closes on
 * disconnect. Every datagram is encrypted and authenticated (AES-256-GCM) with a key made
 * from settings.ini [lan] password and the game's ad hoc product id, so copies with another
 * password or another game cannot read or inject anything. Datagrams are accepted only from
 * private, link-local, loopback and carrier-grade NAT (Tailscale) addresses, are dropped
 * before decryption if malformed, and are replay-checked per sender. Only an authenticated
 * datagram creates any state (a peer entry). Guest memory is reached only through
 * psp_read / psp_write, which bounds every access to the PSP's own address space.
 *
 * Wire format, one UDP datagram per PDP datagram:
 *   "PRA1" | session id (4, random per launch) | counter (8)          clear, authenticated
 *   group (8) | src MAC (6) | dst MAC (6) | src port (2) | dst port (2) | payload   encrypted
 *   GCM tag (16)
 * The nonce is session id | counter, so it never repeats for one sender.
 * A datagram that fails to authenticate is answered with a bare "PRAN" (another password).
 *
 * [lan] port (default 27660) is the first of 8 UDP ports; each copy takes the first free one,
 * so several copies run on one PC. Broadcasts go to every port of each private interface's
 * broadcast address and of 127.0.0.1. */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>   /* before anything pulls in windows.h */
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <bcrypt.h>
#endif

#include "psprecomp/hle.h"
#include "psprecomp/mem.h"
#include "psprecomp/mods.h"
#include "psprecomp/lan.h"
#include "psprecomp/window.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define E_ADHOC_INVALID_SOCKET_ID   0x80410701u
#define E_ADHOC_INVALID_ADDR        0x80410702u
#define E_ADHOC_INVALID_PORT        0x80410703u
#define E_ADHOC_INVALID_DATALEN     0x80410705u
#define E_ADHOC_NOT_ENOUGH_SPACE    0x80400706u
#define E_ADHOC_WOULD_BLOCK         0x80410709u
#define E_ADHOC_PORT_IN_USE         0x8041070Au
#define E_ADHOC_SOCKET_ID_NOT_AVAIL 0x8041070Fu
#define E_ADHOC_INVALID_ARG         0x80410711u
#define E_ADHOC_NOT_INITIALIZED     0x80410712u
#define E_ADHOC_TIMEOUT             0x80410715u
#define E_ADHOCCTL_WLAN_SWITCH_OFF  0x80410B03u
#define E_ADHOCCTL_INVALID_ARG      0x80410B04u

#define PDP_MAX     8          /* PDP sockets per game */
#define PDP_QUEUE   64         /* datagrams held per socket; the oldest goes when full */
#define PDP_DATA    8192       /* largest datagram (the game's buffers are 0x2000) */
#define HDR         16         /* magic, session, counter */
#define INNER       24         /* group, src MAC, dst MAC, ports */
#define TAG         16
#define WIRE_MAX    (HDR + INNER + PDP_DATA + TAG)
#define PORTS       8
#define PEERS       32

static uint8_t g_mac[6];
static int g_state;            /* adhocctl state: 0 disconnected, 1 connected */
static int g_failed;           /* the last connect could not open the link */
static char g_name[17], g_pass[64];   /* [lan] name / password; read once, then kept here */
static char g_group[8];
static char g_product[10];     /* the game's ad hoc id (sceNetAdhocctlInit) */

typedef struct { uint8_t mac[6]; uint16_t port; uint16_t len; uint8_t data[PDP_DATA]; } pdp_pkt;
typedef struct { int used; uint16_t port; pdp_pkt *q; int head, n; } pdp_sock;
static pdp_sock g_pdp[PDP_MAX];

static void guest_read(uint32_t a, void *dst, size_t n) { uint8_t *d = (uint8_t *)dst; for (size_t i = 0; i < n; i++) d[i] = psp_read8(a + (uint32_t)i); }
static void guest_write(uint32_t a, const void *src, size_t n) { const uint8_t *s = (const uint8_t *)src; for (size_t i = 0; i < n; i++) psp_write8(a + (uint32_t)i, s[i]); }
static int mac_bcast(const uint8_t *m) { return m[0] == 0xFF && m[1] == 0xFF && m[2] == 0xFF && m[3] == 0xFF && m[4] == 0xFF && m[5] == 0xFF; }

#ifdef _WIN32
static SRWLOCK g_lock = SRWLOCK_INIT;   /* static: the PC menu may ask before psp_net_register */
static SOCKET g_sock = INVALID_SOCKET;
static int g_base, g_myport;
static uint8_t g_sid[4];
static uint64_t g_ctr;
static BCRYPT_ALG_HANDLE g_aes;
static BCRYPT_KEY_HANDLE g_key;
static uint32_t g_bcast[16]; static int g_nbcast;   /* network order */
static struct { int used; uint8_t sid[4], mac[6]; struct sockaddr_in at; uint64_t hi, win; ULONGLONG seen; } g_peer[PEERS];
static unsigned g_bad;

/* 10/8, 172.16/12, 192.168/16, 169.254/16, 127/8, 100.64/10 (CGNAT: Tailscale) */
static int private_ip(uint32_t be) {
    const uint32_t a = ntohl(be);
    return (a >> 24) == 10 || (a >> 20) == 0xAC1 || (a >> 16) == 0xC0A8 || (a >> 16) == 0xA9FE || (a >> 24) == 127 || (a >> 22) == (100u << 2 | 1);
}

static void interfaces(void) {
    g_nbcast = 0;
    ULONG sz = 16384; IP_ADAPTER_ADDRESSES *aa = (IP_ADAPTER_ADDRESSES *)malloc(sz);
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &sz) == ERROR_BUFFER_OVERFLOW) {
        free(aa); aa = (IP_ADAPTER_ADDRESSES *)malloc(sz); }
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &sz) == NO_ERROR)
        for (IP_ADAPTER_ADDRESSES *a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u && g_nbcast < 16; u = u->Next) {
                const uint32_t ip = ((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr;
                const unsigned pl = u->OnLinkPrefixLength;
                if (!private_ip(ip) || pl == 0 || pl > 30) continue;
                g_bcast[g_nbcast++] = htonl(ntohl(ip) | (0xFFFFFFFFu >> pl));
            }
        }
    free(aa);
}

/* The key: PBKDF2-HMAC-SHA256 of the password, salted with the game's ad hoc id. */
static int make_key(void) {
    char pw[96]; snprintf(pw, sizeof pw, "psprecomp-lan:%s", g_pass);
    uint8_t salt[32] = "psprecomp-adhoc-v1/"; memcpy(salt + 19, g_product, 9);   /* 19 + 9 = 28 bytes of salt */
    uint8_t k[32]; BCRYPT_ALG_HANDLE h; int ok = 0;
    if (BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
        ok = BCryptDeriveKeyPBKDF2(h, (PUCHAR)pw, (ULONG)strlen(pw), salt, 28, 100000, k, sizeof k, 0) == 0;
        BCryptCloseAlgorithmProvider(h, 0); }
    if (ok && !g_aes) ok = BCryptOpenAlgorithmProvider(&g_aes, BCRYPT_AES_ALGORITHM, NULL, 0) == 0
                       && BCryptSetProperty(g_aes, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof BCRYPT_CHAIN_MODE_GCM, 0) == 0;
    if (g_key) { BCryptDestroyKey(g_key); g_key = NULL; }
    if (ok) ok = BCryptGenerateSymmetricKey(g_aes, &g_key, NULL, 0, k, sizeof k, 0) == 0;
    SecureZeroMemory(k, sizeof k); SecureZeroMemory(pw, sizeof pw);
    return ok;
}

static void net_close(void) {
    if (g_sock != INVALID_SOCKET) { closesocket(g_sock); g_sock = INVALID_SOCKET; fprintf(stderr, "net: closed\n"); }
    memset(g_peer, 0, sizeof g_peer);
}

static int net_open(void) {
    if (g_sock != INVALID_SOCKET) return 1;
    static int wsa; WSADATA wd; if (!wsa) wsa = WSAStartup(MAKEWORD(2, 2), &wd) == 0;
    if (!wsa || !make_key()) { fprintf(stderr, "net: crypto/socket setup failed\n"); psp_error("Multiplayer", "Could not start the network.", 8); return 0; }
    g_base = (int)GetPrivateProfileIntA("lan", "port", 27660, psp_ini_path());
    if (g_base < 1024 || g_base > 65535 - PORTS) g_base = 27660;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    BOOL on = TRUE; u_long nb = 1; int rb = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof on);   /* nobody else may bind over it */
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof on);
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rb, sizeof rb);
    ioctlsocket(s, FIONBIO, &nb);
    g_myport = 0;
    for (int i = 0; i < PORTS && !g_myport; i++) {
        struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons((u_short)(g_base + i));
        if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) g_myport = g_base + i;
    }
    if (!g_myport) {
        char m[96]; closesocket(s);
        snprintf(m, sizeof m, "UDP ports %d-%d are all in use.", g_base, g_base + PORTS - 1);
        fprintf(stderr, "net: %s\n", m); psp_error("Multiplayer", m, 8); return 0; }
    g_sock = s;
    BCryptGenRandom(NULL, g_sid, sizeof g_sid, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    g_ctr = 0; g_bad = 0;
    interfaces();
    fprintf(stderr, "net: listening on UDP %d, %d LAN interface(s)\n", g_myport, g_nbcast);
    return 1;
}

static void sendto_port(const uint8_t *w, int n, uint32_t ip_be, int port) {
    struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_addr.s_addr = ip_be; a.sin_port = htons((u_short)port);
    sendto(g_sock, (const char *)w, n, 0, (struct sockaddr *)&a, sizeof a);
}

static int net_send(const uint8_t *dmac, uint16_t sport, uint16_t dport, const uint8_t *data, int len) {
    static uint8_t pt[INNER + PDP_DATA], w[WIRE_MAX];
    if (g_sock == INVALID_SOCKET) return 0;
    memcpy(pt, g_group, 8); memcpy(pt + 8, g_mac, 6); memcpy(pt + 14, dmac, 6);
    pt[20] = (uint8_t)(sport >> 8); pt[21] = (uint8_t)sport; pt[22] = (uint8_t)(dport >> 8); pt[23] = (uint8_t)dport;
    memcpy(pt + INNER, data, (size_t)len);
    const uint64_t c = ++g_ctr;
    memcpy(w, "PRA1", 4); memcpy(w + 4, g_sid, 4); for (int i = 0; i < 8; i++) w[8 + i] = (uint8_t)(c >> (56 - 8 * i));
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai; BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = w + 4; ai.cbNonce = 12; ai.pbAuthData = w; ai.cbAuthData = HDR; ai.pbTag = w + HDR + INNER + len; ai.cbTag = TAG;
    ULONG out = 0;
    if (BCryptEncrypt(g_key, pt, (ULONG)(INNER + len), &ai, NULL, 0, w + HDR, (ULONG)(INNER + len), &out, 0) != 0) return 0;
    const int n = HDR + INNER + len + TAG;
    if (!mac_bcast(dmac))
        for (int i = 0; i < PEERS; i++)
            if (g_peer[i].used && !memcmp(g_peer[i].mac, dmac, 6)) {
                sendto(g_sock, (const char *)w, n, 0, (struct sockaddr *)&g_peer[i].at, sizeof g_peer[i].at); return 1; }
    for (int p = g_base; p < g_base + PORTS; p++) {   /* broadcast, or a MAC not heard from yet */
        for (int b = 0; b < g_nbcast; b++) sendto_port(w, n, g_bcast[b], p);
        if (p != g_myport) sendto_port(w, n, htonl(INADDR_LOOPBACK), p);
    }
    return 1;
}

static void deliver(const uint8_t *smac, uint16_t sport, uint16_t dport, const uint8_t *data, int len) {
    for (int i = 0; i < PDP_MAX; i++) {
        pdp_sock *s = &g_pdp[i];
        if (!s->used || s->port != dport) continue;
        if (s->n == PDP_QUEUE) { s->head = (s->head + 1) % PDP_QUEUE; s->n--; }   /* full: drop the oldest */
        pdp_pkt *p = &s->q[(s->head + s->n) % PDP_QUEUE]; s->n++;
        memcpy(p->mac, smac, 6); p->port = sport; p->len = (uint16_t)len; memcpy(p->data, data, (size_t)len);
        return;
    }
}

/* Another password nearby. The game's own lists just stay empty, so say why, renewed while
 * it lasts. A datagram that fails to authenticate (from = its sender) is answered with a
 * bare "PRAN", so the other side, often the one looking for games, is told too (from = NULL).
 * It carries nothing, is smaller than what prompts it and goes out at most every 2 s. */
static ULONGLONG g_other_pass;   /* when one was last heard (psp_lan_status) */
static void mismatch(const struct sockaddr_in *from) {
    static ULONGLONG told, sent;
    const ULONGLONG now = GetTickCount64();
    g_other_pass = now;
    if (now - told > 2000) { told = now; psp_error("Multiplayer", "A player nearby uses another password.", 5); }
    if (from && now - sent > 2000) { sent = now; sendto(g_sock, "PRAN", 4, 0, (const struct sockaddr *)from, sizeof *from); }
}

/* Take what has arrived: authenticate, replay-check, hand to the PDP socket it is for. */
static void net_poll(void) {
    static uint8_t w[WIRE_MAX + 1], pt[INNER + PDP_DATA];
    if (g_sock == INVALID_SOCKET) return;
    for (int budget = 0; budget < 256; budget++) {
        struct sockaddr_in from; int fl = sizeof from;
        const int n = recvfrom(g_sock, (char *)w, sizeof w, 0, (struct sockaddr *)&from, &fl);
        if (n == SOCKET_ERROR) { if (WSAGetLastError() == WSAEWOULDBLOCK) return; continue; }   /* (ICMP port unreachable etc.) */
        if (n == 4 && !memcmp(w, "PRAN", 4) && private_ip(from.sin_addr.s_addr)) { mismatch(NULL); continue; }
        if (n < HDR + INNER + TAG || n > WIRE_MAX || memcmp(w, "PRA1", 4) || !private_ip(from.sin_addr.s_addr) || !memcmp(w + 4, g_sid, 4)) continue;
        uint64_t c = 0; for (int i = 0; i < 8; i++) c = c << 8 | w[8 + i];
        int pi = -1;
        for (int i = 0; i < PEERS; i++) if (g_peer[i].used && !memcmp(g_peer[i].sid, w + 4, 4)) { pi = i; break; }
        if (pi >= 0 && (c + 64 <= g_peer[pi].hi || (c <= g_peer[pi].hi && (g_peer[pi].win >> (g_peer[pi].hi - c) & 1)))) continue;   /* replayed / duplicate */
        const int ilen = n - HDR - TAG;
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai; BCRYPT_INIT_AUTH_MODE_INFO(ai);
        ai.pbNonce = w + 4; ai.cbNonce = 12; ai.pbAuthData = w; ai.cbAuthData = HDR; ai.pbTag = w + n - TAG; ai.cbTag = TAG;
        ULONG out = 0;
        if (BCryptDecrypt(g_key, w + HDR, (ULONG)ilen, &ai, NULL, 0, pt, (ULONG)ilen, &out, 0) != 0) {
            if (g_bad++ < 1 || (g_bad & (g_bad - 1)) == 0)   /* 1, 2, 4, 8, ...: say so without flooding the log */
                fprintf(stderr, "net: %u datagram(s) failed to authenticate (another password?)\n", g_bad);
            mismatch(&from);
            continue; }
        if (memcmp(pt, g_group, 8) || !memcmp(pt + 8, g_mac, 6) || (!mac_bcast(pt + 14) && memcmp(pt + 14, g_mac, 6))) continue;
        if (pi < 0) {   /* a new peer: the slot heard from longest ago */
            pi = 0; for (int i = 1; i < PEERS; i++) if (!g_peer[i].used || (g_peer[pi].used && g_peer[i].seen < g_peer[pi].seen)) pi = i;
            memset(&g_peer[pi], 0, sizeof g_peer[pi]); g_peer[pi].used = 1; memcpy(g_peer[pi].sid, w + 4, 4); memcpy(g_peer[pi].mac, pt + 8, 6);
            fprintf(stderr, "net: peer %02x:%02x:%02x:%02x:%02x:%02x at %u.%u.%u.%u:%u\n", pt[8], pt[9], pt[10], pt[11], pt[12], pt[13],
                    from.sin_addr.S_un.S_un_b.s_b1, from.sin_addr.S_un.S_un_b.s_b2, from.sin_addr.S_un.S_un_b.s_b3, from.sin_addr.S_un.S_un_b.s_b4, ntohs(from.sin_port));
        } else if (memcmp(g_peer[pi].mac, pt + 8, 6)) continue;   /* one session, one MAC */
        if (c > g_peer[pi].hi) { const uint64_t d = c - g_peer[pi].hi; g_peer[pi].win = d >= 64 ? 1 : (g_peer[pi].win << d) | 1; g_peer[pi].hi = c; }
        else g_peer[pi].win |= 1ull << (g_peer[pi].hi - c);
        g_peer[pi].at = from; g_peer[pi].seen = GetTickCount64();
        deliver(pt + 8, (uint16_t)(pt[20] << 8 | pt[21]), (uint16_t)(pt[22] << 8 | pt[23]), pt + INNER, ilen - INNER);
    }
}

static void lock(void) { AcquireSRWLockExclusive(&g_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&g_lock); }
static void random_mac(void) { BCryptGenRandom(NULL, g_mac, 6, BCRYPT_USE_SYSTEM_PREFERRED_RNG); g_mac[0] = (uint8_t)((g_mac[0] & 0xFC) | 0x02); }   /* unicast, locally administered */
#else
static int net_open(void) { return 0; }
static void net_close(void) {}
static int net_send(const uint8_t *d, uint16_t a, uint16_t b, const uint8_t *x, int n) { (void)d; (void)a; (void)b; (void)x; (void)n; return 0; }
static void net_poll(void) {}
static void lock(void) {}
static void unlock(void) {}
static void random_mac(void) { for (int i = 0; i < 6; i++) g_mac[i] = (uint8_t)rand(); g_mac[0] = (uint8_t)((g_mac[0] & 0xFC) | 0x02); }
#endif

/* ---- the player's settings ([lan] in settings.ini), also set from the PC menu ---- */
static void ini_put(const char *key, const char *v) {
#ifdef _WIN32
    WritePrivateProfileStringA("lan", key, v, psp_ini_path());
#else
    (void)key; (void)v;
#endif
}
static void clean_name(char *dst, const char *s) {   /* printable ASCII, 16 at most, no outer spaces */
    size_t k = 0;
    for (; *s == ' '; s++) {}
    for (; *s && k < 16; s++) if (*s >= 0x20 && *s < 0x7F) dst[k++] = *s;
    while (k && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}
static void lan_load(void) {
    static int done; if (done) return; done = 1;
    char s[96] = "";
#ifdef _WIN32
    GetPrivateProfileStringA("lan", "name", "", s, sizeof s, psp_ini_path());
#endif
    clean_name(g_name, s);
    if (!g_name[0]) {   /* a first start: a name of its own, so two new players do not both show as "Player" */
        unsigned r = 0;
#ifdef _WIN32
        BCryptGenRandom(NULL, (PUCHAR)&r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
#else
        r = (unsigned)rand();
#endif
        snprintf(g_name, sizeof g_name, "Player%03u", r % 1000); ini_put("name", g_name);
    }
#ifdef _WIN32
    GetPrivateProfileStringA("lan", "password", "", g_pass, sizeof g_pass, psp_ini_path());
#endif
}
const char *psp_lan_name(void) { lan_load(); return g_name; }
void psp_lan_set_name(const char *s) {
    char n[17]; lan_load(); clean_name(n, s ? s : "");
    if (!n[0] || !strcmp(n, g_name)) return;
    lock(); memcpy(g_name, n, sizeof n); unlock(); ini_put("name", g_name);
}
const char *psp_lan_password(void) { lan_load(); return g_pass; }
void psp_lan_set_password(const char *s) {
    lan_load(); if (!s) s = "";
    if (!strcmp(s, g_pass)) return;
    lock();
    snprintf(g_pass, sizeof g_pass, "%s", s);
#ifdef _WIN32
    if (g_sock != INVALID_SOCKET) { make_key(); memset(g_peer, 0, sizeof g_peer); g_other_pass = 0; }   /* live: switch now */
#endif
    unlock(); ini_put("password", g_pass);
}
int psp_lan_status(int *players, int *port) {
    int n = 0, st = 0, pt = 0;
    lock();
#ifdef _WIN32
    if (g_sock != INVALID_SOCKET) {
        st = 1; pt = g_myport; const ULONGLONG now = GetTickCount64();
        for (int i = 0; i < PEERS; i++) if (g_peer[i].used && now - g_peer[i].seen < 10000) n++;
        if (!n && g_other_pass && now - g_other_pass < 10000) st = 2;
    } else if (g_failed) st = -1;
#endif
    unlock();
    if (players) *players = n;
    if (port) *port = pt;
    return st;
}

/* ---- sceNet --------------------------------------------------------------- */
static void hle_ok(void) { psp_ret(0); }
static void hle_GetLocalEtherAddr(void) { if (psp_arg(0)) guest_write(psp_arg(0), g_mac, 6); psp_ret(0); }
static void hle_EtherNtostr(void) {   /* (mac, char[18]) */
    uint8_t m[6]; char s[18];
    if (!psp_arg(0) || !psp_arg(1)) { psp_ret(E_ADHOC_INVALID_ARG); return; }
    guest_read(psp_arg(0), m, 6);
    snprintf(s, sizeof s, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    guest_write(psp_arg(1), s, 18); psp_ret(0);
}
static void hle_EtherStrton(void) {   /* (str, mac) */
    char s[18]; unsigned v[6] = { 0 }; uint8_t m[6];
    if (!psp_arg(0) || !psp_arg(1)) { psp_ret(E_ADHOC_INVALID_ARG); return; }
    psp_str(psp_arg(0), s, sizeof s);
    sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    for (int i = 0; i < 6; i++) m[i] = (uint8_t)v[i];
    guest_write(psp_arg(1), m, 6); psp_ret(0);
}
static void hle_WlanGetSwitchState(void) { psp_ret(1); }   /* the switch is always on: nothing opens until the game connects */

/* ---- sceNetAdhocctl ------------------------------------------------------- */
static void hle_AdhocctlInit(void) {   /* (stack, prio, product { int type; char id[9]; }) */
    if (psp_arg(2)) guest_read(psp_arg(2) + 4, g_product, 9);
    g_product[9] = 0;
    psp_ret(0);
}
static void hle_AdhocctlConnect(void) {
    if (!psp_arg(0)) { psp_ret(E_ADHOCCTL_INVALID_ARG); return; }
    lock();
    guest_read(psp_arg(0), g_group, 8);
    for (int i = 0; i < 8; i++) if (!g_group[i]) { memset(g_group + i, 0, (size_t)(8 - i)); break; }
    const int ok = net_open();
    g_failed = !ok;
    if (ok) g_state = 1;
    unlock();
    fprintf(stderr, "net: connect \"%.8s\" (%s): %s\n", g_group, g_product, ok ? "ok" : "failed");
    psp_ret(ok ? 0 : E_ADHOCCTL_WLAN_SWITCH_OFF);
}
static void hle_AdhocctlDisconnect(void) { lock(); net_close(); g_state = 0; g_failed = 0; unlock(); psp_ret(0); }
static void hle_AdhocctlGetState(void) { if (psp_arg(0)) psp_write32(psp_arg(0), (uint32_t)g_state); psp_ret(0); }
static void hle_AdhocctlGetScanInfo(void) { if (psp_arg(0)) psp_write32(psp_arg(0), 0); psp_ret(0); }   /* no other groups: every copy joins the game's own */

/* ---- sceNetAdhoc PDP ------------------------------------------------------ */
static int port_used(uint16_t p) { for (int i = 0; i < PDP_MAX; i++) if (g_pdp[i].used && g_pdp[i].port == p) return 1; return 0; }
static pdp_sock *pdp(int id) { return id >= 1 && id <= PDP_MAX && g_pdp[id - 1].used ? &g_pdp[id - 1] : NULL; }

static void hle_AdhocTerm(void) {
    lock();
    for (int i = 0; i < PDP_MAX; i++) { free(g_pdp[i].q); memset(&g_pdp[i], 0, sizeof g_pdp[i]); }
    unlock(); psp_ret(0);
}
static void hle_PdpCreate(void) {   /* (mac, port, bufsize, flag) -> id */
    uint8_t m[6]; uint32_t port = psp_arg(1) & 0xFFFF, r;
    if (!psp_arg(0)) { psp_ret(E_ADHOC_INVALID_ARG); return; }
    guest_read(psp_arg(0), m, 6);
    if (memcmp(m, g_mac, 6)) { psp_ret(E_ADHOC_INVALID_ADDR); return; }
    if (port == 0xFFFF) { psp_ret(E_ADHOC_INVALID_PORT); return; }
    lock();
    if (port == 0) { port = 0x8000; while (port_used((uint16_t)port)) port++; }
    int id = 0; for (int i = 0; i < PDP_MAX && !id; i++) if (!g_pdp[i].used) id = i + 1;
    if (port_used((uint16_t)port)) r = E_ADHOC_PORT_IN_USE;
    else if (!id) r = E_ADHOC_SOCKET_ID_NOT_AVAIL;
    else if (!(g_pdp[id - 1].q = (pdp_pkt *)calloc(PDP_QUEUE, sizeof(pdp_pkt)))) r = E_ADHOC_SOCKET_ID_NOT_AVAIL;
    else { g_pdp[id - 1].used = 1; g_pdp[id - 1].port = (uint16_t)port; r = (uint32_t)id; }
    unlock();
    fprintf(stderr, "net: pdp create port %u -> 0x%X\n", port, r);
    psp_ret(r);
}
static void hle_PdpDelete(void) {
    lock();
    pdp_sock *s = pdp((int)psp_arg(0)); uint32_t r = E_ADHOC_INVALID_SOCKET_ID;
    if (s) { free(s->q); memset(s, 0, sizeof *s); r = 0; }
    unlock(); psp_ret(r);
}
static void hle_PdpSend(void) {   /* (id, dmac, dport, data, len, timeout, flag) */
    static uint8_t buf[PDP_DATA];
    const int len = (int)psp_arg(4); uint8_t dm[6]; uint32_t r = 0;
    lock();
    pdp_sock *s = pdp((int)psp_arg(0));
    if (!s) r = E_ADHOC_INVALID_SOCKET_ID;
    else if (!psp_arg(1)) r = E_ADHOC_INVALID_ADDR;
    else if (len <= 0 || len > PDP_DATA || !psp_arg(3)) r = E_ADHOC_INVALID_DATALEN;
    else if (!(psp_arg(2) & 0xFFFF)) r = E_ADHOC_INVALID_PORT;
    else {
        guest_read(psp_arg(1), dm, 6); guest_read(psp_arg(3), buf, (size_t)len);
        if (!net_send(dm, s->port, (uint16_t)psp_arg(2), buf, len)) r = E_ADHOC_INVALID_ADDR;
    }
    unlock(); psp_ret(r);
}
static void hle_PdpRecv(void) {   /* (id, mac out, u16 port out, buf, int *len in/out, timeout, flag) */
    const uint32_t lenp = psp_arg(4), bufp = psp_arg(3); uint32_t r;
    if (!bufp || !lenp) { psp_ret(E_ADHOC_INVALID_ARG); return; }
    lock();
    pdp_sock *s = pdp((int)psp_arg(0));
    if (!s) r = E_ADHOC_INVALID_SOCKET_ID;
    else {
        net_poll();
        if (!s->n) r = (psp_arg(6) & 1) ? E_ADHOC_WOULD_BLOCK : E_ADHOC_TIMEOUT;
        else {
            pdp_pkt *p = &s->q[s->head]; const int cap = (int)psp_read32(lenp);
            if (cap < p->len) { psp_write32(lenp, p->len); r = E_ADHOC_NOT_ENOUGH_SPACE; }
            else {
                guest_write(bufp, p->data, p->len); psp_write32(lenp, p->len);
                if (psp_arg(1)) guest_write(psp_arg(1), p->mac, 6);
                if (psp_arg(2)) psp_write16(psp_arg(2), p->port);
                s->head = (s->head + 1) % PDP_QUEUE; s->n--; r = 0;
            }
        }
    }
    unlock(); psp_ret(r);
}

void psp_net_register(void) {
    random_mac(); lan_load();
    psp_hle_register(0x39AF39A6, "sceNet", "sceNetInit",              hle_ok);
    psp_hle_register(0x281928A9, "sceNet", "sceNetTerm",              hle_ok);
    psp_hle_register(0xAD6844C6, "sceNet", "sceNetThreadAbort",       hle_ok);
    psp_hle_register(0x0BF0A3AE, "sceNet", "sceNetGetLocalEtherAddr", hle_GetLocalEtherAddr);
    psp_hle_register(0x89360950, "sceNet", "sceNetEtherNtostr",       hle_EtherNtostr);
    psp_hle_register(0xD27961C9, "sceNet", "sceNetEtherStrton",       hle_EtherStrton);
    psp_hle_register(0xD7763699, "sceWlanDrv", "sceWlanGetSwitchState", hle_WlanGetSwitchState);
    psp_hle_register(0xE26F226E, "sceNetAdhocctl", "sceNetAdhocctlInit",        hle_AdhocctlInit);
    psp_hle_register(0x9D689E13, "sceNetAdhocctl", "sceNetAdhocctlTerm",        hle_AdhocctlDisconnect);
    psp_hle_register(0x20B317A0, "sceNetAdhocctl", "sceNetAdhocctlAddHandler",  hle_ok);   /* handler id 0; the game polls the state */
    psp_hle_register(0x6402490B, "sceNetAdhocctl", "sceNetAdhocctlDelHandler",  hle_ok);
    psp_hle_register(0x0AD043ED, "sceNetAdhocctl", "sceNetAdhocctlConnect",     hle_AdhocctlConnect);
    psp_hle_register(0x34401D65, "sceNetAdhocctl", "sceNetAdhocctlDisconnect",  hle_AdhocctlDisconnect);
    psp_hle_register(0x75ECD386, "sceNetAdhocctl", "sceNetAdhocctlGetState",    hle_AdhocctlGetState);
    psp_hle_register(0x81AEE1BE, "sceNetAdhocctl", "sceNetAdhocctlGetScanInfo", hle_AdhocctlGetScanInfo);
    psp_hle_register(0xE1D621D7, "sceNetAdhoc", "sceNetAdhocInit",      hle_ok);
    psp_hle_register(0xA62C6F57, "sceNetAdhoc", "sceNetAdhocTerm",      hle_AdhocTerm);
    psp_hle_register(0x6F92741B, "sceNetAdhoc", "sceNetAdhocPdpCreate", hle_PdpCreate);
    psp_hle_register(0x7F27BB5E, "sceNetAdhoc", "sceNetAdhocPdpDelete", hle_PdpDelete);
    psp_hle_register(0xABED3790, "sceNetAdhoc", "sceNetAdhocPdpSend",   hle_PdpSend);
    psp_hle_register(0xDFE53E03, "sceNetAdhoc", "sceNetAdhocPdpRecv",   hle_PdpRecv);
}
