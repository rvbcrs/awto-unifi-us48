// SPDX-License-Identifier: GPL-2.0-or-later OR MIT
/*
 * fw-verify: check an Ed25519 signature (TweetNaCl, public domain, tools/tweetnacl/).
 *
 *   fw-verify PUBKEY FILE SIG   PUBKEY: file with 64 hex digits, SIG: file with 128 hex digits (whitespace ignored)
 *                               exit 0 = valid signature, 1 = invalid, 2 = usage or read error
 *   fw-verify -T                selftest (RFC 8032 test vector 2)
 *
 * fw-update uses it for the signed update manifest; the image is bound to the manifest by its sha256.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tweetnacl/tweetnacl.c"

void randombytes(u8 *x, u64 n)	/* only key generation and crypto_box use it; never reached from crypto_sign_open */
{
	(void)x, (void)n;
	abort();
}

static unsigned char *slurp(const char *path, size_t *len, size_t max)
{
	FILE *f = fopen(path, "rb");
	unsigned char *b = malloc(max + 1);
	size_t n;

	if (!f || !b)
		return f ? fclose(f) : 0, free(b), NULL;
	n = fread(b, 1, max + 1, f);
	fclose(f);
	if (n > max)
		return free(b), NULL;
	*len = n;
	return b;
}

static int unhex(const unsigned char *s, size_t len, unsigned char *out, size_t n)
{
	size_t i, k = 0;
	int hi = -1;

	for (i = 0; i < len; i++) {
		int c = s[i], v;

		if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
			continue;
		v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (v < 0 || k >= n)
			return -1;
		if (hi < 0)
			hi = v;
		else
			out[k++] = (unsigned char)(hi << 4 | v), hi = -1;
	}
	return k == n && hi < 0 ? 0 : -1;
}

static int verify(const unsigned char pk[32], const unsigned char sig[64], const unsigned char *msg, size_t len)
{
	unsigned char *sm = malloc(len + 64), *m = malloc(len + 64);
	u64 mlen;
	int ok = 0;

	if (sm && m) {
		memcpy(sm, sig, 64);
		memcpy(sm + 64, msg, len);
		ok = crypto_sign_open(m, &mlen, sm, len + 64, pk) == 0;
	}
	free(sm), free(m);
	return ok;
}

static int selftest(void)
{
	static const char *pk = "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
			  *sig = "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
				 "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00";
	unsigned char p[32], s[64], m = 0x72;

	if (unhex((const unsigned char *)pk, 64, p, 32) || unhex((const unsigned char *)sig, 128, s, 64) || !verify(p, s, &m, 1))
		return puts("fw-verify selftest FAILED: valid signature rejected"), 1;
	m ^= 1;
	if (verify(p, s, &m, 1))
		return puts("fw-verify selftest FAILED: altered message accepted"), 1;
	puts("fw-verify selftest ok");
	return 0;
}

int main(int argc, char **argv)
{
	unsigned char pk[32], sig[64], *b, *msg;
	size_t n, len;
	int ok;

	if (argc == 2 && !strcmp(argv[1], "-T"))
		return selftest();
	if (argc != 4)
		return fputs("usage: fw-verify PUBKEY FILE SIG | -T\n", stderr), 2;
	if (!(b = slurp(argv[1], &n, 4096)) || unhex(b, n, pk, 32))
		return free(b), fprintf(stderr, "fw-verify: %s: not 64 hex digits\n", argv[1]), 2;
	free(b);
	if (!(b = slurp(argv[3], &n, 4096)) || unhex(b, n, sig, 64))
		return free(b), fprintf(stderr, "fw-verify: %s: not 128 hex digits\n", argv[3]), 2;
	free(b);
	if (!(msg = slurp(argv[2], &len, 1 << 20)))
		return fprintf(stderr, "fw-verify: %s: cannot read (max 1 MiB)\n", argv[2]), 2;
	ok = verify(pk, sig, msg, len);
	free(msg);
	if (!ok)
		fprintf(stderr, "fw-verify: %s: bad signature\n", argv[2]);
	return ok ? 0 : 1;
}
