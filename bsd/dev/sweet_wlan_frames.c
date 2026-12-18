/*
 * SWEET: 802.11 frames of the WCN3990 station, built and parsed on the host. docs/WIFI_IOS26_PHASE2.md WL3.
 * Contents follow what mac80211 sends for a client (mlme.c ieee80211_send_assoc): capability ESS (+ privacy,
 * short preamble / short slot time on 2.4 GHz when the AP has them), listen interval, SSID, the rates both sides
 * support (no basic bits), RSN, HT Capabilities, WMM information element.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_SWEET)
#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#else
#include <string.h>
#include <strings.h>
#include <errno.h>
#endif
#include "sweet_wlan_frames.h"

const uint8_t *
swf_ie_find(const uint8_t *ies, size_t len, uint8_t id)
{
	for (size_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2u + ies[o + 1]) {
		if (ies[o] == id) {
			return ies + o;
		}
	}
	return NULL;
}

const uint8_t *
swf_ie_vendor(const uint8_t *ies, size_t len, uint32_t oui, uint8_t type)
{
	for (size_t o = 0; o + 2 <= len && o + 2 + ies[o + 1] <= len; o += 2u + ies[o + 1]) {
		if (ies[o] == 221 && ies[o + 1] >= 4 && ies[o + 2] == (uint8_t)(oui >> 16) &&
		    ies[o + 3] == (uint8_t)(oui >> 8) && ies[o + 4] == (uint8_t)oui && ies[o + 5] == type) {
			return ies + o;
		}
	}
	return NULL;
}

static void
mgmt_hdr(uint8_t *b, uint8_t fc, const uint8_t bssid[6], const uint8_t sa[6])
{
	bzero(b, SWF_HDR_LEN);
	b[0] = fc;
	bcopy(bssid, b + 4, 6);         /* addr1 = DA = the AP */
	bcopy(sa, b + 10, 6);           /* addr2 = SA = us */
	bcopy(bssid, b + 16, 6);        /* addr3 = BSSID */
}

/* a management frame of this subtype from bssid (addr2 and addr3) to us (addr1) */
static int
mgmt_from_ap(const uint8_t *f, size_t len, uint8_t fc, const uint8_t bssid[6], const uint8_t sa[6], size_t min)
{
	if (len < SWF_HDR_LEN + min || f[0] != fc || memcmp(f + 4, sa, 6) || memcmp(f + 10, bssid, 6) ||
	    memcmp(f + 16, bssid, 6)) {
		return EINVAL;
	}
	return 0;
}

static inline uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static inline void
put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

size_t
swf_auth_req(uint8_t *b, size_t max, const uint8_t bssid[6], const uint8_t sa[6])
{
	if (max < SWF_HDR_LEN + 6) {
		return 0;
	}
	mgmt_hdr(b, SWF_FC_AUTH, bssid, sa);
	put_le16(b + 24, 0);            /* open system */
	put_le16(b + 26, 1);            /* transaction sequence 1 */
	put_le16(b + 28, 0);            /* status */
	return SWF_HDR_LEN + 6;
}

int
swf_auth_resp(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t sa[6], uint16_t *status)
{
	if (mgmt_from_ap(f, len, SWF_FC_AUTH, bssid, sa, 6) || le16(f + 24) != 0 || le16(f + 26) != 2) {
		return EINVAL;
	}
	*status = le16(f + 28);
	return 0;
}

static int
rate_ok(uint8_t r, int g5)
{
	switch (r) {
	case 2: case 4: case 11: case 22:       /* 1, 2, 5.5, 11 Mb/s (CCK): 2.4 GHz only */
		return !g5;
	case 12: case 18: case 24: case 36: case 48: case 72: case 96: case 108:
		return 1;
	default:
		return 0;
	}
}

size_t
swf_assoc_req(uint8_t *b, size_t max, const struct swf_assoc_params *p)
{
	uint8_t rates[16];
	size_t nr = 0, n;
	int g5 = p->mhz > 4900;
	uint16_t cap = 0x0001;          /* ESS */
	const uint8_t *ssid = swf_ie_find(p->ap_ies, p->ap_ies_len, 0);

	if (!ssid || max < 256) {
		return 0;
	}
	if (p->ap_cap & 0x0010) {
		cap |= 0x0010;                  /* privacy */
	}
	if (!g5 && (p->ap_cap & 0x0020)) {
		cap |= 0x0020;                  /* short preamble */
	}
	if (!g5 && (p->ap_cap & 0x0400)) {
		cap |= 0x0400;                  /* short slot time */
	}
	for (uint8_t id = 1; id != 0; id = id == 1 ? 50 : 0) {
		const uint8_t *e = swf_ie_find(p->ap_ies, p->ap_ies_len, id);
		for (unsigned i = 0; e && i < e[1] && nr < sizeof(rates); i++) {
			uint8_t r = e[2 + i] & 0x7f;
			if (rate_ok(r, g5)) {
				rates[nr++] = r;
			}
		}
	}
	if (nr == 0) {
		return 0;
	}
	mgmt_hdr(b, SWF_FC_ASSOC_REQ, p->bssid, p->sa);
	put_le16(b + 24, cap);
	put_le16(b + 26, p->listen_interval);
	n = 28;
	bcopy(ssid, b + n, 2u + ssid[1]);
	n += 2u + ssid[1];
	b[n++] = 1;
	b[n++] = (uint8_t)(nr > 8 ? 8 : nr);
	bcopy(rates, b + n, nr > 8 ? 8 : nr);
	n += nr > 8 ? 8 : nr;
	if (nr > 8) {
		b[n++] = 50;
		b[n++] = (uint8_t)(nr - 8);
		bcopy(rates + 8, b + n, nr - 8);
		n += nr - 8;
	}
	if (p->rsn_ie && p->rsn_ie_len) {
		if (n + p->rsn_ie_len > max) {
			return 0;
		}
		bcopy(p->rsn_ie, b + n, p->rsn_ie_len);
		n += p->rsn_ie_len;
	}
	if (p->ht && swf_ie_find(p->ap_ies, p->ap_ies_len, 45)) {
		/* HT Capabilities: SM power save disabled, SGI 20, RX STBC 1; A-MPDU 64 KiB, 8 us; MCS 0-15 */
		static const uint8_t htc[28] = {
			45, 26, 0x2c, 0x01, 0x1b,
			0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0, 0, 0,       /* MCS set: rx mask, highest, tx params */
		};
		bcopy(htc, b + n, sizeof(htc));
		n += sizeof(htc);
	}
	if (swf_ie_vendor(p->ap_ies, p->ap_ies_len, 0x0050f2, 2)) {
		/* WMM information element: version 1, QoS info 0 (no U-APSD) */
		static const uint8_t wmm[9] = { 221, 7, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00 };
		bcopy(wmm, b + n, sizeof(wmm));
		n += sizeof(wmm);
	}
	return n;
}

int
swf_assoc_resp(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t sa[6], struct swf_assoc_resp *r)
{
	const uint8_t *ies, *e;
	size_t il;

	if (mgmt_from_ap(f, len, SWF_FC_ASSOC_RESP, bssid, sa, 6) &&
	    mgmt_from_ap(f, len, SWF_FC_REASSOC_RESP, bssid, sa, 6)) {
		return EINVAL;
	}
	bzero(r, sizeof(*r));
	r->cap = le16(f + 24);
	r->status = le16(f + 26);
	r->aid = le16(f + 28) & 0x3fff;
	ies = f + 30;
	il = len - 30;
	for (uint8_t id = 1; id != 0; id = id == 1 ? 50 : 0) {
		e = swf_ie_find(ies, il, id);
		for (unsigned i = 0; e && i < e[1] && r->nrates < sizeof(r->rates); i++) {
			if ((e[2 + i] & 0x7f) < 0x7b) {
				r->rates[r->nrates++] = e[2 + i];
			}
		}
	}
	if ((e = swf_ie_find(ies, il, 45)) && e[1] >= 26) {
		r->ht = 1;
		bcopy(e + 2, r->ht_cap, 26);
	}
	if ((e = swf_ie_find(ies, il, 61)) && e[1] >= 22) {
		r->ht_op_present = 1;
		bcopy(e + 2, r->ht_op, 22);
	}
	r->wmm = swf_ie_vendor(ies, il, 0x0050f2, 2) != NULL;
	return 0;
}

size_t
swf_deauth(uint8_t *b, size_t max, const uint8_t bssid[6], const uint8_t sa[6], uint16_t reason)
{
	if (max < SWF_HDR_LEN + 2) {
		return 0;
	}
	mgmt_hdr(b, SWF_FC_DEAUTH, bssid, sa);
	put_le16(b + 24, reason);
	return SWF_HDR_LEN + 2;
}

int
swf_kicked(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t sa[6], uint16_t *reason)
{
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	if (len < SWF_HDR_LEN + 2 || (f[0] != SWF_FC_DEAUTH && f[0] != SWF_FC_DISASSOC) ||
	    memcmp(f + 10, bssid, 6) || (memcmp(f + 4, sa, 6) && memcmp(f + 4, bc, 6))) {
		return EINVAL;
	}
	*reason = le16(f + 24);
	return 0;
}

size_t
swf_eth_to_nwifi(const uint8_t *eth, size_t len, const uint8_t bssid[6], uint8_t *o, size_t max)
{
	size_t pl;

	if (len < SWF_ETH_HLEN || (eth[12] << 8 | eth[13]) < 0x0600) {
		return 0;                       /* 802.3 length frames are not carried */
	}
	pl = len - SWF_ETH_HLEN;
	if (SWF_HDR_LEN + SWF_SNAP_LEN + pl > max) {
		return 0;
	}
	bzero(o, SWF_HDR_LEN);
	o[0] = 0x08;                            /* data */
	o[1] = 0x01;                            /* To DS */
	bcopy(bssid, o + 4, 6);                 /* addr1 = BSSID */
	bcopy(eth + 6, o + 10, 6);              /* addr2 = SA */
	bcopy(eth, o + 16, 6);                  /* addr3 = DA */
	o[24] = 0xaa;
	o[25] = 0xaa;
	o[26] = 0x03;
	o[27] = 0;
	o[28] = 0;
	o[29] = 0;
	o[30] = eth[12];
	o[31] = eth[13];
	bcopy(eth + SWF_ETH_HLEN, o + SWF_HDR_LEN + SWF_SNAP_LEN, pl);
	return SWF_HDR_LEN + SWF_SNAP_LEN + pl;
}

size_t
swf_nwifi_to_eth(const uint8_t *f, size_t len, uint8_t *o, size_t max)
{
	size_t hl = SWF_HDR_LEN, pl;
	const uint8_t *da, *sa;

	if (len < hl || (f[0] & 0x0c) != 0x08) {
		return 0;                               /* not a data frame */
	}
	switch (f[1] & 0x03) {
	case 0x02:                                      /* From DS: addr1 DA, addr2 BSSID, addr3 SA */
		da = f + 4;
		sa = f + 16;
		break;
	case 0x00:                                      /* IBSS / direct: addr1 DA, addr2 SA */
		da = f + 4;
		sa = f + 10;
		break;
	default:                                        /* To DS or WDS: not for a station */
		return 0;
	}
	if (f[0] & 0x80) {
		hl += 2;                                /* QoS control (native wifi normally strips it) */
	}
	if (len < hl + SWF_SNAP_LEN || f[hl] != 0xaa || f[hl + 1] != 0xaa || f[hl + 2] != 0x03 ||
	    f[hl + 3] != 0 || f[hl + 4] != 0 || (f[hl + 5] != 0 && f[hl + 5] != 0xf8)) {
		return 0;                               /* no RFC 1042 / bridge-tunnel SNAP header */
	}
	pl = len - hl - SWF_SNAP_LEN;
	if (SWF_ETH_HLEN + pl > max) {
		return 0;
	}
	bcopy(da, o, 6);
	bcopy(sa, o + 6, 6);
	o[12] = f[hl + 6];
	o[13] = f[hl + 7];
	bcopy(f + hl + SWF_SNAP_LEN, o + SWF_ETH_HLEN, pl);
	return SWF_ETH_HLEN + pl;
}
#endif /* !KERNEL || ARM64_BOARD_CONFIG_SWEET */
