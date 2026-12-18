/*
 * SWEET: a minimal WPA2-Personal supplicant for the WCN3990 station. docs/WIFI_IOS26_PHASE2.md WL4.
 *
 * IEEE 802.11-2020 12.7: EAPOL-Key frames, the 4-way handshake (12.7.6) and the group key handshake (12.7.7)
 * for AKM 00-0f-ac:2 (PSK) with key descriptor version 2 (HMAC-SHA1-128 MIC, AES key wrap). The PTK is
 * PRF-384(PMK, "Pairwise key expansion", min(AA,SPA) | max(AA,SPA) | min(ANonce,SNonce) | max(ANonce,SNonce))
 * split as KCK (16) | KEK (16) | TK (16). Behaviour follows wpa_supplicant's wpa.c where the standard leaves
 * room (replay counter set only by MIC-verified frames, key length 0 in messages 2 and 4, message 4 sent before
 * the PTK is installed).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_SWEET)
#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <libkern/crypto/sha1.h>
#include <libkern/crypto/aes.h>
#else
#include "sweet_wpa_host.h"     /* the Mac harness: the same SHA-1 / AES API over CommonCrypto */
#endif
#include "sweet_wpa.h"

/* EAPOL header (4) + EAPOL-Key descriptor fixed part (95) */
#define EK_HDR          4
#define EK_TYPE         (EK_HDR + 0)
#define EK_INFO         (EK_HDR + 1)
#define EK_KEYLEN       (EK_HDR + 3)
#define EK_REPLAY       (EK_HDR + 5)
#define EK_NONCE        (EK_HDR + 13)
#define EK_IV           (EK_HDR + 45)
#define EK_RSC          (EK_HDR + 61)
#define EK_MIC          (EK_HDR + 77)
#define EK_DLEN         (EK_HDR + 93)
#define EK_DATA         (EK_HDR + 95)

#define KI_VER_MASK     0x0007u
#define KI_PAIRWISE     0x0008u
#define KI_INSTALL      0x0040u
#define KI_ACK          0x0080u
#define KI_MIC          0x0100u
#define KI_SECURE       0x0200u
#define KI_ERROR        0x0400u
#define KI_REQUEST      0x0800u
#define KI_ENC_DATA     0x1000u
#define KI_VER_AES      2u

#define EAPOL_TYPE_KEY  3
#define DESC_RSN        2

static inline uint16_t
be16(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static inline void
put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static inline uint32_t
be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int
ct_differ(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t d = 0;
	for (size_t i = 0; i < n; i++) {
		d |= (uint8_t)(a[i] ^ b[i]);
	}
	return d != 0;
}

static void
wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--) {
		*v++ = 0;
	}
}

/* ---- primitives ---- */

void
sweet_wpa_hmac_sha1(const uint8_t *key, size_t key_len, const uint8_t *d1, size_t l1,
    const uint8_t *d2, size_t l2, uint8_t out[20])
{
	SHA1_CTX c;
	uint8_t k[64], pad[64], inner[20];

	bzero(k, sizeof(k));
	if (key_len > 64) {
		SHA1Init(&c);
		SHA1Update(&c, key, key_len);
		SHA1Final(k, &c);
	} else {
		bcopy(key, k, key_len);
	}
	for (int i = 0; i < 64; i++) {
		pad[i] = k[i] ^ 0x36;
	}
	SHA1Init(&c);
	SHA1Update(&c, pad, 64);
	if (l1) {
		SHA1Update(&c, d1, l1);
	}
	if (l2) {
		SHA1Update(&c, d2, l2);
	}
	SHA1Final(inner, &c);
	for (int i = 0; i < 64; i++) {
		pad[i] = k[i] ^ 0x5c;
	}
	SHA1Init(&c);
	SHA1Update(&c, pad, 64);
	SHA1Update(&c, inner, 20);
	SHA1Final(out, &c);
	wipe(k, sizeof(k));
	wipe(pad, sizeof(pad));
	wipe(inner, sizeof(inner));
}

/* 802.11-2020 12.7.1.2: PRF-n(K, A, B) = first n bits of HMAC-SHA1(K, A | 0 | B | i), i = 0, 1, ... */
void
sweet_wpa_prf(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len,
    uint8_t *out, size_t out_len)
{
	uint8_t buf[128], h[20];
	size_t ll = strlen(label);
	size_t n = ll + 1 + data_len + 1;

	if (n > sizeof(buf)) {
		bzero(out, out_len);
		return;
	}
	bcopy(label, buf, ll);
	buf[ll] = 0;
	bcopy(data, buf + ll + 1, data_len);
	for (uint8_t i = 0; out_len; i++) {
		size_t take = out_len < 20 ? out_len : 20;
		buf[n - 1] = i;
		sweet_wpa_hmac_sha1(key, key_len, buf, n, NULL, 0, h);
		bcopy(h, out, take);
		out += take;
		out_len -= take;
	}
	wipe(buf, sizeof(buf));
	wipe(h, sizeof(h));
}

/* RFC 3394 key unwrap with a 128-bit KEK; out gets in_len - 8 bytes. 0, or EBADMSG on a bad length/IV */
int
sweet_wpa_aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t in_len, uint8_t *out)
{
	aes_decrypt_ctx ctx;
	uint8_t a[8], b[16], o[16];
	size_t n;
	int bad = 0;

	if (in_len < 24 || (in_len % 8) != 0) {
		return EBADMSG;
	}
	n = in_len / 8 - 1;
	bcopy(in, a, 8);
	bcopy(in + 8, out, n * 8);
	aes_decrypt_key128(kek, &ctx);
	for (int j = 5; j >= 0; j--) {
		for (size_t i = n; i >= 1; i--) {
			uint64_t t = (uint64_t)n * (uint64_t)j + i;
			for (int k = 0; k < 8; k++) {
				a[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			bcopy(a, b, 8);
			bcopy(out + (i - 1) * 8, b + 8, 8);
			aes_decrypt(b, o, &ctx);
			bcopy(o, a, 8);
			bcopy(o + 8, out + (i - 1) * 8, 8);
		}
	}
	for (int k = 0; k < 8; k++) {
		bad |= a[k] != 0xa6;
	}
	wipe(&ctx, sizeof(ctx));
	wipe(b, sizeof(b));
	wipe(o, sizeof(o));
	if (bad) {
		wipe(out, n * 8);
		return EBADMSG;
	}
	return 0;
}

int
sweet_wpa_pmk_from_passphrase(const char *pass, size_t pass_len, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32])
{
	uint8_t salt[36], u[20], t[20];

	if (pass_len < 8 || pass_len > 63 || ssid_len > 32) {
		return EINVAL;
	}
	bcopy(ssid, salt, ssid_len);
	for (uint8_t blk = 1; blk <= 2; blk++) {
		salt[ssid_len + 0] = 0;
		salt[ssid_len + 1] = 0;
		salt[ssid_len + 2] = 0;
		salt[ssid_len + 3] = blk;
		sweet_wpa_hmac_sha1((const uint8_t *)pass, pass_len, salt, ssid_len + 4, NULL, 0, u);
		bcopy(u, t, 20);
		for (int it = 1; it < 4096; it++) {
			sweet_wpa_hmac_sha1((const uint8_t *)pass, pass_len, u, 20, NULL, 0, u);
			for (int k = 0; k < 20; k++) {
				t[k] ^= u[k];
			}
		}
		bcopy(t, pmk + (blk - 1) * 20, blk == 1 ? 20 : 12);
	}
	wipe(u, sizeof(u));
	wipe(t, sizeof(t));
	return 0;
}

/* ---- RSN element ---- */

size_t
sweet_wpa_build_ie(const uint8_t *ie, size_t len, uint8_t *out, size_t out_max, uint32_t *group_cipher)
{
	size_t p = 2, cnt;
	uint32_t group;
	int ccmp = 0, psk = 0;
	uint16_t caps = 0;

	if (len < 8 || ie[0] != 0x30 || (size_t)ie[1] + 2 > len || ie[1] < 6 || be16(ie + 2) != 0x0100) {
		return 0;
	}
	len = (size_t)ie[1] + 2;
	p = 4;
	group = be32(ie + p);
	p += 4;
	if (group != SWEET_WPA_CIPHER_CCMP && group != SWEET_WPA_CIPHER_TKIP) {
		return 0;
	}
	if (p + 2 > len) {
		return 0;
	}
	cnt = ie[p] | (ie[p + 1] << 8);
	p += 2;
	if (p + cnt * 4 > len) {
		return 0;
	}
	for (size_t i = 0; i < cnt; i++, p += 4) {
		ccmp |= be32(ie + p) == SWEET_WPA_CIPHER_CCMP;
	}
	if (p + 2 > len) {
		return 0;
	}
	cnt = ie[p] | (ie[p + 1] << 8);
	p += 2;
	if (p + cnt * 4 > len) {
		return 0;
	}
	for (size_t i = 0; i < cnt; i++, p += 4) {
		psk |= be32(ie + p) == SWEET_WPA_AKM_PSK;
	}
	if (p + 2 <= len) {
		caps = (uint16_t)(ie[p] | (ie[p + 1] << 8));
	}
	/* MFPR (bit 7): the AP refuses stations without management frame protection, which we do not do */
	if (!ccmp || !psk || (caps & 0x0080) || out_max < 22) {
		return 0;
	}
	static const uint8_t tmpl[22] = {
		0x30, 20, 0x01, 0x00,
		0x00, 0x0f, 0xac, 0x04,         /* group, patched below */
		0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
		0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
		0x00, 0x00,
	};
	bcopy(tmpl, out, sizeof(tmpl));
	out[7] = (uint8_t)group;
	if (group_cipher) {
		*group_cipher = group;
	}
	return sizeof(tmpl);
}

/* ---- the handshakes ---- */

static void
wpa_fail(struct sweet_wpa *w, int err)
{
	int was = w->state;

	w->last_err = err;
	if (was == SWEET_WPA_WAIT_M1 || was == SWEET_WPA_WAIT_M3) {
		w->state = SWEET_WPA_FAILED;
		if (w->ops->done) {
			w->ops->done(w->arg, err);
		}
	}
}

static void
wpa_derive_ptk(struct sweet_wpa *w)
{
	uint8_t d[76], ptk[48];
	int a_lo = memcmp(w->aa, w->spa, 6) < 0;
	int n_lo = memcmp(w->anonce, w->snonce, 32) < 0;

	bcopy(a_lo ? w->aa : w->spa, d, 6);
	bcopy(a_lo ? w->spa : w->aa, d + 6, 6);
	bcopy(n_lo ? w->anonce : w->snonce, d + 12, 32);
	bcopy(n_lo ? w->snonce : w->anonce, d + 44, 32);
	sweet_wpa_prf(w->pmk, 32, "Pairwise key expansion", d, sizeof(d), ptk, sizeof(ptk));
	bcopy(ptk, w->kck, 16);
	bcopy(ptk + 16, w->kek, 16);
	bcopy(ptk + 32, w->tk, 16);
	w->ptk_valid = 1;
	wipe(ptk, sizeof(ptk));
}

static void
wpa_mic(const uint8_t kck[16], uint8_t *frame, size_t len)
{
	uint8_t h[20];

	bzero(frame + EK_MIC, 16);
	sweet_wpa_hmac_sha1(kck, 16, frame, len, NULL, 0, h);
	bcopy(h, frame + EK_MIC, 16);
}

static int
wpa_mic_ok(const uint8_t kck[16], const uint8_t *frame, size_t len)
{
	uint8_t copy[EK_DATA + 528], h[20];
	int ok;

	if (len > sizeof(copy)) {
		return 0;
	}
	bcopy(frame, copy, len);
	bzero(copy + EK_MIC, 16);
	sweet_wpa_hmac_sha1(kck, 16, copy, len, NULL, 0, h);
	ok = !ct_differ(h, frame + EK_MIC, 16);
	wipe(h, sizeof(h));
	return ok;
}

/* send an EAPOL-Key frame with our nonce (or zeros) and the given key data, MIC'd with the KCK */
static void
wpa_send(struct sweet_wpa *w, uint8_t eapol_ver, uint16_t info, const uint8_t replay[8],
    const uint8_t *nonce, const uint8_t *kd, size_t kd_len)
{
	uint8_t f[EK_DATA + SWEET_WPA_IE_MAX];
	size_t len = EK_DATA + kd_len;

	if (kd_len > SWEET_WPA_IE_MAX) {
		return;
	}
	bzero(f, len);
	f[0] = eapol_ver;
	f[1] = EAPOL_TYPE_KEY;
	put_be16(f + 2, (uint16_t)(len - EK_HDR));
	f[EK_TYPE] = DESC_RSN;
	put_be16(f + EK_INFO, info);
	bcopy(replay, f + EK_REPLAY, 8);
	if (nonce) {
		bcopy(nonce, f + EK_NONCE, 32);
	}
	put_be16(f + EK_DLEN, (uint16_t)kd_len);
	if (kd_len) {
		bcopy(kd, f + EK_DATA, kd_len);
	}
	wpa_mic(w->kck, f, len);
	w->tx++;
	w->ops->tx_eapol(w->arg, f, len);
}

/* key data elements: find the GTK KDE (dd len 00-0f-ac 01) and the RSN element */
static int
wpa_parse_kd(const uint8_t *kd, size_t len, const uint8_t **gtk, size_t *gtk_len, unsigned *gtk_idx,
    const uint8_t **rsn, size_t *rsn_len)
{
	size_t p = 0;

	*gtk = NULL;
	*rsn = NULL;
	while (p + 2 <= len) {
		uint8_t id = kd[p], l = kd[p + 1];
		if (id == 0xdd && l == 0) {
			break;          /* padding */
		}
		if (p + 2 + l > len) {
			return EBADMSG;
		}
		if (id == 0x30) {
			*rsn = kd + p;
			*rsn_len = (size_t)l + 2;
		} else if (id == 0xdd && l >= 6 && kd[p + 2] == 0x00 && kd[p + 3] == 0x0f && kd[p + 4] == 0xac &&
		    kd[p + 5] == 0x01) {
			if (l < 6 + 16 || l > 6 + 32) {
				return EBADMSG;
			}
			*gtk_idx = kd[p + 6] & 3;
			*gtk = kd + p + 8;
			*gtk_len = (size_t)l - 6;
		}
		p += 2 + (size_t)l;
	}
	return 0;
}

static int
wpa_install_gtk(struct sweet_wpa *w, const uint8_t *gtk, size_t gtk_len, unsigned idx, const uint8_t rsc[8])
{
	size_t want = w->group_cipher == SWEET_WPA_CIPHER_TKIP ? 32 : 16;

	if (gtk_len != want || idx == 0) {
		return EBADMSG;
	}
	w->gtk_idx = idx;
	return w->ops->install_key(w->arg, 0, idx, w->group_cipher, gtk, gtk_len, rsc);
}

void
sweet_wpa_start(struct sweet_wpa *w, const struct sweet_wpa_ops *ops, void *arg, const uint8_t pmk[32],
    const uint8_t aa[6], const uint8_t spa[6], const uint8_t *own_ie, size_t own_ie_len,
    const uint8_t *ap_ie, size_t ap_ie_len, uint32_t group_cipher)
{
	wipe(w, sizeof(*w));
	w->ops = ops;
	w->arg = arg;
	bcopy(pmk, w->pmk, 32);
	bcopy(aa, w->aa, 6);
	bcopy(spa, w->spa, 6);
	w->own_ie_len = (uint8_t)(own_ie_len > SWEET_WPA_IE_MAX ? 0 : own_ie_len);
	bcopy(own_ie, w->own_ie, w->own_ie_len);
	w->ap_ie_len = (uint8_t)(ap_ie_len > SWEET_WPA_IE_MAX ? 0 : ap_ie_len);
	if (w->ap_ie_len) {
		bcopy(ap_ie, w->ap_ie, w->ap_ie_len);
	}
	w->group_cipher = group_cipher;
	w->state = SWEET_WPA_WAIT_M1;
}

void
sweet_wpa_stop(struct sweet_wpa *w)
{
	const struct sweet_wpa_ops *ops = w->ops;
	void *arg = w->arg;

	wipe(w, sizeof(*w));
	w->ops = ops;
	w->arg = arg;
}

int
sweet_wpa_rx(struct sweet_wpa *w, const uint8_t *f, size_t len)
{
	uint16_t info, dlen;
	uint8_t kd[512];
	const uint8_t *gtk, *rsn;
	size_t gtk_len = 0, rsn_len = 0, kd_len;
	unsigned gidx = 0;
	int err;

	if (w->state == SWEET_WPA_IDLE || w->state == SWEET_WPA_FAILED) {
		return ENOTCONN;
	}
	w->rx++;
	if (len < EK_DATA || f[1] != EAPOL_TYPE_KEY || f[EK_TYPE] != DESC_RSN) {
		return EBADMSG;
	}
	if ((size_t)be16(f + 2) + EK_HDR > len) {
		return EBADMSG;
	}
	len = (size_t)be16(f + 2) + EK_HDR;         /* drop link-layer padding */
	info = be16(f + EK_INFO);
	dlen = be16(f + EK_DLEN);
	if ((size_t)EK_DATA + dlen > len || (info & KI_VER_MASK) != KI_VER_AES || !(info & KI_ACK) ||
	    (info & (KI_REQUEST | KI_ERROR))) {
		return EBADMSG;
	}
	if (w->replay_valid && memcmp(f + EK_REPLAY, w->replay, 8) <= 0) {
		w->replay_bad++;
		return EALREADY;
	}

	if ((info & KI_PAIRWISE) && !(info & KI_MIC)) {
		/* message 1/4: new SNonce, PTK, message 2/4 carrying our RSN element */
		if (w->state != SWEET_WPA_WAIT_M1 && w->state != SWEET_WPA_WAIT_M3) {
			return EALREADY;        /* a new 4-way handshake (PTK rekey) is not supported */
		}
		bcopy(f + EK_NONCE, w->anonce, 32);
		w->ops->random(w->snonce, 32);
		wpa_derive_ptk(w);
		wpa_send(w, f[0], KI_VER_AES | KI_PAIRWISE | KI_MIC, f + EK_REPLAY, w->snonce, w->own_ie, w->own_ie_len);
		w->state = SWEET_WPA_WAIT_M3;
		return 0;
	}
	if (!(info & KI_MIC) || !w->ptk_valid) {
		return EBADMSG;
	}
	if (!wpa_mic_ok(w->kck, f, len)) {
		w->mic_bad++;
		return EAUTH;
	}
	bcopy(f + EK_REPLAY, w->replay, 8);
	w->replay_valid = 1;

	/* key data: AES key wrap with the KEK */
	if (!(info & KI_ENC_DATA) || dlen < 24 || dlen > sizeof(kd) + 8 || (dlen % 8)) {
		wpa_fail(w, EBADMSG);
		return EBADMSG;
	}
	if ((err = sweet_wpa_aes_unwrap(w->kek, f + EK_DATA, dlen, kd)) != 0) {
		wpa_fail(w, err);
		return err;
	}
	kd_len = dlen - 8u;
	if ((err = wpa_parse_kd(kd, kd_len, &gtk, &gtk_len, &gidx, &rsn, &rsn_len)) != 0 || !gtk) {
		wipe(kd, sizeof(kd));
		wpa_fail(w, err ? err : ENOENT);
		return err ? err : ENOENT;
	}

	if (info & KI_PAIRWISE) {
		/* message 3/4 */
		if (w->state == SWEET_WPA_DONE && (info & KI_INSTALL) && !ct_differ(f + EK_NONCE, w->anonce, 32)) {
			/* our message 4/4 was lost and the AP retried 3/4: answer again, keys stay as installed */
			wipe(kd, sizeof(kd));
			wpa_send(w, f[0], KI_VER_AES | KI_PAIRWISE | KI_MIC | KI_SECURE, f + EK_REPLAY, NULL, NULL, 0);
			return 0;
		}
		if (w->state != SWEET_WPA_WAIT_M3 || !(info & KI_INSTALL)) {
			wipe(kd, sizeof(kd));
			return EALREADY;
		}
		if (ct_differ(f + EK_NONCE, w->anonce, 32) ||
		    (w->ap_ie_len && rsn && (rsn_len != w->ap_ie_len || memcmp(rsn, w->ap_ie, rsn_len)))) {
			wipe(kd, sizeof(kd));
			wpa_fail(w, EPROTO);
			return EPROTO;
		}
		wpa_send(w, f[0], KI_VER_AES | KI_PAIRWISE | KI_MIC | KI_SECURE, f + EK_REPLAY, NULL, NULL, 0);
		static const uint8_t zero_rsc[8];
		err = w->ops->install_key(w->arg, 1, 0, SWEET_WPA_CIPHER_CCMP, w->tk, 16, zero_rsc);
		if (!err) {
			err = wpa_install_gtk(w, gtk, gtk_len, gidx, f + EK_RSC);
		}
		wipe(kd, sizeof(kd));
		if (err) {
			wpa_fail(w, err);
			return err;
		}
		w->state = SWEET_WPA_DONE;
		if (w->ops->done) {
			w->ops->done(w->arg, 0);
		}
		return 0;
	}

	/* group key message 1/2 (rekey) */
	if (w->state != SWEET_WPA_DONE || !(info & KI_SECURE)) {
		wipe(kd, sizeof(kd));
		return EALREADY;
	}
	err = wpa_install_gtk(w, gtk, gtk_len, gidx, f + EK_RSC);
	wipe(kd, sizeof(kd));
	if (err) {
		w->last_err = err;
		return err;
	}
	w->rekeys++;
	wpa_send(w, f[0], KI_VER_AES | KI_MIC | KI_SECURE, f + EK_REPLAY, NULL, NULL, 0);
	return 0;
}
#endif /* !KERNEL || ARM64_BOARD_CONFIG_SWEET */
