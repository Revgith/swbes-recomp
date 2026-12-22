/* psprecomp -- ad hoc wireless over the LAN: sceNet, sceNetAdhoc (PDP), sceNetAdhocctl, sceWlan.
 *
 * A PSP in ad hoc mode joins a named group and swaps datagrams ("PDP") with the other PSPs
 * in it, addressed by MAC and port. Here each running copy is one PSP: it gets a random MAC
 * per launch, and its datagrams travel as UDP between PCs.
 *
 * Nothing listens until the game connects (sceNetAdhocctlConnect); the socket closes on
 * disconnect. Each time it opens, a copy starts a session: a random session id and a new
 * P-384 key pair.
 *
 *   HELLO   (group key)  session id, MAC, public key. Sent to every LAN broadcast address,
 *           127.0.0.1 and [lan] peers once a second, to each local address in turn
 *           (sweep), and straight back to a new sender.
 *           The group key comes from [lan] password and a fingerprint of the build, the
 *           game and its gameplay mods, so another password or version cannot take part.
 *   DATA    (pair key)   the game's datagrams, one UDP datagram each, sent only to copies
 *           that said HELLO. Each pair of sessions has its own key (ECDH of the two key
 *           pairs, bound to the group key), so a copy with the password still cannot
 *           read or forge what two others send each other, and nothing recorded from an
 *           earlier session is accepted: that session's key is gone.
 *
 * HELLOs never reach the game, and DATA is replay-checked per session. Datagrams count only
 * from private, link-local, loopback and on-link addresses (Tailscale's 100.64/10 included)
 * and from [lan] peers. Guest memory is reached only through psp_read / psp_write, which
 * bounds every access to the PSP's own address space.
 *
 * Wire format (the header is in clear and authenticated; the nonce is session | counter):
 *   "PRA2" HELLO / "PRP2" DATA (4) | fingerprint (4) | session id (4) | counter (8)
 *   HELLO: group (8) | MAC (6) | public key X | Y (96)              encrypted
 *   DATA:  src MAC (6) | dst MAC (6) | src port (2) | dst port (2) | payload; ports 0 0 =
 *          a control message (the host's rules)                     encrypted
 *   GCM tag (16)
 * A HELLO that fails to authenticate is answered with a bare "PRAN" | fingerprint, so both
 * sides can tell the player whether a password or a version differs.
 *
 * [lan] port (default 27660) is the first of 8 UDP ports; each copy takes the first free one,
 * so several copies run on one PC. */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>   /* before anything pulls in windows.h */
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#include <iphlpapi.h>
#include <windows.h>
#include <bcrypt.h>
#endif

#include "psprecomp/hle.h"
#include "psprecomp/mem.h"
#include "psprecomp/mods.h"
#include "psprecomp/lan.h"
#include "psprecomp/window.h"
#include "lan_sys.h"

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
#define HDR         20         /* magic, fingerprint, session, counter */
#define INNER       16         /* src MAC, dst MAC, ports */
#define TAG         16
#define COORD       48         /* P-384 */
#define PUB         (2 * COORD) /* public key, X | Y */
#define HELLO       (8 + 6 + PUB)
#define WIRE_MAX    (HDR + INNER + PDP_DATA + TAG)
#define PORTS       8
#define PEERS       32
#define DIRECT      8
#define MENU_KEEP   600000     /* ms: the PC menu's link stays open after the menu closes */
#define LIVE        10000      /* ms: a peer heard from this recently is in the game */

static uint8_t g_mac[6];
static int g_state;            /* adhocctl state: 0 disconnected, 1 connected */
static int g_failed;           /* the last connect could not open the link: 1 no socket or port, 2 no encryption */
static char g_name[17], g_pass[64], g_peers[256];   /* [lan] name / password / peers; read once, then kept here */
static char g_group[8];
static char g_product[10];     /* the game's ad hoc id (sceNetAdhocctlInit) */
static char g_compat[64];      /* the host program's build (psp_lan_set_compat) */
static char g_def_product[10], g_def_group[8];   /* psp_lan_set_game: for a link the PC menu opens */
static int g_menu_link; static unsigned long long g_menu_at;   /* the PC menu opened the link; last asked */
static int (*g_host_check)(void);
static struct { int aim, veh; unsigned long long at; } g_rules;   /* the host's, as last heard */
static uint8_t g_to[6];       /* who the game last sent to directly: in a client's game only ever its host */

typedef struct { uint8_t mac[6]; uint16_t port; uint16_t len; uint8_t data[PDP_DATA]; } pdp_pkt;
typedef struct { int used; uint16_t port; pdp_pkt *q; int head, n; } pdp_sock;
static pdp_sock g_pdp[PDP_MAX];

static void guest_read(uint32_t a, void *dst, size_t n) { uint8_t *d = (uint8_t *)dst; for (size_t i = 0; i < n; i++) d[i] = psp_read8(a + (uint32_t)i); }
static void guest_write(uint32_t a, const void *src, size_t n) { const uint8_t *s = (const uint8_t *)src; for (size_t i = 0; i < n; i++) psp_write8(a + (uint32_t)i, s[i]); }
static int mac_bcast(const uint8_t *m) { return m[0] == 0xFF && m[1] == 0xFF && m[2] == 0xFF && m[3] == 0xFF && m[4] == 0xFF && m[5] == 0xFF; }

int psp_lan_is_host(void) { return g_host_check && g_host_check(); }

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

#ifdef _WIN32
static SRWLOCK g_lock = SRWLOCK_INIT;   /* static: the PC menu may ask before psp_net_register */
static SOCKET g_sock = INVALID_SOCKET;
static int g_base, g_myport;
static uint8_t g_sid[4], g_fp[4], g_pub[PUB], g_gk[32];
static uint64_t g_ctr;
static BCRYPT_KEY_HANDLE g_key, g_ecdh;   /* group key (HELLOs); this session's key pair */
typedef struct {                            /* the networks this PC is on: interfaces() */
    uint32_t bcast[16]; int nbcast;                         /* broadcast addresses, network order */
    struct { uint32_t net, mask; } link[16]; int nlink;     /* our own subnets */
    struct { uint32_t net; int n; } sweep[4]; int nsweep;   /* addresses for sweep(), host order */
    uint32_t own[16]; int nown;                             /* this PC's own addresses, network order */
} nets_t;
static nets_t g_net;
static struct sockaddr_in g_direct[DIRECT]; static int g_ndirect;       /* [lan] peers, resolved */
static ULONGLONG g_direct_at;                                           /* when they were set */
static int g_lost;                                                      /* a [lan] peer whose name was not found */
static int g_sweep_i; static ULONGLONG g_sweep_at, g_sweep_step;        /* sweep(): the next address, when this round and step began */
static unsigned g_rx, g_unsent;                                         /* datagrams received / refused by the system since the link opened, for the log */
typedef struct { int used; uint8_t sid[4], mac[6], pub[PUB]; struct sockaddr_in at; uint64_t hi, win; ULONGLONG seen; BCRYPT_KEY_HANDLE key; } peer_t;
static peer_t g_peer[PEERS];
static unsigned g_bad;
static ULONGLONG g_hello_at, g_other[2];   /* last HELLO out; another password / version last heard */

static void lock(void) { AcquireSRWLockExclusive(&g_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&g_lock); }
static void random_mac(void) { BCryptGenRandom(NULL, g_mac, 6, BCRYPT_USE_SYSTEM_PREFERRED_RNG); g_mac[0] = (uint8_t)((g_mac[0] & 0xFC) | 0x02); }   /* unicast, locally administered */

/* 10/8, 172.16/12, 192.168/16, 169.254/16, 127/8. Not 100.64/10: ISPs with carrier-grade NAT
 * use it for their customers too (Tailscale, which also does, is on-link: interfaces()). */
static int private_ip(uint32_t be) {
    const uint32_t a = ntohl(be);
    return (a >> 24) == 10 || (a >> 20) == 0xAC1 || (a >> 16) == 0xC0A8 || (a >> 16) == 0xA9FE || (a >> 24) == 127;
}
/* On this PC's own subnets (Tailscale's whole 100.64/10 among them), a [lan] peer or this PC.
 * Only these get notices for what does not authenticate: a router passes a forwarded port's
 * packets on with any source, a forged private one too. */
static int near_ip(uint32_t be) {
    if ((ntohl(be) >> 24) == 127) return 1;
    for (int i = 0; i < g_net.nlink; i++) if ((ntohl(be) & g_net.link[i].mask) == g_net.link[i].net) return 1;
    for (int i = 0; i < g_ndirect; i++) if (g_direct[i].sin_addr.s_addr == be) return 1;
    return 0;
}
static int allowed(const struct sockaddr_in *f) {
    const uint32_t a = f->sin_addr.s_addr;
    if (private_ip(a)) return 1;
    for (int i = 0; i < g_net.nlink; i++) if ((ntohl(a) & g_net.link[i].mask) == g_net.link[i].net) return 1;
    for (int i = 0; i < g_ndirect; i++) if (g_direct[i].sin_addr.s_addr == a) return 1;
    return 0;
}

/* Fills *o. Every IPv4 network this PC is on, public ones too: its broadcast address, and the subnet,
 * whose senders are on the same link. */
static void interfaces(nets_t *o) {
    const ULONG fl = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    memset(o, 0, sizeof *o);
    ULONG sz = 16384; IP_ADAPTER_ADDRESSES *aa = (IP_ADAPTER_ADDRESSES *)malloc(sz);
    if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &sz) == ERROR_BUFFER_OVERFLOW) {
        free(aa); aa = (IP_ADAPTER_ADDRESSES *)malloc(sz); }
    const int ok = aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &sz) == NO_ERROR;
    if (ok)
        for (IP_ADAPTER_ADDRESSES *a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
                const uint32_t ip = ntohl(((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr);
                const unsigned pl = u->OnLinkPrefixLength;
                if (o->nown < 16) o->own[o->nown++] = htonl(ip);
                if (pl == 0 || pl > 32) continue;
                const uint32_t mask = pl == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> pl);
                if (o->nlink < 16) { o->link[o->nlink].net = ip & mask; o->link[o->nlink].mask = mask; o->nlink++; }
                if (pl <= 30 && o->nbcast < 16) o->bcast[o->nbcast++] = htonl(ip | ~mask);   /* /31 and /32 (VPNs) have none */
            }
            /* Tailscale gives its peers addresses all over 100.64/10, each a /32 */
            if (o->nlink < 16 && ((a->Description && wcsstr(a->Description, L"Tailscale")) || (a->FriendlyName && wcsstr(a->FriendlyName, L"Tailscale")))) {
                o->link[o->nlink].net = 100u << 24 | 64u << 16; o->link[o->nlink].mask = 0xFFC00000u; o->nlink++; }
        }
    for (int gw = 1; gw >= 0; gw--)   /* for sweep(): networks with a gateway first, virtual ones mostly have none */
        for (IP_ADAPTER_ADDRESSES *a = ok ? aa : NULL; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || (a->FirstGatewayAddress != NULL) != gw) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
                const uint32_t ip = ntohl(((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr);
                const unsigned pl = u->OnLinkPrefixLength;
                if (!pl || pl > 30 || o->nsweep >= 4 || !private_ip(htonl(ip))) continue;
                const uint32_t m = pl < 24 ? 0xFFFFFF00u : ~(0xFFFFFFFFu >> pl);   /* a large network: the 256 addresses around ours */
                o->sweep[o->nsweep].net = ip & m; o->sweep[o->nsweep++].n = (int)(~m + 1);
            }
        }
    free(aa);
}

/* [lan] peers: "host[:port]" separated by spaces, commas or semicolons. Without a port, all
 * 8 from [lan] port are tried. Resolved when the link opens (names: a DNS lookup).
 * *lost: one was not found. */
static int wsa_up(void) { static volatile LONG up; WSADATA wd; if (!up && WSAStartup(MAKEWORD(2, 2), &wd) == 0) InterlockedExchange(&up, 1); return up != 0; }   /* (a second start only counts twice) */
static int resolve_peers(const char *list, struct sockaddr_in *d, int *lost) {
    *lost = 0;
    if (!wsa_up()) return 0;
    char s[sizeof g_peers], *ctx = NULL; int nd = 0;
    snprintf(s, sizeof s, "%s", list);
    for (char *t = strtok_s(s, " ,;\t", &ctx); t && nd < DIRECT; t = strtok_s(NULL, " ,;\t", &ctx)) {
        char *c = strrchr(t, ':'); int port = 0;
        if (c) { *c = 0; port = atoi(c + 1); if (port < 1 || port > 65535) { *lost = 1; continue; } }
        struct addrinfo hint = { 0 }, *r = NULL; hint.ai_family = AF_INET; hint.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(t, NULL, &hint, &r) || !r) { *lost = 1; continue; }
        d[nd] = *(struct sockaddr_in *)r->ai_addr; d[nd].sin_port = htons((u_short)port); nd++;
        freeaddrinfo(r);
    }
    return nd;
}

/* Resolves g_peers on a thread of its own (a name that does not exist takes seconds); a live
 * link uses them at once. Call it unlocked. */
static volatile LONG g_res_gen;
static DWORD WINAPI resolver(void *u) {
    const LONG gen = (LONG)(intptr_t)u; char list[sizeof g_peers]; struct sockaddr_in d[DIRECT]; int lost;
    lock(); memcpy(list, g_peers, sizeof list); unlock();
    const int nd = resolve_peers(list, d, &lost);
    lock();
    if (gen == g_res_gen) {   /* not changed meanwhile */
        const int same = nd == g_ndirect && lost == g_lost;   /* a retry that changed nothing */
        if (nd) memcpy(g_direct, d, (size_t)nd * sizeof *d);
        g_ndirect = nd; g_lost = lost; g_direct_at = GetTickCount64(); g_hello_at = 0;
        if ((nd || lost) && !same) fprintf(stderr, "net: %d direct address(es)%s\n", nd, lost ? ", one or more not found" : ""); }
    unlock();
    return 0;
}
static void resolve_start(void) {
    HANDLE t = CreateThread(NULL, 0, resolver, (void *)(intptr_t)InterlockedIncrement(&g_res_gen), 0, NULL);
    if (t) CloseHandle(t);
}

/* What two copies must share to play together: the wire format, the game, this program's
 * build and the mods that replace game files (texture-only mods do not count). */
static void make_fp(void) {
    char s[1024]; size_t k = (size_t)snprintf(s, sizeof s, "psprecomp-lan/3|%s|%s", g_product, g_compat);
    for (int i = 0; i < psp_mods_count() && k < sizeof s; i++) {
        const psp_mod_t *m = psp_mods_get(i);
        if (m->on && m->files) k += (size_t)snprintf(s + k, sizeof s - k, "|%s %s", m->dir, m->version);
    }
    uint8_t h[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)s, (ULONG)strlen(s), h, sizeof h) == 0) memcpy(g_fp, h, 4);
}

/* The group key: PBKDF2-HMAC-SHA256 of the password, salted with the fingerprint. */
static int make_key(void) {
    char pw[96]; snprintf(pw, sizeof pw, "psprecomp-lan:%s", g_pass);
    uint8_t salt[20]; memcpy(salt, "psprecomp-adhoc-v2/", 16); memcpy(salt + 16, g_fp, 4);
    BCRYPT_ALG_HANDLE h; int ok = 0;
    if (BCryptOpenAlgorithmProvider(&h, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
        ok = BCryptDeriveKeyPBKDF2(h, (PUCHAR)pw, (ULONG)strlen(pw), salt, sizeof salt, 100000, g_gk, sizeof g_gk, 0) == 0;
        BCryptCloseAlgorithmProvider(h, 0); }
    if (g_key) { BCryptDestroyKey(g_key); g_key = NULL; }
    if (ok) ok = BCryptGenerateSymmetricKey(BCRYPT_AES_GCM_ALG_HANDLE, &g_key, NULL, 0, g_gk, sizeof g_gk, 0) == 0;
    SecureZeroMemory(pw, sizeof pw);
    return ok;
}

static void forget_peers(void) {
    for (int i = 0; i < PEERS; i++) if (g_peer[i].key) BCryptDestroyKey(g_peer[i].key);
    memset(g_peer, 0, sizeof g_peer);
}

static BCRYPT_KEY_HANDLE pair_key(const uint8_t *pub, const uint8_t *sid);
/* A new session: id, counter and key pair. Whatever peers knew of the old one is useless now. */
static int new_session(void) {
    BCryptGenRandom(NULL, g_sid, sizeof g_sid, BCRYPT_USE_SYSTEM_PREFERRED_RNG); g_ctr = 0;
    forget_peers();
    if (g_ecdh) { BCryptDestroyKey(g_ecdh); g_ecdh = NULL; }
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + PUB]; ULONG cb = 0;
    if (BCryptGenerateKeyPair(BCRYPT_ECDH_P384_ALG_HANDLE, &g_ecdh, 384, 0) || BCryptFinalizeKeyPair(g_ecdh, 0)
        || BCryptExportKey(g_ecdh, NULL, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof blob, &cb, 0) || cb != sizeof blob) return 0;
    memcpy(g_pub, blob + sizeof(BCRYPT_ECCKEY_BLOB), PUB);
    /* Try the key agreement on ourselves: under Wine without libgcrypt it fails, and every
     * other copy would look silent. */
    BCRYPT_KEY_HANDLE t = pair_key(g_pub, g_sid);
    if (!t) return 0;
    BCryptDestroyKey(t);
    g_hello_at = 0;
    return 1;
}

/* The key for one pair of sessions: ECDH of the two key pairs, run through HMAC with the
 * group key (so it also takes the password) and both session ids. Both ends get the same. */
static BCRYPT_KEY_HANDLE pair_key(const uint8_t *pub, const uint8_t *sid) {
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + PUB], raw[COORD], msg[4 + COORD + 8], key[32];
    BCRYPT_ECCKEY_BLOB *b = (BCRYPT_ECCKEY_BLOB *)blob;
    b->dwMagic = BCRYPT_ECDH_PUBLIC_P384_MAGIC; b->cbKey = COORD; memcpy(blob + sizeof *b, pub, PUB);
    BCRYPT_KEY_HANDLE pk = NULL, k = NULL; BCRYPT_SECRET_HANDLE sec = NULL; ULONG cb = 0;
    if (BCryptImportKeyPair(BCRYPT_ECDH_P384_ALG_HANDLE, NULL, BCRYPT_ECCPUBLIC_BLOB, &pk, blob, sizeof blob, 0) == 0   /* (an off-curve point fails here) */
        && BCryptSecretAgreement(g_ecdh, pk, &sec, 0) == 0
        && BCryptDeriveKey(sec, BCRYPT_KDF_RAW_SECRET, NULL, raw, sizeof raw, &cb, 0) == 0 && cb == sizeof raw) {
        const int lo = memcmp(g_sid, sid, 4) < 0;
        memcpy(msg, "pair", 4); memcpy(msg + 4, raw, COORD); memcpy(msg + 4 + COORD, lo ? g_sid : sid, 4); memcpy(msg + 8 + COORD, lo ? sid : g_sid, 4);
        if (BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, g_gk, sizeof g_gk, msg, sizeof msg, key, sizeof key) == 0)
            BCryptGenerateSymmetricKey(BCRYPT_AES_GCM_ALG_HANDLE, &k, NULL, 0, key, sizeof key, 0);
    }
    if (sec) BCryptDestroySecret(sec);
    if (pk) BCryptDestroyKey(pk);
    SecureZeroMemory(raw, sizeof raw); SecureZeroMemory(msg, sizeof msg); SecureZeroMemory(key, sizeof key);
    return k;
}

/* Header + encrypt pt (n bytes) into w: the datagram's length, or 0. */
static int seal(BCRYPT_KEY_HANDLE k, const char *magic, const uint8_t *pt, int n, uint8_t *w) {
    const uint64_t c = ++g_ctr;
    memcpy(w, magic, 4); memcpy(w + 4, g_fp, 4); memcpy(w + 8, g_sid, 4);
    for (int i = 0; i < 8; i++) w[12 + i] = (uint8_t)(c >> (56 - 8 * i));
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai; BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = w + 8; ai.cbNonce = 12; ai.pbAuthData = w; ai.cbAuthData = HDR; ai.pbTag = w + HDR + n; ai.cbTag = TAG;
    ULONG out = 0;
    return BCryptEncrypt(k, (PUCHAR)pt, (ULONG)n, &ai, NULL, 0, w + HDR, (ULONG)n, &out, 0) == 0 ? HDR + n + TAG : 0;
}
/* Authenticate and decrypt datagram w (n bytes) into pt: the plaintext's length, or -1. */
static int unseal(BCRYPT_KEY_HANDLE k, uint8_t *w, int n, uint8_t *pt) {
    const int m = n - HDR - TAG;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai; BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = w + 8; ai.cbNonce = 12; ai.pbAuthData = w; ai.cbAuthData = HDR; ai.pbTag = w + n - TAG; ai.cbTag = TAG;
    ULONG out = 0;
    return m >= 0 && BCryptDecrypt(k, w + HDR, (ULONG)m, &ai, NULL, 0, pt, (ULONG)m, &out, 0) == 0 ? m : -1;
}

static void send_to(const uint8_t *w, int n, const struct sockaddr_in *a) { if (sendto(g_sock, (const char *)w, n, 0, (const struct sockaddr *)a, sizeof *a) < 0) g_unsent++; }
static void send_ports(const uint8_t *w, int n, uint32_t ip_be) {   /* all 8 ports of one address */
    for (int p = g_base; p < g_base + PORTS; p++) {
        if (ip_be == htonl(INADDR_LOOPBACK) && p == g_myport) continue;
        struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_addr.s_addr = ip_be; a.sin_port = htons((u_short)p);
        send_to(w, n, &a);
    }
}

static int hello_make(uint8_t *w) {
    uint8_t pt[HELLO];
    memcpy(pt, g_group, 8); memcpy(pt + 8, g_mac, 6); memcpy(pt + 14, g_pub, PUB);
    return seal(g_key, "PRA2", pt, HELLO, w);
}
/* HELLO to one address, or (to = NULL) to everyone who might be in the game. */
static void hello(const struct sockaddr_in *to) {
    uint8_t w[HDR + HELLO + TAG]; const int n = hello_make(w);
    if (!n) return;
    if (to) { send_to(w, n, to); return; }
    g_hello_at = GetTickCount64();
    for (int b = 0; b < g_net.nbcast; b++) send_ports(w, n, g_net.bcast[b]);
    send_ports(w, n, htonl(INADDR_LOOPBACK));
    for (int d = 0; d < g_ndirect; d++) if (g_direct[d].sin_port) send_to(w, n, &g_direct[d]); else send_ports(w, n, g_direct[d].sin_addr.s_addr);
}

static int live(const peer_t *p, ULONGLONG now) { return p->used && p->key && now - p->seen < LIVE; }

static void pair_send(const peer_t *p, const uint8_t *dmac, uint16_t sport, uint16_t dport, const uint8_t *data, int len) {
    static uint8_t pt[INNER + PDP_DATA], w[WIRE_MAX];
    memcpy(pt, g_mac, 6); memcpy(pt + 6, dmac, 6);
    pt[12] = (uint8_t)(sport >> 8); pt[13] = (uint8_t)sport; pt[14] = (uint8_t)(dport >> 8); pt[15] = (uint8_t)dport;
    memcpy(pt + INNER, data, (size_t)len);
    const int n = seal(p->key, "PRP2", pt, INNER + len, w);
    if (n) send_to(w, n, &p->at);
}

/* The host's rules, to one client: settings every player in the game uses. */
static void send_rules(const peer_t *p) {
    const psp_settings_t *s = psp_settings();
    const uint8_t r[3] = { 3, (uint8_t)s->aim_assist, (uint8_t)s->veh_assist };
    pair_send(p, p->mac, 0, 0, r, sizeof r);
}
static void control(const uint8_t *from, const uint8_t *d, int n) {
    if (n >= 3 && d[0] == 3 && d[1] <= 2 && d[2] <= 1 && !memcmp(from, g_to, 6) && !psp_lan_is_host()) {   /* any player may send this: only the host's counts */
        g_rules.aim = d[1]; g_rules.veh = d[2]; g_rules.at = GetTickCount64(); }
}

static void net_close(void) {
    if (g_sock != INVALID_SOCKET) { closesocket(g_sock); g_sock = INVALID_SOCKET; fprintf(stderr, "net: closed, %u datagram(s) received, %u not sent\n", g_rx, g_unsent); lan_sys_link(0, 0, 0); }
    forget_peers(); g_rules.at = 0; memset(g_to, 0, sizeof g_to); g_menu_link = 0;
}

/* The link is open: if the game or the mods changed since, a new key and session to match. */
static int refresh_fp(void) {
    uint8_t old[4]; memcpy(old, g_fp, 4); make_fp();
    if (!memcmp(old, g_fp, 4)) return 1;
    g_other[0] = g_other[1] = 0;
    return make_key() && new_session();
}

static int net_open(int quiet) {   /* quiet: the PC menu shows the failure itself, no popup */
    if (g_sock != INVALID_SOCKET) {   /* opened by the PC menu: the game's own id now, and the router's port */
        if (refresh_fp()) { if (!quiet) lan_sys_link(g_myport, g_base, g_pass[0] != 0); return 1; }
        net_close(); }
    const int wsa = wsa_up();
    make_fp();
    g_failed = 1;
    if (wsa && (!make_key() || !new_session())) {
        g_failed = 2; fprintf(stderr, "net: encryption is not available (Linux: is libgcrypt installed?)\n");
        if (!quiet) psp_error("Multiplayer", "Encryption is not available. On Linux, install libgcrypt.", 8);
        return 0; }
    if (!wsa) { fprintf(stderr, "net: Winsock did not start\n"); if (!quiet) psp_error("Multiplayer", "Could not start the network.", 8); return 0; }
    g_base = (int)GetPrivateProfileIntA("lan", "port", 27660, psp_ini_path());
    if (g_base < 1024 || g_base > 65535 - PORTS) g_base = 27660;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);   /* the movie player (movie.c) inherits handles: not the port */
    BOOL on = TRUE, off = FALSE; u_long nb = 1; int rb = 1 << 20; DWORD br = 0;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof on);   /* nobody else may bind over it */
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof on);
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rb, sizeof rb);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&rb, sizeof rb);   /* room for the game while sweep()'s datagrams wait for addresses that do not answer */
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &br, NULL, NULL);   /* an ICMP "port unreachable" is not an error here */
    ioctlsocket(s, FIONBIO, &nb);
    g_myport = 0;
    for (int i = 0; i < PORTS && !g_myport; i++) {
        struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_ANY); a.sin_port = htons((u_short)(g_base + i));
        if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) g_myport = g_base + i;
    }
    if (!g_myport) {
        char m[96]; closesocket(s);
        snprintf(m, sizeof m, "UDP ports %d-%d are all in use.", g_base, g_base + PORTS - 1);
        fprintf(stderr, "net: %s\n", m); if (!quiet) psp_error("Multiplayer", m, 8); return 0; }
    g_sock = s; g_failed = 0; g_bad = g_rx = g_unsent = 0; g_other[0] = g_other[1] = 0;
    interfaces(&g_net); g_sweep_i = 0; g_sweep_at = 0;
    fprintf(stderr, "net: listening on UDP %d, %d network(s), id %02x%02x%02x%02x\n",
            g_myport, g_net.nbcast, g_fp[0], g_fp[1], g_fp[2], g_fp[3]);
    hello(NULL);
    lan_sys_link(g_myport, g_base, !quiet && g_pass[0]);   /* the router forwards the port for a game only, not for the PC menu */
    return 1;
}

/* Another password (ver 0) or version (ver 1) nearby. The game's own lists just stay empty,
 * so say why, renewed while it lasts. A HELLO that failed (from = its sender) is answered
 * with "PRAN" | fingerprint, so the other side is told too. That carries nothing secret, is
 * smaller than what prompts it and goes out at most every 2 s. */
static void mismatch(int ver, const struct sockaddr_in *from) {
    static ULONGLONG told, sent;
    const ULONGLONG now = GetTickCount64();
    g_other[ver] = now;
    if (g_state && now - told > 2000) { told = now;   /* (the PC menu's link: its own status says so) */
        psp_error("Multiplayer", ver ? "A player nearby has another version or other mods." : "A player nearby uses another password.", 5); }
    if (from && now - sent > 2000) { uint8_t r[8]; sent = now; memcpy(r, "PRAN", 4); memcpy(r + 4, g_fp, 4); send_to(r, sizeof r, from); }
}

static peer_t *find_peer(const uint8_t *sid) {
    for (int i = 0; i < PEERS; i++) if (g_peer[i].used && !memcmp(g_peer[i].sid, sid, 4)) return &g_peer[i];
    return NULL;
}
static int replayed(const peer_t *p, uint64_t c) { return c + 64 <= p->hi || (c <= p->hi && (p->win >> (p->hi - c) & 1)); }
static void heard(peer_t *p, uint64_t c, const struct sockaddr_in *from) {
    if (c > p->hi) { const uint64_t d = c - p->hi; p->win = d >= 64 ? 1 : (p->win << d) | 1; p->hi = c; }
    else p->win |= 1ull << (p->hi - c);
    p->at = *from; p->seen = GetTickCount64();
}
/* A session we have not met. Its MAC may not be one another session uses right now, unless
 * it comes from that one's address (the same copy, back online with a new session). The
 * slot: a free one, else the one heard from longest ago that is no longer in the game. */
static peer_t *new_peer(const uint8_t *sid, const uint8_t *mac, const uint8_t *pub, const struct sockaddr_in *from) {
    const ULONGLONG now = GetTickCount64(); peer_t *slot = NULL;
    for (int i = 0; i < PEERS && !slot; i++) {
        peer_t *q = &g_peer[i];
        if (!q->used || memcmp(q->mac, mac, 6)) continue;
        if (live(q, now) && (q->at.sin_addr.s_addr != from->sin_addr.s_addr || q->at.sin_port != from->sin_port)) return NULL;
        slot = q;
    }
    for (int i = 0; i < PEERS && !slot; i++) if (!g_peer[i].used) slot = &g_peer[i];
    if (!slot)
        for (int i = 0; i < PEERS; i++) if (!live(&g_peer[i], now) && (!slot || g_peer[i].seen < slot->seen)) slot = &g_peer[i];
    if (!slot) return NULL;   /* all in the game */
    BCRYPT_KEY_HANDLE k = pair_key(pub, sid);
    if (!k) { fprintf(stderr, "net: key agreement with a peer failed\n"); return NULL; }
    if (slot->key) BCryptDestroyKey(slot->key);
    memset(slot, 0, sizeof *slot);
    slot->used = 1; slot->key = k; memcpy(slot->sid, sid, 4); memcpy(slot->mac, mac, 6); memcpy(slot->pub, pub, PUB);
    return slot;
}

static int net_send(const uint8_t *dmac, uint16_t sport, uint16_t dport, const uint8_t *data, int len) {
    if (g_sock == INVALID_SOCKET) return 0;
    const ULONGLONG now = GetTickCount64(); const int bc = mac_bcast(dmac); int sent = 0;
    if (!bc && memcmp(g_to, dmac, 6)) { memcpy(g_to, dmac, 6); g_rules.at = 0; }   /* another host: not the last one's rules */
    for (int i = 0; i < PEERS; i++)
        if (live(&g_peer[i], now) && (bc || !memcmp(g_peer[i].mac, dmac, 6))) { pair_send(&g_peer[i], dmac, sport, dport, data, len); sent = 1; if (!bc) break; }
    if (!sent && now - g_hello_at > 250) hello(NULL);   /* nobody to send it to yet: be found sooner */
    return 1;
}

/* HELLO to each address of the local networks in turn. A firewall that drops broadcasts and
 * strangers still lets in answers from an address this PC has sent to, so once both sides
 * have done this they reach each other with nothing set up. Slowly (unanswered addresses fill
 * the send buffer for seconds), and again before firewalls forget (30 s on Linux). */
static void sweep(void) {
    const ULONGLONG now = GetTickCount64(); int total = 0, any = 0;
    for (int i = 0; i < g_net.nsweep; i++) total += g_net.sweep[i].n;
    if (g_sweep_i >= total) {
        for (int i = 0; i < PEERS; i++) any |= live(&g_peer[i], now);
        if (now - g_sweep_at < (any ? 20000u : 10000u)) return;
        g_sweep_i = 0;
    }
    if (now - g_sweep_step < 100 || !total) return;
    if (!g_sweep_i) g_sweep_at = now;
    int k = (int)((now - g_sweep_step) / 25); if (k > 16) k = 16;   /* 40 a second (the closed menu's link is polled once a second) */
    g_sweep_step = now;
    uint8_t w[HDR + HELLO + TAG]; const int n = hello_make(w);
    for (; n && k > 0 && g_sweep_i < total; k--, g_sweep_i++) {
        int j = g_sweep_i, s = 0; while (j >= g_net.sweep[s].n) j -= g_net.sweep[s++].n;
        struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_port = htons((u_short)g_base); a.sin_addr.s_addr = htonl(g_net.sweep[s].net + (uint32_t)j);
        int own = !j || j == g_net.sweep[s].n - 1;   /* the network's own address and its broadcast */
        for (int o = 0; o < g_net.nown; o++) own |= g_net.own[o] == a.sin_addr.s_addr;
        if (!own) send_to(w, n, &a);
    }
}

/* Once a second: HELLO everywhere, and to each peer at the address it was heard from (behind
 * a router that is the only way back to it, and it keeps that way open); the host's rules to
 * every client. */
static void tick(void) {
    const ULONGLONG now = GetTickCount64();
    if (now - g_hello_at < 1000) return;
    hello(NULL);
    for (int i = 0; i < PEERS; i++) if (g_peer[i].used && now - g_peer[i].seen < 6 * LIVE) hello(&g_peer[i].at);
    if (psp_netplay && psp_lan_is_host())
        for (int i = 0; i < PEERS; i++) if (live(&g_peer[i], now)) send_rules(&g_peer[i]);
}

/* Take what has arrived. HELLOs make peers; DATA from them goes to the PDP socket it is for. */
static void net_poll(void) {
    static uint8_t w[WIRE_MAX + 1], pt[INNER + PDP_DATA];
    static ULONGLONG unknown_at;
    if (g_sock == INVALID_SOCKET) return;
    tick(); sweep();
    for (int budget = 0; budget < 256; budget++) {
        struct sockaddr_in from; int fl = sizeof from;
        const int n = recvfrom(g_sock, (char *)w, sizeof w, 0, (struct sockaddr *)&from, &fl);
        if (n == SOCKET_ERROR) { if (WSAGetLastError() == WSAEWOULDBLOCK) return; continue; }
        g_rx++;
        /* Outside the local networks and [lan] peers (the internet: a host with a forwarded
         * port), only a game with a password, and only what proves it: nothing unauthenticated
         * from there gets an answer or a notice. */
        const int local = allowed(&from), close_by = near_ip(from.sin_addr.s_addr);   /* close_by: notices and answers for what does not authenticate */
        if (!local && !g_pass[0]) continue;
        if (n == 8 && !memcmp(w, "PRAN", 4)) { if (close_by) mismatch(memcmp(w + 4, g_fp, 4) != 0, NULL); continue; }
        if (n < HDR + TAG || n > WIRE_MAX || !memcmp(w + 8, g_sid, 4)) continue;
        const int hel = !memcmp(w, "PRA2", 4);
        if (!hel && memcmp(w, "PRP2", 4)) continue;
        if (memcmp(w + 4, g_fp, 4)) { if (hel && close_by) mismatch(1, &from); continue; }
        uint64_t c = 0; for (int i = 0; i < 8; i++) c = c << 8 | w[12 + i];
        peer_t *p = find_peer(w + 8);
        if (p && replayed(p, c)) continue;
        if (hel) {
            if (n != HDR + HELLO + TAG) continue;
            if (unseal(g_key, w, n, pt) < 0) {
                if (g_bad++ < 1 || (g_bad & (g_bad - 1)) == 0)   /* 1, 2, 4, 8, ...: say so without flooding the log */
                    fprintf(stderr, "net: %u HELLO(s) failed to authenticate (another password?)\n", g_bad);
                if (close_by) mismatch(0, &from);
                continue; }
            if (memcmp(pt, g_group, 8) || !memcmp(pt + 8, g_mac, 6)) continue;
            if (p) { if (!memcmp(p->mac, pt + 8, 6) && !memcmp(p->pub, pt + 14, PUB)) heard(p, c, &from); continue; }   /* a session keeps its MAC and key */
            if (!(p = new_peer(w + 8, pt + 8, pt + 14, &from))) continue;
            heard(p, c, &from);
            fprintf(stderr, "net: peer %02x:%02x:%02x:%02x:%02x:%02x at %u.%u.%u.%u:%u\n", p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4], p->mac[5],
                    from.sin_addr.S_un.S_un_b.s_b1, from.sin_addr.S_un.S_un_b.s_b2, from.sin_addr.S_un.S_un_b.s_b3, from.sin_addr.S_un.S_un_b.s_b4, ntohs(from.sin_port));
            hello(&from);   /* so it knows us now too, not at its next round */
            if (psp_netplay && psp_lan_is_host()) send_rules(p);
            continue;
        }
        if (!p) {   /* DATA from a session we do not know (we went offline and back): say who we are now */
            const ULONGLONG now = GetTickCount64();
            if (close_by && now - unknown_at > 1000) { unknown_at = now; hello(&from); }
            continue; }
        const int m = unseal(p->key, w, n, pt);
        if (m < INNER || memcmp(pt, p->mac, 6) || (!mac_bcast(pt + 6) && memcmp(pt + 6, g_mac, 6))) continue;
        heard(p, c, &from);
        const uint16_t sp = (uint16_t)(pt[12] << 8 | pt[13]), dp = (uint16_t)(pt[14] << 8 | pt[15]);
        if (!sp && !dp) control(p->mac, pt + INNER, m - INNER);
        else if (g_state) deliver(pt, sp, dp, pt + INNER, m - INNER);   /* the game's, once it has connected (not to sockets left from before) */
    }
}
#else
static int net_open(int quiet) { (void)quiet; return 0; }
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
    GetPrivateProfileStringA("lan", "peers", "", g_peers, sizeof g_peers, psp_ini_path());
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
    if (g_sock != INVALID_SOCKET) { make_key(); new_session(); g_other[0] = g_other[1] = 0; hello(NULL); lan_sys_link(g_myport, g_base, g_state && g_pass[0]); }   /* live: switch now */
#endif
    unlock(); ini_put("password", g_pass);
}
const char *psp_lan_peers(void) { lan_load(); return g_peers; }
void psp_lan_set_peers(const char *s) {
    lan_load(); if (!s) s = "";
    if (!strcmp(s, g_peers)) return;
    lock(); snprintf(g_peers, sizeof g_peers, "%s", s); unlock(); ini_put("peers", g_peers);
#ifdef _WIN32
    resolve_start();
#endif
}
void psp_lan_set_compat(const char *build) { snprintf(g_compat, sizeof g_compat, "%s", build ? build : ""); }
void psp_lan_set_game(const char *product, const char *group) {
    snprintf(g_def_product, sizeof g_def_product, "%s", product ? product : "");
    memset(g_def_group, 0, sizeof g_def_group); if (group) memcpy(g_def_group, group, strnlen(group, 8));
}
/* The PC menu's link: opened as the game would (its id from psp_lan_set_game) and polled
 * here, since the game does not until it connects; then it is the game's. */
void psp_lan_menu(void) {
#ifdef _WIN32
    if (!g_def_product[0]) return;
    lan_load();
    static ULONGLONG tried;   /* a link that would not open is tried again every 5 s, not every frame */
    lock(); const int need = g_sock == INVALID_SOCKET && !g_state && GetTickCount64() - tried >= 5000; unlock();
    if (need) tried = GetTickCount64();
    if (need) resolve_start();
    lock();
    g_menu_at = GetTickCount64();
    if (need && g_sock == INVALID_SOCKET && !g_state) {
        if (!g_product[0]) memcpy(g_product, g_def_product, sizeof g_product);
        if (!g_group[0]) memcpy(g_group, g_def_group, sizeof g_group);
        if (net_open(1)) { g_menu_link = 1; fprintf(stderr, "net: opened for the PC menu\n"); }
    }
    static ULONGLONG fp_at;   /* the Mods tab may have changed them */
    if (g_menu_link && g_sock != INVALID_SOCKET && g_menu_at - fp_at > 500) { fp_at = g_menu_at; if (!refresh_fp()) { net_close(); g_failed = 2; } }
    if (g_menu_link && g_sock != INVALID_SOCKET) net_poll();
    unlock();
#endif
}
void psp_lan_idle(void) {
#ifdef _WIN32
    static ULONGLONG net_at, name_at; static nets_t nets;   /* one thread calls this */
    const ULONGLONG now = GetTickCount64(); int again = 0;
    const int look = now - net_at >= 5000; if (look) { net_at = now; interfaces(&nets); }   /* Wi-Fi or a VPN came or went */
    lock();
    if (look && g_sock != INVALID_SOCKET && memcmp(&nets, &g_net, sizeof nets)) {
        g_net = nets; g_sweep_i = 0; g_sweep_at = 0; g_hello_at = 0; fprintf(stderr, "net: now on %d network(s)\n", nets.nbcast); }
    if (g_lost && now - name_at >= 15000) { name_at = now; again = 1; }
    if (g_menu_link && !g_state) {   /* the menu is gone: still answer for a while, so the players need not all look at once */
        const ULONGLONG gone = GetTickCount64() - g_menu_at;
        if (gone > MENU_KEEP) net_close(); else if (gone > 1000) net_poll();
    }
    unlock();
    if (again) resolve_start();
#endif
}
void psp_lan_set_host_check(int (*is_host)(void)) { g_host_check = is_host; }
int psp_lan_ruled(void) {
#ifdef _WIN32
    return psp_netplay && g_rules.at && GetTickCount64() - g_rules.at < 5000 && !psp_lan_is_host();
#else
    return 0;
#endif
}
int psp_lan_rule(int which, int mine) {
    if (!psp_lan_ruled()) return mine;
    return which == PSP_LAN_AIM_ASSIST ? g_rules.aim : which == PSP_LAN_VEH_ASSIST ? g_rules.veh : mine;
}
#ifdef _WIN32
static int own_only(void) {   /* every [lan] peer is this PC itself (without a port: "ip:port" is another copy here) */
    for (int d = 0; d < g_ndirect; d++) {
        int own = 0;
        for (int i = 0; i < g_net.nown; i++) own |= g_direct[d].sin_addr.s_addr == g_net.own[i];
        if (!own || (g_direct[d].sin_port && ntohs(g_direct[d].sin_port) != g_myport)) return 0;
    }
    return g_ndirect > 0;
}
#endif
int psp_lan_status(int *players, int *port) {
    int n = 0, st = 0, pt = 0;
    lock();
#ifdef _WIN32
    if (g_sock != INVALID_SOCKET) {
        st = 1; pt = g_myport; const ULONGLONG now = GetTickCount64();
        for (int i = 0; i < PEERS; i++) if (live(&g_peer[i], now)) n++;
        if (!n && g_other[1] && now - g_other[1] < 10000) st = 3;
        else if (!n && g_other[0] && now - g_other[0] < 10000) st = 2;
        else if (!n && g_lost) st = 6;
        else if (!n && own_only()) st = 7;
        else if (!n && !g_net.nbcast && !g_ndirect) st = 4;
        else if (!n && g_ndirect && now - g_direct_at > 10000) st = 5;   /* other PCs listed, none answers */
    } else if (g_failed) st = -g_failed;
#endif
    unlock();
    if (players) *players = n;
    if (port) *port = pt;
    return st;
}

int psp_lan_base(void) {
#ifdef _WIN32
    if (g_base) return g_base;
#endif
    return 27660;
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
#ifdef _WIN32
    lan_load(); resolve_start();
#endif
    lock();
    guest_read(psp_arg(0), g_group, 8);
    for (int i = 0; i < 8; i++) if (!g_group[i]) { memset(g_group + i, 0, (size_t)(8 - i)); break; }
    const int ok = net_open(0);
    if (ok) { g_state = 1; g_menu_link = 0; }   /* a link the PC menu opened is the game's now */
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
