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
/* 0 off, 1 online, 2 online but only copies with another password heard (last 10 s),
 * -1 could not open (no free port). *players: others heard from in the last 10 s. */
int psp_lan_status(int *players, int *port);

#ifdef __cplusplus
}
#endif
#endif
