/*
 * SWEET: Wi-Fi interface stand-in for iOS 26 wifid (boot-arg sweet80211=N, off by default).
 *
 * iOS 26 has no IO80211Family kext: Apple's Wi-Fi driver is a DriverKit extension, and the
 * IO80211 framework in user space reaches it through a DriverKit user client. When the matched
 * service has no user client (IOServiceOpen fails), the framework falls back to the classic
 * path (docs/WIFI_IOS26.md 1.3), which needs only:
 *   - a BSD interface that getifaddrs lists and SIOCGIFMEDIA reports as IFM_IEEE80211
 *     (or SIOCGIFTYPE as Ethernet / Wi-Fi subfamily),
 *   - an IOKit entry with IOInterfaceName = that interface and
 *     IO80211InterfaceRole = "Infrastructure" (iokit/Kernel/arm/SweetNetwork.cpp),
 *   - SIOCGA80211 / SIOCSA80211 ioctls carrying struct apple80211req,
 *   - kernel events {KEV_VENDOR_APPLE, KEV_IEEE80211_CLASS, subclass 1}, payload =
 *     interface name (IFNAMSIZ) + event data.
 * xnu's ifioctl hands any unknown socket ioctl whose buffer starts with an interface name to
 * that interface's if_ioctl, so the ioctls arrive in sweet80211_if_ioctl below.
 *
 * Stage 1 (sweet80211=1) has a null backend: the radio "powers on", a scan finds nothing,
 * transmitted packets are dropped. Stage 2 (sweet80211=2) adds one synthetic open network,
 * "Bergamota-test" on channel 6, to every scan (joining it fails: no radio). Every ioctl type is logged once per direction
 * ("SWEET 80211: get type 12 (len 1316) -> 0"), so a boot shows what wifid asks for. The
 * WCN3990 backend (docs/WIFI_BT_PLAN.md) plugs in behind sweet80211_power/scan later.
 *
 * Stage 3 (sweet80211=3, docs/WIFI_IOS26_PHASE2.md WL2) is that backend for scans: SCAN_REQ asks the WLAN
 * service (beryllium_wlan.c, sweetwlan=5) for a passive scan, SCAN_DONE is posted when the firmware reports
 * it complete (sweet80211_scan_done), and SCAN_RESULT walks the service's BSS cache (sweet_wlan.h). Before
 * the service is up (the first ~90 s after boot) a scan completes at once with no networks.
 *
 * Types and events are the IO80211 framework's own numbering (IO80211.framework 1565.3,
 * iOS 26.6.2). Struct layouts are the classic Apple80211 ones (versioned, version 1); a
 * reply never writes more than the caller's req_len and zero-fills the rest of it.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sockio.h>
#include <sys/kern_event.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/ether_if_module.h>
#include <net/kpi_interface.h>
#include <net/if_media.h>
#include <net/bpf.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include "sweet_board.h"
#include "sweet_wlan.h"

void sweet80211_init(void);

/* iokit/Kernel/arm/SweetNetwork.cpp */
extern int sweet_net_publish_wlan(const char *bsd_name, const char *prefix, unsigned unit,
    const uint8_t *mac);

/* struct apple80211req as user space passes it (64-bit processes only on iOS 26) */
struct sweet80211_req {
	char            ifname[IFNAMSIZ];
	uint32_t        type;
	int32_t         val;
	uint32_t        len;
	uint32_t        pad;
	user64_addr_t   data;
};
static_assert(sizeof(struct sweet80211_req) == 40, "apple80211req is 40 bytes");

#define SIOCSA80211     _IOW('i', 200, struct sweet80211_req)   /* 0x802869c8 */
#define SIOCGA80211     _IOWR('i', 201, struct sweet80211_req)  /* 0xc02869c9 */

/* APPLE80211_IOC_* (IO80211.framework name table index) */
#define IOC_SSID                1
#define IOC_CHANNEL             4
#define IOC_TXPOWER             7
#define IOC_RATE                8
#define IOC_BSSID               9
#define IOC_SCAN_REQ            10
#define IOC_SCAN_RESULT         11
#define IOC_CARD_CAPABILITIES   12
#define IOC_STATE               13
#define IOC_PHY_MODE            14
#define IOC_OP_MODE             15
#define IOC_RSSI                16
#define IOC_NOISE               17
#define IOC_POWER               19
#define IOC_AUTH_TYPE           2
#define IOC_ASSOCIATE           20
#define IOC_ASSOCIATE_RESULT    21
#define IOC_DISASSOCIATE        22
#define IOC_CURRENT_NETWORK     103
#define IOC_SUPPORTED_CHANNELS  27
#define IOC_LOCALE              28
#define IOC_DRIVER_VERSION      43
#define IOC_HARDWARE_VERSION    44
#define IOC_COUNTRY_CODE        51
#define IOC_SCAN_REQ_MULTIPLE   86
#define IOC_HW_SUPPORTED_CHANNELS 254  /* real index table: gaps at 0, 114, 353 */
#define IOC_MAX                 640

/* APPLE80211_M_* event codes */
#define M_POWER_CHANGED         1
#define M_SSID_CHANGED          2
#define M_BSSID_CHANGED         3
#define M_LINK_CHANGED          4
#define M_ASSOC_DONE            9
#define M_SCAN_DONE             10
#define M_RSN_HANDSHAKE_DONE    20
#define M_DEAUTH_RECEIVED       34
#define KEV_APPLE80211_EVENT_SUBCLASS   1

/* channel flags and modes (apple80211_var.h) */
#define C_FLAG_20MHZ    0x2
#define C_FLAG_2GHZ     0x8
#define C_FLAG_5GHZ     0x10
#define C_FLAG_ACTIVE   0x80
#define PHY_11A         0x2
#define PHY_11B         0x4
#define PHY_11G         0x8
#define PHY_11N         0x10
#define PHY_11AC        0x80
#define OPMODE_STA      0x1
#define LOCALE_ETSI     2

#define S80211_MAX_REPLY        (64 * 1024)

static struct {
	int             stage;
	ifnet_t         ifp;
	uint8_t         mac[ETHER_ADDR_LEN];
	uint32_t        power;          /* 0 off, 1 on */
	uint32_t        country_set;
	char            country[3];
	thread_call_t   scan_done;
	uint32_t        scan_next;      /* sweet80211=2: index of the next synthetic result */
	volatile SInt32 logged;         /* log lines used (budget 512) */
	uint8_t         seen_get[IOC_MAX / 8];
	uint8_t         seen_set[IOC_MAX / 8];
	volatile int    link;           /* sweet80211=3: associated (sweet80211_link) */
	uint32_t        auth_upper;     /* of the last ASSOCIATE */
	uint64_t        tx_frames, tx_drops, rx_frames, rx_drops;
} s8;

static void
s8_log_once(bool set, uint32_t type, uint32_t len, int err)
{
	uint8_t *seen = set ? s8.seen_set : s8.seen_get;
	if (type < IOC_MAX) {
		uint8_t bit = (uint8_t)(1u << (type & 7));
		if (seen[type >> 3] & bit) {
			return;
		}
		seen[type >> 3] |= bit;
	}
	if (OSIncrementAtomic(&s8.logged) < 512) {
		printf("SWEET 80211: %s type %u (len %u) -> %d\n", set ? "set" : "get", type, len, err);
	}
}

static void
s8_post_event(uint32_t code, const void *data, uint32_t len)
{
	struct kev_msg ev;
	char ifname[IFNAMSIZ] = "en0";

	bzero(&ev, sizeof(ev));
	ev.vendor_code = KEV_VENDOR_APPLE;
	ev.kev_class = KEV_IEEE80211_CLASS;
	ev.kev_subclass = KEV_APPLE80211_EVENT_SUBCLASS;
	ev.event_code = code;
	ev.dv[0].data_ptr = ifname;
	ev.dv[0].data_length = IFNAMSIZ;
	if (len != 0) {
		ev.dv[1].data_ptr = __DECONST(void *, data);
		ev.dv[1].data_length = len;
	}
	int err = kev_post_msg(&ev);
	if (OSIncrementAtomic(&s8.logged) < 512) {
		printf("SWEET 80211: event %u (%u bytes) -> %d\n", code, len, err);
	}
}

static void
s8_scan_done(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	s8_post_event(M_SCAN_DONE, NULL, 0);
}

/* Copy out a reply: at most req_len bytes, the rest of req_len zero-filled. */
static int
s8_reply(struct sweet80211_req *req, const void *buf, uint32_t n)
{
	if (req->data == 0 || req->len == 0) {
		return 0;
	}
	if (req->len > S80211_MAX_REPLY) {
		return EINVAL;
	}
	uint8_t *tmp = kalloc_data(req->len, Z_WAITOK | Z_ZERO);
	if (tmp == NULL) {
		return ENOMEM;
	}
	memcpy(tmp, buf, MIN(n, req->len));
	int err = copyout(tmp, (user_addr_t)req->data, req->len);
	kfree_data(tmp, req->len);
	return err;
}

/* {u32 version; u32 value} replies, with the value also in req_val */
static int
s8_reply_u32(struct sweet80211_req *req, uint32_t value)
{
	uint32_t d[2] = { 1, value };
	req->val = (int32_t)value;
	return s8_reply(req, d, sizeof(d));
}

static int
s8_reply_string(struct sweet80211_req *req, const char *s)
{
	struct {
		uint32_t version;
		uint16_t len;
		char     str[256];
	} __attribute__((packed)) d;
	bzero(&d, sizeof(d));
	d.version = 1;
	d.len = (uint16_t)strlcpy(d.str, s, sizeof(d.str));
	return s8_reply(req, &d, sizeof(d));
}

/*
 * Scan result as IO80211 1565.3 reads it (_addScanResultToList; Apple80211Scan gets type 11
 * into a 2272-byte buffer until EIO): the classic apple80211_scan_result layout.
 */
struct s8_scan_result {
	uint32_t version;               /* 0: 1 */
	uint32_t ch_version;            /* 4 */
	uint32_t ch_channel;            /* 8 */
	uint32_t ch_flags;              /* 12: C_FLAG_* */
	int16_t  unk;                   /* 16: nonzero = noise and snr valid */
	int16_t  noise;                 /* 18 */
	int16_t  snr;                   /* 20 */
	int16_t  rssi;                  /* 22 */
	uint16_t beacon_int;            /* 24 */
	uint16_t cap;                   /* 26: bit 0 ESS, 0x10 privacy */
	uint8_t  bssid[6];              /* 28 */
	uint8_t  nrates;                /* 34 */
	uint8_t  pad0;
	uint32_t rates[15];             /* 36: Mb/s */
	uint8_t  ssid_len;              /* 96 */
	uint8_t  ssid[32];              /* 97 */
	uint8_t  pad1[3];
	uint32_t age;                   /* 132 */
	uint16_t flags;                 /* 136 */
	uint16_t ie_len;                /* 138 */
	uint8_t  ie[2048];              /* 140 */
} __attribute__((packed));
static_assert(__builtin_offsetof(struct s8_scan_result, ssid_len) == 96, "scan result layout");
static_assert(__builtin_offsetof(struct s8_scan_result, ie_len) == 138, "scan result layout");

/* sweet80211=2: one synthetic open network per scan, to exercise wifid's scan path and Settings */
static int
s8_fake_result(struct sweet80211_req *req)
{
	static const char ssid[] = "Bergamota-test";
	static const uint8_t rates[] = { 1, 2, 5, 6, 9, 11, 12, 18, 24, 36, 48, 54 };
	struct s8_scan_result *r;
	int err;

	if (s8.scan_next != 0) {
		return EIO;
	}
	r = kalloc_data(sizeof(*r), Z_WAITOK | Z_ZERO);
	if (r == NULL) {
		return ENOMEM;
	}
	r->version = 1;
	r->ch_version = 1;
	r->ch_channel = 6;
	r->ch_flags = C_FLAG_2GHZ | C_FLAG_20MHZ | C_FLAG_ACTIVE;
	r->unk = 1;
	r->noise = -92;
	r->snr = 40;
	r->rssi = -52;
	r->beacon_int = 100;
	r->cap = 0x0001;                /* ESS, open */
	memcpy(r->bssid, (const uint8_t[]){ 0x02, 0x00, 0x5e, 0x77, 0xe0, 0xaa }, 6);
	r->nrates = sizeof(rates);
	for (unsigned i = 0; i < sizeof(rates); i++) {
		r->rates[i] = rates[i];
	}
	r->ssid_len = sizeof(ssid) - 1;
	memcpy(r->ssid, ssid, sizeof(ssid) - 1);
	/* IEs: SSID, supported rates (500 kb/s units, basic bit on 1/2/5.5/11), DS parameter set */
	uint8_t *ie = r->ie;
	*ie++ = 0;
	*ie++ = sizeof(ssid) - 1;
	memcpy(ie, ssid, sizeof(ssid) - 1);
	ie += sizeof(ssid) - 1;
	static const uint8_t supp[] = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
	memcpy(ie, supp, sizeof(supp));
	ie += sizeof(supp);
	*ie++ = 3;
	*ie++ = 1;
	*ie++ = 6;
	r->ie_len = (uint16_t)(ie - r->ie);
	s8.scan_next++;
	err = s8_reply(req, r, sizeof(*r));
	kfree_data(r, sizeof(*r));
	return err;
}

/* one BSS of the WLAN service's cache in the scan-result layout (SCAN_RESULT, CURRENT_NETWORK) */
static void
s8_fill_result(const struct sweet_wlan_bss *b, struct s8_scan_result *r)
{
	bool g5 = b->mhz > 4900;
	r->version = 1;
	r->ch_version = 1;
	r->ch_channel = b->mhz == 2484 ? 14 : g5 ? (b->mhz - 5000) / 5 : (b->mhz - 2407) / 5;
	r->ch_flags = (g5 ? C_FLAG_5GHZ : C_FLAG_2GHZ) | C_FLAG_20MHZ | C_FLAG_ACTIVE;
	r->unk = 1;
	r->noise = b->noise;
	r->rssi = b->rssi;
	r->snr = (int16_t)(b->rssi - b->noise);
	r->beacon_int = b->beacon_int;
	r->cap = b->cap;
	memcpy(r->bssid, b->bssid, 6);
	r->ssid_len = MIN(b->ssid_len, 32);
	memcpy(r->ssid, b->ssid, r->ssid_len);
	/* rates in Mb/s from Supported Rates (1) and Extended Supported Rates (50), 500 kb/s units */
	for (uint32_t o = 0; o + 2 <= b->ie_len;) {
		uint8_t id = b->ie[o], l = b->ie[o + 1];
		if (o + 2u + l > b->ie_len) {
			break;
		}
		for (unsigned i = 0; (id == 1 || id == 50) && i < l && r->nrates < 15; i++) {
			uint8_t v = b->ie[o + 2 + i] & 0x7f;
			if (v >= 0x7b) {
				continue;       /* membership selectors (HT 0xff, VHT 0xfe, SAE H2E 0xfb), not rates */
			}
			r->rates[r->nrates++] = v / 2;
		}
		o += 2u + l;
	}
	r->ie_len = MIN(b->ie_len, (uint16_t)sizeof(r->ie));
	memcpy(r->ie, b->ie, r->ie_len);
}

/* sweet80211=3: network s8.scan_next of the WLAN service's last scan, or the current one (CURRENT_NETWORK) */
static int
s8_real_result(struct sweet80211_req *req, bool current)
{
	struct sweet_wlan_bss *b = kalloc_data(sizeof(*b), Z_WAITOK | Z_ZERO);
	struct s8_scan_result *r = kalloc_data(sizeof(struct s8_scan_result), Z_WAITOK | Z_ZERO);
	int err = ENOMEM;
	if (b == NULL || r == NULL) {
		goto out;
	}
	if (current) {
		if (sweet_wlan_current_bss(b) != 0) {
			err = ENXIO;                    /* not associated */
			goto out;
		}
	} else if (sweet_wlan_bss_get(s8.scan_next, b) != 0) {
		err = EIO;                              /* no more results: the framework stops here */
		goto out;
	}
	s8_fill_result(b, r);
	if (!current) {
		s8.scan_next++;
	}
	err = s8_reply(req, r, sizeof(*r));
out:
	if (b) {
		kfree_data(b, sizeof(*b));
	}
	if (r) {
		kfree_data(r, sizeof(struct s8_scan_result));
	}
	return err;
}

/* called by the WLAN service thread when a scan it was asked for has completed */
void
sweet80211_scan_done(void)
{
	if (s8.stage == 3) {
		s8_post_event(M_SCAN_DONE, NULL, 0);
	}
}

/* the GETs that only answer while associated (IO80211 GetWithIOCTL layouts); ENXIO otherwise */
static int
s8_get_link(struct sweet80211_req *req)
{
	struct sweet_wlan_link l;
	if (s8.stage != 3 || !s8.link || sweet_wlan_link_get(&l) != 0) {
		return ENXIO;
	}
	switch (req->type) {
	case IOC_SSID: {
		uint8_t d[32] = { 0 };                  /* raw, NUL padded */
		memcpy(d, l.ssid, MIN(l.ssid_len, 32));
		req->val = l.ssid_len;
		return s8_reply(req, d, sizeof(d));
	}
	case IOC_BSSID:
		return s8_reply(req, l.bssid, 6);
	case IOC_CHANNEL: {
		bool g5 = l.mhz > 4900;
		uint32_t d[4] = { 1, l.mhz == 2484 ? 14u : g5 ? (l.mhz - 5000u) / 5 : (l.mhz - 2407u) / 5,
			          (g5 ? C_FLAG_5GHZ : C_FLAG_2GHZ) | C_FLAG_20MHZ | C_FLAG_ACTIVE, 0 };
		return s8_reply(req, d, sizeof(d));
	}
	case IOC_RSSI:
	case IOC_NOISE: {
		int32_t d[13] = { 0 };                  /* version, num_chains, unit, value[4], aggregate, ext[4], agg_ext */
		int32_t v = req->type == IOC_RSSI ? l.rssi : l.noise;
		d[0] = 1;
		d[1] = 1;
		d[3] = v;
		d[7] = v;
		req->val = v;
		return s8_reply(req, d, sizeof(d));
	}
	case IOC_RATE:
		req->val = l.rate;
		return s8_reply_u32(req, l.rate);
	case IOC_TXPOWER: {
		uint32_t d[3] = { 1, 0, 20 };           /* version, unit (dBm), 20 */
		return s8_reply(req, d, sizeof(d));
	}
	case IOC_AUTH_TYPE: {
		uint32_t d[4] = { 1, 1, s8.auth_upper, 0 };   /* version, lower OPEN, upper (8 = WPA2-PSK), upper ext */
		return s8_reply(req, d, sizeof(d));
	}
	default:
		return ENXIO;
	}
}

/*
 * ASSOCIATE (type 20, 908 bytes, IO80211 1565.3 _performAssociation): version @0, mode @4, auth lower @8 / upper
 * @0xc (8 = WPA2-PSK), ssid len @0x10 + ssid @0x14, bssid @0x34, key {version @0x3c, len @0x40, cipher @0x44
 * (6 = PMK)} with the PMK @0x4c, RSN element len @0xd0 (u16) + bytes @0xd2, flags2 @0x1fc. Logged without the key.
 */
static int
s8_associate(struct sweet80211_req *req)
{
	uint8_t *d;
	struct sweet_wlan_join j;
	uint32_t ver, mode, al, au, sl, kl, kc, f2;
	uint16_t rl;
	int err;

	if (s8.stage != 3) {
		return ENXIO;                           /* nothing to join with a null backend */
	}
	if (req->data == 0 || req->len < 0x200 || req->len > 4096) {
		printf("SWEET 80211: ASSOCIATE with %u bytes: refused\n", req->len);
		return EINVAL;
	}
	d = kalloc_data(req->len, Z_WAITOK | Z_ZERO);
	if (d == NULL) {
		return ENOMEM;
	}
	err = copyin((user_addr_t)req->data, d, req->len);
	if (err) {
		kfree_data(d, req->len);
		return err;
	}
	memcpy(&ver, d + 0x00, 4);
	memcpy(&mode, d + 0x04, 4);
	memcpy(&al, d + 0x08, 4);
	memcpy(&au, d + 0x0c, 4);
	memcpy(&sl, d + 0x10, 4);
	memcpy(&kl, d + 0x40, 4);
	memcpy(&kc, d + 0x44, 4);
	memcpy(&rl, d + 0xd0, 2);
	memcpy(&f2, d + 0x1fc, 4);
	bzero(&j, sizeof(j));
	j.ssid_len = (uint8_t)MIN(sl, 32u);
	memcpy(j.ssid, d + 0x14, j.ssid_len);
	memcpy(j.bssid, d + 0x34, 6);
	char hex[3 * 64 + 1];
	unsigned hl = 0;
	for (unsigned i = 0; i < MIN((unsigned)rl, 64u); i++) {
		hl += (unsigned)snprintf(hex + hl, sizeof(hex) - hl, "%02x", d[0xd2 + i]);
	}
	hex[hl] = 0;
	printf("SWEET 80211: ASSOCIATE len %u: version %u mode %u auth %u/%#x ssid %u bytes, bssid %02x:%02x:%02x:%02x:%02x:%02x, "
	    "key len %u cipher %u, rsn ie %u bytes %s, flags %02x %02x %02x, flags2 %#x\n", req->len, ver, mode & 0xffff, al, au,
	    sl, j.bssid[0], j.bssid[1], j.bssid[2], j.bssid[3], j.bssid[4], j.bssid[5], kl, kc, rl, hex, d[0x1d3], d[0x1d4],
	    d[0x1d5], f2);
	err = 0;
	if (ver != 1 || sl == 0 || sl > 32 || (mode & 0xffff) != 2) {
		err = EINVAL;
	} else if (au == 0 && rl == 0) {
		j.rsn_ie_len = 0;                       /* open network */
	} else if (au == 8 && kc == 6 && kl == 32 && rl >= 8 && rl <= sizeof(j.rsn_ie) && d[0xd2] == 0x30) {
		memcpy(j.pmk, d + 0x4c, 32);
		j.rsn_ie_len = (uint8_t)rl;
		memcpy(j.rsn_ie, d + 0xd2, rl);
	} else {
		err = EOPNOTSUPP;                       /* WEP, WPA1, SAE, enterprise, passphrase mode */
	}
	bzero(d, req->len);                             /* the PMK */
	kfree_data(d, req->len);
	if (err == 0) {
		s8.auth_upper = au;
		err = sweet_wlan_join(&j);
	}
	bzero(&j, sizeof(j));
	printf("SWEET 80211: ASSOCIATE -> %d\n", err);
	return err;
}

static int
s8_get(struct sweet80211_req *req)
{
	switch (req->type) {
	case IOC_CARD_CAPABILITIES: {
		/*
		 * IO80211 1565.3 reads a bare 21-byte bit map (no version word). Joins need AES-CCM (byte 0 bit 3) and
		 * WPA2 (byte 1 bit 6); SAE (byte 9 bit 3) stays clear so a WPA2-PSK join carries the PMK, and so do the
		 * async-join (byte 5 bit 6), MFP (byte 6 bit 4) and OWE (byte 12 bit 0) bits.
		 */
		uint8_t caps[21] = { 0 };
		if (s8.stage == 3) {
			caps[0] = 0x08;
			caps[1] = 0x40;
		}
		return s8_reply(req, caps, sizeof(caps));
	}
	case IOC_DRIVER_VERSION:
		return s8_reply_string(req, s8.stage == 3 ? "Bergamota sweet80211 3 (WCN3990, WPA2-PSK station)" :
		    "Bergamota sweet80211 1 (null backend)");
	case IOC_HARDWARE_VERSION:
		return s8_reply_string(req, "Qualcomm WCN3990");
	case IOC_POWER: {
		uint32_t d[6] = { 1, 1, s8.power, 0, 0, 0 };   /* version, num_radios, power_state[4] */
		req->val = (int32_t)s8.power;
		return s8_reply(req, d, sizeof(d));
	}
	case IOC_STATE:
		return s8_reply_u32(req, s8.link ? 4 : 0);      /* APPLE80211_S_RUN / S_INIT */
	case IOC_ASSOCIATE_RESULT:
		/* polled every 20 ms while a join runs (value in req_val): 0 running, 1 success, else a failure code */
		req->val = s8.stage == 3 ? sweet_wlan_join_result() : 2;
		return 0;
	case IOC_CURRENT_NETWORK:
		return s8.stage == 3 ? s8_real_result(req, true) : ENXIO;
	case IOC_OP_MODE:
		return s8_reply_u32(req, OPMODE_STA);
	case IOC_PHY_MODE: {
		uint32_t d[3] = { 1, PHY_11A | PHY_11B | PHY_11G | PHY_11N | PHY_11AC, 0 };
		return s8_reply(req, d, sizeof(d));
	}
	case IOC_LOCALE:
		return s8_reply_u32(req, LOCALE_ETSI);
	case IOC_COUNTRY_CODE: {
		/* boot 23: wifid asks with len 3, i.e. the bare char[3], no version word */
		char cc[3] = { 0 };
		memcpy(cc, s8.country_set ? s8.country : "BR", 2);
		return s8_reply(req, cc, sizeof(cc));
	}
	case IOC_SUPPORTED_CHANNELS:
	case IOC_HW_SUPPORTED_CHANNELS: {
		/*
		 * Settings › Wi-Fi asks wifid for the hardware channel list first (CoreWiFi GET HW SUPP
		 * CHANNELS = type 254, len 4824) and does not scan at all when it is nil (boot 28). IO80211
		 * reads both types with the same layout: {version, count, {version, channel, flags}[]}.
		 */
		static const uint8_t ch5[] = {
			36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140,
			149, 153, 157, 161, 165,
		};
		struct {
			uint32_t version;
			uint32_t num;
			struct { uint32_t version, channel, flags; } c[64];
		} d;
		bzero(&d, sizeof(d));
		d.version = 1;
		for (uint32_t ch = 1; ch <= 13; ch++) {
			d.c[d.num].version = 1;
			d.c[d.num].channel = ch;
			d.c[d.num].flags = C_FLAG_2GHZ | C_FLAG_20MHZ | C_FLAG_ACTIVE;
			d.num++;
		}
		for (unsigned i = 0; i < sizeof(ch5); i++) {
			d.c[d.num].version = 1;
			d.c[d.num].channel = ch5[i];
			d.c[d.num].flags = C_FLAG_5GHZ | C_FLAG_20MHZ | C_FLAG_ACTIVE;
			d.num++;
		}
		return s8_reply(req, &d, sizeof(d));
	}
	case IOC_SCAN_RESULT:
		if (s8.stage == 3) {
			return s8_real_result(req, false);
		}
		if (s8.stage >= 2) {
			return s8_fake_result(req);
		}
		return EIO;                                     /* no (more) results */
	case IOC_SSID:
	case IOC_BSSID:
	case IOC_CHANNEL:
	case IOC_RSSI:
	case IOC_NOISE:
	case IOC_RATE:
	case IOC_TXPOWER:
	case IOC_AUTH_TYPE:
		return s8_get_link(req);
	default:
		return EOPNOTSUPP;
	}
}

static int
s8_set(struct sweet80211_req *req)
{
	switch (req->type) {
	case IOC_POWER: {
		uint32_t d[6] = { 0 };
		uint32_t n = MIN(req->len, (uint32_t)sizeof(d));
		uint32_t on = req->val != 0;
		if (req->data != 0 && n >= 12) {
			int err = copyin((user_addr_t)req->data, d, n);
			if (err) {
				return err;
			}
			on = d[2] != 0;                         /* power_state[0] */
		}
		if (on != s8.power) {
			s8.power = on;
			printf("SWEET 80211: radio %s\n", on ? "on" : "off");
			s8_post_event(M_POWER_CHANGED, NULL, 0);
		}
		return 0;
	}
	case IOC_SCAN_REQ:
	case IOC_SCAN_REQ_MULTIPLE:
		if (!s8.power) {
			return ENXIO;
		}
	{
		uint64_t deadline;
		s8.scan_next = 0;
		if (s8.stage == 3 && sweet_wlan_scan_request() == 0) {
			return 0;                       /* the WLAN service posts SCAN_DONE when the firmware is done */
		}
		clock_interval_to_deadline(300, NSEC_PER_MSEC, &deadline);    /* "scan" takes 300 ms */
		thread_call_enter_delayed(s8.scan_done, deadline);
		return 0;
	}
	case IOC_COUNTRY_CODE: {
		/* bare char[3] like the get (len 3); a versioned 7-byte form has the code at offset 4 */
		uint8_t d[7] = { 0 };
		if (req->data != 0 && req->len >= 2 &&
		    copyin((user_addr_t)req->data, d, MIN(req->len, (uint32_t)sizeof(d))) == 0) {
			memcpy(s8.country, req->len >= 6 ? d + 4 : d, 2);
			s8.country_set = 1;
		}
		return 0;
	}
	case IOC_DISASSOCIATE:
		if (s8.stage == 3) {
			(void)sweet_wlan_leave();
		}
		return 0;
	case IOC_ASSOCIATE:
		return s8_associate(req);
	default:
		/*
		 * boot 23: after power-on wifid pushes ~15 optional settings (battery powersave,
		 * system state, BT coexistence, Wi-Fi calling, NAN, ...). Accept and ignore them;
		 * the log line still records each type once.
		 */
		return 0;
	}
}

static errno_t
sweet80211_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	switch (cmd) {
	case SIOCGA80211:
	case SIOCSA80211: {
		struct sweet80211_req *req = (struct sweet80211_req *)data;
		bool set = cmd == SIOCSA80211;
		int err = set ? s8_set(req) : s8_get(req);
		s8_log_once(set, req->type, req->len, err);
		return err;
	}
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		struct ifmediareq *ifmr = (struct ifmediareq *)data;
		user_addr_t list = (cmd == SIOCGIFMEDIA64) ?
		    ((struct ifmediareq64 *)ifmr)->ifmu_ulist :
		    CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
		int media = IFM_IEEE80211 | IFM_AUTO;
		ifmr->ifm_current = media;
		ifmr->ifm_active = media;
		ifmr->ifm_mask = 0;
		ifmr->ifm_status = IFM_AVALID | (s8.link ? IFM_ACTIVE : 0);
		if (list != USER_ADDR_NULL && ifmr->ifm_count > 0) {
			ifmr->ifm_count = 1;
			return copyout(&media, list, sizeof(media));
		}
		ifmr->ifm_count = 1;
		return 0;
	}
	case SIOCGIFDEVMTU: {
		struct ifreq *ifr = (struct ifreq *)data;
		ifr->ifr_devmtu.ifdm_current = ETHERMTU;
		ifr->ifr_devmtu.ifdm_min = ETHERMIN;
		ifr->ifr_devmtu.ifdm_max = ETHERMTU;
		return 0;
	}
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		if (OSIncrementAtomic(&s8.logged) < 512) {
			printf("SWEET 80211: ioctl 0x%lx not handled\n", cmd);
		}
		return EOPNOTSUPP;
	}
}

static errno_t
sweet80211_if_output(ifnet_t ifp, mbuf_t m)
{
	uint8_t buf[1600];
	size_t len = mbuf_pkthdr_len(m);
	int err = ENXIO;
	if (s8.stage == 3 && s8.link && len >= ETHER_HDR_LEN && len <= sizeof(buf) &&
	    mbuf_copydata(m, 0, len, buf) == 0) {
		bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
		err = sweet_wlan_output(buf, len);
	}
	mbuf_freem(m);
	if (err == 0) {
		s8.tx_frames++;
		ifnet_stat_increment_out(ifp, 1, (u_int32_t)len, 0);
	} else {
		s8.tx_drops++;
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	}
	return 0;
}

/* the WLAN service thread: one received Ethernet II frame */
void
sweet80211_input(const uint8_t *eth, size_t len)
{
	mbuf_t m = NULL;
	unsigned int one = 1;
	if (s8.ifp == NULL || len < ETHER_HDR_LEN || mbuf_allocpacket(MBUF_DONTWAIT, len, &one, &m) != 0) {
		s8.rx_drops++;
		return;
	}
	if (mbuf_copyback(m, 0, len, eth, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		s8.rx_drops++;
		return;
	}
	mbuf_pkthdr_setrcvif(m, s8.ifp);
	mbuf_pkthdr_setlen(m, len);
	bpf_tap_in(s8.ifp, DLT_EN10MB, m, NULL, 0);
	mbuf_pkthdr_setheader(m, mbuf_data(m));
	mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
	mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN, mbuf_len(m) - ETHER_HDR_LEN);
	struct ifnet_stat_increment_param st = { .packets_in = 1, .bytes_in = (u_int32_t)len };
	s8.rx_frames++;
	(void)ifnet_input(s8.ifp, m, &st);
}

/* KEV_DL_LINK_ON / OFF as bsd/net/if_fake.c interface_link_event does: configd starts / stops DHCP on these */
static void
s8_link_event(u_int32_t code)
{
	struct ev {
		u_int32_t family, unit;
		char      name[IFNAMSIZ];
	};
	_Alignas(struct kern_event_msg) char msg[offsetof(struct kern_event_msg, event_data) + sizeof(struct ev)] = { 0 };
	struct kern_event_msg *h = (struct kern_event_msg *)msg;
	struct ev *e = (struct ev *)(void *)(msg + offsetof(struct kern_event_msg, event_data));   /* as if_fake.c */
	h->total_size = sizeof(msg);
	h->vendor_code = KEV_VENDOR_APPLE;
	h->kev_class = KEV_NETWORK_CLASS;
	h->kev_subclass = KEV_DL_SUBCLASS;
	h->event_code = code;
	e->family = ifnet_family(s8.ifp);
	e->unit = (u_int32_t)ifnet_unit(s8.ifp);
	strlcpy(e->name, ifnet_name(s8.ifp), IFNAMSIZ);
	ifnet_event(s8.ifp, h);
}

/*
 * APPLE80211_M_ASSOC_DONE. Boot 54: wifid joins with the async API (no GET 21 polls), whose handler
 * (_dispatchAsyncAssocEvent) reads a >= 460-byte status blob: 10 x 44-byte per-BSS records, then u32s @440, @448
 * (extended status), @452 (result) and @456 (result valid). A 4-byte payload left it reading its own 0xAA fill:
 * "Unable to join" over a working link. With valid = 0 it asks GET 21 for the result instead (the sync API's
 * source of truth too; IO80211 does the same GET for any ASSOC_DONE that is not 4 bytes long).
 */
static void
s8_assoc_done(void)
{
	uint8_t *blob = kalloc_data(460, Z_WAITOK | Z_ZERO);
	if (blob != NULL) {
		s8_post_event(M_ASSOC_DONE, blob, 460);
		kfree_data(blob, 460);
	}
}

/* the WLAN service thread: a join failed (the result is already in GET 21) */
void
sweet80211_join_failed(int result)
{
	if (s8.ifp == NULL || s8.stage != 3) {
		return;
	}
	printf("SWEET 80211: join failed (result %d)\n", result);
	s8_assoc_done();
}

/* the WLAN service thread: joined (keys in) or the association ended */
void
sweet80211_link(int up, uint16_t reason, int by_ap)
{
	struct sweet_wlan_link l;
	uint8_t lc[32] = { 0 };                 /* LINK_CHANGED: link_down @0, rssi @4, snr @8, noise @10, reason @20 */
	if (s8.ifp == NULL || s8.stage != 3) {
		return;
	}
	if (up) {
		if (sweet_wlan_link_get(&l) == 0) {
			int32_t rssi = l.rssi;
			int16_t snr = (int16_t)(l.rssi - l.noise), noise = l.noise;
			memcpy(lc + 4, &rssi, 4);
			memcpy(lc + 8, &snr, 2);
			memcpy(lc + 10, &noise, 2);
		}
		s8.link = 1;
		ifnet_set_flags(s8.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
		s8_post_event(M_SSID_CHANGED, NULL, 0);
		s8_post_event(M_BSSID_CHANGED, NULL, 0);
		s8_assoc_done();
		if (s8.auth_upper) {
			s8_post_event(M_RSN_HANDSHAKE_DONE, NULL, 0);
		}
		s8_post_event(M_LINK_CHANGED, lc, sizeof(lc));
		s8_link_event(KEV_DL_LINK_ON);
		printf("SWEET 80211: link up\n");
	} else {
		uint32_t why = reason, dr[2] = { 0, reason };
		s8.link = 0;
		lc[0] = 1;
		memcpy(lc + 20, &why, 4);
		s8_post_event(M_LINK_CHANGED, lc, sizeof(lc));
		s8_post_event(M_BSSID_CHANGED, NULL, 0);
		s8_post_event(M_SSID_CHANGED, NULL, 0);
		if (by_ap) {
			s8_post_event(M_DEAUTH_RECEIVED, dr, sizeof(dr));
		}
		s8_link_event(KEV_DL_LINK_OFF);
		ifnet_set_flags(s8.ifp, 0, IFF_RUNNING);
		printf("SWEET 80211: link down (reason %u): %llu frames out (%llu dropped), %llu in (%llu dropped)\n", reason,
		    s8.tx_frames, s8.tx_drops, s8.rx_frames, s8.rx_drops);
	}
}

static void
sweet80211_if_detach(ifnet_t ifp __unused)
{
}

/* MAC: ADT /arm-io/wlan local-mac-address, else /chosen mac-address-wifi0, else synthetic */
static void
s8_mac(uint8_t out[ETHER_ADDR_LEN])
{
	static const uint8_t def[ETHER_ADDR_LEN] = { 0x02, 0x00, 0x5e, 0x77, 0xe0, 0x01 };
	static const char *const where[][2] = {
		{ "/arm-io/wlan", "local-mac-address" },
		{ "/chosen", "mac-address-wifi0" },
	};
	memcpy(out, def, ETHER_ADDR_LEN);
	for (unsigned i = 0; i < 2; i++) {
		DTEntry node;
		const void *data = NULL;
		unsigned int size = 0;
		if (SecureDTLookupEntry(NULL, where[i][0], &node) == kSuccess &&
		    SecureDTGetProperty(node, where[i][1], &data, &size) == kSuccess && size == ETHER_ADDR_LEN) {
			memcpy(out, data, ETHER_ADDR_LEN);
			printf("SWEET 80211: MAC from %s %s\n", where[i][0], where[i][1]);
			return;
		}
	}
	printf("SWEET 80211: no MAC in the ADT, using the synthetic one\n");
}

void
sweet80211_init(void)
{
	struct ifnet_init_eparams init;
	int stage = 0;

	if (s8.stage != 0 || !sweet_board_beryllium() && !sweet_board_sweet()) {
		return;
	}
	(void)PE_parse_boot_argn("sweet80211", &stage, sizeof(stage));
	if (stage == 0) {
		return;                 /* off by default: no interface, no log line */
	}
	s8.stage = stage;
	s8.scan_done = thread_call_allocate(s8_scan_done, NULL);
	s8_mac(s8.mac);

	bzero(&init, sizeof(init));
	init.ver = IFNET_INIT_CURRENT_VERSION;
	init.len = sizeof(init);
	init.flags = IFNET_INIT_LEGACY;
	init.uniqueid = "sweet-80211";
	init.uniqueid_len = sizeof("sweet-80211") - 1;
	init.name = "en";
	init.unit = 0;
	init.family = IFNET_FAMILY_ETHERNET;
	init.subfamily = IFNET_SUBFAMILY_WIFI;
	init.type = IFT_ETHER;
	init.output = sweet80211_if_output;
	init.demux = ether_demux;
	init.add_proto = ether_add_proto;
	init.del_proto = ether_del_proto;
	init.check_multi = ether_check_multi;
	init.framer_extended = ether_frameout_extended;
	init.ioctl = sweet80211_if_ioctl;
	init.detach = sweet80211_if_detach;
	init.broadcast_addr = etherbroadcastaddr;
	init.broadcast_len = ETHER_ADDR_LEN;
	if (ifnet_allocate_extended(&init, &s8.ifp) != 0) {
		printf("SWEET 80211: ifnet_allocate failed\n");
		s8.ifp = NULL;
		return;
	}
	ifnet_set_addrlen(s8.ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(s8.ifp, sizeof(struct ether_header));
	ifnet_set_mtu(s8.ifp, ETHERMTU);
	ifnet_set_flags(s8.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	if (ifnet_attach(s8.ifp, NULL) != 0) {
		printf("SWEET 80211: ifnet_attach failed\n");
		s8.ifp = NULL;
		return;
	}
	ifnet_set_lladdr(s8.ifp, s8.mac, ETHER_ADDR_LEN);
	(void)bpf_attach(s8.ifp, DLT_EN10MB, sizeof(struct ether_header), NULL, NULL);
	int ok = sweet_net_publish_wlan("en0", "en", 0, s8.mac);
	printf("SWEET 80211: en0 %02x:%02x:%02x:%02x:%02x:%02x up (stage %d, null backend), IOKit %s\n",
	    s8.mac[0], s8.mac[1], s8.mac[2], s8.mac[3], s8.mac[4], s8.mac[5], stage,
	    ok ? "published" : "NOT published");
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
