/*
 * Taken from anonbeat1/ios-sweet (Nothing Phone (1), SM7325) patch 0091,
 * commit 1035e53d5 (https://github.com/anonbeat1/ios-sweet): apps_smmu is
 * also at 0x15000000 on SDM845 and the Poco F1's USB controller is behind
 * it (iommus = <&apps_smmu 0x740 0>). Unchanged below.
 */
/*
 * SWEET Spacewar apps_smmu: a translating stage-1 context bank that
 * identity-maps DRAM, shared by the DMA masters the SWEET drivers drive.
 *
 * Under the Qualcomm hypervisor an unmatched stream faults (sCR0.USFCFG=1),
 * a written S2CR bypass reads back as fault, and an unidentified-stream
 * fault during a live transfer resets the SoC (NOTES.md touch5-17). So each
 * master's stream ID is mapped by a free SMR to one stage-1 context bank
 * (CBAR type 1: the hypervisor's own stage 2 sits behind it) that maps DRAM
 * 0x80000000..0x27fffffff 1:1 in 1 GiB blocks, Normal non-cacheable. IOVA ==
 * PA, so drivers keep using physical addresses and clean/invalidate their
 * own buffers.
 *
 * The bank and its page table are built on the first sweet_smmu_map_sid();
 * later calls reuse them and only add an SMR. Callers decide whether their
 * board needs it (sweet never calls this). The identity-mapped FTS/SPI path
 * (bsd/dev/sweet_fts_spi.c) programs its own bank and does not use this.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include "sweet_board.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
int sweet_smmu_map_sid(unsigned sid);
int sweet_smmu_probe_sid(unsigned sid, unsigned level);

#define SMMU_PA         0x15000000u     /* apps_smmu */
#define SMMU_SIZE       0x100000u
#define L1_SIZE         0x1000u         /* one 512-entry level-1 table */

static vm_offset_t smmu_base;
static int smmu_cb = -1;                /* shared translating context bank */
static unsigned smmu_nsmr;
static int smmu_next_smr;               /* first free SMR to try next */
static volatile uint32_t smmu_lock;

static uint32_t
smmu_rd(uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(smmu_base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
smmu_wr(uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(smmu_base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
smmu_wr64(uint32_t off, uint64_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint64_t *)(smmu_base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

/* Build the shared context bank with an identity map of DRAM. Returns 0 or errno. */
static int
smmu_bank_create(void)
{
	uint32_t id0 = smmu_rd(0x20), id1 = smmu_rd(0x24);
	unsigned pgshift = (id1 >> 31) ? 16 : 12;
	unsigned ncb = id1 & 0xff, ns2cb = (id1 >> 16) & 0xff;
	uint32_t gr1 = 1u << pgshift;
	uint32_t cb0 = (1u << (((id1 >> 28) & 7) + 1)) << pgshift;
	smmu_nsmr = id0 & 0xff;

	/* context banks already in use by a translating stream match group */
	uint32_t used[8] = { 0 };
	for (unsigned i = 0; i < smmu_nsmr && i < 128; i++) {
		uint32_t smr = smmu_rd(0x800 + 4 * i), s2cr = smmu_rd(0xc00 + 4 * i);
		if ((smr & (1u << 31)) && ((s2cr >> 16) & 3) == 0) {
			used[(s2cr & 0xff) / 32] |= 1u << ((s2cr & 0xff) % 32);
		}
	}
	for (unsigned c = ns2cb; c < ncb && smmu_cb < 0; c++) {
		if (!(used[c / 32] & (1u << (c % 32))) &&
		    !(smmu_rd(cb0 + (c << pgshift)) & 1)) {
			smmu_cb = (int)c;
		}
	}
	if (smmu_cb < 0) {
		printf("SWEET SMMU: no free context bank\n");
		return ENODEV;
	}

	/* identity map DRAM 0x80000000..0x27fffffff, level-1 1 GiB blocks, Normal NC, RW */
	vm_offset_t l1v = 0;
	if (kmem_alloc_contig(kernel_map, &l1v, L1_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("SWEET SMMU: no page-table memory\n");
		smmu_cb = -1;
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)l1v);
	if (!pn) {
		smmu_cb = -1;
		return ENOMEM;
	}
	uint64_t l1_pa = ptoa_64(pn);
	volatile uint64_t *l1 = (volatile uint64_t *)l1v;
	for (unsigned i = 2; i < 10; i++) {
		l1[i] = (uint64_t)i << 30 | 1u << 10 | 2u << 8 | 1u << 6 | 1;
	}
	/*
	 * The walker reads this table non-cacheably (TCR IRGN/ORGN 0) from DRAM;
	 * flush_dcache64() is a no-op here, so the zero-filled page could still
	 * be what the walker sees. Clean it to the PoC by VA.
	 */
	sweet_dma_sync_va((const void *)l1v, L1_SIZE);
	flush_dcache64((addr64_t)l1_pa, L1_SIZE, TRUE);

	uint32_t cb = cb0 + ((uint32_t)smmu_cb << pgshift);
	unsigned asid = (unsigned)smmu_cb;
	smmu_wr(cb + 0x0, 0);                                    /* SCTLR off while programming */
	smmu_wr(cb + 0x58, 0xffffffffu);                        /* FSR clear */
	smmu_wr(gr1 + 0x800 + 4 * (unsigned)smmu_cb, 1);        /* CBA2R VA64 */
	smmu_wr(gr1 + 4 * (unsigned)smmu_cb, 1u << 16 | 0xfu << 12 | 3u << 8); /* CBAR S1+S2 bypass WB NSH */
	smmu_wr(cb + 0x10, 7u << 15 | 2);                       /* TCR2: SEP upstream, PA 40-bit */
	smmu_wr(cb + 0x30, 25 | 1u << 23);                      /* TCR: T0SZ 25, 4K, NC walks, EPD1 */
	smmu_wr(cb + 0x34, asid);                               /* CONTEXTIDR */
	smmu_wr64(cb + 0x20, l1_pa | (uint64_t)asid << 48);     /* TTBR0 */
	smmu_wr64(cb + 0x28, 0);
	smmu_wr(cb + 0x38, 0x44);                               /* MAIR0 attr0 Normal NC */
	smmu_wr(cb + 0x618, 0);                                 /* TLBIALL */
	smmu_wr(cb + 0x7f0, 0);                                 /* TLBSYNC */
	for (int t = 0; t < 100000 && (smmu_rd(cb + 0x7f4) & 1); t++) {
		delay(1);
	}
	smmu_wr(cb + 0x0, 1u << 6 | 1u << 5 | 1u << 2 | 1u << 1 | 1); /* CFIE CFRE AFE TRE M */
	if (!(smmu_rd(cb + 0x0) & 1)) {
		printf("SWEET SMMU: context bank %d did not enable\n", smmu_cb);
		smmu_cb = -1;
		return EIO;
	}
	printf("SWEET SMMU: context bank %d, identity map, ttbr0 0x%llx\n", smmu_cb, l1_pa);
	return 0;
}

/* Map one stream ID to the shared translating bank. Idempotent per SID. */
int
sweet_smmu_map_sid(unsigned sid)
{
	int error = EIO;

	if (__atomic_exchange_n(&smmu_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	if (smmu_base == 0) {
		smmu_base = ml_io_map(SMMU_PA, SMMU_SIZE);
		if (smmu_base == 0) {
			printf("SWEET SMMU: map failed\n");
			goto out;
		}
	}
	if (smmu_cb < 0) {
		error = smmu_bank_create();
		if (error) {
			goto out;
		}
	}

	/*
	 * Look for a valid SMR that already matches sid (id compared under its
	 * mask). A second matching SMR would be a stream-match conflict, a
	 * global fault on the first transfer. Masters ABL itself uses (the USB
	 * controller, for fastboot) can arrive with such an entry.
	 */
	int free_smr = -1, match = -1;
	for (unsigned i = 0; i < smmu_nsmr && i < 128; i++) {
		uint32_t smr = smmu_rd(0x800 + 4 * i);
		if (!(smr & (1u << 31))) {
			if (free_smr < 0 && (int)i >= smmu_next_smr) {
				free_smr = (int)i;
			}
			continue;
		}
		uint32_t mask = (smr >> 16) & 0x7fff;
		if (((smr ^ sid) & ~mask & 0x7fff) == 0 && match < 0) {
			match = (int)i;
		}
	}
	if (match >= 0) {
		uint32_t smr = smmu_rd(0x800 + 4 * (unsigned)match);
		uint32_t s2cr = smmu_rd(0xc00 + 4 * (unsigned)match);
		printf("SWEET SMMU: sid 0x%x already matched by smr %d (smr 0x%x s2cr 0x%x)\n",
		    sid, match, smr, s2cr);
		if ((s2cr & 0xff) == (uint32_t)smmu_cb && ((s2cr >> 16) & 3) == 0) {
			error = 0;      /* an earlier call mapped it */
			goto out;
		}
		if ((smr >> 16) & 0x7fff) {
			/* masked entry covers other streams too: do not repoint it */
			printf("SWEET SMMU: smr %d is masked; leaving it alone\n", match);
			error = EEXIST;
			goto out;
		}
		/* exact entry: point its S2CR at our bank instead of adding a duplicate */
		smmu_wr(0xc00 + 4 * (unsigned)match, (uint32_t)smmu_cb);
		s2cr = smmu_rd(0xc00 + 4 * (unsigned)match);
		printf("SWEET SMMU: sid 0x%x smr %d s2cr now 0x%x (%s)\n", sid, match, s2cr,
		    (((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)smmu_cb) ? "translate" : "REFUSED");
		error = (((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)smmu_cb) ? 0 : EIO;
		goto out;
	}
	if (free_smr < 0) {
		printf("SWEET SMMU: no free SMR for sid 0x%x\n", sid);
		error = ENOSPC;
		goto out;
	}
	smmu_wr(0xc00 + 4 * (unsigned)free_smr, (uint32_t)smmu_cb);  /* S2CR translate -> cb */
	smmu_wr(0x800 + 4 * (unsigned)free_smr, 1u << 31 | (sid & 0x7fff)); /* SMR valid, mask 0 */
	smmu_next_smr = free_smr + 1;
	uint32_t s2cr = smmu_rd(0xc00 + 4 * (unsigned)free_smr);
	printf("SWEET SMMU: sid 0x%x -> smr %d s2cr 0x%x (%s)\n", sid, free_smr, s2cr,
	    (((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)smmu_cb) ? "translate" : "REFUSED");
	error = (((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)smmu_cb) ? 0 : EIO;
out:
	__atomic_store_n(&smmu_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * READ ONLY. What does apps_smmu do with stream id sid right now? Logs every
 * stream match register that matches it (SMR under its mask), the S2CR it
 * selects and, for a translating one, the context bank's CBAR/CBA2R
 * (level >= 1) and the bank registers SCTLR/TTBR0/TCR/MAIR0/FSR (level >= 2;
 * those banks belong to ABL/the hypervisor and are only read when asked).
 * Nothing is written and no bank is created. Used for the MDP streams
 * (0x880, 0xc80) before any zero-copy scanout.
 *
 * Returns: 0 no SMR matches (the S2CR default decides), 1 bypass, 2 translate,
 * 3 fault entry, 4 mixed/several matches, -1 SMMU not readable.
 */
int
sweet_smmu_probe_sid(unsigned sid, unsigned level)
{
	int result = 0, nmatch = 0;

	if (__atomic_exchange_n(&smmu_lock, 1, __ATOMIC_ACQUIRE)) {
		return -1;
	}
	if (smmu_base == 0) {
		smmu_base = ml_io_map(SMMU_PA, SMMU_SIZE);
	}
	if (smmu_base == 0) {
		printf("SWEET SMMU: probe: map failed\n");
		result = -1;
		goto out;
	}
	uint32_t id0 = smmu_rd(0x20), id1 = smmu_rd(0x24);
	unsigned pgshift = (id1 >> 31) ? 16 : 12;
	unsigned nsmr = id0 & 0xff, ncb = id1 & 0xff;
	uint32_t gr1 = 1u << pgshift;
	uint32_t cb0 = (1u << (((id1 >> 28) & 7) + 1)) << pgshift;
	uint32_t scr0 = smmu_rd(0x0);
	printf("SWEET SMMU: probe sid 0x%x: sCR0 0x%x (USFCFG %u GFIE %u CLIENTPD %u) ID0 0x%x ID1 0x%x, %u SMRs %u CBs\n",
	    sid, scr0, (scr0 >> 10) & 1, (scr0 >> 2) & 1, scr0 & 1, id0, id1, nsmr, ncb);
	for (unsigned i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = smmu_rd(0x800 + 4 * i);
		if (!(smr & (1u << 31))) {
			continue;
		}
		uint32_t mask = (smr >> 16) & 0x7fff;
		if (((smr ^ sid) & ~mask & 0x7fff) != 0) {
			continue;
		}
		uint32_t s2cr = smmu_rd(0xc00 + 4 * i);
		unsigned type = (s2cr >> 16) & 3, cbndx = s2cr & 0xff;
		int kind = type == 0 ? 2 : (type == 1 ? 1 : 3);
		nmatch++;
		result = nmatch == 1 ? kind : (result == kind ? kind : 4);
		printf("SWEET SMMU: probe sid 0x%x: smr %u 0x%x (id 0x%x mask 0x%x) s2cr 0x%x type %s cb %u\n",
		    sid, i, smr, smr & 0x7fff, mask, s2cr,
		    type == 0 ? "TRANSLATE" : (type == 1 ? "BYPASS" : "FAULT"), cbndx);
		if (type == 0 && level >= 1 && cbndx < ncb) {
			printf("SWEET SMMU: probe cb %u: CBAR 0x%x CBA2R 0x%x\n", cbndx,
			    smmu_rd(gr1 + 4 * cbndx), smmu_rd(gr1 + 0x800 + 4 * cbndx));
			if (level >= 2) {
				uint32_t cb = cb0 + (cbndx << pgshift);
				uint64_t ttbr0 = smmu_rd(cb + 0x20) | (uint64_t)smmu_rd(cb + 0x24) << 32;
				printf("SWEET SMMU: probe cb %u: SCTLR 0x%x TTBR0 0x%llx TCR 0x%x TCR2 0x%x MAIR0 0x%x FSR 0x%x\n",
				    cbndx, smmu_rd(cb + 0x0), ttbr0, smmu_rd(cb + 0x30), smmu_rd(cb + 0x10),
				    smmu_rd(cb + 0x38), smmu_rd(cb + 0x58));
			}
		}
	}
	if (nmatch == 0) {
		printf("SWEET SMMU: probe sid 0x%x: no SMR matches\n", sid);
	}
out:
	__atomic_store_n(&smmu_lock, 0, __ATOMIC_RELEASE);
	return result;
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
