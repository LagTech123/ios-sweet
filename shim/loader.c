/*
 * Milestone 4: act as iBoot for xnu.
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: find the payload in the ramdisk, copy the
 * segments to phys_base + (vmaddr - virt_base), place the ADT and
 * boot_args behind the kernel, and jump to the entry point with the MMU
 * and caches off, x0 = boot_args (physical).
 */
#include <stdint.h>
#include "console.h"
#include "emmc.h"
#include "fdt.h"
#include "loader.h"
#include "plog.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

/* MMU off: everything is Device memory, so copy in aligned 8-byte words. */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++)
		d[i] = 0;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

/* Load a SWEETXNU payload that is already in memory at `payload_pa`.
 * Returns only on error; on success it jumps to XNU and never comes back. */
static const char *loader_load(const struct payload *p, uintptr_t payload_pa,
			       uintptr_t payload_end)
{
	if (!magic_ok(p->magic)) {
		plog_str("LOADER no SWEETXNU\n");
		plog_commit();
		return "no SWEETXNU payload";
	}
	if (p->version != 1 || (p->adt_off & 7) || (payload_pa & 7)) {
		plog_hex("LOADER bad header version", p->version);
		plog_commit();
		return "bad payload header";
	}
	plog_str("LOADER payload ok\n");

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	con_hex2("PHYS", "base=", p->phys_base, "size=", p->mem_size);
	con_hex("VIRT", p->virt_base);
	con_hex("ENTRY", p->entry_va);

	/* The payload must not overlap where the kernel goes. */
	if (payload_end > p->phys_base && payload_pa < p->phys_base + p->mem_size) {
		plog_str("LOADER payload overlap\n");
		plog_commit();
		return "payload overlaps kernel memory";
	}

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		plog_hex("seg.dst", dst);
		plog_hex("seg.size", s->file_size);
		copy64(dst, payload_pa + s->file_off, s->file_size);
		if (s->vmsize > s->file_size)
			zero64(dst + ((s->file_size + 7) & ~7UL), s->vmsize - ((s->file_size + 7) & ~7UL));
	}
	plog_commit();
	con_hex2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va_base);

	/* ADT, then boot_args, behind the kernel; everything below topOfKernelData is ours. */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, payload_pa + p->adt_off, p->adt_size);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = FB_BASE;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = FB_STRIDE;
	ba->Video.v_width = FB_W;
	ba->Video.v_height = FB_H;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;
	con_hex2("BOOTARG", "pa=", ba_pa, "top=", top);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	plog_hex("XNU entry", entry_pa);
	plog_str("LOADER jumping\n");
	plog_commit();
	con_hex("JUMP", entry_pa);
	con_str("XNU", "jumping (fbcon clears screen)");

	/* Everything was written with the MMU and caches off; drop any stale I-cache lines too. */
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
}

/* Boot the SWEETXNU payload the ABL placed in the ramdisk. */
const char *loader_boot(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;

	plog_str("LOADER entry\n");
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end)) {
		plog_str("LOADER no initrd\n");
		plog_commit();
		return "no initrd in /chosen";
	}
	con_hex2("INITRD", "lo=", rd_start, "hi=", rd_end);
	plog_hex("initrd.lo", rd_start);
	plog_hex("initrd.hi", rd_end);
	plog_hex("rd.first", *(volatile uint64_t *)rd_start);
	plog_hex("rd.next", *(volatile uint64_t *)(rd_start + 8));
	plog_commit();

	return loader_load((const struct payload *)rd_start, rd_start, rd_end);
}

/* Boot the SWEETXNU payload read from the userdata partition. */
const char *loader_boot_flash(uint32_t bytes)
{
	uintptr_t pa;

	plog_str("LOADER flash entry\n");
	if (!emmc_ready()) {
		plog_str("LOADER flash: eMMC not ready\n");
		plog_commit();
		return "eMMC not ready";
	}
	pa = emmc_load_payload(bytes);
	if (!pa) {
		plog_str("LOADER flash: read failed\n");
		plog_commit();
		return "flash payload read failed";
	}
	con_hex("FLASH", pa);
	plog_hex("flash.pa", pa);
	/* Diagnostic 2026-11-20: compare with EMMC mrd b0w* logged during the
	 * FIFO drain. If these differ, something overwrote the buffer after the
	 * read; if both are wrong, the PIO placement itself is wrong. */
	plog_hex("flash.w0", ((const uint32_t *)pa)[0]);
	plog_hex("flash.w1", ((const uint32_t *)pa)[1]);
	plog_commit();
	return loader_load((const struct payload *)pa, pa, pa + bytes);
}
