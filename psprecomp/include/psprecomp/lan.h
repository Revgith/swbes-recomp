/* psprecomp -- ad hoc over the LAN (hle/net.c): the player's settings and the link's state, for the PC menu. */
#ifndef PSPRECOMP_LAN_H
#define PSPRECOMP_LAN_H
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
 * (last 10 s), 4 online with no network but this PC, -1 could not open (no free port).
 * *players: others in the game (heard from in the last 10 s). */
int psp_lan_status(int *players, int *port);

/* The host program's build: copies of different builds do not play together. */
void psp_lan_set_compat(const char *build);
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
