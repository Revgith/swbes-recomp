/* psprecomp -- between hle/net.c and hle/lan_sys.c (Windows Firewall, the router's port, the
 * address to give other players). Not for the host program: lan.h is. */
#ifndef PSPRECOMP_LAN_SYS_H
#define PSPRECOMP_LAN_SYS_H

/* The link is open on `port` (0: closed), the first of [lan] port's 8 being `base`; map:
 * ask the router to forward it (only with a password: see net.c). */
void lan_sys_link(int port, int base, int map);
/* net.c, every second from lan_sys's thread while the link is open: a link the PC menu
 * opened closes once the menu stops asking for it. */
void psp_lan_idle(void);

#endif
