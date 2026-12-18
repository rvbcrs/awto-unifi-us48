// SPDX-License-Identifier: GPL-2.0
/*
 * radauth: one RADIUS MAC authentication (MAB) for the open UniFi switch firmware (UniFi switch.port.N.dot1x.mode
 * mac_based; stock FASTPATH "dot1x mac-auth-bypass"). hostapd authenticates 802.1X supplicants; a device without one
 * is known to the bridge only as a locked FDB entry (BR_PORT_MAB), and /usr/sbin/dot1x (its MAB loop) asks the RADIUS
 * server about it here.
 *
 * Access-Request (RFC 2865): User-Name and User-Password = the MAC as 12 lowercase hex digits (PAP), Service-Type
 * Call-Check, Calling-Station-Id AA-BB-CC-DD-EE-FF, NAS-Port-Id = the port, and Message-Authenticator (RFC 3579;
 * servers patched for BlastRADIUS may require it). A reply counts only with the right identifier, a valid Response
 * Authenticator and, when present, a valid Message-Authenticator. Each server is tried in turn, 2 tries of 3 s each.
 *
 *   RADAUTH_SECRET=<secret> radauth <mac> <nas-port-id> <server[:port]> ...
 *       prints "accept", "accept vlan=<id>" (Tunnel-Private-Group-Id of a VLAN tunnel) or "reject"; exit 0 accept,
 *       1 reject, 2 no valid answer from any server, 3 usage
 *   radauth -T    selftest (MD5, HMAC-MD5, PAP)
 *
 * The secret comes from the environment, not the command line (ps shows that).
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* MD5, RFC 1321 */
struct md5 { uint32_t h[4]; uint64_t n; uint8_t b[64]; };

static uint32_t rol(uint32_t x, int c) { return x << c | x >> (32 - c); }

static void md5_block(struct md5 *m, const uint8_t *p)
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
	static const uint8_t S[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
	uint32_t w[16], a = m->h[0], b = m->h[1], c = m->h[2], d = m->h[3], f, t;
	int i, g;

	for (i = 0; i < 16; i++)
		w[i] = p[4 * i] | p[4 * i + 1] << 8 | p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
	for (i = 0; i < 64; i++) {
		if (i < 16)
			f = (b & c) | (~b & d), g = i;
		else if (i < 32)
			f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
		else if (i < 48)
			f = b ^ c ^ d, g = (3 * i + 5) % 16;
		else
			f = c ^ (b | ~d), g = 7 * i % 16;
		t = d;
		d = c;
		c = b;
		b += rol(a + f + K[i] + w[g], S[i / 16 * 4 + i % 4]);
		a = t;
	}
	m->h[0] += a, m->h[1] += b, m->h[2] += c, m->h[3] += d;
}

static void md5_init(struct md5 *m)
{
	*m = (struct md5){ { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 }, 0, { 0 } };
}

static void md5_add(struct md5 *m, const void *v, size_t len)
{
	const uint8_t *p = v;

	while (len--) {
		m->b[m->n++ % 64] = *p++;
		if (m->n % 64 == 0)
			md5_block(m, m->b);
	}
}

static void md5_end(struct md5 *m, uint8_t out[16])
{
	uint64_t bits = m->n * 8;
	uint8_t z = 0x80;
	int i;

	md5_add(m, &z, 1);
	z = 0;
	while (m->n % 64 != 56)
		md5_add(m, &z, 1);
	for (i = 0; i < 8; i++) {
		z = bits >> 8 * i;
		md5_add(m, &z, 1);
	}
	for (i = 0; i < 16; i++)
		out[i] = m->h[i / 4] >> 8 * (i % 4);
}

/* HMAC-MD5, RFC 2104; keys up to 64 bytes (RADIUS secrets) */
static void hmac_md5(const uint8_t *key, size_t klen, const uint8_t *d, size_t len, uint8_t out[16])
{
	uint8_t k[64] = { 0 }, x[64], in[16];
	struct md5 m;
	int i;

	if (klen > 64) {
		md5_init(&m);
		md5_add(&m, key, klen);
		md5_end(&m, k);
	} else {
		memcpy(k, key, klen);
	}
	for (i = 0; i < 64; i++)
		x[i] = k[i] ^ 0x36;
	md5_init(&m);
	md5_add(&m, x, 64);
	md5_add(&m, d, len);
	md5_end(&m, in);
	for (i = 0; i < 64; i++)
		x[i] = k[i] ^ 0x5c;
	md5_init(&m);
	md5_add(&m, x, 64);
	md5_add(&m, in, 16);
	md5_end(&m, out);
}

/* User-Password, RFC 2865 5.2: the password (up to 128 bytes) padded to 16, XOR MD5(secret + previous block) */
static size_t pap(const char *pw, const char *sec, const uint8_t ra[16], uint8_t *out)
{
	size_t n = strlen(pw), len = n ? (n + 15) / 16 * 16 : 16, i, j;
	uint8_t h[16];
	struct md5 m;

	memset(out, 0, len);
	memcpy(out, pw, n);
	for (i = 0; i < len; i += 16) {
		md5_init(&m);
		md5_add(&m, sec, strlen(sec));
		md5_add(&m, i ? out + i - 16 : ra, 16);
		md5_end(&m, h);
		for (j = 0; j < 16; j++)
			out[i + j] ^= h[j];
	}
	return len;
}

static int attr(uint8_t *p, int at, int type, const void *v, size_t len)
{
	p[at] = type;
	p[at + 1] = len + 2;
	memcpy(p + at + 2, v, len);
	return at + 2 + len;
}

/*
 * Request for mac (12 hex digits) on port; returns its length. ra = the Request Authenticator; the
 * Message-Authenticator is signed last, over the whole packet.
 */
static int request(uint8_t *p, int id, const uint8_t ra[16], const char *mac, const char *port, const char *sec)
{
	uint8_t pw[16], st[4] = { 0, 0, 0, 10 }, z[16] = { 0 };
	char csid[20];	/* 17 + NUL, room for the last snprintf size */
	int at = 20, ma, i;

	p[0] = 1;	/* Access-Request */
	p[1] = id;
	memcpy(p + 4, ra, 16);
	at = attr(p, at, 1, mac, 12);	/* User-Name */
	at = attr(p, at, 2, pw, pap(mac, sec, ra, pw));
	at = attr(p, at, 6, st, 4);	/* Service-Type Call-Check */
	for (i = 0; i < 6; i++)
		snprintf(csid + 3 * i, 4, "%c%c%s", toupper(mac[2 * i]), toupper(mac[2 * i + 1]), i < 5 ? "-" : "");
	at = attr(p, at, 31, csid, 17);	/* Calling-Station-Id */
	at = attr(p, at, 87, port, strlen(port));	/* NAS-Port-Id */
	ma = at + 2;
	at = attr(p, at, 80, z, 16);	/* Message-Authenticator */
	p[2] = at >> 8;
	p[3] = at;
	hmac_md5((const uint8_t *)sec, strlen(sec), p, at, p + ma);
	return at;
}

/*
 * Reply r (len n) to the request q: 1 accept, 0 reject, -1 not a valid reply to it. vlan gets the VLAN of a VLAN
 * tunnel (Tunnel-Type 13, Tunnel-Private-Group-Id, tag byte skipped), else 0.
 */
static int reply(uint8_t *r, int n, const uint8_t *q, const char *sec, int *vlan)
{
	uint8_t ra[16], mac[16], saved[16];
	struct md5 m;
	int at, len, ma = -1, vlantun = 0, v = 0;

	if (n < 20 || r[1] != q[1] || (r[0] != 2 && r[0] != 3))
		return -1;
	len = r[2] << 8 | r[3];
	if (len < 20 || len > n)
		return -1;
	memcpy(ra, r + 4, 16);
	memcpy(r + 4, q + 4, 16);
	md5_init(&m);
	md5_add(&m, r, len);
	md5_add(&m, sec, strlen(sec));
	md5_end(&m, mac);
	if (memcmp(mac, ra, 16))
		return -1;
	for (at = 20; at + 2 <= len && r[at + 1] >= 2 && at + r[at + 1] <= len; at += r[at + 1]) {
		const uint8_t *val = r + at + 2;
		int vl = r[at + 1] - 2, i;

		if (r[at] == 80 && vl == 16)
			ma = at + 2;
		else if (r[at] == 64 && vl == 4 && (val[1] << 16 | val[2] << 8 | val[3]) == 13)
			vlantun = 1;
		else if (r[at] == 81 && vl >= 1) {
			i = val[0] <= 0x1f;	/* tag */
			for (v = 0; i < vl && val[i] >= '0' && val[i] <= '9' && v < 4095; i++)
				v = v * 10 + val[i] - '0';
			if (i != vl)
				v = 0;
		}
	}
	if (at != len)
		return -1;
	if (ma >= 0) {	/* HMAC over the reply with the request's authenticator and this field zeroed */
		memcpy(saved, r + ma, 16);
		memset(r + ma, 0, 16);
		hmac_md5((const uint8_t *)sec, strlen(sec), r, len, mac);
		if (memcmp(mac, saved, 16))
			return -1;
	}
	*vlan = vlantun && v >= 1 && v <= 4094 ? v : 0;
	return r[0] == 2;
}

static int ask(const char *server, const uint8_t *q, int qlen, const char *sec, int *vlan)
{
	char host[256], *port;
	struct addrinfo hint = { .ai_socktype = SOCK_DGRAM }, *ai;
	uint8_t r[4096];
	int s, tries, n, ret = -1;

	snprintf(host, sizeof(host), "%s", server);
	port = strrchr(host, ':');
	if (port && strchr(host, ':') == port)
		*port++ = 0;
	else
		port = "1812";
	if (getaddrinfo(host, port, &hint, &ai)) {
		fprintf(stderr, "radauth: cannot resolve %s\n", server);
		return -1;
	}
	s = socket(ai->ai_family, SOCK_DGRAM, 0);
	if (s < 0 || connect(s, ai->ai_addr, ai->ai_addrlen)) {
		freeaddrinfo(ai);
		if (s >= 0)
			close(s);
		return -1;
	}
	freeaddrinfo(ai);
	for (tries = 0; tries < 2 && ret < 0; tries++) {
		struct pollfd pf = { .fd = s, .events = POLLIN };

		if (send(s, q, qlen, 0) != qlen)
			break;
		while (ret < 0 && poll(&pf, 1, 3000) > 0) {
			n = recv(s, r, sizeof(r), 0);
			if (n > 0)
				ret = reply(r, n, q, sec, vlan);	/* an invalid answer is ignored, as RFC 2865 says */
		}
	}
	close(s);
	return ret;
}

static int selftest(void)
{
	static const struct { const char *in, *out; } v[] = {
		{ "", "d41d8cd98f00b204e9800998ecf8427e" },
		{ "abc", "900150983cd24fb0d6963f7d28e17f72" },
		{ "12345678901234567890123456789012345678901234567890123456789012345678901234567890",
		  "57edf4a22be3c955ac49da2e2107b67a" } };
	uint8_t h[16], ra[16] = { 0 }, pw[32], d[] = "Hi There", key[16];
	char hex[33];
	struct md5 m;
	size_t i, j;

	for (i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		md5_init(&m);
		md5_add(&m, v[i].in, strlen(v[i].in));
		md5_end(&m, h);
		for (j = 0; j < 16; j++)
			sprintf(hex + 2 * j, "%02x", h[j]);
		if (strcmp(hex, v[i].out)) {
			fprintf(stderr, "md5(%s) = %s\n", v[i].in, hex);
			return 1;
		}
	}
	memset(key, 0x0b, 16);	/* RFC 2104 test 1 */
	hmac_md5(key, 16, d, 8, h);
	for (j = 0; j < 16; j++)
		sprintf(hex + 2 * j, "%02x", h[j]);
	if (strcmp(hex, "9294727a3638bb1c13f48ef8158bfc9d")) {
		fprintf(stderr, "hmac-md5 = %s\n", hex);
		return 1;
	}
	/* PAP: 16-byte block = password XOR MD5(secret + RA); undo it */
	if (pap("aabbccddeeff", "s", ra, pw) != 16)
		return 1;
	md5_init(&m);
	md5_add(&m, "s", 1);
	md5_add(&m, ra, 16);
	md5_end(&m, h);
	for (j = 0; j < 16; j++)
		pw[j] ^= h[j];
	if (memcmp(pw, "aabbccddeeff\0\0\0\0", 16))
		return 1;
	puts("radauth: selftest ok");
	return 0;
}

int main(int argc, char **argv)
{
	const char *sec = getenv("RADAUTH_SECRET"), *mac;
	uint8_t q[256], ra[16];
	int fd, i, n, vlan = 0, ret = -1;

	if (argc == 2 && !strcmp(argv[1], "-T"))
		return selftest();
	if (argc < 4 || !sec || !*sec || strlen(argv[2]) > 32) {
		fprintf(stderr, "usage: RADAUTH_SECRET=<secret> radauth <mac 12 hex> <nas-port-id> <server[:port]> ...\n");
		return 3;
	}
	mac = argv[1];
	for (i = 0; i < 12 && ((mac[i] >= '0' && mac[i] <= '9') || (mac[i] >= 'a' && mac[i] <= 'f')); i++)
		;
	if (i != 12 || mac[12]) {
		fprintf(stderr, "radauth: bad MAC %s (12 lowercase hex digits)\n", mac);
		return 3;
	}
	fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0 || read(fd, ra, 16) != 16) {
		fprintf(stderr, "radauth: /dev/urandom: %s\n", strerror(errno));
		return 2;
	}
	close(fd);
	n = request(q, ra[0] ^ ra[15], ra, mac, argv[2], sec);
	for (i = 3; i < argc && ret < 0; i++)
		ret = ask(argv[i], q, n, sec, &vlan);
	if (ret < 0) {
		fprintf(stderr, "radauth: no valid answer from the RADIUS servers\n");
		return 2;
	}
	if (ret && vlan)
		printf("accept vlan=%d\n", vlan);
	else
		puts(ret ? "accept" : "reject");
	return !ret;
}
