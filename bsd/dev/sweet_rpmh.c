/*
 * SWEET PM6150L L11C bring-up; see report.md for DT and source evidence.
 * Sole XNU apps-DRV owner, called from thread context with deep idle disabled.
 * No sleep/wake programming, SPMI writes, GIC handler, or timeout recovery.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include "sweet_board.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
int sweet_rpmh_vreg_enable(const char *res, unsigned mv);
int sweet_rpmh_vreg_set(const char *res, unsigned mv, bool enable);
int sweet_rpmh_arc_vote(const char *res, bool max);
int sweet_rpmh_rfclk_enable(const char *res);

/* Live downstream DT has two positional reg entries, no reg-names. */
#define RH_RSC_PA       0x18220000u
#define RH_TCS_PA       0x18220d00u
/*
 * Poco F1 (SDM845): apps_rsc drv-2 (mainline sdm845.dtsi and the live DT notes:
 * reg 0x179e0000, qcom,tcs-offset 0xd00, ACTIVE 2 / SLEEP 3 / WAKE 3 / CONTROL 1)
 * and the cmd-db reserved-memory node 0x85fe0000+0x20000. There is no IMEM
 * locator to read here: the address is the fixed carve-out.
 */
#define RH_BE_RSC_PA    0x179e0000u
#define RH_BE_TCS_PA    0x179e0d00u
#define RH_BE_DB_PA     0x85fe0000u
#define RH_BE_DB_SIZE   0x20000u
#define RH_TCS_SIZE     0x3000u
#define RH_DICT_PA      0x0c3f000cu
#define RH_DRV          2u
#define RH_ACTIVE_N     2u       /* DT order: ACTIVE 2, SLEEP 3, WAKE 3 */
#define RH_NORMAL_N     8u       /* hidden CONTROL TCS is not in this bank */
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_ARC          3u
#define RH_VRM          4u
#define RH_ARC_LEVELS   16u      /* RPMH_ARC_MAX_LEVELS */
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_dict, rh_db;
static bool rh_be;
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static unsigned rh_lock;
static bool rh_poisoned;

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		delay(1);
	}
	printf("SWEET RPMH: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int
rh_map(void)
{
	rh_be = sweet_board_beryllium();
	if (!rh_rsc) {
		rh_rsc = ml_io_map(rh_be ? RH_BE_RSC_PA : RH_RSC_PA, 0x100);
	}
	if (!rh_tcs) {
		rh_tcs = ml_io_map(rh_be ? RH_BE_TCS_PA : RH_TCS_PA, RH_TCS_SIZE);
	}
	if (!rh_dict && !rh_be) {
		rh_dict = ml_io_map(RH_DICT_PA, 8);
	}
	if (!rh_rsc || !rh_tcs || (!rh_dict && !rh_be)) {
		printf("SWEET RPMH: RSC/locator mapping failed\n");
		return ENOMEM;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * RH_DRV)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("SWEET RPMH: rsc=%#x tcs=%#x DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u\n",
	    rh_be ? RH_BE_RSC_PA : RH_RSC_PA, rh_be ? RH_BE_TCS_PA : RH_TCS_PA, RH_DRV, id, solver,
	    config, count, rh_ncpt);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < RH_NORMAL_N ||
	    count > RH_TCS_SIZE / RH_TCS_STRIDE || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("SWEET RPMH: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		uint32_t pa = rh_be ? RH_BE_DB_PA : rh_read(rh_dict, 0);
		uint32_t size = rh_be ? RH_BE_DB_SIZE : rh_read(rh_dict, 4);
		printf("SWEET RPMH: cmd-db locator=%#x pa=%#x size=%#x\n", rh_be ? 0u : RH_DICT_PA, pa, size);
		/* Firmware supplies the reserved RAM address; never scan physical RAM. */
		if (pa < 0x80000000u || (pa & 3u) || (size & 3u) ||
		    size < RH_DB_HEADER || size > RH_DB_MAX ||
		    (uint64_t)pa + size > 0x100000000ULL) {
			printf("SWEET RPMH: invalid cmd-db locator\n");
			return EINVAL;
		}
		rh_db = ml_io_map(pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("SWEET RPMH: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("SWEET RPMH: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	return 0;
}

/* want = RH_VRM or RH_ARC; aux/aux_len (optional) return the entry's aux data window */
static int
rh_lookup_slave(const char *res, unsigned want, uint32_t *address, uint32_t *aux_out, uint32_t *aux_len)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("SWEET RPMH: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			if (slave != want || (addr >> 16) != want || (addr & 15u) ||
			    !rh_range(aux + rh_db16(e + 22), rh_db16(e + 20))) {
				printf("SWEET RPMH: invalid %s entry for %s\n", want == RH_ARC ? "ARC" : "VRM", res);
				return EINVAL;
			}
			*address = addr;
			if (aux_out) {
				*aux_out = aux + rh_db16(e + 22);
			}
			if (aux_len) {
				*aux_len = rh_db16(e + 20);
			}
			++matches;
			printf("SWEET RPMH: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches != 1) {
		printf("SWEET RPMH: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

static int
rh_lookup(const char *res, uint32_t *address)
{
	return rh_lookup_slave(res, RH_VRM, address, NULL, NULL);
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * RH_TCS_STRIDE;
	/* Idle alone is insufficient: a sleep/wake payload can be armed and idle. */
	return rh_read(rh_tcs, b + RH_STATUS) != 0 &&
	    rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu &&
	    rh_read(rh_tcs, b + RH_CONTROL) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

/* Up to 3 commands (addresses absolute) in one ACTIVE AMC request, each with a write-ack. */
static int
rh_cmds(const uint32_t *addrs, const uint32_t *vals, unsigned ncmd)
{
	if (ncmd == 0 || ncmd > 3) {
		return EINVAL;
	}
	uint32_t address = addrs[0] & ~15u;
	int chosen = -1;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		printf("SWEET RPMH: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if ((enabled & (1u << c)) &&
			    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) {
				printf("SWEET RPMH: conflicting inherited L11C request in TCS%u\n", t);
				return EBUSY;
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("SWEET RPMH: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	const uint32_t cmdmask = (1u << ncmd) - 1u;
	printf("SWEET RPMH: TCS%u ACTIVE %u command(s) at %#x irq-enable=%#x\n", t, ncmd, address, irq_en);
	for (unsigned c = 0; c < ncmd; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, addrs[c]) ||
		    !rh_sync(cmd + RH_DATA, vals[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, cmdmask) || !rh_sync(b + RH_ENABLE, cmdmask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < ncmd; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		/* A fresh IRQ or observed execution transition excludes stale CMD_STATUS. */
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	printf("SWEET RPMH: TCS%u done=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("SWEET RPMH: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	printf("SWEET RPMH: ACTIVE vote complete (rail voltage requires hardware verification)\n");
	return 0;
}

/* VRM: enable=false sends a single ENABLE=0 command (voltage and mode stay as they were). */
static int
rh_send(uint32_t address, unsigned mv, bool enable)
{
	/* HPM (raw 7) is supported by this PMIC5 LDO; enable comes last. */
	const uint32_t on_addr[3] = { address + 0, address + 8, address + 4 };
	const uint32_t on_val[3] = { mv, 7, 1 };
	const uint32_t off_addr[1] = { address + 4 };
	const uint32_t off_val[1] = { 0 };
	printf("SWEET RPMH: VRM %#x %u mV mode=7 enable=%d\n", address, mv, enable);
	return enable ? rh_cmds(on_addr, on_val, 3) : rh_cmds(off_addr, off_val, 1);
}

/*
 * Poco F1 WCN3990 rails (mainline sdm845-xiaomi-beryllium-common.dtsi):
 * l5a 0.8 V (cx/mx), l7a 1.8 V (xo), l17a 1.304 V (rfa), l23a 3.3 V (ch1),
 * l25a 3.3 V (ch0). s4a 1.8 V is a fixed always-on rail: never voted here.
 * An allow-list on purpose: the PMIC4 LDO policy (HPM mode 7) must not be
 * applied to arbitrary cmd-db resources.
 *
 * Sweet (Redmi Note 10 Pro, SM7150) WCN3990 rails:
 * ldoa9 624..760 mV (cx), ldoc1 1616..1984 mV (rfa), ldoc2 1200..1352 mV (rfa),
 * ldoc10 3200..3312 mV (rfa). ldoc11 NOT used for WLAN on SM7150.
 */
static const struct { const char *res; unsigned lo, hi; } rh_wcn_rails[] = {
	/* Beryllium (Poco F1) */
	{ "ldoa5", 800, 800 }, { "ldoa7", 1800, 1800 }, { "ldoa17", 1304, 1304 },
	{ "ldoa23", 3300, 3312 }, { "ldoa25", 3300, 3312 },
	/* Sweet (Redmi Note 10 Pro) */
	{ "ldoa9", 624, 760 }, { "ldoc1", 1616, 1984 }, { "ldoc2", 1200, 1352 },
	{ "ldoc10", 3200, 3312 },
};

/*
 * WCN3990 reference clock (beryllium &wifi clocks = <&rpmhcc RPMH_RF_CLK2>, "cxo_ref_clk_pin"): clk-rpmh.c
 * DEFINE_CLK_RPMH_VRM(rf_clk2, _a, "rfclka2", 1) votes value 1 at the cmd-db address + CLK_RPMH_VRM_EN_OFFSET (4).
 * Active-set vote only, like the rail votes; never voted off. Only "rfclka2" is accepted.
 */
int
sweet_rpmh_rfclk_enable(const char *res)
{
	if (!sweet_board_beryllium() && !sweet_board_sweet() || !res || strcmp(res, "rfclka2")) {
		printf("SWEET RPMH: %s is not an allowed RF clock\n", res ? res : "(null)");
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("SWEET RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		const uint32_t a[1] = { address + 4 }, v[1] = { 1 };
		printf("SWEET RPMH: RF clock %s enable at %#x\n", res, address + 4);
		error = rh_cmds(a, v, 1);
	}
out:
	if (error) {
		printf("SWEET RPMH: RF clock %s enable failed errno=%d\n", res, error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* Read-only: RSC geometry check, cmd-db lookup, no TCS access. */
int
sweet_rpmh_lookup(const char *res, uint32_t *address)
{
	int error = EBUSY;
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return error;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, address);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int
sweet_rpmh_vreg_set(const char *res, unsigned mv, bool enable)
{
	unsigned i;
	if (!sweet_board_beryllium() && !sweet_board_sweet() || !res) {
		return EINVAL;
	}
	for (i = 0; i < sizeof(rh_wcn_rails) / sizeof(rh_wcn_rails[0]); ++i) {
		if (!strcmp(res, rh_wcn_rails[i].res) &&
		    mv >= rh_wcn_rails[i].lo && mv <= rh_wcn_rails[i].hi) {
			break;
		}
	}
	if (i == sizeof(rh_wcn_rails) / sizeof(rh_wcn_rails[0])) {
		printf("SWEET RPMH: %s %u mV is not an allowed WCN3990 rail\n", res, mv);
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("SWEET RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		error = rh_send(address, mv, enable);
	}
out:
	if (error) {
		printf("SWEET RPMH: %s %s failed errno=%d\n", res, enable ? "enable" : "disable", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int
sweet_rpmh_vreg_enable(const char *res, unsigned mv)
{
	/* Board-specific helper: do not apply PMIC5-LDO policy to arbitrary resources. */
	if (!res || strcmp(res, "ldoc11") || mv < 2950 || mv > 3400) {
		printf("SWEET RPMH: expected ldoc11 and 2950..3400 mV\n");
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("SWEET RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		error = rh_send(address, mv, true);
	}
out:
	if (error) {
		printf("SWEET RPMH: enable failed errno=%d\n", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * ARC power-domain level vote for the modem boot (docs/WIFI_IOS26.md, P3): the
 * three domains the MSS needs (Linux sdm845 mss power-domains cx/mx/mss). max=true
 * votes the highest hlvl of the cmd-db level map, as Linux's
 * dev_pm_genpd_set_performance_state(pd, INT_MAX) for proxy votes does; max=false
 * votes hlvl 0 (off). Active set only, like the VRM votes above.
 */
int
sweet_rpmh_arc_vote(const char *res, bool max)
{
	static const char *const allowed[] = { "cx.lvl", "mx.lvl", "mss.lvl" };
	unsigned i;
	if (!sweet_board_beryllium() && !sweet_board_sweet() || !res) {
		return EINVAL;
	}
	for (i = 0; i < sizeof(allowed) / sizeof(allowed[0]); ++i) {
		if (!strcmp(res, allowed[i])) {
			break;
		}
	}
	if (i == sizeof(allowed) / sizeof(allowed[0])) {
		printf("SWEET RPMH: %s is not an allowed ARC resource\n", res);
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0, aux = 0, aux_len = 0;
	if (rh_poisoned) {
		printf("SWEET RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup_slave(res, RH_ARC, &address, &aux, &aux_len);
	}
	if (!error) {
		unsigned count = aux_len / 2;
		uint16_t vl[RH_ARC_LEVELS];
		if (count == 0 || count > RH_ARC_LEVELS) {
			printf("SWEET RPMH: %s level map has %u entries\n", res, count);
			error = EINVAL;
			goto out;
		}
		for (unsigned k = 0; k < count; ++k) {
			vl[k] = (uint16_t)rh_db16(aux + 2 * k);
			if (k > 0 && vl[k] == 0) {      /* zero padding ends the map */
				count = k;
				break;
			}
		}
		/*
		 * Never an off vote for cx/mx: an apps-DRV vote replaces ABL's vote through this DRV, and
		 * CX/MX feed the display, UFS and memory (Linux clamps to the top level before sync_state;
		 * an ldoa7 off vote panicked boot 0116hw). Only mss.lvl, which nothing else on the AP uses,
		 * is voted back to 0.
		 */
		if (!max && strcmp(res, "mss.lvl")) {
			printf("SWEET RPMH: %s off vote refused (kept at the top level)\n", res);
			error = 0;
			goto out;
		}
		uint32_t hlvl = max ? count - 1 : 0;
		printf("SWEET RPMH: %s ARC %#x: %u levels, vote hlvl %u (vlvl %u)\n", res, address, count, hlvl,
		    vl[hlvl]);
		error = rh_cmds(&address, &hlvl, 1);
	}
out:
	if (error) {
		printf("SWEET RPMH: %s ARC vote failed errno=%d\n", res, error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
