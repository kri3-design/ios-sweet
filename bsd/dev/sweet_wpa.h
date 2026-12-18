/*
 * SWEET: a minimal WPA2-Personal supplicant (4-way and group-key handshakes, CCMP pairwise and group,
 * AKM 00-0f-ac:2 PSK, key descriptor version 2) for the WCN3990 station (beryllium_wlan.c).
 * docs/WIFI_IOS26_PHASE2.md WL4. No hardware access: frames in, frames and keys out through the ops.
 */
#ifndef _SWEET_WPA_H_
#define _SWEET_WPA_H_

#include <stdint.h>
#include <stddef.h>

#define SWEET_WPA_IE_MAX        64u

struct sweet_wpa_ops {
	/* send one EAPOL frame (802.1X header on, no Ethernet header) to the AP, ethertype 0x888e */
	void (*tx_eapol)(void *arg, const uint8_t *frame, size_t len);
	/* install a key: pairwise (idx 0) or group (idx 1..3); key 16 bytes CCMP (32 for a TKIP group key);
	 * rsc = the receive sequence counter for a group key (little-endian, 6 bytes used), zero for pairwise */
	int (*install_key)(void *arg, int pairwise, unsigned idx, uint32_t cipher_suite,
	    const uint8_t *key, size_t key_len, const uint8_t rsc[8]);
	/* the 4-way handshake finished (status 0) or failed (an errno); group rekeys do not call this */
	void (*done)(void *arg, int status);
	void (*random)(uint8_t *buf, size_t len);
};

/* RSN suite selectors, as big-endian u32 (OUI << 8 | type) */
#define SWEET_WPA_CIPHER_TKIP   0x000fac02u
#define SWEET_WPA_CIPHER_CCMP   0x000fac04u
#define SWEET_WPA_AKM_PSK       0x000fac02u

enum {
	SWEET_WPA_IDLE = 0,
	SWEET_WPA_WAIT_M1,      /* associated, waiting for message 1/4 */
	SWEET_WPA_WAIT_M3,      /* message 2/4 sent */
	SWEET_WPA_DONE,         /* PTK and GTK installed; group rekeys handled */
	SWEET_WPA_FAILED,
};

struct sweet_wpa {
	const struct sweet_wpa_ops *ops;
	void     *arg;
	int       state;
	uint8_t   pmk[32];
	uint8_t   aa[6];                /* authenticator (AP) MAC */
	uint8_t   spa[6];               /* our MAC */
	uint8_t   own_ie[SWEET_WPA_IE_MAX];     /* the RSN element we sent in the association request */
	uint8_t   own_ie_len;
	uint8_t   ap_ie[SWEET_WPA_IE_MAX];      /* the AP's RSN element from its beacon / probe response */
	uint8_t   ap_ie_len;
	uint32_t  group_cipher;
	uint8_t   anonce[32];
	uint8_t   snonce[32];
	uint8_t   kck[16], kek[16], tk[16];     /* PTK = KCK | KEK | TK (CCMP, 384 bits) */
	int       ptk_valid;
	uint8_t   replay[8];            /* last accepted replay counter (big-endian) */
	int       replay_valid;
	unsigned  gtk_idx;
	/* counters for the status line */
	uint32_t  rx, tx, mic_bad, replay_bad, rekeys;
	int       last_err;
};

/*
 * Build our RSN element for the association request from the AP's: CCMP pairwise, the AP's group cipher
 * (CCMP or TKIP), AKM PSK, no PMKIDs, capabilities 0. Returns the length, or 0 if the AP does not offer
 * PSK with CCMP pairwise (or requires management frame protection).
 */
size_t sweet_wpa_build_ie(const uint8_t *ap_ie, size_t ap_ie_len, uint8_t *out, size_t out_max, uint32_t *group_cipher);

/* PMK = PBKDF2-HMAC-SHA1(passphrase, ssid, 4096, 32), for when only the passphrase is available */
int sweet_wpa_pmk_from_passphrase(const char *pass, size_t pass_len, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32]);

/* arm for a new association; own_ie must be what went into the association request */
void sweet_wpa_start(struct sweet_wpa *w, const struct sweet_wpa_ops *ops, void *arg, const uint8_t pmk[32],
    const uint8_t aa[6], const uint8_t spa[6], const uint8_t *own_ie, size_t own_ie_len,
    const uint8_t *ap_ie, size_t ap_ie_len, uint32_t group_cipher);
/* an EAPOL frame from the AP (802.1X header on); returns 0 if consumed, an errno if dropped */
int sweet_wpa_rx(struct sweet_wpa *w, const uint8_t *frame, size_t len);
/* forget all keys (disassociation) */
void sweet_wpa_stop(struct sweet_wpa *w);

/* exposed for the harness */
void sweet_wpa_hmac_sha1(const uint8_t *key, size_t key_len, const uint8_t *d1, size_t l1,
    const uint8_t *d2, size_t l2, uint8_t out[20]);
void sweet_wpa_prf(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len,
    uint8_t *out, size_t out_len);
int sweet_wpa_aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t in_len, uint8_t *out);

#endif /* _SWEET_WPA_H_ */
