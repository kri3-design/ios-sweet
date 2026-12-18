/*
 * SWEET: 802.11 frames the WCN3990 station builds and parses on the host (docs/WIFI_IOS26_PHASE2.md WL3/WL4):
 * open-system authentication, (re)association, deauthentication, and the 802.3 <-> native-wifi conversion of
 * the data path. Pure functions, no hardware; tested on the Mac.
 */
#ifndef _SWEET_WLAN_FRAMES_H_
#define _SWEET_WLAN_FRAMES_H_

#include <stdint.h>
#include <stddef.h>

#define SWF_HDR_LEN             24u
#define SWF_SNAP_LEN            8u
#define SWF_ETH_HLEN            14u

/* frame control byte 0 (type/subtype) */
#define SWF_FC_ASSOC_REQ        0x00
#define SWF_FC_ASSOC_RESP       0x10
#define SWF_FC_REASSOC_RESP     0x30
#define SWF_FC_BEACON           0x80
#define SWF_FC_DISASSOC         0xa0
#define SWF_FC_AUTH             0xb0
#define SWF_FC_DEAUTH           0xc0
#define SWF_FC_ACTION           0xd0

/* what the association request offers, built from the AP's beacon and our capabilities */
struct swf_assoc_params {
	uint8_t  bssid[6];
	uint8_t  sa[6];
	uint16_t ap_cap;                /* the AP's capability field (beacon) */
	uint16_t listen_interval;
	uint16_t mhz;
	const uint8_t *ap_ies;          /* the AP's beacon / probe response elements */
	size_t   ap_ies_len;
	const uint8_t *rsn_ie;          /* our RSN element (sweet_wpa_build_ie), NULL for an open network */
	size_t   rsn_ie_len;
	int      ht;                    /* offer HT (20 MHz, 2 streams) when the AP has an HT Capabilities element */
};

/* the association response, as the station needs it for PEER_ASSOC / VDEV_UP */
struct swf_assoc_resp {
	uint16_t status;
	uint16_t aid;                   /* without the two top bits */
	uint16_t cap;
	uint8_t  rates[16];             /* 500 kb/s units, basic bit (0x80) kept, from both rate elements */
	uint8_t  nrates;
	int      ht;                    /* the AP sent HT Capabilities */
	uint8_t  ht_cap[26];
	int      ht_op_present;
	uint8_t  ht_op[22];
	int      wmm;                   /* the AP sent a WMM parameter element */
};

const uint8_t *swf_ie_find(const uint8_t *ies, size_t len, uint8_t id);
/* vendor element (221) with this OUI and type, e.g. WMM 00-50-f2 type 2 */
const uint8_t *swf_ie_vendor(const uint8_t *ies, size_t len, uint32_t oui, uint8_t type);

size_t swf_auth_req(uint8_t *buf, size_t max, const uint8_t bssid[6], const uint8_t sa[6]);
/* 0 = an authentication response from bssid to us (status in *status); EINVAL otherwise */
int swf_auth_resp(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t sa[6], uint16_t *status);
size_t swf_assoc_req(uint8_t *buf, size_t max, const struct swf_assoc_params *p);
int swf_assoc_resp(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t sa[6], struct swf_assoc_resp *r);
size_t swf_deauth(uint8_t *buf, size_t max, const uint8_t bssid[6], const uint8_t sa[6], uint16_t reason);
/* a deauthentication / disassociation from bssid to us: 0 and the reason; EINVAL otherwise */
int swf_kicked(const uint8_t *f, size_t len, const uint8_t bssid[6], const uint8_t sa[6], uint16_t *reason);

/*
 * Data frames. TX: an Ethernet II frame -> native wifi (3-address 802.11 data header, To DS, then LLC/SNAP and the
 * payload): out needs len + 24 + 8 - 14 bytes. RX: native wifi from the AP (From DS) -> Ethernet II. Both return
 * the new length, 0 if the frame cannot be converted.
 */
size_t swf_eth_to_nwifi(const uint8_t *eth, size_t len, const uint8_t bssid[6], uint8_t *out, size_t max);
size_t swf_nwifi_to_eth(const uint8_t *f, size_t len, uint8_t *out, size_t max);

#endif /* _SWEET_WLAN_FRAMES_H_ */
