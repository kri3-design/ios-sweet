/*
 * Poco F1 (beryllium, SDM845 + WCN3990) Wi-Fi / Bluetooth bring-up ladder.
 *
 * OFF by default. Boot-arg sweetwlan=N selects ONE stage (each stage runs the
 * read-only probe first); sweetwlandelay=S waits S seconds after the root
 * device is up (default 90) so the persistent log and the UI are alive if a
 * register access hangs the SoC.
 *
 *   1  read-only probe: GCC clock status, SE6 (BT UART) geometry and QUP
 *      firmware protocol, TLMM, cmd-db rail addresses, SMEM table, apps SMMU
 *      stream mapping of the WLAN stream (0x40), TCSR mutex. Writes nothing.
 *   2  Bluetooth: vote the WCN3990 rails through RPMh, bring up the polled
 *      GENI UART on SE6 (QUP wrap0 S6, 0x898000), send the QCA power pulses,
 *      then HCI Reset / Read Local Version / QCA "read patch version"
 *      (vendor 0xfc00 0x19). No firmware download. Needs NO modem.
 *   3  Modem groundwork, READ-ONLY: UFS partition inventory (modem, modemst1/2,
 *      fsg, fsc, bluetooth), FAT16 walk of the modem and bluetooth partitions,
 *      MBA / MPSS .mdt ELF segment table checked against the MSS carve-outs.
 *      No SCM call, no MSS reset, no write to any partition.
 *   4  MSS power-up and MBA boot (P3), needs sweetmss=1 too: AOSS QMP load_state, RPMh cx/mx/mss
 *      votes, MSS clocks and resets, hyp-assign of the MBA/MPSS carve-outs (SCM), mba.mbn from the
 *      modem partition into its carve-out, QDSP6 boot FSM, PBL and MBA status; stops at "MBA alive"
 *      and tears everything down unless sweetmsskeep=1. Run only with the user present.
 *
 * Reference: docs/WIFI_BT_PLAN.md. Linux behaviour mirrored here:
 * drivers/bluetooth/hci_qca.c (power pulses 0xc0 off / 0xfc on at 2400 and
 * 115200 baud, flow control off while pulsing), btqca.c (EDL read version),
 * drivers/soc/qcom/qcom-geni-se.c + drivers/tty/serial/qcom_geni_serial.c
 * (SE init, FIFO UART), gcc-sdm845.c (clock registers).
 * Nothing here is verified on hardware yet.
 */
#if defined(WLAN_HOST_TEST)
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
int wl_host_read(const char *part, uint64_t off, void *dst, uint64_t len);
#define WL_PART_READ(p, o, d, l)  wl_host_read((p), (o), (d), (l))
#elif defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <machine/atomic.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/kalloc.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include "sweet_board.h"
#include "sweet_wlan.h"
#include "sweet_wlan_frames.h"
#include "sweet_wpa.h"
#include <sys/random.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern int sweet_ufs_read_part(const char *name, uint64_t off, void *dst, uint64_t len);
extern int sweet_ufs_part_size(const char *name, uint8_t *lun, uint64_t *bytes);
extern int sweet_rpmh_vreg_set(const char *res, unsigned mv, bool enable);
extern int sweet_smmu_map_sid(unsigned sid);
extern int sweet_rpmh_rfclk_enable(const char *res);
extern int sweet_rpmh_lookup(const char *res, uint32_t *address);
void beryllium_wlan_init(void);
/* bsd/dev/beryllium_bt_hci.c: the kernel control the iOS userland talks to */
struct bt_hci_ops {
	bool (*tx)(const uint8_t *pkt, unsigned len);
	unsigned (*baud)(unsigned requested);
};
extern void bt_hci_register(const struct bt_hci_ops *ops, unsigned sk_alias, unsigned log_budget);
extern void bt_hci_rx_packet(const uint8_t *pkt, unsigned len);
extern void bt_hci_rx_service(void);
extern void bt_hci_stats_periodic(bool force);
extern bool bt_hci_connected(void);
#define WL_PART_READ(p, o, d, l)  sweet_ufs_read_part((p), (o), (d), (l))
#endif

#if defined(WLAN_HOST_TEST) || defined(ARM64_BOARD_CONFIG_SWEET)

/* ======================================================================== */
/* Portable part: FAT16 reader + ELF32 .mdt parser (host-tested on backup/)   */
/* ======================================================================== */

#define FAT_BUF_MAX     65536u
#define DIR_BUF_MAX     131072u

struct wl_fat {
	const char *part;
	uint32_t bps, spc, reserved, nfats, rootent, fatsz, ncl;
	uint64_t fat_off, root_off, data_off, cl_bytes;
};

static uint8_t wl_fatbuf[FAT_BUF_MAX];
static uint8_t wl_dirbuf[DIR_BUF_MAX];

static uint32_t
le16(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{
	return le16(p) | (le16(p + 2) << 16);
}

static int
fat_mount(struct wl_fat *f, const char *part)
{
	uint8_t b[512];
	int err = WL_PART_READ(part, 0, b, sizeof(b));
	if (err) {
		return err;
	}
	if (b[510] != 0x55 || b[511] != 0xaa) {
		return ENXIO;
	}
	f->part = part;
	f->bps = le16(b + 11);
	f->spc = b[13];
	f->reserved = le16(b + 14);
	f->nfats = b[16];
	f->rootent = le16(b + 17);
	uint32_t total = le16(b + 19) ? le16(b + 19) : le32(b + 32);
	f->fatsz = le16(b + 22);
	if (f->bps < 512 || f->bps > 4096 || (f->bps & (f->bps - 1)) || f->spc == 0 ||
	    (f->spc & (f->spc - 1)) || f->nfats == 0 || f->nfats > 2 || f->rootent == 0 ||
	    f->fatsz == 0 || (uint64_t)f->fatsz * f->bps > FAT_BUF_MAX || f->reserved == 0) {
		return ENXIO;       /* not FAT12/16 */
	}
	f->fat_off = (uint64_t)f->reserved * f->bps;
	f->root_off = f->fat_off + (uint64_t)f->nfats * f->fatsz * f->bps;
	uint32_t root_sectors = (f->rootent * 32u + f->bps - 1) / f->bps;
	f->data_off = f->root_off + (uint64_t)root_sectors * f->bps;
	f->cl_bytes = (uint64_t)f->spc * f->bps;
	uint32_t data_sectors = total - (uint32_t)(f->data_off / f->bps);
	f->ncl = data_sectors / f->spc;
	if (f->ncl < 4085 || f->ncl > 65524) {
		return ENXIO;       /* FAT12 or FAT32 */
	}
	return WL_PART_READ(part, f->fat_off, wl_fatbuf, (uint64_t)f->fatsz * f->bps);
}

static uint32_t
fat_next(const struct wl_fat *f, uint32_t cl)
{
	if (cl < 2 || cl >= f->ncl + 2 || (cl * 2 + 1) >= (uint64_t)f->fatsz * f->bps) {
		return 0xffff;
	}
	return le16(wl_fatbuf + cl * 2);
}

static int
fat_read_chain(const struct wl_fat *f, uint32_t cl, uint64_t off, void *dst, uint64_t len)
{
	uint8_t *out = (uint8_t *)dst;
	uint32_t guard = 0;
	while (off >= f->cl_bytes) {
		cl = fat_next(f, cl);
		off -= f->cl_bytes;
		if (cl < 2 || cl >= 0xfff0 || ++guard > f->ncl) {
			return EIO;
		}
	}
	while (len) {
		if (cl < 2 || cl >= 0xfff0 || ++guard > f->ncl + 1) {
			return EIO;
		}
		uint64_t n = MIN(len, f->cl_bytes - off);
		int err = WL_PART_READ(f->part, f->data_off + (uint64_t)(cl - 2) * f->cl_bytes + off, out, n);
		if (err) {
			return err;
		}
		out += n;
		len -= n;
		off = 0;
		if (len) {
			cl = fat_next(f, cl);
		}
	}
	return 0;
}

/* Load a directory (cl == 0: root) into wl_dirbuf; returns the entry count. */
static int
fat_dir_load(const struct wl_fat *f, uint32_t cl, uint32_t *nent)
{
	if (cl == 0) {
		uint64_t bytes = (uint64_t)f->rootent * 32;
		if (bytes > DIR_BUF_MAX) {
			return EFBIG;
		}
		*nent = f->rootent;
		return WL_PART_READ(f->part, f->root_off, wl_dirbuf, bytes);
	}
	uint32_t n = 0, guard = 0;
	while (cl >= 2 && cl < 0xfff0 && ++guard <= f->ncl) {
		if ((uint64_t)(n + 1) * f->cl_bytes > DIR_BUF_MAX) {
			return EFBIG;
		}
		int err = WL_PART_READ(f->part, f->data_off + (uint64_t)(cl - 2) * f->cl_bytes,
		    wl_dirbuf + (uint64_t)n * f->cl_bytes, f->cl_bytes);
		if (err) {
			return err;
		}
		n++;
		cl = fat_next(f, cl);
	}
	*nent = (uint32_t)((uint64_t)n * f->cl_bytes / 32);
	return 0;
}

static void
fat_83(const char *name, size_t n, char out[11])
{
	size_t i = 0, o = 0;
	memset(out, ' ', 11);
	for (; i < n && name[i] != '.' && o < 8; i++, o++) {
		out[o] = (name[i] >= 'a' && name[i] <= 'z') ? (char)(name[i] - 32) : name[i];
	}
	if (i < n && name[i] == '.') {
		i++;
	}
	for (o = 8; i < n && o < 11; i++, o++) {
		out[o] = (name[i] >= 'a' && name[i] <= 'z') ? (char)(name[i] - 32) : name[i];
	}
}

/* Only plain 8.3 names (all firmware files here are); long names never match. */
static int
fat_find(const uint8_t *dir, uint32_t nent, const char *name, size_t n,
    uint32_t *cluster, uint32_t *size, bool *is_dir)
{
	char want[11];
	fat_83(name, n, want);
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = dir + (uint64_t)i * 32;
		if (e[0] == 0) {
			break;
		}
		if (e[0] == 0xe5 || (e[11] & 0x0f) == 0x0f || (e[11] & 0x08)) {
			continue;
		}
		if (memcmp(e, want, 11) == 0) {
			*cluster = le16(e + 26);
			*size = le32(e + 28);
			*is_dir = (e[11] & 0x10) != 0;
			return 0;
		}
	}
	return ENOENT;
}

/* "image/mba.mbn" style path, one directory level at a time. */
static int
fat_open(const struct wl_fat *f, const char *path, uint32_t *cluster, uint32_t *size)
{
	uint32_t cl = 0, nent = 0, sz = 0;
	bool dir = true;
	const char *p = path;
	while (*p) {
		const char *s = p;
		while (*p && *p != '/') {
			p++;
		}
		if (!dir) {
			return ENOTDIR;
		}
		int err = fat_dir_load(f, cl, &nent);
		if (err) {
			return err;
		}
		err = fat_find(wl_dirbuf, nent, s, (size_t)(p - s), &cl, &sz, &dir);
		if (err) {
			return err;
		}
		if (*p == '/') {
			p++;
		}
	}
	*cluster = cl;
	*size = sz;
	return 0;
}

/* Count entries of the directory at path whose 8.3 name starts with prefix. */
static int
fat_count_prefix(const struct wl_fat *f, const char *dirpath, const char *prefix, uint32_t *count)
{
	uint32_t cl = 0, sz = 0, nent = 0;
	if (*dirpath && fat_open(f, dirpath, &cl, &sz)) {
		return ENOENT;
	}
	int err = fat_dir_load(f, cl, &nent);
	if (err) {
		return err;
	}
	size_t pl = strlen(prefix);
	uint32_t c = 0;
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = wl_dirbuf + (uint64_t)i * 32;
		if (e[0] == 0) {
			break;
		}
		if (e[0] == 0xe5 || (e[11] & 0x0f) == 0x0f || (e[11] & 0x18)) {
			continue;
		}
		size_t k;
		for (k = 0; k < pl; k++) {
			char ch = (char)e[k];
			if (ch >= 'A' && ch <= 'Z') {
				ch = (char)(ch + 32);
			}
			if (ch != prefix[k]) {
				break;
			}
		}
		c += (k == pl);
	}
	*count = c;
	return 0;
}

struct elf32_ehdr {
	uint8_t e_ident[16];
	uint16_t e_type, e_machine;
	uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
	uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} __attribute__((packed));
struct elf32_phdr {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
} __attribute__((packed));

#define MDT_TYPE_MASK   (7u << 24)
#define MDT_TYPE_HASH   (2u << 24)
#define MDT_RELOCATABLE (1u << 27)

struct wl_mdt {
	uint32_t nphdr, hash_idx, nload;
	uint32_t lo, hi;                /* span of loadable segments */
	uint64_t total_file;            /* bytes of the .bNN segment files */
	uint32_t hash_size;
	bool relocatable;
};

/* Print the .mdt program headers and summarise; fw_name for log lines. */
static int
mdt_summarise(const struct wl_fat *f, const char *path, const char *tag, struct wl_mdt *out)
{
	static uint8_t mdt[16384];
	uint32_t cl, size;
	int err = fat_open(f, path, &cl, &size);
	if (err) {
		printf("SWEET WLAN: %s: %s not found (%d)\n", tag, path, err);
		return err;
	}
	if (size < sizeof(struct elf32_ehdr) || size > sizeof(mdt)) {
		printf("SWEET WLAN: %s: %s size %u unexpected\n", tag, path, size);
		return EFBIG;
	}
	err = fat_read_chain(f, cl, 0, mdt, size);
	if (err) {
		printf("SWEET WLAN: %s: read %s failed %d\n", tag, path, err);
		return err;
	}
	struct elf32_ehdr eh;
	memcpy(&eh, mdt, sizeof(eh));
	if (memcmp(eh.e_ident, "\x7f" "ELF", 4) != 0 || eh.e_ident[4] != 1 ||
	    eh.e_phentsize != sizeof(struct elf32_phdr) ||
	    (uint64_t)eh.e_phoff + (uint64_t)eh.e_phnum * sizeof(struct elf32_phdr) > size) {
		printf("SWEET WLAN: %s: %s is not a 32-bit ELF .mdt\n", tag, path);
		return ENOEXEC;
	}
	memset(out, 0, sizeof(*out));
	out->nphdr = eh.e_phnum;
	out->hash_idx = ~0u;
	out->lo = ~0u;
	printf("SWEET WLAN: %s: %s %u bytes, %u program headers, entry %#x\n", tag, path, size,
	    eh.e_phnum, eh.e_entry);
	for (uint32_t i = 0; i < eh.e_phnum; i++) {
		struct elf32_phdr ph;
		memcpy(&ph, mdt + eh.e_phoff + (uint64_t)i * sizeof(ph), sizeof(ph));
		bool hash = (ph.p_flags & MDT_TYPE_MASK) == MDT_TYPE_HASH;
		bool load = ph.p_type == 1 && ph.p_memsz != 0 && !hash;
		if (hash) {
			out->hash_idx = i;
			out->hash_size = ph.p_filesz;
		}
		if (load) {
			out->nload++;
			out->lo = MIN(out->lo, ph.p_paddr);
			out->hi = MAX(out->hi, ph.p_paddr + ph.p_memsz);
			out->total_file += ph.p_filesz;
			out->relocatable |= (ph.p_flags & MDT_RELOCATABLE) != 0;
		}
		if (i < 6 || hash || i + 1 == eh.e_phnum) {
			printf("SWEET WLAN: %s:  ph%u type %u paddr %#x filesz %#x memsz %#x flags %#x%s%s\n",
			    tag, i, ph.p_type, ph.p_paddr, ph.p_filesz, ph.p_memsz, ph.p_flags,
			    hash ? " HASH" : "", load ? "" : " (not loaded)");
		}
	}
	printf("SWEET WLAN: %s: %u loadable segments span %#x..%#x (%u MiB), hash segment ph%d %u bytes, %s\n",
	    tag, out->nload, out->lo, out->hi, (out->hi - out->lo) >> 20, (int)out->hash_idx,
	    out->hash_size, out->relocatable ? "RELOCATABLE" : "fixed address");
	return 0;
}

#if !defined(WLAN_HOST_TEST)

/* ======================================================================== */
/* Hardware part                                                             */
/* ======================================================================== */

/* Register bases (SM7150 / sweet live FDT + mainline dt-bindings where noted) */
#define WL_GCC_PA       0x00100000u     /* gcc: reg 0x100000, same address range */
#define WL_GCC_SIZE     0x00090000u     /* up to 0x18a154 (mss axi), same size */
#define WL_TLMM_E_PA    0x03500000u     /* TLMM 0x3400000 + EAST 0x100000, same */
#define WL_SE3_PA       0x0088c000u     /* uart3 (BT): qup wrap0 SE3, sweet DTS qup_uart@88c000 */
#define WL_SE6_PA       0x00898000u     /* uart6 (BT): qup wrap0 SE6, kept for compatibility */
#define WL_SMMU_PA      0x15000000u     /* apps_smmu */
#define WL_SMEM_PA      0x86000000u     /* smem reserved-memory, same */
#define WL_SMEM_SIZE    0x00200000u
#define WL_MUTEX_PA     0x01f40000u     /* tcsr_mutex, stride 0x1000, same */
#define WL_SMEM_HWLOCK  3u

/* GCC */
#define GCC_VOTE_WRAP0  0x5200cu        /* hlos1 vote enable */
#define VOTE_M_AHB      (1u << 6)       /* gcc_qupv3_wrap_0_m_ahb_clk, CBCR 0x17004 */
#define VOTE_S_AHB      (1u << 7)       /* gcc_qupv3_wrap_0_s_ahb_clk, CBCR 0x17008 */
#define VOTE_S6         (1u << 16)      /* gcc_qupv3_wrap0_s6_clk,     CBCR 0x17750 */
#define CBCR_M_AHB      0x17004u
#define CBCR_S_AHB      0x17008u
#define CBCR_S6         0x17750u
#define RCG_S6          0x17754u        /* gcc_qupv3_wrap0_s6_clk_src */
#define GPLL0_HZ        600000000ull    /* gcc-sdm845.c gpll0 (UNVERIFIED on hw; table print checks it) */
#define WL_QUP0_PA      0x008c0000u     /* geniqup wrapper 0 (QUP_HW_VER_REG at +4) */
#define QUP_HW_VER_REG  0x004u
#define QUP_SE_VERSION_2_5      0x20050000u     /* qcom-geni-se.h: oversampling halves from here */
#define XO_HZ           19200000ull

/* GPLL0 (Fabia alpha PLL, clk-alpha-pll.c clk_alpha_pll_regs[FABIA]) */
#define PLL_MODE        0x00u
#define PLL_L_VAL       0x04u
#define PLL_USER_CTL    0x0cu
#define PLL_FRAC        0x38u
#define PLL_LOCK_DET    (1u << 31)

/* RCG registers relative to cmd_rcgr (clk-rcg2.c) */
#define RCG_CMD         0x00u
#define RCG_CFG         0x04u
#define RCG_M           0x08u
#define RCG_N           0x0cu
#define RCG_D           0x10u
#define RCG_DFS_ENABLE  0x14u
#define CMD_UPDATE      (1u << 0)
#define CMD_ROOT_OFF    (1u << 31)
#define CFG_SRC_DIV_MASK        0x1fu           /* hid_width = 5 */
#define CFG_SRC_SEL_SHIFT       8
#define CFG_SRC_SEL_MASK        (7u << CFG_SRC_SEL_SHIFT)
#define CFG_MODE_MASK           (3u << 12)
#define CFG_MODE_DUAL_EDGE      (2u << 12)
#define CFG_HW_CLK_CTRL         (1u << 20)
#define RCG_CFG_MASK    (CFG_SRC_DIV_MASK | CFG_SRC_SEL_MASK | CFG_MODE_MASK | CFG_HW_CLK_CTRL)
#define RCG_MND_MASK    0xffffu                 /* mnd_width = 16 */
#define P_BI_TCXO       0u                      /* gcc_parent_map_0 */
#define P_GPLL0_OUT_MAIN        1u
#define P_GPLL0_OUT_EVEN        6u

/* GENI serial engine (qcom-geni-se.h / qcom_geni_serial.c) */
#define SE_FORCE_DEFAULT        0x020u
#define SE_OUTPUT_CTRL          0x024u
#define SE_CGC_CTRL             0x028u
#define SE_STATUS               0x040u
#define SE_M_CLK_CFG            0x048u
#define SE_S_CLK_CFG            0x04cu
#define SE_IF_DISABLE           0x064u
#define SE_FW_REV               0x068u
#define SE_CLK_SEL              0x07cu
#define SE_DMA_MODE_EN          0x258u
#define SE_UART_TX_TRANS_CFG    0x25cu
#define SE_TX_PACKING0          0x260u
#define SE_TX_PACKING1          0x264u
#define SE_UART_TX_WORD_LEN     0x268u
#define SE_UART_TX_STOP_LEN     0x26cu
#define SE_UART_TX_TRANS_LEN    0x270u
#define SE_UART_RX_TRANS_CFG    0x280u
#define SE_RX_PACKING0          0x284u
#define SE_RX_PACKING1          0x288u
#define SE_UART_RX_WORD_LEN     0x28cu
#define SE_UART_RX_STALE        0x294u
#define SE_UART_TX_PARITY       0x2a4u
#define SE_UART_RX_PARITY       0x2a8u
#define SE_UART_MANUAL_RFR      0x2acu
#define SE_GENI_IOS             0x908u  /* bit 1 = IO2_DATA_IN = CTS pin level (low = asserted), bit 0 = RX */
#define SE_BYTE_GRAN            0x254u
#define SE_M_CMD0               0x600u
#define SE_M_CMD_CTRL           0x604u
#define SE_M_IRQ_STATUS         0x610u
#define SE_M_IRQ_EN             0x614u
#define SE_M_IRQ_CLEAR          0x618u
#define SE_S_CMD0               0x630u
#define SE_S_CMD_CTRL           0x634u
#define SE_S_IRQ_STATUS         0x640u
#define SE_S_IRQ_EN             0x644u
#define SE_S_IRQ_CLEAR          0x648u
#define SE_TX_FIFO              0x700u
#define SE_RX_FIFO              0x780u
#define SE_TX_FIFO_STATUS       0x800u
#define SE_RX_FIFO_STATUS       0x804u
#define SE_TX_WM                0x80cu
#define SE_RX_WM                0x810u
#define SE_RX_RFR_WM            0x814u
#define SE_DMA_TX_IRQ_CLR       0xc44u
#define SE_DMA_RX_IRQ_CLR       0xd44u
#define SE_GSI_EVENT_EN         0xe18u
#define SE_IRQ_EN               0xe1cu
#define SE_HW_PARAM_0           0xe24u
#define SE_HW_PARAM_1           0xe28u
#define SE_DMA_GENERAL_CFG      0xe30u
#define SE_PROTO_UART           2u
#define M_CMD_DONE              (1u << 0)
#define M_CMD_ABORT             (1u << 5)
#define UART_START_TX           1u
#define UART_START_READ         1u
#define UART_CTS_MASK           (1u << 1)
#define UART_OVERSAMPLING       32u     /* halved on QUP >= 2.5, see wl.os */
#define S_CMD_DONE              (1u << 0)
#define S_RX_FIFO_RD_ERR        (1u << 24)
#define S_RX_FIFO_WR_ERR        (1u << 25)
#define S_RX_FIFO_WATERMARK     (1u << 26)
#define S_RX_FIFO_LAST          (1u << 27)
#define GENI_M_IRQ_EN           (1u << 2)       /* SE_IRQ_EN */
#define GENI_S_IRQ_EN           (1u << 3)
#define DMA_TX_IRQ_EN           (1u << 1)
#define DMA_RX_IRQ_EN           (1u << 0)
#define WL_BT_OPER_BAUD         3200000u        /* beryllium dtsi max-speed (hci_qca oper_speed) */

#define QCA_POWER_ON_PULSE      0xfcu   /* btqca.h QCA_WCN3990_POWERON_PULSE */
#define QCA_POWER_OFF_PULSE     0xc0u   /* btqca.h QCA_WCN3990_POWEROFF_PULSE */

static struct {
	vm_offset_t gcc, tlmm, se, smmu, smem, mutex, wrap;
	uint32_t vote_before;           /* GCC_VOTE_WRAP0 before we touched it */
	unsigned os;                    /* UART oversampling: 32, or 16 on QUP >= 2.5 */
	int rcg_row;                    /* ftbl row currently programmed, -1 = untouched */
	bool rcg_saved, pins_saved, se_saved;
	uint32_t rcg_orig[4];           /* CFG, M, N, D as found */
	uint32_t pin_orig[4];           /* TLMM gpio45-48 ctl words as found */
	uint32_t se_orig[3];            /* SE_M_CLK_CFG, SE_S_CLK_CFG, SE_CLK_SEL as found */
	uint32_t tx_depth, rx_depth;
	uint8_t rxq[512];
	unsigned rxn;
	unsigned baud;                  /* UART baud currently programmed by wl_baud() */
	unsigned tx_extra_us;           /* extra TX completion slack (flow control held by the controller) */
	bool ibs_asleep, ibs_ack_pending;       /* hci_qca in-band sleep: controller asleep / WAKE_ACK owed */
	unsigned ibs_logged, rx_st, rx_left, raw_budget, ibs_sleeps;   /* IBS log budget, H4 parser state, raw RX log budget, SLEEP_INDs seen */
	unsigned ev_cc, ev_other;       /* events seen while downloading firmware */
	unsigned bt_fw, bt_baud, bt_fast, bt_ibs, bt_poweroff;
	unsigned bt_nvmdelay, bt_probe, bt_nowake, bt_rfr, bt_noflow;   /* sweetbt* boot-args */
	unsigned bt_hci, bt_sk, bt_log, bt_setaddr;     /* sweetbt=1 (iOS transport), sweetbtsk, sweetbtlog, sweetbtaddr */
	/* iOS transport (sweetbt=1): continuous RX, clean H4 packets for userland */
	bool xport;
	volatile int32_t tx_waiters;    /* threads waiting for the UART lock: the RX loop steps aside */
	unsigned ibs_xlog;              /* IBS log budget in transport mode */
	unsigned xs_st, xs_type, xs_have, xs_total;     /* RX H4 framer */
	uint8_t xs_pkt[4100];
	uint64_t xs_bytes, xs_polls;    /* UART RX statistics (transport mode) */
	unsigned xs_maxburst, xs_maxwords, xs_fifo_err, xs_garbage, xs_oversize, xs_ibs_wake, xs_ibs_wake_fail;
	uint8_t bdaddr[6];              /* wanted BD_ADDR, most significant byte first */
	unsigned stage, delay_s;
	int sleep_chan;
	bool started;
	bool service;                   /* sweetwlan=5: the WLAN service (every Wi-Fi gate on, no hold, no teardown) */
} wl;

static int wl_gate(const char *name);
static void svc_echo_event(const uint8_t *t, uint32_t len);
static void scan_flush_notify(const char *why);
static bool sta_wmi_event(uint32_t ev, const uint8_t *t, uint32_t len);
static bool sta_htt(const uint8_t *pl, uint32_t plen);
static void sta_mgmt_rx(const uint8_t *t, uint32_t len);
static void sta_init(void);

/* the GENI UART and the HCI state of the stage: held by the RX loop per poll and by every TX */
static LCK_GRP_DECLARE(wl_hw_grp, "sweet_bt_uart");
static LCK_MTX_DECLARE(wl_hw_lock, &wl_hw_grp);

static uint32_t
wl_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
wl_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
wl_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&wl.sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
wl_map(void)
{
	if (!wl.gcc) {
		wl.gcc = ml_io_map(WL_GCC_PA, WL_GCC_SIZE);
	}
	if (!wl.tlmm) {
		wl.tlmm = ml_io_map(WL_TLMM_E_PA, 0x50000);
	}
	/*
	 * SE: on sweet (SM7150) the BT UART uses QUP wrap0 SE3 at 0x88c000,
	 * while SE6 at 0x898000 is SDM845 (beryllium). For WLAN-only build
	 * we map SE3; if BT stage is also needed, map SE6 additionally.
	 */
	if (!wl.se) {
#ifdef SWEET_BT_ENABLED
		wl.se = ml_io_map(WL_SE6_PA, 0x4000);  /* SE6 for BT on sweet */
#else
		wl.se = ml_io_map(WL_SE3_PA, 0x4000);  /* SE3 for WLAN-only on sweet */
#endif
	}
	if (!wl.smmu) {
		wl.smmu = ml_io_map(WL_SMMU_PA, 0x1000 + 0x1000);   /* global space: SMR 0x800, S2CR 0xc00 */
	}
	if (!wl.smem) {
		wl.smem = ml_io_map(WL_SMEM_PA, WL_SMEM_SIZE);
	}
	if (!wl.mutex) {
		wl.mutex = ml_io_map(WL_MUTEX_PA, 0x4000);
	}
	if (!wl.wrap) {
		wl.wrap = ml_io_map(WL_QUP0_PA, 0x1000);        /* optional: version only */
	}
	return wl.gcc && wl.tlmm && wl.se && wl.smmu && wl.smem && wl.mutex;
}

/* ---------------------------------------------------------------- probe */

static bool
cbcr_on(uint32_t off)
{
	uint32_t v = wl_rd(wl.gcc, off);
	return v != 0xffffffffu && !(v & (1u << 31));
}

static void
wl_dump_gcc(void)
{
	static const struct { const char *name; uint32_t off; } clk[] = {
		{ "wrap0 m_ahb", CBCR_M_AHB }, { "wrap0 s_ahb", CBCR_S_AHB }, { "wrap0 s6", CBCR_S6 },
		/* SM7150 / sweet: MSS clock offsets (TBD: verify on hardware) */
		{ "mss cfg_ahb", 0x8a000u }, { "mss q6_memnoc_axi", 0x8a154u }, { "mss snoc_axi", 0x8a150u },
		{ "mss mfab_axis", 0x8a004u }, { "boot_rom_ahb", 0x38004u }, { "prng_ahb", 0x34004u },
		/* Additional SM7150 clocks not in SDM845: */
		{ "gpll0_mss", 0x8a000u + 0x10 }, { "mss_axi", 0x8a150u },
	};
	for (unsigned i = 0; i < sizeof(clk) / sizeof(clk[0]); i++) {
		uint32_t v = wl_rd(wl.gcc, clk[i].off);
		printf("SWEET WLAN: GCC %-18s CBCR %#x = %#010x (%s)\n", clk[i].name, clk[i].off, v,
		    (v & (1u << 31)) ? "off" : "on");
	}
	printf("SWEET WLAN: GCC vote 0x5200c=%#x 0x52004=%#x (mss_gpll0_div bit17)\n",
	    wl_rd(wl.gcc, GCC_VOTE_WRAP0), wl_rd(wl.gcc, 0x52004));
}

/* DFS performance levels of the S6 root clock (clk-rcg2.c clk_rcg2_dfs): decode Hz. */
static uint64_t
wl_dfs_level_hz(unsigned lvl)
{
	uint32_t cfg = wl_rd(wl.gcc, RCG_S6 + 0x1c + 0x24 * lvl);
	uint32_t m = wl_rd(wl.gcc, RCG_S6 + 0x20 + 0x24 * lvl);
	uint32_t nr = wl_rd(wl.gcc, RCG_S6 + 0x24 + 0x24 * lvl);
	unsigned src = (cfg >> 8) & 7, hid = cfg & 0x1f, mode = (cfg >> 12) & 3;
	uint64_t parent = src == 0 ? 19200000ull : src == 1 ? GPLL0_HZ : src == 6 ? GPLL0_HZ / 2 : 0;
	if (!parent || cfg == 0xffffffffu) {
		return 0;
	}
	uint64_t hz = parent * 2 / (hid + 1);
	if (mode && m) {
		uint32_t n = (~nr + m) & 0xffffu;
		if (n == 0) {
			return 0;
		}
		hz = hz * m / n;
	}
	return hz;
}

static void
wl_dump_dfs(void)
{
	uint32_t dfs = wl_rd(wl.gcc, RCG_S6 + 0x14);
	printf("SWEET WLAN: S6 RCG cmd=%#x cfg=%#x dfs-cmd=%#x (%s)\n", wl_rd(wl.gcc, RCG_S6),
	    wl_rd(wl.gcc, RCG_S6 + 4), dfs, (dfs & 1) ? "DFS on" : "DFS off: plain RCG");
	for (unsigned l = 0; l < 8; l++) {
		printf("SWEET WLAN: S6 DFS level %u: cfg %#x m %#x n %#x -> %llu Hz\n", l,
		    wl_rd(wl.gcc, RCG_S6 + 0x1c + 0x24 * l), wl_rd(wl.gcc, RCG_S6 + 0x20 + 0x24 * l),
		    wl_rd(wl.gcc, RCG_S6 + 0x24 + 0x24 * l), wl_dfs_level_hz(l));
	}
}

static void
wl_dump_gpio(void)
{
	static const char *const role[] = { "CTS", "RFR", "TX", "RX" };
	for (unsigned i = 0; i < 4; i++) {
		uint32_t cfg = wl_rd(wl.tlmm, (45 + i) * 0x1000u);
		uint32_t io = wl_rd(wl.tlmm, (45 + i) * 0x1000u + 4);
		printf("SWEET WLAN: TLMM EAST gpio%u (%s) ctl=%#x func=%u pull=%u drv=%u oe=%u in=%u\n",
		    45 + i, role[i], cfg, (cfg >> 2) & 0xf, cfg & 3, (cfg >> 6) & 7, (cfg >> 9) & 1, io & 1);
	}
}

static bool
wl_se_clocks_ok(void)
{
	/* On sweet (SM7150) with SE3 at 0x88c000 the CBCR registers are at different offsets;
	 * for now check the same SDM845 registers and add SM7150-specific checks later. */
	return cbcr_on(CBCR_M_AHB) && cbcr_on(CBCR_S_AHB) && cbcr_on(CBCR_S6);
}

static void
wl_dump_se(void)
{
	if (!wl_se_clocks_ok()) {
		printf("SWEET WLAN: SE clocks are gated (ABL left them off): SE registers NOT read\n");
		return;
	}
	uint32_t fw = wl_rd(wl.se, SE_FW_REV);
	uint32_t hw0 = wl_rd(wl.se, SE_HW_PARAM_0), hw1 = wl_rd(wl.se, SE_HW_PARAM_1);
	printf("SWEET WLAN: SE fw-rev %#x protocol %u (2 = UART) if-disable %#x status %#x clk-sel %#x\n",
	    fw, (fw >> 8) & 0xff, wl_rd(wl.se, SE_IF_DISABLE), wl_rd(wl.se, SE_STATUS),
	    wl_rd(wl.se, SE_CLK_SEL));
	printf("SWEET WLAN: SE hw-param0 %#x hw-param1 %#x\n", hw0, hw1);
}

static void
wl_dump_rails(void)
{
	static const char *const rails[] = { "smpa4", "ldoa5", "ldoa7", "ldoa17", "ldoa23", "ldoa25" };
	for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
		uint32_t addr = 0;
		int err = sweet_rpmh_lookup(rails[i], &addr);
		printf("SWEET WLAN: cmd-db %s -> %s %#x\n", rails[i], err ? "lookup failed" : "VRM address", addr);
		if (err == EBUSY || err == ENODEV || err == EINVAL) {
			if (i == 0) {
				break;      /* RSC/cmd-db unusable: do not repeat the failure five times */
			}
		}
	}
}

/* Linux qcom_smem.c layout (smem_ptable at the top of SMEM, "$PRT" partitions). */
static uint32_t
smem_u32(uint32_t off)
{
	return wl_rd(wl.smem, off & ~3u);
}

static void
wl_dump_smem(void)
{
	uint32_t top = WL_SMEM_SIZE - 0x1000;
	uint32_t magic = smem_u32(top), version = smem_u32(top + 4), n = smem_u32(top + 8);
	printf("SWEET WLAN: SMEM table magic %#x (\"$TOC\" = 0x434f5424) version %u entries %u\n",
	    magic, version, n);
	if (magic != 0x434f5424u || n > 32) {
		printf("SWEET WLAN: SMEM table not recognised\n");
		return;
	}
	for (uint32_t i = 0; i < n; i++) {
		/* struct smem_ptable_entry (Linux qcom/smem.c): offset, size, flags, host0/host1, cacheline,
		 * reserved[7] = 48 bytes (a 32-byte stride showed only every other entry: boot 30) */
		uint32_t e = top + 32 + i * 48;
		uint32_t offset = smem_u32(e), size = smem_u32(e + 4), hosts = smem_u32(e + 12);
		if (!offset || !size) {
			continue;
		}
		printf("SWEET WLAN: SMEM partition %u: offset %#x size %#x hosts %u<->%u\n", i, offset, size,
		    hosts & 0xffff, hosts >> 16);
		if ((hosts & 0xffff) == 0 && (hosts >> 16) == 1 && offset + 32 < WL_SMEM_SIZE &&
		    smem_u32(offset) == 0x54525024u) {
			/* apps<->modem: list the items (the modem is cold if 435 is absent) */
			/* struct smem_partition_header: magic, host0/host1, size, offset_free_uncached @12 */
			uint32_t free_u = smem_u32(offset + 12), pos = offset + 32;
			unsigned items = 0;
			printf("SWEET WLAN: apps<->modem partition: free-uncached %#x\n", free_u);
			while (pos + 16 <= offset + free_u && pos + 16 < WL_SMEM_SIZE && items < 16) {
				uint32_t w0 = smem_u32(pos), size_e = smem_u32(pos + 4), w2 = smem_u32(pos + 8);
				if ((w0 & 0xffff) != 0xa5a5) {
					break;
				}
				printf("SWEET WLAN:   item %u size %u\n", w0 >> 16, size_e - (w2 & 0xffff));
				pos += 16 + (w2 >> 16) + size_e;
				items++;
			}
		}
	}
	printf("SWEET WLAN: TCSR mutex 3 (SMEM hwlock) reads %#x\n", wl_rd(wl.mutex, WL_SMEM_HWLOCK * 0x1000));
}

static void
wl_dump_smmu(void)
{
	uint32_t id0 = wl_rd(wl.smmu, 0x20), id1 = wl_rd(wl.smmu, 0x24), id2 = wl_rd(wl.smmu, 0x28);
	unsigned nsmr = id0 & 0xff, ncb = id1 & 0xff;
	printf("SWEET WLAN: apps_smmu sCR0 %#x IDR0 %#x IDR1 %#x IDR2 %#x (%u SMRs, %u context banks)\n",
	    wl_rd(wl.smmu, 0), id0, id1, id2, nsmr, ncb);
	if (nsmr == 0 || nsmr > 256 || 0xc00 + nsmr * 4 > 0x2000) {
		return;
	}
	/* SM7150 / sweet: WLAN SIDs are 0x240 (mask 1) and 0x241, per docs/unixnu-sweet-port.md */
	static const unsigned sids[] = { 0x240, 0x241 };
	for (unsigned s = 0; s < sizeof(sids) / sizeof(sids[0]); s++) {
		bool found = false;
		for (unsigned i = 0; i < nsmr; i++) {
			uint32_t smr = wl_rd(wl.smmu, 0x800 + i * 4), s2cr = wl_rd(wl.smmu, 0xc00 + i * 4);
			if (!(smr >> 31)) {
				continue;
			}
			uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
			if (((sids[s] ^ id) & ~mask & 0x7fff) == 0) {
				printf("SWEET WLAN: SMMU sid %#x matched by SMR%u id %#x mask %#x -> S2CR %#x (type %u cb %u)\n",
				    sids[s], i, id, mask, s2cr, (s2cr >> 16) & 3, s2cr & 0xff);
				found = true;
			}
		}
		if (!found) {
			printf("SWEET WLAN: SMMU sid %#x: no valid SMR matches\n", sids[s]);
		}
	}
}

static void
wl_probe(void)
{
	printf("SWEET WLAN: probe (read-only), stage %u\n", wl.stage);
	wl_dump_gcc();
	wl_dump_dfs();
	wl_dump_gpio();
	wl_dump_se();
	wl_dump_rails();
	wl_dump_smem();
	wl_dump_smmu();
	printf("SWEET WLAN: probe done (RMB 0x4180000 / QDSP6 0x4080000 deliberately not read: gated)\n");
}

/* ---------------------------------------------------------------- stage 3: inventory */

static void
wl_part_info(const char *name)
{
	uint8_t lun = 0;
	uint64_t bytes = 0;
	uint8_t head[16];
	int err = sweet_ufs_part_size(name, &lun, &bytes);
	if (err) {
		printf("SWEET WLAN: partition \"%s\": not found (%d)\n", name, err);
		return;
	}
	err = sweet_ufs_read_part(name, 0, head, sizeof(head));
	bool nonzero = false;
	for (unsigned i = 0; i < sizeof(head); i++) {
		nonzero |= head[i] != 0;
	}
	printf("SWEET WLAN: partition \"%s\": LUN %u, %llu KiB, first 16 bytes %s%s\n", name, lun,
	    bytes >> 10, err ? "unreadable" : nonzero ? "non-zero" : "all zero", "");
}

static void
wl_file_info(const struct wl_fat *f, const char *path)
{
	uint32_t cl, size;
	int err = fat_open(f, path, &cl, &size);
	if (err) {
		printf("SWEET WLAN: %s:%s not found (%d)\n", f->part, path, err);
	} else {
		printf("SWEET WLAN: %s:%s cluster %u size %u\n", f->part, path, cl, size);
	}
}

static void
wl_inventory(void)
{
	static struct wl_fat fat;
	static struct wl_mdt mdt, mba_unused;
	uint32_t cnt = 0;
	uint32_t cl, size;
	int err;

	(void)mba_unused;
	printf("SWEET WLAN: inventory (read-only UFS reads; nothing is written)\n");
	static const char *const parts[] = { "modemst1", "modemst2", "fsg", "fsc", "persist", "dsp" };
	for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		wl_part_info(parts[i]);
	}
	err = fat_mount(&fat, "modem");
	printf("SWEET WLAN: modem partition FAT16 mount: %d", err);
	if (!err) {
		printf(" (bytes/sector %u, sectors/cluster %u, clusters %u, FAT %u sectors)\n", fat.bps,
		    fat.spc, fat.ncl, fat.fatsz);
		wl_file_info(&fat, "image/mba.mbn");
		wl_file_info(&fat, "image/wlanmdsp.mbn");
		wl_file_info(&fat, "image/qdsp6m.qdb");
		if (!fat_count_prefix(&fat, "image", "bdwlan", &cnt)) {
			printf("SWEET WLAN: modem:image/bdwlan.* %u files\n", cnt);
		}
		if (!fat_count_prefix(&fat, "image", "bdf_", &cnt)) {
			printf("SWEET WLAN: modem:image/bdf_*.bin %u files\n", cnt);
		}
		err = mdt_summarise(&fat, "image/modem.mdt", "MPSS", &mdt);
		if (!err) {
			/* DT carve-outs (SM7150 / sweet live FDT): 
			 * mpss 0x8b000000+0x8400000 (from live DT mpss_mem), 
			 * wlan msa 0x97d00000+0x180000 (from live DT wlan_msa_region @ phandle 0xb7) */
			printf("SWEET WLAN: MPSS image %#x..%#x vs carve-out 0x8b000000..0x93400000: %s\n", mdt.lo, mdt.hi,
			    mdt.relocatable ? "relocatable (loader picks the base)" :
			    (mdt.lo >= 0x8b000000u && mdt.hi <= 0x93400000u) ? "fits" : "DOES NOT FIT at its fixed address");
		}
		if (!fat_open(&fat, "image/mba.mbn", &cl, &size)) {
			printf("SWEET WLAN: MBA %u bytes vs 2 MiB carve-out (0x97d00000): %s\n", size,
			    size <= 0x200000 ? "fits" : "TOO BIG");
		}
	} else {
		printf("\n");
	}
	err = fat_mount(&fat, "bluetooth");
	printf("SWEET WLAN: bluetooth partition FAT16 mount: %d\n", err);
	if (!err) {
		static const char *const bt[] = {
			"image/crbtfw21.tlv", "image/crnv21.bin", "image/crbtfw20.tlv", "image/crnv20.bin",
			"image/crbtfw11.tlv", "image/crnv11.bin",
		};
		for (unsigned i = 0; i < sizeof(bt) / sizeof(bt[0]); i++) {
			wl_file_info(&fat, bt[i]);
		}
	}
	printf("SWEET WLAN: inventory done\n");
}

/* ---------------------------------------------------------------- stage 4: MSS power-up, MBA boot */

/*
 * P3 of docs/WIFI_BT_PLAN.md (docs/WIFI_IOS26.md 5.2): Linux qcom_q6v5_mss.c q6v5_mba_load() for
 * "qcom,sdm845-mss-pil" (v6.6), stopping at "MBA alive" and, unless sweetmsskeep=1, undoing every
 * step the way Linux's error path does. Needs sweetwlan=4 AND sweetmss=1: the first stage that makes
 * TrustZone/hypervisor calls (hyp-assign of the MBA/MPSS carve-outs) and releases a remote processor
 * from reset. Nothing is written to any partition; mba.mbn is read from the phone's own modem
 * partition. Addresses: mainline sdm845.dtsi + sdm845-xiaomi-beryllium-common.dtsi carve-outs.
 */
#define MSS_QDSP6_PA            0x04080000u     /* "qdsp6", 0x408 bytes */
#define MSS_RMB_PA              0x04180000u     /* "rmb", 0x48 bytes */
#define MSS_AOSS_RESTART_PA     0x0c2b0000u     /* aoss_reset 0xc2a0000 + AOSS_CC_MSS_RESTART 0x10000 */
#define MSS_PDC_RESET_PA        0x0b2e0000u     /* pdc_reset; sync reset reg +0x100, modem = bit 9 */
#define MSS_PDC_SYNC_RESET      0x100u
#define MSS_PDC_MODEM_BIT       (1u << 9)
#define MSS_QMP_PA              0x0c300000u     /* aoss_qmp message RAM, 0x400 bytes */
#define MSS_APSS_SHARED_PA      0x17990000u     /* doorbell: +12, bit = channel 0 (qcom-apcs-ipc sdm845) */
#define MSS_HALT_PA             0x01f63000u     /* tcsr_regs_1 0x1f60000: halt q6 +0x3000, nc +0x4000, modem +0x5000 */
#define MSS_MBA_PA              0x96900000ull   /* beryllium mba_region, 2 MiB */
#define MSS_MBA_SIZE            0x200000u
#define MSS_MPSS_PA             0x8e400000ull   /* beryllium mpss_region, 120 MiB */
#define MSS_MPSS_SIZE           0x7800000u
/*
 * MPSS metadata (ELF headers + hash segment) for the MBA to authenticate. RMB_PMI_META_DATA is a 32-bit
 * register and all of xnu's RAM is above 4 GiB, so this is a fixed slice of the low bank outside every
 * reserved-memory node and above the framebuffer low pool (docs/DISPLAY_HW.md; WIFI_BT_PLAN.md: 0xe0000000).
 */
#define MSS_MDATA_PA            0xe0000000ull
#define MSS_MDATA_MAX           0x10000u
#define MPSS_SMP2P_IN_ITEM      435u            /* smp2p-mpss qcom,smem = <435>, <428>: [0] inbound, [1] outbound (smp2p.c) */
#define MPSS_CRASH_REASON_ITEM  421u            /* qcom_q6v5_mss.c MPSS_CRASH_REASON_SMEM */
#define MPSS_SMP2P_OUT_ITEM     428u
#define MPSS_SMP2P_DOORBELL     14u             /* smp2p-mpss mboxes = <&apss_shared 14> */
#define SMP2P_MAGIC             0x504d5324u     /* "$SMP" */
#define SMP2P_MAX_ENTRY         16u
#define SMP2P_ITEM_SIZE         (20u + SMP2P_MAX_ENTRY * 20u)
#define SMP2P_FEATURE_SSR_ACK   1u

#define RMB_MBA_IMAGE           0x00
#define RMB_PBL_STATUS          0x04
#define RMB_MBA_COMMAND         0x08
#define RMB_MBA_STATUS          0x0c
#define RMB_PMI_META_DATA       0x10
#define RMB_PMI_CODE_START      0x14
#define RMB_PMI_CODE_LENGTH     0x18
#define RMB_CMD_META_DATA_READY 1u
#define RMB_CMD_LOAD_READY      2u
#define RMB_MBA_META_DATA_AUTH_SUCCESS  3
#define RMB_MBA_AUTH_COMPLETE   4
#define RMB_MBA_MSS_STATUS      0x40
#define RMB_MBA_ALT_RESET       0x44
#define QDSP6SS_SLEEP           0x3c
#define QDSP6SS_BOOT_CORE_START 0x400
#define QDSP6SS_BOOT_CMD        0x404

#define SCM_VMID_HLOS           3u
#define SCM_VMID_MSS_MSA        15u
#define SCM_PERM_RW             6u
#define SCM_PERM_RWX            7u
#define VMBIT(v)                (1u << (v))

extern int sweet_rpmh_arc_vote(const char *res, bool max);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
extern void sweet_log_sync(void);
extern ppnum_t pmap_find_phys(pmap_t, addr64_t);
extern void pmap_set_cache_attributes(ppnum_t, unsigned int);

static struct {
	vm_offset_t q6, rmb, aoss, pdc, qmp, ipc, halt;
	uint32_t qmp_off, qmp_size;
	bool qmp_open, arc[3], snoc, memnoc, reset_out, mba_assigned;
	uint32_t mpss_perm;             /* VMBIT()s owning the MPSS carve-out (q6v5 mpss_perm) */
	bool mpss_loading;              /* MPSS load started: like Linux, reclaim it only with an MBA running */
	bool mpss_running;              /* ready seen: teardown asks the modem to stop first */
	uint32_t smp2p_out;             /* SMEM offset of our outbound SMP2P item (428), 0 = none */
	bool smp2p_nego, ssr_ack;       /* qcom_smp2p negotiation_done / ssr_ack */
	uint32_t vote_set;              /* GCC 0x52004 bits we set (gpll0_mss 17, prng 13) */
	bool mnoc_set;                  /* we set mfab_axis CBCR enable */
	bool scm_dead;                  /* an SCM call did not complete: no further calls */
} ms;

static const char *const ms_arc_res[3] = { "cx.lvl", "mx.lvl", "mss.lvl" };

static void ms_smp2p_kick(void);
static bool ms_smp2p_in(const char *want, uint32_t *val);
static void ms_ipc_teardown(void);

/*
 * Boot 32: the console stopped right after the stage-4 banner (USB console and persistent log are
 * buffered, so the stop may be a few steps later). Every step now logs, flushes the persistent log
 * and waits 1.5 s for the USB console; sweetmssstep=N stops after step N (then tears down).
 * Steps: 1 map, 2 read mba.mbn, 3 copy MBA, 4 QMP, 5 ARC votes, 6 clocks + alt reset, 7 SCM assign,
 * 8 QDSP6 boot; with sweetmpss=1: 9 SMP2P outbound item, 10 modem.mdt, 11 metadata auth, 12 segments,
 * 13 AUTH_COMPLETE, 14 SMP2P watch; with sweetrmtfs=1: 15 rmtfs over QRTR over GLINK (+ TFTP with
 * sweettftp=1, the pd-mapper with sweetpdm=1).
 */
static int ms_step_max = 99;

static bool
ms_step(int n, const char *what)
{
	printf("SWEET MSS: step %d: %s\n", n, what);
	sweet_log_sync();
	wl_sleep(1500);
	if (n > ms_step_max) {
		printf("SWEET MSS: stopping before step %d (sweetmssstep=%d)\n", n, ms_step_max);
		sweet_log_sync();
		return false;
	}
	return true;
}

/* ---- SCM: SMCCC SIP, std (yielding) 64-bit call with the x6 continuation token */
struct ms_scm {
	uint64_t a[7];
};

static void
ms_smc(struct ms_scm *r)
{
	register uint64_t x0 __asm__("x0") = r->a[0];
	register uint64_t x1 __asm__("x1") = r->a[1];
	register uint64_t x2 __asm__("x2") = r->a[2];
	register uint64_t x3 __asm__("x3") = r->a[3];
	register uint64_t x4 __asm__("x4") = r->a[4];
	register uint64_t x5 __asm__("x5") = r->a[5];
	register uint64_t x6 __asm__("x6") = r->a[6];
	register uint64_t x7 __asm__("x7") = 0;
	__asm__ volatile ("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
	    : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
	*r = (struct ms_scm) { { x0, x1, x2, x3, x4, x5, x6 } };
}

/*
 * x0 status: 0 ok, 1 interrupted, -12 busy. An interrupted call is re-issued like Linux
 * __scm_smc_do_quirk: x0 = 1, the ORIGINAL x1..x5, x6 = the token TZ returned, x7 = 0.
 */
static bool
ms_scm_call(const struct ms_scm *in, struct ms_scm *out)
{
	*out = (struct ms_scm) { { (uint64_t)-1, 0, 0, 0, 0, 0, 0 } };
	if (ms.scm_dead) {
		return false;
	}
	for (unsigned busy = 0; busy <= 3; busy++) {
		struct ms_scm call = *in;
		for (unsigned resume = 0;; resume++) {
			*out = call;
			ms_smc(out);
			if ((int32_t)out->a[0] != 1) {
				break;
			}
			if (resume == 64) {
				ms.scm_dead = true;
				return false;
			}
			call = *in;
			call.a[0] = 1;
			call.a[6] = out->a[6];
		}
		if ((int32_t)out->a[0] != -12) {
			return true;
		}
		delay(30000);
	}
	ms.scm_dead = true;
	return false;
}

/* physically contiguous, write-combined (non-cacheable) pages for TZ to read */
static void *
ms_dma_alloc(vm_size_t size, uint64_t *pa)
{
	vm_offset_t kva;
	size = round_page(size);
	if (kmem_alloc_contig(kernel_map, &kva, size, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)kva);
	for (unsigned i = 1; pn && i < size / PAGE_SIZE; i++) {
		if (pmap_find_phys(kernel_pmap, (addr64_t)(kva + i * PAGE_SIZE)) != pn + i) {
			pn = 0;
		}
	}
	if (!pn) {
		return NULL;    /* KMA_PERMANENT: leaked on purpose, one page */
	}
	sweet_dma_sync_va((const void *)kva, size);
	for (unsigned i = 0; i < size / PAGE_SIZE; i++) {
		pmap_set_cache_attributes(pn + i, VM_WIMG_WCOMB);
	}
	sweet_dma_sync_va((const void *)kva, size);
	*pa = ptoa_64(pn);
	return (void *)kva;
}

/*
 * qcom_scm_assign_mem(): SCM svc MP (0xc) cmd ASSIGN (0x16), arginfo SCM_ARGS(7, RO, VAL, RO, VAL,
 * RO, VAL, VAL) = 0x1117. Buffer: source VMIDs @0, {u64 addr, u64 size} @64, destination
 * {u32 vmid, u32 perm, u64 ctx, u32 ctx_size, u32 unused} @128. Args 3..9 go in an indirect
 * buffer whose address is x5 (qcom_scm-smc.c, more than 4 arguments).
 */
static bool
ms_assign_list(const char *what, uint64_t pa, uint64_t size, const uint32_t *src, unsigned nsrc,
    const uint32_t *dst, const uint32_t *perm, unsigned ndst)
{
	static uint8_t *buf;
	static uint64_t buf_pa;
	if (buf == NULL && (buf = ms_dma_alloc(PAGE_SIZE, &buf_pa)) == NULL) {
		printf("SWEET MSS: no SCM buffer\n");
		return false;
	}
	if (nsrc == 0 || nsrc > 3 || ndst == 0 || ndst > 3) {
		return false;
	}
	bzero(buf, PAGE_SIZE);
	for (unsigned k = 0; k < nsrc; k++) {
		*(volatile uint32_t *)(buf + 4 * k) = src[k];
	}
	*(volatile uint64_t *)(buf + 64) = pa;
	*(volatile uint64_t *)(buf + 72) = size;
	for (unsigned k = 0; k < ndst; k++) {
		*(volatile uint32_t *)(buf + 128 + 24 * k) = dst[k];
		*(volatile uint32_t *)(buf + 132 + 24 * k) = perm[k];
	}
	uint64_t *ext = (uint64_t *)(buf + 256);
	ext[0] = 4 * nsrc;              /* args[3] = src size */
	ext[1] = buf_pa + 128;          /* args[4] = dest */
	ext[2] = 24 * ndst;             /* args[5] = dest size */
	ext[3] = 0;                     /* args[6] */
	__asm__ volatile ("dsb sy" ::: "memory");
	const struct ms_scm in = { { 0x42000c16ull, 0x1117, buf_pa + 64, 16, buf_pa, buf_pa + 256, 0 } };
	struct ms_scm out;
	if (nsrc == 1 && ndst == 1) {
		printf("SWEET MSS: hyp-assign %s %#llx+%#llx vmid %u -> %u perm %u\n", what, pa, size, src[0],
		    dst[0], perm[0]);
	} else {
		char from[24], to[64];
		uint32_t fl = 0, tl = 0;
		for (unsigned k = 0; k < nsrc; k++) {
			fl += (uint32_t)snprintf(from + fl, sizeof(from) - fl, "%s%u", k ? "+" : "", src[k]);
		}
		for (unsigned k = 0; k < ndst; k++) {
			tl += (uint32_t)snprintf(to + tl, sizeof(to) - tl, "%s%u perm %u", k ? " + " : "", dst[k], perm[k]);
		}
		printf("SWEET MSS: hyp-assign %s %#llx+%#llx vmid %s -> %s\n", what, pa, size, from, to);
	}
	sweet_log_sync();
	bool done = ms_scm_call(&in, &out);
	printf("SWEET MSS: hyp-assign %s: completed=%d status=%d result=%d\n", what, done, (int32_t)out.a[0],
	    (int32_t)out.a[1]);
	sweet_log_sync();
	return done && (int32_t)out.a[0] == 0 && (int32_t)out.a[1] == 0;
}

static bool
ms_assign(const char *what, uint64_t pa, uint64_t size, uint32_t src_vmid, uint32_t dst_vmid, uint32_t perm)
{
	return ms_assign_list(what, pa, size, &src_vmid, 1, &dst_vmid, &perm, 1);
}

/*
 * q6v5_xfer_mem_ownership(): local = HLOS RWX, remote = MSS_MSA RW; the sources are the current owners in
 * ascending VMID order (qcom_scm_assign_mem walks the bitmask), the size is rounded up to 4 KiB.
 */
static bool
ms_xfer(const char *what, uint64_t pa, uint64_t size, uint32_t *cur, bool local, bool remote)
{
	if (local == ((*cur & VMBIT(SCM_VMID_HLOS)) != 0) && remote == ((*cur & VMBIT(SCM_VMID_MSS_MSA)) != 0)) {
		return true;
	}
	uint32_t src[2], dst[2], perm[2];
	unsigned nsrc = 0, ndst = 0;
	for (uint32_t v = 0; v < 32 && nsrc < 2; v++) {
		if (*cur & VMBIT(v)) {
			src[nsrc++] = v;
		}
	}
	if (local) {
		dst[ndst] = SCM_VMID_HLOS;
		perm[ndst++] = SCM_PERM_RWX;
	}
	if (remote) {
		dst[ndst] = SCM_VMID_MSS_MSA;
		perm[ndst++] = SCM_PERM_RW;
	}
	if (!ms_assign_list(what, pa, (size + 0xfffull) & ~0xfffull, src, nsrc, dst, perm, ndst)) {
		return false;
	}
	*cur = (local ? VMBIT(SCM_VMID_HLOS) : 0) | (remote ? VMBIT(SCM_VMID_MSS_MSA) : 0);
	return true;
}

/* ---- AOSS QMP (qcom_aoss.c): link + channel handshake, 64-byte messages */
static void
ms_qmp_kick(void)
{
	wl_wr(ms.ipc, 12, 1u << 0);
}

static bool
ms_qmp_wait(uint32_t off, uint32_t want, unsigned ms_timeout)
{
	for (unsigned i = 0; i < ms_timeout; i++) {
		if (wl_rd(ms.qmp, off) == want) {
			return true;
		}
		wl_sleep(1);
	}
	return false;
}

static bool
ms_qmp_open(void)
{
	uint32_t magic = wl_rd(ms.qmp, 0x0), version = wl_rd(ms.qmp, 0x4);
	ms.qmp_off = wl_rd(ms.qmp, 0x38);
	ms.qmp_size = wl_rd(ms.qmp, 0x34);
	printf("SWEET MSS: QMP magic %#x version %u mcore mailbox %#x+%#x\n", magic, version, ms.qmp_off,
	    ms.qmp_size);
	sweet_log_sync();
	if (magic != 0x4d41494cu || version != 1 || ms.qmp_size < 68 || ms.qmp_off + ms.qmp_size > 0x400) {
		return false;
	}
	wl_wr(ms.qmp, 0x10, wl_rd(ms.qmp, 0x0c));       /* ack ucore link state */
	wl_wr(ms.qmp, 0x24, 0xffffu);                   /* mcore link up */
	ms_qmp_kick();
	if (!ms_qmp_wait(0x28, 0xffffu, 1000)) {        /* ucore acks our link */
		printf("SWEET MSS: QMP link not acked\n");
		goto close_link;
	}
	wl_wr(ms.qmp, 0x2c, 0xffffu);                   /* mcore channel up */
	ms_qmp_kick();
	if (!ms_qmp_wait(0x14, 0xffffu, 1000)) {        /* ucore channel up */
		printf("SWEET MSS: QMP ucore channel not up\n");
		goto close;
	}
	wl_wr(ms.qmp, 0x18, 0xffffu);                   /* ack ucore channel */
	ms_qmp_kick();
	if (!ms_qmp_wait(0x30, 0xffffu, 1000)) {        /* ucore acks our channel */
		printf("SWEET MSS: QMP channel not acked\n");
		goto close;
	}
	ms.qmp_open = true;
	return true;
close:
	wl_wr(ms.qmp, 0x2c, 0xffff0000u);
close_link:
	wl_wr(ms.qmp, 0x24, 0xffff0000u);
	ms_qmp_kick();
	return false;
}

static bool
ms_qmp_send(const char *msg)
{
	uint32_t words[16] = { 0 };
	strlcpy((char *)words, msg, sizeof(words));
	for (unsigned i = 0; i < 16; i++) {             /* the message RAM only takes 32-bit accesses */
		wl_wr(ms.qmp, ms.qmp_off + 4 + 4 * i, words[i]);
	}
	wl_wr(ms.qmp, ms.qmp_off, sizeof(words));
	(void)wl_rd(ms.qmp, ms.qmp_off);
	ms_qmp_kick();
	bool ok = ms_qmp_wait(ms.qmp_off, 0, 1000);     /* AOP clears the length when consumed */
	if (!ok) {
		wl_wr(ms.qmp, ms.qmp_off, 0);
	}
	printf("SWEET MSS: QMP \"%s\" %s\n", msg, ok ? "consumed" : "NOT consumed");
	return ok;
}

/* ---- clocks, resets, AXI halt */
static bool
ms_branch(uint32_t off, bool on, bool voted)
{
	uint32_t v = wl_rd(wl.gcc, off);
	wl_wr(wl.gcc, off, on ? (v | 1u) : (v & ~1u));
	if (!on || voted) {             /* BRANCH_VOTED: the off bit follows the remote vote */
		return true;
	}
	for (unsigned i = 0; i < 200; i++) {
		if (!(wl_rd(wl.gcc, off) & (1u << 31))) {
			return true;
		}
		delay(1);
	}
	printf("SWEET MSS: GCC branch %#x did not turn on (%#x)\n", off, wl_rd(wl.gcc, off));
	return false;
}

static void
ms_pdc(bool assert_)
{
	uint32_t v = wl_rd(ms.pdc, MSS_PDC_SYNC_RESET);
	wl_wr(ms.pdc, MSS_PDC_SYNC_RESET, assert_ ? (v | MSS_PDC_MODEM_BIT) : (v & ~MSS_PDC_MODEM_BIT));
}

static void
ms_aoss_pulse(void)
{
	wl_wr(ms.aoss, 0, 1);
	delay(300);
	wl_wr(ms.aoss, 0, 0);
	delay(300);
}

/* q6v5_reset_deassert(), has_alt_reset */
static void
ms_reset_deassert(void)
{
	ms_pdc(true);
	wl_wr(ms.rmb, RMB_MBA_ALT_RESET, 1);
	ms_aoss_pulse();
	wl_wr(ms.rmb, RMB_MBA_ALT_RESET, 0);
	ms_pdc(false);
}

/* q6v5_reset_assert(), has_alt_reset */
static void
ms_reset_assert(void)
{
	ms_pdc(true);
	ms_aoss_pulse();
	ms_pdc(false);
}

static void
ms_halt_axi(const char *name, uint32_t off)
{
	if (wl_rd(ms.halt, off + 8)) {          /* AXI_IDLE */
		printf("SWEET MSS: AXI %s already idle\n", name);
		return;
	}
	wl_wr(ms.halt, off + 0, 1);             /* AXI_HALTREQ */
	unsigned i;
	for (i = 0; i < 100 && !wl_rd(ms.halt, off + 4); i++) {
		wl_sleep(1);
	}
	printf("SWEET MSS: AXI %s halt ack %u idle %u\n", name, wl_rd(ms.halt, off + 4), wl_rd(ms.halt, off + 8));
	wl_wr(ms.halt, off + 0, 0);
}

static bool
ms_poll(vm_offset_t base, uint32_t off, uint32_t mask, unsigned us)
{
	for (unsigned i = 0; i < us; i += 10) {
		if (wl_rd(base, off) & mask) {
			return true;
		}
		delay(10);
	}
	return false;
}

/* read mba.mbn from the phone's own modem partition */
static void *
ms_read_mba(uint32_t *len)
{
	static struct wl_fat fat;
	uint32_t cl, size;
	if (fat_mount(&fat, "modem") || fat_open(&fat, "image/mba.mbn", &cl, &size)) {
		printf("SWEET MSS: modem:image/mba.mbn not readable\n");
		return NULL;
	}
	if (size == 0 || size > 0x100000u) {    /* "MBA is restricted to a maximum size of 1M" */
		printf("SWEET MSS: mba.mbn size %u not accepted\n", size);
		return NULL;
	}
	void *buf = kalloc_data(size, Z_WAITOK | Z_ZERO);
	if (buf && fat_read_chain(&fat, cl, 0, buf, size)) {
		kfree_data(buf, size);
		buf = NULL;
	}
	if (buf) {
		*len = size;
	}
	return buf;
}

static void
ms_teardown(void)
{
	/* q6v5_mba_reclaim() order: halt the AXI ports, hold the Q6 in reset, clocks off, then reclaim */
	printf("SWEET MSS: teardown\n");
	if (ms.mpss_running && ms.smp2p_out) {
		/* qcom_q6v5_request_stop(): "stop" = bit 0 of master-kernel, wait stop-ack (slave-kernel bit 3), 5 s */
		uint32_t v = ms.smp2p_out + 20 + 16, in = 0;
		unsigned t;
		wl_wr(wl.smem, v, smem_u32(v) | 1u);
		ms_smp2p_kick();
		for (t = 0; t < 5000; t += 10) {
			if (ms_smp2p_in("slave-kernel", &in) && (in & (1u << 3))) {
				break;
			}
			wl_sleep(10);
		}
		printf("SWEET MSS: stop request: %s after %u ms (slave-kernel %#x)\n", t < 5000 ? "stop-ack" : "timed out", t, in);
		wl_wr(wl.smem, v, smem_u32(v) & ~1u);
		ms_smp2p_kick();
		sweet_log_sync();
	}
	if (ms.reset_out) {
		ms_halt_axi("q6", 0x0000);
		ms_halt_axi("modem", 0x2000);
		ms_halt_axi("nc", 0x1000);
		ms_reset_assert();
	}
	if (ms.memnoc) {
		ms_branch(0x8a154, false, true);
	}
	if (ms.snoc) {
		ms_branch(0x8a150, false, false);
	}
	if (ms.mnoc_set) {
		ms_branch(0x8a004, false, true);
	}
	if (ms.vote_set) {
		wl_wr(wl.gcc, 0x52004, wl_rd(wl.gcc, 0x52004) & ~ms.vote_set);
	}
	if (ms.mba_assigned &&
	    ms_assign("mba back", MSS_MBA_PA, MSS_MBA_SIZE, SCM_VMID_MSS_MSA, SCM_VMID_HLOS, SCM_PERM_RWX)) {
		ms.mba_assigned = false;
	}
	ms_ipc_teardown();
	if (ms.mpss_loading && ms.mpss_perm != VMBIT(SCM_VMID_HLOS)) {
		/* Linux reclaims the MPSS only once an MBA runs again ("on secure devices ... only after MBA is
		 * loaded", q6v5_mpss_load): after a load it stays with the modem until the next reboot */
		printf("SWEET MSS: MPSS carve-out left as it is after the load (owners %#x) until the next reboot\n",
		    ms.mpss_perm);
	} else {
		(void)ms_xfer("mpss back", MSS_MPSS_PA, MSS_MPSS_SIZE, &ms.mpss_perm, true, false);
	}
	if (ms.mba_assigned || ms.mpss_perm != VMBIT(SCM_VMID_HLOS)) {
		printf("SWEET MSS: a carve-out is still owned by the modem (never touch it from the kernel)\n");
	}
	for (int i = 2; i >= 0; i--) {
		if (ms.arc[i]) {
			(void)sweet_rpmh_arc_vote(ms_arc_res[i], false);
		}
	}
	if (ms.qmp_open) {
		(void)ms_qmp_send("{class: image, res: load_state, name: modem, val: off}");
	}
	if (ms.smp2p_out) {
		/* smp2p unwind: out->valid_entries = 0 */
		wl_wr(wl.smem, ms.smp2p_out + 12, SMP2P_MAX_ENTRY);
	}
	printf("SWEET MSS: teardown done\n");
	sweet_log_sync();
}

/*
 * ---- P4: MPSS load and boot (docs/WIFI_IOS26.md 5.7), from "MBA alive", sweetmpss=1 only.
 * Linux v6.6 qcom_q6v5_mss.c q6v5_mpss_load() / q6v5_mpss_init_image(), mdt_loader.c
 * qcom_mdt_read_metadata(), then the "ready" bit of the modem's SMP2P entry (qcom_q6v5_wait_for_start)
 * polled from SMEM, since nothing here takes the SMP2P interrupt.
 */
static struct wl_fat ms_fat;
static uint8_t *ms_mdt, *ms_meta;
static uint32_t ms_mdt_len, ms_meta_len;

static int32_t
ms_rmb_wait(int32_t want, unsigned max_ms, unsigned *waited)
{
	/* q6v5_rmb_mba_wait(): a negative status is an error, 0 = still working */
	int32_t v = 0;
	unsigned i;
	for (i = 0; i < max_ms; i++) {
		v = (int32_t)wl_rd(ms.rmb, RMB_MBA_STATUS);
		if (v < 0 || v == want) {
			break;
		}
		wl_sleep(1);
	}
	*waited = i;
	return v;
}

static uint64_t
ms_now_ms(void)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
ms_phdr(uint32_t i, struct elf32_phdr *ph)
{
	struct elf32_ehdr eh;
	memcpy(&eh, ms_mdt, sizeof(eh));
	memcpy(ph, ms_mdt + eh.e_phoff + (uint64_t)i * sizeof(*ph), sizeof(*ph));
}

/* q6v5_phdr_valid() */
static bool
ms_phdr_valid(const struct elf32_phdr *ph)
{
	return ph->p_type == 1 && (ph->p_flags & MDT_TYPE_MASK) != MDT_TYPE_HASH && ph->p_memsz != 0;
}

/* modem.bNN for program header i (Linux replaces the "mdt" suffix with "bNN") */
static int
ms_seg_open(uint32_t i, uint32_t *cl, uint32_t *size, char path[24])
{
	snprintf(path, 24, "image/modem.b%02u", i);
	return fat_open(&ms_fat, path, cl, size);
}

/* step 9: modem.mdt and its metadata (qcom_mdt_read_metadata) */
static bool
ms_mdt_prepare(void)
{
	uint32_t cl, size;
	if (fat_mount(&ms_fat, "modem") || fat_open(&ms_fat, "image/modem.mdt", &cl, &size)) {
		printf("SWEET MSS: modem:image/modem.mdt not readable\n");
		return false;
	}
	if (size < sizeof(struct elf32_ehdr) || size > MSS_MDATA_MAX) {
		printf("SWEET MSS: modem.mdt size %u not accepted\n", size);
		return false;
	}
	ms_mdt = kalloc_data(size, Z_WAITOK | Z_ZERO);
	ms_mdt_len = size;
	if (ms_mdt == NULL || fat_read_chain(&ms_fat, cl, 0, ms_mdt, size)) {
		printf("SWEET MSS: modem.mdt read failed\n");
		return false;
	}
	struct elf32_ehdr eh;
	memcpy(&eh, ms_mdt, sizeof(eh));
	if (memcmp(eh.e_ident, "\x7f" "ELF", 4) != 0 || eh.e_ident[4] != 1 || eh.e_phentsize != sizeof(struct elf32_phdr) ||
	    eh.e_phnum < 2 || (uint64_t)eh.e_phoff + (uint64_t)eh.e_phnum * sizeof(struct elf32_phdr) > size) {
		printf("SWEET MSS: modem.mdt is not a 32-bit ELF with program headers\n");
		return false;
	}
	struct elf32_phdr ph0, hp;
	ms_phdr(0, &ph0);
	if (ph0.p_type == 1) {
		printf("SWEET MSS: modem.mdt program header 0 is loadable (no ELF header segment)\n");
		return false;
	}
	uint32_t h;
	for (h = 1; h < eh.e_phnum; h++) {
		ms_phdr(h, &hp);
		if ((hp.p_flags & MDT_TYPE_MASK) == MDT_TYPE_HASH) {
			break;
		}
	}
	if (h == eh.e_phnum) {
		printf("SWEET MSS: no hash segment in modem.mdt\n");
		return false;
	}
	uint32_t ehdr_size = ph0.p_filesz, hash_size = hp.p_filesz;
	if (ehdr_size > size || hash_size == 0 || (uint64_t)ehdr_size + hash_size > MSS_MDATA_MAX) {
		printf("SWEET MSS: metadata %u + %u bytes not accepted\n", ehdr_size, hash_size);
		return false;
	}
	ms_meta_len = ehdr_size + hash_size;
	ms_meta = kalloc_data(ms_meta_len, Z_WAITOK | Z_ZERO);
	if (ms_meta == NULL) {
		return false;
	}
	memcpy(ms_meta, ms_mdt, ehdr_size);
	const char *from;
	if (ehdr_size + hash_size == size) {
		memcpy(ms_meta + ehdr_size, ms_mdt + ehdr_size, hash_size);
		from = "packed after the ELF header";
	} else if ((uint64_t)hp.p_offset + hash_size <= size) {
		memcpy(ms_meta + ehdr_size, ms_mdt + hp.p_offset, hash_size);
		from = "its own segment inside modem.mdt";
	} else {
		char path[24];
		uint32_t scl, ssize;
		if (ms_seg_open(h, &scl, &ssize, path) || ssize != hash_size ||
		    fat_read_chain(&ms_fat, scl, 0, ms_meta + ehdr_size, hash_size)) {
			printf("SWEET MSS: hash segment %u: %s missing or truncated\n", h, path);
			return false;
		}
		from = "its own .bNN file";
	}
	printf("SWEET MSS: modem.mdt %u bytes, %u program headers, hash ph%u: metadata %u + %u = %u bytes (hash %s)\n",
	    size, eh.e_phnum, h, ehdr_size, hash_size, ms_meta_len, from);
	return true;
}

/* step 10: metadata authentication (q6v5_mpss_init_image) */
static bool
ms_mdata_auth(void)
{
	uint32_t perm = VMBIT(SCM_VMID_HLOS);
	vm_offset_t va = ml_io_map_unmappable(MSS_MDATA_PA, MSS_MDATA_MAX, VM_WIMG_WCOMB);
	if (!va) {
		printf("SWEET MSS: metadata slice mapping failed\n");
		return false;
	}
	memcpy((void *)va, ms_meta, ms_meta_len);
	__asm__ volatile ("dsb sy" ::: "memory");
	ml_io_unmap(va, MSS_MDATA_MAX);         /* no kernel mapping while the modem owns it */
	if (!ms_xfer("metadata", MSS_MDATA_PA, ms_meta_len, &perm, false, true)) {
		return false;
	}
	wl_wr(ms.rmb, RMB_PMI_META_DATA, (uint32_t)MSS_MDATA_PA);
	wl_wr(ms.rmb, RMB_MBA_COMMAND, RMB_CMD_META_DATA_READY);
	unsigned t;
	int32_t st = ms_rmb_wait(RMB_MBA_META_DATA_AUTH_SUCCESS, 1000, &t);
	printf("SWEET MSS: metadata at %#llx: MBA status %d after %u ms (3 = header authenticated)\n", MSS_MDATA_PA, st, t);
	sweet_log_sync();
	if (!ms_xfer("metadata back", MSS_MDATA_PA, ms_meta_len, &perm, true, false)) {
		printf("SWEET MSS: metadata slice NOT reclaimed: it stays with the modem until the next reboot\n");
	}
	return st == RMB_MBA_META_DATA_AUTH_SUCCESS;
}

static void
ms_zero_nc(volatile uint8_t *p, uint64_t n)
{
	while (n && ((uintptr_t)p & 7)) {
		*p++ = 0;
		n--;
	}
	volatile uint64_t *q = (volatile uint64_t *)(uintptr_t)p;
	for (; n >= 8; n -= 8) {
		*q++ = 0;
	}
	p = (volatile uint8_t *)q;
	while (n--) {
		*p++ = 0;
	}
}

/* step 11: the segments (q6v5_mpss_load's loop), one write-combined window per segment */
static bool
ms_mpss_segments(void)
{
	struct elf32_ehdr eh;
	memcpy(&eh, ms_mdt, sizeof(eh));
	uint32_t min_addr = ~0u;
	bool relocate = false;
	for (uint32_t i = 0; i < eh.e_phnum; i++) {
		struct elf32_phdr ph;
		ms_phdr(i, &ph);
		if (ms_phdr_valid(&ph)) {
			relocate |= (ph.p_flags & MDT_RELOCATABLE) != 0;
			min_addr = MIN(min_addr, ph.p_paddr);
		}
	}
	if (min_addr == ~0u) {
		printf("SWEET MSS: modem.mdt has no loadable segment\n");
		return false;
	}
	/* "the modem memory can be reclaimed only after MBA is loaded", then shared during the copy */
	ms.mpss_loading = true;
	(void)ms_xfer("mpss reclaim", MSS_MPSS_PA, MSS_MPSS_SIZE, &ms.mpss_perm, true, false);
	if (!ms_xfer("mpss share", MSS_MPSS_PA, MSS_MPSS_SIZE, &ms.mpss_perm, true, true)) {
		printf("SWEET MSS: assigning Q6 access to mpss memory failed\n");
		return false;
	}
	uint64_t reloc = relocate ? min_addr : MSS_MPSS_PA;
	const uint32_t chunk_size = 0x100000u;
	uint8_t *chunk = kalloc_data(chunk_size, Z_WAITOK);
	if (chunk == NULL) {
		return false;
	}
	bool ok = false;
	uint32_t total = 0;
	uint64_t t0 = ms_now_ms();
	for (uint32_t i = 0; i < eh.e_phnum; i++) {
		struct elf32_phdr ph;
		ms_phdr(i, &ph);
		if (!ms_phdr_valid(&ph)) {
			continue;
		}
		int64_t off = (int64_t)ph.p_paddr - (int64_t)reloc;
		if (off < 0 || (uint64_t)off + ph.p_memsz > MSS_MPSS_SIZE || ph.p_filesz > ph.p_memsz) {
			printf("SWEET MSS: segment %u paddr %#x memsz %#x filesz %#x outside the carve-out\n", i, ph.p_paddr,
			    ph.p_memsz, ph.p_filesz);
			goto done;
		}
		uint64_t pa = MSS_MPSS_PA + (uint64_t)off;
		uint64_t base = trunc_page_64(pa), len = round_page_64(pa + ph.p_memsz) - base;
		vm_offset_t va = ml_io_map_unmappable(base, len, VM_WIMG_WCOMB);
		if (!va) {
			printf("SWEET MSS: segment %u: mapping %#llx+%#llx failed\n", i, base, len);
			goto done;
		}
		uint8_t *ptr = (uint8_t *)(va + (pa - base));
		char path[24] = "modem.mdt";
		bool seg_ok = true;
		if (ph.p_filesz && ph.p_offset < ms_mdt_len) {
			if ((uint64_t)ph.p_offset + ph.p_filesz > ms_mdt_len) {
				seg_ok = false;
			} else {
				memcpy(ptr, ms_mdt + ph.p_offset, ph.p_filesz);
			}
		} else if (ph.p_filesz) {
			uint32_t scl = 0, ssize = 0;
			if (ms_seg_open(i, &scl, &ssize, path) || ssize != ph.p_filesz) {
				seg_ok = false;
			}
			for (uint32_t o = 0; seg_ok && o < ph.p_filesz; o += chunk_size) {
				uint32_t n = MIN(chunk_size, ph.p_filesz - o);
				if (fat_read_chain(&ms_fat, scl, o, chunk, n)) {
					seg_ok = false;
					break;
				}
				memcpy(ptr + o, chunk, n);
			}
		}
		if (seg_ok && ph.p_memsz > ph.p_filesz) {
			ms_zero_nc(ptr + ph.p_filesz, ph.p_memsz - ph.p_filesz);
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		ml_io_unmap(va, len);
		if (!seg_ok) {
			printf("SWEET MSS: failed to load segment %u from %s (missing or truncated)\n", i, path);
			goto done;
		}
		total += ph.p_memsz;
		if (wl_rd(ms.rmb, RMB_PMI_CODE_LENGTH) == 0) {
			wl_wr(ms.rmb, RMB_PMI_CODE_START, relocate ? (uint32_t)MSS_MPSS_PA : min_addr);
			wl_wr(ms.rmb, RMB_MBA_COMMAND, RMB_CMD_LOAD_READY);
		}
		wl_wr(ms.rmb, RMB_PMI_CODE_LENGTH, total);
		int32_t st = (int32_t)wl_rd(ms.rmb, RMB_MBA_STATUS);
		printf("SWEET MSS: segment %u %s paddr %#x file %#x mem %#x: code length %#x, MBA status %d (%llu ms)\n", i,
		    path, ph.p_paddr, ph.p_filesz, ph.p_memsz, total, st, ms_now_ms() - t0);
		sweet_log_sync();
		if (st < 0) {
			printf("SWEET MSS: MPSS authentication failed: %d\n", st);
			goto done;
		}
	}
	ok = true;
done:
	kfree_data(chunk, chunk_size);
	return ok;
}

/* the private SMEM partition of hosts a<->b (either order, Linux smem_ptable / smem_partition_header) */
static bool
ms_smem_part(uint32_t a, uint32_t b, uint32_t *off, uint32_t *psize)
{
	uint32_t top = WL_SMEM_SIZE - 0x1000;
	if (smem_u32(top) != 0x434f5424u) {
		return false;
	}
	uint32_t n = MIN(smem_u32(top + 8), 32u);
	for (uint32_t k = 0; k < n; k++) {
		uint32_t e = top + 32 + k * 48;
		uint32_t offset = smem_u32(e), size = smem_u32(e + 4), hosts = smem_u32(e + 12);
		uint32_t h0 = hosts & 0xffff, h1 = hosts >> 16;
		if (!offset || !size || !((h0 == a && h1 == b) || (h0 == b && h1 == a))) {
			continue;
		}
		if ((uint64_t)offset + size > WL_SMEM_SIZE || smem_u32(offset) != 0x54525024u) {
			return false;
		}
		*off = offset;
		*psize = size;
		return true;
	}
	return false;
}

/* the data of an SMEM item in the private partition of hosts a<->b, 0 if absent */
static uint32_t
ms_smem_item(uint32_t a, uint32_t b, uint32_t item, uint32_t *size)
{
	uint32_t offset, psize;
	if (!ms_smem_part(a, b, &offset, &psize)) {
		return 0;
	}
	uint32_t free_u = MIN(smem_u32(offset + 12), psize), pos = offset + 32;
	for (unsigned guard = 0; pos + 16 <= offset + free_u && guard < 512; guard++) {
		uint32_t w0 = smem_u32(pos), sz = smem_u32(pos + 4), w2 = smem_u32(pos + 8);
		if ((w0 & 0xffff) != 0xa5a5 || sz > psize) {
			return 0;
		}
		if ((w0 >> 16) == item) {
			*size = sz - (w2 & 0xffff);
			return pos + 16 + (w2 >> 16);
		}
		pos += 16 + (w2 >> 16) + sz;
	}
	return 0;
}

/* SMEM hwspinlock: TCSR mutex 3 (qcom_hwspinlock.c, stride 0x1000, owner id 1 = apps), 1 s like Linux */
static bool
ms_smem_lock(void)
{
	const uint32_t r = WL_SMEM_HWLOCK * 0x1000;
	for (unsigned i = 0; i < 1000; i++) {
		wl_wr(wl.mutex, r, 1);
		if (wl_rd(wl.mutex, r) == 1) {
			return true;
		}
		delay(1000);
	}
	printf("SWEET MSS: SMEM hwlock %u busy (owner %#x)\n", WL_SMEM_HWLOCK, wl_rd(wl.mutex, r));
	return false;
}

static void
ms_smem_unlock(void)
{
	const uint32_t r = WL_SMEM_HWLOCK * 0x1000;
	if (wl_rd(wl.mutex, r) == 1) {
		wl_wr(wl.mutex, r, 0);
	} else {
		printf("SWEET MSS: SMEM hwlock not owned by us (owner %#x)\n", wl_rd(wl.mutex, r));
	}
}

/*
 * qcom_smem_alloc() for the apps<->modem partition (qcom_smem_alloc_private): under the hwlock, walk the
 * uncached list; an existing item is reused (-EEXIST), else a new entry {canary 0xa5a5, item, size
 * aligned to 8, padding_data, padding_hdr 0} goes at offset_free_uncached, which then advances.
 * Returns the data offset in SMEM, 0 on failure. This is the first write into shared SMEM.
 */
static uint32_t
ms_smem_alloc(uint32_t item, uint32_t size)
{
	uint32_t off, psize, data = 0, free_u = 0, free_c = 0, pos = 0, have = 0;
	enum { A_BAD, A_EXISTS, A_SMALL, A_NEW, A_FULL } res = A_BAD;
	if (!ms_smem_part(0, 1, &off, &psize)) {
		printf("SWEET MSS: no apps<->modem SMEM partition\n");
		return 0;
	}
	if (!ms_smem_lock()) {
		return 0;
	}
	/* nothing in here prints: the modem spins on the same hwlock while we hold it */
	free_u = smem_u32(off + 12);
	free_c = smem_u32(off + 16);
	pos = off + 32;
	if (free_u > psize || free_c > psize || free_u > free_c || free_u < 32) {
		goto out;
	}
	while (pos < off + free_u) {
		uint32_t w0 = smem_u32(pos), sz = smem_u32(pos + 4), w2 = smem_u32(pos + 8);
		if ((w0 & 0xffff) != 0xa5a5 || sz > psize) {
			goto out;
		}
		if ((w0 >> 16) == item) {
			have = sz - (w2 & 0xffff);
			if (have >= size) {
				data = pos + 16 + (w2 >> 16);
				res = A_EXISTS;
			} else {
				res = A_SMALL;
			}
			goto out;
		}
		pos += 16 + (w2 >> 16) + sz;
	}
	if (pos != off + free_u) {
		goto out;               /* the list does not end at offset_free_uncached */
	}
	uint32_t asize = (size + 7u) & ~7u;
	if (pos + 16 + asize > off + free_c) {
		res = A_FULL;
		goto out;
	}
	wl_wr(wl.smem, pos, 0xa5a5u | (item << 16));
	wl_wr(wl.smem, pos + 4, asize);
	wl_wr(wl.smem, pos + 8, asize - size);  /* padding_data, padding_hdr 0 */
	wl_wr(wl.smem, pos + 12, 0);
	wl_wr(wl.smem, off + 12, free_u + 16 + asize);  /* after the header (wl_wr: dmb before, dsb after) */
	data = pos + 16;
	res = A_NEW;
out:
	ms_smem_unlock();
	switch (res) {
	case A_NEW:
		printf("SWEET MSS: SMEM item %u allocated at +%#x (%u bytes), free-uncached %#x -> %#x\n", item, data,
		    size, free_u, free_u + 16 + ((size + 7u) & ~7u));
		break;
	case A_EXISTS:
		printf("SWEET MSS: SMEM item %u exists at +%#x (%u bytes, reused)\n", item, data, have);
		break;
	case A_SMALL:
		printf("SWEET MSS: SMEM item %u exists but has only %u bytes\n", item, have);
		break;
	case A_FULL:
		printf("SWEET MSS: SMEM partition out of memory\n");
		break;
	case A_BAD:
		printf("SWEET MSS: apps<->modem partition not sane (free %#x/%#x size %#x, walk ended at +%#x)\n",
		    free_u, free_c, psize, pos - off);
		break;
	}
	return data;
}

/* qcom_smp2p_kick(): apcs ipc doorbell, sdm845 apss_shared +12, channel 14 for the modem */
static void
ms_smp2p_kick(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	wl_wr(ms.ipc, 12, 1u << MPSS_SMP2P_DOORBELL);
}

static void
ms_smp2p_add_entry(uint32_t d, const char *name)
{
	uint32_t valid = smem_u32(d + 12) >> 16;
	char buf[16];
	memset(buf, 0, sizeof(buf));
	strlcpy(buf, name, sizeof(buf));
	for (uint32_t c = 0; c < 16; c += 4) {
		uint32_t w;
		memcpy(&w, buf + c, 4);
		wl_wr(wl.smem, d + 20 + valid * 20 + c, w);
	}
	wl_wr(wl.smem, d + 20 + valid * 20 + 16, 0);
	wl_wr(wl.smem, d + 12, SMP2P_MAX_ENTRY | ((valid + 1) << 16));
}

/*
 * qcom_smp2p_alloc_outbound_item() + the outbound entries of the sdm845 smp2p-mpss node in DT order
 * ("master-kernel": bit 0 = stop; "ipa"), with Linux's two kicks.
 */
static bool
ms_smp2p_out_setup(void)
{
	if (!wl.mutex) {
		wl.mutex = ml_io_map(WL_MUTEX_PA, 0x4000);
	}
	uint32_t d = ms_smem_alloc(MPSS_SMP2P_OUT_ITEM, SMP2P_ITEM_SIZE);
	if (!d) {
		return false;
	}
	for (uint32_t k = 0; k < SMP2P_ITEM_SIZE; k += 4) {
		wl_wr(wl.smem, d + k, 0);
	}
	wl_wr(wl.smem, d + 0, SMP2P_MAGIC);
	wl_wr(wl.smem, d + 4, SMP2P_FEATURE_SSR_ACK << 8);     /* version 0 until the header is complete */
	wl_wr(wl.smem, d + 8, 0u | (1u << 16));                 /* local pid 0, remote pid 1 */
	wl_wr(wl.smem, d + 12, SMP2P_MAX_ENTRY);                /* total 16, valid 0 */
	wl_wr(wl.smem, d + 4, (SMP2P_FEATURE_SSR_ACK << 8) | 1u);
	ms_smp2p_kick();
	ms_smp2p_add_entry(d, "master-kernel");
	ms_smp2p_add_entry(d, "ipa");
	ms_smp2p_kick();
	ms.smp2p_out = d;
	printf("SWEET MSS: smp2p item %u ready at +%#x: version 1, pid 0->1, entries master-kernel + ipa, doorbell bit %u\n",
	    MPSS_SMP2P_OUT_ITEM, d, MPSS_SMP2P_DOORBELL);
	return true;
}

static void
ms_crash_reason(void)
{
	/* qcom_smem_get(QCOM_SMEM_HOST_ANY, ...): the global partition */
	uint32_t sz = 0, it = ms_smem_item(0xfffe, 0xfffe, MPSS_CRASH_REASON_ITEM, &sz);
	if (!it || !sz) {
		printf("SWEET MSS: no crash reason in SMEM (item %u)\n", MPSS_CRASH_REASON_ITEM);
		return;
	}
	char msg[129];
	uint32_t n = MIN(sz, 128u);
	for (uint32_t k = 0; k < n; k += 4) {
		uint32_t w = smem_u32(it + k);
		memcpy(msg + k, &w, MIN(4u, n - k));
	}
	msg[n] = 0;
	printf("SWEET MSS: modem crash reason: \"%s\"\n", msg);
}

/* value of a named entry of the modem's SMP2P item (435) */
static bool
ms_smp2p_in(const char *want, uint32_t *val)
{
	uint32_t sz = 0, it = ms_smem_item(0, 1, MPSS_SMP2P_IN_ITEM, &sz);
	if (!it || sz < 20 || smem_u32(it) != SMP2P_MAGIC) {
		return false;
	}
	uint32_t valid = MIN(smem_u32(it + 12) >> 16, SMP2P_MAX_ENTRY);
	for (uint32_t k = 0; k < valid && 20 + (k + 1) * 20 <= sz; k++) {
		char name[17];
		for (uint32_t c = 0; c < 16; c += 4) {
			uint32_t w = smem_u32(it + 20 + k * 20 + c);
			memcpy(name + c, &w, 4);
		}
		name[16] = 0;
		if (strcmp(name, want) == 0) {
			*val = smem_u32(it + 20 + k * 20 + 16);
			return true;
		}
	}
	return false;
}

/* qcom_smp2p_negotiate() and qcom_smp2p_check_ssr()/do_ssr_ack(), run on every poll instead of the interrupt */
static void
ms_smp2p_service(uint32_t it)
{
	if (!ms.smp2p_out) {
		return;
	}
	uint32_t in1 = smem_u32(it + 4), out1 = smem_u32(ms.smp2p_out + 4);
	if (!ms.smp2p_nego && (in1 & 0xff) == (out1 & 0xff)) {
		uint32_t feat = (out1 >> 8) & (in1 >> 8);
		wl_wr(wl.smem, ms.smp2p_out + 4, (feat << 8) | (out1 & 0xff));
		ms.smp2p_nego = true;
		printf("SWEET MSS: smp2p negotiated: version %u, features %#x\n", out1 & 0xff, feat);
	}
	if (ms.smp2p_nego && ((smem_u32(ms.smp2p_out + 4) >> 8) & SMP2P_FEATURE_SSR_ACK)) {
		bool restart = (smem_u32(it + 16) & 1u) != 0;  /* SMP2P_FLAGS_RESTART_DONE_BIT */
		if (restart != ms.ssr_ack) {
			ms.ssr_ack = !ms.ssr_ack;
			uint32_t f = smem_u32(ms.smp2p_out + 16) & ~2u;
			wl_wr(wl.smem, ms.smp2p_out + 16, f | (ms.ssr_ack ? 2u : 0));
			ms_smp2p_kick();
			printf("SWEET MSS: smp2p restart-done %d acknowledged\n", restart);
		}
	}
}

/*
 * step 14: watch the modem's SMP2P item for hold_s seconds (struct smp2p_smem_item: magic "$SMP",
 * version, features, local/remote pid, total/valid entries, flags, then {char name[16]; u32 value}
 * entries); our outbound item (428) is set up in step 9 and negotiated here. sdm845 mss: "fatal" = bit 0, "ready" = 1, "handover" = 2, "stop-ack" = 3 of "slave-kernel".
 */
static struct {
	uint32_t last[8];
	bool seen, ready, fatal;
	uint64_t t0;
} mw;

/* one poll of the modem's SMP2P item: prints every entry change, sets mw.ready / mw.fatal */
static void
ms_mpss_poll(void)
{
	uint32_t sz = 0, it = ms_smem_item(0, 1, MPSS_SMP2P_IN_ITEM, &sz);
	if (!it || sz < 20 || smem_u32(it) != 0x504d5324u) {
		return;
	}
	uint32_t w1 = smem_u32(it + 4), pids = smem_u32(it + 8), ents = smem_u32(it + 12);
	if (!mw.seen) {
		printf("SWEET MSS: smp2p item %u at +%#x: version %u features %#x pid %u->%u entries %u/%u (%llu ms)\n",
		    MPSS_SMP2P_IN_ITEM, it, w1 & 0xff, w1 >> 8, pids & 0xffff, pids >> 16, ents >> 16, ents & 0xffff,
		    ms_now_ms() - mw.t0);
		mw.seen = true;
	}
	ms_smp2p_service(it);
	uint32_t valid = MIN(ents >> 16, 8u);
	for (uint32_t k = 0; k < valid && 20 + (k + 1) * 20 <= sz; k++) {
		uint32_t e = it + 20 + k * 20;
		char name[17];
		for (uint32_t c = 0; c < 16; c += 4) {
			uint32_t w = smem_u32(e + c);
			memcpy(name + c, &w, 4);
		}
		name[16] = 0;
		uint32_t v = smem_u32(e + 16);
		if (v == mw.last[k]) {
			continue;
		}
		mw.last[k] = v;
		printf("SWEET MSS: smp2p in[%u] \"%s\" = %#x (%llu ms)\n", k, name, v, ms_now_ms() - mw.t0);
		if (strcmp(name, "slave-kernel") == 0) {
			if ((v & 2u) && !mw.ready) {
				mw.ready = true;
				printf("SWEET MSS: MPSS READY\n");
			}
			if ((v & 1u) && !mw.fatal) {
				mw.fatal = true;        /* crashed: not running, whatever came before */
				printf("SWEET MSS: MPSS reported a fatal error\n");
				ms_crash_reason();
			}
		}
		sweet_log_sync();
	}
}

/* watch for hold_s seconds, or only until ready when until_ready (qcom_q6v5_wait_for_start) */
static bool
ms_mpss_watch(unsigned hold_s, bool until_ready)
{
	memset(&mw, 0, sizeof(mw));
	memset(mw.last, 0xff, sizeof(mw.last));
	mw.t0 = ms_now_ms();
	for (unsigned t = 0; t < hold_s * 10; t++) {
		ms_mpss_poll();
		if (mw.fatal || (until_ready && mw.ready)) {
			break;
		}
		wl_sleep(100);
	}
	if (!mw.seen) {
		printf("SWEET MSS: smp2p item %u never appeared in %u s\n", MPSS_SMP2P_IN_ITEM, hold_s);
		wl_dump_smem();
	}
	return mw.ready && !mw.fatal;
}

/*
 * ---- W5 (sweetrmtfs=1): rmtfs for the running MPSS, docs/WIFI_IOS26.md 5.12. The modem reaches rmtfs as
 * QMI service 14 over QRTR, which runs on the GLINK channel "IPCRTR" over SMEM, so this is four layers:
 * the rmtfs buffer (rmtfs_mem.c), the GLINK SMEM transport (qcom_glink_smem.c + qcom_glink_native.c),
 * QRTR (af_qrtr.c + ns.c) and the rmtfs server (linux-msm/rmtfs). Everything is polled from the stage-4
 * thread; nothing takes the GLINK/SMP2P interrupts. EFS partitions are only read: writes land in a RAM
 * copy of the partition (rmtfs -o), so the modem reads back what it wrote and storage is never touched.
 */
#define RMTFS_MEM_PA            0xfde01000ull   /* SM7150 sweet rmtfs_mem candidate (mainline); 2 MiB at 0xfde01000 */
/* Alternative: 0xf6301000ull 0x200000u beryllium */ ;
#define RMTFS_MEM_SIZE          0x200000u
#define GLINK_DESC_ITEM         478u            /* SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR */
#define GLINK_TX_ITEM           479u            /* XPRT_FIFO_0: ours */
#define GLINK_RX_ITEM           480u            /* XPRT_FIFO_1: the modem's */
#define GLINK_TX_SIZE           0x4000u
#define GLINK_DOORBELL          12u             /* modem glink-edge mboxes = <&apss_shared 12> */
#define GLINK_FEATURE_REUSE     1u              /* GLINK_FEATURE_INTENT_REUSE */
#define GLINK_LCID              1u              /* our id for IPCRTR (idr_alloc_cyclic from 1) */
#define GLINK_TX_MAX            0x2000u         /* one chunk (SZ_8K) */
#define QRTR_NODE_LOCAL         1u              /* qrtr_local_nid */
#define QRTR_PORT_CTRL          0xfffffffeu
#define QRTR_RMTFS_PORT         0x4000u
#define RMTFS_SERVICE           14u
#define RMTFS_INSTANCE          1u              /* qrtr_publish: instance << 8 | version 1 */
#define PDM_SERVICE             0x40u           /* SERVREG_LOCATOR_SERVICE */
#define PDM_INSTANCE            0x101u          /* qmi_add_server: version 0x101 | instance 0 << 8 */
#define QRTR_PDM_PORT           0x4002u
#define PDM_GET_DOMAIN_LIST     0x21u           /* SERVREG_GET_DOMAIN_LIST_REQ */
#define PDM_PFR                 0x24u           /* SERVREG_LOC_PFR_REQ */
#define PDM_NAME_MAX            64u             /* SERVREG_NAME_LENGTH */
#define PDM_LIST_MAX            32u             /* SERVREG_DOMAIN_LIST_LENGTH */
#define WLFW_SERVICE            0x45u
#define IPC_INTENTS             5u              /* qcom_glink_announce_create default: 5 x SZ_1K */
#define IPC_INTENT_SIZE         1024u
#define IPC_MAX_INTENTS         16u             /* ours */
#define IPC_MAX_RINTENTS        64u             /* the modem's */
#define IPC_TXQ                 32u
#define IPC_PKT_MAX             (32u + 4u + 65464u + 4u)  /* QRTR header + one TFTP block at MAX_BLKSIZE */
#define RMTFS_SECTOR            512u

enum { G_VERSION = 0, G_VERSION_ACK = 1, G_OPEN = 2, G_CLOSE = 3, G_OPEN_ACK = 4, G_INTENT = 5, G_RX_DONE = 6,
       G_RX_INTENT_REQ = 7, G_RX_INTENT_REQ_ACK = 8, G_TX_DATA = 9, G_CLOSE_ACK = 11, G_TX_DATA_CONT = 12,
       G_READ_NOTIF = 13, G_RX_DONE_W_REUSE = 14, G_SIGNALS = 15 };
enum { Q_DATA = 1, Q_HELLO = 2, Q_BYE = 3, Q_NEW_SERVER = 4, Q_DEL_SERVER = 5, Q_DEL_CLIENT = 6, Q_RESUME_TX = 7 };

struct ipc_lintent {
	uint32_t id, size, off;
	uint8_t *buf;
	bool reuse, bad;
};
struct ipc_rintent {
	uint32_t id, size;
	bool valid, used;
};
static const struct {
	const char *path, *part;
} ipc_parts[4] = {
	{ "/boot/modem_fs1", "modemst1" }, { "/boot/modem_fs2", "modemst2" },
	{ "/boot/modem_fsc", "fsc" }, { "/boot/modem_fsg", "fsg" },
};
static struct {
	uint32_t desc, tx, tx_len, rx, rx_len;  /* SMEM offsets; rx 0 until the modem's FIFO exists */
	uint32_t features;
	bool version_acked, bad_rx, closed;
	uint32_t rcid;                  /* the modem's id for IPCRTR, 0 = not opened yet */
	bool open_acked, intents_sent;
	struct ipc_lintent li[IPC_MAX_INTENTS];
	struct ipc_rintent ri[IPC_MAX_RINTENTS];
	struct {
		uint32_t len;
		uint8_t *data;
	} txq[IPC_TXQ];                 /* QRTR packets waiting for a modem intent (kalloc'd copies) */
	unsigned txq_n;
	bool intent_asked;
	uint32_t next_liid;
	uint32_t node;                  /* the modem's QRTR node, learned from its packets */
	bool hello_seen, announced, tftp, pdm, wlfw_seen, wlfw, ce, wmi, scan;
	unsigned pdm_reqs;
	char notes[3072];               /* the stage's key events, printed again at the end (ipc_note) */
	uint32_t notes_len;
	uint64_t open_ms;
	vm_offset_t win;                /* kernel window over the rmtfs buffer */
	uint64_t win_base, win_len;
	uint32_t rmtfs_perm;
	uint8_t *shadow[4];
	uint64_t part_bytes[4];
	unsigned rx_pkts, tx_pkts, reads, writes, iovec_logged;
	uint64_t read_bytes, write_bytes;
} ipc;

/*
 * The USB console drops kernel lines while userspace is busy (boot 42 lost most pd-mapper and service lines), so
 * the key events are also kept here and printed again by ms_ipc_run when the stage ends.
 */
static void ipc_note(const char *fmt, ...) __printflike(1, 2);
static void
ipc_note(const char *fmt, ...)
{
	va_list ap;
	uint32_t room = (uint32_t)sizeof(ipc.notes) - ipc.notes_len;
	if (room < 2) {
		return;
	}
	va_start(ap, fmt);
	int n = vsnprintf(ipc.notes + ipc.notes_len, room, fmt, ap);
	va_end(ap);
	ipc.notes_len += n < 0 ? 0 : MIN((uint32_t)n, room - 1);
}

/* ---- GLINK SMEM pipes: descriptor words tx tail @0, tx head @4, rx tail @8, rx head @12 */
static void
ipc_kick(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	wl_wr(ms.ipc, 12, 1u << GLINK_DOORBELL);
}

static uint32_t
ipc_rx_avail(void)
{
	if (!ipc.rx) {
		uint32_t sz = 0, it = ms_smem_item(0, 1, GLINK_RX_ITEM, &sz);
		if (!it || sz < 64 || (sz & 7)) {
			return 0;
		}
		ipc.rx = it;
		ipc.rx_len = sz;
		printf("SWEET IPC: modem's GLINK FIFO (item %u) at +%#x, %u bytes\n", GLINK_RX_ITEM, it, sz);
	}
	uint32_t head = smem_u32(ipc.desc + 12), tail = smem_u32(ipc.desc + 8);
	if (head >= ipc.rx_len || tail >= ipc.rx_len) {
		return 0;
	}
	return head >= tail ? head - tail : ipc.rx_len - tail + head;
}

/* glink_smem_rx_peek(): byte copy out of the ring through 32-bit device reads */
static void
ipc_rx_peek(uint32_t offset, void *dst, uint32_t count)
{
	uint8_t *d = dst;
	uint32_t pos = smem_u32(ipc.desc + 8) + offset;
	while (count) {
		while (pos >= ipc.rx_len) {
			pos -= ipc.rx_len;
		}
		uint32_t w = smem_u32(ipc.rx + (pos & ~3u)), b = pos & 3u, n = MIN(4u - b, count);
		memcpy(d, (uint8_t *)&w + b, n);
		d += n;
		count -= n;
		pos += n;
	}
}

static void
ipc_rx_advance(uint32_t count)
{
	uint32_t tail = smem_u32(ipc.desc + 8) + count;
	while (tail >= ipc.rx_len) {
		tail -= ipc.rx_len;
	}
	wl_wr(wl.smem, ipc.desc + 8, tail);
}

/* glink_smem_tx_avail(): FIFO_FULL_RESERVE + TX_BLOCKED_CMD_RESERVE = 16 bytes kept free */
static uint32_t
ipc_tx_avail(void)
{
	uint32_t head = smem_u32(ipc.desc + 4), tail = smem_u32(ipc.desc + 0);
	uint32_t avail = tail <= head ? ipc.tx_len - head + tail : tail - head;
	return avail < 16 ? 0 : avail - 16;
}

/* qcom_glink_tx() + glink_smem_tx_write(): header and data back to back, head aligned to 8, then the doorbell */
static bool
ipc_tx(const void *hdr, uint32_t hlen, const void *data, uint32_t dlen)
{
	static uint8_t buf[GLINK_TX_MAX + 64];
	uint32_t tlen = hlen + dlen, total = (tlen + 7u) & ~7u;
	if (total > sizeof(buf) || tlen >= ipc.tx_len) {
		return false;
	}
	for (unsigned i = 0; ipc_tx_avail() < tlen; i++) {
		if (i == 1000) {
			printf("SWEET IPC: GLINK TX FIFO full for 1 s (head %#x tail %#x)\n", smem_u32(ipc.desc + 4),
			    smem_u32(ipc.desc + 0));
			return false;
		}
		wl_sleep(1);
	}
	memcpy(buf, hdr, hlen);
	if (dlen) {
		memcpy(buf + hlen, data, dlen);
	}
	bzero(buf + tlen, total - tlen);
	uint32_t head = smem_u32(ipc.desc + 4);
	for (uint32_t i = 0; i < total; i += 4) {       /* head and the ring size are 8-aligned: no word wraps */
		uint32_t w, p = head + i;
		memcpy(&w, buf + i, 4);
		if (p >= ipc.tx_len) {
			p -= ipc.tx_len;
		}
		wl_wr(wl.smem, ipc.tx + p, w);
	}
	head += total;
	if (head >= ipc.tx_len) {
		head -= ipc.tx_len;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	wl_wr(wl.smem, ipc.desc + 4, head);
	ipc_kick();
	return true;
}

static bool
ipc_tx_cmd(uint16_t cmd, uint16_t p1, uint32_t p2)
{
	uint8_t m[8];
	memcpy(m, &cmd, 2);
	memcpy(m + 2, &p1, 2);
	memcpy(m + 4, &p2, 4);
	return ipc_tx(m, 8, NULL, 0);
}

/* qcom_glink_alloc_intent() + qcom_glink_advertise_intent() */
static bool
ipc_add_intent(uint32_t size, bool reuse)
{
	for (unsigned k = 0; k < IPC_MAX_INTENTS; k++) {
		struct ipc_lintent *in = &ipc.li[k];
		if (in->buf) {
			continue;
		}
		in->buf = kalloc_data(size, Z_WAITOK | Z_ZERO);
		if (!in->buf) {
			return false;
		}
		in->id = ++ipc.next_liid;
		in->size = size;
		in->off = 0;
		in->reuse = reuse;
		uint8_t c[16];
		uint16_t id = G_INTENT, lcid = GLINK_LCID;
		uint32_t one = 1;
		memcpy(c, &id, 2);
		memcpy(c + 2, &lcid, 2);
		memcpy(c + 4, &one, 4);
		memcpy(c + 8, &size, 4);
		memcpy(c + 12, &in->id, 4);
		return ipc_tx(c, 16, NULL, 0);
	}
	return false;
}

static void
ipc_send_open(void)
{
	/* qcom_glink_create_remote(): open-ack for the modem's id, then our own open of the same name */
	struct {
		uint16_t cmd, lcid;
		uint32_t len;
		char name[8];
	} __attribute__((packed)) req = { G_OPEN, GLINK_LCID, 7, "IPCRTR" };
	(void)ipc_tx_cmd(G_OPEN_ACK, (uint16_t)ipc.rcid, 0);
	(void)ipc_tx(&req, (uint32_t)sizeof(req), NULL, 0);
}

static void ipc_qrtr_rx(const uint8_t *p, uint32_t len);

/* qcom_glink_native_rx() + qcom_glink_work(); only ever called from the service loop (no nesting) */
static void
ipc_rx_poll(void)
{
	for (unsigned guard = 0; guard < 64 && !ipc.bad_rx; guard++) {
		uint32_t avail = ipc_rx_avail();
		if (avail < 8) {
			return;
		}
		uint8_t m[16];
		ipc_rx_peek(0, m, 8);
		uint16_t cmd, p1;
		uint32_t p2;
		memcpy(&cmd, m, 2);
		memcpy(&p1, m + 2, 2);
		memcpy(&p2, m + 4, 4);
		switch (cmd) {
		case G_VERSION:
			ipc_rx_advance(8);
			if (p1 == 1) {
				ipc.features &= p2;
			}
			printf("SWEET IPC: glink version %u features %#x from the modem -> ack with %#x\n", p1, p2,
			    ipc.features);
			if (p1 != 0) {
				(void)ipc_tx_cmd(G_VERSION_ACK, 1, ipc.features);
			}
			break;
		case G_VERSION_ACK:
			ipc_rx_advance(8);
			printf("SWEET IPC: glink version-ack %u features %#x\n", p1, p2);
			if (p1 == 1 && p2 != ipc.features) {
				ipc.features &= p2;
				(void)ipc_tx_cmd(G_VERSION, 1, ipc.features);
			} else if (p1 == 1) {
				ipc.version_acked = true;
			}
			break;
		case G_OPEN: {
			uint32_t extra = (p2 + 7u) & ~7u;
			char name[33];
			if (avail < 8 + extra) {
				return;
			}
			memset(name, 0, sizeof(name));
			ipc_rx_peek(8, name, MIN(p2, 32u));
			ipc_rx_advance(8 + extra);
			printf("SWEET IPC: glink: modem opens \"%s\" (its id %u)\n", name, p1);
			if (strcmp(name, "IPCRTR") == 0 && !ipc.rcid) {
				ipc.rcid = p1;
				ipc_send_open();
			}
			break;
		}
		case G_OPEN_ACK:
			ipc_rx_advance(8);
			if (p1 == GLINK_LCID && !ipc.open_acked) {
				ipc.open_acked = true;
				ipc.open_ms = ms_now_ms();
				printf("SWEET IPC: glink IPCRTR open both ways; advertising %u x %u-byte intents\n", IPC_INTENTS,
				    IPC_INTENT_SIZE);
				for (unsigned k = 0; k < IPC_INTENTS; k++) {
					(void)ipc_add_intent(IPC_INTENT_SIZE, true);
				}
				ipc.intents_sent = true;
			}
			break;
		case G_CLOSE:
			ipc_rx_advance(8);
			printf("SWEET IPC: glink: modem closes its id %u\n", p1);
			(void)ipc_tx_cmd(G_CLOSE_ACK, p1, 0);
			if (p1 == ipc.rcid) {
				ipc.closed = true;
			}
			break;
		case G_INTENT: {
			uint32_t msglen = 8 + 8 * p2;
			if (p2 > 64 || avail < msglen) {
				return;
			}
			for (uint32_t k = 0; k < p2; k++) {
				uint32_t pair[2];
				ipc_rx_peek(8 + 8 * k, pair, 8);
				unsigned j;
				for (j = 0; j < IPC_MAX_RINTENTS; j++) {
					if (!ipc.ri[j].valid) {
						ipc.ri[j] = (struct ipc_rintent){ pair[1], pair[0], true, false };
						break;
					}
				}
				if (j == IPC_MAX_RINTENTS) {
					printf("SWEET IPC: glink: modem intent %u (%u bytes) not kept: table full\n", pair[1], pair[0]);
				}
			}
			ipc_rx_advance((msglen + 7u) & ~7u);
			break;
		}
		case G_RX_DONE:
		case G_RX_DONE_W_REUSE:
			ipc_rx_advance(8);
			for (unsigned j = 0; j < IPC_MAX_RINTENTS; j++) {
				if (ipc.ri[j].valid && ipc.ri[j].id == p2) {
					ipc.ri[j].used = false;
					if (cmd == G_RX_DONE) {
						ipc.ri[j].valid = false;
					}
				}
			}
			break;
		case G_RX_INTENT_REQ:
			/* qcom_glink_handle_intent_req(): a one-shot intent of the asked size, then the ack */
			ipc_rx_advance(8);
			printf("SWEET IPC: glink: modem asks for a %u-byte intent\n", p2);
			{
				bool ok = p2 <= 0x10000u && ipc_add_intent(MAX(p2, 1u), false);
				(void)ipc_tx_cmd(G_RX_INTENT_REQ_ACK, GLINK_LCID, ok);
			}
			break;
		case G_RX_INTENT_REQ_ACK:
		case G_CLOSE_ACK:
		case G_SIGNALS:
			ipc_rx_advance(8);
			break;
		case G_READ_NOTIF:
			ipc_rx_advance(8);
			ipc_kick();
			break;
		case G_TX_DATA:
		case G_TX_DATA_CONT: {
			if (avail < 16) {
				return;
			}
			uint32_t sizes[2];
			ipc_rx_peek(8, sizes, 8);
			uint32_t chunk = sizes[0], left = sizes[1];
			if (chunk > avail - 16) {
				return;
			}
			struct ipc_lintent *in = NULL;
			for (unsigned k = 0; k < IPC_MAX_INTENTS; k++) {
				if (ipc.li[k].buf && ipc.li[k].id == p2) {
					in = &ipc.li[k];
				}
			}
			if (p1 != ipc.rcid || !in || in->size - in->off < chunk) {
				/* "The packet header lied, drop payload": no delivery, no rx-done (Linux) */
				printf("SWEET IPC: glink data for id %u intent %u (%u bytes) dropped\n", p1, p2, chunk);
				if (in) {
					in->bad = true;
				}
			} else if (!in->bad) {
				ipc_rx_peek(16, in->buf + in->off, chunk);
				in->off += chunk;
			}
			ipc_rx_advance((16 + chunk + 7u) & ~7u);
			if (in && left == 0 && in->bad) {
				in->bad = false;
				in->off = 0;
			} else if (in && left == 0 && p1 == ipc.rcid) {
				uint32_t n = in->off;
				in->off = 0;
				ipc.rx_pkts++;
				ipc_qrtr_rx(in->buf, n);
				/* qcom_glink_rx_done(): our intents from announce_create are reusable */
				struct {
					uint16_t id, lcid;
					uint32_t liid;
				} __attribute__((packed)) done = { in->reuse ? G_RX_DONE_W_REUSE : G_RX_DONE, GLINK_LCID, in->id };
				if (!in->reuse) {
					kfree_data(in->buf, in->size);
					in->buf = NULL;
				}
				(void)ipc_tx(&done, (uint32_t)sizeof(done), NULL, 0);
			}
			break;
		}
		default:
			printf("SWEET IPC: glink: unknown command %u (p1 %u p2 %#x): ring stopped\n", cmd, p1, p2);
			ipc.bad_rx = true;
			return;
		}
	}
}

/* __qcom_glink_send() with the smallest free remote intent that fits; false when none fits right now */
static bool
ipc_send_now(const void *data, uint32_t len)
{
	struct ipc_rintent *best = NULL;
	for (unsigned j = 0; j < IPC_MAX_RINTENTS; j++) {
		struct ipc_rintent *r = &ipc.ri[j];
		if (r->valid && !r->used && r->size >= len && (!best || r->size < best->size)) {
			best = r;
		}
	}
	if (!best) {
		return false;
	}
	best->used = true;
	ipc.tx_pkts++;
	/* chunks of at most SZ_8K: TX_DATA, then TX_DATA_CONT, left_size counting down */
	for (uint32_t off = 0; off < len;) {
		uint32_t chunk = MIN(len - off, GLINK_TX_MAX);
		struct {
			uint16_t cmd, lcid;
			uint32_t iid, chunk, left;
		} __attribute__((packed)) h = { off == 0 ? G_TX_DATA : G_TX_DATA_CONT, GLINK_LCID, best->id, chunk,
		    len - off - chunk };
		if (!ipc_tx(&h, (uint32_t)sizeof(h), (const uint8_t *)data + off, chunk)) {
			/* __qcom_glink_send(): the intent is free again and the send fails */
			best->used = false;
			printf("SWEET IPC: glink send of %u bytes failed at %u%s\n", len, off, off ? " (partial message on the ring)" : "");
			return false;
		}
		off += chunk;
	}
	return true;
}

/* no intent: queue the packet and ask the modem once (RX_INTENT_REQ); the service loop flushes the queue */
static bool
ipc_send(const void *data, uint32_t len)
{
	if (!ipc.open_acked || ipc.closed || len > IPC_PKT_MAX) {
		return false;
	}
	if (ipc.txq_n == 0 && ipc_send_now(data, len)) {
		return true;
	}
	if (ipc.txq_n == IPC_TXQ) {
		printf("SWEET IPC: glink TX queue full: %u-byte packet dropped\n", len);
		return false;
	}
	uint8_t *copy = kalloc_data(len, Z_WAITOK);
	if (!copy) {
		return false;
	}
	memcpy(copy, data, len);
	ipc.txq[ipc.txq_n].len = len;
	ipc.txq[ipc.txq_n].data = copy;
	ipc.txq_n++;
	if (!ipc.intent_asked) {
		struct {
			uint16_t id, cid;
			uint32_t size;
		} __attribute__((packed)) req = { G_RX_INTENT_REQ, GLINK_LCID, len };
		ipc.intent_asked = true;
		(void)ipc_tx(&req, (uint32_t)sizeof(req), NULL, 0);
	}
	return true;
}

static void
ipc_flush(void)
{
	while (ipc.txq_n && ipc_send_now(ipc.txq[0].data, ipc.txq[0].len)) {
		kfree_data(ipc.txq[0].data, ipc.txq[0].len);
		ipc.txq_n--;
		memmove(&ipc.txq[0], &ipc.txq[1], ipc.txq_n * sizeof(ipc.txq[0]));
		ipc.intent_asked = false;
	}
	if (ipc.txq_n && !ipc.intent_asked) {
		struct {
			uint16_t id, cid;
			uint32_t size;
		} __attribute__((packed)) req = { G_RX_INTENT_REQ, GLINK_LCID, ipc.txq[0].len };
		ipc.intent_asked = true;
		(void)ipc_tx(&req, (uint32_t)sizeof(req), NULL, 0);
	}
}

/* ---- QRTR v1 (af_qrtr.c qrtr_node_enqueue): 32-byte header, payload padded to 4 */
static bool
ipc_qrtr_send(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *pl, uint32_t size)
{
	static uint8_t *pkt;
	uint32_t h[8] = { 1, type, QRTR_NODE_LOCAL, src_port, 0, size, dst_node, dst_port };
	uint32_t padded = (size + 3u) & ~3u;
	if (!pkt && !(pkt = kalloc_data(IPC_PKT_MAX, Z_WAITOK))) {
		return false;
	}
	if (padded > IPC_PKT_MAX - 32) {
		return false;
	}
	memcpy(pkt, h, 32);
	memcpy(pkt + 32, pl, size);
	bzero(pkt + 32 + size, padded - size);
	return ipc_send(pkt, 32 + padded);
}

/* ns.c say_hello() + announce_servers(): our rmtfs is the one service of node 1 */
static void
ipc_qrtr_announce(void)
{
	uint32_t hello[5] = { Q_HELLO, 0, 0, 0, 0 };
	uint32_t srv[5] = { Q_NEW_SERVER, RMTFS_SERVICE, RMTFS_INSTANCE, QRTR_NODE_LOCAL, QRTR_RMTFS_PORT };
	bool a = ipc_qrtr_send(Q_HELLO, QRTR_PORT_CTRL, ipc.node, QRTR_PORT_CTRL, hello, sizeof(hello));
	bool b = ipc_qrtr_send(Q_NEW_SERVER, QRTR_PORT_CTRL, ipc.node, QRTR_PORT_CTRL, srv, sizeof(srv));
	ipc.announced = true;
	if (ipc.tftp) {
		uint32_t tsrv[5] = { Q_NEW_SERVER, 4096u, 1u, QRTR_NODE_LOCAL, 0x4001u };   /* TFTP_SERVICE/INSTANCE/PORT */
		bool c = ipc_qrtr_send(Q_NEW_SERVER, QRTR_PORT_CTRL, ipc.node, QRTR_PORT_CTRL, tsrv, sizeof(tsrv));
		printf("SWEET IPC: qrtr: tftp announced as service 4096 instance 1 at %u:0x4001 %s\n", QRTR_NODE_LOCAL,
		    c ? "" : "(FAILED)");
	}
	if (ipc.pdm) {
		uint32_t psrv[5] = { Q_NEW_SERVER, PDM_SERVICE, PDM_INSTANCE, QRTR_NODE_LOCAL, QRTR_PDM_PORT };
		bool d = ipc_qrtr_send(Q_NEW_SERVER, QRTR_PORT_CTRL, ipc.node, QRTR_PORT_CTRL, psrv, sizeof(psrv));
		printf("SWEET IPC: qrtr: pd-mapper announced as service %#x instance field %#x at %u:%#x %s\n", PDM_SERVICE,
		    PDM_INSTANCE, QRTR_NODE_LOCAL, QRTR_PDM_PORT, d ? "" : "(FAILED)");
	}
	printf("SWEET IPC: qrtr: hello %s, rmtfs announced as service %u instance %u at %u:%#x %s\n", a ? "sent" : "FAILED",
	    RMTFS_SERVICE, RMTFS_INSTANCE, QRTR_NODE_LOCAL, QRTR_RMTFS_PORT, b ? "" : "(FAILED)");
}

/* ---- rmtfs QMI (qmi_rmtfs.qmi): 7-byte header {u8 type, u16 txn, u16 msg, u16 len}, then TLVs */
static const uint8_t *
qmi_tlv(const uint8_t *p, uint32_t len, uint8_t type, uint16_t *tlen)
{
	for (uint32_t o = 0; o + 3 <= len;) {
		uint16_t l;
		memcpy(&l, p + o + 1, 2);
		if (o + 3 + l > len) {
			return NULL;
		}
		if (p[o] == type) {
			*tlen = l;
			return p + o + 3;
		}
		o += 3 + l;
	}
	return NULL;
}

static uint32_t
qmi_u32(const uint8_t *p, uint32_t len, uint8_t type, bool *ok)
{
	uint16_t l = 0;
	const uint8_t *v = qmi_tlv(p, len, type, &l);
	uint32_t x = 0;
	if (!v || l < 4) {
		*ok = false;
		return 0;
	}
	memcpy(&x, v, 4);
	return x;
}

static void
rmtfs_respond(uint32_t node, uint32_t port, uint16_t txn, uint16_t msg, bool ok, uint8_t opt_type, const void *opt,
    uint16_t opt_len)
{
	uint8_t r[64];
	uint16_t n = 0, res = ok ? 0 : 1, err = ok ? 0 : 1, four = 4;
	r[0] = 2;                       /* QMI_RESPONSE */
	memcpy(r + 1, &txn, 2);
	memcpy(r + 3, &msg, 2);
	n = 7;
	r[n] = 2;                       /* TLV 2: qmi_result {u16 result, u16 error} */
	memcpy(r + n + 1, &four, 2);
	memcpy(r + n + 3, &res, 2);
	memcpy(r + n + 5, &err, 2);
	n += 7;
	if (ok && opt && opt_len <= 16) {
		r[n] = opt_type;
		memcpy(r + n + 1, &opt_len, 2);
		memcpy(r + n + 3, opt, opt_len);
		n += 3 + opt_len;
	}
	uint16_t body = n - 7;
	memcpy(r + 5, &body, 2);
	(void)ipc_qrtr_send(Q_DATA, QRTR_RMTFS_PORT, node, port, r, n);
}

/* the partition behind a caller id, with its RAM copy once the modem has written to it */
static bool
rmtfs_part(uint32_t caller)
{
	if (caller >= 4) {
		return false;
	}
	if (!ipc.part_bytes[caller]) {
		uint8_t lun;
		uint64_t bytes = 0;
		if (sweet_ufs_part_size(ipc_parts[caller].part, &lun, &bytes) || !bytes) {
			return false;
		}
		ipc.part_bytes[caller] = bytes;
	}
	return true;
}

/* one iovec entry: sectors of the partition <-> the rmtfs buffer (absolute physical address) */
static bool
rmtfs_xfer(uint32_t caller, bool write, uint32_t sector, uint32_t phys, uint32_t nsec)
{
	uint64_t off = (uint64_t)sector * RMTFS_SECTOR, len = (uint64_t)nsec * RMTFS_SECTOR;
	if (phys < RMTFS_MEM_PA || (uint64_t)phys + len > RMTFS_MEM_PA + RMTFS_MEM_SIZE ||
	    off + len > ipc.part_bytes[caller]) {
		return false;
	}
	uint8_t *win = (uint8_t *)(ipc.win + (phys - ipc.win_base));
	if (write) {
		if (!ipc.shadow[caller]) {
			/* first write: a RAM copy of the whole partition takes it (rmtfs read-only mode) */
			uint64_t sz = ipc.part_bytes[caller];
			ipc.shadow[caller] = kalloc_data(sz, Z_WAITOK);
			if (!ipc.shadow[caller] || sweet_ufs_read_part(ipc_parts[caller].part, 0, ipc.shadow[caller], sz)) {
				printf("SWEET IPC: rmtfs: no RAM copy of %s\n", ipc_parts[caller].part);
				if (ipc.shadow[caller]) {
					kfree_data(ipc.shadow[caller], sz);
					ipc.shadow[caller] = NULL;
				}
				return false;
			}
			printf("SWEET IPC: rmtfs: %s copied to RAM (%llu bytes): its writes stay there\n",
			    ipc_parts[caller].part, sz);
		}
		memcpy(ipc.shadow[caller] + off, win, len);
		ipc.writes++;
		ipc.write_bytes += len;
		return true;
	}
	ipc.reads++;
	ipc.read_bytes += len;
	if (ipc.shadow[caller]) {
		memcpy(win, ipc.shadow[caller] + off, len);
		return true;
	}
	static uint8_t *bounce;
	const uint32_t bsz = 0x40000u;
	if (!bounce && !(bounce = kalloc_data(bsz, Z_WAITOK))) {
		return false;
	}
	for (uint64_t o = 0; o < len; o += bsz) {
		uint64_t n = MIN((uint64_t)bsz, len - o);
		if (sweet_ufs_read_part(ipc_parts[caller].part, off + o, bounce, n)) {
			return false;
		}
		memcpy(win + o, bounce, n);
	}
	return true;
}

static void
rmtfs_rx(uint32_t node, uint32_t port, const uint8_t *p, uint32_t len)
{
	if (len < 7 || p[0] != 0) {
		printf("SWEET IPC: rmtfs: %u-byte message of type %u ignored\n", len, len ? p[0] : 0);
		return;
	}
	uint16_t txn, msg, mlen;
	memcpy(&txn, p + 1, 2);
	memcpy(&msg, p + 3, 2);
	memcpy(&mlen, p + 5, 2);
	const uint8_t *t = p + 7;
	uint32_t tl = MIN((uint32_t)mlen, len - 7);
	bool ok = true;
	switch (msg) {
	case 1: {                       /* OPEN: string path (TLV 1) -> caller id (TLV 0x10) */
		uint16_t l = 0;
		const uint8_t *v = qmi_tlv(t, tl, 1, &l);
		char path[64];
		uint32_t caller = 4;
		memset(path, 0, sizeof(path));
		if (v) {
			memcpy(path, v, MIN((uint32_t)l, 63u));
		}
		for (uint32_t k = 0; k < 4; k++) {
			if (strcmp(path, ipc_parts[k].path) == 0) {
				caller = k;
			}
		}
		ok = caller < 4 && rmtfs_part(caller);
		printf("SWEET IPC: rmtfs open \"%s\" -> %s caller %u (%llu bytes)\n", path,
		    ok ? ipc_parts[caller].part : "REJECTED", caller, ok ? ipc.part_bytes[caller] : 0);
		rmtfs_respond(node, port, txn, msg, ok, 0x10, &caller, 4);
		break;
	}
	case 2:                         /* CLOSE */
		printf("SWEET IPC: rmtfs close caller %u\n", qmi_u32(t, tl, 1, &ok));
		rmtfs_respond(node, port, txn, msg, ok, 0, NULL, 0);
		break;
	case 3: {                       /* RW_IOVEC: caller (1), direction (2), [u8 n] n x {sector, phys, nsec} (3) */
		uint32_t caller = qmi_u32(t, tl, 1, &ok);
		uint16_t l2 = 0, l3 = 0;
		const uint8_t *dir = qmi_tlv(t, tl, 2, &l2), *iov = qmi_tlv(t, tl, 3, &l3);
		ok = ok && dir && l2 >= 1 && iov && l3 >= 1 && l3 >= 1 + 12u * iov[0] && rmtfs_part(caller);
		uint32_t n = ok ? iov[0] : 0, total = 0, first = 0;
		for (uint32_t k = 0; ok && k < n; k++) {
			uint32_t e[3];
			memcpy(e, iov + 1 + 12 * k, 12);
			if (k == 0) {
				first = e[0];
			}
			total += e[2];
			ok = rmtfs_xfer(caller, dir[0] != 0, e[0], e[1], e[2]);
		}
		if (ipc.iovec_logged < 64 || !ok) {
			ipc.iovec_logged++;
			printf("SWEET IPC: rmtfs %s caller %u: %u entries, %u sectors from %u: %s\n",
			    dir && dir[0] ? "write" : "read", caller, n, total, first, ok ? "ok" : "FAILED");
		}
		rmtfs_respond(node, port, txn, msg, ok, 0, NULL, 0);
		break;
	}
	case 4: {                       /* ALLOC_BUFF: caller (1), size (2) -> address (TLV 0x10, u64) */
		uint32_t caller = qmi_u32(t, tl, 1, &ok), size = qmi_u32(t, tl, 2, &ok);
		uint64_t addr = RMTFS_MEM_PA;
		ok = ok && size <= RMTFS_MEM_SIZE;
		printf("SWEET IPC: rmtfs alloc caller %u %u bytes -> %#llx%s\n", caller, size, addr, ok ? "" : " REFUSED");
		rmtfs_respond(node, port, txn, msg, ok, 0x10, &addr, 8);
		break;
	}
	case 5: {                       /* GET_DEV_ERROR -> status 0 */
		uint8_t status = 0;
		printf("SWEET IPC: rmtfs dev-error caller %u\n", qmi_u32(t, tl, 1, &ok));
		rmtfs_respond(node, port, txn, msg, ok, 0x10, &status, 1);
		break;
	}
	default:
		printf("SWEET IPC: rmtfs: unknown request %u (%u bytes)\n", msg, len);
		break;
	}
	sweet_log_sync();
}

/*
 * ---- TFTP over QRTR (sweettftp=1), linux-msm/tqftpserv: service 4096 version 1, RFC 1350 + options
 * (blksize, timeoutms, tsize, wsize, rsize, seek) in network byte order. A request arrives at the server
 * port; every transfer then runs on its own port (tqftpserv: qrtr_open(0) + connect()). Read-only: the
 * firmware paths map to the phone's modem partition, /readwrite/ files live in RAM only.
 */
#define TFTP_SERVICE            4096u
#define TFTP_INSTANCE           1u              /* qrtr_publish(fd, 4096, 1, 0) */
#define QRTR_TFTP_PORT          0x4001u
#define TFTP_CLIENTS            8u
#define TFTP_RW_FILES           8u
#define TFTP_RW_MAX             0x40000u
enum { T_RRQ = 1, T_WRQ = 2, T_DATA = 3, T_ACK = 4, T_ERROR = 5, T_OACK = 6 };

struct tftp_client {
	bool used, writer, seek_set;
	uint32_t port, node, rport;     /* our transfer port; the modem's address */
	uint32_t blksize, wsize, rsize, seek, timeoutms;
	uint32_t win_next, win_end;     /* blocks of the current window still to send (tftp_pump) */
	uint64_t seq;                   /* age, for eviction */
	uint16_t blk_expected;
	uint32_t cl, size;              /* reader source in the modem partition */
	int rw;                         /* /readwrite/ RAM file, -1 = partition file */
	uint64_t sent;
	char path[96];
};
static struct tftp_client tftp_cl[TFTP_CLIENTS];
static struct {
	char name[64];
	uint8_t *data;
	uint32_t len;
} tftp_rw[TFTP_RW_FILES];
static uint32_t tftp_next_port = 0x4010u;  /* transfer ports, clear of the fixed server ports 0x4000-0x4002 */
static uint64_t tftp_seq;
static uint8_t *tftp_blk;               /* one block + 4 */

static void
tftp_send(struct tftp_client *c, const void *b, uint32_t n)
{
	(void)ipc_qrtr_send(Q_DATA, c->port, c->node, c->rport, b, n);
}

static void
tftp_error(uint32_t port, uint32_t node, uint32_t rport, uint16_t code, const char *msg)
{
	uint8_t b[80];
	uint32_t n = 4 + (uint32_t)strlen(msg) + 1;
	b[0] = 0;
	b[1] = T_ERROR;
	b[2] = (uint8_t)(code >> 8);
	b[3] = (uint8_t)code;
	strlcpy((char *)b + 4, msg, sizeof(b) - 4);
	(void)ipc_qrtr_send(Q_DATA, port, node, rport, b, MIN(n, (uint32_t)sizeof(b)));
}

/* translate_open(): the firmware paths -> modem:image/..., /readwrite/ -> RAM; NULL = no such path */
static const char *
tftp_translate(const char *path, bool *rw)
{
	static const char *const ro[] = { "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/",
		                          "/readonly/vendor/firmware/" };
	static const char modem_pr[] = "/readonly/firmware/modem_pr";
	*rw = false;
	if (path[0] != '/') {
		return NULL;
	}
	/* sanitize_path(): no empty component, no ".." component */
	for (const char *q = path + 1; *q;) {
		const char *e = q;
		while (*e && *e != '/') {
			e++;
		}
		if (e == q || (e - q == 2 && q[0] == '.' && q[1] == '.')) {
			return NULL;
		}
		q = *e ? e + 1 : e;
	}
	for (unsigned k = 0; k < 3; k++) {
		if (strncmp(path, ro[k], strlen(ro[k])) == 0) {
			return path + strlen(ro[k]);
		}
	}
	if (strncmp(path, modem_pr, sizeof(modem_pr) - 1) == 0) {
		return path + strlen("/readonly/firmware/");   /* READONLY_MODEM_PATH: relative to the firmware dir */
	}
	if (strncmp(path, "/readwrite/", 11) == 0) {
		*rw = true;
		return path + 11;
	}
	return NULL;
}

/* every component of a relative path fits 8.3: base 1-8 characters, at most one dot, extension 0-3 */
static bool
tftp_83(const char *rel)
{
	for (const char *q = rel; *q;) {
		size_t base = 0, ext = 0;
		unsigned dots = 0;
		for (; *q && *q != '/'; q++) {
			if (*q == '.') {
				dots++;
			} else if (dots) {
				ext++;
			} else {
				base++;
			}
		}
		if (dots > 1 || base == 0 || base > 8 || ext > 3) {
			return false;
		}
		if (*q == '/') {
			q++;
		}
	}
	return true;
}

static int
tftp_rw_find(const char *name, bool create)
{
	for (unsigned k = 0; k < TFTP_RW_FILES; k++) {
		if (tftp_rw[k].data && strcmp(tftp_rw[k].name, name) == 0) {
			return (int)k;
		}
	}
	for (unsigned k = 0; create && k < TFTP_RW_FILES; k++) {
		if (!tftp_rw[k].data && (tftp_rw[k].data = kalloc_data(TFTP_RW_MAX, Z_WAITOK | Z_ZERO))) {
			strlcpy(tftp_rw[k].name, name, sizeof(tftp_rw[k].name));
			tftp_rw[k].len = 0;
			return (int)k;
		}
	}
	return -1;
}

/* parse_options() in tqftpserv's ranges; false = "Option negotiation failed" */
static bool
tftp_options(const char *p, const char *end, struct tftp_client *c, int64_t *tsize, bool *any)
{
	*any = p < end;
	while (p < end) {
		const char *opt = p, *val;
		size_t ol = strnlen(opt, (size_t)(end - p));
		if (ol == (size_t)(end - p)) {
			return false;
		}
		val = opt + ol + 1;
		if (val >= end) {
			return false;
		}
		size_t vl = strnlen(val, (size_t)(end - val));
		if (vl == (size_t)(end - val)) {
			return false;
		}
		p = val + vl + 1;
		uint64_t v = 0;
		for (const char *q = val; *q; q++) {
			if (*q < '0' || *q > '9') {
				return false;
			}
			v = v * 10 + (uint64_t)(*q - '0');
			if (v > 0xffffffffull) {
				return false;
			}
		}
		if (vl == 0) {
			return false;
		}
		if (strcmp(opt, "blksize") == 0) {
			if (v < 8 || v > 65464) {
				return false;
			}
			c->blksize = (uint32_t)v;
		} else if (strcmp(opt, "timeoutms") == 0) {
			if (v < 1 || v > 255000) {
				return false;
			}
			c->timeoutms = (uint32_t)v;
		} else if (strcmp(opt, "tsize") == 0) {
			*tsize = (int64_t)v;
		} else if (strcmp(opt, "rsize") == 0) {
			if (v < 1 || v > 100 * 1024 * 1024) {
				return false;
			}
			c->rsize = (uint32_t)v;
		} else if (strcmp(opt, "wsize") == 0) {
			if (v < 1 || v > 65535) {
				return false;
			}
			c->wsize = (uint32_t)v;
		} else if (strcmp(opt, "seek") == 0) {
			c->seek = (uint32_t)v;
			c->seek_set = true;
		}
	}
	return true;
}

/* tftp_send_oack(): blksize, timeoutms (1000), tsize if asked, wsize, rsize and seek if set */
static void
tftp_oack(struct tftp_client *c, int64_t tsize)
{
	char b[160];
	uint32_t n = 2;
	b[0] = 0;
	b[1] = T_OACK;
#define TFTP_OPT(name, fmt, val) \
	n += (uint32_t)snprintf(b + n, sizeof(b) - n, "%s", name) + 1; \
	n += (uint32_t)snprintf(b + n, sizeof(b) - n, fmt, val) + 1
	TFTP_OPT("blksize", "%u", c->blksize);
	TFTP_OPT("timeoutms", "%u", c->timeoutms);
	if (tsize != -1) {
		TFTP_OPT("tsize", "%llu", (unsigned long long)tsize);
	}
	TFTP_OPT("wsize", "%u", c->wsize);
	if (c->rsize) {
		TFTP_OPT("rsize", "%u", c->rsize);
	}
	if (c->seek_set) {
		TFTP_OPT("seek", "%u", c->seek);
	}
#undef TFTP_OPT
	tftp_send(c, b, MIN(n, (uint32_t)sizeof(b)));
}

/* tftp_send_data(): pread blksize bytes at offset; with rsize the last block is cut to rsize % blksize */
static bool
tftp_data(struct tftp_client *c, uint32_t block, uint64_t offset, uint32_t response_size)
{
	uint8_t *b = tftp_blk;
	uint32_t len = 0;
	b[0] = 0;
	b[1] = T_DATA;
	b[2] = (uint8_t)(block >> 8);
	b[3] = (uint8_t)block;
	if (c->rw >= 0) {
		uint32_t flen = tftp_rw[c->rw].len;
		len = offset < flen ? MIN(c->blksize, flen - (uint32_t)offset) : 0;
		memcpy(b + 4, tftp_rw[c->rw].data + offset, len);
	} else {
		len = offset < c->size ? (uint32_t)MIN((uint64_t)c->blksize, c->size - offset) : 0;
		if (len && fat_read_chain(&ms_fat, c->cl, offset, b + 4, len)) {
			tftp_error(c->port, c->node, c->rport, 0, "Read error");
			return false;
		}
	}
	uint32_t send_len = 4 + len;
	if (response_size) {
		if (4 + response_size > send_len) {
			return false;
		}
		send_len = 4 + response_size;
	}
	c->sent += send_len - 4;
	tftp_send(c, b, send_len);
	return true;
}

static void
tftp_close(struct tftp_client *c, const char *why)
{
	printf("SWEET IPC: tftp %s %s: %s, %llu bytes\n", c->writer ? "write" : "read", c->path, why, c->sent);
	ipc_note(" tftp-%c %s %llu (%s);", c->writer ? 'w' : 'r', c->path, c->sent, why);
	c->used = false;
}

static void
tftp_request(uint32_t node, uint32_t rport, const uint8_t *buf, uint32_t len)
{
	uint16_t op = (uint16_t)(buf[0] << 8 | buf[1]);
	const char *end = (const char *)buf + len, *file = (const char *)buf + 2;
	size_t fl = strnlen(file, (size_t)(end - file));
	if (fl == (size_t)(end - file) || file + fl + 1 >= end) {
		return;
	}
	const char *mode = file + fl + 1;
	size_t ml = strnlen(mode, (size_t)(end - mode));
	if (ml == (size_t)(end - mode)) {
		return;
	}
	struct tftp_client *c = NULL;
	for (unsigned k = 0; k < TFTP_CLIENTS; k++) {
		if (!tftp_cl[k].used) {
			c = &tftp_cl[k];
			break;
		}
		if (!c || tftp_cl[k].seq < c->seq) {
			c = &tftp_cl[k];        /* all busy: the oldest one goes */
		}
	}
	if (c->used) {
		tftp_close(c, "evicted (all slots busy)");
	}
	memset(c, 0, sizeof(*c));
	c->node = node;
	c->rport = rport;
	c->blksize = 512;
	c->wsize = 1;
	c->timeoutms = 1000;
	c->seq = ++tftp_seq;
	c->rw = -1;
	c->writer = op == T_WRQ;
	strlcpy(c->path, file, sizeof(c->path));
	int64_t tsize = -1;
	bool any = false;
	const char *opts = mode + ml + 1;
	bool octet = ml == 5;
	for (unsigned k = 0; octet && k < 5; k++) {
		octet = (mode[k] | 0x20) == "octet"[k];
	}
	if (!octet) {
		printf("SWEET IPC: tftp %s: mode \"%s\" refused\n", file, mode);
		tftp_error(tftp_next_port++, node, rport, 4, "Only octet mode supported");
		return;
	}
	if (!tftp_options(opts, end, c, &tsize, &any)) {
		printf("SWEET IPC: tftp %s: options refused\n", file);
		tftp_error(tftp_next_port++, node, rport, 8, "Option negotiation failed");
		return;
	}
	bool rw;
	const char *rel = tftp_translate(file, &rw);
	char fat_path[128];
	if (rel && rw && strlen(rel) >= sizeof(tftp_rw[0].name)) {
		rel = NULL;                     /* a RAM name we could not match again */
	}
	if (rel && !rw) {
		/* the FAT reader matches 8.3 names: anything longer would match the wrong file */
		if (!tftp_83(rel)) {
			rel = NULL;
		}
		if (rel && (size_t)snprintf(fat_path, sizeof(fat_path), "image/%s", rel) >= sizeof(fat_path)) {
			rel = NULL;
		}
	}
	if (c->writer) {
		c->rw = rel && rw ? tftp_rw_find(rel, true) : -1;
		if (c->rw < 0) {
			printf("SWEET IPC: tftp write %s refused (not /readwrite/ or no room)\n", file);
			tftp_error(tftp_next_port++, node, rport, 2, "Access violation");
			return;
		}
		tftp_rw[c->rw].len = 0;
		c->blk_expected = 1;
	} else if (rel && rw) {
		c->rw = tftp_rw_find(rel, false);
		c->size = c->rw >= 0 ? tftp_rw[c->rw].len : 0;
	} else if (!rel || fat_open(&ms_fat, fat_path, &c->cl, &c->size)) {
		c->port = tftp_next_port++;
		c->used = false;
		printf("SWEET IPC: tftp read %s (opts %s): not found\n", file, any ? "yes" : "no");
		tftp_error(c->port, node, rport, 1, "file not found");
		return;
	}
	if (!c->writer && rw && c->rw < 0) {
		c->port = tftp_next_port++;
		printf("SWEET IPC: tftp read %s: not found (RAM)\n", file);
		tftp_error(c->port, node, rport, 1, "file not found");
		return;
	}
	if (tsize != -1 && !c->writer) {
		tsize = c->rw >= 0 ? tftp_rw[c->rw].len : c->size;   /* readers only: a WRQ echoes the asked value */
	}
	c->port = tftp_next_port++;
	c->used = true;
	printf("SWEET IPC: tftp %s %s (%u bytes) blksize %u wsize %u rsize %u seek %u%s from %u:%#x on port %#x\n",
	    c->writer ? "write" : "read", file, c->writer ? 0 : c->size, c->blksize, c->wsize, c->rsize, c->seek,
	    any ? "" : " (no options)", node, rport, c->port);
	if (any) {
		tftp_oack(c, tsize);
	} else if (c->writer) {
		uint8_t ack[4] = { 0, T_ACK, 0, 0 };
		tftp_send(c, ack, 4);
	} else {
		(void)tftp_data(c, 1, 0, 0);
	}
}

/* handle_reader() / handle_writer() for a packet at a transfer port */
static bool
tftp_transfer(uint32_t dport, uint32_t node, uint32_t rport, const uint8_t *buf, uint32_t len)
{
	struct tftp_client *c = NULL;
	for (unsigned k = 0; k < TFTP_CLIENTS; k++) {
		if (tftp_cl[k].used && tftp_cl[k].port == dport) {
			c = &tftp_cl[k];
		}
	}
	if (!c) {
		return false;
	}
	if (node != c->node || rport != c->rport || len < 4) {
		return true;            /* spoofed or short: dropped */
	}
	uint16_t op = (uint16_t)(buf[0] << 8 | buf[1]), arg = (uint16_t)(buf[2] << 8 | buf[3]);
	if (op == T_ERROR) {
		tftp_close(c, arg == 9 ? "end of transfer" : "error from the modem");
		return true;
	}
	if (c->writer) {
		if (op != T_DATA || arg != c->blk_expected) {
			tftp_error(c->port, c->node, c->rport, 4, "Block number out of sequence");
			tftp_close(c, "bad block");
			return true;
		}
		uint32_t payload = len - 4;
		if (tftp_rw[c->rw].len + payload > TFTP_RW_MAX) {
			tftp_error(c->port, c->node, c->rport, 3, "Disk full or write error");
			tftp_close(c, "RAM file full");
			return true;
		}
		memcpy(tftp_rw[c->rw].data + tftp_rw[c->rw].len, buf + 4, payload);
		tftp_rw[c->rw].len += payload;
		c->sent += payload;
		c->blk_expected++;
		if (arg % c->wsize == 0 || payload < c->blksize) {
			uint8_t ack[4] = { 0, T_ACK, buf[2], buf[3] };
			tftp_send(c, ack, 4);
		}
		if (payload < c->blksize) {
			tftp_close(c, "done (kept in RAM)");
		}
		return true;
	}
	if (op != T_ACK) {
		tftp_error(c->port, c->node, c->rport, 4, "Expected ACK opcode");
		tftp_close(c, "not an ACK");
		return true;
	}
	/* tqftpserv's arithmetic, quirks included (rsize 0: one block per request); tftp_pump() sends */
	uint32_t last = arg;
	if ((uint64_t)last * c->blksize > c->rsize) {
		tftp_close(c, "done");
		return true;
	}
	c->win_next = last;
	c->win_end = last + c->wsize;
	return true;
}

/* the window of every reader, as far as the GLINK TX queue has room (instead of a blocking send()) */
static void
tftp_pump(void)
{
	for (unsigned k = 0; k < TFTP_CLIENTS; k++) {
		struct tftp_client *c = &tftp_cl[k];
		while (c->used && !c->writer && c->win_next < c->win_end && ipc.txq_n < IPC_TXQ / 2) {
			uint32_t block = c->win_next++;
			uint64_t offset = (uint64_t)c->seek + (uint64_t)block * c->blksize;
			uint32_t response_size = 0;
			bool last = (uint64_t)(block + 1) * c->blksize > c->rsize;
			if (last) {
				response_size = c->rsize % c->blksize;
			}
			if (!tftp_data(c, (block + 1) & 0xffff, offset, response_size)) {
				tftp_close(c, "send failed");
				break;
			}
			if (last) {
				c->win_end = c->win_next;
			}
		}
	}
}

/* QRTR DATA for the TFTP server or one of its transfers; false = not a TFTP port */
static bool
tftp_rx(uint32_t dport, uint32_t node, uint32_t rport, const uint8_t *buf, uint32_t len)
{
	if (!ipc.tftp) {
		return false;
	}
	if (!tftp_blk && !(tftp_blk = kalloc_data(65464 + 4, Z_WAITOK))) {
		return false;
	}
	if (dport == QRTR_TFTP_PORT) {
		uint16_t op = len >= 2 ? (uint16_t)(buf[0] << 8 | buf[1]) : 0;
		if (op == T_RRQ || op == T_WRQ) {
			tftp_request(node, rport, buf, len);
		} else {
			printf("SWEET IPC: tftp: opcode %u at the server port from %u:%#x\n", op, node, rport);
		}
		return true;
	}
	return tftp_transfer(dport, node, rport, buf, len);
}

/* DEL_CLIENT / BYE from the modem ends its writers (tqftpserv) and, here, its readers too */
static void
tftp_client_gone(uint32_t node, uint32_t port, bool whole_node)
{
	for (unsigned k = 0; k < TFTP_CLIENTS; k++) {
		struct tftp_client *c = &tftp_cl[k];
		if (c->used && c->node == node && (whole_node || c->rport == port)) {
			tftp_close(c, "client gone");
		}
	}
}

static void
tftp_teardown(void)
{
	for (unsigned k = 0; k < TFTP_RW_FILES; k++) {
		if (tftp_rw[k].data) {
			printf("SWEET IPC: tftp RAM file /readwrite/%s: %u bytes (dropped)\n", tftp_rw[k].name, tftp_rw[k].len);
			kfree_data(tftp_rw[k].data, TFTP_RW_MAX);
			tftp_rw[k].data = NULL;
		}
	}
	memset(tftp_cl, 0, sizeof(tftp_cl));
}

/*
 * ---- pd-mapper (sweetpdm=1): the service locator the modem asks before it starts a protection domain.
 * QMI SERVREG_LOCATOR (service 0x40, version 0x101, instance 0) answering GET_DOMAIN_LIST from the sdm845
 * table of Linux drivers/soc/qcom/qcom_pd_mapper.c (v6.12); every domain also serves "tms/servreg". The
 * WLAN PD (msm/modem/wlan_pd) is the one that loads wlanmdsp.mbn over TFTP and then offers WLFW (0x45).
 */
static const struct {
	const char *domain;
	uint32_t instance;
	const char *services[3];        /* NULL-terminated */
} pdm_domains[] = {
	{ "msm/adsp/audio_pd", 74, { "avs/audio", NULL } },
	{ "msm/adsp/root_pd", 74, { NULL } },
	{ "msm/cdsp/root_pd", 76, { NULL } },
	{ "msm/modem/root_pd", 180, { NULL } },
	{ "msm/modem/wlan_pd", 180, { "kernel/elf_loader", "wlan/fw", NULL } },
	{ "msm/slpi/root_pd", 90, { NULL } },
	{ "msm/slpi/sensor_pd", 90, { NULL } },
};

static bool
pdm_serves(unsigned d, const char *name)
{
	if (strcmp(name, "tms/servreg") == 0) {
		return true;
	}
	for (unsigned k = 0; pdm_domains[d].services[k]; k++) {
		if (strcmp(name, pdm_domains[d].services[k]) == 0) {
			return true;
		}
	}
	return false;
}

/* qcom_pdm_get_domain_list() / qcom_pdm_pfr(); the response TLVs in servreg_get_domain_list_resp_ei order */
static void
pdm_rx(uint32_t node, uint32_t port, const uint8_t *p, uint32_t len)
{
	if (len < 7 || p[0] != 0) {
		printf("SWEET IPC: pd-mapper: %u-byte message of type %u ignored\n", len, len ? p[0] : 0);
		return;
	}
	uint16_t txn, msg, mlen;
	memcpy(&txn, p + 1, 2);
	memcpy(&msg, p + 3, 2);
	memcpy(&mlen, p + 5, 2);
	const uint8_t *t = p + 7;
	uint32_t tl = MIN((uint32_t)mlen, len - 7);
	uint16_t l1 = 0, l2 = 0, res = 0, err = 0, two = 2, four = 4;
	const uint8_t *s1 = qmi_tlv(t, tl, 1, &l1), *s2 = qmi_tlv(t, tl, 2, &l2);
	char name[PDM_NAME_MAX + 1], reason[PDM_NAME_MAX + 1], list[160];
	memset(name, 0, sizeof(name));
	memset(reason, 0, sizeof(reason));
	if (s1) {
		memcpy(name, s1, MIN((uint32_t)l1, PDM_NAME_MAX));
	}
	if (s2) {
		memcpy(reason, s2, MIN((uint32_t)l2, PDM_NAME_MAX));
	}
	uint8_t r[512];
	uint32_t n = 7;
	r[0] = 2;                       /* QMI_RESPONSE */
	memcpy(r + 1, &txn, 2);
	memcpy(r + 3, &msg, 2);
	ipc.pdm_reqs++;
	switch (msg) {
	case PDM_GET_DOMAIN_LIST: {     /* service name (TLV 1), optional offset (TLV 0x10) */
		bool ok = true;
		uint16_t lo = 0;
		uint32_t offset = qmi_tlv(t, tl, 0x10, &lo) ? qmi_u32(t, tl, 0x10, &ok) : 0;
		if (!s1 || l1 > PDM_NAME_MAX || !ok) {
			res = 1;
			err = 2;                /* QMI_ERR_MALFORMED_MSG */
		}
		r[n] = 2;                   /* qmi_result */
		memcpy(r + n + 1, &four, 2);
		memcpy(r + n + 3, &res, 2);
		memcpy(r + n + 5, &err, 2);
		n += 7;
		if (res) {
			printf("SWEET IPC: pd-mapper: malformed domain-list request (name %u bytes)\n", l1);
			break;
		}
		/* TLV 0x10 at n, 0x11 at n + 5, 0x12 at n + 10: {u8 count, count x entry} */
		uint16_t ndom = 0, rev = 1;
		uint32_t hdr = n + 10, cnt_at = hdr + 3, list_at = cnt_at + 1, cnt = 0, lp = 0;
		bool found = false;
		list[0] = 0;
		for (unsigned d = 0; d < sizeof(pdm_domains) / sizeof(pdm_domains[0]); d++) {
			if (!pdm_serves(d, name)) {
				continue;
			}
			found = true;
			uint32_t i = ndom++;
			uint32_t nl = (uint32_t)strlen(pdm_domains[d].domain);
			if (i < offset || i >= PDM_LIST_MAX || list_at + 1 + nl + 9 > sizeof(r)) {
				continue;
			}
			r[list_at] = (uint8_t)nl;   /* nested QMI_STRING: u8 length, no NUL */
			memcpy(r + list_at + 1, pdm_domains[d].domain, nl);
			list_at += 1 + nl;
			memcpy(r + list_at, &pdm_domains[d].instance, 4);
			r[list_at + 4] = 0;         /* service_data_valid */
			bzero(r + list_at + 5, 4);  /* service_data */
			list_at += 9;
			cnt++;
			lp += (uint32_t)snprintf(list + lp, sizeof(list) - lp, "%s%s/%u",
			    cnt > 1 ? ", " : "", pdm_domains[d].domain, pdm_domains[d].instance);
			lp = MIN(lp, (uint32_t)sizeof(list) - 1);
		}
		r[n] = 0x10;                /* total_domains */
		memcpy(r + n + 1, &two, 2);
		memcpy(r + n + 3, &ndom, 2);
		r[n + 5] = 0x11;            /* db_rev_count */
		memcpy(r + n + 6, &two, 2);
		memcpy(r + n + 8, &rev, 2);
		n = hdr;
		if (found) {
			/* domain_list_valid whenever the service is known, even past the offset (qcom_pd_mapper.c) */
			uint16_t tlen = (uint16_t)(list_at - cnt_at);
			r[hdr] = 0x12;
			memcpy(r + hdr + 1, &tlen, 2);
			r[cnt_at] = (uint8_t)cnt;
			n = list_at;
		}
		printf("SWEET IPC: pd-mapper: \"%s\" offset %u -> %u of %u domains%s%s\n", name, offset, cnt, ndom,
		    cnt ? ": " : "", list);
		ipc_note(" pdm %s+%u->%u/%u;", name, offset, cnt, ndom);
		break;
	}
	case PDM_PFR:                   /* service (TLV 1) and reason (TLV 2) of a protection-domain crash */
		printf("SWEET IPC: pd-mapper: PD failure report from %s: \"%s\"\n", name, reason);
		ipc_note(" PFR %s \"%s\";", name, reason);
		r[n] = 2;
		memcpy(r + n + 1, &four, 2);
		memcpy(r + n + 3, &res, 2);
		memcpy(r + n + 5, &err, 2);
		n += 7;
		break;
	default:
		printf("SWEET IPC: pd-mapper: unknown request %#x (%u bytes)\n", msg, len);
		ipc_note(" pdm-unknown %#x;", msg);
		return;
	}
	uint16_t body = (uint16_t)(n - 7);
	memcpy(r + 5, &body, 2);
	(void)ipc_qrtr_send(Q_DATA, QRTR_PDM_PORT, node, port, r, n);
	sweet_log_sync();
}

/*
 * ---- WLFW client (sweetwlfw=1): the host side of QMI service 0x45 that the modem's WLAN PD offers, in the
 * order of Linux drivers/net/wireless/ath/ath10k/qmi.c (mainline, beryllium sets qcom,snoc-host-cap-skip-quirk):
 * IND_REGISTER -> MSA_INFO -> hyp-assign of the MSA regions -> MSA_READY -> CAP; on the MSA_READY indication
 * the board data (bdwlan.* from the modem partition, read-only) -> CAL_REPORT; then the FW_READY indication.
 * It stops there: WLAN_CFG + mode ON need the copy engines (next step). The WCN3990 rails are voted on first
 * (ath10k_hw_power_on at probe); like the Bluetooth stage, they are never voted off.
 */
#define WLFW_PORT_LOCAL         0x4003u         /* our client socket (qmi_handle_init) */
#define WLFW_MSA_PA             0x97d00000ull   /* SM7150 sweet wlan_msa_region @ 0x97d00000, 0x180000 */
#define WLFW_MSA_SIZE           0x180000u
#define WLFW_CLIENT_ID          0x4b4e454cu     /* ATH10K_QMI_CLIENT_ID */
#define WLFW_MAX_DATA           6144u           /* QMI_WLFW_MAX_DATA_SIZE_V01 */
#define WLFW_TIMEOUT_MS         30000u         /* ATH10K_QMI_TIMEOUT */
#define SCM_VMID_WLAN           0x18u
#define SCM_VMID_WLAN_CE        0x19u
enum { WF_IND_REGISTER = 0x20, WF_FW_READY_IND = 0x21, WF_CAP = 0x24, WF_BDF_DOWNLOAD = 0x25, WF_CAL_REPORT = 0x26,
       WF_MSA_READY_IND = 0x2b, WF_MSA_INFO = 0x2d, WF_MSA_READY = 0x2e };
enum { WS_OFF, WS_IND, WS_MSA_INFO, WS_MSA_READY, WS_CAP, WS_WAIT_MSA_IND, WS_BDF, WS_CAL, WS_WAIT_FW_READY, WS_READY,
       WS_CFG, WS_MODE, WS_CE, WS_HTC_READY, WS_HTC_CONNECT, WS_WMI_WAIT_SVC, WS_WMI_SVC_READY, WS_WMI_INIT,
       WS_WMI_READY, WS_SCAN_SETUP, WS_SCANNING, WS_SCAN_DONE, WS_MODE_OFF, WS_FAILED };
static const char *const wf_state_name[] = { "off", "ind-register", "msa-info", "msa-ready", "cap", "wait msa-ready-ind",
	                                     "bdf", "cal-report", "wait fw-ready-ind", "FW READY", "wlan-cfg", "mode-on",
	                                     "wait HTC ready", "HTC READY", "HTC connect", "wait WMI service-ready",
	                                     "WMI service-ready", "WMI init", "WMI READY", "scan setup", "scanning",
	                                     "scan done", "mode-off", "failed" };

static struct {
	int state;
	uint32_t node, port;            /* the WLFW server */
	uint16_t txn;
	uint16_t pending;               /* message id of the outstanding request, 0 = none */
	uint64_t sent_ms;
	bool msa_ind, fw_ready;
	unsigned nreg;
	struct {
		uint64_t addr;
		uint32_t size;
		uint8_t secure;
		bool assigned;
	} reg[2];
	uint32_t chip_id, chip_family, board_id, soc_id, fw_version;
	char timestamp[33], build_id[129], bdf_name[16];
	uint8_t *bdf, *buf;
	uint32_t bdf_len, bdf_seg, bdf_off;
} wf;

static void
wf_tlv(uint8_t *b, uint32_t *n, uint8_t type, const void *v, uint16_t len)
{
	b[*n] = type;
	memcpy(b + *n + 1, &len, 2);
	memcpy(b + *n + 3, v, len);
	*n += 3u + len;
}

/* one request from our client port; the response is matched by message id and transaction */
static void
wf_request(uint16_t msg, uint8_t *b, uint32_t n, int next)
{
	uint16_t body = (uint16_t)(n - 7);
	wf.txn = (uint16_t)(wf.txn + 1);
	if (wf.txn == 0) {
		wf.txn = 1;
	}
	b[0] = 0;                       /* QMI_REQUEST */
	memcpy(b + 1, &wf.txn, 2);
	memcpy(b + 3, &msg, 2);
	memcpy(b + 5, &body, 2);
	wf.pending = msg;
	wf.sent_ms = ms_now_ms();
	wf.state = next;
	if (!ipc_qrtr_send(Q_DATA, WLFW_PORT_LOCAL, wf.node, wf.port, b, n)) {
		printf("SWEET IPC: wlfw: request %#x not sent\n", msg);
		wf.state = WS_FAILED;
	}
}

static void
wf_fail(const char *why, uint16_t err)
{
	printf("SWEET IPC: wlfw: %s (error %u): client stops in state %s\n", why, err, wf_state_name[wf.state]);
	scan_flush_notify(why);
	ipc_note(" wlfw FAIL %s/%u in %s;", why, err, wf_state_name[wf.state]);
	wf.state = WS_FAILED;
	wf.pending = 0;
}

/* the WCN3990 rails of the beryllium &wifi node, in ath10k's vreg order */
static bool
wf_rails(void)
{
	static const struct { const char *res; unsigned mv; } r[] = {
		{ "ldoa5", 800 }, { "ldoa7", 1800 }, { "ldoa17", 1304 }, { "ldoa25", 3300 }, { "ldoa23", 3300 },
	};
	char log[96];
	uint32_t lp = 0;
	bool ok = true;
	for (unsigned k = 0; ok && k < sizeof(r) / sizeof(r[0]); k++) {
		int err = sweet_rpmh_vreg_set(r[k].res, r[k].mv, true);
		lp += (uint32_t)snprintf(log + lp, sizeof(log) - lp, " %s=%d", r[k].res, err);
		lp = MIN(lp, (uint32_t)sizeof(log) - 1);
		ok = err == 0;
		wl_sleep(2);
	}
	printf("SWEET IPC: wlfw: WCN3990 rails voted on:%s%s\n", log, ok ? "" : ": FAILED, no WLFW client (ath10k probe fails)");
	/*
	 * sweetrfclk=1: then the reference clock, as ath10k_hw_power_on() enables cxo_ref_clk_pin (RPMH_RF_CLK2) right
	 * after the regulators. Off by default to compare scans with and without it (boot 47 had none).
	 */
	int rfclk = wl_gate("sweetrfclk");
	if (ok && rfclk == 1) {
		int err = sweet_rpmh_rfclk_enable("rfclka2");
		printf("SWEET IPC: wlfw: RF reference clock rfclka2 -> %d\n", err);
		ipc_note(" rfclk %d;", err);
		ok = err == 0;
	}
	return ok;
}

static void
wf_ind_register(void)
{
	uint8_t one = 1, *b = wf.buf;
	uint32_t n = 7, id = WLFW_CLIENT_ID;
	wf_tlv(b, &n, 0x10, &one, 1);   /* fw_ready_enable */
	wf_tlv(b, &n, 0x13, &one, 1);   /* msa_ready_enable */
	wf_tlv(b, &n, 0x15, &id, 4);    /* client_id */
	wf_request(WF_IND_REGISTER, b, n, WS_IND);
}

/* board data: bdwlan.bNN (id < 0xff), bdwlan.NNN (3 hex digits), else or when missing bdwlan.bin (cnss naming) */
static bool
wf_bdf_load(void)
{
	char path[32];
	uint32_t cl = 0, size = 0;
	if (wf.board_id < 0xff) {
		snprintf(wf.bdf_name, sizeof(wf.bdf_name), "bdwlan.b%02x", wf.board_id);
	} else if (wf.board_id > 0xff && wf.board_id <= 0xfff) {
		snprintf(wf.bdf_name, sizeof(wf.bdf_name), "bdwlan.%03x", wf.board_id);
	} else {
		strlcpy(wf.bdf_name, "bdwlan.bin", sizeof(wf.bdf_name));
	}
	snprintf(path, sizeof(path), "image/%s", wf.bdf_name);
	if (fat_open(&ms_fat, path, &cl, &size)) {
		printf("SWEET IPC: wlfw: %s not in the modem partition, using bdwlan.bin\n", wf.bdf_name);
		strlcpy(wf.bdf_name, "bdwlan.bin", sizeof(wf.bdf_name));
		if (fat_open(&ms_fat, "image/bdwlan.bin", &cl, &size)) {
			return false;
		}
	}
	if (size == 0 || size > 0x40000 || !(wf.bdf = kalloc_data(size, Z_WAITOK))) {
		return false;
	}
	if (fat_read_chain(&ms_fat, cl, 0, wf.bdf, size)) {
		kfree_data(wf.bdf, size);
		wf.bdf = NULL;
		return false;
	}
	wf.bdf_len = size;
	return true;
}

/* ath10k_qmi_bdf_dnld_send_sync(): segments of 6144 bytes, file_id 0, end on the last one */
static void
wf_bdf_next(void)
{
	uint8_t one = 1, *b = wf.buf;
	uint32_t n = 7, zero = 0;
	uint32_t left = wf.bdf_len - wf.bdf_off;
	uint16_t len = (uint16_t)MIN(left, WLFW_MAX_DATA);
	uint8_t end = left <= WLFW_MAX_DATA;
	wf_tlv(b, &n, 0x01, &one, 1);           /* valid */
	wf_tlv(b, &n, 0x10, &zero, 4);          /* file_id (enum, s32) */
	wf_tlv(b, &n, 0x11, &wf.bdf_len, 4);    /* total_size */
	wf_tlv(b, &n, 0x12, &wf.bdf_seg, 4);    /* seg_id */
	b[n] = 0x13;                            /* data: u16 length, then the bytes */
	uint16_t tl = (uint16_t)(2 + len);
	memcpy(b + n + 1, &tl, 2);
	memcpy(b + n + 3, &len, 2);
	memcpy(b + n + 5, wf.bdf + wf.bdf_off, len);
	n += 5u + len;
	wf_tlv(b, &n, 0x14, &end, 1);           /* end */
	wf_request(WF_BDF_DOWNLOAD, b, n, WS_BDF);
}

static void
wf_bdf_start(void)
{
	if (!wf_bdf_load()) {
		wf_fail("no board data file", 0);
		return;
	}
	printf("SWEET IPC: wlfw: board id %#x -> %s (%u bytes) from the modem partition\n", wf.board_id, wf.bdf_name,
	    wf.bdf_len);
	ipc_note(" wlfw bdf %s %u;", wf.bdf_name, wf.bdf_len);
	wf.bdf_seg = 0;
	wf.bdf_off = 0;
	wf_bdf_next();
}

/* qcom_scm_assign_mem() of one MSA region: HLOS -> MSS_MSA + WLAN (+ WLAN_CE unless secure), and back */
static bool
wf_msa_assign(unsigned k, bool to_wlan)
{
	uint32_t h = SCM_VMID_HLOS, rw = SCM_PERM_RW;
	uint32_t vm[3] = { SCM_VMID_MSS_MSA, SCM_VMID_WLAN, SCM_VMID_WLAN_CE }, perm[3] = { rw, rw, rw };
	unsigned cnt = wf.reg[k].secure ? 2 : 3;
	if (to_wlan) {
		return ms_assign_list("wlan msa", wf.reg[k].addr, wf.reg[k].size, &h, 1, vm, perm, cnt);
	}
	return ms_assign_list("wlan msa back", wf.reg[k].addr, wf.reg[k].size, vm, cnt, &h, &rw, 1);
}

/*
 * ---- data path (sweetce=1, after FW READY): ath10k snoc.c ath10k_snoc_hif_power_up() + hif_start(). The WLAN DMA
 * streams (iommus = <&apps_smmu 0x40 0x1>) get the shared identity-mapping SMMU bank first (an unmatched stream faults
 * and resets the SoC), then WLAN_CFG (the target CE, service and shadow tables of snoc.c), WLAN_MODE mission, and
 * only after the mode-ON response the copy engines (the CE block is powered by then, as in Linux): read indices in
 * DDR, source rings CE0 (HTC control) / CE3 (WMI), destination rings CE1 (HTT + HTC control) / CE2 (WMI + HTC
 * control) with buffers posted. Polled (no CE interrupts) until the target's first HTC message, HTC READY; nothing
 * is sent on the rings yet. WLAN_MODE off again before the modem stops. All DMA memory is a fixed slice below 4 GiB
 * outside xnu's RAM (like the MPSS metadata at 0xe0000000), mapped non-cacheable, IOVA == PA.
 */
#define WCE_MEMBASE_PA          0x18800000ull   /* &wifi reg "membase", icnss at 0x18800000 8MiB */
#define WCE_MEMBASE_LEN         0x250000u       /* through the CE wrap registers at 0x24c000 */
/* SM7150 / sweet: WCE pool at low RAM; candidate 0xe0100000 stays (same addr range as beryllium) */
#define WCE_POOL_PA             0xe0100000ull
#define WCE_POOL_LEN            0xc00000u       /* rings + buffers, host memory +1..4 MiB, HTT RX +4..12 MiB */
#define WCE_HOSTMEM_END         0x400000u
#define HTT_FRAG_OFF            0x400000u       /* frag desc bank: 1056 x 72 bytes */
#define HTT_RXRING_OFF          0x420000u       /* RX ring: 2048 x le64 buffer addresses */
#define HTT_ALLOC_IDX_OFF       0x424000u       /* the host's alloc index word (fw_idx_shadow_reg) */
#define HTT_RXBUF_OFF           0x800000u       /* 2048 buffers of 2048 bytes */
#define HTT_RX_RING_SIZE        2048u
#define HTT_RX_BUF_SIZE         2048u
#define HTT_FRAG_DESCS          1056u           /* max_num_pending_tx = TARGET_TLV_NUM_MSDU_DESC */
#define HTT_FRAG_DESC_SIZE      72u             /* sizeof(struct htt_msdu_ext_desc_64) */
#define WCE_BASE(ce)            (0x240000u + (ce) * 0x1000u)    /* wcn3990_regs ce0..ce11_base_address */
#define WCE_RRI_LOW             0x24c004u       /* wcn3990_ce_regs ce_rri_low / high */
#define WCE_RRI_HIGH            0x24c008u
#define CE_SR_BA_LO             0x00u
#define CE_SR_BA_HI             0x04u
#define CE_SR_SIZE              0x08u
#define CE_DR_BA_LO             0x0cu
#define CE_DR_BA_HI             0x10u
#define CE_DR_SIZE              0x14u
#define CE_CTRL1                0x18u
#define CE_SR_WR_IDX            0x3cu
#define CE_DST_WR_IDX           0x40u
#define CE_CURRENT_SRRI         0x44u
#define CE_CURRENT_DRRI         0x48u
#define CE_SRC_WM               0x4cu
#define CE_DST_WM               0x50u
#define CE_CTRL1_DMAX           0xffffu
#define CE_CTRL1_SRC_SWAP       (1u << 17)
#define CE_CTRL1_DST_SWAP       (1u << 18)
#define CE_CTRL1_UPD            (1u << 19)      /* wcn3990_ctrl1_upd: read indices to DDR */
#define CE_ADDR_HI              0x1fu           /* CE_DESC_ADDR_HI_MASK */
#define CE_RX_BUF               2048u
#define WF_WLAN_MODE            0x22u
#define WF_WLAN_CFG             0x23u

/* target_ce_config_wlan: pipe, dir (1 in, 2 out, 3 inout, 4 host only), nentries, nbytes_max, flags (8 = no intr) */
static const uint32_t wce_tgt[12][5] = {
	{ 0, 2, 32, 2048, 0 }, { 1, 1, 32, 2048, 0 }, { 2, 1, 64, 2048, 0 }, { 3, 2, 32, 2048, 0 },
	{ 4, 2, 256, 256, 8 }, { 5, 2, 1024, 64, 8 }, { 6, 3, 32, 16384, 0 }, { 7, 4, 0, 0, 8 },
	{ 8, 1, 32, 2048, 0 }, { 9, 1, 32, 2048, 0 }, { 10, 1, 32, 2048, 0 }, { 11, 1, 32, 2048, 0 },
};
/* target_service_to_ce_map_wlan, terminator included (ath10k sends it): service, dir, pipe */
static const uint32_t wce_svc[21][3] = {
	{ 0x104, 2, 3 }, { 0x104, 1, 2 }, { 0x102, 2, 3 }, { 0x102, 1, 2 }, { 0x101, 2, 3 }, { 0x101, 1, 2 },
	{ 0x103, 2, 3 }, { 0x103, 1, 2 }, { 0x100, 2, 3 }, { 0x100, 1, 2 }, { 0x001, 2, 0 }, { 0x001, 1, 2 },
	{ 0xfe00, 2, 0 }, { 0xfe00, 1, 2 }, { 0x300, 2, 4 }, { 0x300, 1, 1 }, { 0xfe00, 2, 5 }, { 0x301, 1, 9 },
	{ 0x302, 1, 10 }, { 0x600, 1, 11 }, { 0, 0, 0 },
};
/* target_shadow_reg_cfg_map: CE id, register (0x3c source write index, 0x40 destination write index) */
static const uint16_t wce_shadow[12][2] = {
	{ 0, 0x3c }, { 3, 0x3c }, { 4, 0x3c }, { 5, 0x3c }, { 7, 0x3c }, { 1, 0x40 },
	{ 2, 0x40 }, { 7, 0x40 }, { 8, 0x40 }, { 9, 0x40 }, { 10, 0x40 }, { 11, 0x40 },
};
/* host rings of this step: CE, entries (host side, power of 2), source?, ring offset, buffer offset, dmax */
static const struct {
	unsigned ce, n;
	bool src;
	uint32_t ring, bufs, dmax;
} wce_ring[5] = {
	{ 0, 16, true, 0x1000, 0x40000, 2048 }, { 3, 32, true, 0x2000, 0x48000, 2048 },
	{ 1, 32, false, 0x3000, 0x10000, 0 }, { 2, 64, false, 0x4000, 0x20000, 0 },
	{ 4, 64, true, 0x5000, 0x58000, 256 },  /* HTT host->target, sweetscan=1 only (CE4 dmax 256); TX_FRM: 2 each */
};
#define WCE_NRINGS              (ipc.scan ? 5u : 4u)

struct wce_desc {                       /* struct ce_desc_64 */
	uint64_t addr;
	uint16_t nbytes;
	uint16_t flags;
	uint32_t hash;
};

static struct {
	vm_offset_t regs, pool;
	bool pool_ok, mode_on, mode_sent, rings;
	int prev_state;                 /* the state to report again after mode off */
	uint32_t sw[5], wr[5];
	unsigned msgs, logged, wmi_events, htt_msgs, wmi_credits, nchunks;
	uint16_t credits, credit_size, conn_svc;
	uint8_t max_ep, htc_version, htt_eid, wmi_eid, seq[8], mac[6];
	bool svc_avail, ack_rssi, ext_addr;
	uint32_t svc[32];               /* the SERVICE_READY ARRAY_UINT32 as sent */
	uint32_t svc_bytes;             /* its TLV length: the "len" of WMI_SERVICE_IS_ENABLED */
	struct {
		uint32_t req_id, len;
		uint64_t pa;
	} chunk[16];
} wce;

/* the SMMU bank and the DMA pool, before WLAN_CFG */
static bool
wce_prepare(void)
{
	/* SM7150 / sweet: WLAN SIDs are 0x240 and 0x241 (mask 1), not 0x40/0x41 (SDM845) */
	int e0 = sweet_smmu_map_sid(0x240), e1 = sweet_smmu_map_sid(0x241);
	printf("SWEET IPC: wce: apps_smmu WLAN streams 0x240 -> %d, 0x241 -> %d (0 = identity bank)\n", e0, e1);
	if (e0 || e1) {
		return false;
	}
	if (!wce.pool) {
		wce.pool = ml_io_map_unmappable(WCE_POOL_PA, WCE_POOL_LEN, VM_WIMG_WCOMB);
	}
	if (!wce.pool) {
		printf("SWEET IPC: wce: DMA pool mapping failed\n");
		return false;
	}
	bzero((void *)wce.pool, WCE_POOL_LEN);
	__asm__ volatile ("dsb sy" ::: "memory");
	wce.pool_ok = true;
	return true;
}

static void
wce_send_cfg(void)
{
	uint8_t *b = wf.buf;
	uint32_t n = 7;
	b[n] = 0x11;                            /* tgt_cfg: u8 count, 12 x 5 u32 */
	uint16_t l = 1 + 12 * 20;
	memcpy(b + n + 1, &l, 2);
	b[n + 3] = 12;
	memcpy(b + n + 4, wce_tgt, sizeof(wce_tgt));
	n += 3u + l;
	b[n] = 0x12;                            /* svc_cfg: u8 count, 21 x 3 u32 */
	l = 1 + 21 * 12;
	memcpy(b + n + 1, &l, 2);
	b[n + 3] = 21;
	memcpy(b + n + 4, wce_svc, sizeof(wce_svc));
	n += 3u + l;
	b[n] = 0x13;                            /* shadow_reg: u8 count, 12 x 2 u16 */
	l = 1 + 12 * 4;
	memcpy(b + n + 1, &l, 2);
	b[n + 3] = 12;
	memcpy(b + n + 4, wce_shadow, sizeof(wce_shadow));
	n += 3u + l;
	wf_request(WF_WLAN_CFG, b, n, WS_CFG);
}

static void
wce_send_mode(uint32_t mode, int next)
{
	uint8_t zero = 0;
	uint32_t n = 7;
	if (mode == 0) {
		wce.mode_sent = true;
	}
	wf_tlv(wf.buf, &n, 0x01, &mode, 4);     /* mode: 0 mission, 4 off */
	wf_tlv(wf.buf, &n, 0x10, &zero, 1);     /* hw_debug */
	wf_request(WF_WLAN_MODE, wf.buf, n, next);
}

static struct wce_desc *
wce_desc(unsigned r, uint32_t i)
{
	return (struct wce_desc *)(wce.pool + wce_ring[r].ring) + i;
}

/* ath10k_ce_alloc_rri() + ath10k_ce_init_src_ring() / ath10k_ce_init_dest_ring() + ath10k_snoc_rx_post() */
static bool
wce_up(void)
{
	if (!wce.regs) {
		wce.regs = ml_io_map(WCE_MEMBASE_PA, WCE_MEMBASE_LEN);
	}
	if (!wce.regs) {
		return false;
	}
	vm_offset_t m = wce.regs;
	/* the first access to the CE block: a NoC timeout here would freeze the SoC (as it would in Linux) */
	printf("SWEET IPC: wce: mode on: first access to the CE registers at %#llx\n", WCE_MEMBASE_PA + WCE_BASE(0));
	sweet_log_sync();
	wl_sleep(200);
	wl_wr(m, WCE_RRI_LOW, (uint32_t)WCE_POOL_PA);
	wl_wr(m, WCE_RRI_HIGH, (uint32_t)(WCE_POOL_PA >> 32) & CE_ADDR_HI);
	for (unsigned ce = 0; ce < 12; ce++) {
		wl_wr(m, WCE_BASE(ce) + CE_CTRL1, wl_rd(m, WCE_BASE(ce) + CE_CTRL1) | CE_CTRL1_UPD);
	}
	for (unsigned r = 0; r < WCE_NRINGS; r++) {
		uint32_t b = WCE_BASE(wce_ring[r].ce), n = wce_ring[r].n, mask = n - 1;
		uint64_t pa = WCE_POOL_PA + wce_ring[r].ring;
		uint32_t c1 = wl_rd(m, b + CE_CTRL1);
		if (wce_ring[r].src) {
			wce.sw[r] = wl_rd(m, b + CE_CURRENT_SRRI) & mask;
			wce.wr[r] = wl_rd(m, b + CE_SR_WR_IDX) & mask;
			wl_wr(m, b + CE_SR_BA_LO, (uint32_t)pa);
			wl_wr(m, b + CE_SR_BA_HI, (wl_rd(m, b + CE_SR_BA_HI) & ~CE_ADDR_HI) | ((uint32_t)(pa >> 32) & CE_ADDR_HI));
			wl_wr(m, b + CE_SR_SIZE, n);
			wl_wr(m, b + CE_CTRL1, (c1 & ~(CE_CTRL1_DMAX | CE_CTRL1_SRC_SWAP)) | (wce_ring[r].dmax & CE_CTRL1_DMAX));
			wl_wr(m, b + CE_SRC_WM, (wl_rd(m, b + CE_SRC_WM) & ~0xffffffffu) | (n & 0xffff));
		} else {
			wce.sw[r] = wl_rd(m, b + CE_CURRENT_DRRI) & mask;
			wce.wr[r] = wl_rd(m, b + CE_DST_WR_IDX) & mask;
			wl_wr(m, b + CE_DR_BA_LO, (uint32_t)pa);
			wl_wr(m, b + CE_DR_BA_HI, (wl_rd(m, b + CE_DR_BA_HI) & ~CE_ADDR_HI) | ((uint32_t)(pa >> 32) & CE_ADDR_HI));
			wl_wr(m, b + CE_DR_SIZE, n);
			wl_wr(m, b + CE_CTRL1, c1 & ~CE_CTRL1_DST_SWAP);
			wl_wr(m, b + CE_DST_WM, (wl_rd(m, b + CE_DST_WM) & ~0xffffffffu) | (n & 0xffff));
			/* fill the free slots (CE_RING_DELTA(mask, wr, sw - 1): a full ring keeps one empty); slot i uses buffer i */
			uint32_t wr = wce.wr[r], nfree = (wce.sw[r] - 1 - wr) & mask;
			for (uint32_t k = 0; k < nfree; k++) {
				struct wce_desc *d = wce_desc(r, wr);
				d->addr = (WCE_POOL_PA + wce_ring[r].bufs + (uint64_t)wr * CE_RX_BUF) & 0x7ffffffffull;
				d->nbytes = 0;
				wr = (wr + 1) & mask;
			}
			__asm__ volatile ("dsb sy" ::: "memory");
			wce.wr[r] = wr;
			wl_wr(m, b + CE_DST_WR_IDX, wr);
		}
		printf("SWEET IPC: wce: CE%u %s ring %u entries at %#llx: sw %u wr %u, ctrl1 %#x\n", wce_ring[r].ce,
		    wce_ring[r].src ? "source" : "destination", n, pa, wce.sw[r], wce.wr[r], wl_rd(m, b + CE_CTRL1));
	}
	wce.rings = true;
	return true;
}

/*
 * ---- HTC + WMI (sweetwmi=1, after HTC READY): ath10k core.c ath10k_core_start() order: HTC connect HTT_DATA_MSG
 * (no credit flow), HTC connect WMI_CONTROL (credit flow, the one transmit credit: WCN3990 does not use the
 * firmware's credit count), HTC SETUP_COMPLETE_EX; then the target's WMI SERVICE_READY event (capabilities, host
 * memory requests), host memory from the pool, WMI INIT (wmi-tlv.c gen_init: ABI version, resource config, memory
 * chunks), and the WMI READY event (MAC address). Messages go out on CE0 (HTC control) / CE3 (WMI) with the write
 * index through the shadow registers (shadow_reg_support), come back on CE2; HTT messages on CE1 are only logged.
 */
#define WCE_HOSTMEM_OFF         0x100000u       /* host memory chunks: pool + 1 MiB .. pool end */
#define HTC_SVC_RSVD_CTRL       0x0001u
#define HTC_SVC_WMI_CONTROL     0x0100u
#define HTC_SVC_HTT_DATA        0x0300u
#define WMI_TLV_ARRAY_UINT32    16u
#define WMI_TLV_ARRAY_STRUCT    18u
#define WMI_TLV_SVC_READY_EV    32u
#define WMI_TLV_HAL_REG_CAPS    33u
#define WMI_TLV_HOST_MEM_REQ    34u
#define WMI_TLV_READY_EV        35u
#define WMI_TLV_INIT_CMD        74u
#define WMI_TLV_RESOURCE_CONFIG 75u
#define WMI_TLV_HOST_MEM_CHUNK  76u
#define WMI_TLV_SVC_AVAIL_EV    559u
#define WMI_TLV_ABI_NS0         0x5f414351u     /* "QCA_" */
#define WMI_TLV_ABI_NS1         0x00004c4du     /* "ML" */

struct wmi_rsrc_cfg {                   /* struct wmi_tlv_resource_config */
	uint32_t num_vdevs, num_peers, num_offload_peers, num_offload_reorder_bufs, num_peer_keys, num_tids,
	    ast_skid_limit, tx_chain_mask, rx_chain_mask, rx_timeout_pri[4], rx_decap_mode, scan_max_pending_reqs,
	    bmiss_offload_max_vdev, roam_offload_max_vdev, roam_offload_max_ap_profiles, num_mcast_groups,
	    num_mcast_table_elems, mcast2ucast_mode, tx_dbg_log_size, num_wds_entries, dma_burst_size, mac_aggr_delim,
	    rx_skip_defrag_timeout_dup_detection_check, vow_config, gtk_offload_max_vdev, num_msdu_desc,
	    max_frag_entries, num_tdls_vdevs, num_tdls_conn_table_entries, beacon_tx_offload_max_vdev,
	    num_multicast_filter_entries, num_wow_filters, num_keep_alive_pattern, keep_alive_pattern_size,
	    max_tdls_concurrent_sleep_sta, max_tdls_concurrent_buffer_sta, wmi_send_separate, num_ocb_vdevs,
	    num_ocb_channels, num_ocb_schedules, host_capab;
};

/* HTC send (ath10k_htc_send + ath10k_ce_send_nolock_64 + the shadow write index): r = 0 for CE0, 1 for CE3 */
static bool
wce_send(unsigned r, uint8_t eid, const void *payload, uint32_t plen)
{
	if (!wce.rings || r >= WCE_NRINGS || !wce_ring[r].src || 8 + plen > wce_ring[r].dmax) {
		return false;
	}
	if (eid && eid == wce.wmi_eid) {
		if (!wce.wmi_credits) {
			return false;           /* one WMI command in flight: wait for the credit report */
		}
	}
	uint32_t b = WCE_BASE(wce_ring[r].ce), mask = wce_ring[r].n - 1, wr = wce.wr[r];
	uint32_t srri = wl_rd(wce.regs, b + CE_CURRENT_SRRI) & mask;
	if (((srri - 1 - wr) & mask) == 0) {
		printf("SWEET IPC: wmi: CE%u source ring full\n", wce_ring[r].ce);
		return false;
	}
	uint8_t *buf = (uint8_t *)(wce.pool + wce_ring[r].bufs + (uint64_t)wr * CE_RX_BUF);
	uint16_t l = (uint16_t)plen;
	buf[0] = eid;
	buf[1] = eid != 0 && eid == wce.wmi_eid ? 1 : 0;   /* NEED_CREDIT_UPDATE on the credit-flow endpoint */
	memcpy(buf + 2, &l, 2);
	buf[4] = 0;
	buf[5] = wce.seq[eid & 7]++;
	buf[6] = 0;
	buf[7] = 0;
	memcpy(buf + 8, payload, plen);
	struct wce_desc *d = wce_desc(r, wr);
	d->addr = (WCE_POOL_PA + wce_ring[r].bufs + (uint64_t)wr * CE_RX_BUF) & 0x7ffffffffull;
	d->nbytes = (uint16_t)(8 + plen);
	d->flags = (uint16_t)(((uint32_t)eid << 4) & 0xfff0);  /* transfer id = endpoint (CE_DESC_FLAGS_META_DATA) */
	d->hash = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	wr = (wr + 1) & mask;
	wce.wr[r] = wr;
	/* shadow_sr_wr_ind_addr(): CE0 0x32000, CE3 0x3200c, CE4 0x32010 */
	wl_wr(wce.regs, wce_ring[r].ce == 0 ? 0x32000u : (wce_ring[r].ce == 3 ? 0x3200cu : 0x32010u), wr);
	if (eid && eid == wce.wmi_eid) {
		wce.wmi_credits--;
	}
	return true;
}

static void
wmi_connect(uint16_t svc)
{
	uint8_t m[8] = { 2, 0 };                        /* CONNECT_SERVICE: id, service, flags, pad */
	uint16_t flags = svc == HTC_SVC_WMI_CONTROL ? (uint16_t)(1u << 8) : (uint16_t)(1u << 3);
	memcpy(m + 2, &svc, 2);
	memcpy(m + 4, &flags, 2);
	wce.conn_svc = svc;
	if (!wce_send(0, 0, m, sizeof(m))) {
		wf_fail("HTC connect not sent", 0);
		return;
	}
	wf.state = WS_HTC_CONNECT;
	wf.sent_ms = ms_now_ms();
}

/*
 * wmi_tlv_svc_map(): WMI_SERVICE_IS_ENABLED (service < len: word service / 4, bit service % 4, the legacy packing)
 * or WMI_TLV_EXT_SERVICE_IS_ENABLED (len <= service < 256: word (service - len) / 32, bit (service - len) % 32), with
 * len = the bitmap's TLV length in bytes, exactly as ath10k evaluates them.
 */
static bool
wmi_svc_on(uint32_t id)
{
	uint32_t len = wce.svc_bytes, words = MIN(len / 4, 32u), w;
	if (id < len) {
		w = id / 4;
		return w < words && ((wce.svc[w] >> (id % 4)) & 1);
	}
	if (id >= 256) {
		return false;
	}
	w = (id - len) / 32;
	return w < words && ((wce.svc[w] >> ((id - len) % 32)) & 1);
}

/* WMI INIT (ath10k_wmi_tlv_op_gen_init) with the host memory chunks of the service-ready event */
static void
wmi_send_init(void)
{
	uint8_t c[4 + 4 + 28 + 4 + sizeof(struct wmi_rsrc_cfg) + 4 + 16 * 20];
	uint32_t n = 0, cmd = 0x1, v;           /* WMI_TLV_INIT_CMDID, no platform bits */
	uint16_t tl, tg;
	memcpy(c, &cmd, 4);
	n = 4;
	tl = 28;
	tg = WMI_TLV_INIT_CMD;
	memcpy(c + n, &tl, 2);
	memcpy(c + n + 2, &tg, 2);
	uint32_t abi[7] = { 0x01000000u, 53, WMI_TLV_ABI_NS0, WMI_TLV_ABI_NS1, 0, 0, wce.nchunks };
	memcpy(c + n + 4, abi, 28);
	n += 4 + 28;
	struct wmi_rsrc_cfg cfg;
	memset(&cfg, 0, sizeof(cfg));
	bool reorder = wmi_svc_on(65);          /* WMI_TLV_SERVICE_RX_FULL_REORDER */
	cfg.num_vdevs = 4;                      /* TARGET_TLV_NUM_VDEVS */
	cfg.num_peers = 33;                     /* hw_params num_peers TARGET_HL_TLV_NUM_PEERS */
	cfg.ast_skid_limit = 16;
	cfg.num_wds_entries = 2;
	cfg.num_offload_peers = reorder ? 4 : 0;
	cfg.num_offload_reorder_bufs = reorder ? 4 : 0;
	cfg.num_peer_keys = 2;
	cfg.num_tids = 33 * 2;
	cfg.tx_chain_mask = 7;
	cfg.rx_chain_mask = 7;
	cfg.rx_timeout_pri[0] = 0x64;
	cfg.rx_timeout_pri[1] = 0x64;
	cfg.rx_timeout_pri[2] = 0x64;
	cfg.rx_timeout_pri[3] = 0x28;
	cfg.rx_decap_mode = 1;                  /* ATH10K_HW_TXRX_NATIVE_WIFI */
	cfg.scan_max_pending_reqs = 4;
	cfg.bmiss_offload_max_vdev = 4;
	cfg.roam_offload_max_vdev = 4;
	cfg.roam_offload_max_ap_profiles = 8;
	cfg.tx_dbg_log_size = 0x400;
	cfg.gtk_offload_max_vdev = 2;
	cfg.num_msdu_desc = 1024 + 32;          /* TARGET_TLV_NUM_MSDU_DESC */
	cfg.max_frag_entries = 2;
	cfg.num_tdls_vdevs = 1;
	cfg.num_tdls_conn_table_entries = 0x20;
	cfg.beacon_tx_offload_max_vdev = 2;
	cfg.num_multicast_filter_entries = 5;
	cfg.num_wow_filters = 22;               /* TARGET_TLV_NUM_WOW_PATTERNS */
	cfg.num_keep_alive_pattern = 6;
	cfg.max_tdls_concurrent_sleep_sta = 1;
	cfg.max_tdls_concurrent_buffer_sta = 1;
	cfg.host_capab = 1u << 9;               /* WMI_TLV_FLAG_MGMT_BUNDLE_TX_COMPL */
	if (wce.ack_rssi) {
		cfg.host_capab |= 1u << 18;     /* WMI_RSRC_CFG_FLAG_TX_ACK_RSSI */
	}
	tl = sizeof(cfg);
	tg = WMI_TLV_RESOURCE_CONFIG;
	memcpy(c + n, &tl, 2);
	memcpy(c + n + 2, &tg, 2);
	memcpy(c + n + 4, &cfg, sizeof(cfg));
	n += 4 + (uint32_t)sizeof(cfg);
	tl = (uint16_t)(wce.nchunks * 20);
	tg = WMI_TLV_ARRAY_STRUCT;
	memcpy(c + n, &tl, 2);
	memcpy(c + n + 2, &tg, 2);
	n += 4;
	for (unsigned k = 0; k < wce.nchunks; k++) {
		uint32_t ch[4] = { wce.chunk[k].req_id, (uint32_t)wce.chunk[k].pa, wce.chunk[k].len,
			           wce.ext_addr ? (uint32_t)(wce.chunk[k].pa >> 32) : 0 };
		tl = 16;
		tg = WMI_TLV_HOST_MEM_CHUNK;
		memcpy(c + n, &tl, 2);
		memcpy(c + n + 2, &tg, 2);
		memcpy(c + n + 4, ch, 16);
		n += 20;
	}
	v = n;
	printf("SWEET IPC: wmi: INIT (%u bytes, %u memory chunks, rx reorder offload %s, tx ack rssi %s)\n", v,
	    wce.nchunks, reorder ? "on" : "off", wce.ack_rssi ? "on" : "off");
	if (!wce_send(1, wce.wmi_eid, c, n)) {
		wf_fail("WMI INIT not sent", 0);
		return;
	}
	wf.state = WS_WMI_INIT;
	wf.sent_ms = ms_now_ms();
}

/* SERVICE_READY (ath10k_wmi_tlv_op_pull_svc_rdy_ev): ABI check, capabilities, service map, memory requests */
static void
wmi_service_ready(const uint8_t *t, uint32_t len)
{
	const uint8_t *ev = NULL, *reg = NULL, *bmap = NULL, *reqs = NULL;
	uint16_t evl = 0, regl = 0, bmapl = 0, reqsl = 0;
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, t + o, 2);
		memcpy(&tag, t + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		const uint8_t *v = t + o + 4;
		if (tag == WMI_TLV_SVC_READY_EV) {
			ev = v;
			evl = l;
		} else if (tag == WMI_TLV_HAL_REG_CAPS) {
			reg = v;
			regl = l;
		} else if (tag == WMI_TLV_ARRAY_UINT32 && !bmap) {
			bmap = v;
			bmapl = l;
		} else if (tag == WMI_TLV_ARRAY_STRUCT) {
			reqs = v;
			reqsl = l;
		}
		o += 4 + l;
	}
	uint32_t e[22];
	memset(e, 0, sizeof(e));
	if (!ev || evl < 88 || !reg || regl < 36 || !bmap || !reqs) {
		wf_fail("malformed WMI SERVICE_READY", 0);
		return;
	}
	memcpy(e, ev, 88);                      /* fw_build_vers, abi[6], phy_cap, max_frag, rf_chains, ht, vht, vht_mcs,
	                                         * min_tx, max_tx, sys_cap, min_pkt, max_bcn_ie, num_mem_reqs, max_scan_chans */
	uint32_t rg[9];
	memcpy(rg, reg, 36);
	memset(wce.svc, 0, sizeof(wce.svc));
	memcpy(wce.svc, bmap, MIN((uint32_t)bmapl, (uint32_t)sizeof(wce.svc)));
	wce.svc_bytes = bmapl;
	printf("SWEET IPC: wmi: service bitmap %u bytes: %08x %08x %08x %08x %08x %08x %08x %08x ...\n", bmapl, wce.svc[0],
	    wce.svc[1], wce.svc[2], wce.svc[3], wce.svc[4], wce.svc[5], wce.svc[6], wce.svc[7]);
	printf("SWEET IPC: wmi: SERVICE_READY fw_build %#x abi %#x/%u ns %#x %#x, phy_cap %#x, %u rf chains, ht_cap %#x "
	    "vht_cap %#x, tx power %u..%u, %u memory requests; regdomain %#x, 2 GHz %u-%u, 5 GHz %u-%u\n", e[0], e[1], e[2],
	    e[3], e[4], e[7], e[9], e[10], e[11], e[13], e[14], e[18], rg[0], rg[5], rg[6], rg[7], rg[8]);
	ipc_note(" wmi svc-ready fw %#x phy %#x chains %u mem %u rd %#x;", e[0], e[7], e[9], e[18], rg[0]);
	if (e[1] != 0x01000000u || e[3] != WMI_TLV_ABI_NS0 || e[4] != WMI_TLV_ABI_NS1 || e[5] || e[6]) {
		wf_fail("WMI TLV ABI mismatch", 0);
		return;
	}
	/* the memory requests: nested TLVs of struct wlan_host_mem_req {req_id, unit_size, num_unit_info, num_units} */
	uint32_t off = WCE_HOSTMEM_OFF;
	wce.nchunks = 0;
	if (e[18] > 16) {                       /* WMI_MAX_MEM_REQS */
		wf_fail("more than 16 memory requests", 0);
		return;
	}
	for (uint32_t o = 0; o + 4 <= reqsl && wce.nchunks < 16;) {
		uint16_t l, tag;
		memcpy(&l, reqs + o, 2);
		memcpy(&tag, reqs + o + 2, 2);
		if (o + 4 + l > reqsl || tag != WMI_TLV_HOST_MEM_REQ || l < 16) {
			wf_fail("malformed memory request", 0);
			return;
		}
		uint32_t q[4];
		memcpy(q, reqs + o + 4, 16);
		uint32_t units = q[3], usize = (q[1] + 3) & ~3u;
		if (q[2] & 4) {
			units = 33 + 1;                 /* NUM_UNITS_IS_NUM_ACTIVE_PEERS, no active peers: max_num_peers + 1 */
		} else if (q[2] & 2) {
			units = 33 + 1;                 /* NUM_UNITS_IS_NUM_PEERS */
		} else if (q[2] & 1) {
			units = 4 + 1;                  /* NUM_UNITS_IS_NUM_VDEVS */
		}
		uint64_t sz = (uint64_t)units * usize;
		printf("SWEET IPC: wmi: memory request %u: id %u, %u units of %u bytes (info %#x) = %llu bytes\n",
		    wce.nchunks, q[0], units, q[1], q[2], sz);
		if (sz == 0 || sz > WCE_HOSTMEM_END - off) {
			wf_fail("memory request does not fit the pool", 0);
			return;
		}
		wce.chunk[wce.nchunks].req_id = q[0];
		wce.chunk[wce.nchunks].pa = WCE_POOL_PA + off;
		wce.chunk[wce.nchunks].len = (uint32_t)sz;
		wce.nchunks++;
		off = (uint32_t)((off + sz + 0xfff) & ~0xfffull);
		o += 4 + l;
	}
	if (wce.nchunks != e[18]) {
		printf("SWEET IPC: wmi: %u memory requests parsed, the event says %u\n", wce.nchunks, e[18]);
		wf_fail("memory request count mismatch", 0);
		return;
	}
	wf.state = WS_WMI_SVC_READY;
	wf.sent_ms = ms_now_ms();       /* SERVICE_AVAILABLE usually follows at once; INIT goes after it or 300 ms */
}

/*
 * ---- first scan (sweetscan=1, after WMI READY): what ath10k mac.c sends before a scan for a station, in order
 * (docs/WIFI_IOS26.md 5.25): HTT VERSION_REQ on CE4 (VERSION_CONF on CE1, 3 s), PDEV_SET_PARAM tx/rx chain mask
 * = 3 (2 RF chains), SCAN_CHAN_LIST, PDEV_SET_REGDOMAIN, VDEV_CREATE (station 0, the ADT's wlan local-mac-address),
 * VDEV_SET_PARAM tx_encap_type native wifi, START_SCAN. Every channel is PASSIVE: the chip only listens, nothing
 * is transmitted. One WMI command in flight (one credit, returned in HTC trailers). Beacons and probe responses
 * come back as WMI MGMT_RX events; each BSS is logged once and listed at the end. HTT RX ring / frag-desc / aggr
 * configuration are not sent (management frames come over WMI).
 */
#define SCAN_MAX_BSS            48u
static const uint8_t scan_mac[6] = { 0x02, 0x00, 0x5e, 0x77, 0xe0, 0x01 };     /* ADT arm-io/wlan local-mac-address */
/* 2.4 GHz 1-13, 5 GHz 36-64 (52-64 DFS) and 149-165: the channels of regdomain 0x809c (CN, APL1) */
static const uint16_t scan_chans[] = {
	2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
	5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320, 5745, 5765, 5785, 5805, 5825,
};
#define SCAN_NCHAN              (sizeof(scan_chans) / sizeof(scan_chans[0]))

static struct {
	unsigned step, beacons, foreign, nbss, events, chan_infos, chan_logged;
	uint64_t rx_frames, tx_frames;
	struct {
		uint32_t mhz, rx_frames, nf, rx_clear, cycles;
	} ch[SCAN_NCHAN];               /* the last COMPLETE CHAN_INFO per scanned channel */
	struct {
		uint32_t id, n;
	} ev[24];                       /* every WMI event id seen while scanning, with counts */
	unsigned nev, htt;
	uint64_t step_ms;
	bool htt_conf, started, completed, vdev;
	uint8_t htt_major, htt_minor;
	uint32_t reason;
	unsigned count;                 /* scans started since WMI READY */
	struct {
		uint8_t bssid[6];
		uint16_t mhz;
		int8_t rssi;
		uint8_t ssid_len;
		char ssid[33];          /* printable copy for the log */
		uint8_t raw_ssid[32];
		uint16_t beacon_int, cap, ie_len;
		unsigned seen;          /* scan.count when last heard */
	} bss[SCAN_MAX_BSS];
} scan;
/* the BSS cache's IEs (SCAN_MAX_BSS x SWEET_WLAN_IE_MAX) and the lock between the service thread and ioctls */
static uint8_t *scan_ie;
static LCK_GRP_DECLARE(scan_grp, "sweet_wlan_scan");
static LCK_MTX_DECLARE(scan_lock, &scan_grp);
static volatile bool scan_req;          /* sweet_80211 asked for a scan (WL2) */
static volatile bool scan_notify;       /* tell sweet_80211 when the running scan completes */

/* one WMI command: u32 id, then one TLV {u16 len, u16 tag} (more TLVs appended by the caller) */
static uint32_t
scan_cmd(uint8_t *c, uint32_t id, uint16_t tag, const void *v, uint16_t len)
{
	memcpy(c, &id, 4);
	memcpy(c + 4, &len, 2);
	memcpy(c + 6, &tag, 2);
	memcpy(c + 8, v, len);
	return 8u + len;
}

static void
scan_tlv(uint8_t *c, uint32_t *n, uint16_t tag, const void *v, uint16_t len)
{
	memcpy(c + *n, &len, 2);
	memcpy(c + *n + 2, &tag, 2);
	if (len) {
		memcpy(c + *n + 4, v, len);
	}
	*n += 4u + len;
}

/*
 * The rest of ath10k_htt_setup() after the version exchange (64-bit variants, target_64bit): FRAG_DESC_BANK_CFG,
 * the RX ring filled to HTT_RX_RING_FILL_LEVEL_DUAL_MAC (2047) with the alloc index word, RX_RING_CFG (all 16 rx
 * flags, the htt_rx_desc_v2 offsets of wcn3990_rx_desc_ops) and AGGR_CFG v2 (64 / 3). The pool is zeroed, so the
 * descriptors and every buffer's rx_attention word start at 0 as ath10k leaves them.
 */
static bool
scan_htt_setup(void)
{
	uint8_t m[64];
	/* FRAG_DESC_BANK_CFG: type, info 0, 1 bank, desc size 72, 4 x le64 bank base, 4 x {min, max} id, q_state */
	memset(m, 0, sizeof(m));
	m[0] = 6;
	m[2] = 1;
	m[3] = HTT_FRAG_DESC_SIZE;
	uint64_t bank = WCE_POOL_PA + HTT_FRAG_OFF;
	memcpy(m + 4, &bank, 8);
	uint16_t maxid = HTT_FRAG_DESCS - 1;
	memcpy(m + 36 + 2, &maxid, 2);          /* bank_id[0] = {0, 1055} */
	m[60] = 1;                              /* q_state record_size HTT_TX_Q_STATE_ENTRY_SIZE, multiplier 0 */
	if (!wce_send(4, wce.htt_eid, m, 64)) {
		return false;
	}
	/* RX ring: buffer i at pool + 8 MiB + i * 2 KiB, 2047 posted, alloc index = 2047 */
	uint64_t *ring = (uint64_t *)(wce.pool + HTT_RXRING_OFF);
	for (uint32_t i = 0; i < HTT_RX_RING_SIZE; i++) {
		ring[i] = i < HTT_RX_RING_SIZE - 1 ? WCE_POOL_PA + HTT_RXBUF_OFF + (uint64_t)i * HTT_RX_BUF_SIZE : 0;
	}
	*(volatile uint32_t *)(wce.pool + HTT_ALLOC_IDX_OFF) = HTT_RX_RING_SIZE - 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	/* RX_RING_CFG: type 2, 1 ring, rsvd; fw idx shadow paddr, ring paddr, len, bufsize, flags, idx init, offsets */
	memset(m, 0, sizeof(m));
	m[0] = 2;
	m[1] = 1;
	uint64_t idxpa = WCE_POOL_PA + HTT_ALLOC_IDX_OFF, ringpa = WCE_POOL_PA + HTT_RXRING_OFF;
	memcpy(m + 4, &idxpa, 8);
	memcpy(m + 12, &ringpa, 8);
	uint16_t r16[4] = { HTT_RX_RING_SIZE, HTT_RX_BUF_SIZE, 0xffff, HTT_RX_RING_SIZE - 1 };   /* len in entries */
	memcpy(m + 20, r16, 8);
	/* mac80211_hdr, msdu_payload, ppdu_start, ppdu_end, mpdu_start, mpdu_end, msdu_start, msdu_end, attention, frag */
	static const uint16_t offs[10] = { 74, 90, 27, 37, 4, 26, 7, 12, 1, 2 };
	memcpy(m + 28, offs, 20);
	if (!wce_send(4, wce.htt_eid, m, 48)) {
		return false;
	}
	uint8_t ag[4] = { 5, 64, 3, 0 };        /* AGGR_CFG v2: max A-MPDU 64, max A-MSDU 3 */
	if (!wce_send(4, wce.htt_eid, ag, 4)) {
		return false;
	}
	printf("SWEET IPC: scan: HTT setup sent: frag bank %u x %u at %#llx, RX ring %u (%u posted) at %#llx, aggr 64/3\n",
	    HTT_FRAG_DESCS, HTT_FRAG_DESC_SIZE, bank, HTT_RX_RING_SIZE, HTT_RX_RING_SIZE - 1, ringpa);
	ipc_note(" htt setup;");
	return true;
}

/* the next command of the sequence once the WMI credit is back; false = nothing sent this time */
static bool
scan_step(void)
{
	uint8_t c[1024];
	uint32_t n = 0;
	const char *what = NULL;
	switch (scan.step) {
	case 0: {                               /* HTT VERSION_REQ: msg type 0 + 3 pad, HTT endpoint (CE4) */
		uint8_t m[4] = { 0, 0, 0, 0 };
		if (!wce_send(4, wce.htt_eid, m, sizeof(m))) {
			return false;
		}
		printf("SWEET IPC: scan: HTT version request sent\n");
		scan.step++;
		scan.step_ms = ms_now_ms();
		wf.sent_ms = ms_now_ms();
		return true;
	}
	case 1:                                 /* wait for VERSION_CONF (ath10k: 3 s) */
		if (!scan.htt_conf && ms_now_ms() < scan.step_ms + 3000) {
			return false;
		}
		if (!scan.htt_conf) {
			printf("SWEET IPC: scan: no HTT VERSION_CONF in 3 s: continuing (scan results come over WMI)\n");
		}
		/* ath10k_htt_setup() stops when the version exchange failed: no setup without it */
		if (scan.htt_conf && wce.htt_eid && !scan_htt_setup()) {
			printf("SWEET IPC: scan: HTT setup not sent (CE4 ring full?): continuing without it\n");
		}
		scan.step++;
		return true;
	case 2:
	case 3: {                               /* PDEV_SET_PARAM tx_chain_mask (1) / rx_chain_mask (2) = 3 */
		uint32_t p[3] = { 0, scan.step == 2 ? 1u : 2u, 3 };
		n = scan_cmd(c, 0x4003, 82, p, 12);
		what = scan.step == 2 ? "pdev tx chain mask 3" : "pdev rx chain mask 3";
		break;
	}
	case 4: {                               /* SCAN_CHAN_LIST: num_scan_chans, then ARRAY_STRUCT of CHANNEL TLVs */
		uint32_t num = SCAN_NCHAN;
		n = scan_cmd(c, 0x3003, 79, &num, 4);
		uint16_t al = (uint16_t)(SCAN_NCHAN * 28), tg = 18;
		memcpy(c + n, &al, 2);
		memcpy(c + n + 2, &tg, 2);
		n += 4;
		for (unsigned k = 0; k < SCAN_NCHAN; k++) {
			uint32_t ch[6];
			bool g5 = scan_chans[k] > 5000, dfs = scan_chans[k] >= 5260 && scan_chans[k] <= 5320;
			memset(ch, 0, sizeof(ch));
			ch[0] = scan_chans[k];
			ch[1] = scan_chans[k];
			/* mode 11G (1) / 11A (0), flags PASSIVE | ALLOW_HT | ALLOW_VHT (| DFS) */
			ch[3] = (g5 ? 0u : 1u) | (1u << 7) | (1u << 11) | (1u << 12) | (dfs ? (1u << 10) : 0);
			ch[4] = 0u | (40u << 8) | (40u << 16);   /* min 0, max 20 dBm, reg 20 dBm (0.5 dBm units), class 0 */
			ch[5] = 0u | (40u << 8);                 /* antenna_max 0, max_tx_power 20 dBm */
			scan_tlv(c, &n, 80, ch, 24);
		}
		what = "scan channel list (all passive)";
		break;
	}
	case 5: {                               /* PDEV_SET_REGDOMAIN: APL1 (0x52), CTL 2 GHz ETSI 0x30, 5 GHz FCC 0x10 */
		uint32_t r[6] = { 0, 0x52, 0x52, 0x52, 0x30, 0x10 };
		n = scan_cmd(c, 0x4001, 81, r, 24);
		what = "pdev regdomain 0x52";
		break;
	}
	case 6: {                               /* VDEV_CREATE vdev 0, station (2), no subtype, MAC */
		uint32_t v[5] = { 0, 2, 0, 0, 0 };
		memcpy(&v[3], scan_mac, 6);
		n = scan_cmd(c, 0x5001, 86, v, 20);
		what = "vdev 0 create (station)";
		scan.vdev = true;
		break;
	}
	case 7: {                               /* VDEV_SET_PARAM tx_encap_type (0x30) = native wifi (1) */
		uint32_t v[3] = { 0, 0x30, 1 };
		n = scan_cmd(c, 0x5008, 95, v, 12);
		what = "vdev tx encap native wifi";
		break;
	}
	case 8: {                               /* START_SCAN, passive, ath10k defaults */
		uint32_t s[25];
		memset(s, 0, sizeof(s));
		s[0] = 0xa000 | (scan.count & 0xfff);   /* scan_id (ATH10K_SCAN_ID 0 for the first) */
		s[1] = 0xa001;                  /* scan_req_id */
		s[2] = 0;                       /* vdev */
		s[3] = 1;                       /* priority low */
		s[4] = 0x11f;                   /* notify: started completed bss foreign dequeued foreign-exit */
		s[5] = 50;                      /* dwell active */
		s[6] = 150;                     /* dwell passive */
		s[7] = 50;                      /* min rest */
		s[8] = 500;                     /* max rest */
		s[12] = 20000;                  /* max scan time */
		s[13] = 5;                      /* probe delay */
		s[14] = 0x31;                   /* CHAN_STAT_EVENT | PASSIVE, FILTER_PROBE_REQ inverted for TLV */
		s[16] = SCAN_NCHAN;
		s[17] = 1;                      /* num_bssids: broadcast */
		s[18] = 0;                      /* num_ssids: passive */
		s[20] = 3;                      /* num_probes */
		n = scan_cmd(c, 0x3001, 77, s, 100);
		uint32_t f[SCAN_NCHAN];
		for (unsigned k = 0; k < SCAN_NCHAN; k++) {
			f[k] = scan_chans[k];
		}
		scan_tlv(c, &n, 16, f, (uint16_t)sizeof(f));   /* channel list, MHz */
		scan_tlv(c, &n, 19, NULL, 0);                  /* ssids: none */
		uint8_t bc[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0 };
		scan_tlv(c, &n, 19, bc, 8);                    /* bssids: broadcast */
		scan_tlv(c, &n, 17, NULL, 0);                  /* ie: none */
		what = "start scan (passive)";
		break;
	}
	default:
		return false;
	}
	if (!wce.wmi_credits || !wce_send(1, wce.wmi_eid, c, n)) {
		return false;                   /* no credit yet: try again on the next poll */
	}
	if (scan.step == 8) {
		scan.count++;
	}
	if (scan.count <= 1) {
		printf("SWEET IPC: scan: %s (%u bytes)\n", what, n);
		ipc_note(" scan %s;", what);
	}
	scan.step++;
	scan.step_ms = ms_now_ms();
	wf.sent_ms = ms_now_ms();               /* each step gets its own 30 s */
	if (scan.step == 9) {
		wf.state = WS_SCANNING;
		wf.sent_ms = ms_now_ms();
	}
	return true;
}

/*
 * Boot 53: a passive scan misses a beacon now and then, and a join right after such a scan found no BSS. The cache
 * keeps a network until three scans in a row did not hear it (scan_lock held; IEs move with their entry).
 */
static void
scan_age(void)
{
	unsigned w = 0;
	for (unsigned k = 0; k < scan.nbss; k++) {
		if (scan.bss[k].seen + 3 <= scan.count) {
			continue;
		}
		if (w != k) {
			scan.bss[w] = scan.bss[k];
			if (scan_ie) {
				memmove(scan_ie + w * SWEET_WLAN_IE_MAX, scan_ie + k * SWEET_WLAN_IE_MAX, SWEET_WLAN_IE_MAX);
			}
		}
		w++;
	}
	scan.nbss = w;
}

/* SCAN_EVENT (tag 36: type, reason, freq, req id, scan id, vdev) */
static void
scan_event(const uint8_t *t, uint32_t len)
{
	uint16_t tl, tag;
	if (len < 4 + 24) {
		return;
	}
	memcpy(&tl, t, 2);
	memcpy(&tag, t + 2, 2);
	if (tag != 36 || tl < 24) {
		return;
	}
	uint32_t e[6];
	memcpy(e, t + 4, 24);
	scan.events++;
	if (e[0] & 0x8) {
		scan.foreign++;
	}
	if (e[0] & 0x1) {
		scan.started = true;
		printf("SWEET IPC: scan: STARTED (scan id %#x)\n", e[4]);
	}
	if (e[0] & 0x40) {
		printf("SWEET IPC: scan: START FAILED (reason %u)\n", e[1]);
		wf_fail("scan start failed", (uint16_t)e[1]);
	}
	if (e[0] & 0x2) {
		scan.completed = true;
		scan.reason = e[1];
		printf("SWEET IPC: scan: COMPLETED reason %u after %u channel visits: %u beacons/probe responses, %u BSS\n",
		    e[1], scan.foreign, scan.beacons, scan.nbss);
		ipc_note(" scan done r%u: %u ch, %u frames, %u bss;", e[1], scan.foreign, scan.beacons, scan.nbss);
		/* state and notice together under the cache lock (sweet_wlan_scan_request reads them under it) */
		lck_mtx_lock(&scan_lock);
		scan_age();
		wf.state = WS_SCAN_DONE;
		bool notify = scan_notify;
		scan_notify = false;
		lck_mtx_unlock(&scan_lock);
		if (notify) {
			sweet80211_scan_done();         /* WL2: sweet_80211 posts SCAN_DONE to wifid */
		}
	}
}

/* MGMT_RX (tag 44 header: channel, snr, rate, phy mode, buf_len, status, rssi[4]; tag 17: the 802.11 frame) */
static void
scan_mgmt_rx(const uint8_t *t, uint32_t len)
{
	const uint8_t *h = NULL, *fr = NULL;
	uint32_t frl = 0;
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, t + o, 2);
		memcpy(&tag, t + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		if (tag == 44 && l >= 40) {
			h = t + o + 4;
		} else if (tag == 17) {
			fr = t + o + 4;
			frl = l;
		}
		o += 4u + l;
	}
	if (!h || !fr) {
		return;
	}
	uint32_t hd[6];
	memcpy(hd, h, 24);
	frl = MIN(frl, hd[4]);
	if ((hd[5] & 0x29) || frl < 36) {       /* CRC / decrypt / key-cache errors, or too short for a beacon */
		return;
	}
	uint8_t fc = fr[0];
	if (fc != 0x80 && fc != 0x50) {         /* beacon, probe response */
		return;
	}
	scan.beacons++;
	uint16_t mhz = hd[0] > 196 ? (uint16_t)hd[0] : (uint16_t)(hd[0] == 14 ? 2484 : hd[0] <= 13 ? 2407 + 5 * hd[0] :
	    5000 + 5 * hd[0]);
	int rssi = (int)hd[1] - 95;
	const uint8_t *bssid = fr + 16;
	if (!scan_ie && !(scan_ie = kalloc_data(SCAN_MAX_BSS * SWEET_WLAN_IE_MAX, Z_WAITOK | Z_ZERO))) {
		return;
	}
	lck_mtx_lock(&scan_lock);
	for (unsigned k = 0; k < scan.nbss; k++) {
		if (memcmp(scan.bss[k].bssid, bssid, 6) == 0) {
			scan.bss[k].rssi = (int8_t)MAX(-128, MIN(127, rssi));   /* the latest signal */
			scan.bss[k].seen = scan.count;
			lck_mtx_unlock(&scan_lock);
			return;
		}
	}
	if (scan.nbss >= SCAN_MAX_BSS) {
		lck_mtx_unlock(&scan_lock);
		return;
	}
	unsigned k = scan.nbss++;
	scan.bss[k].seen = scan.count;
	memcpy(scan.bss[k].bssid, bssid, 6);
	scan.bss[k].mhz = mhz;
	scan.bss[k].rssi = (int8_t)MAX(-128, MIN(127, rssi));
	memcpy(&scan.bss[k].beacon_int, fr + 24 + 8, 2);   /* fixed fields: timestamp 8, interval 2, capability 2 */
	memcpy(&scan.bss[k].cap, fr + 24 + 10, 2);
	uint32_t iel = 0;                       /* whole elements only, at most one cache slot */
	while (36 + iel + 2 <= frl && iel + 2u + fr[36 + iel + 1] <= SWEET_WLAN_IE_MAX &&
	    36 + iel + 2u + fr[36 + iel + 1] <= frl) {
		iel += 2u + fr[36 + iel + 1];
	}
	scan.bss[k].ie_len = (uint16_t)iel;
	memcpy(scan_ie + k * SWEET_WLAN_IE_MAX, fr + 36, scan.bss[k].ie_len);
	scan.bss[k].ssid_len = 0;
	scan.bss[k].ssid[0] = 0;
	/* IEs after timestamp (8), interval (2), capabilities (2): SSID = element 0 */
	for (uint32_t o = 36; o + 2 <= frl;) {
		uint8_t id = fr[o], l = fr[o + 1];
		if (o + 2 + l > frl) {
			break;
		}
		if (id == 0) {
			scan.bss[k].ssid_len = MIN(l, 32);
			memcpy(scan.bss[k].raw_ssid, fr + o + 2, scan.bss[k].ssid_len);
			for (unsigned i = 0; i < scan.bss[k].ssid_len; i++) {
				uint8_t ch = fr[o + 2 + i];
				scan.bss[k].ssid[i] = ch >= 0x20 && ch < 0x7f ? (char)ch : '?';
			}
			scan.bss[k].ssid[scan.bss[k].ssid_len] = 0;
			break;
		}
		o += 2u + l;
	}
	lck_mtx_unlock(&scan_lock);
	if (scan.count > 1) {
		return;                         /* each network is logged during the first scan only */
	}
	printf("SWEET IPC: scan: bss %u %02x:%02x:%02x:%02x:%02x:%02x %u MHz %d dBm \"%s\"%s\n", k, bssid[0], bssid[1],
	    bssid[2], bssid[3], bssid[4], bssid[5], mhz, rssi, scan.bss[k].ssid, scan.bss[k].ssid_len ? "" : " (hidden)");
}

/*
 * CHAN_INFO (0x4002, tag 38: err_code, freq, cmd_flags (bit 0 COMPLETE, bit 1 PRE_COMPLETE), noise_floor,
 * rx_clear_count, cycle_count, chan_tx_pwr_range, chan_tx_pwr_tp, rx_frame_count, my_bss_rx_cycle_count,
 * rx_11b_mode_data_duration, tx_frame_cnt, mac_clk_mhz): the radio's own counters for each channel visit. A
 * non-zero rx_frame_count with a sane noise floor means the RF hears frames that never reach the host.
 */
static void
scan_chan_info(const uint8_t *t, uint32_t len)
{
	uint16_t tl, tag;
	if (len < 4 + 52) {
		return;
	}
	memcpy(&tl, t, 2);
	memcpy(&tag, t + 2, 2);
	if (tag != 38 || tl < 52) {
		return;
	}
	uint32_t c[13];
	memcpy(c, t + 4, 52);
	scan.chan_infos++;
	if (c[2] & 1) {                         /* COMPLETE: counters for the visit that just ended */
		scan.rx_frames += c[8];
		scan.tx_frames += c[11];
		for (unsigned k = 0; k < SCAN_NCHAN; k++) {
			if (scan_chans[k] == c[1]) {
				scan.ch[k].mhz = c[1];
				scan.ch[k].rx_frames = c[8];
				scan.ch[k].nf = c[3];
				scan.ch[k].rx_clear = c[4];
				scan.ch[k].cycles = c[5];
			}
		}
	}
	if (scan.chan_logged < 64) {
		scan.chan_logged++;
		printf("SWEET IPC: scan: chan_info %u MHz flags %#x err %u nf %d rx_clear %u cycles %u rx_frames %u tx_frames %u "
		    "my_bss_cycles %u mac_clk %u MHz\n", c[1], c[2], c[0], (int32_t)c[3], c[4], c[5], c[8], c[11], c[9], c[12]);
	}
}

static void
scan_tally(uint32_t id)
{
	for (unsigned k = 0; k < scan.nev; k++) {
		if (scan.ev[k].id == id) {
			scan.ev[k].n++;
			return;
		}
	}
	if (scan.nev < 24) {
		scan.ev[scan.nev].id = id;
		scan.ev[scan.nev].n = 1;
		scan.nev++;
	}
}

/* T2H HTT on CE1: VERSION_CONF = type 0, minor, major */
static void
scan_htt(const uint8_t *pl, uint32_t plen)
{
	if (plen >= 1) {
		scan_tally(0x10000u | pl[0]);          /* HTT T2H message types, as 0x100xx in the event tally */
	}
	if (plen >= 4 && pl[0] == 0 && !scan.htt_conf) {
		scan.htt_conf = true;
		scan.htt_minor = pl[1];
		scan.htt_major = pl[2];
		printf("SWEET IPC: scan: HTT version %u.%u\n", scan.htt_major, scan.htt_minor);
		ipc_note(" htt v%u.%u;", scan.htt_major, scan.htt_minor);
	}
}

/* the BSS list again at the end of the stage (the console may have dropped lines) */
static void
scan_summary(void)
{
	if (!ipc.scan) {
		return;
	}
	printf("SWEET IPC: scan summary: htt %u.%u, %s, %u events, %u channel visits, %u beacons/probe responses, %u BSS\n",
	    scan.htt_major, scan.htt_minor, scan.completed ? "completed" : (scan.started ? "started, not completed" :
	    "not started"), scan.events, scan.foreign, scan.beacons, scan.nbss);
	printf("SWEET IPC: scan summary radio: %u CHAN_INFO events, rx frames %llu, tx frames %llu, %u HTT messages\n",
	    scan.chan_infos, scan.rx_frames, scan.tx_frames, scan.htt);
	for (unsigned k = 0; k < SCAN_NCHAN; k++) {
		if (scan.ch[k].mhz) {
			printf("SWEET IPC: scan summary chan %u MHz: rx_frames %u nf %d rx_clear %u cycles %u\n", scan.ch[k].mhz,
			    scan.ch[k].rx_frames, (int32_t)scan.ch[k].nf, scan.ch[k].rx_clear, scan.ch[k].cycles);
		}
	}
	for (unsigned k = 0; k < scan.nev; k++) {
		printf("SWEET IPC: scan summary event %#x x %u\n", scan.ev[k].id, scan.ev[k].n);
	}
	sweet_log_sync();
	for (unsigned k = 0; k < scan.nbss; k++) {
		printf("SWEET IPC: scan summary bss %u: %02x:%02x:%02x:%02x:%02x:%02x %u MHz %d dBm \"%s\"\n", k,
		    scan.bss[k].bssid[0], scan.bss[k].bssid[1], scan.bss[k].bssid[2], scan.bss[k].bssid[3], scan.bss[k].bssid[4],
		    scan.bss[k].bssid[5], scan.bss[k].mhz, scan.bss[k].rssi, scan.bss[k].ssid);
		sweet_log_sync();
		wl_sleep(20);
	}
}

/* one received HTC message: control (endpoint 0), WMI events, HTT (logged) */
static void
wce_htc(unsigned ce, const uint8_t *p, uint32_t len)
{
	wce.msgs++;
	if (wce.logged < 12) {
		char hex[3 * 32 + 1];
		uint32_t hl = 0;
		for (uint32_t i = 0; i < MIN(len, 32u); i++) {
			hl += (uint32_t)snprintf(hex + hl, sizeof(hex) - hl, "%02x ", p[i]);
		}
		wce.logged++;
		printf("SWEET IPC: wce: CE%u message %u bytes: %s\n", ce, len, hex);
	}
	if (len < 8 + 2) {
		return;
	}
	uint16_t hlen, id;
	memcpy(&hlen, p + 2, 2);
	uint32_t trailer = (p[1] & 2) ? p[4] : 0;   /* ATH10K_HTC_FLAG_TRAILER_PRESENT */
	if (8u + hlen > len || trailer > hlen || ((p[1] & 2) && trailer < 4)) {
		printf("SWEET IPC: wce: malformed HTC message (len %u, header len %u, trailer %u)\n", len, hlen, trailer);
		return;
	}
	const uint8_t *pl = p + 8;
	uint32_t plen = hlen - trailer;
	/* trailer records {u8 id, u8 len, u8 pad[2], data}: id 1 = credit reports {eid, credits, pad, pad} */
	for (uint32_t o = plen; o + 4 <= hlen;) {
		uint8_t rid = pl[o], rl = pl[o + 1];
		if (o + 4 + rl > hlen) {
			break;
		}
		for (uint32_t k = 0; rid == 1 && k + 4 <= rl; k += 4) {
			if (pl[o + 4 + k] == wce.wmi_eid && wce.wmi_eid) {
				wce.wmi_credits = MIN(wce.wmi_credits + pl[o + 4 + k + 1], 1u);   /* one in flight */
			}
		}
		o += 4u + rl;
	}
	memcpy(&id, pl, 2);
	if (p[0] == 0) {                        /* HTC control */
		if (id == 1 && wf.state == WS_CE && plen >= 8) {   /* READY */
			memcpy(&wce.credits, pl + 2, 2);
			memcpy(&wce.credit_size, pl + 4, 2);
			wce.max_ep = pl[6];
			wce.htc_version = plen >= 12 ? pl[8] : 0xff;   /* ath10k_htc_ready_extended */
			printf("SWEET IPC: wce: HTC READY: %u credits of %u bytes, %u endpoints, HTC version %u: the WCN3990 "
			    "talks to the host\n", wce.credits, wce.credit_size, wce.max_ep, wce.htc_version);
			ipc_note(" wce HTC-READY %u x %u ep %u v %u;", wce.credits, wce.credit_size, wce.max_ep,
			    wce.htc_version);
			wf.state = WS_HTC_READY;
			if (ipc.wmi) {
				wmi_connect(HTC_SVC_HTT_DATA);  /* ath10k_htt_connect() first, then ath10k_wmi_connect() */
			}
		} else if (id == 3 && wf.state == WS_HTC_CONNECT && plen >= 8) {   /* CONNECT_SERVICE_RESP */
			uint16_t svc, maxm;
			memcpy(&svc, pl + 2, 2);
			memcpy(&maxm, pl + 6, 2);
			uint8_t st = pl[4], eid = pl[5];
			printf("SWEET IPC: wmi: HTC connect %#x -> status %u endpoint %u max message %u\n", svc, st, eid, maxm);
			ipc_note(" htc conn %#x st %u ep %u max %u;", svc, st, eid, maxm);
			if (svc != wce.conn_svc || st != 0 || eid == 0 || eid >= 8 || maxm == 0) {
				wf_fail("HTC connect refused", st);
			} else if (svc == HTC_SVC_HTT_DATA) {
				wce.htt_eid = eid;
				wmi_connect(HTC_SVC_WMI_CONTROL);
			} else {
				wce.wmi_eid = eid;
				wce.wmi_credits = 1;    /* tx_alloc: total_transmit_credits = 1 (use_fw_tx_credits false) */
				uint8_t sc[12];         /* SETUP_COMPLETE_EX: id 5, pad, flags 0, max bundle 0, pad (snoc) */
				memset(sc, 0, sizeof(sc));
				sc[0] = 5;
				if (!wce_send(0, 0, sc, sizeof(sc))) {
					wf_fail("HTC setup complete not sent", 0);
				} else {
					printf("SWEET IPC: wmi: HTC setup complete sent; waiting for WMI SERVICE_READY\n");
					wf.state = WS_WMI_WAIT_SVC;
					wf.sent_ms = ms_now_ms();
				}
			}
		} else if (plen >= 2) {         /* plen 0: a credit report in the trailer only */
			printf("SWEET IPC: wce: HTC control message %u (%u bytes) in state %s\n", id, plen, wf_state_name[wf.state]);
		}
		return;
	}
	if (p[0] == wce.wmi_eid && wce.wmi_eid && plen >= 4) {
		uint32_t ev;
		memcpy(&ev, pl, 4);
		ev &= 0xffffff;
		wce.wmi_events++;
		if (ev == 0x1 && wf.state == WS_WMI_WAIT_SVC) {
			wmi_service_ready(pl + 4, plen - 4);
		} else if (ev == 0x3) {         /* SERVICE_AVAILABLE: u32 length, then the services from 128 on */
			if (plen >= 4 + 4 + 8) {
				uint16_t l, tag;
				memcpy(&l, pl + 4, 2);
				memcpy(&tag, pl + 6, 2);
				if (tag == WMI_TLV_SVC_AVAIL_EV && l >= 4 + 8 && 8u + l <= plen) {
					uint32_t ext[2];
					memcpy(ext, pl + 12, 8);
					wce.ack_rssi = (ext[(174 - 128) / 32] >> ((174 - 128) % 32)) & 1;
					wce.ext_addr = (ext[(179 - 128) / 32] >> ((179 - 128) % 32)) & 1;
				}
			}
			wce.svc_avail = true;
			printf("SWEET IPC: wmi: SERVICE_AVAILABLE: tx ack rssi %u, extended address %u\n", wce.ack_rssi,
			    wce.ext_addr);
		} else if (ev == 0x2 && wf.state == WS_WMI_INIT) {      /* READY */
			const uint8_t *rv = NULL;
			for (uint32_t o = 4; o + 4 <= plen;) {
				uint16_t l, tag;
				memcpy(&l, pl + o, 2);
				memcpy(&tag, pl + o + 2, 2);
				if (o + 4 + l > plen) {
					break;
				}
				if (tag == WMI_TLV_READY_EV && l >= 36) {
					rv = pl + o + 4;
				}
				o += 4u + l;
			}
			if (!rv) {
				wf_fail("malformed WMI READY", 0);
				return;
			}
			uint32_t st;
			memcpy(wce.mac, rv + 24, 6);
			memcpy(&st, rv + 32, 4);
			printf("SWEET IPC: wmi: READY status %u, MAC %02x:%02x:%02x:%02x:%02x:%02x: WMI is up\n", st, wce.mac[0],
			    wce.mac[1], wce.mac[2], wce.mac[3], wce.mac[4], wce.mac[5]);
			ipc_note(" wmi READY st %u mac %02x:%02x:%02x:%02x:%02x:%02x;", st, wce.mac[0], wce.mac[1], wce.mac[2],
			    wce.mac[3], wce.mac[4], wce.mac[5]);
			wf.state = WS_WMI_READY;
			sta_init();
			if (ipc.scan) {
				memset(&scan, 0, sizeof(scan));
				wf.state = WS_SCAN_SETUP;
				wf.sent_ms = ms_now_ms();
			}
		} else if (ev == 0x3001 && ipc.scan) {
			scan_tally(ev);
			scan_event(pl + 4, plen - 4);
		} else if (ev == 0x7001 && ipc.scan) {
			scan_tally(ev);
			sta_mgmt_rx(pl + 4, plen - 4);
			scan_mgmt_rx(pl + 4, plen - 4);
		} else if (ev == 0x1d001) {
			svc_echo_event(pl + 4, plen - 4);
		} else if (ev == 0x4002 && ipc.scan) {
			scan_tally(ev);
			scan_chan_info(pl + 4, plen - 4);
		} else if (ipc.scan && sta_wmi_event(ev, pl + 4, plen - 4)) {
			scan_tally(ev);
		} else if (ipc.scan && wf.state >= WS_SCAN_SETUP) {
			scan_tally(ev);
			if (wce.wmi_events <= 32) {
				printf("SWEET IPC: wmi: event %#x (%u bytes) in state %s\n", ev, plen, wf_state_name[wf.state]);
			}
		} else if (wce.wmi_events <= 16) {
			printf("SWEET IPC: wmi: event %#x (%u bytes) in state %s\n", ev, plen, wf_state_name[wf.state]);
		}
		return;
	}
	if (p[0] == wce.htt_eid && wce.htt_eid) {
		if (ipc.scan) {
			scan.htt++;
			if (sta_htt(pl, plen)) {
				return;
			}
			scan_htt(pl, plen);
		}
		if (wce.htt_msgs++ < 8) {
			printf("SWEET IPC: wmi: HTT message type %u (%u bytes)\n", pl[0], plen);
		}
	}
}

/* destination rings: ath10k_ce_completed_recv_next_nolock() (nbytes != 0 = done), slot reposted at once */
static void
wce_poll(void)
{
	if (!wce.rings) {
		return;
	}
	for (unsigned r = 0; r < WCE_NRINGS; r++) {
		if (wce_ring[r].src) {
			continue;
		}
		uint32_t mask = wce_ring[r].n - 1;
		for (unsigned guard = 0; guard < wce_ring[r].n; guard++) {
			struct wce_desc *d = wce_desc(r, wce.sw[r]);
			uint16_t nb = *(volatile uint16_t *)&d->nbytes;
			if (nb == 0) {
				break;
			}
			__asm__ volatile ("dmb ld" ::: "memory");      /* the data after the descriptor */
			const uint8_t *buf = (const uint8_t *)(wce.pool + wce_ring[r].bufs + (uint64_t)wce.sw[r] * CE_RX_BUF);
			wce_htc(wce_ring[r].ce, buf, MIN((uint32_t)nb, CE_RX_BUF));
			d->nbytes = 0;
			wce.sw[r] = (wce.sw[r] + 1) & mask;
			struct wce_desc *w = wce_desc(r, wce.wr[r]);
			w->addr = (WCE_POOL_PA + wce_ring[r].bufs + (uint64_t)wce.wr[r] * CE_RX_BUF) & 0x7ffffffffull;
			w->nbytes = 0;
			__asm__ volatile ("dsb sy" ::: "memory");
			wce.wr[r] = (wce.wr[r] + 1) & mask;
			wl_wr(wce.regs, WCE_BASE(wce_ring[r].ce) + CE_DST_WR_IDX, wce.wr[r]);
		}
	}
}

/* FW READY reached: with sweetce=1 continue into the data path (SMMU + pool, then WLAN_CFG) */
static void
wf_data_path(void)
{
	if (!ipc.ce || wf.state != WS_READY) {
		return;
	}
	if (!wce_prepare()) {
		wf_fail("SMMU or DMA pool not ready", 0);
		return;
	}
	wce_send_cfg();
}

/* end of the service loop, modem still up: WLAN_MODE off (ath10k_snoc_wlan_disable), at most 3 s */
static void
wf_shutdown(void)
{
	wce.rings = false;
	/* also when mission mode was requested but never confirmed (timeout, hold over): the chip may be in it */
	if (!(wce.mode_on || wce.mode_sent) || wf.state == WS_OFF) {
		return;
	}
	wce.prev_state = wf.state;
	wce_send_mode(4, WS_MODE_OFF);
	uint64_t end = ms_now_ms() + 3000;
	while (wf.state == WS_MODE_OFF && ms_now_ms() < end) {
		ipc_rx_poll();
		ipc_flush();
		wl_sleep(1);
	}
	printf("SWEET IPC: wce: mode off %s\n", wce.mode_sent ? "NOT confirmed" : "confirmed");
}

static void
wf_rx(uint32_t node, uint32_t port, const uint8_t *p, uint32_t len)
{
	if (len < 7 || (p[0] != 2 && p[0] != 4) || node != wf.node || port != wf.port || wf.state == WS_OFF) {
		printf("SWEET IPC: wlfw: %u-byte message of type %u from %u:%#x ignored\n", len, len ? p[0] : 0, node, port);
		return;
	}
	uint16_t txn, msg, mlen;
	memcpy(&txn, p + 1, 2);
	memcpy(&msg, p + 3, 2);
	memcpy(&mlen, p + 5, 2);
	const uint8_t *t = p + 7;
	uint32_t tl = MIN((uint32_t)mlen, len - 7);
	if (p[0] == 4) {                        /* indications */
		if (msg == WF_MSA_READY_IND) {
			printf("SWEET IPC: wlfw: MSA ready indication\n");
			ipc_note(" wlfw msa-ready-ind;");
			wf.msa_ind = true;
			if (wf.state == WS_WAIT_MSA_IND) {
				wf_bdf_start();
			}
		} else if (msg == WF_FW_READY_IND) {
			printf("SWEET IPC: wlfw: FW READY indication: the WLAN firmware runs (state was %s)\n",
			    wf_state_name[wf.state]);
			ipc_note(" wlfw FW-READY;");
			wf.fw_ready = true;
			if (!wf.pending && wf.state != WS_FAILED && wf.state < WS_READY) {
				wf.state = WS_READY;
				wf_data_path();
			}
		} else {
			printf("SWEET IPC: wlfw: indication %#x (%u bytes)\n", msg, len);
			ipc_note(" wlfw ind %#x;", msg);
		}
		return;
	}
	if (msg != wf.pending || txn != wf.txn) {
		printf("SWEET IPC: wlfw: unexpected response %#x txn %u (waiting for %#x txn %u)\n", msg, txn, wf.pending,
		    wf.txn);
		return;
	}
	wf.pending = 0;
	uint16_t l = 0, res = 1, err = 0;
	const uint8_t *v = qmi_tlv(t, tl, 2, &l);
	if (v && l >= 4) {
		memcpy(&res, v, 2);
		memcpy(&err, v + 2, 2);
	}
	switch (msg) {
	case WF_IND_REGISTER: {
		uint64_t st = 0;
		const uint8_t *s = qmi_tlv(t, tl, 0x10, &l);
		if (s && l >= 8) {
			memcpy(&st, s, 8);
		}
		printf("SWEET IPC: wlfw: ind-register result %u error %u, fw_status %#llx\n", res, err, st);
		ipc_note(" wlfw ind-reg %u/%u st %#llx;", res, err, st);
		if (res) {
			wf_fail("ind-register rejected", err);
		} else if (st & 0x2) {          /* QMI_WLFW_FW_READY_V01: already up */
			wf.state = WS_READY;
		} else {
			uint8_t *b = wf.buf;
			uint32_t n = 7, size = WLFW_MSA_SIZE;
			uint64_t pa = WLFW_MSA_PA;
			wf_tlv(b, &n, 0x01, &pa, 8);
			wf_tlv(b, &n, 0x02, &size, 4);
			wf_request(WF_MSA_INFO, b, n, WS_MSA_INFO);
		}
		break;
	}
	case WF_MSA_INFO: {
		const uint8_t *r = qmi_tlv(t, tl, 0x03, &l);
		unsigned cnt = r && l >= 1 ? r[0] : 0;
		if (res || !r || cnt > 2 || l < 1 + 13u * cnt) {
			wf_fail("msa-info rejected or malformed", err);
			break;
		}
		for (unsigned k = 0; k < cnt; k++) {
			memcpy(&wf.reg[k].addr, r + 1 + 13 * k, 8);
			memcpy(&wf.reg[k].size, r + 9 + 13 * k, 4);
			wf.reg[k].secure = r[13 + 13 * k];
			printf("SWEET IPC: wlfw: msa region %u: %#llx + %#x secure %u\n", k, wf.reg[k].addr, wf.reg[k].size,
			    wf.reg[k].secure);
			ipc_note(" wlfw msa %#llx+%#x/%u;", wf.reg[k].addr, wf.reg[k].size, wf.reg[k].secure);
			if (wf.reg[k].size == 0 || wf.reg[k].size > WLFW_MSA_SIZE || wf.reg[k].addr < WLFW_MSA_PA ||
			    wf.reg[k].addr - WLFW_MSA_PA > WLFW_MSA_SIZE - wf.reg[k].size) {
				wf_fail("msa region out of range", 0);
				return;
			}
		}
		wf.nreg = cnt;
		wl_sleep(20);                   /* ath10k: the SDM845 XPU update needs a pause after msa-info */
		for (unsigned k = 0; k < cnt; k++) {
			if (!wf_msa_assign(k, true)) {
				wf_fail("msa hyp-assign failed", 0);
				return;
			}
			wf.reg[k].assigned = true;
		}
		wf_request(WF_MSA_READY, wf.buf, 7, WS_MSA_READY);
		break;
	}
	case WF_MSA_READY:
		printf("SWEET IPC: wlfw: msa-ready result %u error %u\n", res, err);
		if (res) {
			wf_fail("msa-ready rejected", err);
		} else {
			wf_request(WF_CAP, wf.buf, 7, WS_CAP);
		}
		break;
	case WF_CAP: {
		if (res) {
			wf_fail("cap rejected", err);
			break;
		}
		const uint8_t *c;
		wf.chip_id = 0xff;
		wf.board_id = 0xff;
		if ((c = qmi_tlv(t, tl, 0x10, &l)) && l >= 8) {
			memcpy(&wf.chip_id, c, 4);
			memcpy(&wf.chip_family, c + 4, 4);
		}
		if ((c = qmi_tlv(t, tl, 0x11, &l)) && l >= 4) {
			memcpy(&wf.board_id, c, 4);
		}
		if ((c = qmi_tlv(t, tl, 0x12, &l)) && l >= 4) {
			memcpy(&wf.soc_id, c, 4);
		}
		if ((c = qmi_tlv(t, tl, 0x13, &l)) && l >= 5) {
			memcpy(&wf.fw_version, c, 4);   /* then a nested string: u8 length, characters */
			memcpy(wf.timestamp, c + 5, MIN((uint32_t)c[4], MIN((uint32_t)l - 5, 32u)));
		}
		if ((c = qmi_tlv(t, tl, 0x14, &l))) {
			memcpy(wf.build_id, c, MIN((uint32_t)l, 128u));
		}
		printf("SWEET IPC: wlfw: chip_id %#x chip_family %#x board_id %#x soc_id %#x fw_version %#x \"%s\" \"%s\"\n",
		    wf.chip_id, wf.chip_family, wf.board_id, wf.soc_id, wf.fw_version, wf.timestamp, wf.build_id);
		ipc_note(" wlfw cap chip %#x fam %#x board %#x soc %#x fw %#x;", wf.chip_id, wf.chip_family, wf.board_id,
		    wf.soc_id, wf.fw_version);
		wf.state = WS_WAIT_MSA_IND;
		wf.sent_ms = ms_now_ms();
		if (wf.msa_ind) {
			wf_bdf_start();
		}
		break;
	}
	case WF_BDF_DOWNLOAD: {
		uint32_t seg_len = MIN(wf.bdf_len - wf.bdf_off, WLFW_MAX_DATA);
		bool end = wf.bdf_off + seg_len >= wf.bdf_len;
		/* ath10k: a failure on the end segment is the firmware's CRC check, which it still accepts */
		if (res && !end) {
			wf_fail("bdf segment rejected", err);
			break;
		}
		if (res) {
			printf("SWEET IPC: wlfw: bdf end segment: result %u error %u (CRC check; ath10k carries on)\n", res, err);
		}
		wf.bdf_off += seg_len;
		wf.bdf_seg++;
		if (!end) {
			wf_bdf_next();
			break;
		}
		printf("SWEET IPC: wlfw: board data sent in %u segments\n", wf.bdf_seg);
		ipc_note(" wlfw bdf sent %u seg %u/%u;", wf.bdf_seg, res, err);
		uint8_t zero = 0;
		uint32_t n = 7;
		wf_tlv(wf.buf, &n, 0x01, &zero, 1);    /* meta_data: no calibration ids */
		wf_request(WF_CAL_REPORT, wf.buf, n, WS_CAL);
		break;
	}
	case WF_CAL_REPORT:
		printf("SWEET IPC: wlfw: cal-report result %u error %u; waiting for FW READY\n", res, err);
		ipc_note(" wlfw cal %u/%u;", res, err);
		if (res) {
			wf_fail("cal-report rejected", err);
		} else {
			wf.state = wf.fw_ready ? WS_READY : WS_WAIT_FW_READY;
			wf.sent_ms = ms_now_ms();
			if (wf.state == WS_READY) {
				wf_data_path();
			}
		}
		break;
	case WF_WLAN_CFG:
		printf("SWEET IPC: wce: wlan-cfg result %u error %u\n", res, err);
		ipc_note(" wce cfg %u/%u;", res, err);
		if (res) {
			wf_fail("wlan-cfg rejected", err);
		} else {
			wce_send_mode(0, WS_MODE);
		}
		break;
	case WF_WLAN_MODE:
		printf("SWEET IPC: wce: wlan-mode %s result %u error %u\n", wf.state == WS_MODE_OFF ? "off" : "mission", res, err);
		ipc_note(" wce mode %s %u/%u;", wf.state == WS_MODE_OFF ? "off" : "on", res, err);
		if (wf.state == WS_MODE_OFF) {
			wce.mode_on = res != 0;
			wce.mode_sent = res != 0;
			wf.state = wce.prev_state;
		} else if (res) {
			wf_fail("wlan-mode mission rejected", err);
		} else {
			wce.mode_on = true;
			if (wce_up()) {
				wf.state = WS_CE;
				wf.sent_ms = ms_now_ms();
			} else {
				wf_fail("copy engine setup failed", 0);
			}
		}
		break;
	default:
		break;
	}
}

/* MSA regions back to HLOS, board data freed; free_buf also drops the request buffer (teardown) */
static void
wf_reset(bool free_buf)
{
	for (unsigned k = 0; k < wf.nreg; k++) {
		if (wf.reg[k].assigned && wf_msa_assign(k, false)) {
			wf.reg[k].assigned = false;
		}
	}
	bool still = false;
	for (unsigned k = 0; k < wf.nreg; k++) {
		still = still || wf.reg[k].assigned;
	}
	if (wf.bdf) {
		kfree_data(wf.bdf, wf.bdf_len);
	}
	uint8_t *buf = wf.buf;
	if (free_buf && buf) {
		kfree_data(buf, 64 + WLFW_MAX_DATA);
		buf = NULL;
	}
	if (still) {
		/* never assign a region twice: a failed hand-back leaves the client off for this boot */
		printf("SWEET IPC: wlfw: an MSA region did not come back to HLOS: client disabled\n");
		ipc.wlfw = false;
	}
	memset(&wf, 0, sizeof(wf));
	wf.buf = buf;
	wce.rings = false;
	wce.mode_on = false;
	wce.mode_sent = false;
	wce.htt_eid = 0;
	wce.wmi_eid = 0;
	wce.svc_avail = false;
	wce.nchunks = 0;
	memset(wce.seq, 0, sizeof(wce.seq));
}

/* NEW_SERVER 0x45: connect and start (ath10k_qmi_new_server + server_arrive) */
static void
wf_server(uint32_t node, uint32_t port, bool arrive)
{
	if (!ipc.wlfw) {
		return;
	}
	if (!arrive) {
		/* ath10k_qmi_event_server_exit(): MSA back to HLOS, board data freed, start over on the next arrival */
		printf("SWEET IPC: wlfw: server left in state %s\n", wf_state_name[wf.state]);
		ipc_note(" wlfw server left in %s;", wf_state_name[wf.state]);
		wf_reset(false);
		return;
	}
	if (wf.state != WS_OFF) {
		return;
	}
	if (!wf.buf && !(wf.buf = kalloc_data(64 + WLFW_MAX_DATA, Z_WAITOK))) {
		return;
	}
	wf.node = node;
	wf.port = port;
	wf_ind_register();
}

/* from the service loop: a request or indication that does not come is a stop, not a wait forever */
static void
wf_poll(void)
{
	if (wf.state == WS_WAIT_FW_READY && wf.fw_ready) {
		wf.state = WS_READY;
		wf_data_path();
	}
	wce_poll();
	if (wf.state == WS_WMI_SVC_READY && (wce.svc_avail || ms_now_ms() > wf.sent_ms + 300)) {
		wmi_send_init();
	}
	if (wf.state == WS_SCAN_SETUP) {
		(void)scan_step();
	}
	bool waiting = wf.pending || wf.state == WS_WAIT_MSA_IND || wf.state == WS_WAIT_FW_READY || wf.state == WS_CE ||
	    wf.state == WS_HTC_CONNECT || wf.state == WS_WMI_WAIT_SVC || wf.state == WS_WMI_INIT ||
	    wf.state == WS_SCAN_SETUP || wf.state == WS_SCANNING;
	if (ipc.wlfw && waiting && wf.state != WS_FAILED && ms_now_ms() > wf.sent_ms + WLFW_TIMEOUT_MS) {
		wf_fail(wf.pending ? "no response" : (wf.state >= WS_CE && wf.state <= WS_SCANNING ? "no target message" : "no indication"), wf.pending);
	}
}

/*
 * After the modem stopped (its WLAN PD with it): the MSA regions back to HLOS, as ath10k does when the WLFW
 * server exits. The WCN3990 itself never got WLAN_CFG / mode ON, so it has no host rings to use the MSA for.
 */
static void
wf_teardown(void)
{
	wf_reset(true);
	if (wce.pool) {
		/*
		 * The slice is not xnu RAM: only our mapping goes; the SMMU bank and the register mapping stay. If mode off
		 * was not confirmed the CE may still hold ring/RRI addresses in 0xe0100000..: never reuse that slice.
		 */
		ml_io_unmap(wce.pool, WCE_POOL_LEN);
		wce.pool = 0;
	}
}

static void
ipc_qrtr_rx(const uint8_t *p, uint32_t len)
{
	uint32_t h[8], type, snode, sport, confirm, size, dnode, dport, hdrlen;
	if (len < 16) {
		return;
	}
	if (p[0] == 3) {
		/* struct qrtr_hdr_v2: u8 version, type, flags, optlen; u32 size; u16 src node/port, dst node/port */
		uint16_t a[4];
		memcpy(&size, p + 4, 4);
		memcpy(a, p + 8, 8);
		type = p[1];
		confirm = p[2] & 1u;            /* QRTR_FLAGS_CONFIRM_RX */
		hdrlen = 16u + p[3];
		snode = a[0];
		sport = a[1] == 0xffffu ? QRTR_PORT_CTRL : a[1];
		dnode = a[2];
		dport = a[3] == 0xffffu ? QRTR_PORT_CTRL : a[3];
	} else {
		if (len < 32) {
			return;
		}
		memcpy(h, p, 32);
		type = h[1];
		snode = h[2];
		sport = h[3];
		confirm = h[4];
		size = h[5];
		dnode = h[6];
		dport = h[7];
		hdrlen = 32;
	}
	if ((p[0] != 1 && p[0] != 3) || size > len || hdrlen + ((size + 3u) & ~3u) > len) {
		printf("SWEET IPC: qrtr: version %u packet of %u bytes (size %u) dropped\n", p[0], len, size);
		return;
	}
	const uint8_t *pl = p + hdrlen;
	ipc.node = snode;
	switch (type) {
	case Q_HELLO:
		printf("SWEET IPC: qrtr: hello from node %u\n", snode);
		ipc.hello_seen = true;
		ipc_qrtr_announce();            /* ns.c ctrl_cmd_hello(): hello back + our servers */
		break;
	case Q_NEW_SERVER:
	case Q_DEL_SERVER:
		if (size >= 20) {
			uint32_t s[5];
			memcpy(s, pl, 20);
			printf("SWEET IPC: qrtr: %s service %u (%#x) version %u instance %u at %u:%#x\n",
			    type == Q_NEW_SERVER ? "modem offers" : "modem removes", s[1], s[1], s[2] & 0xff, s[2] >> 8, s[3],
			    s[4]);
			ipc_note(" %csvc %#x/%u@%u:%#x;", type == Q_NEW_SERVER ? '+' : '-', s[1], s[2] >> 8, s[3], s[4]);
			if (s[1] == WLFW_SERVICE && type == Q_NEW_SERVER) {
				ipc.wlfw_seen = true;
				printf("SWEET IPC: WLFW is up at %u:%#x: the WLAN PD runs\n", s[3], s[4]);
			}
			if (s[1] == WLFW_SERVICE) {
				wf_server(s[3], s[4], type == Q_NEW_SERVER);
			}
		}
		break;
	case Q_DATA:
		if (dport == QRTR_RMTFS_PORT) {
			rmtfs_rx(snode, sport, pl, size);
		} else if (ipc.pdm && dport == QRTR_PDM_PORT) {
			pdm_rx(snode, sport, pl, size);
		} else if (ipc.wlfw && dport == WLFW_PORT_LOCAL) {
			wf_rx(snode, sport, pl, size);
		} else if (tftp_rx(dport, snode, sport, pl, size)) {
			/* TFTP server or one of its transfers */
		} else {
			printf("SWEET IPC: qrtr: %u bytes from %u:%#x to port %#x (no server)\n", size, snode, sport, dport);
		}
		if (confirm) {
			/* qrtr_send_resume_tx(): from the receiving port back to the sender */
			uint32_t r[5] = { Q_RESUME_TX, dnode, dport, 0, 0 };
			(void)ipc_qrtr_send(Q_RESUME_TX, dport, snode, sport, r, sizeof(r));
		}
		break;
	case Q_RESUME_TX:
		break;
	case Q_DEL_CLIENT:
		if (size >= 12) {
			uint32_t d[3];
			memcpy(d, pl, 12);
			tftp_client_gone(d[1], d[2], false);
		}
		break;
	case Q_BYE:
		printf("SWEET IPC: qrtr: bye from node %u\n", snode);
		tftp_client_gone(snode, 0, true);
		break;
	default:
		printf("SWEET IPC: qrtr: control %u from %u:%#x (%u bytes)\n", type, snode, sport, size);
		break;
	}
}

/* step 15: rmtfs buffer to HLOS + MSS (qcom_rmtfs_mem_probe), GLINK descriptor + our FIFO, VERSION */
static bool
ms_ipc_setup(void)
{
	memset(&ipc, 0, sizeof(ipc));
	int tftp = wl_gate("sweettftp");
	ipc.tftp = tftp == 1;
	int pdm = wl_gate("sweetpdm");
	ipc.pdm = pdm == 1;
	int wlfw = wl_gate("sweetwlfw");
	ipc.wlfw = wlfw == 1;
	int ce = wl_gate("sweetce");
	ipc.ce = ipc.wlfw && ce == 1;
	int wmi = wl_gate("sweetwmi");
	ipc.wmi = ipc.ce && wmi == 1;
	int scn = wl_gate("sweetscan");
	ipc.scan = ipc.wmi && scn == 1;
	memset(&wf, 0, sizeof(wf));
	if (ipc.wlfw && !wf_rails()) {
		ipc.wlfw = false;
	}
	ipc.features = GLINK_FEATURE_REUSE;
	ipc.node = 0;
	ipc.rmtfs_perm = VMBIT(SCM_VMID_HLOS);
	ipc.win_base = trunc_page_64(RMTFS_MEM_PA);
	ipc.win_len = round_page_64(RMTFS_MEM_PA + RMTFS_MEM_SIZE) - ipc.win_base;
	ipc.win = ml_io_map_unmappable(ipc.win_base, ipc.win_len, VM_WIMG_WCOMB);
	if (!ipc.win) {
		printf("SWEET IPC: rmtfs buffer mapping failed\n");
		return false;
	}
	uint32_t src = SCM_VMID_HLOS, dst[2] = { SCM_VMID_HLOS, SCM_VMID_MSS_MSA }, perm[2] = { SCM_PERM_RW, SCM_PERM_RW };
	if (!ms_assign_list("rmtfs", RMTFS_MEM_PA, RMTFS_MEM_SIZE, &src, 1, dst, perm, 2)) {
		return false;
	}
	ipc.rmtfs_perm = VMBIT(SCM_VMID_HLOS) | VMBIT(SCM_VMID_MSS_MSA);
	uint32_t sz = 0;
	ipc.desc = ms_smem_alloc(GLINK_DESC_ITEM, 32);
	if (!ipc.desc || ms_smem_item(0, 1, GLINK_DESC_ITEM, &sz) != ipc.desc || sz != 32) {
		printf("SWEET IPC: glink descriptor not usable (size %u)\n", sz);
		return false;
	}
	ipc.tx = ms_smem_alloc(GLINK_TX_ITEM, GLINK_TX_SIZE);
	if (!ipc.tx || ms_smem_item(0, 1, GLINK_TX_ITEM, &sz) != ipc.tx || sz < 1024 || (sz & 7)) {
		printf("SWEET IPC: glink TX FIFO not usable (size %u)\n", sz);
		return false;
	}
	ipc.tx_len = sz;                        /* the item's own size, as qcom_smem_get() returns it */
	wl_wr(wl.smem, ipc.desc + 8, 0);        /* *rx_pipe->tail = 0 */
	wl_wr(wl.smem, ipc.desc + 4, 0);        /* *tx_pipe->head = 0 */
	bool v = ipc_tx_cmd(G_VERSION, 1, ipc.features);
	printf("SWEET IPC: glink up: descriptor +%#x, TX FIFO +%#x (%u bytes), version 1 features %#x %s\n", ipc.desc,
	    ipc.tx, ipc.tx_len, ipc.features, v ? "sent" : "NOT SENT");
	return v;
}

/*
 * ---- WL3/WL4: the station (sweet80211=3 joins). What ath10k + mac80211 + wpa_supplicant do for a client, in the
 * service thread (docs/WIFI_IOS26.md 6.3, the order of ath10k mac.c): STOP_SCAN if one runs, VDEV_START on the AP's
 * channel (VDEV_START_RESP), STA_POWERSAVE_MODE off, beacon interval and management rate, PEER_CREATE (HTT PEER_MAP),
 * open-system authentication and the association request through WMI MGMT_TX_SEND by reference (HTT TX_FRM type
 * MGMT when the firmware lacks service 76), PEER_ASSOC (+ SMPS), VDEV_UP; then for WPA2-PSK the 4-way handshake
 * (sweet_wpa.c) over the data path and VDEV_INSTALL_KEY pairwise (HTT SEC_IND), PEER_SET_PARAM authorize, group.
 * Data: HTT TX_FRM native wifi (ext descriptor in the frag bank, two CE4 gather descriptors), TX_COMPL_IND frees the
 * msdu id; RX_IN_ORD_PADDR_IND hands back RX ring buffers (payload at +360), which are posted again at once.
 */
#define STA_MGMT_OFF            0x430000u       /* 8 management frame buffers of 1 KiB */
#define STA_MGMT_N              8u
#define STA_TXBUF_OFF           0x438000u       /* per msdu id: HTC header + HTT TX_FRM descriptor (64 bytes) */
#define STA_TXFR_OFF            0x440000u       /* per msdu id: the native-wifi frame (2 KiB) */
#define STA_NTX                 256u            /* msdu ids in use (of HTT_FRAG_DESCS) */
#define STA_TXQ                 64u             /* Ethernet frames queued by en0 for the service thread */
#define STA_TXQ_MAX             1600u
#define STA_WMIQ                16u
#define STA_WMI_MAX             320u
#define STA_RXDESC              360u            /* sizeof(struct htt_rx_desc_v2): the payload offset */

enum { ST_IDLE, ST_STOPSCAN, ST_START, ST_PEER, ST_AUTH, ST_ASSOC, ST_UP, ST_4WAY, ST_KEYS, ST_CONNECTED, ST_DOWN };
static const char *const st_name[] = { "idle", "stop-scan", "vdev-start", "peer", "auth", "assoc", "up", "4-way",
	                               "keys", "CONNECTED", "teardown" };

static struct {
	int state;
	struct sweet_wlan_join req;     /* the join being done (service thread only) */
	struct sweet_wlan_join pend;    /* the next join, written by the ioctl under sta_lock */
	volatile bool req_pending, leave_pending;
	volatile int result;            /* SWEET_WLAN_JOIN_* */
	uint64_t t_ms, join_ms;         /* state entered, join started */
	unsigned tries;
	/* the BSS */
	int bss;                        /* scan cache index */
	uint8_t bssid[6];
	uint16_t mhz, beacon_int, ap_cap, aid;
	uint8_t dtim, mgmt_rate;
	bool rsn, ht, wmm, svc_mgmt_wmi;
	uint32_t group_cipher;
	struct swf_assoc_resp ar;
	/* firmware state */
	bool vdev_started, vdev_up, peer, peer_mapped, start_resp, stopped, sec_ind, ptk_installed, connected, by_ap;
	unsigned down_step;
	bool had_peer, flushed;
	unsigned txlog;                 /* TX completions logged (budget) */
	uint8_t eapol_hold[256];        /* message 1 that arrived before PEER_ASSOC / VDEV_UP were through */
	uint16_t eapol_hold_len;
	uint16_t peer_id, seq;
	uint32_t start_status;
	unsigned keys_step;
	bool key_pending[2];            /* pairwise, group */
	uint8_t ptk[16], gtk[16];
	unsigned gtk_idx;
	int eapol_msdu;                 /* msdu id of the last EAPOL frame sent, -1 = none in flight */
	uint64_t keys_ms;
	struct sweet_wpa wpa;
	/* management TX: one frame in flight, 8 buffers / desc ids in turn */
	bool mgmt_busy;
	unsigned mgmt_slot;
	int mgmt_status;                /* completion status, -1 = not yet */
	/* data path */
	uint8_t txfree[STA_NTX];        /* 1 = msdu id free */
	unsigned tx_inflight, rx_idx;
	uint64_t tx_frames, tx_bytes, tx_fail, tx_drop, rx_frames, rx_bytes, rx_drop, rx_eapol, tx_eapol, rx_ind;
	int8_t rssi;
	/* the frames en0 hands over */
	uint8_t *txq;
	uint16_t txq_len[STA_TXQ];
	unsigned txq_head, txq_n;
	/* WMI commands, one in flight */
	uint8_t wq[STA_WMIQ][STA_WMI_MAX];
	uint16_t wq_len[STA_WMIQ];
	unsigned wq_head, wq_n;
	uint64_t last_status_ms;
	uint32_t kickouts, bmiss, deauths;
} sta;
static LCK_GRP_DECLARE(sta_grp, "sweet_wlan_sta");
static LCK_MTX_DECLARE(sta_lock, &sta_grp);

static void sta_set_state(int s);
static void sta_fail(int result, const char *why);

/* ---- WMI command queue ---- */
static bool
sta_wmi(const uint8_t *c, uint32_t n, const char *what)
{
	if (n > STA_WMI_MAX || sta.wq_n >= STA_WMIQ) {
		printf("SWEET WLAN sta: WMI queue full, %s dropped\n", what);
		return false;
	}
	unsigned k = (sta.wq_head + sta.wq_n) % STA_WMIQ;
	memcpy(sta.wq[k], c, n);
	sta.wq_len[k] = (uint16_t)n;
	sta.wq_n++;
	return true;
}

static void
sta_wmi_pump(void)
{
	while (sta.wq_n && wce.wmi_credits) {
		if (!wce_send(1, wce.wmi_eid, sta.wq[sta.wq_head], sta.wq_len[sta.wq_head])) {
			return;
		}
		sta.wq_head = (sta.wq_head + 1) % STA_WMIQ;
		sta.wq_n--;
	}
}

static void
sta_vdev_param(uint32_t param, uint32_t value, const char *what)
{
	uint8_t c[32];
	uint32_t v[3] = { 0, param, value };
	sta_wmi(c, scan_cmd(c, 0x5008, 95, v, 12), what);
}

static void
sta_peer_param(uint32_t param, uint32_t value, const char *what)
{
	uint8_t c[32];
	uint32_t v[5] = { 0, 0, 0, param, value };
	memcpy(&v[1], sta.bssid, 6);
	sta_wmi(c, scan_cmd(c, 0x6004, 100, v, 20), what);
}

/* ---- CE4: two gather descriptors (ath10k_snoc_hif_tx_sg + ath10k_ce_send_nolock_64) ---- */
static bool
sta_ce4_send2(uint64_t pa0, uint16_t len0, uint64_t pa1, uint16_t len1)
{
	unsigned r = 4;                         /* wce_ring[4] = CE4 */
	uint32_t b = WCE_BASE(wce_ring[r].ce), mask = wce_ring[r].n - 1, wr = wce.wr[r];
	uint32_t srri = wl_rd(wce.regs, b + CE_CURRENT_SRRI) & mask;
	if (((srri - 1 - wr) & mask) < 2) {
		return false;
	}
	uint16_t meta = 0;                      /* transfer id 0, as ath10k_htt_tx_64 */
	struct wce_desc *d = wce_desc(r, wr);
	/* CE_SEND_FLAG_GATHER (0x10000) lands in the address high word with CE_WCN3990_DESC_FLAGS_GATHER (bit 31) */
	d->addr = (pa0 & 0x7ffffffffull) | (0x10000ull << 32) | (1ull << 63);
	d->nbytes = len0;
	d->flags = (uint16_t)(meta | 1);        /* CE_DESC_FLAGS_GATHER */
	d->hash = 0;
	wr = (wr + 1) & mask;
	d = wce_desc(r, wr);
	d->addr = pa1 & 0x7ffffffffull;
	d->nbytes = len1;
	d->flags = meta;
	d->hash = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	wr = (wr + 1) & mask;
	wce.wr[r] = wr;
	wl_wr(wce.regs, 0x32010u, wr);          /* CE4 shadow source write index */
	return true;
}

/* HTT TX_FRM for msdu id `id` whose frame is already in its buffer: data (ext desc) or management */
static bool
sta_htt_tx(unsigned id, uint16_t len, bool mgmt, bool no_encrypt, unsigned tid)
{
	uint64_t frame_pa = WCE_POOL_PA + STA_TXFR_OFF + (uint64_t)id * 2048;
	uint64_t txbuf_pa = WCE_POOL_PA + STA_TXBUF_OFF + (uint64_t)id * 64;
	uint8_t *tb = (uint8_t *)(wce.pool + STA_TXBUF_OFF + (uint64_t)id * 64);
	uint64_t frags = frame_pa;
	if (!mgmt) {
		uint8_t *ext = (uint8_t *)(wce.pool + HTT_FRAG_OFF + (uint64_t)id * HTT_FRAG_DESC_SIZE);
		memset(ext, 0, HTT_FRAG_DESC_SIZE);
		uint32_t lo = (uint32_t)frame_pa;
		uint16_t hi = (uint16_t)(frame_pa >> 32);
		memcpy(ext + 24, &lo, 4);
		memcpy(ext + 28, &hi, 2);
		memcpy(ext + 30, &len, 2);
		frags = WCE_POOL_PA + HTT_FRAG_OFF + (uint64_t)id * HTT_FRAG_DESC_SIZE;
	}
	uint16_t prefetch = (uint16_t)((MIN(len, (uint16_t)50) + 3) & ~3u);
	memset(tb, 0, 28);
	tb[0] = wce.htt_eid;                    /* HTC header: eid, flags 0, len = 20 + prefetch */
	uint16_t hl = (uint16_t)(20 + prefetch);
	memcpy(tb + 2, &hl, 2);
	tb[8] = 1;                              /* HTT_H2T_MSG_TYPE_TX_FRM */
	tb[9] = (uint8_t)(1u | (no_encrypt ? 4u : 0u) | ((mgmt ? 3u : 1u) << 5));   /* MAC_HDR_PRESENT, pkt type */
	uint16_t f1 = (uint16_t)(0u | ((tid & 0x1f) << 6) | 0x800u);                /* vdev 0, ext tid, POSTPONED */
	memcpy(tb + 10, &f1, 2);
	memcpy(tb + 12, &len, 2);
	uint16_t id16 = (uint16_t)id, peer = 0xffff;
	memcpy(tb + 14, &id16, 2);
	memcpy(tb + 16, &frags, 8);
	memcpy(tb + 24, &peer, 2);              /* peerid invalid, freq 0 */
	__asm__ volatile ("dsb sy" ::: "memory");
	return sta_ce4_send2(txbuf_pa + 0, 28, frame_pa, prefetch);
}

static int
sta_txid_alloc(void)
{
	for (unsigned k = 0; k < STA_NTX; k++) {
		if (sta.txfree[k]) {
			sta.txfree[k] = 0;
			sta.tx_inflight++;
			return (int)k;
		}
	}
	return -1;
}

static void
sta_txid_free(unsigned id)
{
	if (id < STA_NTX && !sta.txfree[id]) {
		sta.txfree[id] = 1;
		sta.tx_inflight--;
	}
}

/* one Ethernet II frame out as native wifi; protected once the pairwise key is in */
static int
sta_tx_eth(const uint8_t *eth, size_t len, bool eapol)
{
	int id = sta_txid_alloc();
	if (id < 0) {
		sta.tx_drop++;
		return ENOBUFS;
	}
	uint8_t *fr = (uint8_t *)(wce.pool + STA_TXFR_OFF + (uint64_t)id * 2048);
	size_t n = swf_eth_to_nwifi(eth, len, sta.bssid, fr, 2048);
	if (n == 0) {
		sta_txid_free((unsigned)id);
		sta.tx_drop++;
		return EINVAL;
	}
	bool prot = sta.ptk_installed;
	if (prot) {
		fr[1] |= 0x40;                  /* Protected: the firmware encrypts with the pairwise key */
	}
	uint16_t sc = (uint16_t)(sta.seq++ << 4);
	memcpy(fr + 22, &sc, 2);
	/*
	 * ath10k_htt_tx_get_tid: a QoS (WMM) peer gets mac80211's QoS data with the TID moved into the descriptor
	 * (EAPOL priority 7, best effort 0); ext tid 16 (NON_QOS_MCAST_BCAST) only for non-QoS peers. Boot 52: EAPOL
	 * message 2 sent with 16 to a WMM AP never reached it.
	 */
	unsigned tid = sta.ar.wmm ? (eapol ? 7u : 0u) : 16u;
	if (!sta_htt_tx((unsigned)id, (uint16_t)n, false, !prot, tid)) {
		sta_txid_free((unsigned)id);
		sta.tx_drop++;
		return ENOBUFS;
	}
	if (eapol) {
		sta.eapol_msdu = id;
		sta.tx_eapol++;
		uint16_t ki = len >= 14 + 7 ? (uint16_t)((eth[14 + 5] << 8) | eth[14 + 6]) : 0;
		printf("SWEET WLAN sta: EAPOL out: %zu bytes, key info %#x, msdu %d, tid %u, %s, CE4 wr %u\n", len - 14, ki, id,
		    tid, prot ? "protected" : "clear", wce.wr[4]);
	}
	sta.tx_frames++;
	sta.tx_bytes += len;
	return 0;
}

/* ---- management frames ---- */
static bool
sta_mgmt_tx(const uint8_t *f, size_t len, const char *what)
{
	if (len > 1024 || sta.mgmt_busy) {
		return false;
	}
	uint16_t sc = (uint16_t)(sta.seq++ << 4);
	if (sta.svc_mgmt_wmi) {
		unsigned slot = sta.mgmt_slot++ % STA_MGMT_N;
		uint8_t *buf = (uint8_t *)(wce.pool + STA_MGMT_OFF + slot * 1024u);
		memcpy(buf, f, len);
		memcpy(buf + 22, &sc, 2);
		__asm__ volatile ("dsb sy" ::: "memory");
		uint64_t pa = WCE_POOL_PA + STA_MGMT_OFF + slot * 1024u;
		uint32_t blen = (uint32_t)((MIN(len, (size_t)64) + 3) & ~3u);
		uint32_t m[7] = { 0, slot, 0, (uint32_t)pa, (uint32_t)(pa >> 32), (uint32_t)len, blen };
		uint8_t c[8 + 28 + 4 + 64];
		uint32_t n = scan_cmd(c, 0x7008, 422, m, 28);
		scan_tlv(c, &n, 17, buf, (uint16_t)blen);
		if (!sta_wmi(c, n, what)) {
			return false;
		}
	} else {
		int id = sta_txid_alloc();
		if (id < 0) {
			return false;
		}
		uint8_t *fr = (uint8_t *)(wce.pool + STA_TXFR_OFF + (uint64_t)id * 2048);
		memcpy(fr, f, len);
		memcpy(fr + 22, &sc, 2);
		if (!sta_htt_tx((unsigned)id, (uint16_t)len, true, true, 17)) {
			sta_txid_free((unsigned)id);
			return false;
		}
	}
	sta.mgmt_busy = true;
	sta.mgmt_status = -1;
	printf("SWEET WLAN sta: %s sent (%zu bytes, %s)\n", what, len, sta.svc_mgmt_wmi ? "WMI by reference" : "HTT");
	return true;
}

static void
sta_send_auth(void)
{
	uint8_t f[64];
	size_t n = swf_auth_req(f, sizeof(f), sta.bssid, scan_mac);
	if (sta_mgmt_tx(f, n, "authentication")) {
		sta.tries++;
		sta.t_ms = ms_now_ms();
	}
}

static void
sta_send_assoc(void)
{
	struct sweet_wlan_bss *b = kalloc_data(sizeof(*b), Z_WAITOK | Z_ZERO);
	uint8_t *f = kalloc_data(512, Z_WAITOK | Z_ZERO);
	if (b && f && sweet_wlan_bss_get((unsigned)sta.bss, b) == 0) {
		struct swf_assoc_params p;
		memset(&p, 0, sizeof(p));
		memcpy(p.bssid, sta.bssid, 6);
		memcpy(p.sa, scan_mac, 6);
		p.ap_cap = sta.ap_cap;
		p.listen_interval = 1;
		p.mhz = sta.mhz;
		p.ap_ies = b->ie;
		p.ap_ies_len = b->ie_len;
		p.rsn_ie = sta.rsn ? sta.req.rsn_ie : NULL;
		p.rsn_ie_len = sta.rsn ? sta.req.rsn_ie_len : 0;
		p.ht = sta.ht;
		size_t n = swf_assoc_req(f, 512, &p);
		if (n == 0) {
			kfree_data(b, sizeof(*b));
			kfree_data(f, 512);
			sta_fail(SWEET_WLAN_JOIN_UNSUPPORTED, "no common rates / no SSID element for the association request");
			return;
		}
		if (sta_mgmt_tx(f, n, "association request")) {
			sta.tries++;
			sta.t_ms = ms_now_ms();
		}
	}
	if (b) {
		kfree_data(b, sizeof(*b));
	}
	if (f) {
		kfree_data(f, 512);
	}
}

/* ---- the 4-way handshake glue (sweet_wpa.c ops, service thread) ---- */
static void
sta_wpa_tx(void *arg __unused, const uint8_t *frame, size_t len)
{
	uint8_t eth[14 + 256];
	if (len > 256) {
		return;
	}
	memcpy(eth, sta.bssid, 6);
	memcpy(eth + 6, scan_mac, 6);
	eth[12] = 0x88;
	eth[13] = 0x8e;
	memcpy(eth + 14, frame, len);
	(void)sta_tx_eth(eth, 14 + len, true);
}

static int
sta_wpa_key(void *arg __unused, int pairwise, unsigned idx, uint32_t cipher, const uint8_t *key, size_t key_len,
    const uint8_t rsc[8] __unused)
{
	if (cipher != SWEET_WPA_CIPHER_CCMP || key_len != 16) {
		return ENOTSUP;
	}
	if (pairwise) {
		memcpy(sta.ptk, key, 16);
		sta.key_pending[0] = true;
	} else {
		memcpy(sta.gtk, key, 16);
		sta.gtk_idx = idx;
		sta.key_pending[1] = true;
	}
	return 0;
}

static void
sta_wpa_done(void *arg __unused, int status)
{
	printf("SWEET WLAN sta: 4-way handshake %s (%d)\n", status ? "FAILED" : "done", status);
	if (status) {
		sta_fail(SWEET_WLAN_JOIN_EAPOL, "4-way handshake failed");
	} else {
		sta.keys_ms = ms_now_ms();
		sta_set_state(ST_KEYS);
	}
}

static void
sta_random(uint8_t *buf, size_t len)
{
	read_random(buf, (u_int)len);
}

static const struct sweet_wpa_ops sta_wpa_ops = { sta_wpa_tx, sta_wpa_key, sta_wpa_done, sta_random };

static void
sta_install_key(bool pairwise)
{
	uint8_t c[8 + 92 + 4 + 16];
	uint32_t k[23];
	memset(k, 0, sizeof(k));
	k[0] = 0;                               /* vdev */
	memcpy(&k[1], sta.bssid, 6);            /* the AP for both keys */
	k[3] = pairwise ? 0 : sta.gtk_idx;
	k[4] = pairwise ? 0 : 1;                /* PAIRWISE / GROUP */
	k[5] = 4;                               /* WMI_TLV_CIPHER_AES_CCM */
	k[20] = 16;                             /* key_len; RSCs 0 as ath10k */
	uint32_t n = scan_cmd(c, 0x5009, 96, k, 92);
	scan_tlv(c, &n, 17, pairwise ? sta.ptk : sta.gtk, 16);
	sta.sec_ind = false;
	sta_wmi(c, n, pairwise ? "install pairwise key" : "install group key");
	printf("SWEET WLAN sta: installing the %s key (CCMP%s)\n", pairwise ? "pairwise" : "group",
	    pairwise ? "" : (sta.gtk_idx == 2 ? ", index 2" : ", index 1"));
}

/* ---- state machine ---- */
static void
sta_set_state(int s)
{
	if (s != sta.state) {
		printf("SWEET WLAN sta: %s -> %s (%llu ms into the join)\n", st_name[sta.state], st_name[s],
		    sta.join_ms ? ms_now_ms() - sta.join_ms : 0);
	}
	sta.state = s;
	sta.t_ms = ms_now_ms();
	sta.tries = 0;
}

/* tear down whatever was set up (ST_DOWN does it in steps); the result stays (a failed join reports it) */
static void
sta_teardown_start(uint16_t reason)
{
	bool was_connected = sta.connected;
	sta.connected = false;
	sta.ptk_installed = false;
	sweet_wpa_stop(&sta.wpa);
	bzero(sta.ptk, sizeof(sta.ptk));
	bzero(sta.gtk, sizeof(sta.gtk));
	bzero(sta.req.pmk, sizeof(sta.req.pmk));
	sta.key_pending[0] = sta.key_pending[1] = false;
	sta.eapol_hold_len = 0;
	if (was_connected) {
		sweet80211_link(0, reason, sta.by_ap);
	}
	sta.mgmt_busy = false;
	if (!sta.by_ap && (sta.vdev_up || sta.state == ST_ASSOC || sta.state == ST_UP || sta.state == ST_4WAY ||
	    sta.state == ST_KEYS || was_connected)) {
		uint8_t f[32];
		size_t n = swf_deauth(f, sizeof(f), sta.bssid, scan_mac, 3);   /* leaving */
		(void)sta_mgmt_tx(f, n, "deauthentication");
	}
	sta.down_step = 0;
	sta_set_state(ST_DOWN);
}

/* the service left the scan states (WLFW failure, modem down, service stopping): forget the station */
static void
sta_abort(const char *why)
{
	if (sta.state == ST_IDLE && !sta.req_pending && !sta.leave_pending) {
		return;
	}
	printf("SWEET WLAN sta: abort in %s: %s\n", st_name[sta.state], why);
	if (sta.connected) {
		sta.connected = false;
		sweet80211_link(0, 1, false);
	}
	lck_mtx_lock(&sta_lock);
	sta.req_pending = sta.leave_pending = false;
	if (sta.result == SWEET_WLAN_JOIN_RUNNING) {
		sta.result = SWEET_WLAN_JOIN_FAILED;
	}
	lck_mtx_unlock(&sta_lock);
	sweet_wpa_stop(&sta.wpa);
	sta.ptk_installed = sta.vdev_up = sta.peer = sta.vdev_started = false;
	sta.wq_n = 0;
	sta.state = ST_IDLE;
}

static void
sta_fail(int result, const char *why)
{
	printf("SWEET WLAN sta: join FAILED in %s: %s (result %d)\n", st_name[sta.state], why, result);
	ipc_note(" sta FAIL %s/%d;", st_name[sta.state], result);
	lck_mtx_lock(&sta_lock);
	bool report = !sta.req_pending;
	if (report) {
		sta.result = result;            /* not when a newer join is already waiting */
	}
	lck_mtx_unlock(&sta_lock);
	if (report) {
		sweet80211_join_failed(result); /* the async join waits for ASSOC_DONE */
	}
	sta_teardown_start(1);
}

/* pick the BSS: the requested BSSID, else the strongest with this SSID and the matching security */
static bool
sta_pick_bss(void)
{
	struct sweet_wlan_bss *b = kalloc_data(sizeof(*b), Z_WAITOK | Z_ZERO);
	int best = -1, best_rssi = -1000;
	static const uint8_t zero[6];
	bool any = memcmp(sta.req.bssid, zero, 6) == 0;
	if (!b) {
		return false;
	}
	for (unsigned i = 0; sweet_wlan_bss_get(i, b) == 0; i++) {
		if (b->ssid_len != sta.req.ssid_len || memcmp(b->ssid, sta.req.ssid, b->ssid_len) ||
		    (!any && memcmp(b->bssid, sta.req.bssid, 6))) {
			continue;
		}
		bool has_rsn = swf_ie_find(b->ie, b->ie_len, 48) != NULL;
		if (has_rsn != (sta.req.rsn_ie_len != 0)) {
			continue;
		}
		if (b->rssi > best_rssi) {
			best = (int)i;
			best_rssi = b->rssi;
		}
	}
	if (best >= 0 && sweet_wlan_bss_get((unsigned)best, b) == 0) {
		sta.bss = best;
		memcpy(sta.bssid, b->bssid, 6);
		sta.mhz = b->mhz;
		sta.beacon_int = b->beacon_int;
		sta.ap_cap = b->cap;
		sta.rssi = b->rssi;
		sta.rsn = sta.req.rsn_ie_len != 0;
		sta.ht = swf_ie_find(b->ie, b->ie_len, 45) != NULL;
		const uint8_t *tim = swf_ie_find(b->ie, b->ie_len, 5);
		sta.dtim = tim && tim[1] >= 2 && tim[3] ? tim[3] : 1;
		/* management rate: the lowest basic rate (ath10k_recalculate_mgmt_rate), hw code | preamble << 6 */
		static const uint8_t rate_val[12] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
		static const uint8_t rate_hw[12] = { 0x43, 0x42, 0x41, 0x40, 0x03, 0x07, 0x02, 0x06, 0x01, 0x05, 0x00, 0x04 };
		int lo = -1;
		for (uint8_t id = 1; id != 0; id = id == 1 ? 50 : 0) {
			const uint8_t *e = swf_ie_find(b->ie, b->ie_len, id);
			for (unsigned k = 0; e && k < e[1]; k++) {
				for (int r = 0; r < 12; r++) {
					if ((e[2 + k] & 0x80) && (e[2 + k] & 0x7f) == rate_val[r] && (lo < 0 || rate_val[r] < rate_val[lo])) {
						lo = r;
					}
				}
			}
		}
		sta.mgmt_rate = lo >= 0 ? rate_hw[lo] : (sta.mhz > 4900 ? 0x03 : 0x43);
		/* the AP's RSN element (byte-compared with message 3) and the group cipher */
		const uint8_t *rsn = swf_ie_find(b->ie, b->ie_len, 48);
		sweet_wpa_stop(&sta.wpa);
		sta.group_cipher = 0;
		if (sta.rsn && sta.req.rsn_ie_len >= 8) {
			sta.group_cipher = ((uint32_t)sta.req.rsn_ie[4] << 24) | ((uint32_t)sta.req.rsn_ie[5] << 16) |
			    ((uint32_t)sta.req.rsn_ie[6] << 8) | sta.req.rsn_ie[7];
			sweet_wpa_start(&sta.wpa, &sta_wpa_ops, NULL, sta.req.pmk, sta.bssid, scan_mac, sta.req.rsn_ie,
			    sta.req.rsn_ie_len, rsn, rsn ? (size_t)rsn[1] + 2 : 0, sta.group_cipher);
		}
		printf("SWEET WLAN sta: BSS %u %02x:%02x:%02x:%02x:%02x:%02x %u MHz %d dBm, beacon %u TU, dtim %u, cap %#x, %s%s, "
		    "mgmt rate %#x\n", best, sta.bssid[0], sta.bssid[1], sta.bssid[2], sta.bssid[3], sta.bssid[4], sta.bssid[5],
		    sta.mhz, sta.rssi, sta.beacon_int, sta.dtim, sta.ap_cap, sta.rsn ? "WPA2-PSK" : "open", sta.ht ? ", HT" : "",
		    sta.mgmt_rate);
	}
	kfree_data(b, sizeof(*b));
	return best >= 0;
}

static void
sta_begin(void)
{
	lck_mtx_lock(&sta_lock);
	sta.req = sta.pend;
	bzero(sta.pend.pmk, sizeof(sta.pend.pmk));
	sta.req_pending = false;
	lck_mtx_unlock(&sta_lock);
	sta.join_ms = ms_now_ms();
	sta.vdev_started = sta.vdev_up = sta.peer = sta.peer_mapped = sta.connected = sta.ptk_installed = false;
	sta.start_resp = sta.stopped = sta.sec_ind = sta.by_ap = false;
	sta.key_pending[0] = sta.key_pending[1] = false;
	sta.keys_step = 0;
	sta.mgmt_busy = false;
	sta.eapol_msdu = -1;
	sta.eapol_hold_len = 0;
	sta.aid = 0;
	sta.flushed = false;
	sta.txlog = 0;
	memset(&sta.ar, 0, sizeof(sta.ar));
	sta.svc_mgmt_wmi = wmi_svc_on(76);      /* WMI_TLV_SERVICE_MGMT_TX_WMI */
	printf("SWEET WLAN sta: join \"%.*s\" (%s), management TX %s, rx reorder offload %s\n", sta.req.ssid_len,
	    sta.req.ssid, sta.req.rsn_ie_len ? "WPA2-PSK" : "open", sta.svc_mgmt_wmi ? "WMI by reference" : "HTT",
	    wmi_svc_on(65) ? "on" : "OFF");
	if (sta.req.rsn_ie_len) {
		uint32_t gc = 0;
		uint8_t ie[64];
		/* wifid built this element; the station supports CCMP pairwise + PSK, and a CCMP group key */
		if (sweet_wpa_build_ie(sta.req.rsn_ie, sta.req.rsn_ie_len, ie, sizeof(ie), &gc) == 0 ||
		    gc != SWEET_WPA_CIPHER_CCMP) {
			sta.state = ST_IDLE;
			sta.result = SWEET_WLAN_JOIN_UNSUPPORTED;
			printf("SWEET WLAN sta: RSN element not CCMP/CCMP/PSK: refused\n");
			sweet80211_join_failed(sta.result);
			return;
		}
	}
	if (!sta_pick_bss()) {
		sta.state = ST_IDLE;
		sta.result = SWEET_WLAN_JOIN_NO_BSS;
		printf("SWEET WLAN sta: no BSS with that SSID and security in the last scan\n");
		sweet80211_join_failed(sta.result);
		return;
	}
	sta_set_state(ST_STOPSCAN);
}

static void
sta_vdev_start(void)
{
	uint8_t c[128];
	uint32_t v[18];
	memset(v, 0, sizeof(v));                /* vdev 0; beacon interval / dtim 0 as ath10k on a fresh STA vdev */
	uint32_t n = scan_cmd(c, 0x5003, 88, v, 72);
	bool g5 = sta.mhz > 4900, dfs = sta.mhz >= 5260 && sta.mhz <= 5720;
	bool ht = sta.ht;
	uint32_t mode = g5 ? (ht ? 4u : 0u) : (ht ? 5u : 1u);   /* 11NA_HT20 / 11A, 11NG_HT20 / 11G */
	uint32_t ch[6] = { sta.mhz, sta.mhz, 0, mode | (dfs ? (1u << 10) : 0), 0u | (40u << 8) | (40u << 16), 0u | (40u << 8) };
	scan_tlv(c, &n, 80, ch, 24);
	scan_tlv(c, &n, 18, NULL, 0);
	sta.start_resp = false;
	sta.vdev_started = true;                /* from here a teardown sends VDEV_STOP (even for a late response) */
	sta_wmi(c, n, "vdev start");
}

/* PEER_ASSOC (ath10k_peer_assoc_prepare + gen_peer_assoc) from the association response */
static void
sta_peer_assoc(void)
{
	static const uint8_t ours[12] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
	uint8_t legacy[12], htr[16];
	unsigned nl = 0, nh = 0;
	bool g5 = sta.mhz > 4900;
	for (unsigned r = 0; r < 12; r++) {
		if (g5 && r < 4) {
			continue;
		}
		for (unsigned k = 0; k < sta.ar.nrates; k++) {
			if ((sta.ar.rates[k] & 0x7f) == ours[r]) {
				legacy[nl++] = (uint8_t)(ours[r] | (r < 4 ? 0x80 : 0));
				break;
			}
		}
	}
	bool ht = sta.ht && sta.ar.ht;
	uint32_t a[19];
	memset(a, 0, sizeof(a));
	memcpy(&a[0], sta.bssid, 6);
	a[2] = 0;                               /* vdev */
	a[3] = 1;                               /* new_assoc */
	a[4] = sta.aid;
	a[5] = 0x1 | (sta.ar.wmm ? 0x2 : 0) | (sta.rsn ? 0x4 : 0) | (ht ? 0x1000 : 0);
	a[6] = sta.ar.cap;
	a[7] = 1;                               /* listen interval (forced 1 for a STA) */
	a[12] = 1;                              /* nss */
	if (ht) {
		uint16_t hc = (uint16_t)(sta.ar.ht_cap[0] | (sta.ar.ht_cap[1] << 8));
		uint8_t ampdu = sta.ar.ht_cap[2];
		static const uint8_t dens[8] = { 0, 1, 1, 1, 2, 4, 8, 16 };
		a[8] = hc;
		a[9] = (1u << (13 + (ampdu & 3))) - 1;
		a[10] = dens[(ampdu >> 2) & 7];
		a[11] = 0x08 | ((hc & 0x20) ? 0x04 : 0) | ((sta.ar.ht_cap[4] != 0) ? 0x01 : 0) | (((hc & 0x300) >> 8) << 6);
		for (unsigned i = 0; i < 16; i++) {
			if (sta.ar.ht_cap[3 + i / 8] & (1u << (i % 8))) {
				htr[nh++] = (uint8_t)i;
			}
		}
		if (nh == 0) {                  /* the firmware asserts on an HT peer without HT rates (mac.c) */
			for (unsigned i = 0; i < 8; i++) {
				htr[nh++] = (uint8_t)i;
			}
		}
		a[12] = sta.ar.ht_cap[4] ? 2 : 1;
		a[14] = g5 ? 4 : 5;             /* MODE_11NA_HT20 / MODE_11NG_HT20 */
	} else {
		a[14] = g5 ? 0 : (nl > 4 || (nl && !(legacy[0] & 0x80)) ? 1 : 2);   /* 11A / 11G / 11B */
	}
	a[17] = nl;
	a[18] = nh;
	uint8_t c[8 + 76 + 4 + 12 + 4 + 16 + 4 + 16];
	uint32_t n = scan_cmd(c, 0x6005, 101, a, 76);
	uint8_t pad[16];
	memset(pad, 0, sizeof(pad));
	memcpy(pad, legacy, nl);
	scan_tlv(c, &n, 17, pad, (uint16_t)((nl + 3) & ~3u));
	memset(pad, 0, sizeof(pad));
	memcpy(pad, htr, nh);
	scan_tlv(c, &n, 17, pad, (uint16_t)((nh + 3) & ~3u));
	uint32_t vht[4] = { 0, 0, 0, 0 };
	scan_tlv(c, &n, 102, vht, 16);
	sta_wmi(c, n, "peer assoc");
	printf("SWEET WLAN sta: peer assoc aid %u flags %#x caps %#x phy mode %u, %u legacy + %u HT rates, nss %u, rate caps %#x\n",
	    sta.aid, a[5], a[6], a[14], nl, nh, a[12], a[11]);
	if (ht) {
		static const uint8_t smps[4] = { 1, 2, 0, 0 };   /* SM PS static / dynamic / invalid / disabled */
		uint16_t hc = (uint16_t)(sta.ar.ht_cap[0] | (sta.ar.ht_cap[1] << 8));
		sta_peer_param(1, smps[(hc >> 2) & 3], "peer smps");
	}
}

static void
sta_connected(void)
{
	sta.connected = true;
	sta_set_state(ST_CONNECTED);
	printf("SWEET WLAN sta: CONNECTED to %02x:%02x:%02x:%02x:%02x:%02x (aid %u, %s) in %llu ms\n", sta.bssid[0],
	    sta.bssid[1], sta.bssid[2], sta.bssid[3], sta.bssid[4], sta.bssid[5], sta.aid, sta.rsn ? "WPA2-PSK" : "open",
	    ms_now_ms() - sta.join_ms);
	ipc_note(" sta CONNECTED %llu ms;", ms_now_ms() - sta.join_ms);
	sweet80211_link(1, 0, false);           /* link state and events first: wifid reads them once GET 21 says 1 */
	lck_mtx_lock(&sta_lock);
	if (!sta.req_pending) {
		sta.result = SWEET_WLAN_JOIN_OK;
	}
	lck_mtx_unlock(&sta_lock);
}

/* the service thread, every loop */
static void
sta_step(void)
{
	uint64_t now = ms_now_ms(), in = now - sta.t_ms;
	if (sta.leave_pending) {
		lck_mtx_lock(&sta_lock);
		sta.leave_pending = false;
		lck_mtx_unlock(&sta_lock);
		if (sta.state != ST_IDLE && sta.state != ST_DOWN) {
			printf("SWEET WLAN sta: leave requested in %s\n", st_name[sta.state]);
			sta.by_ap = false;
			sta_teardown_start(3);
		}
	}
	/* wall clock: wifid gives a join 8 s (400 GET 21 polls) */
	if (sta.state != ST_IDLE && sta.state != ST_DOWN && sta.state != ST_CONNECTED && now > sta.join_ms + 7500) {
		sta_fail(sta.state == ST_4WAY || sta.state == ST_KEYS ? SWEET_WLAN_JOIN_SUPP_TIMEOUT : SWEET_WLAN_JOIN_TIMEOUT,
		    "join watchdog (7.5 s)");
	}
	if (sta.req_pending && sta.state == ST_IDLE) {
		sta_begin();
	}
	switch (sta.state) {
	case ST_STOPSCAN:
		if (wf.state == WS_SCAN_DONE) {
			sta_vdev_start();
			sta_set_state(ST_START);
		} else if (wf.state == WS_SCANNING && sta.tries == 0) {
			uint8_t c[32];
			uint32_t s[4] = { 0xa001, 0xa000 | ((scan.count - 1) & 0xfff), 0, 0 };   /* req, scan id, STOP_ONE, vdev */
			sta_wmi(c, scan_cmd(c, 0x3002, 78, s, 16), "stop scan");
			sta.tries++;
		} else if (wf.state != WS_SCANNING && wf.state != WS_SCAN_SETUP) {
			sta_fail(SWEET_WLAN_JOIN_FAILED, "WLAN service not idle");
		} else if (in > 3000) {
			sta_fail(SWEET_WLAN_JOIN_TIMEOUT, "the running scan did not stop");
		}
		break;
	case ST_START:
		if (sta.start_resp) {
			if (sta.start_status) {
				sta_fail(SWEET_WLAN_JOIN_FAILED, "VDEV_START refused");
				break;
			}
			uint8_t c[32];
			uint32_t v[2] = { 0, 0 };
			sta_wmi(c, scan_cmd(c, 0x9001, 108, v, 8), "power save off");
			sta_vdev_param(0x03, sta.beacon_int, "beacon interval");
			sta_vdev_param(0x19, sta.mgmt_rate, "management rate");
			uint32_t p[4] = { 0, 0, 0, 0 };
			memcpy(&p[1], sta.bssid, 6);
			sta.peer_mapped = false;
			sta_wmi(c, scan_cmd(c, 0x6001, 97, p, 16), "peer create");
			sta.peer = true;
			sta_set_state(ST_PEER);
		} else if (in > 5000) {
			sta_fail(SWEET_WLAN_JOIN_TIMEOUT, "no VDEV_START_RESP");
		}
		break;
	case ST_PEER:
		if (sta.peer_mapped) {
			sta_set_state(ST_AUTH);
			sta_send_auth();
		} else if (in > 3000) {
			sta_fail(SWEET_WLAN_JOIN_TIMEOUT, "no HTT PEER_MAP");
		}
		break;
	case ST_AUTH:
	case ST_ASSOC:
		if (sta.tries == 0 && !sta.mgmt_busy) {
			sta.state == ST_AUTH ? sta_send_auth() : sta_send_assoc();
		} else if (in > 200 + 100 * (sta.svc_mgmt_wmi ? 0 : 1)) {
			if (sta.tries >= 3) {
				bool acked = sta.mgmt_status == 0;
				sta_fail(sta.state == ST_AUTH ? (acked ? SWEET_WLAN_JOIN_AUTH_NO_RESP : SWEET_WLAN_JOIN_AUTH_NO_ACK) :
				    (acked ? SWEET_WLAN_JOIN_ASSOC_NO_RESP : SWEET_WLAN_JOIN_ASSOC_NO_ACK), "no response from the AP");
			} else {
				sta.mgmt_busy = false;  /* a lost completion must not block the retry */
				sta.state == ST_AUTH ? sta_send_auth() : sta_send_assoc();
			}
		}
		break;
	case ST_UP:
		/* PEER_ASSOC, SMPS, VDEV_UP through (queue empty, credit back): only then data / EAPOL */
		if (sta.wq_n == 0 && wce.wmi_credits) {
			if (sta.rsn) {
				sta_set_state(ST_4WAY);
				if (sta.eapol_hold_len) {
					uint16_t hl = sta.eapol_hold_len;
					sta.eapol_hold_len = 0;
					int e = sweet_wpa_rx(&sta.wpa, sta.eapol_hold, hl);
					printf("SWEET WLAN sta: held EAPOL frame %u bytes -> %d\n", hl, e);
				}
			} else {
				sta_connected();
			}
		} else if (in > 2000) {
			sta_fail(SWEET_WLAN_JOIN_TIMEOUT, "PEER_ASSOC / VDEV_UP not through in 2 s");
		}
		break;
	case ST_4WAY:
		if (in > 6000) {
			sta_fail(sta.wpa.rx ? SWEET_WLAN_JOIN_EAPOL : SWEET_WLAN_JOIN_SUPP_TIMEOUT, "4-way handshake timeout");
		}
		break;
	case ST_KEYS:
		/* message 4 out first (it goes unencrypted either way), then pairwise -> authorize -> group */
		if (sta.keys_step == 0 && (sta.eapol_msdu < 0 || in > 200)) {
			if (sta.key_pending[0]) {
				sta_install_key(true);
				sta.keys_step = 1;
			} else {
				sta_fail(SWEET_WLAN_JOIN_EAPOL, "no pairwise key");
			}
		} else if (sta.keys_step == 1 && sta.sec_ind) {
			sta.ptk_installed = true;
			sta.key_pending[0] = false;
			sta_peer_param(3, 1, "peer authorize");
			if (sta.key_pending[1]) {
				sta_install_key(false);
				sta.keys_step = 2;
			} else {
				sta_connected();
			}
		} else if (sta.keys_step == 2 && sta.sec_ind) {
			sta.key_pending[1] = false;
			sta_connected();
		} else if (in > 3000 + 200) {
			sta_fail(SWEET_WLAN_JOIN_EAPOL, "no HTT SEC_IND for a key");
		}
		break;
	case ST_CONNECTED:
		if (sta.key_pending[1] && sta.keys_step != 3) {
			sta_install_key(false);         /* group rekey */
			sta.keys_step = 3;
		} else if (sta.keys_step == 3 && sta.sec_ind) {
			sta.key_pending[1] = false;
			sta.keys_step = 2;
			printf("SWEET WLAN sta: group key %u installed (rekey %u)\n", sta.gtk_idx, sta.wpa.rekeys);
		}
		break;
	case ST_DOWN: {
		uint8_t c[32];
		uint32_t v[3] = { 0, 0, 0 };
		if (sta.down_step == 0 && sta.tx_inflight && sta.peer && !sta.flushed && in > 800) {
			/* frames still in the firmware: PEER_FLUSH_TIDS (all TIDs), as ath10k does before a peer goes */
			uint32_t fl[4] = { 0, 0, 0, 0xffffffffu };
			memcpy(&fl[1], sta.bssid, 6);
			sta_wmi(c, scan_cmd(c, 0x6003, 99, fl, 16), "peer flush tids");
			sta.flushed = true;
			printf("SWEET WLAN sta: %u frames still in flight at teardown: flushing the peer's TIDs\n", sta.tx_inflight);
		}
		if (sta.down_step == 0 && (!sta.mgmt_busy || in > 300) && ((sta.tx_inflight == 0 && sta.wq_n == 0) ||
		    in > 2000)) {
			/*
			 * the deauthentication out and the TX queues empty (mac80211 flushes them before the driver's
			 * disassoc; boot 52: VDEV_DOWN with frames pending asserted the firmware in _wlan_vdev_down), then
			 * VDEV_DOWN and PEER_DELETE
			 */
			if (sta.tx_inflight) {
				printf("SWEET WLAN sta: %u frames never completed: VDEV_DOWN anyway\n", sta.tx_inflight);
			}
			if (sta.vdev_up) {
				sta_wmi(c, scan_cmd(c, 0x5007, 94, v, 4), "vdev down");
				sta.vdev_up = false;
			}
			sta.had_peer = sta.peer;
			if (sta.peer) {
				memcpy(&v[1], sta.bssid, 6);
				sta.peer_mapped = true;         /* PEER_UNMAP clears it */
				sta_wmi(c, scan_cmd(c, 0x6002, 98, v, 12), "peer delete");
				sta.peer = false;
			}
			sta.down_step = 1;
			sta.t_ms = now;
		} else if (sta.down_step == 1 && ((sta.wq_n == 0 && (!sta.had_peer || !sta.peer_mapped)) || in > 1000)) {
			if (sta.vdev_started) {
				sta.stopped = false;
				v[1] = v[2] = 0;
				sta_wmi(c, scan_cmd(c, 0x5006, 93, v, 4), "vdev stop");
			}
			sta.down_step = 2;
			sta.t_ms = now;
		} else if (sta.down_step == 2 && ((sta.wq_n == 0 && (sta.stopped || !sta.vdev_started)) || in > 2000)) {
			if (sta.vdev_started && !sta.stopped) {
				printf("SWEET WLAN sta: no VDEV_STOPPED in 2 s (%u WMI commands still queued: dropped)\n", sta.wq_n);
			}
			sta.wq_n = 0;
			sta.vdev_started = false;
			sta.peer_mapped = false;
			sta.mgmt_busy = false;
			/* everything sent before the stop is gone with the vdev: every msdu id free again */
			memset(sta.txfree, 1, sizeof(sta.txfree));
			sta.tx_inflight = 0;
			sta.eapol_msdu = -1;
			sta_set_state(ST_IDLE);
			lck_mtx_lock(&sta_lock);
			if (sta.result == SWEET_WLAN_JOIN_RUNNING && !sta.req_pending) {
				sta.result = SWEET_WLAN_JOIN_FAILED;
			}
			lck_mtx_unlock(&sta_lock);
		}
		break;
	}
	default:
		break;
	}
	sta_wmi_pump();
	/* the frames en0 queued */
	while (sta.state == ST_CONNECTED && sta.txq_n) {
		lck_mtx_lock(&sta_lock);
		unsigned k = sta.txq_head;
		uint16_t l = sta.txq_len[k];
		lck_mtx_unlock(&sta_lock);
		if (sta_tx_eth(sta.txq + (size_t)k * STA_TXQ_MAX, l, false) == ENOBUFS && sta.tx_inflight) {
			sta.tx_drop--;
			break;                  /* ring or ids full: retry on the next loop */
		}
		lck_mtx_lock(&sta_lock);
		sta.txq_head = (sta.txq_head + 1) % STA_TXQ;
		sta.txq_n--;
		lck_mtx_unlock(&sta_lock);
	}
	if (sta.state != ST_CONNECTED && sta.txq_n) {
		lck_mtx_lock(&sta_lock);
		sta.tx_drop += sta.txq_n;
		sta.txq_n = 0;
		lck_mtx_unlock(&sta_lock);
	}
	if (sta.state == ST_CONNECTED && now > sta.last_status_ms + 30000) {
		sta.last_status_ms = now;
		printf("SWEET WLAN sta: up %llu s: tx %llu frames %llu bytes (%llu failed, %llu dropped, %u in flight), rx %llu "
		    "frames %llu bytes (%llu dropped, %llu indications), eapol %llu/%llu, rssi %d, rekeys %u, kickouts %u, bmiss %u\n",
		    (now - sta.join_ms) / 1000, sta.tx_frames, sta.tx_bytes, sta.tx_fail, sta.tx_drop, sta.tx_inflight,
		    sta.rx_frames, sta.rx_bytes, sta.rx_drop, sta.rx_ind, sta.rx_eapol, sta.tx_eapol, sta.rssi, sta.wpa.rekeys,
		    sta.kickouts, sta.bmiss);
	}
}

/* ---- events from the firmware ---- */
static void
sta_mgmt_rx(const uint8_t *t, uint32_t len)
{
	const uint8_t *h = NULL, *fr = NULL;
	uint32_t frl = 0;
	if (sta.state == ST_IDLE) {
		return;
	}
	for (uint32_t o = 0; o + 4 <= len;) {
		uint16_t l, tag;
		memcpy(&l, t + o, 2);
		memcpy(&tag, t + o + 2, 2);
		if (o + 4 + l > len) {
			break;
		}
		if (tag == 44 && l >= 40) {
			h = t + o + 4;
		} else if (tag == 17) {
			fr = t + o + 4;
			frl = l;
		}
		o += 4u + l;
	}
	if (!h || !fr) {
		return;
	}
	uint32_t hd[6];
	memcpy(hd, h, 24);
	frl = MIN(frl, hd[4]);
	if (hd[5] & 0x29) {
		return;
	}
	uint16_t st = 0;
	if (sta.state == ST_AUTH && swf_auth_resp(fr, frl, sta.bssid, scan_mac, &st) == 0) {
		printf("SWEET WLAN sta: authentication response status %u\n", st);
		if (st) {
			sta_fail(SWEET_WLAN_JOIN_FAILED, "authentication refused");
		} else {
			sta.mgmt_busy = false;
			sta_set_state(ST_ASSOC);
			sta_send_assoc();
		}
	} else if (sta.state == ST_ASSOC && swf_assoc_resp(fr, frl, sta.bssid, scan_mac, &sta.ar) == 0) {
		printf("SWEET WLAN sta: association response status %u aid %u cap %#x, %u rates, HT %s, WMM %s\n", sta.ar.status,
		    sta.ar.aid, sta.ar.cap, sta.ar.nrates, sta.ar.ht ? "yes" : "no", sta.ar.wmm ? "yes" : "no");
		if (sta.ar.status) {
			sta_fail(SWEET_WLAN_JOIN_FAILED, "association refused");
			return;
		}
		sta.mgmt_busy = false;
		sta.aid = sta.ar.aid;
		sta_vdev_param(0x0d, sta.dtim, "dtim period");
		sta_peer_assoc();
		uint8_t c[32];
		uint32_t u[4] = { 0, sta.aid, 0, 0 };
		memcpy(&u[2], sta.bssid, 6);
		sta_wmi(c, scan_cmd(c, 0x5005, 92, u, 16), "vdev up");
		sta.vdev_up = true;
		if (sta.aid == 0 || sta.aid > 2007) {
			printf("SWEET WLAN sta: the AP gave aid %u (out of 1..2007)\n", sta.aid);
		}
		sta_set_state(ST_UP);
	} else if (swf_kicked(fr, frl, sta.bssid, scan_mac, &st) == 0) {
		sta.deauths++;
		printf("SWEET WLAN sta: %s from the AP, reason %u, in %s\n", fr[0] == SWF_FC_DEAUTH ? "deauthentication" :
		    "disassociation", st, st_name[sta.state]);
		sta.by_ap = true;
		if (sta.state == ST_CONNECTED) {
			sta_teardown_start(st);
		} else if (sta.state != ST_DOWN) {
			sta_fail(sta.state == ST_4WAY ? SWEET_WLAN_JOIN_EAPOL : SWEET_WLAN_JOIN_FAILED, "kicked by the AP");
		}
	}
}

/* WMI events of the station; true = consumed */
static bool
sta_wmi_event(uint32_t ev, const uint8_t *t, uint32_t len)
{
	uint32_t v[5];
	memset(v, 0, sizeof(v));
	if (len >= 4) {
		memcpy(v, t + 4, MIN(len - 4, (uint32_t)sizeof(v)));
	}
	switch (ev) {
	case 0x5001:                            /* VDEV_START_RESP {vdev, req, type, status} */
		sta.start_status = v[3];
		sta.start_resp = true;
		printf("SWEET WLAN sta: VDEV_START_RESP status %u\n", v[3]);
		return true;
	case 0x5002:                            /* VDEV_STOPPED */
		sta.stopped = true;
		return true;
	case 0x5003:                            /* INSTALL_KEY_COMPLETE (ath10k only logs it; SEC_IND is the signal) */
		printf("SWEET WLAN sta: WMI install key complete\n");
		return true;
	case 0x7006: {                          /* MGMT_TX_COMPLETION {desc, status, pdev, ppdu, ack rssi} */
		sta.mgmt_status = (int)v[1];
		sta.mgmt_busy = false;
		printf("SWEET WLAN sta: management TX done: %s (status %u)\n", v[1] ? "NOT acked" : "acked", v[1]);
		return true;
	}
	case 0x7007: {                          /* MGMT_TX_BUNDLE_COMPLETION: TLV {num}, then desc_ids[], status[], ... */
		uint32_t o = 8, nrep = v[0];
		uint16_t l;
		if (o + 4 <= len) {
			memcpy(&l, t + o, 2);           /* skip the desc id array */
			o += 4u + l;
			if (nrep && o + 8 <= len) {
				uint32_t st;
				memcpy(&st, t + o + 4, 4);   /* status[0] */
				sta.mgmt_status = (int)st;
			}
		}
		sta.mgmt_busy = false;
		printf("SWEET WLAN sta: management TX done (bundle of %u): status %d\n", nrep, sta.mgmt_status);
		return true;
	}
	case 0x6001:                            /* PEER_STA_KICKOUT: the firmware lost the AP */
		sta.kickouts++;
		printf("SWEET WLAN sta: firmware kickout of the AP in %s\n", st_name[sta.state]);
		if (sta.state == ST_CONNECTED) {
			sta.by_ap = true;
			sta_teardown_start(4);  /* inactivity */
		}
		return true;
	case 0xb001:                            /* ROAM {vdev, reason, rssi} */
		sta.bmiss++;
		printf("SWEET WLAN sta: roam event reason %u rssi %d\n", v[1], (int)v[2]);
		return true;
	case 0x4005:                            /* TX_PAUSE */
	case 0x6006:                            /* PEER_ASSOC_CONF */
		printf("SWEET WLAN sta: event %#x (%u bytes)\n", ev, len);
		return true;
	default:
		return false;
	}
}

/* RX ring: post the buffer at pa again (ath10k __ath10k_htt_rx_ring_fill_n) */
static void
sta_rx_repost(uint64_t pa)
{
	uint64_t *ring = (uint64_t *)(wce.pool + HTT_RXRING_OFF);
	*(volatile uint32_t *)(wce.pool + (pa - WCE_POOL_PA) + 4) = 0;  /* rx_attention */
	ring[sta.rx_idx] = pa;
	sta.rx_idx = (sta.rx_idx + 1) & (HTT_RX_RING_SIZE - 1);
}

static void
sta_rx_frame(const uint8_t *buf, uint16_t mlen)
{
	uint8_t eth[1600];
	uint32_t att, mpdu0;
	memcpy(&att, buf + 4, 4);
	memcpy(&mpdu0, buf + 16, 4);
	if (!(att & (1u << 31)) || (att & ((1u << 30) | (1u << 29) | (1u << 3) | (1u << 27) | (1u << 17) | (1u << 16))) ||
	    mlen > HTT_RX_BUF_SIZE - STA_RXDESC) {
		sta.rx_drop++;
		return;
	}
	if ((att & 1) && buf[108 + 16]) {       /* first MPDU of the PPDU: rx_ppdu_start.rssi_comb over the noise floor */
		sta.rssi = (int8_t)((int)buf[108 + 16] - 95);
	}
	size_t n = swf_nwifi_to_eth(buf + STA_RXDESC, mlen, eth, sizeof(eth));
	if (n < 14) {
		sta.rx_drop++;
		return;
	}
	if (memcmp(eth + 6, scan_mac, 6) == 0) {
		sta.rx_drop++;                  /* our own broadcast / multicast reflected by the AP */
		return;
	}
	if (eth[12] == 0x88 && eth[13] == 0x8e) {
		sta.rx_eapol++;
		if (sta.state == ST_UP || sta.state == ST_ASSOC) {
			/* message 1 before PEER_ASSOC / VDEV_UP are through: keep it for ST_UP's exit */
			if (n - 14 <= sizeof(sta.eapol_hold)) {
				memcpy(sta.eapol_hold, eth + 14, n - 14);
				sta.eapol_hold_len = (uint16_t)(n - 14);
			}
			return;
		}
		bool enc = (mpdu0 >> 28) != 7;
		int e = sweet_wpa_rx(&sta.wpa, eth + 14, n - 14);
		printf("SWEET WLAN sta: EAPOL frame %zu bytes (%s) -> %d, supplicant %u\n", n - 14, enc ? "encrypted" : "clear",
		    e, sta.wpa.state);
		return;
	}
	if (sta.state != ST_CONNECTED) {
		sta.rx_drop++;
		return;
	}
	sta.rx_frames++;
	sta.rx_bytes += n;
	sweet80211_input(eth, n);
}

/* HTT T2H messages of the station; true = consumed */
static bool
sta_htt(const uint8_t *pl, uint32_t plen)
{
	if (plen < 4) {
		return false;
	}
	if (pl[0] == 0x03 || pl[0] == 0x04 || pl[0] == 0x07 || pl[0] == 0x0b || pl[0] == 0x0e || pl[0] == 0x12) {
		scan_tally(0x10000u | pl[0]);
	}
	switch (pl[0]) {
	case 0x03:                              /* PEER_MAP: vdev, peer id, MAC */
		if (plen >= 10 && memcmp(pl + 4, sta.bssid, 6) == 0) {
			memcpy(&sta.peer_id, pl + 2, 2);
			sta.peer_mapped = true;
			printf("SWEET WLAN sta: peer mapped: id %u vdev %u\n", sta.peer_id, pl[1]);
		}
		return true;
	case 0x04:                              /* PEER_UNMAP: peer id */
		if (sta.state == ST_DOWN && plen >= 4 && (uint16_t)(pl[2] | (pl[3] << 8)) == sta.peer_id) {
			sta.peer_mapped = false;
		}
		return true;
	case 0x0b:                              /* SEC_IND: a key is in */
		sta.sec_ind = true;
		printf("SWEET WLAN sta: SEC_IND type %u %s peer %u\n", pl[1] & 0x7f, (pl[1] & 0x80) ? "unicast" : "group",
		    pl[2] | (pl[3] << 8));
		return true;
	case 0x07: {                            /* TX_COMPL_IND: status, count, flags2, msdu ids */
		unsigned st = pl[1] & 7, num = pl[2];
		if ((!sta.connected || st) && sta.txlog < 64) {
			sta.txlog++;
			printf("SWEET WLAN sta: TX completion: %u msdu(s) status %u (%s), first id %u, %u in flight\n", num, st,
			    st == 0 ? "ok" : st == 1 ? "discard" : st == 2 ? "no ack" : st == 3 ? "postpone" : "?",
			    plen >= 6 ? (unsigned)(pl[4] | (pl[5] << 8)) : 0xffffu, sta.tx_inflight);
		}
		for (unsigned k = 0; k < num && 4 + 2 * k + 2 <= plen; k++) {
			uint16_t id;
			memcpy(&id, pl + 4 + 2 * k, 2);
			if (id == 0xffff) {
				continue;
			}
			if (st != 0) {
				sta.tx_fail++;
			}
			if ((int)id == sta.eapol_msdu) {
				sta.eapol_msdu = -1;
			}
			if (sta.mgmt_busy && !sta.svc_mgmt_wmi) {
				sta.mgmt_busy = false;
				sta.mgmt_status = (int)st;
			}
			sta_txid_free(id);
		}
		return true;
	}
	case 0x0e:                              /* MGMT_TX_COMPL_IND (HTT management path) */
		if (plen >= 12) {
			uint32_t id, st;
			memcpy(&id, pl + 4, 4);
			memcpy(&st, pl + 8, 4);
			sta.mgmt_busy = false;
			sta.mgmt_status = (int)st;
			sta_txid_free(id);
			printf("SWEET WLAN sta: management TX (HTT) done: status %u\n", st);
		}
		return true;
	case 0x12: {                            /* RX_IN_ORD_PADDR_IND: info, peer, vdev, rsvd, count, 12-byte descs */
		uint16_t cnt;
		memcpy(&cnt, pl + 6, 2);
		sta.rx_ind++;
		if (8u + 12u * cnt > plen) {
			printf("SWEET WLAN sta: short in-order indication (%u msdus, %u bytes)\n", cnt, plen);
			return true;
		}
		if (pl[1] & 0x20) {
			printf("SWEET WLAN sta: offloaded in-order indication not handled (%u msdus)\n", cnt);
		}
		for (unsigned k = 0; k < cnt; k++) {
			uint64_t pa;
			uint16_t ml;
			memcpy(&pa, pl + 8 + 12 * k, 8);
			memcpy(&ml, pl + 8 + 12 * k + 8, 2);
			pa &= 0x7ffffffffull;
			if (pa < WCE_POOL_PA + HTT_RXBUF_OFF || pa >= WCE_POOL_PA + WCE_POOL_LEN ||
			    ((pa - WCE_POOL_PA - HTT_RXBUF_OFF) % HTT_RX_BUF_SIZE) != 0) {
				printf("SWEET WLAN sta: in-order indication with an unknown buffer %#llx: RX stops\n", pa);
				return true;
			}
			const uint8_t *buf = (const uint8_t *)(wce.pool + (pa - WCE_POOL_PA));
			if (!(pl[1] & 0x20)) {
				sta_rx_frame(buf, ml);
			}
			sta_rx_repost(pa);
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		*(volatile uint32_t *)(wce.pool + HTT_ALLOC_IDX_OFF) = sta.rx_idx;
		return true;
	}
	default:
		return false;
	}
}

/* ---- the interface sweet_80211.c calls (ioctl and if_output context) ---- */
int
sweet_wlan_join(const struct sweet_wlan_join *j)
{
	if (j->ssid_len == 0 || j->ssid_len > 32 || j->rsn_ie_len > sizeof(j->rsn_ie)) {
		return EINVAL;
	}
	int err = ENXIO;
	lck_mtx_lock(&scan_lock);
	bool up = wl.service && ipc.scan && wce.rings && !mw.fatal && scan.vdev && (wf.state == WS_SCAN_DONE ||
	    wf.state == WS_SCANNING || wf.state == WS_SCAN_SETUP);
	lck_mtx_unlock(&scan_lock);
	uint8_t *q = NULL;
	if (up && !sta.txq) {
		q = kalloc_data(STA_TXQ * STA_TXQ_MAX, Z_WAITOK | Z_ZERO);
	}
	if (up) {
		lck_mtx_lock(&sta_lock);
		if (!sta.txq) {
			sta.txq = q;
			q = NULL;
		}
		sta.pend = *j;
		sta.result = SWEET_WLAN_JOIN_RUNNING;
		if (sta.state != ST_IDLE) {
			sta.leave_pending = true;       /* a join replaces the current association; it starts once idle */
		}
		sta.req_pending = true;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup(&wl.sleep_chan);
		err = 0;
	}
	if (q) {
		kfree_data(q, STA_TXQ * STA_TXQ_MAX);
	}
	return err;
}

int
sweet_wlan_join_result(void)
{
	return sta.result;
}

/* DISASSOCIATE: cancels a join not started yet, tears down the current one */
int
sweet_wlan_leave(void)
{
	lck_mtx_lock(&sta_lock);
	if (sta.req_pending) {
		sta.req_pending = false;
		bzero(sta.pend.pmk, sizeof(sta.pend.pmk));
		if (sta.result == SWEET_WLAN_JOIN_RUNNING) {
			sta.result = SWEET_WLAN_JOIN_FAILED;
		}
	}
	if (sta.state != ST_IDLE) {
		sta.leave_pending = true;
		if (sta.result == SWEET_WLAN_JOIN_RUNNING) {
			sta.result = SWEET_WLAN_JOIN_FAILED;
		}
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup(&wl.sleep_chan);
	return 0;
}

int
sweet_wlan_link_get(struct sweet_wlan_link *out)
{
	if (!sta.connected) {
		return ENXIO;
	}
	memset(out, 0, sizeof(*out));
	memcpy(out->bssid, sta.bssid, 6);
	out->ssid_len = sta.req.ssid_len;
	memcpy(out->ssid, sta.req.ssid, sta.req.ssid_len);
	out->mhz = sta.mhz;
	out->rssi = sta.rssi;
	out->noise = -95;
	out->aid = sta.aid;
	out->ht = sta.ht && sta.ar.ht;
	out->rate = out->ht ? (sta.ar.ht_cap[4] ? 144 : 72) : 54;
	out->rsn = sta.rsn;
	return sta.connected ? 0 : ENXIO;
}

int
sweet_wlan_current_bss(struct sweet_wlan_bss *out)
{
	if (!sta.connected) {
		return ENXIO;
	}
	int err = sweet_wlan_bss_get((unsigned)sta.bss, out);
	if (err == 0 && memcmp(out->bssid, sta.bssid, 6)) {
		err = ENXIO;                    /* the cache was refreshed since the join */
	}
	if (err == 0) {
		out->rssi = sta.rssi;
	}
	return err;
}

int
sweet_wlan_output(const uint8_t *eth, size_t len)
{
	int err = 0;
	if (len < 14 || len > STA_TXQ_MAX) {
		return EINVAL;
	}
	lck_mtx_lock(&sta_lock);
	if (!sta.connected || !sta.txq) {
		err = ENXIO;
	} else if (sta.txq_n >= STA_TXQ) {
		err = ENOBUFS;
		sta.tx_drop++;
	} else {
		unsigned k = (sta.txq_head + sta.txq_n) % STA_TXQ;
		memcpy(sta.txq + (size_t)k * STA_TXQ_MAX, eth, len);
		sta.txq_len[k] = (uint16_t)len;
		sta.txq_n++;
	}
	lck_mtx_unlock(&sta_lock);
	if (err == 0) {
		thread_wakeup(&wl.sleep_chan);
	}
	return err;
}

/* at WMI READY: every msdu id free, the RX ring index where scan_htt_setup left it */
static void
sta_init(void)
{
	memset(sta.txfree, 1, sizeof(sta.txfree));
	sta.tx_inflight = 0;
	sta.rx_idx = HTT_RX_RING_SIZE - 1;
	sta.state = ST_IDLE;
	sta.eapol_msdu = -1;
}

/*
 * ---- WL2: scans on request from sweet_80211 (sweet80211=3) and the BSS cache of the last scan. Only the
 * service thread touches the chip; a request sets a flag the service picks up when the previous scan is done.
 */
int
sweet_wlan_scan_request(void)
{
	int err = ENXIO;
	lck_mtx_lock(&scan_lock);
	/* while a join runs or the station is associated the cached list answers (sweet_80211's 300 ms path) */
	if (wl.service && ipc.scan && wce.rings && !mw.fatal && sta.state == ST_IDLE && !sta.req_pending &&
	    (wf.state == WS_SCAN_DONE || wf.state == WS_SCAN_SETUP || wf.state == WS_SCANNING)) {
		scan_notify = true;
		if (wf.state == WS_SCAN_DONE) {
			scan_req = true;        /* a new scan; a running one just reports when it ends */
		}
		err = 0;
	}
	lck_mtx_unlock(&scan_lock);
	return err;
}

/* a scan that will not complete (failure, modem down): still tell sweet_80211 so wifid does not wait forever */
static void
scan_flush_notify(const char *why)
{
	lck_mtx_lock(&scan_lock);
	bool notify = scan_notify;
	scan_notify = false;
	scan_req = false;
	lck_mtx_unlock(&scan_lock);
	if (notify) {
		printf("SWEET IPC: scan: completing the pending request without a scan (%s)\n", why);
		sweet80211_scan_done();
	}
}

int
sweet_wlan_bss_get(unsigned i, struct sweet_wlan_bss *out)
{
	int err = ENOENT;
	lck_mtx_lock(&scan_lock);
	if (i < scan.nbss && scan_ie) {
		memset(out, 0, sizeof(*out));
		memcpy(out->bssid, scan.bss[i].bssid, 6);
		out->mhz = scan.bss[i].mhz;
		out->rssi = scan.bss[i].rssi;
		out->noise = -95;               /* ATH10K_DEFAULT_NOISE_FLOOR */
		out->beacon_int = scan.bss[i].beacon_int;
		out->cap = scan.bss[i].cap;
		out->ssid_len = scan.bss[i].ssid_len;
		memcpy(out->ssid, scan.bss[i].raw_ssid, scan.bss[i].ssid_len);
		out->ie_len = scan.bss[i].ie_len;
		memcpy(out->ie, scan_ie + i * SWEET_WLAN_IE_MAX, scan.bss[i].ie_len);
		err = 0;
	}
	lck_mtx_unlock(&scan_lock);
	return err;
}

/* service thread: start a requested scan once the previous one is done and the WMI credit is back */
static void
svc_scan(void)
{
	if (!scan_req || wf.state != WS_SCAN_DONE || !wce.wmi_credits || sta.state != ST_IDLE || sta.req_pending) {
		scan_req = scan_req && sta.state == ST_IDLE;
		return;
	}
	lck_mtx_lock(&scan_lock);
	scan_req = false;
	wf.state = WS_SCAN_SETUP;
	lck_mtx_unlock(&scan_lock);
	scan.beacons = 0;
	scan.foreign = 0;
	scan.started = false;
	scan.completed = false;
	scan.step = 8;                          /* START_SCAN only: the setup steps are done */
	wf.sent_ms = ms_now_ms();
}

/*
 * ---- the long-lived service (sweetwlan=5, WL1): no hold time, adaptive polling (1 ms while anything moves,
 * 20 ms when idle), a status line every 60 s with a WMI ECHO round trip (cmd 0x1d001 tag 149 -> event 0x1d001
 * tag 54, ath10k_wmi_tlv_op_gen_echo) to show the firmware still answers.
 */
#define SVC_IDLE_MS             20u
#define SVC_STATUS_MS           60000u
static struct {
	uint64_t loops, busy_loops, last_busy_ms, next_status_ms, echo_sent_ms;
	uint32_t last_msgs, last_rx, last_tx, echo_val, echo_sent, echo_ok, echo_rtt_ms, echo_skipped;
	bool summary_done;
} svc;

static bool
svc_busy(void)
{
	bool moved = wce.msgs != svc.last_msgs || ipc.rx_pkts != svc.last_rx || ipc.tx_pkts != svc.last_tx;
	svc.last_msgs = wce.msgs;
	svc.last_rx = ipc.rx_pkts;
	svc.last_tx = ipc.tx_pkts;
	bool tftp_active = false;
	for (unsigned k = 0; k < TFTP_CLIENTS; k++) {
		tftp_active = tftp_active || tftp_cl[k].used;
	}
	bool settled = wf.state == WS_SCAN_DONE || wf.state == WS_FAILED || wf.state == WS_OFF ||
	    (wf.state == WS_WMI_READY && !ipc.scan) || (wf.state == WS_READY && !ipc.ce);
	bool joining = sta.state != ST_IDLE && sta.state != ST_CONNECTED;
	if (moved || tftp_active || wf.pending || !settled || ipc.txq_n || joining || sta.req_pending || sta.txq_n ||
	    sta.wq_n) {
		svc.last_busy_ms = ms_now_ms();
	}
	return ms_now_ms() < svc.last_busy_ms + 200;
}

static void
svc_echo(void)
{
	uint8_t c[16];
	uint32_t id = 0x1d001, v = ++svc.echo_val;
	uint16_t len = 4, tag = 149;
	memcpy(c, &id, 4);
	memcpy(c + 4, &len, 2);
	memcpy(c + 6, &tag, 2);
	memcpy(c + 8, &v, 4);
	if (wce.rings && wce.wmi_eid && wce_send(1, wce.wmi_eid, c, 12)) {
		svc.echo_sent++;
		svc.echo_sent_ms = ms_now_ms();
	} else {
		svc.echo_skipped++;             /* no WMI credit (or no rings): shown in the status line */
	}
}

/* WMI ECHO event: tag 54 {u32 value} */
static void
svc_echo_event(const uint8_t *t, uint32_t len)
{
	uint16_t tl, tag;
	uint32_t v;
	if (len < 8) {
		return;
	}
	memcpy(&tl, t, 2);
	memcpy(&tag, t + 2, 2);
	memcpy(&v, t + 4, 4);
	if (tag == 54 && tl >= 4 && v == svc.echo_val) {
		svc.echo_ok++;
		svc.echo_rtt_ms = (uint32_t)(ms_now_ms() - svc.echo_sent_ms);
	}
}

static void
svc_tick(uint64_t t0)
{
	uint64_t now = ms_now_ms();
	if (!svc.summary_done && wf.state == WS_SCAN_DONE) {
		svc.summary_done = true;
		scan_summary();                 /* the startup scan's list, once */
	}
	if (now < svc.next_status_ms) {
		return;
	}
	svc.next_status_ms = now + SVC_STATUS_MS;
	if (svc.echo_sent > svc.echo_ok && !wce.wmi_credits) {
		/* a lost reply alone costs nothing; a credit that never came back would block every WMI command */
		printf("SWEET WLAN svc: ECHO %u unanswered and no WMI credit back: WMI commands are blocked\n", svc.echo_val);
	}
	printf("SWEET WLAN svc: up %llu s, state %s, loops %llu (busy %llu), glink %u in / %u out, wmi events %u, "
	    "credit %u, echo %u/%u ok (last %u ms, %u skipped), rmtfs %u reads / %u writes, modem %s\n", (now - t0) / 1000,
	    wf_state_name[wf.state], svc.loops, svc.busy_loops, ipc.rx_pkts, ipc.tx_pkts, wce.wmi_events, wce.wmi_credits,
	    svc.echo_ok, svc.echo_sent, svc.echo_rtt_ms, svc.echo_skipped, ipc.reads, ipc.writes, mw.fatal ? "FATAL" : "up");
	sweet_log_sync();
	if (wf.state == WS_SCAN_DONE || wf.state == WS_WMI_READY) {
		svc_echo();
	}
}

/* the service loop: GLINK every millisecond (20 ms when the service is idle), the modem's SMP2P entry every 100 ms */
static bool
ms_ipc_run(unsigned hold_s)
{
	uint64_t t0 = ms_now_ms(), next = t0, end = hold_s ? t0 + (uint64_t)hold_s * 1000 : UINT64_MAX;
	bool alive = true;
	memset(&svc, 0, sizeof(svc));
	svc.next_status_ms = t0 + SVC_STATUS_MS;
	svc.last_busy_ms = t0;
	if (!hold_s) {
		printf("SWEET WLAN svc: long-lived service: no hold time, status every %u s\n", SVC_STATUS_MS / 1000);
	}
	while (ms_now_ms() < end) {
		ipc_rx_poll();
		ipc_flush();
		tftp_pump();
		wf_poll();
		if (ipc.open_acked && !ipc.announced && ms_now_ms() > ipc.open_ms + 3000) {
			printf("SWEET IPC: qrtr: no hello from the modem 3 s after IPCRTR opened: sending ours\n");
			ipc_qrtr_announce();
		}
		if (ms_now_ms() >= next) {
			next = ms_now_ms() + 100;
			ms_mpss_poll();
			if (mw.fatal) {
				alive = false;
				break;
			}
		}
		svc.loops++;
		if (hold_s) {
			wl_sleep(1);            /* the test stages: unchanged */
			continue;
		}
		svc_tick(t0);
		svc_scan();
		if (wf.state == WS_SCAN_DONE || wf.state == WS_SCANNING || wf.state == WS_SCAN_SETUP) {
			sta_step();
		} else {
			sta_abort(wf_state_name[wf.state]);
		}
		if (svc_busy()) {
			svc.busy_loops++;
			wl_sleep(1);
		} else {
			wl_sleep(sta.state == ST_CONNECTED ? 5 : SVC_IDLE_MS);   /* en0 output wakes the thread at once */
		}
	}
	printf("SWEET IPC: %u s: glink %s, IPCRTR %s, qrtr hello %s; %u packets in, %u out; rmtfs %u reads (%llu bytes), "
	    "%u writes kept in RAM (%llu bytes); pd-mapper %u requests; WLFW %s\n", (unsigned)((ms_now_ms() - t0) / 1000),
	    ipc.version_acked ? "versioned" : "no version-ack", ipc.open_acked ? "open" : "not open",
	    ipc.hello_seen ? "seen" : "not seen", ipc.rx_pkts, ipc.tx_pkts, ipc.reads, ipc.read_bytes, ipc.writes,
	    ipc.write_bytes, ipc.pdm_reqs, ipc.wlfw_seen ? "up" : "not seen");
	if (ipc.ce) {
		printf("SWEET IPC: wce: %u target messages, HTC %s (%u credits of %u bytes, %u endpoints)\n", wce.msgs,
		    wce.credits ? "READY" : "not seen", wce.credits, wce.credit_size, wce.max_ep);
	}
	if (ipc.wmi) {
		printf("SWEET IPC: wmi: endpoints HTT %u WMI %u, %u WMI events, %u memory chunks, MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
		    wce.htt_eid, wce.wmi_eid, wce.wmi_events, wce.nchunks, wce.mac[0], wce.mac[1], wce.mac[2], wce.mac[3],
		    wce.mac[4], wce.mac[5]);
	}
	scan_summary();
	sta_abort(alive ? "service stopping" : "modem down");
	scan_flush_notify(alive ? "service stopping" : "modem down");
	if (alive) {
		wf_shutdown();
	} else {
		wce.rings = false;
	}
	if (ipc.wlfw) {
		printf("SWEET IPC: wlfw client: %s; chip %#x board %#x soc %#x fw %#x, %s %u bytes in %u segments\n",
		    wf_state_name[wf.state], wf.chip_id, wf.board_id, wf.soc_id, wf.fw_version, wf.bdf_name[0] ? wf.bdf_name : "no bdf",
		    wf.bdf_off, wf.bdf_seg);
	}
	/* the events again, in console-sized lines */
	for (uint32_t o = 0, k = 0; o < ipc.notes_len; o += 160, k++) {
		printf("SWEET IPC: events %u:%.*s\n", k, (int)MIN(160u, ipc.notes_len - o), ipc.notes + o);
		sweet_log_sync();
		wl_sleep(50);
	}
	sweet_log_sync();
	return alive;
}

/* teardown part (after the modem is stopped): rmtfs buffer back to HLOS (qcom_rmtfs_mem_remove), RAM freed */
static void
ms_ipc_teardown(void)
{
	tftp_teardown();
	wf_teardown();
	while (ipc.txq_n) {
		ipc.txq_n--;
		kfree_data(ipc.txq[ipc.txq_n].data, ipc.txq[ipc.txq_n].len);
	}
	if (ipc.rmtfs_perm & VMBIT(SCM_VMID_MSS_MSA)) {
		uint32_t src[2] = { SCM_VMID_HLOS, SCM_VMID_MSS_MSA }, dst = SCM_VMID_HLOS, perm = SCM_PERM_RW;
		if (ms_assign_list("rmtfs back", RMTFS_MEM_PA, RMTFS_MEM_SIZE, src, 2, &dst, &perm, 1)) {
			ipc.rmtfs_perm = VMBIT(SCM_VMID_HLOS);
		}
	}
	if (ipc.win) {
		ml_io_unmap(ipc.win, ipc.win_len);
		ipc.win = 0;
	}
	for (unsigned k = 0; k < 4; k++) {
		if (ipc.shadow[k]) {
			kfree_data(ipc.shadow[k], ipc.part_bytes[k]);
			ipc.shadow[k] = NULL;
		}
	}
	for (unsigned k = 0; k < IPC_MAX_INTENTS; k++) {
		if (ipc.li[k].buf) {
			kfree_data(ipc.li[k].buf, ipc.li[k].size);
			ipc.li[k].buf = NULL;
		}
	}
}

/* steps 9-15 */
static bool
ms_mpss(unsigned hold_s, bool rmtfs)
{
	bool ready = false;
	if (!wl.smem) {
		wl.smem = ml_io_map(WL_SMEM_PA, WL_SMEM_SIZE);
	}
	if (!ms_step(9, "SMP2P outbound item 428 + modem doorbell (first SMEM write)") || !ms_smp2p_out_setup()) {
		goto done;
	}
	if (!ms_step(10, "read modem.mdt, build the metadata") || !ms_mdt_prepare()) {
		goto done;
	}
	if (!ms_step(11, "metadata authentication (RMB META_DATA_READY)")) {
		goto done;
	}
	wl_wr(ms.rmb, RMB_PMI_CODE_LENGTH, 0);  /* "Initialize the RMB validator" */
	if (!ms_mdata_auth()) {
		goto done;
	}
	if (!ms_step(12, "load the MPSS segments (RMB LOAD_READY, code length)") || !ms_mpss_segments()) {
		goto done;
	}
	if (!ms_step(13, "MPSS to the modem, wait for AUTH_COMPLETE")) {
		goto done;
	}
	if (!ms_xfer("mpss to modem", MSS_MPSS_PA, MSS_MPSS_SIZE, &ms.mpss_perm, false, true)) {
		printf("SWEET MSS: assigning Q6 access to mpss memory failed\n");
		goto done;
	}
	unsigned t;
	int32_t st = ms_rmb_wait(RMB_MBA_AUTH_COMPLETE, 10000, &t);
	printf("SWEET MSS: MPSS MBA status %d after %u ms (4 = authenticated, running)\n", st, t);
	if (st != RMB_MBA_AUTH_COMPLETE) {
		goto done;
	}
	printf("SWEET MSS: MPSS AUTHENTICATED\n");
	if (!ms_step(14, "watch the modem's SMP2P entry for ready")) {
		goto done;
	}
	ready = ms_mpss_watch(rmtfs ? 5 : hold_s, rmtfs);
	ms.mpss_running = ready;
	if (ready && ms.mba_assigned &&
	    ms_assign("mba back", MSS_MBA_PA, MSS_MBA_SIZE, SCM_VMID_MSS_MSA, SCM_VMID_HLOS, SCM_PERM_RWX)) {
		ms.mba_assigned = false;        /* q6v5_start() reclaims the MBA region once the modem is up */
	}
	if (ready && rmtfs) {
		/* rproc start_subdevices: the GLINK edge comes up after the modem started */
		if (!ms_step(15, "rmtfs buffer, GLINK SMEM transport, QRTR + rmtfs service") || !ms_ipc_setup()) {
			goto done;
		}
		ready = ms_ipc_run(hold_s);
		ms.mpss_running = ready;
	}
done:
	sweet_log_sync();
	return ready;
}

/*
 * A Wi-Fi gate: off by default, on by default with sweetwlan=5 (the long-lived service, docs/WIFI_IOS26_PHASE2.md
 * WL1); the boot-arg itself overrides either way (e.g. sweetscan=0 under sweetwlan=5).
 */
static int
wl_gate(const char *name)
{
	int v = wl.service ? 1 : 0;
	(void)PE_parse_boot_argn(name, &v, sizeof(v));
	return v;
}

static void
wl_mss(void)
{
	int gate = 0, keep = 0, mpss = 0;
	uint32_t mba_len = 0;
	void *mba = NULL;
	bool alive = false, running = false;

	gate = wl_gate("sweetmss");
	keep = wl_gate("sweetmsskeep");
	(void)PE_parse_boot_argn("sweetmssstep", &ms_step_max, sizeof(ms_step_max));
	mpss = wl_gate("sweetmpss");
	ms.mpss_perm = VMBIT(SCM_VMID_HLOS);
	if (gate != 1) {
		printf("SWEET MSS: stage 4 needs sweetmss=1 as well (first TrustZone/hypervisor step): not run\n");
		return;
	}
	printf("SWEET MSS: stage 4: power the modem DSP and boot its MBA, stop at \"MBA alive\"%s\n",
	    keep ? " (sweetmsskeep=1: leave it running)" : ", then tear down");
	sweet_log_sync();
	if (!ms_step(1, "map MMIO (no access)")) {
		return;
	}
	ms.q6 = ml_io_map(MSS_QDSP6_PA, 0x1000);
	ms.rmb = ml_io_map(MSS_RMB_PA, 0x1000);
	ms.aoss = ml_io_map(MSS_AOSS_RESTART_PA, 0x1000);
	ms.pdc = ml_io_map(MSS_PDC_RESET_PA, 0x1000);
	ms.qmp = ml_io_map(MSS_QMP_PA, 0x1000);
	ms.ipc = ml_io_map(MSS_APSS_SHARED_PA, 0x1000);
	ms.halt = ml_io_map(MSS_HALT_PA, 0x3000);
	if (!ms.q6 || !ms.rmb || !ms.aoss || !ms.pdc || !ms.qmp || !ms.ipc || !ms.halt) {
		printf("SWEET MSS: MMIO mapping failed\n");
		return;
	}
	if (!ms_step(2, "read mba.mbn from the modem partition")) {
		return;
	}
	mba = ms_read_mba(&mba_len);
	if (mba == NULL) {
		return;
	}
	printf("SWEET MSS: mba.mbn %u bytes read from the modem partition\n", mba_len);

	/*
	 * Boot 34 froze in this copy when it ran after the MSS clocks and the alt reset deassert. Linux
	 * copies the MBA in q6v5_load(), i.e. before q6v5_start() powers anything; do the same.
	 */
	if (!ms_step(3, "copy MBA into its carve-out (before any MSS power: Linux q6v5_load order)")) {
		goto out;
	}
	/*
	 * Boot 35 froze in this copy too, with the modem untouched (sweetmssstep=3). Probe the carve-out one
	 * access at a time, each logged and flushed first, so the last line tells whether it cannot be
	 * read, cannot be written, or only part of it is protected.
	 * Boot 36 (on-screen panic): the copy was fine; ml_io_unmap() panicked "Attempting to remove permanent
	 * VM map entry", because ml_io_map_wcomb() maps with KMA_PERMANENT. The window must come from
	 * ml_io_map_unmappable() to be unmapped (boots 34/35 were the same panic, hidden by sweetfb_noconsole).
	 */
	vm_offset_t mba_va = ml_io_map_unmappable(MSS_MBA_PA, MSS_MBA_SIZE, VM_WIMG_WCOMB);
	if (!mba_va) {
		printf("SWEET MSS: MBA carve-out mapping failed\n");
		goto out;
	}
	printf("SWEET MSS: 3a: MBA carve-out %#llx+%#x mapped write-combined at %#lx; next: read word 0\n",
	    MSS_MBA_PA, MSS_MBA_SIZE, (unsigned long)mba_va);
	sweet_log_sync();
	wl_sleep(1500);
	uint32_t w0 = *(volatile uint32_t *)mba_va;
	printf("SWEET MSS: 3b: word 0 reads %#x; next: write word 0\n", w0);
	sweet_log_sync();
	wl_sleep(1500);
	*(volatile uint32_t *)mba_va = *(const uint32_t *)mba;
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("SWEET MSS: 3c: word 0 written, reads back %#x (want %#x); next: copy in 64 KiB pieces\n",
	    *(volatile uint32_t *)mba_va, *(const uint32_t *)mba);
	sweet_log_sync();
	wl_sleep(1500);
	for (uint32_t off = 0; off < mba_len; off += 0x10000u) {
		uint32_t n = mba_len - off < 0x10000u ? mba_len - off : 0x10000u;
		printf("SWEET MSS: 3d: copy %#x+%#x\n", off, n);
		sweet_log_sync();
		wl_sleep(300);
		memcpy((void *)(mba_va + off), (const uint8_t *)mba + off, n);
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	ml_io_unmap(mba_va, MSS_MBA_SIZE);      /* no kernel mapping may exist once the Q6 owns it */
	mba_va = 0;
	printf("SWEET MSS: MBA copied to %#llx (%u bytes)\n", MSS_MBA_PA, mba_len);
	sweet_log_sync();

	/* qcom_q6v5_prepare(): AOSS load_state, then the proxy power domains */
	if (!ms_step(4, "AOSS QMP open + load_state on")) {
		goto out;
	}
	if (!ms_qmp_open() || !ms_qmp_send("{class: image, res: load_state, name: modem, val: on}")) {
		goto out;
	}
	if (!ms_step(5, "RPMh ARC votes cx/mx/mss")) {
		goto out;
	}
	for (int i = 0; i < 3; i++) {
		if (sweet_rpmh_arc_vote(ms_arc_res[i], true) != 0) {
			goto out;
		}
		ms.arc[i] = true;
	}
	/* proxy clocks xo/prng and the iface clock are on already (boot 30 probe); reset clock snoc_axi */
	if (!cbcr_on(0x8a000) || !cbcr_on(0x34004) || !cbcr_on(0x38004) || !cbcr_on(0x8a004)) {
		printf("SWEET MSS: an expected-on MSS clock is off: cfg_ahb %#x prng %#x boot_rom %#x mfab %#x\n",
		    wl_rd(wl.gcc, 0x8a000), wl_rd(wl.gcc, 0x34004), wl_rd(wl.gcc, 0x38004), wl_rd(wl.gcc, 0x8a004));
		goto out;
	}
	if (!ms_step(6, "snoc_axi clock, alt reset deassert, active clocks")) {
		goto out;
	}
	ms.snoc = true;                         /* set even if it fails: teardown clears the enable */
	if (!ms_branch(0x8a150, true, false)) {
		goto out;
	}
	ms_reset_deassert();
	ms.reset_out = true;
	ms_branch(0x8a154, true, true);         /* active clock "bus" (q6_memnoc_axi) */
	ms.memnoc = true;
	/* active clocks "gpll0_mss" (vote bit 17) and "mnoc_axi" (mfab CBCR enable), proxy "prng" (vote
	 * bit 13): boot 30 read 0x52004 = 0x1619d7b, bits 17 and 13 clear (other masters keep prng on) */
	uint32_t vote = wl_rd(wl.gcc, 0x52004);
	ms.vote_set = ~vote & ((1u << 17) | (1u << 13));
	if (ms.vote_set) {
		wl_wr(wl.gcc, 0x52004, vote | ms.vote_set);
	}
	if (!(wl_rd(wl.gcc, 0x8a004) & 1u)) {
		ms_branch(0x8a004, true, true);
		ms.mnoc_set = true;
	}
	printf("SWEET MSS: GCC vote %#x -> %#x, mfab_axis CBCR %#x\n", vote, wl_rd(wl.gcc, 0x52004),
	    wl_rd(wl.gcc, 0x8a004));

	/* the MBA image goes in while the kernel still owns the carve-out, then both regions go to the Q6 */
	if (!ms_step(7, "hyp-assign MPSS and MBA to the modem (SCM)")) {
		goto out;
	}
	/* "Some versions of the MBA firmware will upon boot wipe the MPSS region as well" (q6v5_mba_load) */
	if (!ms_xfer("mpss", MSS_MPSS_PA, MSS_MPSS_SIZE, &ms.mpss_perm, false, true)) {
		goto out;
	}
	if (!ms_assign("mba", MSS_MBA_PA, MSS_MBA_SIZE, SCM_VMID_HLOS, SCM_VMID_MSS_MSA, SCM_PERM_RW)) {
		goto out;
	}
	ms.mba_assigned = true;
	wl_wr(ms.rmb, RMB_MBA_IMAGE, (uint32_t)MSS_MBA_PA);

	if (!ms_step(8, "QDSP6 boot FSM, PBL and MBA status")) {
		goto out;
	}
	/* q6v5proc_reset(), MSS_SDM845 */
	wl_wr(ms.q6, QDSP6SS_SLEEP, wl_rd(ms.q6, QDSP6SS_SLEEP) | 1u);
	unsigned i;
	for (i = 0; i < 200 && (wl_rd(ms.q6, QDSP6SS_SLEEP) & (1u << 31)); i++) {
		delay(1);
	}
	if (i == 200) {
		printf("SWEET MSS: QDSP6SS sleep clock timed out (%#x)\n", wl_rd(ms.q6, QDSP6SS_SLEEP));
		goto out;
	}
	wl_wr(ms.q6, QDSP6SS_BOOT_CORE_START, 1);
	wl_wr(ms.q6, QDSP6SS_BOOT_CMD, 1);
	if (!ms_poll(ms.rmb, RMB_MBA_MSS_STATUS, 1u, 10000)) {
		printf("SWEET MSS: boot FSM did not complete (MSS_STATUS %#x)\n", wl_rd(ms.rmb, RMB_MBA_MSS_STATUS));
		ms_reset_deassert();
		goto out;
	}
	uint32_t pbl = 0;
	for (i = 0; i < 1000 && (pbl = wl_rd(ms.rmb, RMB_PBL_STATUS)) == 0; i++) {
		wl_sleep(1);
	}
	printf("SWEET MSS: PBL status %#x after %u ms (1 = success)\n", pbl, i);
	if (pbl != 1) {
		goto out;
	}
	uint32_t st = 0;
	for (i = 0; i < 5000; i++) {
		st = wl_rd(ms.rmb, RMB_MBA_STATUS);
		if ((int32_t)st < 0 || st != 0) {
			break;
		}
		wl_sleep(1);
	}
	printf("SWEET MSS: MBA status %#x after %u ms (1 = XPU unlocked, 2 = unlocked + scribbled)\n", st, i);
	alive = st == 1 || st == 2;
	if (alive) {
		printf("SWEET MSS: MBA ALIVE\n");
	}
	if (alive && mpss == 1) {
		unsigned hold = 15;
		(void)PE_parse_boot_argn("sweetmpsshold", &hold, sizeof(hold));
		int rmtfs = wl_gate("sweetrmtfs");
		/* the service has no hold time (0 = run until the modem dies) */
		running = ms_mpss(wl.service ? 0 : MIN(MAX(hold, 1u), 600u), rmtfs == 1);
	} else if (alive) {
		printf("SWEET MSS: MPSS not loaded (sweetmpss=1 loads and starts it)\n");
	}
out:
	sweet_log_sync();
	if (!(keep && (mpss == 1 ? running : alive))) {
		ms_teardown();
	}
	kfree_data(mba, mba_len);
	if (ms_mdt) {
		kfree_data(ms_mdt, ms_mdt_len);
		ms_mdt = NULL;
	}
	if (ms_meta) {
		kfree_data(ms_meta, ms_meta_len);
		ms_meta = NULL;
	}
}

/* ---------------------------------------------------------------- stage 2: Bluetooth */

static void wl_rx_stop(void);

/* write, read back, log; true when (readback & mask) == (val & mask) */
static bool
wl_wrv(vm_offset_t base, const char *name, uint32_t off, uint32_t val, uint32_t mask)
{
	wl_wr(base, off, val);
	uint32_t rb = wl_rd(base, off);
	bool ok = ((rb ^ val) & mask) == 0;
	printf("SWEET WLAN: write %s+%#x <- %#010x, read back %#010x (mask %#x) %s\n", name, off, val,
	    rb, mask, ok ? "ok" : "MISMATCH");
	return ok;
}

static bool
wl_clocks_on(void)
{
	wl.vote_before = wl_rd(wl.gcc, GCC_VOTE_WRAP0);
	wl_wr(wl.gcc, GCC_VOTE_WRAP0, wl.vote_before | VOTE_M_AHB | VOTE_S_AHB | VOTE_S6);
	for (unsigned i = 0; i < 2000 && !wl_se_clocks_ok(); i++) {
		delay(10);
	}
	if (!wl_se_clocks_ok()) {
		printf("SWEET WLAN: SE6 clock branches did not come on: m_ahb %#x s_ahb %#x s6 %#x\n",
		    wl_rd(wl.gcc, CBCR_M_AHB), wl_rd(wl.gcc, CBCR_S_AHB), wl_rd(wl.gcc, CBCR_S6));
		return false;
	}
	return true;
}

static void
wl_clocks_off(void)
{
	/* put back only the bits we added */
	uint32_t now = wl_rd(wl.gcc, GCC_VOTE_WRAP0);
	uint32_t add = (VOTE_M_AHB | VOTE_S_AHB | VOTE_S6) & ~wl.vote_before;
	wl_wr(wl.gcc, GCC_VOTE_WRAP0, now & ~add);
}

/* ------------------------------------------------ TLMM: qup6 UART pins */

/* mainline sdm845.dtsi qup_uart6_4pin (what beryllium.dtsi uses); function qup6 = mux 1 */
static const struct { unsigned pin, pull, drive; const char *role; } wl_uart_pins[] = {
	{ 45, 1 /* pull-down */, 0 /* 2 mA */, "CTS" },
	{ 46, 0 /* bias-disable */, 0, "RFR" },
	{ 47, 0, 0, "TX" },
	{ 48, 3 /* pull-up */, 0, "RX" },
};
#define WL_QUP6_FUNC    1u
#define TLMM_FUNC_PULL_DRV_MASK 0x1ffu      /* pull [1:0], func [5:2], drive [8:6]; bit 9 (OE) kept */

static bool
wl_pins_uart(void)
{
	bool ok = true;
	for (unsigned i = 0; i < 4; i++) {
		uint32_t off = wl_uart_pins[i].pin * 0x1000u;
		uint32_t cfg = wl_rd(wl.tlmm, off);
		if (cfg == 0xffffffffu) {
			printf("SWEET WLAN: TLMM gpio%u reads all ones: stop\n", wl_uart_pins[i].pin);
			return false;
		}
		wl.pin_orig[i] = cfg;
	}
	wl.pins_saved = true;
	for (unsigned i = 0; i < 4; i++) {
		uint32_t off = wl_uart_pins[i].pin * 0x1000u;
		uint32_t cfg = (wl.pin_orig[i] & ~TLMM_FUNC_PULL_DRV_MASK) | (WL_QUP6_FUNC << 2) |
		    wl_uart_pins[i].pull | (wl_uart_pins[i].drive << 6);
		printf("SWEET WLAN: TLMM gpio%u (%s): was %#x -> func %u pull %u drive %u mA\n",
		    wl_uart_pins[i].pin, wl_uart_pins[i].role, wl.pin_orig[i], WL_QUP6_FUNC,
		    wl_uart_pins[i].pull, 2 * (wl_uart_pins[i].drive + 1));
		ok &= wl_wrv(wl.tlmm, "TLMM", off, cfg, TLMM_FUNC_PULL_DRV_MASK);
	}
	return ok;
}

static void
wl_pins_restore(void)
{
	if (!wl.pins_saved) {
		return;
	}
	for (unsigned i = 0; i < 4; i++) {
		(void)wl_wrv(wl.tlmm, "TLMM(restore)", wl_uart_pins[i].pin * 0x1000u, wl.pin_orig[i],
		    TLMM_FUNC_PULL_DRV_MASK);
	}
	wl.pins_saved = false;
}

/* ------------------------------------------------ GCC: S6 RCG (non-DFS) */

/* gcc-sdm845.c ftbl_gcc_qupv3_wrap0_s0_clk_src; hid = 2 * div - 1 as the F() macro stores it */
static const struct wl_rcg_row {
	uint32_t hz;
	uint8_t src, hid;
	uint16_t m, n;
} wl_ftbl[] = {
	{ 7372800, P_GPLL0_OUT_EVEN, 1, 384, 15625 },
	{ 14745600, P_GPLL0_OUT_EVEN, 1, 768, 15625 },
	{ 19200000, P_BI_TCXO, 1, 0, 0 },
	{ 29491200, P_GPLL0_OUT_EVEN, 1, 1536, 15625 },
	{ 32000000, P_GPLL0_OUT_EVEN, 1, 8, 75 },
	{ 48000000, P_GPLL0_OUT_EVEN, 1, 4, 25 },
	{ 64000000, P_GPLL0_OUT_EVEN, 1, 16, 75 },
	{ 80000000, P_GPLL0_OUT_EVEN, 1, 4, 15 },
	{ 96000000, P_GPLL0_OUT_EVEN, 1, 8, 25 },
	{ 100000000, P_GPLL0_OUT_EVEN, 5, 0, 0 },
	{ 102400000, P_GPLL0_OUT_EVEN, 1, 128, 375 },
	{ 112000000, P_GPLL0_OUT_EVEN, 1, 28, 75 },
	{ 117964800, P_GPLL0_OUT_EVEN, 1, 6144, 15625 },
	{ 120000000, P_GPLL0_OUT_EVEN, 4, 0, 0 },
	{ 128000000, P_GPLL0_OUT_MAIN, 1, 16, 75 },
};
#define WL_NFTBL        (sizeof(wl_ftbl) / sizeof(wl_ftbl[0]))

static uint64_t wl_gpll0_main_hz = GPLL0_HZ, wl_gpll0_even_hz = GPLL0_HZ / 2;

/* Hz a row really produces from the measured GPLL0 */
static uint64_t
wl_row_hz(const struct wl_rcg_row *r)
{
	uint64_t parent = r->src == P_BI_TCXO ? XO_HZ :
	    r->src == P_GPLL0_OUT_MAIN ? wl_gpll0_main_hz : wl_gpll0_even_hz;
	uint64_t hz = parent * 2 / (r->hid + 1);
	if (r->n) {
		hz = hz * r->m / r->n;
	}
	return hz;
}

/* Read GPLL0 and the even post-divider; the ftbl rates assume 600 / 300 MHz. */
static bool
wl_gpll0_check(void)
{
	uint32_t mode = wl_rd(wl.gcc, PLL_MODE), l = wl_rd(wl.gcc, PLL_L_VAL);
	uint32_t user = wl_rd(wl.gcc, PLL_USER_CTL), frac = wl_rd(wl.gcc, PLL_FRAC) & 0xffffu;
	unsigned pd = (user >> 8) & 0xf;
	unsigned div = pd == 0 ? 1 : pd == 1 ? 2 : pd == 3 ? 4 : pd == 7 ? 8 : 0;
	uint64_t main_hz = XO_HZ * (l & 0xffffu) + ((XO_HZ * frac) >> 16);
	uint64_t even_hz = div ? main_hz / div : 0;
	unsigned skip = 0;

	printf("SWEET WLAN: GPLL0 mode %#x (lock %u) L %u frac %#x user-ctl %#x vote 0x52000=%#x -> main %llu Hz, "
	    "even (post-div %u) %llu Hz\n", mode, mode >> 31, l, frac, user, wl_rd(wl.gcc, 0x52000), main_hz,
	    div, even_hz);
	(void)PE_parse_boot_argn("sweetwlanskippll", &skip, sizeof(skip));
	if (!(mode & PLL_LOCK_DET)) {
		printf("SWEET WLAN: GPLL0 is not locked: the S6 RCG source is dead, stop\n");
		return false;
	}
	bool main_ok = main_hz > GPLL0_HZ - GPLL0_HZ / 1000 && main_hz < GPLL0_HZ + GPLL0_HZ / 1000;
	bool even_ok = even_hz > GPLL0_HZ / 2 - GPLL0_HZ / 2000 && even_hz < GPLL0_HZ / 2 + GPLL0_HZ / 2000;
	if (!main_ok || !even_ok) {
		if (skip) {
			printf("SWEET WLAN: GPLL0 rates off the expected 600/300 MHz but sweetwlanskippll=1: using the "
			    "nominal ftbl anyway (baud will be off)\n");
			return true;
		}
		printf("SWEET WLAN: GPLL0 is not 600 MHz / even 300 MHz (decode of PLL regs may be wrong; "
		    "sweetwlanskippll=1 overrides): stop\n");
		return false;
	}
	wl_gpll0_main_hz = main_hz;
	wl_gpll0_even_hz = even_hz;
	printf("SWEET WLAN: GPLL0 600 MHz / GPLL0_OUT_EVEN 300 MHz confirmed\n");
	return true;
}

/* clk-rcg2.c update_config(): set CMD_UPDATE, wait for the hardware to clear it */
static bool
wl_rcg_update(void)
{
	uint32_t cmd = wl_rd(wl.gcc, RCG_S6 + RCG_CMD);
	wl_wr(wl.gcc, RCG_S6 + RCG_CMD, cmd | CMD_UPDATE);
	for (unsigned i = 0; i < 2000; i++) {
		if (!(wl_rd(wl.gcc, RCG_S6 + RCG_CMD) & CMD_UPDATE)) {
			printf("SWEET WLAN: RCG CMD %#x -> UPDATE set (wrote %#x), cleared after %u polls, cmd now %#x\n",
			    cmd, cmd | CMD_UPDATE, i, wl_rd(wl.gcc, RCG_S6 + RCG_CMD));
			return true;
		}
		delay(10);
	}
	printf("SWEET WLAN: RCG UPDATE did not clear: cmd %#x\n", wl_rd(wl.gcc, RCG_S6 + RCG_CMD));
	return false;
}

/* clk-rcg2.c __clk_rcg2_configure(): M, N, D, then CFG, then UPDATE */
static bool
wl_rcg_write(uint32_t m, uint32_t n, uint32_t d, uint32_t cfg_bits, bool with_mnd)
{
	uint32_t cfg;
	bool ok = true;
	if (with_mnd) {
		ok &= wl_wrv(wl.gcc, "GCC", RCG_S6 + RCG_M, m & RCG_MND_MASK, RCG_MND_MASK);
		ok &= wl_wrv(wl.gcc, "GCC", RCG_S6 + RCG_N, n & RCG_MND_MASK, RCG_MND_MASK);
		ok &= wl_wrv(wl.gcc, "GCC", RCG_S6 + RCG_D, d & RCG_MND_MASK, RCG_MND_MASK);
	}
	cfg = (wl_rd(wl.gcc, RCG_S6 + RCG_CFG) & ~RCG_CFG_MASK) | (cfg_bits & RCG_CFG_MASK);
	ok &= wl_wrv(wl.gcc, "GCC", RCG_S6 + RCG_CFG, cfg, RCG_CFG_MASK);
	if (!ok) {
		return false;
	}
	return wl_rcg_update();
}

static bool
wl_rcg_save(void)
{
	if (wl.rcg_saved) {
		return true;
	}
	if (wl_rd(wl.gcc, RCG_S6 + RCG_DFS_ENABLE) & 1) {
		printf("SWEET WLAN: S6 RCG is in DFS mode (dfs-cmd %#x): the non-DFS path does not apply, stop\n",
		    wl_rd(wl.gcc, RCG_S6 + RCG_DFS_ENABLE));
		return false;
	}
	wl.rcg_orig[0] = wl_rd(wl.gcc, RCG_S6 + RCG_CFG);
	wl.rcg_orig[1] = wl_rd(wl.gcc, RCG_S6 + RCG_M);
	wl.rcg_orig[2] = wl_rd(wl.gcc, RCG_S6 + RCG_N);
	wl.rcg_orig[3] = wl_rd(wl.gcc, RCG_S6 + RCG_D);
	wl.rcg_saved = true;
	printf("SWEET WLAN: S6 RCG saved: cmd %#x cfg %#x m %#x n %#x d %#x\n", wl_rd(wl.gcc, RCG_S6),
	    wl.rcg_orig[0], wl.rcg_orig[1], wl.rcg_orig[2], wl.rcg_orig[3]);
	return true;
}

static void
wl_rcg_restore(void)
{
	if (!wl.rcg_saved) {
		return;
	}
	printf("SWEET WLAN: restoring the original S6 RCG config\n");
	/* the saved CFG is written verbatim (HW_CLK_CTRL included): mask = all bits */
	bool ok = wl_wrv(wl.gcc, "GCC(restore)", RCG_S6 + RCG_M, wl.rcg_orig[1], RCG_MND_MASK);
	ok &= wl_wrv(wl.gcc, "GCC(restore)", RCG_S6 + RCG_N, wl.rcg_orig[2], RCG_MND_MASK);
	ok &= wl_wrv(wl.gcc, "GCC(restore)", RCG_S6 + RCG_D, wl.rcg_orig[3], RCG_MND_MASK);
	ok &= wl_wrv(wl.gcc, "GCC(restore)", RCG_S6 + RCG_CFG, wl.rcg_orig[0], RCG_CFG_MASK);
	ok &= wl_rcg_update();
	printf("SWEET WLAN: S6 RCG restore %s (cbcr s6 %#x)\n", ok ? "ok" : "FAILED", wl_rd(wl.gcc, CBCR_S6));
	wl.rcg_saved = false;
	wl.rcg_row = -1;
}

/* qcom_geni_serial.c get_clk_cfg(): first ftbl row that divides baud * oversampling exactly */
static int
wl_pick_row(unsigned baud, unsigned *div)
{
	uint64_t unit = (uint64_t)baud * wl.os;
	for (unsigned i = 0; i < WL_NFTBL; i++) {
		uint64_t hz = wl_ftbl[i].hz;
		if (hz >= unit && hz % unit == 0 && hz / unit <= 4095) {
			*div = (unsigned)(hz / unit);
			return (int)i;
		}
	}
	return -1;
}

/* log what each baud of interest needs; no register is touched */
static void
wl_baud_plan(void)
{
	static const unsigned bauds[] = { 2400, 115200, 3000000, WL_BT_OPER_BAUD };
	for (unsigned i = 0; i < sizeof(bauds) / sizeof(bauds[0]); i++) {
		unsigned div = 0;
		int r = wl_pick_row(bauds[i], &div);
		if (r < 0) {
			printf("SWEET WLAN: baud plan %u: NO exact ftbl row (oversampling %u)\n", bauds[i], wl.os);
			continue;
		}
		uint64_t hz = wl_row_hz(&wl_ftbl[r]);
		printf("SWEET WLAN: baud plan %u: ftbl row %d %u Hz (src %u hid %u m %u n %u, measured %llu Hz) / "
		    "(div %u * os %u) = %llu baud%s\n", bauds[i], r, wl_ftbl[r].hz, wl_ftbl[r].src,
		    wl_ftbl[r].hid, wl_ftbl[r].m, wl_ftbl[r].n, hz, div, wl.os, hz / ((uint64_t)div * wl.os),
		    hz == wl_ftbl[r].hz ? " exact" : " (GPLL0 off nominal)");
	}
}

static bool
wl_rcg_set_row(int r)
{
	const struct wl_rcg_row *f = &wl_ftbl[r];
	uint32_t cfg = ((uint32_t)f->hid & CFG_SRC_DIV_MASK) | ((uint32_t)f->src << CFG_SRC_SEL_SHIFT);
	if (f->n && f->m != f->n) {
		cfg |= CFG_MODE_DUAL_EDGE;
	}
	/* M = m, N = ~(n - m), D = ~n (16 bit); HW_CLK_CTRL is cleared like Linux does */
	printf("SWEET WLAN: S6 RCG -> %u Hz: src %u hid %u m %u n %u cfg %#x\n", f->hz, f->src, f->hid, f->m,
	    f->n, cfg);
	if (!wl_rcg_write(f->m, f->n ? ~(uint32_t)(f->n - f->m) : 0, f->n ? ~(uint32_t)f->n : 0, cfg, f->n != 0)) {
		return false;
	}
	if (!cbcr_on(CBCR_S6)) {
		printf("SWEET WLAN: S6 branch went off after the RCG update (cbcr %#x)\n", wl_rd(wl.gcc, CBCR_S6));
		return false;
	}
	printf("SWEET WLAN: S6 RCG now cmd %#x cfg %#x m %#x n %#x d %#x, cbcr s6 %#x\n", wl_rd(wl.gcc, RCG_S6),
	    wl_rd(wl.gcc, RCG_S6 + RCG_CFG), wl_rd(wl.gcc, RCG_S6 + RCG_M), wl_rd(wl.gcc, RCG_S6 + RCG_N),
	    wl_rd(wl.gcc, RCG_S6 + RCG_D), wl_rd(wl.gcc, CBCR_S6));
	return true;
}

/* program the RCG row and GENI divider for a baud rate (qcom_geni_serial_set_termios) */
static bool
wl_baud(unsigned baud)
{
	unsigned div = 0;
	int r = wl_pick_row(baud, &div);
	if (r < 0) {
		printf("SWEET WLAN: no exact S6 rate for %u baud (oversampling %u)\n", baud, wl.os);
		return false;
	}
	wl_rx_stop();
	if (!wl.se_saved) {
		wl.se_orig[0] = wl_rd(wl.se, SE_M_CLK_CFG);
		wl.se_orig[1] = wl_rd(wl.se, SE_S_CLK_CFG);
		wl.se_orig[2] = wl_rd(wl.se, SE_CLK_SEL);
		wl.se_saved = true;
		printf("SWEET WLAN: SE6 clock regs saved: m_clk_cfg %#x s_clk_cfg %#x clk_sel %#x\n",
		    wl.se_orig[0], wl.se_orig[1], wl.se_orig[2]);
	}
	if (wl.rcg_row != r) {
		if (!wl_rcg_set_row(r)) {
			return false;
		}
		wl.rcg_row = r;
	}
	uint32_t ser = (div << 4) | 1u;               /* CLK_DIV [15:4], SER_CLK_EN */
	bool ok = wl_wrv(wl.se, "SE6", SE_CLK_SEL, 0, 0x7);   /* DFS off: level is unused */
	ok &= wl_wrv(wl.se, "SE6", SE_M_CLK_CFG, ser, 0xfff1u);
	ok &= wl_wrv(wl.se, "SE6", SE_S_CLK_CFG, ser, 0xfff1u);
	if (!ok) {
		return false;
	}
	wl.baud = baud;
	printf("SWEET WLAN: UART %u baud: S6 root %llu Hz (ftbl row %d), GENI divider %u, oversampling %u\n",
	    baud, wl_row_hz(&wl_ftbl[r]), r, div, wl.os);
	return true;
}

static void
wl_se_clk_restore(void)
{
	if (!wl.se_saved) {
		return;
	}
	(void)wl_wrv(wl.se, "SE6(restore)", SE_M_CLK_CFG, wl.se_orig[0], 0xfff1u);
	(void)wl_wrv(wl.se, "SE6(restore)", SE_S_CLK_CFG, wl.se_orig[1], 0xfff1u);
	(void)wl_wrv(wl.se, "SE6(restore)", SE_CLK_SEL, wl.se_orig[2], 0x7);
	wl.se_saved = false;
}

static void
wl_flow(bool hw)
{
	uint32_t v = wl_rd(wl.se, SE_UART_TX_TRANS_CFG);
	hw = hw && !wl.bt_noflow;                     /* sweetbtnoflow=1: CTS never honoured */
	v = hw ? (v & ~UART_CTS_MASK) : (v | UART_CTS_MASK);
	wl_wr(wl.se, SE_UART_TX_TRANS_CFG, v);
}

/* ms since boot, for the IBS / raw RX trace */
static unsigned
wl_ms(void)
{
	uint64_t t, ns;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return (unsigned)(ns / 1000000ull);
}

/*
 * Flow control state for the post-NVM diagnosis: the GENI UART config (CTS mask = bit 1 of TX_TRANS_CFG,
 * auto RFR unless MANUAL_RFR bit 31 is set: bit 0 ready, bit 1 not ready), GENI_IOS (CTS pin level, bit 1,
 * active low) and the four TLMM input levels (CTS gpio45, RFR gpio46, TX gpio47, RX gpio48).
 */
static void
wl_flow_diag(const char *label)
{
	uint32_t pin[4];
	for (unsigned i = 0; i < 4; i++) {
		pin[i] = wl_rd(wl.tlmm, (45 + i) * 0x1000u + 4) & 1;
	}
	printf("SWEET WLAN: BT flow (%s) at %u ms: baud %u tx_trans_cfg %#x (CTS %s) rx_trans_cfg %#x manual_rfr %#x "
	    "ios %#x (CTS pin %s) gpio in: CTS %u RFR %u TX %u RX %u, s_status %#x rx_fifo %#x\n", label,
	    wl_ms(), wl.baud, wl_rd(wl.se, SE_UART_TX_TRANS_CFG),
	    (wl_rd(wl.se, SE_UART_TX_TRANS_CFG) & UART_CTS_MASK) ? "ignored" : "honoured",
	    wl_rd(wl.se, SE_UART_RX_TRANS_CFG), wl_rd(wl.se, SE_UART_MANUAL_RFR), wl_rd(wl.se, SE_GENI_IOS),
	    (wl_rd(wl.se, SE_GENI_IOS) & 2) ? "high = controller not ready" : "low = controller ready", pin[0], pin[1],
	    pin[2], pin[3], wl_rd(wl.se, SE_STATUS), wl_rd(wl.se, SE_RX_FIFO_STATUS));
}

/* geni_se_config_packing(8, 4, false, true, true) */
static void
wl_packing(void)
{
	uint32_t cfg[4] = { 0 };
	for (int i = 0; i < 4; i++) {
		cfg[i] = ((uint32_t)(i * 8) << 5) | (7u << 1);
	}
	cfg[3] |= 1u;                                 /* stop bit */
	uint32_t c0 = cfg[0] | (cfg[1] << 10), c1 = cfg[2] | (cfg[3] << 10);
	wl_wr(wl.se, SE_TX_PACKING0, c0);
	wl_wr(wl.se, SE_TX_PACKING1, c1);
	wl_wr(wl.se, SE_RX_PACKING0, c0);
	wl_wr(wl.se, SE_RX_PACKING1, c1);
	wl_wr(wl.se, SE_BYTE_GRAN, 0);
}

static bool
wl_uart_open(void)
{
	uint32_t fw = wl_rd(wl.se, SE_FW_REV);
	if (((fw >> 8) & 0xff) != SE_PROTO_UART) {
		printf("SWEET WLAN: SE6 protocol is %u, not UART (QUP firmware not loaded for UART): stop\n",
		    (fw >> 8) & 0xff);
		return false;
	}
	if (wl_rd(wl.se, SE_STATUS) & ((1u << 0) | (1u << 12))) {
		printf("SWEET WLAN: SE6 busy (status %#x): stop\n", wl_rd(wl.se, SE_STATUS));
		return false;
	}
	/* qcom_geni_serial.c: sampling rate is halved for QUP hardware >= 2.5 */
	wl.os = UART_OVERSAMPLING;
	if (wl.wrap) {
		uint32_t ver = wl_rd(wl.wrap, QUP_HW_VER_REG);
		if (ver != 0 && ver != 0xffffffffu && ver >= QUP_SE_VERSION_2_5) {
			wl.os = UART_OVERSAMPLING / 2;
		}
		printf("SWEET WLAN: QUP wrapper0 HW version %#x -> UART oversampling %u\n", ver, wl.os);
	} else {
		printf("SWEET WLAN: QUP wrapper0 not mapped: assuming UART oversampling %u\n", wl.os);
	}
	wl.tx_depth = (wl_rd(wl.se, SE_HW_PARAM_0) >> 16) & 0x3f;
	wl.rx_depth = (wl_rd(wl.se, SE_HW_PARAM_1) >> 16) & 0x3f;
	if (wl.tx_depth < 8 || wl.rx_depth < 8) {
		printf("SWEET WLAN: odd FIFO depths tx %u rx %u (hw-param %#x/%#x): stop\n", wl.tx_depth,
		    wl.rx_depth, wl_rd(wl.se, SE_HW_PARAM_0), wl_rd(wl.se, SE_HW_PARAM_1));
		return false;
	}
	/* geni_se_io_init + io_set_mode + init */
	wl_wr(wl.se, SE_CGC_CTRL, wl_rd(wl.se, SE_CGC_CTRL) | 0x7fu);
	wl_wr(wl.se, SE_DMA_GENERAL_CFG, wl_rd(wl.se, SE_DMA_GENERAL_CFG) | 0xfu);
	wl_wr(wl.se, SE_OUTPUT_CTRL, 0x7fu);
	wl_wr(wl.se, SE_FORCE_DEFAULT, 1u);
	wl_wr(wl.se, SE_GSI_EVENT_EN, 0);
	wl_wr(wl.se, SE_M_IRQ_CLEAR, 0xffffffffu);
	wl_wr(wl.se, SE_S_IRQ_CLEAR, 0xffffffffu);
	wl_wr(wl.se, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
	wl_wr(wl.se, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
	/* geni_se_io_set_mode(): M/S GENI interrupts on, DMA TX/RX off (FIFO mode) */
	wl_wr(wl.se, SE_IRQ_EN, (wl_rd(wl.se, SE_IRQ_EN) | GENI_M_IRQ_EN | GENI_S_IRQ_EN) &
	    ~(DMA_TX_IRQ_EN | DMA_RX_IRQ_EN));
	wl_wr(wl.se, SE_DMA_MODE_EN, wl_rd(wl.se, SE_DMA_MODE_EN) & ~1u);
	wl_packing();
	wl_wr(wl.se, SE_RX_WM, 2);
	wl_wr(wl.se, SE_RX_RFR_WM, wl.rx_depth - 2);
	wl_wr(wl.se, SE_UART_RX_STALE, 160);          /* DEFAULT_BITS_PER_CHAR * STALE_TIMEOUT */
	wl_wr(wl.se, SE_UART_TX_WORD_LEN, 8);
	wl_wr(wl.se, SE_UART_RX_WORD_LEN, 8);
	wl_wr(wl.se, SE_UART_TX_STOP_LEN, 0);
	wl_wr(wl.se, SE_UART_TX_PARITY, 0);
	wl_wr(wl.se, SE_UART_RX_PARITY, 0);
	wl_wr(wl.se, SE_UART_RX_TRANS_CFG, 0);
	wl_wr(wl.se, SE_UART_TX_TRANS_CFG, UART_CTS_MASK);    /* flow control off */
	wl_wr(wl.se, SE_UART_MANUAL_RFR, 0);
	return true;
}

static void
wl_rx_start(void)
{
	wl.rx_st = 0;
	wl_wr(wl.se, SE_S_IRQ_CLEAR, 0xffffffffu);
	wl_wr(wl.se, SE_S_CMD0, UART_START_READ << 27);
}

static void
wl_rx_stop(void)
{
	if (wl_rd(wl.se, SE_STATUS) & (1u << 12)) {
		wl_wr(wl.se, SE_S_CMD_CTRL, 1u << 2);     /* cancel */
		for (unsigned i = 0; i < 2000 && (wl_rd(wl.se, SE_STATUS) & (1u << 12)); i++) {
			delay(10);
		}
		if (wl_rd(wl.se, SE_STATUS) & (1u << 12)) {
			wl_wr(wl.se, SE_S_CMD_CTRL, 1u << 1); /* abort */
			for (unsigned i = 0; i < 2000 && (wl_rd(wl.se, SE_STATUS) & (1u << 12)); i++) {
				delay(10);
			}
		}
	}
	wl_wr(wl.se, SE_S_IRQ_CLEAR, 0xffffffffu);
}

/*
 * hci_qca.c in-band sleep (IBS): single bytes between H4 packets, 0xfe SLEEP_IND, 0xfd
 * WAKE_IND, 0xfc WAKE_ACK. They are recognised only at a packet boundary (an event is
 * 0x04, code, length, payload), acted on and kept out of wl.rxq. The ACK for a
 * controller wake-up is sent later by wl_ibs_service(), never in the middle of a TX packet.
 */
#define IBS_SLEEP_IND   0xfeu
#define IBS_WAKE_IND    0xfdu
#define IBS_WAKE_ACK    0xfcu

static void wl_xport_feed(uint8_t b);

static void
wl_rx_feed(uint8_t b)
{
	if (wl.xport) {
		wl_xport_feed(b);
		return;
	}
	if (wl.rx_st == 0 && b >= IBS_WAKE_ACK && b <= IBS_SLEEP_IND) {
		const char *n = b == IBS_WAKE_ACK ? "WAKE_ACK" : b == IBS_WAKE_IND ? "WAKE_IND" : "SLEEP_IND";
		if (b == IBS_SLEEP_IND) {
			wl.ibs_asleep = true;
			wl.ibs_sleeps++;
		} else {
			wl.ibs_asleep = false;
			if (b == IBS_WAKE_IND) {
				wl.ibs_ack_pending = true;
			}
		}
		if (wl.ibs_logged < 16) {
			wl.ibs_logged++;
			printf("SWEET WLAN: BT IBS: RX %s (%#04x) at %u ms\n", n, b, wl_ms());
		}
		return;
	}
	if (wl.rxn < sizeof(wl.rxq)) {
		wl.rxq[wl.rxn++] = b;
	}
	switch (wl.rx_st) {
	case 0:
		wl.rx_st = (b == 0x04) ? 1 : 0;         /* anything else: resync, like the event parsers do */
		break;
	case 1:
		wl.rx_st = 2;
		break;
	case 2:
		wl.rx_left = b;
		wl.rx_st = b ? 3 : 0;
		break;
	default:
		if (--wl.rx_left == 0) {
			wl.rx_st = 0;
		}
		break;
	}
}

/* drain the RX FIFO into wl.rxq */
static void
wl_rx_poll(void)
{
	/* qcom_geni_serial_isr(): ack RX events; a completed S command (stale/last) is re-armed */
	uint32_t irq = wl_rd(wl.se, SE_S_IRQ_STATUS);
	uint32_t st = wl_rd(wl.se, SE_RX_FIFO_STATUS);
	if (irq & (S_CMD_DONE | S_RX_FIFO_RD_ERR | S_RX_FIFO_WR_ERR | S_RX_FIFO_WATERMARK | S_RX_FIFO_LAST)) {
		if (irq & (S_RX_FIFO_RD_ERR | S_RX_FIFO_WR_ERR)) {
			wl.xs_fifo_err++;
			if (!wl.xport || wl.xs_fifo_err <= 8) {
				printf("SWEET WLAN: UART RX FIFO error (s_irq %#x)\n", irq);
			}
		}
		wl_wr(wl.se, SE_S_IRQ_CLEAR, irq);
		if ((irq & S_CMD_DONE) && !(wl_rd(wl.se, SE_STATUS) & (1u << 12))) {
			wl_wr(wl.se, SE_S_CMD0, UART_START_READ << 27);
		}
	}
	uint32_t words = st & 0x1ffffffu;
	wl.xs_polls++;
	if (!words) {
		return;
	}
	uint32_t bytes = 4 * (words - 1);
	uint32_t lastv = (st >> 28) & 7;
	bytes += ((st >> 31) && lastv) ? lastv : 4;
	wl.xs_bytes += bytes;
	if (bytes > wl.xs_maxburst) {
		wl.xs_maxburst = bytes;
	}
	if (words > wl.xs_maxwords) {
		wl.xs_maxwords = words;
	}
	uint8_t raw[32];
	unsigned nraw = 0, total = bytes;
	for (uint32_t w = 0; w < words; w++) {
		uint32_t v = wl_rd(wl.se, SE_RX_FIFO);
		for (unsigned k = 0; k < 4 && bytes; k++, bytes--) {
			if (nraw < sizeof(raw)) {
				raw[nraw++] = (uint8_t)(v >> (8 * k));
			}
			wl_rx_feed((uint8_t)(v >> (8 * k)));
		}
	}
	if (wl.raw_budget) {
		/* every RX batch as it came off the wire (IBS bytes included), until the budget is used up */
		char line[3 * 32 + 1];
		unsigned o = 0;
		wl.raw_budget--;
		for (unsigned i = 0; i < nraw; i++) {
			o += (unsigned)snprintf(line + o, sizeof(line) - o, "%02x ", raw[i]);
		}
		printf("SWEET WLAN: BT RX raw at %u ms (%u bytes, baud %u): %s\n", wl_ms(), total, wl.baud, line);
	}
}

static bool
wl_tx(const uint8_t *buf, unsigned len, unsigned baud)
{
	if (len == 0 || len > 4u * (wl.tx_depth - 2)) {
		return false;
	}
	for (unsigned i = 0; i < 1000 && (wl_rd(wl.se, SE_STATUS) & 1u); i++) {
		delay(10);
	}
	wl_wr(wl.se, SE_M_IRQ_CLEAR, 0xffffffffu);
	wl_wr(wl.se, SE_TX_WM, 2);
	wl_wr(wl.se, SE_UART_TX_TRANS_LEN, len);
	wl_wr(wl.se, SE_M_CMD0, UART_START_TX << 27);
	for (unsigned i = 0; i < len; i += 4) {
		uint32_t w = 0;
		for (unsigned k = 0; k < 4 && i + k < len; k++) {
			w |= (uint32_t)buf[i + k] << (8 * k);
		}
		wl_wr(wl.se, SE_TX_FIFO, w);
	}
	/* 12 bit times per byte plus 50 ms; flow control may hold the transmitter */
	uint64_t us = ((uint64_t)len * 12 * 1000000ull) / baud + 50000 + wl.tx_extra_us;
	bool done = false;
	for (uint64_t t = 0; t < us; t += 20) {
		if (wl_rd(wl.se, SE_M_IRQ_STATUS) & M_CMD_DONE) {
			done = true;
			break;
		}
		delay(20);
	}
	if (!done) {
		wl_wr(wl.se, SE_M_CMD_CTRL, 1u << 1);     /* abort */
		for (unsigned i = 0; i < 1000 && !(wl_rd(wl.se, SE_M_IRQ_STATUS) & M_CMD_ABORT); i++) {
			delay(10);
		}
		wl_wr(wl.se, SE_M_IRQ_CLEAR, M_CMD_ABORT);
		printf("SWEET WLAN: UART TX of %u bytes timed out (aborted)\n", len);
		return false;
	}
	wl_wr(wl.se, SE_M_IRQ_CLEAR, M_CMD_DONE);
	return true;
}

static void
wl_power_pulse(bool on, unsigned baud)
{
	uint8_t b = on ? QCA_POWER_ON_PULSE : QCA_POWER_OFF_PULSE;
	wl_rx_stop();
	wl_flow(false);
	(void)wl_tx(&b, 1, baud);
	wl_sleep(on ? 100 : 10);
	wl_rx_start();
	wl.rxn = 0;
}

static void
wl_print_hex(const char *what, const uint8_t *b, unsigned n)
{
	char line[3 * 48 + 1];
	unsigned o = 0;
	for (unsigned i = 0; i < n && o + 3 < sizeof(line); i++) {
		o += (unsigned)snprintf(line + o, sizeof(line) - o, "%02x ", b[i]);
	}
	printf("SWEET WLAN: HCI %s: %s\n", what, line);
}

/* ---------------------------------------------------------------- HCI transport */

#define WL_EVT_CC       1u      /* Command Complete / Command Status for the opcode */
#define WL_EVT_VSE      2u      /* vendor specific event (0xff) */

static uint8_t wl_pkt[4 + 255];

/* drop the first n bytes of the RX queue */
static void
wl_rxq_drop(unsigned n)
{
	if (n >= wl.rxn) {
		wl.rxn = 0;
		return;
	}
	memmove(wl.rxq, wl.rxq + n, wl.rxn - n);
	wl.rxn -= n;
}

/* the controller woke up on its own (0xfd): acknowledge it with 0xfc, between packets only */
static void
wl_ibs_service(void)
{
	if (wl.ibs_ack_pending) {
		uint8_t b = IBS_WAKE_ACK;
		wl.ibs_ack_pending = false;
		(void)wl_tx(&b, 1, wl.baud ? wl.baud : 115200);
		if (wl.ibs_logged < 16) {
			wl.ibs_logged++;
			printf("SWEET WLAN: BT IBS: TX WAKE_ACK (0xfc)\n");
		}
	}
}

/*
 * host side (qca_enqueue + the tx_wait_timer of hci_qca.c): before a packet, wake a sleeping
 * controller with 0xfd and wait for 0xfc (or the controller's own 0xfd) - 100 ms per attempt,
 * up to 3 attempts, each one logged. A controller WAKE_IND while we wait counts as the answer
 * (it is acknowledged by wl_ibs_service()).
 */
static void
wl_ibs_wake(void)
{
	/* transport mode wakes the controller often: only the first 24 handshakes are logged */
	bool v = !wl.xport || wl.ibs_xlog < 24;
	if (!wl.ibs_asleep) {
		return;
	}
	if (wl.xport) {
		wl.ibs_xlog++;
		wl.xs_ibs_wake++;
	}
	for (unsigned attempt = 1; attempt <= 3 && wl.ibs_asleep; attempt++) {
		uint8_t b = IBS_WAKE_IND;
		if (v) {
			printf("SWEET WLAN: BT IBS: controller asleep, TX WAKE_IND (0xfd) attempt %u/3 at %u ms\n", attempt, wl_ms());
		}
		(void)wl_tx(&b, 1, wl.baud ? wl.baud : 115200);
		for (unsigned t = 0; t < 100 && wl.ibs_asleep; t++) {
			wl_rx_poll();
			if (wl.ibs_asleep) {
				delay(1000);
			}
		}
		if (v) {
			printf("SWEET WLAN: BT IBS: attempt %u: %s at %u ms\n", attempt, wl.ibs_asleep ? "no WAKE_ACK" :
			    "WAKE_ACK/WAKE_IND received", wl_ms());
		}
	}
	if (wl.ibs_asleep) {
		wl.xs_ibs_wake_fail++;
		printf("SWEET WLAN: BT IBS: no answer to 3 wake attempts, sending anyway\n");
		wl.ibs_asleep = false;
	}
	wl_ibs_service();
}

/* TX of any length: split into pieces the FIFO accepts, keep the RX FIFO drained in between */
static bool
wl_tx_buf(const uint8_t *buf, unsigned len)
{
	unsigned chunk = 4u * (wl.tx_depth - 2);
	while (len) {
		unsigned n = MIN(len, chunk);
		if (!wl_tx(buf, n, wl.baud ? wl.baud : 115200)) {
			return false;
		}
		buf += n;
		len -= n;
		wl_rx_poll();
	}
	return true;
}

/* H4 command packet out, nothing waited for and the RX queue untouched */
static bool
wl_hci_send(uint16_t opcode, const uint8_t *params, unsigned plen)
{
	if (plen > 255) {
		return false;
	}
	wl_ibs_service();
	if (!wl.bt_nowake) {
		wl_ibs_wake();
	}
	wl_pkt[0] = 0x01;
	wl_pkt[1] = (uint8_t)opcode;
	wl_pkt[2] = (uint8_t)(opcode >> 8);
	wl_pkt[3] = (uint8_t)plen;
	if (plen) {
		memcpy(wl_pkt + 4, params, plen);
	}
	return wl_tx_buf(wl_pkt, 4 + plen);
}

/* does a run of unmatched bytes look like an HCI event with a damaged bit pattern? */
static void
wl_garbage_hint(const uint8_t *b, unsigned n)
{
	char a[3 * 16 + 1], r[3 * 16 + 1];
	unsigned oa = 0, or = 0;
	for (unsigned i = 0; i < n && i < 16; i++) {
		uint8_t rev = 0;
		for (unsigned k = 0; k < 8; k++) {
			rev |= (uint8_t)(((b[i] >> k) & 1) << (7 - k));
		}
		oa += (unsigned)snprintf(a + oa, sizeof(a) - oa, "%02x ", b[i] & 0x7f);
		or += (unsigned)snprintf(r + or, sizeof(r) - or, "%02x ", rev);
	}
	printf("SWEET WLAN: BT RX garbage hint (an event would start 04 xx len): MSB cleared: %s| bit reversed: %s\n", a, r);
}

/*
 * Wait for one event of the wanted kind. The event and every byte before it are
 * removed from the RX queue; rsp = event code, parameter length, parameters
 * (at most 48 bytes).
 */
static int
wl_hci_wait(uint16_t opcode, unsigned want, uint8_t *rsp, unsigned *rlen, unsigned timeout_ms)
{
	for (unsigned t = 0; t < timeout_ms; t++) {
		wl_rx_poll();
		wl_ibs_service();
		unsigned pos = 0;
		while (pos < wl.rxn) {
			if (wl.rxq[pos] != 0x04) {
				pos++;                      /* not an event: resync */
				continue;
			}
			if (pos + 3 > wl.rxn) {
				break;
			}
			unsigned elen = wl.rxq[pos + 2];
			if (pos + 3 + elen > wl.rxn) {
				break;
			}
			uint8_t evt = wl.rxq[pos + 1];
			const uint8_t *d = &wl.rxq[pos + 3];
			bool match = ((want & WL_EVT_CC) &&
			    ((evt == 0x0e && elen >= 3 && (d[1] | (d[2] << 8)) == opcode) ||
			    (evt == 0x0f && elen >= 4 && (d[2] | (d[3] << 8)) == opcode))) ||
			    ((want & WL_EVT_VSE) && evt == 0xff);
			if (match) {
				*rlen = MIN(elen + 2, 48u);
				rsp[0] = evt;
				rsp[1] = (uint8_t)elen;
				memcpy(rsp + 2, d, *rlen - 2);
				wl_rxq_drop(pos + 3 + elen);
				return 0;
			}
			pos += 3 + elen;
		}
		delay(1000);
	}
	if (wl.rxn) {
		wl_print_hex("(unmatched RX bytes at timeout)", wl.rxq, MIN(wl.rxn, 48u));
		wl_garbage_hint(wl.rxq, MIN(wl.rxn, 16u));
	}
	return ETIMEDOUT;
}

/* One HCI command; prints and returns the first matching event in rsp. */
static int
wl_hci_cmd(uint16_t opcode, const uint8_t *params, unsigned plen, uint8_t *rsp, unsigned *rlen,
    unsigned timeout_ms)
{
	unsigned want = WL_EVT_CC | ((opcode >> 10) == 0x3f ? WL_EVT_VSE : 0);
	int err = ETIMEDOUT;
	/*
	 * A controller that goes to sleep (SLEEP_IND) after taking our packet, or while we sent it,
	 * may have dropped it: when no reply comes and it is asleep, wake it (wl_hci_send does that)
	 * and send the command again, up to 3 sends in total. Otherwise keep waiting.
	 */
	for (unsigned attempt = 1; attempt <= 3; attempt++) {
		unsigned sleeps = wl.ibs_sleeps;
		wl.rxn = 0;
		if (!wl_hci_send(opcode, params, plen)) {
			return EIO;
		}
		if (attempt == 3) {
			return wl_hci_wait(opcode, want, rsp, rlen, timeout_ms);
		}
		err = wl_hci_wait(opcode, want, rsp, rlen, MIN(timeout_ms, 500u));
		if (!err) {
			return 0;
		}
		if (!wl.ibs_asleep && wl.ibs_sleeps == sleeps) {
			return wl_hci_wait(opcode, want, rsp, rlen, timeout_ms > 500 ? timeout_ms - 500 : 1);
		}
		printf("SWEET WLAN: BT IBS: no reply to command %#06x (send %u/3) and the controller went to sleep "
		    "(%u SLEEP_IND, asleep %d) at %u ms: wake and resend\n", opcode, attempt, wl.ibs_sleeps - sleeps,
		    wl.ibs_asleep, wl_ms());
	}
	return err;
}

/* consume every complete event already queued; false when one reports an error */
static bool
wl_evt_drain(const char *ctx)
{
	bool ok = true;
	unsigned pos = 0;
	wl_rx_poll();
	wl_ibs_service();
	while (pos < wl.rxn) {
		if (wl.rxq[pos] != 0x04) {
			pos++;
			continue;
		}
		if (pos + 3 > wl.rxn) {
			break;
		}
		unsigned elen = wl.rxq[pos + 2];
		if (pos + 3 + elen > wl.rxn) {
			break;
		}
		uint8_t evt = wl.rxq[pos + 1];
		const uint8_t *d = &wl.rxq[pos + 3];
		if (evt == 0x0e && elen >= 4) {
			if (d[3] != 0) {
				printf("SWEET WLAN: BT fw %s: Command Complete for %#06x status %#x\n", ctx,
				    d[1] | (d[2] << 8), d[3]);
				ok = false;
			} else {
				wl.ev_cc++;
			}
		} else if (evt == 0xff && elen >= 3 && d[0] == 0 && d[1] == 4 && d[2] != 0) {
			printf("SWEET WLAN: BT fw %s: TLV download vendor event status %#x\n", ctx, d[2]);
			ok = false;
		} else {
			wl.ev_other++;
			if (wl.ev_other <= 8) {
				wl_print_hex("BT fw event during download", &wl.rxq[pos], 3 + elen);
			}
		}
		pos += 3 + elen;
	}
	wl_rxq_drop(pos);
	return ok;
}

/* ---------------------------------------------------------------- QCA WCN3990 setup */
/* drivers/bluetooth/btqca.[ch] + hci_qca.c qca_setup(), no IBS */

#define QCA_EDL_PATCH_CMD_OPCODE        0xfc00u
#define QCA_EDL_PATCH_VER_REQ_CMD       0x19u
#define QCA_EDL_PATCH_TLV_REQ_CMD       0x1eu
#define QCA_EDL_SET_BAUDRATE_OPCODE     0xfc48u
#define QCA_MAX_SIZE_PER_TLV_SEGMENT    243u
#define QCA_EDL_CMD_REQ_RES_EVT         0x00u
#define QCA_EDL_APP_VER_RES_EVT         0x02u
#define QCA_EDL_TVL_DNLD_RES_EVT        0x04u
#define QCA_EDL_TAG_ID_HCI              17u
#define QCA_EDL_TAG_ID_DEEP_SLEEP       27u
#define QCA_TLV_TYPE_PATCH              1u
#define QCA_WCN3991_SOC_ID              0x40014320u
#define WL_BT_FW_PATCH                  "crbtfw21.tlv"  /* fallback names (Android's, rom 2.1) */
#define WL_BT_FW_NVM                    "crnv21.bin"

extern bool sweet_a630_fw_get(const char *adt_prop, const char *file, void **buf, size_t *len);
extern void sweet_a630_fw_put(void *buf, size_t len);

struct wl_qca_ver {
	uint32_t product_id, soc_id, soc_ver;
	uint16_t patch_ver, rom_ver;
	unsigned rom;                   /* get rom_ver of qca_uart_setup(): the 21 in crbtfw21 */
};

/* qca_read_soc_version(): EDL_PATCH_VER_REQ_CMD, struct qca_btsoc_version in the vendor event */
static bool
wl_qca_read_version(struct wl_qca_ver *v, const char *label)
{
	static const uint8_t req[1] = { QCA_EDL_PATCH_VER_REQ_CMD };
	uint8_t rsp[48];
	unsigned rlen = 0;
	int err = wl_hci_cmd(QCA_EDL_PATCH_CMD_OPCODE, req, 1, rsp, &rlen, 1000);
	if (err) {
		printf("SWEET WLAN: QCA %s: no event (%d)\n", label, err);
		return false;
	}
	wl_print_hex(label, rsp, rlen);
	/* rsp: evt, len, edl.cresp, edl.rtype, product_id le32, patch_ver le16, rom_ver le16, soc_id le32 */
	if (rsp[0] != 0xff || rlen < 16 || rsp[2] != QCA_EDL_CMD_REQ_RES_EVT || rsp[3] != QCA_EDL_APP_VER_RES_EVT) {
		printf("SWEET WLAN: QCA %s: not a version response\n", label);
		return false;
	}
	v->product_id = le32(rsp + 4);
	v->patch_ver = le16(rsp + 8);
	v->rom_ver = le16(rsp + 10);
	v->soc_id = le32(rsp + 12);
	/* btqca.c: upper 2 bytes from the SoC id, lower 2 bytes the ROM version */
	v->soc_ver = (v->soc_id << 16) | v->rom_ver;
	/* qca_uart_setup(): rom_ver = ((soc_ver & 0x0f00) >> 4) | (soc_ver & 0x0f) */
	v->rom = ((v->soc_ver & 0x00000f00u) >> 4) | (v->soc_ver & 0x0000000fu);
	printf("SWEET WLAN: BT fw QCA %s: product ID %#010x, patch version %#06x, ROM version %#06x, SoC ID %#010x "
	    "-> soc_ver %#010x, rom_ver %#04x\n", label, v->product_id, v->patch_ver, v->rom_ver, v->soc_id,
	    v->soc_ver, v->rom);
	return true;
}

/* enum qca_baudrate of btqca.h */
static int
wl_qca_baud_code(unsigned baud)
{
	switch (baud) {
	case 115200:  return 0;
	case 230400:  return 5;
	case 460800:  return 7;
	case 921600:  return 10;
	case 1000000: return 11;
	case 2000000: return 13;
	case 3000000: return 14;
	case 3200000: return 17;
	default:      return -1;
	}
}

/* HCI Read Local Version at the current baud, decoded; Read_Local_Version_Information */
static bool
wl_hci_read_local_version(const char *label)
{
	uint8_t rsp[48];
	unsigned rlen = 0;
	int err = wl_hci_cmd(0x1001, NULL, 0, rsp, &rlen, 1000);
	if (err) {
		printf("SWEET WLAN: HCI Read Local Version (%s): no event (%d)\n", label, err);
		return false;
	}
	wl_print_hex(label, rsp, rlen);
	if (rsp[0] != 0x0e || rlen < 14 || rsp[5] != 0) {
		printf("SWEET WLAN: HCI Read Local Version (%s): bad reply\n", label);
		return false;
	}
	printf("SWEET WLAN: HCI Read Local Version (%s): HCI version %u revision %#06x, LMP version %u, "
	    "manufacturer %#06x, LMP subversion %#06x\n", label, rsp[6], le16(rsp + 7), rsp[9], le16(rsp + 10),
	    le16(rsp + 12));
	return true;
}

/*
 * hci_qca.c qca_set_speed() for WCN399x: flow control off, EDL_SET_BAUDRATE_CMD
 * (vendor 0xfc48, one byte qca_baudrate) goes out at the old speed without waiting,
 * 10 ms for the controller, switch the host UART, flow control on, then the
 * controller's vendor event arrives at the new speed (Linux drops it). Verified
 * here with HCI Read Local Version at the new rate.
 */
static bool
wl_qca_set_baud(unsigned baud)
{
	uint8_t rsp[48];
	unsigned rlen = 0, old = wl.baud;
	unsigned div = 0;
	int code = wl_qca_baud_code(baud);
	if (code < 0 || wl_pick_row(baud, &div) < 0) {
		printf("SWEET WLAN: BT fw: %u baud not usable (QCA code %d, S6 row %d)\n", baud, code,
		    wl_pick_row(baud, &div));
		return false;
	}
	printf("SWEET WLAN: BT fw: EDL_SET_BAUDRATE_CMD %#06x code %#x (%u baud), host %u -> %u baud\n",
	    QCA_EDL_SET_BAUDRATE_OPCODE, code, baud, old, baud);
	wl_flow(false);
	wl.rxn = 0;
	uint8_t c = (uint8_t)code;
	if (!wl_hci_send(QCA_EDL_SET_BAUDRATE_OPCODE, &c, 1)) {
		printf("SWEET WLAN: BT fw: baud command TX failed\n");
		return false;
	}
	wl_sleep(10);
	if (!wl_baud(baud)) {
		printf("SWEET WLAN: BT fw: host UART could not switch to %u baud\n", baud);
		return false;
	}
	wl.rxn = 0;
	wl_rx_start();
	if (wl_hci_wait(QCA_EDL_SET_BAUDRATE_OPCODE, WL_EVT_CC | WL_EVT_VSE, rsp, &rlen, 100) == 0) {
		wl_print_hex("baud change event at the new rate", rsp, rlen);
	} else {
		printf("SWEET WLAN: BT fw: no baud change event at %u baud (Linux drops it anyway)\n", baud);
	}
	wl_flow(true);
	if (!wl_hci_read_local_version("at new baud")) {
		printf("SWEET WLAN: BT fw: controller does not answer at %u baud\n", baud);
		return false;
	}
	printf("SWEET WLAN: BT fw: controller answers at %u baud\n", baud);
	return true;
}

/* qca_tlv_check_data(), TLV_TYPE_PATCH: log the header, return download_mode */
static bool
wl_qca_patch_check(const uint8_t *fw, size_t size, unsigned *mode)
{
	if (size < 28) {
		printf("SWEET WLAN: BT fw patch: only %u bytes\n", (unsigned)size);
		return false;
	}
	uint32_t type_len = le32(fw);
	if ((type_len & 0xff) != QCA_TLV_TYPE_PATCH) {
		printf("SWEET WLAN: BT fw patch: TLV type %#x is not a patch (1)\n", type_len & 0xff);
		return false;
	}
	/* tlv_type_hdr {type_len} + tlv_type_patch {total_size, data_length, format_version, signature,
	 * download_mode, reserved1, product_id, rom_build, patch_version, reserved2, entry} */
	printf("SWEET WLAN: BT fw patch: TLV type %u length %u (file %u), total_size %u, data_length %u, "
	    "format %u, signature %u, download_mode %u, product %#06x, rom_build %#06x, patch_version %#06x, "
	    "entry %#x\n", type_len & 0xff, type_len >> 8, (unsigned)size, le32(fw + 4), le32(fw + 8), fw[12], fw[13], fw[14],
	    le16(fw + 16), le16(fw + 18), le16(fw + 20), le32(fw + 24));
	if ((type_len >> 8) != size - 4) {
		printf("SWEET WLAN: BT fw patch: note: TLV length %u != file size - 4\n", type_len >> 8);
	}
	*mode = fw[14] <= 3 ? fw[14] : 0;
	return true;
}

struct wl_nvm_scan {
	unsigned start, ntags, idx17, idx27, stop_idx, stop_tag;
};

/* walk tlv_type_nvm entries {tag_id, tag_len, reserve1, reserve2, data[tag_len]} from start */
static void
wl_nvm_scan_at(const uint8_t *d, size_t limit, unsigned start, struct wl_nvm_scan *s)
{
	unsigned idx = start, prev = 0;
	memset(s, 0, sizeof(*s));
	s->start = start;
	while (idx + 12 <= limit) {
		unsigned id = le16(d + idx), len = le16(d + idx + 2);
		if (id == 0 || id > 0x400 || id <= prev || idx + 12 + len > limit) {
			s->stop_tag = id;
			break;
		}
		if (id == QCA_EDL_TAG_ID_HCI) {
			s->idx17 = idx;
		} else if (id == QCA_EDL_TAG_ID_DEEP_SLEEP) {
			s->idx27 = idx;
		}
		s->ntags++;
		prev = id;
		idx += 12 + len;
	}
	s->stop_idx = idx;
}

/*
 * qca_tlv_check_data(), TLV_TYPE_NVM: HCI transport tag (17): data[0] |= 0x80
 * (software in-band sleep), UART baud rate code in data[2] on WCN3990 (data[1] only
 * on WCN3991 and later: btqca.c 'soc_type >= QCA_WCN3991'); deep sleep
 * tag (27): data[0] |= 0x01. Linux enables both because it runs IBS; this stage
 * has no IBS (a sleeping controller would need the 0xfd/0xfc/0xfe protocol), so
 * unless sweetbtibs=1 the two bits are cleared instead.
 */
static bool
wl_qca_nvm_edit(uint8_t *fw, size_t size, int baud_code)
{
	if (size < 16) {
		printf("SWEET WLAN: BT fw NVM: only %u bytes\n", (unsigned)size);
		return false;
	}
	uint32_t type_len = le32(fw);
	size_t limit = MIN(size, (size_t)4 + (type_len >> 8));
	printf("SWEET WLAN: BT fw NVM: TLV type %u length %u (file %u)\n", type_len & 0xff, type_len >> 8, (unsigned)size);
	struct wl_nvm_scan a, b;
	wl_nvm_scan_at(fw, limit, 4, &a);       /* Linux: tlv->data */
	wl_nvm_scan_at(fw, limit, 8, &b);       /* some images carry one more header word */
	const struct wl_nvm_scan *s = b.ntags > a.ntags ? &b : &a;
	if (s->start != 4) {
		printf("SWEET WLAN: BT fw NVM: tags start at offset %u (extra header word %#010x), not at 4 as "
		    "in Linux's struct tlv_type_hdr\n", s->start, le32(fw + 4));
	}
	printf("SWEET WLAN: BT fw NVM: %u tags from offset %u, stopped at %u (tag id %#x); HCI tag 17 at %u, "
	    "deep sleep tag 27 at %u\n", s->ntags, s->start, s->stop_idx, s->stop_tag, s->idx17, s->idx27);
	if (s->ntags < 3) {
		printf("SWEET WLAN: BT fw NVM: tag layout not recognised, NVM sent unmodified\n");
		return true;
	}
	if (s->idx17 && le16(fw + s->idx17 + 2) >= 3) {
		/*
		 * WCN3990: the baud code is data[2]; data[1] is another UART
		 * setting (0x01 in both Android's and linux-firmware's crnv21).
		 * Writing the baud into data[1] (0118-0132) garbled every event
		 * after the NVM took effect ('84 08 81 20 08' for a reset reply).
		 */
		uint8_t *t = fw + s->idx17 + 12;
		uint8_t old0 = t[0], old1 = t[1], old2 = t[2];
		t[0] = wl.bt_ibs ? (t[0] | 0x80) : (t[0] & ~0x80);
		t[2] = (uint8_t)baud_code;
		printf("SWEET WLAN: BT fw NVM: HCI tag: data[0] %#04x -> %#04x (IBS %s), data[1] %#04x kept, "
		    "data[2] (baud) %#04x -> %#04x\n", old0, t[0], wl.bt_ibs ? "on" : "off", old1, old2, t[2]);
	} else {
		printf("SWEET WLAN: BT fw NVM: no HCI tag 17, baud not patched\n");
	}
	if (s->idx27 && le16(fw + s->idx27 + 2) >= 1) {
		uint8_t *t = fw + s->idx27 + 12;
		uint8_t old0 = t[0];
		t[0] = wl.bt_ibs ? (t[0] | 0x01) : (t[0] & ~0x01);
		printf("SWEET WLAN: BT fw NVM: deep sleep tag: data[0] %#04x -> %#04x (deep sleep %s)\n", old0, t[0],
		    wl.bt_ibs ? "on" : "off");
	} else {
		printf("SWEET WLAN: BT fw NVM: no deep sleep tag 27\n");
	}
	return true;
}

/*
 * qca_download_firmware() + qca_tlv_send_segment(): the whole TLV file (header
 * included) goes out in vendor 0xfc00 commands {0x1e, len, data[len]}, 243 bytes
 * per segment. download_mode (patch header; NVM is always 0): bit 0 = no vendor
 * event for the segment, bit 1 = no command complete. WCN399x patches say 3: only
 * the last segment (or any short one) is acknowledged, by the vendor event
 * {cresp 0, rtype 4, result}; mode 1 waits for the command complete instead.
 */
static bool
wl_qca_send_tlv(const char *what, const uint8_t *fw, size_t size, unsigned mode)
{
	unsigned total = (unsigned)((size + QCA_MAX_SIZE_PER_TLV_SEGMENT - 1) / QCA_MAX_SIZE_PER_TLV_SEGMENT);
	unsigned seg = 0, next_pct = 10;
	size_t off = 0;
	bool cc_wait = (mode == 1);
	uint8_t cmd[QCA_MAX_SIZE_PER_TLV_SEGMENT + 2], rsp[48];
	unsigned rlen;

	wl.rxn = 0;
	wl.ev_cc = wl.ev_other = 0;
	wl.tx_extra_us = 500000;
	printf("SWEET WLAN: BT fw %s: %u bytes in %u segments of %u, download_mode %u (%s)\n", what, (unsigned)size, total,
	    QCA_MAX_SIZE_PER_TLV_SEGMENT, mode, mode == 3 ? "only the last segment is acknowledged" :
	    mode == 1 ? "command complete per segment" : "vendor event per segment");
	while (off < size) {
		unsigned n = (unsigned)MIN(size - off, (size_t)QCA_MAX_SIZE_PER_TLV_SEGMENT);
		bool last = (off + n >= size) || n < QCA_MAX_SIZE_PER_TLV_SEGMENT;
		unsigned m = last ? 0 : mode;   /* "the last segment is always acked regardless of download mode" */
		cmd[0] = QCA_EDL_PATCH_TLV_REQ_CMD;
		cmd[1] = (uint8_t)n;
		memcpy(cmd + 2, fw + off, n);
		if (!wl_hci_send(QCA_EDL_PATCH_CMD_OPCODE, cmd, n + 2)) {
			printf("SWEET WLAN: BT fw %s: segment %u/%u: TX failed\n", what, seg + 1, total);
			goto fail;
		}
		if (m == 0 || m == 2) {
			if (wl_hci_wait(QCA_EDL_PATCH_CMD_OPCODE, WL_EVT_VSE, rsp, &rlen, last ? 10000 : 2000)) {
				printf("SWEET WLAN: BT fw %s: segment %u/%u: no vendor event\n", what, seg + 1, total);
				goto fail;
			}
			if (rlen < 5 || rsp[2] != QCA_EDL_CMD_REQ_RES_EVT || rsp[3] != QCA_EDL_TVL_DNLD_RES_EVT ||
			    rsp[4] != 0) {
				printf("SWEET WLAN: BT fw %s: segment %u/%u: TLV with invalid response or error status\n",
				    what, seg + 1, total);
				wl_print_hex("segment vendor event", rsp, rlen);
				goto fail;
			}
		} else if (m == 1 && cc_wait) {
			if (wl_hci_wait(QCA_EDL_PATCH_CMD_OPCODE, WL_EVT_CC, rsp, &rlen, 100)) {
				printf("SWEET WLAN: BT fw %s: segment %u/%u: no command complete, not waiting for them "
				    "any more\n", what, seg + 1, total);
				cc_wait = false;
			} else if (rsp[0] == 0x0e && rlen >= 6 && rsp[5] != 0) {
				printf("SWEET WLAN: BT fw %s: segment %u/%u: command complete status %#x\n", what,
				    seg + 1, total, rsp[5]);
				goto fail;
			}
		}
		if (!wl_evt_drain(what)) {
			printf("SWEET WLAN: BT fw %s: segment %u/%u: controller reported an error\n", what, seg + 1, total);
			goto fail;
		}
		off += n;
		seg++;
		while (next_pct <= 100 && (uint64_t)seg * 100 >= (uint64_t)total * next_pct) {
			printf("SWEET WLAN: BT fw %s: segment %u/%u (%u%%), %u/%u bytes\n", what, seg, total, next_pct,
			    (unsigned)off, (unsigned)size);
			next_pct += 10;
		}
	}
	wl.tx_extra_us = 0;
	printf("SWEET WLAN: BT fw %s: download complete, last segment acknowledged (%u command complete, %u other "
	    "events along the way)\n", what, wl.ev_cc, wl.ev_other);
	return true;
fail:
	wl.tx_extra_us = 0;
	printf("SWEET WLAN: BT fw %s: download FAILED after %u/%u segments (%u/%u bytes)\n", what, seg, total, (unsigned)off,
	    (unsigned)size);
	return false;
}

/* Linux name first, then Android's file names */
static bool
wl_qca_fw_load(const char *name, const char *fallback, void **buf, size_t *len)
{
	if (sweet_a630_fw_get(NULL, name, buf, len)) {
		printf("SWEET WLAN: BT fw: loaded %s (%u bytes)\n", name, (unsigned)*len);
		return true;
	}
	if (strcmp(name, fallback) == 0) {
		printf("SWEET WLAN: BT fw: %s not found in /usr/standalone/firmware/sweet/\n", name);
		return false;
	}
	printf("SWEET WLAN: BT fw: %s not found, falling back to %s\n", name, fallback);
	if (sweet_a630_fw_get(NULL, fallback, buf, len)) {
		printf("SWEET WLAN: BT fw: loaded %s (%u bytes)\n", fallback, (unsigned)*len);
		return true;
	}
	printf("SWEET WLAN: BT fw: %s not found either\n", fallback);
	return false;
}

/*
 * First command after the NVM. Linux (qca_uart_setup) sends HCI Reset (10 s timeout) right away, with
 * QCA_IBS_DISABLED set so the host ignores IBS entirely during setup (no wake handshake, SLEEP_IND from the
 * controller is only noted). Here: sweetbtnowake=1 (default) does the same; with sweetbtprobe=1 (default)
 * a silent controller is probed further: for the current baud and then 115200, 3200000 and 921600 (the speed
 * the controller may have fallen back to or switched to when the NVM applied) the Reset is tried directly
 * and again after an explicit 0xfd wake handshake, 1.5 s each, with the raw RX bytes (sweetbtraw budget)
 * and the flow control state logged for every step.
 */
static int
wl_bt_post_nvm_reset(uint8_t *rsp, unsigned *rlen)
{
	static const unsigned cand[] = { 0, 115200, 3200000, 921600 };
	unsigned first = wl.baud, div;
	int err = ETIMEDOUT;

	wl_flow_diag("after NVM");
	if (wl.bt_rfr) {
		wl_wr(wl.se, SE_UART_MANUAL_RFR, (1u << 31) | 1u);      /* RFR forced ready */
		printf("SWEET WLAN: BT flow: RFR forced ready (sweetbtrfr=1)\n");
		wl_flow_diag("RFR forced");
	}
	if (!wl.bt_probe) {
		return wl_hci_cmd(0x0c03, NULL, 0, rsp, rlen, 10000);   /* qca_send_reset */
	}
	for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
		unsigned baud = cand[i] ? cand[i] : first;
		if (i > 0 && baud == first) {
			continue;
		}
		if (baud != wl.baud) {
			if (wl_pick_row(baud, &div) < 0 || !wl_baud(baud)) {
				printf("SWEET WLAN: BT probe: cannot run the UART at %u baud, skipped\n", baud);
				continue;
			}
			wl.rxn = 0;
			wl_rx_start();
		}
		for (unsigned wake = 0; wake < 2; wake++) {
			wl.raw_budget = 16;
			wl.rxn = 0;
			wl_flow_diag(wake ? "probe, before wake" : "probe, before reset");
			printf("SWEET WLAN: BT probe: HCI Reset at %u baud, %s at %u ms\n", baud,
			    wake ? "after a 0xfd wake handshake" : "sent directly", wl_ms());
			if (wake) {
				wl.ibs_asleep = true;
				wl_ibs_wake();
			}
			if (!wl_hci_send(0x0c03, NULL, 0)) {
				printf("SWEET WLAN: BT probe: Reset TX failed\n");
				continue;
			}
			err = wl_hci_wait(0x0c03, WL_EVT_CC, rsp, rlen, 1500);
			wl_flow_diag(err ? "probe, no reply" : "probe, reply");
			if (!err) {
				printf("SWEET WLAN: BT probe: Reset answered at %u baud (%s)\n", baud,
				    wake ? "after wake" : "direct");
				return 0;
			}
		}
	}
	return err;
}

/*
 * qca_uart_setup() for QCA_WCN3990 plus hci_qca.c qca_setup(). Order here:
 * rampatch, 10 ms, NVM, HCI Reset, QCA baud change to wl.bt_baud + Read Local Version
 * there, Read BD_ADDR. (sweetbtfast=1: baud change first, as Linux does, so the
 * 223 kB go out at the operating speed instead of 115200.)
 */
static bool
wl_bt_fw(const struct wl_qca_ver *v)
{
	char pname[32], nname[32];
	void *pbuf = NULL, *nbuf = NULL;
	size_t plen = 0, nlen = 0;
	unsigned mode = 0, div = 0;
	uint8_t rsp[48];
	unsigned rlen = 0;
	bool ok = false;
	int err;

	snprintf(pname, sizeof(pname), "crbtfw%02x.tlv", v->rom);
	snprintf(nname, sizeof(nname), v->soc_id == QCA_WCN3991_SOC_ID ? "crnv%02xu.bin" : "crnv%02x.bin", v->rom);
	printf("SWEET WLAN: BT fw: btqca.c names for WCN3990 soc_ver %#010x: qca/%s, qca/%s%s\n", v->soc_ver, pname,
	    nname, (!strcmp(pname, WL_BT_FW_PATCH) && !strcmp(nname, WL_BT_FW_NVM)) ? " (same as the Android files)" :
	    " (differs from the Android files crbtfw21.tlv/crnv21.bin)");
	int oper_code = wl_qca_baud_code(wl.bt_baud);
	if (oper_code < 0 || wl_pick_row(wl.bt_baud, &div) < 0) {
		printf("SWEET WLAN: BT fw: sweetbtbaud=%u has no QCA code or no exact S6 rate: no download\n", wl.bt_baud);
		return false;
	}
	if (!wl_qca_fw_load(pname, WL_BT_FW_PATCH, &pbuf, &plen) || !wl_qca_fw_load(nname, WL_BT_FW_NVM, &nbuf, &nlen)) {
		printf("SWEET WLAN: BT fw: firmware files not available: no download\n");
		goto out;
	}
	/* NVM baud tag: the speed the controller will find itself at after the NVM (Linux: the operating speed) */
	unsigned dl_baud = wl.bt_fast ? wl.bt_baud : 115200;
	if (!wl_qca_patch_check(pbuf, plen, &mode) || !wl_qca_nvm_edit(nbuf, nlen, wl_qca_baud_code(dl_baud))) {
		goto out;
	}
	printf("SWEET WLAN: BT fw: patch version in file %#06x, in controller %#06x\n", le16((uint8_t *)pbuf + 20),
	    v->patch_ver);
	if (wl.bt_fast && !wl_qca_set_baud(wl.bt_baud)) {
		goto out;
	}
	if (!wl_qca_send_tlv("patch", pbuf, plen, mode)) {
		goto out;
	}
	wl_sleep(10);           /* "give the controller some time to get ready to receive the NVM" */
	if (!wl_qca_send_tlv("NVM", nbuf, nlen, 0)) {
		goto out;
	}
	printf("SWEET WLAN: BT fw: waiting %u ms after the NVM (sweetbtnvmdelay; Linux: none)\n", wl.bt_nvmdelay);
	wl_sleep(wl.bt_nvmdelay);
	wl.raw_budget = 40;     /* log the raw RX bytes (with timestamps) around the reset and the wake-up */
	/*
	 * qca_send_reset(): plain HCI Reset, HCI_INIT_TIMEOUT (10 s). Linux has no further delay after the NVM
	 * (only the 10 ms before it). The controller restarts with the patch and may announce itself with an
	 * IBS WAKE_IND first (boot 0124: "00 fd"), which has to be acknowledged before it sends anything.
	 */
	{
		for (unsigned i = 0; i < 20; i++) {     /* up to 200 ms: let a pending WAKE_IND in and answer it */
			wl_rx_poll();
			wl_ibs_service();
			wl_sleep(10);
		}
	}
	err = wl_bt_post_nvm_reset(rsp, &rlen);
	if (err) {
		printf("SWEET WLAN: BT fw: HCI Reset after download: no event (%d)\n", err);
		goto out;
	}
	wl_print_hex("Reset event after download", rsp, rlen);
	wl.bt_nowake = 0;       /* setup's QCA_IBS_DISABLED ends with the reset: from here on the wake handshake applies */
	{
		struct wl_qca_ver nv;
		(void)wl_qca_read_version(&nv, "version after download");
	}
	if (!wl.bt_fast || wl.baud != wl.bt_baud) {
		/* the probe may have found the controller at another speed than the one we set */
		if (wl.baud != wl.bt_baud) {
			printf("SWEET WLAN: BT fw: controller is at %u baud, not %u: changing again\n", wl.baud, wl.bt_baud);
		}
		if (!wl_qca_set_baud(wl.bt_baud)) {
			goto out;
		}
	} else if (!wl_hci_read_local_version("after download")) {
		goto out;
	}
	err = wl_hci_cmd(0x1009, NULL, 0, rsp, &rlen, 1000);        /* Read_BD_ADDR */
	if (err || rsp[0] != 0x0e || rlen < 12 || rsp[5] != 0) {
		printf("SWEET WLAN: BT fw: Read BD_ADDR failed (%d)\n", err);
		goto out;
	}
	printf("SWEET WLAN: BT fw BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x\n", rsp[11], rsp[10], rsp[9], rsp[8],
	    rsp[7], rsp[6]);
	ok = true;
out:
	if (pbuf) {
		sweet_a630_fw_put(pbuf, plen);
	}
	if (nbuf) {
		sweet_a630_fw_put(nbuf, nlen);
	}
	return ok;
}

/* ---------------------------------------------------------------- iOS HCI transport (sweetbt=1) */

#define WL_BD_DEFAULT   { 0x02, 0x00, 0x5e, 0x77, 0xb0, 0x01 }  /* tools/mkadt.py mac-address-bluetooth0 */
#define QCA_EDL_WRITE_BD_ADDR_OPCODE    0xfc14u                 /* btqca.h EDL_WRITE_BD_ADDR_OPCODE */

/* ADT /arm-io/bluetooth local-mac-address (what bluetoothd/BlueTool read), else the synthetic default */
static void
wl_bt_adt_bdaddr(uint8_t out[6])
{
	static const uint8_t def[6] = WL_BD_DEFAULT;
	DTEntry node;
	const void *data = NULL;
	unsigned int size = 0;

	memcpy(out, def, 6);
	if (SecureDTLookupEntry(NULL, "/arm-io/bluetooth", &node) == kSuccess &&
	    SecureDTGetProperty(node, "local-mac-address", &data, &size) == kSuccess && size == 6) {
		memcpy(out, data, 6);
		printf("SWEET BT: ADT /arm-io/bluetooth local-mac-address %02x:%02x:%02x:%02x:%02x:%02x\n", out[0],
		    out[1], out[2], out[3], out[4], out[5]);
	} else {
		printf("SWEET BT: no ADT /arm-io/bluetooth local-mac-address, using %02x:%02x:%02x:%02x:%02x:%02x\n",
		    out[0], out[1], out[2], out[3], out[4], out[5]);
	}
}

/* Read_BD_ADDR into addr (most significant byte first) */
static bool
wl_bt_read_bdaddr(uint8_t addr[6])
{
	uint8_t rsp[48];
	unsigned rlen = 0;
	int err = wl_hci_cmd(0x1009, NULL, 0, rsp, &rlen, 1000);
	if (err || rsp[0] != 0x0e || rlen < 12 || rsp[5] != 0) {
		printf("SWEET BT: Read BD_ADDR failed (%d)\n", err);
		return false;
	}
	for (unsigned i = 0; i < 6; i++) {
		addr[i] = rsp[11 - i];
	}
	return true;
}

/*
 * qca_set_bdaddr() of btqca.c: vendor 0xfc14, baswap()ed: most significant byte first, the
 * answer is a vendor event (or a Command Complete). The ADT value is what userland believes
 * (local-mac-address), so the controller has to report the same one in Read_BD_ADDR.
 */
static void
wl_bt_set_bdaddr(const uint8_t want[6])
{
	uint8_t cur[6], par[6], rsp[48];
	unsigned rlen = 0;
	int err;

	if (!wl_bt_read_bdaddr(cur)) {
		return;
	}
	printf("SWEET BT: controller BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x, wanted %02x:%02x:%02x:%02x:%02x:%02x\n",
	    cur[0], cur[1], cur[2], cur[3], cur[4], cur[5], want[0], want[1], want[2], want[3], want[4], want[5]);
	if (!memcmp(cur, want, 6)) {
		printf("SWEET BT: BD_ADDR already matches\n");
		return;
	}
	for (unsigned i = 0; i < 6; i++) {
		par[i] = want[i];	/* boot 0137: LSB first came back byte-reversed */
	}
	err = wl_hci_cmd(QCA_EDL_WRITE_BD_ADDR_OPCODE, par, 6, rsp, &rlen, 1000);
	if (err) {
		printf("SWEET BT: set BD_ADDR (0xfc14): no event (%d)\n", err);
	} else {
		wl_print_hex("set BD_ADDR (0xfc14) reply", rsp, rlen);
	}
	for (unsigned pass = 0; pass < 2; pass++) {
		if (wl_bt_read_bdaddr(cur) && !memcmp(cur, want, 6)) {
			printf("SWEET BT: BD_ADDR now %02x:%02x:%02x:%02x:%02x:%02x%s\n", cur[0], cur[1], cur[2], cur[3],
			    cur[4], cur[5], pass ? " (after HCI Reset)" : "");
			return;
		}
		if (pass == 0) {
			/* some controllers apply the address on the next reset */
			printf("SWEET BT: BD_ADDR not applied yet (%02x:%02x:%02x:%02x:%02x:%02x): HCI Reset and read again\n",
			    cur[0], cur[1], cur[2], cur[3], cur[4], cur[5]);
			(void)wl_hci_cmd(0x0c03, NULL, 0, rsp, &rlen, 3000);
		}
	}
	printf("SWEET BT: BD_ADDR MISMATCH after 0xfc14: userland will see %02x:%02x:%02x:%02x:%02x:%02x from the ADT "
	    "but the controller reports another; set BT_DEVICE_ADDRESS accordingly\n", want[0], want[1], want[2],
	    want[3], want[4], want[5]);
}

/*
 * RX framing for userland. One byte at a time, from wl_rx_poll() under the UART lock. IBS bytes
 * (0xfc WAKE_ACK, 0xfd WAKE_IND, 0xfe SLEEP_IND) are only valid between packets, as in
 * hci_qca.c; they are acted on here and never reach the socket. Everything else is framed
 * into whole H4 packets (event 04: code, len; ACL 02: handle, len16; SCO 03: handle, len8;
 * ISO 05: handle, len14) and passed on; an unknown type byte is dropped (resync, as the Apple
 * readers do).
 */
static void
wl_xport_feed(uint8_t b)
{
	static const uint8_t hdr[6] = { 0, 3, 4, 3, 2, 4 };    /* header bytes after the type byte, indexed by type: 1 cmd, 2 acl, 3 sco, 4 evt, 5 iso */

	if (wl.xs_st == 0) {
		if (b >= IBS_WAKE_ACK && b <= IBS_SLEEP_IND) {
			if (b == IBS_SLEEP_IND) {
				wl.ibs_asleep = true;
				wl.ibs_sleeps++;
			} else {
				wl.ibs_asleep = false;
				if (b == IBS_WAKE_IND) {
					wl.ibs_ack_pending = true;
				}
			}
			if (wl.ibs_xlog < 24) {
				wl.ibs_xlog++;
				printf("SWEET WLAN: BT IBS: RX %s (%#04x) at %u ms\n", b == IBS_WAKE_ACK ? "WAKE_ACK" :
				    b == IBS_WAKE_IND ? "WAKE_IND" : "SLEEP_IND", b, wl_ms());
			}
			return;
		}
		if (b < 2 || b > 5) {
			/* 0x01 (command) never comes from a controller; anything else is garbage */
			if (wl.xs_garbage++ < 8) {
				printf("SWEET BT: RX: byte %#04x between packets is not an H4 type, dropped\n", b);
			}
			return;
		}
		wl.xs_pkt[0] = b;
		wl.xs_have = 1;
		wl.xs_type = b;
		wl.xs_total = 0;
		wl.xs_st = 1;
		return;
	}
	wl.xs_pkt[wl.xs_have++] = b;
	if (wl.xs_st == 1 && wl.xs_have == 1u + hdr[wl.xs_type]) {
		unsigned pl;
		switch (wl.xs_type) {
		case 4:  pl = wl.xs_pkt[2]; break;
		case 3:  pl = wl.xs_pkt[3]; break;
		case 2:  pl = wl.xs_pkt[3] | (wl.xs_pkt[4] << 8); break;
		default: pl = (wl.xs_pkt[3] | (wl.xs_pkt[4] << 8)) & 0x3fff; break;
		}
		wl.xs_total = wl.xs_have + pl;
		if (wl.xs_total > sizeof(wl.xs_pkt)) {
			if (wl.xs_oversize++ < 8) {
				printf("SWEET BT: RX: %u byte H4 packet (type %u) does not fit, dropped\n", wl.xs_total, wl.xs_type);
			}
			wl.xs_st = 0;
			return;
		}
		wl.xs_st = 2;
	}
	if (wl.xs_st == 2 && wl.xs_have == wl.xs_total) {
		bt_hci_rx_packet(wl.xs_pkt, wl.xs_have);
		wl.xs_st = 0;
	}
}

/* a TX packet from userland (the kctl send path): wake the controller if it sleeps, then transmit */
static bool
wl_xport_tx(const uint8_t *pkt, unsigned len)
{
	bool ok;

	os_atomic_add(&wl.tx_waiters, 1, relaxed);
	lck_mtx_lock(&wl_hw_lock);
	os_atomic_sub(&wl.tx_waiters, 1, relaxed);
	wl_ibs_service();
	wl_ibs_wake();
	ok = wl_tx_buf(pkt, len);
	lck_mtx_unlock(&wl_hw_lock);
	return ok;
}

/* termios speed request: the line stays at the speed the firmware step left it at */
static unsigned
wl_xport_baud(unsigned requested)
{
	(void)requested;
	return wl.baud;
}

static const struct bt_hci_ops wl_xport_ops = { wl_xport_tx, wl_xport_baud };

static void
wl_sleep_us(unsigned us)
{
	uint64_t deadline;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	(void)assert_wait_deadline(&wl.sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
wl_xport_start(void)
{
	uint8_t want[6];

	if (wl.baud != wl.bt_baud) {
		printf("SWEET BT: transport not started: UART is at %u baud, not %u\n", wl.baud, wl.bt_baud);
		return false;
	}
	wl_bt_adt_bdaddr(want);
	memcpy(wl.bdaddr, want, 6);
	if (wl.bt_setaddr) {
		wl_bt_set_bdaddr(want);
	}
	wl.xport = true;
	wl.raw_budget = 0;
	wl.ibs_xlog = 0;
	wl.xs_st = 0;
	wl.rxn = 0;
	wl_rx_stop();
	wl_flow(true);                  /* lossless at 3 Mbaud depends on RFR/CTS */
	wl_rx_start();
	bt_hci_register(&wl_xport_ops, wl.bt_sk, wl.bt_log);
	printf("SWEET BT: transport up: UART %u baud, RX FIFO %u words, ring 64 KiB, IBS %s, BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x\n",
	    wl.baud, wl.rx_depth, wl.bt_ibs ? "in the NVM (handled here)" : "off in the NVM (handled here if it appears)",
	    want[0], want[1], want[2], want[3], want[4], want[5]);
	return true;
}

/*
 * The RX loop, forever on the stage thread. Polled, not interrupt driven (no GENI IRQ plumbing in
 * this tree): hardware flow control keeps it lossless. The FIFO holds rx_depth words; RFR drops at
 * rx_depth - 2 words, so after the poll that last drained the FIFO the controller can send
 * (rx_depth - 2) * 4 bytes before it is held off: about 190 us at 3 Mbaud (10 bits per byte) for
 * a 16-word FIFO. While traffic flows the loop therefore polls every ~30 us; after 200 empty
 * polls it sleeps 300 us per round (first byte of a burst waits at most that, and the FIFO plus
 * RFR absorb it), 2 ms when no client is connected. The ring (64 KiB) only absorbs a slow
 * userland. A line "SWEET BT: UART RX ..." every 10 s shows the measured maximum FIFO fill
 * (max words vs depth) and FIFO error count; a FIFO error would mean the margin was exceeded.
 */
static void
wl_xport_run(void)
{
	unsigned idle = 0, last_ms = wl_ms(), lines = 0;
	uint64_t last_bytes = 0;

	for (;;) {
		bool got;
		uint64_t b0;

		if (os_atomic_load(&wl.tx_waiters, relaxed) > 0) {
			wl_sleep_us(50);        /* let a transmitter take the lock */
		}
		lck_mtx_lock(&wl_hw_lock);
		b0 = wl.xs_bytes;
		wl_rx_poll();
		wl_ibs_service();
		got = wl.xs_bytes != b0;
		lck_mtx_unlock(&wl_hw_lock);
		bt_hci_rx_service();
		idle = got ? 0 : idle + 1;
		if (idle < 200) {
			delay(30);
		} else {
			wl_sleep_us(bt_hci_connected() ? 300 : 2000);
		}
		if (wl_ms() - last_ms >= 10000) {
			last_ms = wl_ms();
			if (lines < 60 && (wl.xs_bytes != last_bytes || wl.xs_fifo_err)) {
				lines++;
				last_bytes = wl.xs_bytes;
				printf("SWEET BT: UART RX %llu B in %llu polls, max burst %u B / %u FIFO words (depth %u), FIFO errors %u, "
				    "garbage %u, IBS: sleeps %u wakes %u (failed %u)\n", wl.xs_bytes, wl.xs_polls, wl.xs_maxburst,
				    wl.xs_maxwords, wl.rx_depth, wl.xs_fifo_err, wl.xs_garbage, wl.ibs_sleeps, wl.xs_ibs_wake,
				    wl.xs_ibs_wake_fail);
				bt_hci_stats_periodic(false);
			}
		}
	}
}

static const struct { const char *res; unsigned mv; } wl_bt_rails[] = {
	{ "ldoa7", 1800 }, { "ldoa17", 1304 }, { "ldoa25", 3300 },
};

static void
wl_bt(void)
{
	uint8_t rsp[48];
	unsigned rlen = 0, n = 0;
	int err;

	wl.rcg_row = -1;
	if (!wl_clocks_on()) {
		return;
	}
	if (!wl_gpll0_check() || !wl_rcg_save()) {
		goto out_clocks;
	}
	/* pins first (Linux order: pinctrl default state, then the UART probes) */
	if (!wl_pins_uart()) {
		printf("SWEET WLAN: UART pin mux did not read back: stop\n");
		goto out_restore;
	}
	wl_dump_gpio();
	if (!wl_uart_open()) {
		goto out_restore;
	}
	wl_baud_plan();
	for (n = 0; n < sizeof(wl_bt_rails) / sizeof(wl_bt_rails[0]); n++) {
		err = sweet_rpmh_vreg_set(wl_bt_rails[n].res, wl_bt_rails[n].mv, true);
		printf("SWEET WLAN: rail %s %u mV -> %d\n", wl_bt_rails[n].res, wl_bt_rails[n].mv, err);
		if (err) {
			goto out_restore;
		}
		wl_sleep(2);
	}
	wl_sleep(10);
	/* qca_regulator_init(): 2400 baud power-off pulse, then 115200 baud power-on pulse */
	if (!wl_baud(2400)) {
		goto out_restore;
	}
	wl_power_pulse(false, 2400);
	if (!wl_baud(115200)) {
		goto out_restore;
	}
	wl_power_pulse(true, 115200);
	wl_flow(true);
	wl_rx_poll();
	printf("SWEET WLAN: after power-on pulse: %u stray RX bytes\n", wl.rxn);
	wl.rxn = 0;

	err = wl_hci_cmd(0x0c03, NULL, 0, rsp, &rlen, 1000);        /* HCI_Reset */
	if (err) {
		printf("SWEET WLAN: HCI Reset: no event (%d)\n", err);
	} else {
		wl_print_hex("Reset event", rsp, rlen);
	}
	err = wl_hci_cmd(0x1001, NULL, 0, rsp, &rlen, 1000);        /* Read_Local_Version_Information */
	if (err) {
		printf("SWEET WLAN: HCI Read Local Version: no event (%d)\n", err);
	} else {
		wl_print_hex("Read Local Version", rsp, rlen);
	}
	{
		struct wl_qca_ver qv;
		if (wl_qca_read_version(&qv, "patch version (product/patch/rom/soc follow the header)")) {
			if (wl.bt_fw) {
				bool fwok = wl_bt_fw(&qv);
				printf("SWEET WLAN: BT fw %s\n", fwok ? "setup complete (patch + NVM downloaded, controller up at the "
				    "operating baud)" : "setup FAILED or skipped (see above)");
				if (wl.bt_hci) {
					/* sweetbt=1: keep the chip, the UART clocks and the pins; the loop never returns */
					if (fwok && wl_xport_start()) {
						wl_xport_run();
					}
					printf("SWEET BT: transport not started (see above): normal shutdown of the stage\n");
				}
			} else {
				printf("SWEET WLAN: BT fw: sweetbtfw=0, no download\n");
			}
		}
	}
	/*
	 * hci_qca qca_power_off(): 2400 baud power-off pulse (the rails are NOT voted off, see below).
	 * Only with sweetbtpoweroff=1; by default the controller stays powered (and keeps its firmware)
	 * so it can be used later.
	 */
	wl_rx_stop();
	if (wl.bt_poweroff) {
		if (wl_baud(2400)) {
			wl_power_pulse(false, 2400);
			printf("SWEET WLAN: BT power-off pulse sent (sweetbtpoweroff=1)\n");
		}
	} else {
		printf("SWEET WLAN: BT controller left powered (no power-off pulse; sweetbtpoweroff=1 sends it)\n");
	}
out_restore:
	/*
	 * The rails are never voted off by this stage. An APPS-DRV RPMh "off" vote also
	 * drops any "on" vote ABL placed through this DRV: boot 0116hw panicked right
	 * after voting ldoa7 (1.8 V) off, so something else on the board needs it
	 * (0117 made keep=1 the default; 0118 removes the off path and sweetwlankeep).
	 */
	printf("SWEET WLAN: rails left on (%u of %u voted by this stage)\n", n,
	    (unsigned)(sizeof(wl_bt_rails) / sizeof(wl_bt_rails[0])));
	wl_rx_stop();
	wl_se_clk_restore();
	wl_rcg_restore();
	wl_pins_restore();
out_clocks:
	wl_clocks_off();
	printf("SWEET WLAN: bluetooth stage done\n");
}

/* ---------------------------------------------------------------- thread */

static void
wl_thread(void *arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	printf("SWEET WLAN: stage %u starts in %u s\n", wl.stage, wl.delay_s);
	wl_sleep(wl.delay_s * 1000u);
	if (!wl_map()) {
		printf("SWEET WLAN: MMIO mapping failed\n");
		goto out;
	}
	wl_probe();
	if (wl.stage == 2) {
		wl_bt();
	} else if (wl.stage == 3) {
		wl_inventory();
	} else if (wl.stage == 4 || wl.stage == 5) {
		wl_mss();
	}
out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
beryllium_wlan_init(void)
{
	unsigned stage = 0, delay_s = 90;
	thread_t thread;

	if (wl.started || !sweet_board_beryllium()) {
		return;
	}
	(void)PE_parse_boot_argn("sweetwlan", &stage, sizeof(stage));
	if (stage == 0) {
		return;                 /* off by default: no log line, no mapping */
	}
	(void)PE_parse_boot_argn("sweetwlandelay", &delay_s, sizeof(delay_s));
	/* Bluetooth firmware (stage 2): sweetbtfw=1 (default) downloads rampatch + NVM when the files exist */
	wl.bt_fw = 1;
	wl.bt_baud = 3000000;           /* 3200000 is the dtsi max-speed and also has an exact S6 rate */
	(void)PE_parse_boot_argn("sweetbtfw", &wl.bt_fw, sizeof(wl.bt_fw));
	(void)PE_parse_boot_argn("sweetbtbaud", &wl.bt_baud, sizeof(wl.bt_baud));
	(void)PE_parse_boot_argn("sweetbtfast", &wl.bt_fast, sizeof(wl.bt_fast));       /* 1: baud change before the download */
	(void)PE_parse_boot_argn("sweetbtibs", &wl.bt_ibs, sizeof(wl.bt_ibs));          /* 1: Linux NVM IBS/deep-sleep bits */
	(void)PE_parse_boot_argn("sweetbtpoweroff", &wl.bt_poweroff, sizeof(wl.bt_poweroff));
	wl.bt_setaddr = 1;              /* sweetbt=1: program the ADT local-mac-address with 0xfc14 */
	wl.bt_log = 64;                 /* sweetbt=1: HCI packet trace lines */
	(void)PE_parse_boot_argn("sweetbt", &wl.bt_hci, sizeof(wl.bt_hci));             /* 1: keep the controller, serve com.apple.uart.bluetooth */
	(void)PE_parse_boot_argn("sweetbtsk", &wl.bt_sk, sizeof(wl.bt_sk));             /* 1: also register com.apple.uart.sk.bluetooth */
	(void)PE_parse_boot_argn("sweetbtlog", &wl.bt_log, sizeof(wl.bt_log));
	(void)PE_parse_boot_argn("sweetbtaddr", &wl.bt_setaddr, sizeof(wl.bt_setaddr));
	if (wl.bt_hci && stage != 2) {
		printf("SWEET BT: sweetbt=1 needs sweetwlan=2 (the BT stage): ignored\n");
		wl.bt_hci = 0;
	}
	wl.bt_nvmdelay = 10;            /* ms after the NVM; Linux: 0 (10 ms only between patch and NVM) */
	wl.bt_probe = 1;                /* silent after the NVM: try 115200/3200000/921600, with and without wake */
	wl.bt_nowake = 1;               /* Linux QCA_IBS_DISABLED during setup: no 0xfd wake before commands */
	(void)PE_parse_boot_argn("sweetbtnvmdelay", &wl.bt_nvmdelay, sizeof(wl.bt_nvmdelay));
	(void)PE_parse_boot_argn("sweetbtprobe", &wl.bt_probe, sizeof(wl.bt_probe));
	(void)PE_parse_boot_argn("sweetbtnowake", &wl.bt_nowake, sizeof(wl.bt_nowake));
	(void)PE_parse_boot_argn("sweetbtrfr", &wl.bt_rfr, sizeof(wl.bt_rfr));          /* 1: force RFR ready after the NVM */
	(void)PE_parse_boot_argn("sweetbtnoflow", &wl.bt_noflow, sizeof(wl.bt_noflow)); /* 1: ignore CTS (no hw flow control) */
	wl.started = true;
	wl.stage = stage;
	wl.service = stage == 5;
	wl.delay_s = delay_s;
	if (kernel_thread_start(wl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("SWEET WLAN: kernel_thread_start failed\n");
	}
}

#endif /* !WLAN_HOST_TEST */
#endif /* WLAN_HOST_TEST || ARM64_BOARD_CONFIG_SWEET */
