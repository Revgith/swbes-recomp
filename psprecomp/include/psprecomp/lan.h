/* psprecomp -- ad hoc over the LAN (hle/net.c): the player's settings and the link's state, for the PC menu. */
#ifndef PSPRECOMP_LAN_H
#define PSPRECOMP_LAN_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

const char *psp_lan_name(void);            /* [lan] name: printable ASCII, 1-16 characters */
void psp_lan_set_name(const char *s);      /* sanitized and saved */
const char *psp_lan_password(void);        /* [lan] password, "" for an open game */
void psp_lan_set_password(const char *s);  /* saved; a live link switches to it at once */
const char *psp_lan_peers(void);           /* [lan] peers: other PCs by address or name, for networks without broadcasts (VPNs) */
void psp_lan_set_peers(const char *s);     /* saved and resolved; a live link uses them at once */
/* 0 off, 1 online, 2 / 3 online but only copies with another password / version heard
 * (last 10 s), 4 online with no network but this PC, 5 online, [lan] peers listed but none
 * answers (a host over the internet answers nothing that fails its password or version),
 * 6 a [lan] peer's name was not found, 7 the [lan] peers are this PC itself,
 * -1 could not open (no free port), -2 no encryption (Wine without libgcrypt).
 * *players: others in the game (heard from in the last 10 s). */
int psp_lan_status(int *players, int *port);
int psp_lan_base(void);   /* the first of the 8 UDP ports used */
/* Each frame the PC menu shows the link's state: opens it (the game's ad hoc id from
 * psp_lan_set_game) until 10 minutes after the menu stops asking, so the state shows before the
 * game's own menus are reached and other PCs' menus find this one. */
void psp_lan_menu(void);
/* While the link is open (lan_sys.c): */
int psp_lan_firewall(void);       /* 1 Windows Firewall lets other PCs in, 0 blocked, -1 not known */
void psp_lan_firewall_fix(void);  /* let them in (Windows asks for administrator rights) */
enum { PSP_LAN_ROUTER_OFF, PSP_LAN_ROUTER_ASKING, PSP_LAN_ROUTER_OPEN,   /* forwarding the port (with a password only) */
       PSP_LAN_ROUTER_NO_ANSWER = -1, PSP_LAN_ROUTER_TAKEN = -2, PSP_LAN_ROUTER_NO_PUBLIC = -3 };
int psp_lan_router(void);
int psp_lan_address(char *out, size_t n);   /* for other players' Other PCs; 1: a public one */
void psp_lan_shutdown(void);  /* gives the router its port back: call before leaving (_Exit skips atexit) */

/* The host program's build: copies of different builds do not play together. */
void psp_lan_set_compat(const char *build);
/* The game's ad hoc product id and group (as it gives them to sceNetAdhocctl), so the PC
 * menu can open the link before the game does. */
void psp_lan_set_game(const char *product, const char *group);
/* The game's own test for "this copy is the server". The host may cheat, the others not,
 * and the host's rules (below) apply to everyone in its game. */
void psp_lan_set_host_check(int (*is_host)(void));
int psp_lan_is_host(void);
enum { PSP_LAN_AIM_ASSIST, PSP_LAN_VEH_ASSIST };
int psp_lan_ruled(void);                   /* in a network game whose host sets the rules */
int psp_lan_rule(int which, int mine);     /* the host's value while ruled, else mine */

#ifdef __cplusplus
}
#endif
#endif
