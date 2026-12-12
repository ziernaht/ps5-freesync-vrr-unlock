/* LFC daemon (lfcd.c), run inside vrr-on.elf after VRR is on */
#pragma once
int lfc_toggle_running(void); /* the resident payload runs: ask it to turn LFC off/on, returns 1; else 0 */
int lfc_start(void);          /* log, pid file, register check; 0 = ready to run, 1 = left to Sony's LFC (lfc-native), -1 = failed */
void lfc_run(int (*every_second)(void)); /* resident: LFC for every game; every_second (may be NULL) is called about
                                            once a second until it returns 0; returns only if another instance takes over */
