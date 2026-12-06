#pragma once
#include <stdint.h>

/* Boot the SWEETXNU payload found in the ABL ramdisk; returns only on error. */
const char *loader_boot(uintptr_t dtb);

/* Boot the SWEETXNU payload read from the userdata partition; returns only on
 * error.  `bytes` is the payload length as packed by mkpayload.py. */
const char *loader_boot_flash(uint32_t bytes);
