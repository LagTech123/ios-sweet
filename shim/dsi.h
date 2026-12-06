#pragma once
int dsi_bringup(void);

/* shim.c: keeps the XNU watchdog from resetting mid-run. */
void shim_cancel_watchdog(void);
