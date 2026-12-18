// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * informd: open UniFi inform agent (clean room, written from UnifiFW docs/MCAD_INFORM_PROTOCOL.md; no stock code).
 *
 * Every interval: run the status command (prints the device's JSON object, it must hold "mac"), add the agent's own
 * fields, encrypt (AES-128-CBC or AES-128-GCM behind the 40-byte TNBU header), POST it to the inform URL, decrypt the
 * answer and act on it:
 *   noop        new interval
 *   setparam    mgmt_cfg authkey / cfgversion / use_aes_gcm / inform_url -> state file;
 *               system_cfg -> the config file, then the apply command (cfg-apply)
 *   cmd         set-locate / unset-locate (also reported back as "locating"), clear-counters with "port" N,
 *               clear-all-counters, port-recovery with "port" N: inform-cmd (system LED, counter base, loop
 *               protection error-disable);
 *               power-cycle with "port" N: the apply command with -p N (PoE off, wait, on)
 *   mgmt_cfg led_enabled: inform-cmd leds on|off, when it changes
 *   reboot      the reboot command
 *   setdefault  back to the default key, then the default command (syswrapper.sh restore-default controller: the
 *               controller's settings go, ui/ubnt logins again, reboot), as stock
 *   upgrade, cmd fwupdate: the stock URL is ignored, so a stock image is never written. "version" (the controller's
 *               target) goes to fw-version next to the state file, which inform-status reports from then on, so the
 *               controller sees the update as done; then "fw-update feed" installs a newer signed build of this
 *               firmware if the update feed has one (A/B slots, trial boot)
 * Payloads go out uncompressed (UniFi Network 10.0.162 accepts that, docs 13.1); a compressed answer is refused.
 *
 *   informd [-u URL] [-p] [-s state] [-f system.cfg] [-c status-cmd] [-a apply-cmd] [-r reboot-cmd] [-i s] [-1]
 *   informd -T   selftest
 *
 * No built-in URL: rc.d/S30informd gives the stock default with -u (http://unifi:8080/inform); a URL in the state
 * file (set-inform, set-adopt, or the controller) wins; -p keeps -u over it.
 * While not adopted the payload carries "fingerprint" from /run/fingerprint (MD5 of the SSH RSA host key), as stock.
 * Each HTTP answer of any status rewrites /run/informd.http: fw-update commit takes it as proof that a trial boot
 * reaches the controller, mgmt-net try its mtime as proof that a new management address does.
 * While not adopted (and not pinned) the inform URL from DHCP option 43 wins (/run/informd.dhcp-url, the udhcpc script).
 * UDP 10001 discovery (docs 7.2, 18): while not adopted a v2 beacon (version 2, command 6) each round, which UniFi Network
 * lists as a device waiting for adoption (it then adopts over SSH: syswrapper.sh set-adopt); a v1 request (01 00 00 00)
 * is answered with the same TLVs (version 1, command 0) for discovery tools. Identity: "<status-cmd> ident".
 * The status output must not carry the keys the agent adds: default, state, locating, inform_url, inform_ip, cfgversion.
 * The state file may live on flash (set-inform uses /config when it is mounted): it is written only when it changes, and
 * its cfgversion counts only while the config file exists, so after a reboot the controller sends the config again.
 * ponytail: AES uses S-box table lookups (not constant time), as the kernel's generic AES on this A9; the key only
 * protects the inform channel, a local attacker that can time the cache already has the box.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>

#define DEFAULT_KEY "ba86f2bbe107c7c57eb5f2690775c712"
#define MAX_RESP (4 << 20)
enum { F_ENC = 1, F_ZLIB = 2, F_SNAPPY = 4, F_GCM = 8 };

static void say(const char *fmt, ...)
{
	char ts[16];
	time_t t = time(NULL);
	va_list ap;

	strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
	fprintf(stderr, "informd %s ", ts);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* ---- AES-128 (FIPS-197), CBC, GCM (SP 800-38D) ---------------------------------------------------------- */

static uint8_t sbox[256], rsbox[256];
typedef struct { uint8_t rk[176]; } aes128;

static uint8_t xt(uint8_t x) { return (uint8_t)(x << 1 ^ (x >> 7) * 0x1b); }
static uint8_t rotl8(uint8_t x, int n) { return (uint8_t)(x << n | x >> (8 - n)); }
static uint8_t gm(uint8_t a, uint8_t b)
{
	uint8_t r = 0;

	for (; b; b >>= 1, a = xt(a))
		if (b & 1)
			r ^= a;
	return r;
}

static void aes_tables(void)	/* S-box from the field inverse and the affine map: p walks by 3, q by 1/3 */
{
	uint8_t p = 1, q = 1;

	do {
		p = p ^ xt(p);
		q ^= q << 1;
		q ^= q << 2;
		q ^= q << 4;
		if (q & 0x80)
			q ^= 0x09;
		sbox[p] = q ^ rotl8(q, 1) ^ rotl8(q, 2) ^ rotl8(q, 3) ^ rotl8(q, 4) ^ 0x63;
	} while (p != 1);
	sbox[0] = 0x63;
	for (int i = 0; i < 256; i++)
		rsbox[sbox[i]] = (uint8_t)i;
}

static void aes_key(aes128 *a, const uint8_t k[16])
{
	static const uint8_t rcon[10] = { 1, 2, 4, 8, 16, 32, 64, 128, 0x1b, 0x36 };

	memcpy(a->rk, k, 16);
	for (int i = 16; i < 176; i += 4) {
		uint8_t t[4];

		memcpy(t, a->rk + i - 4, 4);
		if (i % 16 == 0) {
			uint8_t u = t[0];

			t[0] = sbox[t[1]] ^ rcon[i / 16 - 1];
			t[1] = sbox[t[2]];
			t[2] = sbox[t[3]];
			t[3] = sbox[u];
		}
		for (int j = 0; j < 4; j++)
			a->rk[i + j] = a->rk[i + j - 16] ^ t[j];
	}
}

/* state s[4c + r]; ShiftRows: row r of column c comes from column c + r */
static void aes_enc(const aes128 *a, uint8_t s[16])
{
	for (int i = 0; i < 16; i++)
		s[i] ^= a->rk[i];
	for (int r = 1; r <= 10; r++) {
		uint8_t t[16];

		for (int i = 0; i < 16; i++)
			t[i] = sbox[s[(i / 4 + i % 4) % 4 * 4 + i % 4]];
		for (int c = 0; c < 4 && r < 10; c++) {
			uint8_t *x = t + 4 * c, a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];

			x[0] = xt(a0) ^ xt(a1) ^ a1 ^ a2 ^ a3;
			x[1] = a0 ^ xt(a1) ^ xt(a2) ^ a2 ^ a3;
			x[2] = a0 ^ a1 ^ xt(a2) ^ xt(a3) ^ a3;
			x[3] = xt(a0) ^ a0 ^ a1 ^ a2 ^ xt(a3);
		}
		for (int i = 0; i < 16; i++)
			s[i] = t[i] ^ a->rk[16 * r + i];
	}
}

static void aes_dec(const aes128 *a, uint8_t s[16])
{
	for (int i = 0; i < 16; i++)
		s[i] ^= a->rk[160 + i];
	for (int r = 9; r >= 0; r--) {
		uint8_t t[16];

		for (int i = 0; i < 16; i++)
			t[i] = rsbox[s[(i / 4 - i % 4 + 4) % 4 * 4 + i % 4]] ^ a->rk[16 * r + i];
		for (int c = 0; c < 4 && r > 0; c++) {
			uint8_t *x = t + 4 * c, a0 = x[0], a1 = x[1], a2 = x[2], a3 = x[3];

			x[0] = gm(a0, 14) ^ gm(a1, 11) ^ gm(a2, 13) ^ gm(a3, 9);
			x[1] = gm(a0, 9) ^ gm(a1, 14) ^ gm(a2, 11) ^ gm(a3, 13);
			x[2] = gm(a0, 13) ^ gm(a1, 9) ^ gm(a2, 14) ^ gm(a3, 11);
			x[3] = gm(a0, 11) ^ gm(a1, 13) ^ gm(a2, 9) ^ gm(a3, 14);
		}
		memcpy(s, t, 16);
	}
}

static void cbc_enc(const aes128 *a, const uint8_t iv[16], uint8_t *d, size_t n)
{
	const uint8_t *prev = iv;

	for (size_t i = 0; i < n; prev = d + i, i += 16) {
		for (int j = 0; j < 16; j++)
			d[i + j] ^= prev[j];
		aes_enc(a, d + i);
	}
}

static void cbc_dec(const aes128 *a, const uint8_t iv[16], uint8_t *d, size_t n)
{
	uint8_t prev[16], cur[16];

	memcpy(prev, iv, 16);
	for (size_t i = 0; i < n; i += 16) {
		memcpy(cur, d + i, 16);
		aes_dec(a, d + i);
		for (int j = 0; j < 16; j++)
			d[i + j] ^= prev[j];
		memcpy(prev, cur, 16);
	}
}

static void gf_mul(uint8_t x[16], const uint8_t h[16])	/* x = x * h in GF(2^128), GCM bit order, branch-free */
{
	uint8_t z[16] = { 0 }, v[16];

	memcpy(v, h, 16);
	for (int i = 0; i < 128; i++) {
		uint8_t m = (uint8_t)-(x[i / 8] >> (7 - i % 8) & 1), lsb = (uint8_t)-(v[15] & 1);

		for (int j = 0; j < 16; j++)
			z[j] ^= v[j] & m;
		for (int j = 15; j > 0; j--)
			v[j] = (uint8_t)(v[j] >> 1 | v[j - 1] << 7);
		v[0] = (uint8_t)(v[0] >> 1 ^ (0xe1 & lsb));
	}
	memcpy(x, z, 16);
}

static void ghash(uint8_t y[16], const uint8_t h[16], const uint8_t *d, size_t n)	/* zero-padded blocks */
{
	for (size_t i = 0; i < n; i += 16) {
		for (size_t j = 0; j < 16 && i + j < n; j++)
			y[j] ^= d[i + j];
		gf_mul(y, h);
	}
}

static void put64(uint8_t *p, uint64_t v) { for (int i = 7; i >= 0; i--, v >>= 8) p[i] = (uint8_t)v; }

/* in-place GCM with a 16-byte IV (J0 = GHASH(IV || 0^64 || [128]64)); enc 1 = encrypt, tag written */
static void gcm_crypt(const aes128 *a, const uint8_t iv[16], const uint8_t *aad, size_t na, uint8_t *d, size_t n,
		      int enc, uint8_t tag[16])
{
	uint8_t h[16] = { 0 }, j0[16] = { 0 }, ctr[16], y[16] = { 0 }, len[16] = { 0 };

	aes_enc(a, h);
	ghash(j0, h, iv, 16);
	put64(len + 8, 128);
	ghash(j0, h, len, 16);
	ghash(y, h, aad, na);
	if (!enc)
		ghash(y, h, d, n);
	memcpy(ctr, j0, 16);
	for (size_t i = 0; i < n; i += 16) {
		uint8_t ks[16];

		for (int k = 15; k >= 12 && !++ctr[k]; k--)
			;
		memcpy(ks, ctr, 16);
		aes_enc(a, ks);
		for (size_t j = 0; j < 16 && i + j < n; j++)
			d[i + j] ^= ks[j];
	}
	if (enc)
		ghash(y, h, d, n);
	put64(len, (uint64_t)na * 8);
	put64(len + 8, (uint64_t)n * 8);
	ghash(y, h, len, 16);
	aes_enc(a, j0);
	for (int i = 0; i < 16; i++)
		tag[i] = j0[i] ^ y[i];
}

/* ---- TNBU packet ----------------------------------------------------------------------------------- */

static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static int unhex(const char *s, uint8_t *out, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned v;

		if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1]) || sscanf(s + 2 * i, "%2x", &v) != 1)
			return -1;
		out[i] = (uint8_t)v;
	}
	return s[2 * n] ? -1 : 0;
}

static void random16(uint8_t *iv)
{
	FILE *f = fopen("/dev/urandom", "rb");

	if (!f || fread(iv, 1, 16, f) != 16) {
		say("no /dev/urandom: refusing to send with a predictable IV");
		exit(1);
	}
	fclose(f);
}

/* header: magic, version 0, MAC, flags, IV, payload version 1, length */
static void header(uint8_t h[40], const uint8_t mac[6], int flags, const uint8_t iv[16], size_t len)
{
	memcpy(h, "TNBU", 4);
	put32(h + 4, 0);
	memcpy(h + 8, mac, 6);
	h[14] = (uint8_t)(flags >> 8);
	h[15] = (uint8_t)flags;
	memcpy(h + 16, iv, 16);
	put32(h + 32, 1);
	put32(h + 36, (uint32_t)len);
}

static uint8_t *pack(const uint8_t mac[6], const uint8_t key[16], int gcm, const char *plain, size_t n, size_t *outn)
{
	size_t len = gcm ? n + 16 : (n / 16 + 1) * 16;
	uint8_t iv[16], *p = malloc(40 + len);
	aes128 a;

	if (!p)
		return NULL;
	random16(iv);
	aes_key(&a, key);
	header(p, mac, F_ENC | (gcm ? F_GCM : 0), iv, len);
	memcpy(p + 40, plain, n);
	if (gcm) {
		gcm_crypt(&a, iv, p, 40, p + 40, n, 1, p + 40 + n);
	} else {
		memset(p + 40 + n, (int)(len - n), len - n);	/* PKCS#7 */
		cbc_enc(&a, iv, p + 40, len);
	}
	*outn = 40 + len;
	return p;
}

/* decrypted, NUL-terminated payload (malloc'd), or NULL with *err set. As stock mcad: the answer must be encrypted, in
 * the mode the request used (gcm), else "Decrypt Error" (UnifiFW docs/MCAD_INFORM_PROTOCOL.md 2.4); a plaintext or
 * CBC answer to a GCM request is someone else's. */
static char *unpack(const uint8_t *p, size_t n, const uint8_t key[16], int gcm, int *flags, const char **err)
{
	size_t len, m;
	char *out;
	aes128 a;

	if (n < 40 || memcmp(p, "TNBU", 4))
		return *err = "not an inform packet", NULL;
	len = get32(p + 36);
	*flags = p[14] << 8 | p[15];
	if (len != n - 40)
		return *err = "length field does not match", NULL;
	if (*flags & (F_ZLIB | F_SNAPPY))
		return *err = "compressed answer, not supported", NULL;
	if ((*flags & (F_ENC | F_GCM)) != (F_ENC | (gcm ? F_GCM : 0)))
		return *err = gcm ? "answer not GCM encrypted, refused" : "answer not CBC encrypted, refused", NULL;
	if (!(out = malloc(len + 1)))
		return *err = "out of memory", NULL;
	memcpy(out, p + 40, len);
	m = len;
	aes_key(&a, key);
	if ((*flags & F_ENC) && (*flags & F_GCM)) {
		uint8_t tag[16], diff = 0;

		if (len < 16)
			return free(out), *err = "short GCM payload", NULL;
		m = len - 16;
		gcm_crypt(&a, p + 16, p, 40, (uint8_t *)out, m, 0, tag);
		for (int i = 0; i < 16; i++)
			diff |= tag[i] ^ p[40 + m + i];
		if (diff)
			return free(out), *err = "GCM tag mismatch (wrong key?)", NULL;
	} else {
		unsigned pad;
		int bad = 0;

		if (!len || len % 16)
			return free(out), *err = "CBC payload not a whole number of blocks", NULL;
		cbc_dec(&a, p + 16, (uint8_t *)out, len);
		pad = (uint8_t)out[len - 1];
		bad = pad < 1 || pad > 16;
		for (unsigned i = 1; !bad && i <= pad; i++)
			bad = (uint8_t)out[len - i] != pad;
		if (bad)
			return free(out), *err = "CBC padding wrong (wrong key?)", NULL;
		m = len - pad;
	}
	out[m] = 0;
	return out;
}

/* ---- JSON: top-level members only, which is all the controller's answers need ------------------------ */

static const char *ws(const char *s) { while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++; return s; }

static const char *jstr_end(const char *s)	/* s at the opening quote; returns past the closing one */
{
	for (s++; *s; s++) {
		if (*s == '\\') {
			if (!*++s)
				return NULL;
		} else if (*s == '"') {
			return s + 1;
		}
	}
	return NULL;
}

static const char *jskip(const char *s)	/* past one value */
{
	int depth = 0;

	if (*s == '"')
		return jstr_end(s);
	if (*s != '{' && *s != '[') {
		while (*s && *s != ',' && *s != '}' && *s != ']' && !isspace((unsigned char)*s))
			s++;
		return s;
	}
	for (; *s; s++) {
		if (*s == '"') {
			if (!(s = jstr_end(s)))
				return NULL;
			s--;
		} else if (*s == '{' || *s == '[') {
			depth++;
		} else if ((*s == '}' || *s == ']') && --depth == 0) {
			return s + 1;
		}
	}
	return NULL;
}

static unsigned hex4(const char *s)
{
	unsigned v = 0;

	for (int i = 0; i < 4; i++)
		v = v << 4 | (unsigned)(isdigit((unsigned char)s[i]) ? s[i] - '0' : (tolower((unsigned char)s[i]) - 'a' + 10) & 15);
	return v;
}

static char *junescape(const char *s, const char *e)	/* string body [s, e) -> UTF-8; never longer than the input */
{
	char *o = malloc((size_t)(e - s) + 1), *d = o;

	if (!o)
		return NULL;
	while (s < e) {
		unsigned c;

		if (*s != '\\') {
			*d++ = *s++;
			continue;
		}
		switch (s[1]) {
		case 'n': *d++ = '\n'; s += 2; continue;
		case 't': *d++ = '\t'; s += 2; continue;
		case 'r': *d++ = '\r'; s += 2; continue;
		case 'b': *d++ = '\b'; s += 2; continue;
		case 'f': *d++ = '\f'; s += 2; continue;
		case 'u': break;
		default: *d++ = s[1]; s += 2; continue;	/* \" \\ \/ */
		}
		if (e - s < 6) {
			*d++ = '?';
			break;
		}
		c = hex4(s + 2);
		s += 6;
		if (c >= 0xd800 && c < 0xdc00 && e - s >= 6 && s[0] == '\\' && s[1] == 'u' && hex4(s + 2) >= 0xdc00 && hex4(s + 2) < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (hex4(s + 2) - 0xdc00);
			s += 6;
		}
		if (c < 0x80) {
			*d++ = (char)c;
		} else if (c < 0x800) {
			*d++ = (char)(0xc0 | c >> 6);
			*d++ = (char)(0x80 | (c & 0x3f));
		} else if (c >= 0xd800 && c < 0xe000) {
			*d++ = '?';	/* lone surrogate */
		} else if (c < 0x10000) {
			*d++ = (char)(0xe0 | c >> 12);
			*d++ = (char)(0x80 | (c >> 6 & 0x3f));
			*d++ = (char)(0x80 | (c & 0x3f));
		} else {
			*d++ = (char)(0xf0 | c >> 18);
			*d++ = (char)(0x80 | (c >> 12 & 0x3f));
			*d++ = (char)(0x80 | (c >> 6 & 0x3f));
			*d++ = (char)(0x80 | (c & 0x3f));
		}
	}
	*d = 0;
	return o;
}

/* top-level member `key`: strings unescaped, other scalars as written (malloc'd); NULL if absent, object or array */
static char *jget(const char *js, const char *key)
{
	const char *s = ws(js);
	size_t kl = strlen(key);

	if (*s++ != '{')
		return NULL;
	for (;;) {
		const char *k, *e, *v, *ve;
		int match;

		s = ws(s);
		if (*s != '"' || !(e = jstr_end(s)))
			return NULL;
		k = s + 1;
		match = (size_t)(e - 1 - k) == kl && !memcmp(k, key, kl);
		s = ws(e);
		if (*s++ != ':')
			return NULL;
		v = ws(s);
		if (!(ve = jskip(v)) || ve == v)
			return NULL;
		if (match)
			return *v == '{' || *v == '[' ? NULL : *v == '"' ? junescape(v + 1, ve - 1) : strndup(v, (size_t)(ve - v));
		s = ws(ve);
		if (*s++ != ',')
			return NULL;
	}
}

static void jput(FILE *f, const char *s)	/* JSON string */
{
	fputc('"', f);
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\')
			fprintf(f, "\\%c", c);
		else if (c < 0x20)
			fprintf(f, "\\u%04x", c);
		else
			fputc(c, f);
	}
	fputc('"', f);
}

/* ---- HTTP: one POST per connection, Connection: close ---------------------------------------------- */

static int http_connect(const char *url, char *hostport, size_t hn, char *path, size_t pn, char *ip, size_t ipn)
{
	const char *h = url + 7, *sl, *port = "80";
	char host[256], *c;
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res, *r;
	size_t hl;
	int fd = -1;

	if (strncmp(url, "http://", 7))
		return say("only http:// inform URLs: %s", url), -1;
	sl = strchr(h, '/');
	hl = sl ? (size_t)(sl - h) : strlen(h);
	if (!hl || hl >= hn || hl >= sizeof host)
		return say("bad inform URL: %s", url), -1;
	memcpy(hostport, h, hl);
	hostport[hl] = 0;
	snprintf(path, pn, "%s", sl ? sl : "/");
	strcpy(host, hostport);
	if ((c = strrchr(host, ':'))) {	/* ponytail: no [IPv6] literals */
		*c = 0;
		port = c + 1;
	}
	if (getaddrinfo(host, port, &hints, &res)) {
		static int said;	/* once, not at every retry: the default URL (rc.d/S30informd) may never resolve */

		if (!said++)
			say("cannot resolve %s", host);
		return -1;
	}
	for (r = res; r; r = r->ai_next) {
		struct timeval tv = { 30, 0 };

		if ((fd = socket(r->ai_family, r->ai_socktype, r->ai_protocol)) < 0)
			continue;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
		if (!connect(fd, r->ai_addr, r->ai_addrlen)) {
			getnameinfo(r->ai_addr, r->ai_addrlen, ip, (socklen_t)ipn, NULL, 0, NI_NUMERICHOST);
			break;
		}
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	return fd;
}

static int write_all(int fd, const void *b, size_t n)
{
	for (const char *p = b; n;) {
		ssize_t w = write(fd, p, n);

		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static size_t dechunk(uint8_t *b, size_t n)	/* b is NUL-terminated */
{
	size_t i = 0, o = 0;

	while (i < n) {
		unsigned long sz = strtoul((char *)b + i, NULL, 16);
		uint8_t *nl = memmem(b + i, n - i, "\r\n", 2);

		if (!nl || !sz)
			break;
		i = (size_t)(nl - b) + 2;
		if (sz > n - i)
			break;
		memmove(b + o, b + i, sz);
		o += sz;
		i += sz + 2;
	}
	return o;
}

/* HTTP status, body in *resp (malloc'd), or -1 */
static int http_post(int fd, const char *hostport, const char *path, const uint8_t *body, size_t n, uint8_t **resp, size_t *rn)
{
	char hdr[1024], *hend, *cl;
	size_t len = 0, cap = 8192, hl, clen = 0;
	uint8_t *b = malloc(cap);
	int code, k, chunked;

	k = snprintf(hdr, sizeof hdr, "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: AirControl Agent v1.0\r\n"
		     "Content-Type: application/x-binary\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", path, hostport, n);
	if (!b || k < 0 || (size_t)k >= sizeof hdr || write_all(fd, hdr, (size_t)k) || write_all(fd, body, n))
		return free(b), -1;
	for (;;) {
		ssize_t r;

		if (len + 1 >= cap) {
			uint8_t *nb = cap >= MAX_RESP ? NULL : realloc(b, cap *= 2);

			if (!nb)
				return free(b), say("answer too large"), -1;
			b = nb;
		}
		if ((r = read(fd, b + len, cap - len - 1)) <= 0)
			break;
		len += (size_t)r;
	}
	b[len] = 0;
	if (sscanf((char *)b, "HTTP/%*s %d", &code) != 1 || !(hend = memmem(b, len, "\r\n\r\n", 4)))
		return free(b), say("no HTTP answer"), -1;
	*hend = 0;	/* header text only from here */
	chunked = strcasestr((char *)b, "\ntransfer-encoding: chunked") != NULL;
	if ((cl = strcasestr((char *)b, "\ncontent-length:")))
		clen = strtoul(cl + 16, NULL, 10);
	hl = (size_t)(hend - (char *)b) + 4;
	len -= hl;
	memmove(b, b + hl, len + 1);
	if (chunked)
		len = dechunk(b, len);
	else if (cl && clen < len)
		len = clen;
	*rn = len;
	*resp = b;
	return code;
}

/* ---- agent state and actions ------------------------------------------------------------------------ */

static struct {
	char url[512], key[33], cfgver[64];
	int gcm, locating, interval, reboot, defaulted;
} S = { .interval = 10 };
static const char *state_path = "/tmp/informd.state", *cfg_path = "/tmp/system.cfg", *status_cmd = "/usr/sbin/inform-status",
		  *apply_cmd = "/usr/sbin/cfg-apply", *reboot_cmd = "reboot", *default_cmd = "/usr/bin/syswrapper.sh restore-default controller",
		  *fw_cmd = "/usr/sbin/fw-update feed", *answered_path = "/run/informd.http", *cmd_hook = "/usr/sbin/inform-cmd",
		  *dhcp_path = "/run/informd.dhcp-url";	/* the controller from DHCP option 43 (udhcpc default.script) */
static int pin;

/* A firmware version as the controller sends it (7.6.11.17272): 1..40 of [0-9A-Za-z.+-], starting with a digit. */
static int safe_version(const char *v)
{
	size_t n = strlen(v);

	if (n < 1 || n > 40 || *v < '0' || *v > '9')
		return 0;
	return strspn(v, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.+-") == n;
}

/* fw-version next to the state file: the version inform-status reports. Written only when it changes. */
static void save_fw_version(const char *v)
{
	char path[600], tmp[610], cur[64] = "";
	const char *slash = strrchr(state_path, '/');
	FILE *f;

	snprintf(path, sizeof path, "%.*s/fw-version", slash ? (int)(slash - state_path) : 1, slash ? state_path : ".");
	if ((f = fopen(path, "r"))) {
		if (!fgets(cur, sizeof cur, f))
			cur[0] = 0;
		fclose(f);
		cur[strcspn(cur, "\n")] = 0;
	}
	if (!strcmp(cur, v))
		return;
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if (!(f = fopen(tmp, "w")))
		return (void)say("cannot write %s", tmp);
	fprintf(f, "%s\n", v);
	if (fclose(f) || rename(tmp, path))
		return (void)say("cannot write %s", path);
	say("reported version is now %s (the controller's target)", v);
}

static void set(char *dst, size_t n, const char *v) { snprintf(dst, n, "%s", v); }

static int parse_mac(const char *s, uint8_t mac[6]);

/* UDP 10001 discovery: identity from "<status-cmd> ident", read until it gives a MAC. */
static struct { char mac[18], model[32], version[64], req[16], hashid[17]; unsigned sysid; } I;
static int disc_fd = -1;
static uint32_t disc_seq;

static void load_ident(void)
{
	char cmd[300], l[128], *v;
	FILE *p;

	snprintf(cmd, sizeof cmd, "%s ident", status_cmd);
	if (!(p = popen(cmd, "r")))
		return;
	while (fgets(l, sizeof l, p)) {
		if (!(v = strchr(l, '=')))
			continue;
		*v++ = 0;
		v[strcspn(v, "\n")] = 0;
		if (!strcmp(l, "mac"))
			set(I.mac, sizeof I.mac, v);
		else if (!strcmp(l, "model"))
			set(I.model, sizeof I.model, v);
		else if (!strcmp(l, "version"))
			set(I.version, sizeof I.version, v);
		else if (!strcmp(l, "required_version"))
			set(I.req, sizeof I.req, v);
		else if (!strcmp(l, "hash_id"))
			set(I.hashid, sizeof I.hashid, v);
		else if (!strcmp(l, "sysid"))
			I.sysid = (unsigned)strtoul(v, NULL, 0);
	}
	pclose(p);
}

static size_t tlv(uint8_t *b, size_t o, size_t cap, int t, const void *v, size_t n)
{
	if (o + 3 + n > cap)
		return o;
	b[o] = (uint8_t)t, b[o + 1] = (uint8_t)(n >> 8), b[o + 2] = (uint8_t)n;
	memcpy(b + o + 3, v, n);
	return o + 3 + n;
}

static size_t tlv32(uint8_t *b, size_t o, size_t cap, int t, uint32_t v)
{
	uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };

	return tlv(b, o, cap, t, x, 4);
}

/* version 2 command 6 = beacon (seq > 0), version 1 command 0 = reply to a v1 request; 0 when there is no identity yet */
static size_t disc_packet(uint8_t *b, size_t cap, int ver, int cmd, const struct in_addr *ips, int nip, const char *host,
			  uint32_t up, uint32_t seq)
{
	uint8_t mac[6], m[10], h[8], sid[2] = { (uint8_t)(I.sysid >> 8), (uint8_t)I.sysid }, def = !S.key[0], loc = !!S.locating;
	size_t o = 4;
	int i;

	if (parse_mac(I.mac, mac))
		return 0;
	for (i = 0; i < nip; i++) {	/* MAC + IP, one per address */
		memcpy(m, mac, 6), memcpy(m + 6, &ips[i], 4);
		o = tlv(b, o, cap, 0x02, m, 10);
	}
	o = tlv(b, o, cap, 0x01, mac, 6);
	o = tlv32(b, o, cap, 0x0a, up);
	o = tlv(b, o, cap, 0x0b, host, strlen(host));
	o = tlv(b, o, cap, 0x0c, I.model, strlen(I.model));		/* platform */
	o = tlv(b, o, cap, 0x03, I.version, strlen(I.version));		/* firmware */
	o = tlv(b, o, cap, 0x16, I.version, strlen(I.version));
	o = tlv(b, o, cap, 0x15, I.model, strlen(I.model));
	o = tlv(b, o, cap, 0x10, sid, 2);
	o = tlv(b, o, cap, 0x17, &def, 1);
	o = tlv(b, o, cap, 0x18, &loc, 1);
	o = tlv(b, o, cap, 0x13, mac, 6);
	if (ver == 2)
		o = tlv32(b, o, cap, 0x12, seq);
	o = tlv(b, o, cap, 0x1b, I.req, strlen(I.req));
	if (!unhex(I.hashid, h, 8))
		o = tlv(b, o, cap, 0x27, h, 8);
	b[0] = (uint8_t)ver, b[1] = (uint8_t)cmd, b[2] = (uint8_t)((o - 4) >> 8), b[3] = (uint8_t)(o - 4);
	return o;
}

static void disc_send(int ver, int cmd, const struct sockaddr_in *to)
{
	struct in_addr ips[8];
	struct ifaddrs *a, *i;
	struct timespec ts;
	char host[65] = "";
	uint8_t b[600];
	int nip = 0;
	size_t n;

	if (!I.mac[0])
		load_ident();
	if (!getifaddrs(&a)) {
		for (i = a; i && nip < 8; i = i->ifa_next)
			if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP) && !(i->ifa_flags & IFF_LOOPBACK))
				ips[nip++] = ((struct sockaddr_in *)(void *)i->ifa_addr)->sin_addr;
		freeifaddrs(a);
	}
	gethostname(host, sizeof host - 1);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (nip && (n = disc_packet(b, sizeof b, ver, cmd, ips, nip, host, (uint32_t)ts.tv_sec, ver == 2 ? ++disc_seq : 0)))
		sendto(disc_fd, b, n, 0, (const struct sockaddr *)to, sizeof *to);
}

static void disc_open(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(10001) };
	struct ip_mreq m = { .imr_interface.s_addr = htonl(INADDR_ANY) };
	int one = 1;

	if ((disc_fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		return;
	fcntl(disc_fd, F_SETFD, FD_CLOEXEC);	/* not into inform-status, cfg-apply, fw-update */
	setsockopt(disc_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(disc_fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
	if (bind(disc_fd, (struct sockaddr *)&a, sizeof a)) {
		say("discovery: UDP 10001: %s", strerror(errno));
		close(disc_fd), disc_fd = -1;
		return;
	}
	/* the group discovery tools send v1 requests to; fails without a multicast route yet: then broadcast only */
	m.imr_multiaddr.s_addr = inet_addr("233.89.188.1");
	setsockopt(disc_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);
}

/* The wait between informs: answers v1 discovery requests meanwhile. */
static void disc_wait(unsigned s)
{
	struct timespec t0, t;
	uint8_t b[64];

	if (disc_fd < 0) {
		sleep(s);
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct pollfd p = { .fd = disc_fd, .events = POLLIN };
		struct sockaddr_in from;
		socklen_t fl = sizeof from;
		long left;

		clock_gettime(CLOCK_MONOTONIC, &t);
		if ((left = (long)s * 1000 - ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000)) <= 0)
			return;
		if (poll(&p, 1, (int)left) <= 0)
			continue;
		if (recvfrom(disc_fd, b, sizeof b, 0, (struct sockaddr *)&from, &fl) == 4 && b[0] == 1 && !b[1] && !b[2] && !b[3])
			disc_send(1, 0, &from);
	}
}

/* Not adopted and not pinned (-p): the inform URL from DHCP option 43, as stock; read before each inform. */
static void dhcp_url(void)
{
	char u[sizeof S.url];
	size_t n = 0;
	FILE *f;

	if (S.key[0] || pin || !(f = fopen(dhcp_path, "r")))
		return;
	if (fgets(u, sizeof u, f))
		n = strcspn(u, "\n");
	fclose(f);
	u[n] = 0;
	if (!n || strncmp(u, "http://", 7) || !strcmp(u, S.url))
		return;
	set(S.url, sizeof S.url, u);
	say("DHCP option 43: -> %s", u);
}

static void load_state(void)
{
	char line[640];
	FILE *f = fopen(state_path, "r");

	if (!f)
		return;
	while (fgets(line, sizeof line, f)) {
		char *v = strchr(line, '=');

		if (!v)
			continue;
		*v++ = 0;
		v[strcspn(v, "\n")] = 0;
		if (!strcmp(line, "url"))
			set(S.url, sizeof S.url, v);
		else if (!strcmp(line, "authkey"))
			set(S.key, sizeof S.key, v);
		else if (!strcmp(line, "cfgversion"))
			set(S.cfgver, sizeof S.cfgver, v);
		else if (!strcmp(line, "gcm"))
			S.gcm = atoi(v);
	}
	fclose(f);
}

static void save_state(void)	/* holds the authkey: 0600, replaced atomically; written only when it changed (may be on flash) */
{
	static char last[700];
	char tmp[600], now[700];
	FILE *f;

	snprintf(now, sizeof now, "url=%s\nauthkey=%s\ncfgversion=%s\ngcm=%d\n", S.url, S.key, S.cfgver, S.gcm);
	if (!strcmp(now, last))
		return;
	snprintf(tmp, sizeof tmp, "%s.tmp", state_path);
	umask(077);
	if (!(f = fopen(tmp, "w")))
		return say("cannot write %s", tmp);
	fputs(now, f);
	if (fclose(f) || rename(tmp, state_path))
		return say("cannot save %s", state_path);
	strcpy(last, now);
}

static int write_file(const char *path, const char *data)
{
	char tmp[600];
	FILE *f;

	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if (!(f = fopen(tmp, "w")))
		return -1;
	fputs(data, f);
	return fclose(f) || rename(tmp, path) ? -1 : 0;
}

/* inform-cmd arguments for a device command: 0 with out = "" when it is none of these, -1 for a bad port.
 * Not here: set-port-locate, which UniFi Network 10.0.162 sends only to EtherLighting switches (MCAD_INFORM_PROTOCOL 18). */
static int dev_cmd(const char *c, const char *msg, char *out, size_t n)
{
	out[0] = 0;
	if (!strcmp(c, "set-locate") || !strcmp(c, "unset-locate")) {
		snprintf(out, n, "locate %s", *c == 's' ? "on" : "off");
	} else if (!strcmp(c, "clear-all-counters")) {
		snprintf(out, n, "clear-counters");
	} else if (!strcmp(c, "clear-counters") || !strcmp(c, "port-recovery")) {
		char *p = jget(msg, "port"), *e = "";
		long i = p ? strtol(p, &e, 10) : 0;
		int bad = !p || *e || i < 1 || i > 64;

		free(p);
		if (bad)
			return -1;
		snprintf(out, n, "%s %ld", c, i);
	}
	return 0;
}

static void run_hook(const char *arg)
{
	char cmd[300];

	snprintf(cmd, sizeof cmd, "%s %s", cmd_hook, arg);
	say("%s", cmd);
	if (system(cmd))
		say("%s failed", cmd);
}

static void mgmt_cfg(char *cfg)	/* key=value lines */
{
	static int leds = -1;

	for (char *line = strtok(cfg, "\n"); line; line = strtok(NULL, "\n")) {
		char *v = strchr(line, '=');
		uint8_t k[16];

		if (!v)
			continue;
		*v++ = 0;
		if (!strcmp(line, "authkey") && strcmp(v, DEFAULT_KEY)) {
			if (unhex(v, k, 16))
				say("setparam: authkey is not 32 hex digits, ignored");
			else if (strcmp(v, S.key))
				set(S.key, sizeof S.key, v), say("setparam: new authkey");
		} else if (!strcmp(line, "led_enabled") && leds != !!strcmp(v, "false")) {
			leds = !!strcmp(v, "false");	/* only on a change: "leds" also ends a locate blink */
			run_hook(leds ? "leds on" : "leds off");
		} else if (!strcmp(line, "cfgversion")) {
			set(S.cfgver, sizeof S.cfgver, v);
		} else if (!strcmp(line, "use_aes_gcm")) {
			S.gcm = !strcmp(v, "true");
		} else if (!strcmp(line, "inform_url") && strcmp(v, S.url)) {
			if (pin || strncmp(v, "http://", 7) || strlen(v) >= sizeof S.url)
				say("setparam: inform_url %s not taken%s", v, pin ? " (-p)" : "");
			else
				set(S.url, sizeof S.url, v), say("setparam: inform_url now %s", v);
		}
	}
}

/* one controller answer; returns 1 when it counts as managed */
static int handle(const char *msg)
{
	char *t = jget(msg, "_type"), *c = jget(msg, "cmd"), *v, arg[200] = "";
	int managed = 1;

	if (!t) {
		managed = 0;
		say("answer without _type");
	} else if (!strcmp(t, "noop")) {
		if ((v = jget(msg, "interval"))) {
			int i = atoi(v);

			S.interval = i < 10 ? 10 : i > 300 ? 300 : i;
			free(v);
		}
	} else if (!strcmp(t, "setparam")) {
		if ((v = jget(msg, "mgmt_cfg")))
			mgmt_cfg(v), free(v);
		if ((v = jget(msg, "system_cfg"))) {
			char cmd[600];

			if (write_file(cfg_path, v)) {
				say("setparam: cannot write %s", cfg_path);
			} else {
				say("setparam: system_cfg %zu bytes -> %s, applying", strlen(v), cfg_path);
				snprintf(cmd, sizeof cmd, "%s %s", apply_cmd, cfg_path);
				if (system(cmd))
					say("setparam: %s reported failures (see its output)", apply_cmd);
			}
			free(v);
		}
	} else if (!strcmp(t, "upgrade") || (!strcmp(t, "cmd") && c && !strcmp(c, "fwupdate"))) {
		char *ver = jget(msg, "version"), cmd[256];

		say("firmware request (%s, version %s): stock image ignored; %s", t, ver ? ver : "none", fw_cmd);
		if (ver && safe_version(ver))
			save_fw_version(ver);
		snprintf(cmd, sizeof cmd, "%s < /dev/null > /dev/null 2>&1 &", fw_cmd);
		if (system(cmd))
			say("%s failed to start", fw_cmd);
		free(ver);
	} else if (!strcmp(t, "cmd") && c && dev_cmd(c, msg, arg, sizeof arg) == 0 && arg[0]) {
		if (!strcmp(c, "set-locate") || !strcmp(c, "unset-locate"))
			S.locating = *c == 's';
		run_hook(arg);
	} else if (!strcmp(t, "cmd") && c && !strcmp(c, "power-cycle")) {
		char cmd[600], *e = "";
		long p = (v = jget(msg, "port")) ? strtol(v, &e, 10) : 0;

		if (!v || *e || p < 1 || p > 64) {
			say("power-cycle: bad port %s", v ? v : "(none)");
		} else {
			say("power-cycle: port %ld", p);
			snprintf(cmd, sizeof cmd, "%s -p %ld", apply_cmd, p);
			if (system(cmd))
				say("power-cycle: %s failed", cmd);
		}
		free(v);
	} else if (!strcmp(t, "reboot")) {
		S.reboot = 1;
	} else if (!strcmp(t, "setdefault")) {
		S.key[0] = S.cfgver[0] = 0;
		S.gcm = managed = 0;
		S.defaulted = 1;
		say("setdefault: back to the default key, then %s", default_cmd);
	} else {
		say("%s%s%s: not acted on", t, c ? " " : "", c ? c : "");
	}
	free(t);
	free(c);
	return managed;
}

static char *read_all(FILE *f)
{
	char *b = NULL;
	size_t n = 0, cap = 0, r;

	do {
		if (n + 4096 + 1 > cap) {
			char *nb = realloc(b, cap = cap ? cap * 2 : 16384);

			if (!nb)
				return free(b), NULL;
			b = nb;
		}
		r = fread(b + n, 1, cap - n - 1, f);
		n += r;
	} while (r);
	b[n] = 0;
	return b;
}

/* status object with the agent's fields in front */
static char *payload(const char *status, const char *ip)
{
	const char *s = ws(status);
	char *out = NULL;
	size_t n;
	FILE *f;

	if (*s != '{' || !(f = open_memstream(&out, &n)))
		return NULL;
	s = ws(s + 1);
	fprintf(f, "{\"default\":%s,\"state\":%d,\"locating\":%s,\"inform_url\":", S.key[0] ? "false" : "true",
		S.key[0] ? 2 : 1, S.locating ? "true" : "false");
	jput(f, S.url);
	fputs(",\"inform_ip\":", f);
	jput(f, ip);
	fputs(",\"cfgversion\":", f);
	jput(f, S.cfgver[0] ? S.cfgver : "?");
	if (!S.key[0]) {	/* stock: the SSH host key fingerprint, only while not adopted */
		char fp[64] = "";
		FILE *ff = fopen("/run/fingerprint", "r");

		if (ff) {
			if (fgets(fp, sizeof fp, ff))
				fp[strcspn(fp, "\n")] = 0;
			fclose(ff);
		}
		if (fp[0]) {
			fputs(",\"fingerprint\":", f);
			jput(f, fp);
		}
	}
	fputs(*s == '}' ? "" : ",", f);
	fputs(s, f);
	fclose(f);
	return out;
}

static int parse_mac(const char *s, uint8_t mac[6])
{
	unsigned m[6];

	if (!s || sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
		return -1;
	for (int i = 0; i < 6; i++)
		mac[i] = (uint8_t)m[i];
	return 0;
}

/* one inform round; returns the HTTP status or -1 */
static int inform(const uint8_t key[16], char **msg)
{
	char hostport[256], path[512], ip[64] = "", *status = NULL, *body = NULL, *mac_s = NULL;
	uint8_t mac[6], *pkt = NULL, *resp = NULL;
	size_t pn, rn;
	int fd, code = -1;
	FILE *p;

	*msg = NULL;
	/* status first: UniFi Network closes a connection that stays idle for about 5 s, and inform-status can take longer
	   (6 s on a US-48, 2026-12-18) */
	if ((p = popen(status_cmd, "r"))) {
		status = read_all(p);
		if (pclose(p) != 0)
			free(status), status = NULL;
	}
	if ((fd = http_connect(S.url, hostport, sizeof hostport, path, sizeof path, ip, sizeof ip)) < 0)
		return free(status), -1;
	if (!status || !(body = payload(status, ip)) || parse_mac(mac_s = jget(status, "mac"), mac)) {
		say("%s gave no JSON object with \"mac\"", status_cmd);
	} else if ((pkt = pack(mac, key, S.gcm, body, strlen(body), &pn))) {
		code = http_post(fd, hostport, path, pkt, pn, &resp, &rn);
	}
	if (code == 200) {
		const char *err;
		int fl;

		if (!(*msg = unpack(resp, rn, key, S.gcm, &fl, &err)))
			say("200 but undecodable: %s", err);
	}
	close(fd);
	free(status);
	free(body);
	free(mac_s);
	free(pkt);
	free(resp);
	return code;
}

/* ---- selftest -------------------------------------------------------------------------------------- */

static int selftest(void)
{
	static const char *pt = "{\"_type\":\"noop\",\"interval\":10}";
	uint8_t key[16], iv[16], mac[6] = { 2, 0, 0x24, 0x25, 0, 1 }, blk[16], want[48], buf[64], hdr[40];
	size_t n = strlen(pt), pn;
	aes128 a;
	int fl;
	const char *err;
	char *s;

	/* FIPS-197 C.1 */
	for (int i = 0; i < 16; i++)
		key[i] = (uint8_t)i, blk[i] = (uint8_t)(i * 0x11);
	aes_key(&a, key);
	aes_enc(&a, blk);
	unhex("69c4e0d86a7b0430d8cdb78070b4c55a", want, 16);
	if (memcmp(blk, want, 16))
		return say("selftest: AES-128 encrypt"), 1;
	aes_dec(&a, blk);
	if (blk[5] != 0x55)
		return say("selftest: AES-128 decrypt"), 1;
	/* python cryptography with the default key: GCM with a 16-byte IV and the header as AAD, and CBC */
	unhex(DEFAULT_KEY, key, 16);
	for (int i = 0; i < 16; i++)
		iv[i] = (uint8_t)(0x10 + i);
	aes_key(&a, key);
	header(hdr, mac, F_ENC | F_GCM, iv, n + 16);
	memcpy(buf, pt, n);
	gcm_crypt(&a, iv, hdr, 40, buf, n, 1, buf + n);
	unhex("0e73bfef6ad02b73b1407b7efe90e27337df136098bca7375e2ef5fa53194e760b38976d5f203b95c027a57262b7", want, 46);
	if (memcmp(buf, want, 46))
		return say("selftest: AES-GCM"), 1;
	memcpy(buf, pt, n);
	memset(buf + n, 2, 2);
	cbc_enc(&a, iv, buf, 32);
	unhex("e1d8f6aef4087a4c6006edfe4bd2cadbd0c5b43d6945213ee73bc9d461edb0f6", want, 32);
	if (memcmp(buf, want, 32))
		return say("selftest: AES-CBC"), 1;
	/* round trip, and a flipped byte is refused */
	for (int gcm = 0; gcm < 2; gcm++) {
		uint8_t *p = pack(mac, key, gcm, pt, n, &pn);

		if (!(s = unpack(p, pn, key, gcm, &fl, &err)) || strcmp(s, pt) || fl != (F_ENC | gcm * F_GCM))
			return say("selftest: round trip gcm=%d", gcm), 1;
		free(s);
		if ((s = unpack(p, pn, key, !gcm, &fl, &err)))
			return say("selftest: answer in the other mode accepted gcm=%d", gcm), 1;
		p[15] &= ~F_ENC;
		if ((s = unpack(p, pn, key, gcm, &fl, &err)))
			return say("selftest: unencrypted answer accepted gcm=%d", gcm), 1;
		p[15] |= F_ENC;
		p[pn - 1] ^= 1;
		if ((s = unpack(p, pn, key, gcm, &fl, &err)) && !strcmp(s, pt))
			return say("selftest: tampered packet accepted gcm=%d", gcm), 1;
		free(s);
		free(p);
	}
	/* JSON */
	{
		const char *js = " {\"a\":{\"_type\":\"x\",\"b\":[1,\"}\"]},\"_type\":\"setparam\",\"n\": 12 ,"
				 "\"s\":\"x=1\\ny=\\\"2\\\"\\u00e9\\ud83d\\ude00\",\"t\":true}";
		char *t = jget(js, "_type"), *num = jget(js, "n"), *str = jget(js, "s"), *b = jget(js, "t"), *obj = jget(js, "a"),
		     *none = jget(js, "zz");

		if (!t || strcmp(t, "setparam") || !num || strcmp(num, "12") || !str || strcmp(str, "x=1\ny=\"2\"\xc3\xa9\xf0\x9f\x98\x80") ||
		    !b || strcmp(b, "true") || obj || none)
			return say("selftest: JSON"), 1;
		free(t), free(num), free(str), free(b);
	}
	{	/* controller commands -> inform-cmd arguments; only fixed words and checked port numbers reach the shell */
		char o[128];

		if (dev_cmd("set-locate", "{}", o, sizeof o) || strcmp(o, "locate on") ||
		    dev_cmd("unset-locate", "{}", o, sizeof o) || strcmp(o, "locate off") ||
		    dev_cmd("clear-counters", "{\"port\":7}", o, sizeof o) || strcmp(o, "clear-counters 7") ||
		    dev_cmd("clear-counters", "{\"port\":\"7;reboot\"}", o, sizeof o) != -1 ||
		    dev_cmd("clear-counters", "{}", o, sizeof o) != -1 ||
		    dev_cmd("clear-all-counters", "{}", o, sizeof o) || strcmp(o, "clear-counters") ||
		    dev_cmd("port-recovery", "{\"port\":4}", o, sizeof o) || strcmp(o, "port-recovery 4") ||
		    dev_cmd("port-recovery", "{\"port\":\"4;x\"}", o, sizeof o) != -1 ||
		    dev_cmd("power-cycle", "{\"port\":3}", o, sizeof o) || o[0] ||
		    dev_cmd("set-port-locate", "{\"ports\":[{\"0515FF\":[5]}]}", o, sizeof o) || o[0])
			return say("selftest: device commands"), 1;
	}
	{	/* DHCP option 43 (udhcpc script): taken only while not adopted */
		char tmp[] = "/tmp/informd-selftest-XXXXXX";
		int fd = mkstemp(tmp);
		int ok = fd >= 0 && write(fd, "http://192.168.1.20:8080/inform\n", 32) == 32;

		if (fd >= 0)
			close(fd);
		dhcp_path = tmp;
		S.key[0] = 0;
		set(S.url, sizeof S.url, "http://unifi:8080/inform");
		dhcp_url();
		ok = ok && !strcmp(S.url, "http://192.168.1.20:8080/inform");
		set(S.key, sizeof S.key, "0123456789abcdef0123456789abcdef");
		set(S.url, sizeof S.url, "http://10.0.0.1:8080/inform");
		dhcp_url();
		ok = ok && !strcmp(S.url, "http://10.0.0.1:8080/inform");
		unlink(tmp);
		S.key[0] = S.url[0] = 0;
		if (!ok)
			return say("selftest: DHCP option 43"), 1;
	}
	{	/* UDP 10001 discovery: the beacon as UniFi Network 10.0.162 lists it (live, MCAD_INFORM_PROTOCOL.md 18); v1 without seq */
		static const uint8_t want[] = {
			0x02, 0x06, 0x00, 0x89, 0x02, 0x00, 0x0a, 0x02, 0x00, 0x24, 0x25, 0x00, 0x03, 0xc0, 0xa8, 0x01,
			0x14, 0x01, 0x00, 0x06, 0x02, 0x00, 0x24, 0x25, 0x00, 0x03, 0x0a, 0x00, 0x04, 0x00, 0x00, 0x30,
			0x39, 0x0b, 0x00, 0x04, 0x75, 0x73, 0x32, 0x34, 0x0c, 0x00, 0x08, 0x55, 0x53, 0x32, 0x34, 0x50,
			0x32, 0x35, 0x30, 0x03, 0x00, 0x0c, 0x37, 0x2e, 0x36, 0x2e, 0x31, 0x31, 0x2e, 0x31, 0x37, 0x32,
			0x37, 0x32, 0x16, 0x00, 0x0c, 0x37, 0x2e, 0x36, 0x2e, 0x31, 0x31, 0x2e, 0x31, 0x37, 0x32, 0x37,
			0x32, 0x15, 0x00, 0x08, 0x55, 0x53, 0x32, 0x34, 0x50, 0x32, 0x35, 0x30, 0x10, 0x00, 0x02, 0xeb,
			0x31, 0x17, 0x00, 0x01, 0x01, 0x18, 0x00, 0x01, 0x01, 0x13, 0x00, 0x06, 0x02, 0x00, 0x24, 0x25,
			0x00, 0x03, 0x12, 0x00, 0x04, 0x00, 0x00, 0x00, 0x07, 0x1b, 0x00, 0x06, 0x34, 0x2e, 0x30, 0x2e,
			0x37, 0x32, 0x27, 0x00, 0x08, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
		struct in_addr ip = { htonl(0xc0a80114) };
		uint8_t b[600];
		size_t n;

		set(I.mac, sizeof I.mac, "02:00:24:25:00:03");
		set(I.model, sizeof I.model, "US24P250");
		set(I.version, sizeof I.version, "7.6.11.17272");
		set(I.req, sizeof I.req, "4.0.72");
		set(I.hashid, sizeof I.hashid, "0011223344556677");
		I.sysid = 0xeb31;
		S.key[0] = 0;
		S.locating = 1;
		n = disc_packet(b, sizeof b, 2, 6, &ip, 1, "us24", 12345, 7);
		if (n != sizeof want || memcmp(b, want, n))
			return say("selftest: discovery beacon (%zu bytes)", n), 1;
		n = disc_packet(b, sizeof b, 1, 0, &ip, 1, "us24", 12345, 0);
		if (n != sizeof want - 7 || b[0] != 1 || b[1] != 0 || b[3] != sizeof want - 11)
			return say("selftest: discovery v1 reply (%zu bytes)", n), 1;
		S.locating = 0;
	}
	if (!safe_version("7.6.11.17272") || !safe_version("8.0.0-beta+1") || safe_version("") || safe_version("v7") ||
	    safe_version("7;reboot") || safe_version("7 6") || safe_version("7.6.11.17272.1234567890123456789012345678"))
		return say("selftest: safe_version"), 1;
	printf("informd selftest ok\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *url = NULL;
	int o, once = 0, fails = 0, n = 0;
	char cur[48], last[48] = "";

	aes_tables();
	while ((o = getopt(argc, argv, "u:ps:f:c:a:r:i:1T")) != -1) {
		switch (o) {
		case 'u': url = optarg; break;
		case 'p': pin = 1; break;
		case 's': state_path = optarg; break;
		case 'f': cfg_path = optarg; break;
		case 'c': status_cmd = optarg; break;
		case 'a': apply_cmd = optarg; break;
		case 'r': reboot_cmd = optarg; break;
		case 'i': S.interval = atoi(optarg) < 10 ? 10 : atoi(optarg); break;
		case '1': once = 1; break;
		case 'T': return selftest();
		default:
			fprintf(stderr, "usage: informd [-u URL] [-p] [-s state] [-f system.cfg] [-c status-cmd] [-a apply-cmd] "
				"[-r reboot-cmd] [-i seconds] [-1] | -T\n");
			return 2;
		}
	}
	load_state();
	if (access(cfg_path, R_OK))	/* no config to go with it (state kept on flash, /tmp lost at reboot): ask again */
		S.cfgver[0] = 0;
	if (url && (pin || !S.url[0]))
		set(S.url, sizeof S.url, url);
	if (!S.url[0]) {
		fprintf(stderr, "informd: no inform URL: give -u (there is no default, on purpose)\n");
		return 2;
	}
	if (S.key[0])
		S.gcm = 1;	/* stock: a non-default key means GCM from the start */
	say("-> %s (%s key)", S.url, S.key[0] ? "adopted" : "default");
	if (!once)
		disc_open();
	for (;;) {
		uint8_t key[16];
		char *msg;
		int code, managed = 0;

		if (unhex(S.key[0] ? S.key : DEFAULT_KEY, key, 16))
			unhex(DEFAULT_KEY, key, 16), S.key[0] = 0;
		dhcp_url();
		code = inform(key, &msg);
		n++;
		if (code > 0) {	/* any HTTP answer: network and controller work; the mtime says when (fw-update, mgmt-net) */
			FILE *a = fopen(answered_path, "w");

			if (a)
				fclose(a);
		}
		if (msg) {
			char *t = jget(msg, "_type");

			snprintf(cur, sizeof cur, "200 %s", t ? t : "?");
			free(t);
		} else if (code < 0) {
			snprintf(cur, sizeof cur, "no answer");
		} else {
			snprintf(cur, sizeof cur, "HTTP %d%s", code, code == 404 ? " not adopted" : "");
		}
		if (strcmp(cur, last) || (msg && strcmp(cur, "200 noop")))	/* a repeated failure or noop is logged once */
			say("inform #%d: %s (%s, %s key)", n, cur, S.gcm ? "GCM" : "CBC", S.key[0] ? "adopted" : "default");
		strcpy(last, cur);
		if (msg) {
			managed = handle(msg);
			free(msg);
		}
		if (managed) {
			fails = 0;
		} else if (++fails % 3 == 0 && code > 0 && code != 404 && !S.key[0]) {
			S.gcm = !S.gcm;	/* stock alternates CBC/GCM while failing in the default state */
		}
		save_state();
		if (S.defaulted) {	/* after save_state: settings and logins go with the key, then reboot */
			S.defaulted = 0;
			if (system(default_cmd))
				say("%s failed", default_cmd);
		}
		if (S.reboot) {
			say("reboot requested by the controller: %s", reboot_cmd);
			if (system(reboot_cmd))
				say("%s failed", reboot_cmd);
			S.reboot = 0;
		}
		if (once)
			return code == 200 ? 0 : 1;
		if (!S.key[0] && disc_fd >= 0) {	/* beacon while not adopted, as stock */
			struct sockaddr_in bc = { .sin_family = AF_INET, .sin_port = htons(10001), .sin_addr.s_addr = htonl(INADDR_BROADCAST) };

			disc_send(2, 6, &bc);
		}
		disc_wait((unsigned)(code == 200 ? S.interval : S.interval < 15 ? S.interval : 15));
	}
}
