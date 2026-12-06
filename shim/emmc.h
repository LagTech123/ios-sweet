#pragma once
#include <stdint.h>

/* Bring up the SDHCI host, initialise the eMMC, raise the card clock and
 * parse the GPT.  Logs the whole sequence to the console and pstore. */
void emmc_probe(void);

/* Non-zero once the GPT parsed and the userdata partition was found. */
int emmc_ready(void);

/* Read the XNU payload from the start of the userdata partition into a fixed
 * buffer above the framebuffer and below XNU's phys_base.  Returns the buffer
 * address, or 0 on failure. */
uintptr_t emmc_load_payload(uint32_t bytes);
