/*
 * namitool: the part of building an iOS system that is too slow for Python, in one small program with no
 * library behind it, for Linux, macOS and Windows (tools/namitool/build.py builds all of them).
 *
 *   namitool aea KEYHEX IN OFFSET LENGTH OUT   decrypt an Apple encrypted archive (AEA1, profile 1, as the
 *                                              disk images in an IPSW are) that lies at OFFSET in IN, for
 *                                              example inside the IPSW itself; every part is checked
 *                                              against its MAC. Prints "progress DONE TOTAL" lines.
 *   namitool lzfse IN OUT                      decompress one LZFSE/LZVN stream
 *   namitool decode                            decompress what comes in on standard input, until it ends:
 *                                              a request is kind ('e' LZFSE, 'n' LZVN, 'b' LZBITMAP), three
 *                                              zero bytes, u32 unpacked size, u32 packed size, the data;
 *                                              the answer is u32 size (0: damaged) and the unpacked data
 *   namitool cache|macho|macho-list|census|resign|word ...   as tools/pacstrip/pacstrip.c
 *
 * The AEA key comes from the caller (installer/aea.py asks Apple's public key server for it).
 */
#define main pacstrip_main
#include "../pacstrip/pacstrip.c"
#undef main

#include "lzfse/lzfse.h"
#include "zbitmap/libzbitmap.h"

static uint32_t le32(const uint8_t *p) { return rd32(p); }
static uint64_t le64(const uint8_t *p) { return rd64(p); }

/* HKDF-SHA-256 */
static void
hkdf(const uint8_t *salt, size_t saltlen, const uint8_t ikm[32], const char *label, const uint32_t *num,
    uint8_t *out, size_t n)
{
	uint8_t prk[32], t[32], info[16];
	size_t infolen = strlen(label), tlen = 0;
	uint8_t i = 1;
	struct hmac h;

	hmac_init(&h, salt, saltlen);
	sha256_add(&h.in, ikm, 32);
	hmac_end(&h, prk);
	memcpy(info, label, infolen);
	if (num) {
		for (int b = 0; b < 4; b++)
			info[infolen + (size_t)b] = (uint8_t)(*num >> 8 * b);
		infolen += 4;
	}
	while (n) {
		size_t k = n < 32 ? n : 32;

		hmac_init(&h, prk, 32);
		sha256_add(&h.in, t, tlen);
		sha256_add(&h.in, info, infolen);
		sha256_add(&h.in, &i, 1);
		hmac_end(&h, t);
		memcpy(out, t, k);
		out += k;
		n -= k;
		tlen = 32;
		i++;
	}
}

/* derived key: 32 bytes for the MAC, 32 for AES, 16 for the counter. 0: the MAC over data is mac */
static int
unseal(const uint8_t dk[80], uint8_t *data, size_t n, const uint8_t *assoc, size_t na, const uint8_t *assoc2,
    size_t na2, const uint8_t mac[32])
{
	uint8_t got[32], len[8];
	uint64_t total = na + na2;
	struct hmac h;

	for (int b = 0; b < 8; b++)
		len[b] = (uint8_t)(total >> 8 * b);
	hmac_init(&h, dk, 32);
	sha256_add(&h.in, assoc, na);
	sha256_add(&h.in, assoc2, na2);
	sha256_add(&h.in, data, n);
	sha256_add(&h.in, len, 8);
	hmac_end(&h, got);
	if (memcmp(got, mac, 32) != 0)
		return -1;
	aes256_ctr(dk + 32, dk + 64, data, n);
	return 0;
}

struct aea_cluster {
	uint64_t off;       /* of its first segment, in the archive */
	uint8_t key[32];
	uint32_t *raw, *packed;
	uint8_t *macs;
};

struct aea {
	const char *in, *out;
	uint64_t base, size;
	uint32_t segsize, perclus, nclus;
	struct aea_cluster *clus;
	uint64_t done;
	int algo, bad;
};

static int
read_at(FILE *f, uint64_t off, void *p, size_t n)
{
	return port_fseek(f, off) == 0 && fread(p, 1, n, f) == n ? 0 : -1;
}

static void
aea_cluster_run(uint64_t c, void *arg)
{
	struct aea *a = arg;
	struct aea_cluster *cl = &a->clus[c];
	FILE *in = port_fopen(a->in, "rb"), *out = port_fopen(a->out, "r+b");
	uint8_t *buf = malloc(a->segsize), *raw = malloc((size_t)a->segsize + 1), *scratch = malloc(lzfse_decode_scratch_size());
	uint64_t off = cl->off;

	if (!in || !out || !buf || !raw || !scratch)
		goto fail;
	setvbuf(in, NULL, _IOFBF, 1 << 20);
	setvbuf(out, NULL, _IONBF, 0);
	for (uint32_t s = 0; s < a->perclus && !a->bad; s++) {
		uint64_t to = ((uint64_t)c * a->perclus + s) * a->segsize;
		uint32_t n = cl->raw[s], packed = cl->packed[s];
		uint8_t dk[80], *data = buf;

		if (to >= a->size || n == 0)
			break;
		if (n > a->segsize || packed > a->segsize || to + n > a->size)
			goto fail;
		if (read_at(in, a->base + off, buf, packed) != 0)
			goto fail;
		off += packed;
		hkdf(NULL, 0, cl->key, "AEA_SK", &s, dk, sizeof(dk));
		if (unseal(dk, buf, packed, NULL, 0, NULL, 0, cl->macs + 32 * s) != 0)
			goto fail;
		if (packed != n) {
			if (a->algo != 'e' && a->algo != 'f')
				goto fail;
			if (lzfse_decode_buffer(raw, (size_t)n + 1, buf, packed, scratch) != n)
				goto fail;
			data = raw;
		}
		/* leave runs of zeros as holes */
		if (data[0] != 0 || memcmp(data, data + 1, n - 1) != 0)
			if (port_fseek(out, to) != 0 || fwrite(data, 1, n, out) != n)
				goto fail;
	}
	printf("progress %llu %u\n", (unsigned long long)__atomic_add_fetch(&a->done, 1, __ATOMIC_RELAXED), a->nclus);
	fflush(stdout);
	if (fclose(out) != 0)
		a->bad = 1;
	out = NULL;
	if (0) {
fail:
		a->bad = 1;
	}
	if (in)
		fclose(in);
	if (out)
		fclose(out);
	free(buf);
	free(raw);
	free(scratch);
}

static int
aea_fail(const char *why)
{
	fprintf(stderr, "aea: %s\n", why);
	return 1;
}

static int
do_aea(char **arg)
{
	struct aea a = { 0 };
	uint8_t key[32], fixed[12], salt[32], root_mac[32], root[48], cmac[32], amk[32], dk[80], *auth;
	uint64_t length = strtoull(arg[3], NULL, 10), at;
	uint32_t profile, authlen, cksum;
	FILE *f, *o;

	if (strlen(arg[0]) != 64)
		return aea_fail("the key is not 32 bytes in hexadecimal");
	for (int i = 0; i < 32; i++) {
		char h[3] = { arg[0][2 * i], arg[0][2 * i + 1], 0 };

		key[i] = (uint8_t)strtoul(h, NULL, 16);
	}
	aes_tables();
	a.in = arg[1];
	a.base = strtoull(arg[2], NULL, 10);
	a.out = arg[4];
	if (!(f = port_fopen(a.in, "rb")))
		return aea_fail("cannot open the input");
	if (read_at(f, a.base, fixed, 12) != 0 || memcmp(fixed, "AEA1", 4) != 0)
		return aea_fail("not an Apple encrypted archive");
	profile = le32(fixed + 4);
	authlen = le32(fixed + 8);
	if ((profile & 0xffffff) != 1 || authlen > 1 << 20 || 12 + (uint64_t)authlen + 144 > length)
		return aea_fail("this kind of Apple encrypted archive is not supported");
	auth = malloc(authlen + 1u);
	if (!auth || fread(auth, 1, authlen, f) != authlen || fread(salt, 1, 32, f) != 32 || fread(root_mac, 1, 32, f) != 32 ||
	    fread(root, 1, 48, f) != 48 || fread(cmac, 1, 32, f) != 32)
		return aea_fail("the archive is cut short");
	at = 12 + (uint64_t)authlen + 144;
	hkdf(salt, 32, key, "AEA_AMK", &profile, amk, 32);
	hkdf(NULL, 0, amk, "AEA_RHEK", NULL, dk, 80);
	if (unseal(dk, root, 48, cmac, 32, auth, authlen, root_mac) != 0)
		return aea_fail("wrong key, or the archive is damaged");
	a.size = le64(root);
	a.segsize = le32(root + 16);
	a.perclus = le32(root + 20);
	a.algo = root[24];
	cksum = root[25] == 0 ? 0 : root[25] == 1 ? 8 : 32;
	if (!a.segsize || a.segsize > 64u << 20 || !a.perclus || a.perclus > 65536)
		return aea_fail("bad sizes in the header");
	a.nclus = (uint32_t)((a.size + (uint64_t)a.segsize * a.perclus - 1) / ((uint64_t)a.segsize * a.perclus));
	a.clus = calloc(a.nclus + 1u, sizeof(*a.clus));

	/* the cluster headers say where the next one is, so walk them first */
	for (uint32_t c = 0; c < a.nclus; c++) {
		struct aea_cluster *cl = &a.clus[c];
		size_t hlen = (size_t)a.perclus * (8 + cksum), mlen = 32 + (size_t)a.perclus * 32;
		uint8_t *h = malloc(hlen), *m = malloc(mlen);

		if (!h || !m || at + hlen + mlen > length || read_at(f, a.base + at, h, hlen) != 0 || fread(m, 1, mlen, f) != mlen)
			return aea_fail("the archive is cut short");
		hkdf(NULL, 0, amk, "AEA_CK", &c, cl->key, 32);
		hkdf(NULL, 0, cl->key, "AEA_CHEK", NULL, dk, 80);
		if (unseal(dk, h, hlen, m, mlen, NULL, 0, cmac) != 0)
			return aea_fail("a part of the archive is damaged");
		memcpy(cmac, m, 32);
		cl->macs = m + 32;
		cl->raw = malloc(a.perclus * sizeof(uint32_t));
		cl->packed = malloc(a.perclus * sizeof(uint32_t));
		at += hlen + mlen;
		cl->off = at;
		for (uint32_t s = 0; s < a.perclus; s++) {
			cl->raw[s] = le32(h + s * (8 + cksum));
			cl->packed[s] = le32(h + s * (8 + cksum) + 4);
			at += cl->packed[s];
		}
		free(h);
	}
	fclose(f);
	if (at > length)
		return aea_fail("the archive is cut short");
	if (!(o = port_fopen(a.out, "wb")))
		return aea_fail("cannot create the output");
	if (a.size && (port_fseek(o, a.size - 1) != 0 || fputc(0, o) == EOF))
		return aea_fail("cannot write the output (is the disk full?)");
	if (fclose(o) != 0)
		return aea_fail("cannot write the output (is the disk full?)");
	port_parallel(a.nclus, aea_cluster_run, &a);
	if (a.bad)
		return aea_fail("a part of the archive is damaged, or the disk is full");
	printf("aea: %llu bytes\n", (unsigned long long)a.size);
	return 0;
}

static int
do_lzfse(const char *in, const char *out)
{
	uint64_t n;
	uint8_t *src = map_file(in, 0, &n), *dst = NULL;
	size_t cap = (size_t)n * 4 + (1 << 20), got;
	FILE *f;

	for (;;) {
		dst = realloc(dst, cap);
		if (!dst)
			return 1;
		got = lzfse_decode_buffer(dst, cap, src, (size_t)n, NULL);
		if (got < cap)
			break;
		cap *= 2;
	}
	if (!got || !(f = port_fopen(out, "wb")) || fwrite(dst, 1, got, f) != got || fclose(f) != 0) {
		fprintf(stderr, "lzfse: cannot decompress %s\n", in);
		return 1;
	}
	return 0;
}

#define DECODE_MAX (64u << 20)
static int
do_decode(void)
{
	uint8_t head[12], *src = NULL, *dst = NULL, *scratch = malloc(lzfse_decode_scratch_size());
	uint32_t srccap = 0, dstcap = 0;

#ifdef _WIN32
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	while (fread(head, 1, 12, stdin) == 12) {
		uint32_t n = le32(head + 4), packed = le32(head + 8), got = 0;
		uint32_t room = packed + 16; /* an LZVN stream gets a block header and an end marker */
		size_t out = 0;

		if (n > DECODE_MAX || packed > DECODE_MAX)
			return 1;
		if (room > srccap)
			src = realloc(src, srccap = room);
		if (n + 1 > dstcap)
			dst = realloc(dst, dstcap = n + 1);
		if (!src || !dst || !scratch)
			return 1;
		if (fread(src + 12, 1, packed, stdin) != packed)
			return 1;
		if (head[0] == 'b') {
			if (zbm_decompress(dst, n, src + 12, packed, &out) == 0)
				got = (uint32_t)out;
		} else if (head[0] == 'n') {
			memcpy(src, "bvxn", 4);
			memcpy(src + 4, head + 4, 8);
			memcpy(src + 12 + packed, "bvx$", 4);
			got = (uint32_t)lzfse_decode_buffer(dst, n + 1, src, packed + 16, scratch);
		} else {
			got = (uint32_t)lzfse_decode_buffer(dst, n + 1, src + 12, packed, scratch);
		}
		if (got > n)
			got = 0;
		for (int b = 0; b < 4; b++)
			head[b] = (uint8_t)(got >> 8 * b);
		if (fwrite(head, 1, 4, stdout) != 4 || fwrite(dst, 1, got, stdout) != got || fflush(stdout) != 0)
			return 1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	argv = port_args(&argc, argv);
	if (argc == 7 && strcmp(argv[1], "aea") == 0)
		return do_aea(argv + 2);
	if (argc == 4 && strcmp(argv[1], "lzfse") == 0)
		return do_lzfse(argv[2], argv[3]);
	if (argc == 2 && strcmp(argv[1], "decode") == 0)
		return do_decode();
	if (argc < 2) {
		fprintf(stderr, "usage: namitool aea KEYHEX IN OFFSET LENGTH OUT\n       namitool lzfse IN OUT\n       namitool decode\n");
		return usage();
	}
	return pacstrip_main(argc, argv);
}
