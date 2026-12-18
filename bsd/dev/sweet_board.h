/*
 * SWEET kernels run on two Xiaomi phones. The ADT root compatible
 * (tools/mkadt.py --board) names the board; everything else is common.
 *   xiaomi,sweet      Redmi Note 10 Pro, SM7150 (default)
 *   xiaomi,beryllium  Poco F1, SDM845
 */
#ifndef _SWEET_BOARD_H_
#define _SWEET_BOARD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pexpert/device_tree.h>

/*
 * Real cache maintenance for device DMA. This build defines
 * __ARM_COHERENT_IO__ (apple_arm64_common.h), which turns flush_dcache64(),
 * clean_dcache64() and dcache_incoherent_io_*() into a bare "dsb sy". The
 * SDM845 / SM7150 DMA masters (USB DWC3, the SMMU's table walker, UFS) are
 * not Apple's coherent fabric: clean+invalidate the buffer by kernel VA to
 * the point of coherency instead (harmless where the master is coherent).
 * Call after the CPU wrote data/descriptors the device will read, and before
 * the CPU reads data the device wrote.
 */
static inline void
sweet_dma_sync_va(const void *va, size_t len)
{
	uint64_t ctr;
	__asm__ volatile ("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = (uintptr_t)4 << ((ctr >> 16) & 0xf);      /* DminLine */
	uintptr_t p = (uintptr_t)va & ~(line - 1);
	uintptr_t end = (uintptr_t)va + len;

	__asm__ volatile ("dsb sy" ::: "memory");
	for (; p < end; p += line) {
		__asm__ volatile ("dc civac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline bool
sweet_board_is(const char *want)
{
	DTEntry root;
	void const *prop;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/", &root) != kSuccess ||
	    SecureDTGetProperty(root, "compatible", &prop, &size) != kSuccess) {
		return false;
	}
	const char *s = (const char *)prop, *end = s + size;
	while (s < end) {
		const char *a = s, *b = want;
		while (a < end && *a && *a == *b) {
			a++, b++;
		}
		if (a < end && *a == 0 && *b == 0) {
			return true;
		}
		while (s < end && *s) {
			s++;
		}
		s++;
	}
	return false;
}

static inline bool
sweet_board_beryllium(void)
{
	static int cached = -1;
	if (cached < 0) {
		cached = sweet_board_is("xiaomi,beryllium") ? 1 : 0;
	}
	return cached == 1;
}

static inline bool
sweet_board_sweet(void)
{
	static int cached = -2;
	if (cached < 0) {
		cached = sweet_board_is("xiaomi,sweet") ? 1 : 0;
	}
	return cached == 1;
}

#endif /* _SWEET_BOARD_H_ */
