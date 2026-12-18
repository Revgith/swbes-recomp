/* psprecomp -- the PC's side of LAN play (hle/net.c): is the game let through Windows
 * Firewall, can the router forward its port (UPnP), and which address to give other players.
 * Each can take seconds (the router's answer above all), so it all runs on a thread of its
 * own, while the link is open; net.c and the PC menu only read what it found.
 *
 * The port is only forwarded for a game with a password: from outside the local networks
 * net.c accepts nothing else. A mapping says "psprecomp LAN" and names this PC, so one left
 * by a run that did not end well is ours to replace, and another PC's is left alone. */
#include "psprecomp/lan.h"
#include "psprecomp/window.h"
#include "lan_sys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define COBJMACROS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#include <netfw.h>
#include <natupnp.h>

static SRWLOCK g_sl = SRWLOCK_INIT;
static HANDLE g_wake, g_thr;
static volatile LONG g_quit, g_fixing;
static int g_port, g_base, g_map, g_recheck;   /* wanted (lan_sys_link); recheck: the firewall, now */
static int g_fw = -1, g_router, g_mapped, g_mapped_r;   /* found; g_mapped: the port forwarded now (ours), g_mapped_r: how it went */
static char g_pub[16], g_local[16], g_ts[16];  /* the router's public address, this PC's on its network, on Tailscale */
static const WCHAR DESC[] = L"psprecomp LAN";

static void slock(void) { AcquireSRWLockExclusive(&g_sl); }
static void sunlock(void) { ReleaseSRWLockExclusive(&g_sl); }

static int private4(const char *s) {   /* 10/8, 172.16/12, 192.168/16, 100.64/10: not reachable from the internet */
    unsigned a, b; if (sscanf(s, "%u.%u", &a, &b) != 2) return 1;
    return a == 10 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168) || (a == 100 && b >= 64 && b < 128);
}

/* This PC's address on the way to the internet: a UDP socket "connected" to a public
 * address sends nothing, but gets the source address the route would use. */
static void local_ip(char *out) {
    out[0] = 0;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (s == INVALID_SOCKET) return;
    struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_port = htons(9); inet_pton(AF_INET, "1.1.1.1", &a.sin_addr);
    int n = sizeof a;
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&a, &n) == 0) inet_ntop(AF_INET, &a.sin_addr, out, 16);
    closesocket(s);
}
/* lan: this PC's address on its own network (the router's side): a wired or Wi-Fi adapter
 * with a gateway, a network card before a virtual one, then the lowest metric. Not the
 * default route's, which a VPN may own.
 * ts: its address on Tailscale. */
static void adapter_ips(char *lan, char *ts) {
    lan[0] = ts[0] = 0; ULONGLONG best = ~0ull;
    const ULONG fl = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG sz = 16384; IP_ADAPTER_ADDRESSES *aa = (IP_ADAPTER_ADDRESSES *)malloc(sz);
    if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &sz) == ERROR_BUFFER_OVERFLOW) { free(aa); aa = (IP_ADAPTER_ADDRESSES *)malloc(sz); }
    if (aa && GetAdaptersAddresses(AF_INET, fl, NULL, aa, &sz) == NO_ERROR)
        for (IP_ADAPTER_ADDRESSES *a = aa; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || !a->FirstUnicastAddress) continue;
            const struct in_addr *ip = &((struct sockaddr_in *)a->FirstUnicastAddress->Address.lpSockaddr)->sin_addr;
            if ((a->Description && wcsstr(a->Description, L"Tailscale")) || (a->FriendlyName && wcsstr(a->FriendlyName, L"Tailscale"))) {
                if (!ts[0]) inet_ntop(AF_INET, ip, ts, 16);
                continue;
            }
            const IP_ADAPTER_GATEWAY_ADDRESS *g = a->FirstGatewayAddress;
            const int gw = g && g->Address.lpSockaddr->sa_family == AF_INET && ((struct sockaddr_in *)g->Address.lpSockaddr)->sin_addr.s_addr != 0;
            if (!gw || (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211)) continue;
            MIB_IF_ROW2 r; memset(&r, 0, sizeof r); r.InterfaceLuid = a->Luid;
            const int hw = GetIfEntry2(&r) == NO_ERROR && r.InterfaceAndOperStatusFlags.HardwareInterface;   /* not a VPN's (TAP) or Hyper-V's */
            const ULONGLONG score = (ULONGLONG)!hw << 32 | a->Ipv4Metric;   /* a network card first, then the lowest metric */
            if (score < best) { best = score; inet_ntop(AF_INET, ip, lan, 16); }
        }
    free(aa);
    if (!lan[0]) local_ip(lan);
}

/* 1 let in, 0 blocked, -1 not known: inbound UDP on `port` for this program, under the
 * network profile in use now (a home network marked Public often has the game blocked). */
static int fw_check(int port) {
    INetFwMgr *m = NULL; int r = -1;
    if (FAILED(CoCreateInstance(&CLSID_NetFwMgr, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwMgr, (void **)&m)) || !m) return -1;
    WCHAR exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
    BSTR b = SysAllocString(exe); VARIANT ok, rs; VariantInit(&ok); VariantInit(&rs);
    if (b && SUCCEEDED(INetFwMgr_IsPortAllowed(m, b, NET_FW_IP_VERSION_V4, port, NULL, NET_FW_IP_PROTOCOL_UDP, &ok, &rs)))
        r = ok.vt == VT_BOOL && ok.boolVal != VARIANT_FALSE;
    SysFreeString(b); VariantClear(&ok); VariantClear(&rs); INetFwMgr_Release(m);
    return r;
}

static IStaticPortMappingCollection *upnp(void) {   /* NULL: no router answered (UPnP off, or none) */
    IUPnPNAT *nat = NULL; IStaticPortMappingCollection *c = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_UPnPNAT, NULL, CLSCTX_INPROC_SERVER, &IID_IUPnPNAT, (void **)&nat)) && nat) {
        if (FAILED(IUPnPNAT_get_StaticPortMappingCollection(nat, &c))) c = NULL;
        IUPnPNAT_Release(nat);
    }
    return c;
}
/* PSP_LAN_ROUTER_*: forward UDP `port` to `local`; pub gets the router's public address. */
static int upnp_map(int port, const char *local, char *pub) {
    IStaticPortMappingCollection *c = upnp(); if (!c) return PSP_LAN_ROUTER_NO_ANSWER;
    WCHAR wl[16]; MultiByteToWideChar(CP_ACP, 0, local, -1, wl, 16);
    BSTR udp = SysAllocString(L"UDP"), desc = SysAllocString(DESC), cl = SysAllocString(wl);
    int r = PSP_LAN_ROUTER_NO_ANSWER; IStaticPortMapping *m = NULL;
    if (SUCCEEDED(IStaticPortMappingCollection_get_Item(c, port, udp, &m)) && m) {   /* there already */
        BSTR d = NULL, ic = NULL; IStaticPortMapping_get_Description(m, &d); IStaticPortMapping_get_InternalClient(m, &ic);
        const int ours = d && !wcscmp(d, DESC) && ic && !wcscmp(ic, wl);
        SysFreeString(d); SysFreeString(ic); IStaticPortMapping_Release(m); m = NULL;
        if (!ours) r = PSP_LAN_ROUTER_TAKEN;
        else IStaticPortMappingCollection_Remove(c, port, udp);
    }
    if (r != PSP_LAN_ROUTER_TAKEN && SUCCEEDED(IStaticPortMappingCollection_Add(c, port, udp, port, cl, VARIANT_TRUE, desc, &m)) && m) {
        BSTR e = NULL; pub[0] = 0;
        if (SUCCEEDED(IStaticPortMapping_get_ExternalIPAddress(m, &e)) && e) { WideCharToMultiByte(CP_ACP, 0, e, -1, pub, 16, NULL, NULL); SysFreeString(e); }
        IStaticPortMapping_Release(m);
        r = pub[0] && private4(pub) ? PSP_LAN_ROUTER_NO_PUBLIC : PSP_LAN_ROUTER_OPEN;   /* the router is behind another one (carrier-grade NAT) */
    }
    SysFreeString(udp); SysFreeString(desc); SysFreeString(cl); IStaticPortMappingCollection_Release(c);
    return r;
}
static void upnp_unmap(int port) {
    IStaticPortMappingCollection *c = upnp(); if (!c) return;
    BSTR udp = SysAllocString(L"UDP");
    IStaticPortMappingCollection_Remove(c, port, udp);
    SysFreeString(udp); IStaticPortMappingCollection_Release(c);
}

static DWORD WINAPI worker(void *u) {
    (void)u;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    ULONGLONG fw_at = 0, tried = 0, open_at = 0; int told = 0;
    while (!g_quit) {
        slock(); const int port = g_port, map = g_map, mapped = g_mapped, re = g_recheck; g_recheck = 0; sunlock();
        const ULONGLONG now = GetTickCount64();
        if (mapped && (mapped != port || !map)) {   /* closed, another port, or no password now */
            upnp_unmap(mapped); fprintf(stderr, "net: router port %d closed\n", mapped);
            slock(); g_mapped = 0; g_pub[0] = 0; g_router = PSP_LAN_ROUTER_OFF; sunlock(); tried = 0;
        }
        if (port) {
            if (re || now - fw_at >= 5000) {
                fw_at = now; const int f = fw_check(port); char l[16], t[16]; adapter_ips(l, t);
                slock(); g_fw = f; memcpy(g_local, l, 16); memcpy(g_ts, t, 16); sunlock();
            }
            if (map && !g_mapped && (!tried || now - tried >= 60000)) {   /* no answer: ask again each minute */
                char l[16], pub[16] = ""; slock(); memcpy(l, g_local, 16); g_router = PSP_LAN_ROUTER_ASKING; sunlock();
                const int r = l[0] ? upnp_map(port, l, pub) : PSP_LAN_ROUTER_NO_ANSWER; tried = GetTickCount64();
                fprintf(stderr, "net: router port %d: %s\n", port, r == PSP_LAN_ROUTER_OPEN ? "open" : r == PSP_LAN_ROUTER_NO_PUBLIC ? "open, but the router has no public address"
                                                                 : r == PSP_LAN_ROUTER_TAKEN ? "in use by another PC" : "no answer");
                slock();
                if (r == PSP_LAN_ROUTER_OPEN || r == PSP_LAN_ROUTER_NO_PUBLIC) { g_mapped = port; g_mapped_r = r; memcpy(g_pub, pub, 16); }   /* (changed meanwhile: closed next round) */
                if (g_port == port && g_map) g_router = r;
                sunlock();
            }
            /* in the game's own menus or a match, where the PC menu's status is not in sight */
            int players = 0; if (!open_at) open_at = now;
            if (psp_netplay && !told && now - open_at > 8000 && psp_lan_firewall() == 0 && psp_lan_status(&players, NULL) > 0 && !players) {
                told = 1; psp_error("Multiplayer", "Blocked by Windows Firewall. Press F1 > Multiplayer > Allow.", 12); }
            psp_lan_idle();
        } else { fw_at = tried = open_at = 0; told = 0; slock(); g_fw = -1; sunlock(); }
        WaitForSingleObject(g_wake, port ? 1000 : INFINITE);
    }
    if (g_mapped) upnp_unmap(g_mapped);
    CoUninitialize();
    return 0;
}
/* The port is given back to the router on the way out. (A router keeps a mapping until it is
 * removed, so this must run: the host program calls it before leaving, atexit is a backup.) */
void psp_lan_shutdown(void) {
    if (!g_thr || InterlockedExchange(&g_quit, 1)) return;
    SetEvent(g_wake);
    WaitForSingleObject(g_thr, 3000);
}
static void at_exit(void) { psp_lan_shutdown(); }

void lan_sys_link(int port, int base, int map) {
    slock();
    if (!g_thr) {
        g_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_thr = g_wake ? CreateThread(NULL, 0, worker, NULL, 0, NULL) : NULL;
        if (g_thr) atexit(at_exit);
    }
    if (!port || map != g_map)   /* reopened before the worker gave the port back: it is still forwarded */
        g_router = !(map && port) ? PSP_LAN_ROUTER_OFF : g_mapped == port ? g_mapped_r : PSP_LAN_ROUTER_ASKING;
    g_port = port; g_base = base; g_map = map && port;
    sunlock();
    if (g_wake) SetEvent(g_wake);
}

int psp_lan_firewall(void) { slock(); const int f = g_port ? g_fw : -1; sunlock(); return f; }
/* This program's inbound firewall rules are replaced by one that lets its UDP ports in, on
 * private networks and the kind in use now (a home network Windows marked Public): Windows
 * asks for administrator rights first. (Rules Windows made when it asked the first time may
 * block, and a block wins over an allow.) Its other rules, outbound ones, stay. */
static DWORD WINAPI fw_fix(void *u) {
    (void)u;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    long cur = 0; INetFwPolicy2 *pol = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_NetFwPolicy2, NULL, CLSCTX_INPROC_SERVER, &IID_INetFwPolicy2, (void **)&pol)) && pol) {
        INetFwPolicy2_get_CurrentProfileTypes(pol, &cur); INetFwPolicy2_Release(pol); }
    cur |= NET_FW_PROFILE2_PRIVATE;
    WCHAR prof[32] = L"private";
    if (cur & NET_FW_PROFILE2_DOMAIN) wcscat(prof, L",domain");
    if (cur & NET_FW_PROFILE2_PUBLIC) wcscat(prof, L",public");
    WCHAR exe[MAX_PATH]; GetModuleFileNameW(NULL, exe, MAX_PATH);
    const WCHAR *nm = wcsrchr(exe, L'\\'); nm = nm ? nm + 1 : exe;
    slock(); const int base = g_base ? g_base : 27660; sunlock();
    static WCHAR p[4096];
    _snwprintf(p, 4096, L"/s /c \"netsh advfirewall firewall delete rule name=all dir=in program=\"%ls\" & "
                        L"netsh advfirewall firewall add rule name=\"%ls (LAN)\" dir=in action=allow program=\"%ls\" protocol=UDP localport=%d-%d profile=%ls\"",
               exe, nm, exe, base, base + 7, prof);
    p[4095] = 0;
    SHELLEXECUTEINFOW e = { sizeof e };
    e.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC; e.lpVerb = L"runas"; e.lpFile = L"cmd.exe"; e.lpParameters = p; e.nShow = SW_HIDE;
    if (ShellExecuteExW(&e) && e.hProcess) { WaitForSingleObject(e.hProcess, 30000); CloseHandle(e.hProcess); }
    CoUninitialize();
    slock(); g_recheck = 1; sunlock(); if (g_wake) SetEvent(g_wake);
    InterlockedExchange(&g_fixing, 0);
    return 0;
}
void psp_lan_firewall_fix(void) {
    if (InterlockedExchange(&g_fixing, 1)) return;   /* one prompt at a time */
    HANDLE t = CreateThread(NULL, 0, fw_fix, NULL, 0, NULL);   /* (the prompt waits for the player: not on the menu's thread) */
    if (t) CloseHandle(t); else InterlockedExchange(&g_fixing, 0);
}
int psp_lan_router(void) { slock(); const int r = g_port ? g_router : PSP_LAN_ROUTER_OFF; sunlock(); return r; }
/* The address for other players' Other PCs: the router's public one while it forwards the
 * port, else this PC's on Tailscale, else on its network. Always with the port: one without
 * is tried on the other copy's own 8 ports, which [lan] port may have moved. */
int psp_lan_address(char *out, size_t n) {
    slock();
    const int pub = g_mapped && g_router == PSP_LAN_ROUTER_OPEN && g_pub[0];
    const char *a = pub ? g_pub : g_ts[0] ? g_ts : g_local;
    if (!g_port || !a[0]) { if (n) out[0] = 0; }
    else snprintf(out, n, "%s:%d", a, g_port);
    sunlock();
    return pub;
}
#else
void lan_sys_link(int port, int base, int map) { (void)port; (void)base; (void)map; }
void psp_lan_shutdown(void) {}
int psp_lan_firewall(void) { return -1; }
void psp_lan_firewall_fix(void) {}
int psp_lan_router(void) { return PSP_LAN_ROUTER_OFF; }
int psp_lan_address(char *out, size_t n) { if (n) out[0] = 0; return 0; }
#endif
