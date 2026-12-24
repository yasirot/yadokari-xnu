/*
 * macOS 27 の tracev3 (統合ログ) の圧縮 LZBITMAP を 27 の libcompression でほどき、探す文字の前後の読める所を出す。
 *   tzbm FILE 文字 [前後のバイト数]
 */
int printf(const char *, ...);
int open(const char *, int, ...);
long read(int, void *, unsigned long);
void *malloc(unsigned long);
int memcmp(const void *, const void *, unsigned long);
unsigned long strlen(const char *);
int atoi(const char *);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
typedef unsigned long decode_t(unsigned char *, unsigned long, const unsigned char *, unsigned long, void *, int);
#define COMPRESSION_LZBITMAP 0x702
#define CAP (8ul << 20)
int
main(int c, char **v)
{
	if (c < 3)
		return 2;
	void *lib = dlopen("/usr/lib/libcompression.dylib", 2);
	decode_t *compression_decode_buffer = lib ? (decode_t *)dlsym(lib, "compression_decode_buffer") : 0;
	if (!compression_decode_buffer)
		return 3;
	unsigned char *b = malloc(64ul << 20), *o = malloc(CAP);
	int fd = open(v[1], 0), around = c > 3 ? atoi(v[3]) : 200;
	unsigned long n = 0, l = strlen(v[2]), bad = 0, sets = 0, hits = 0;
	for (long r; fd >= 0 && (r = read(fd, b + n, 1 << 20)) > 0;)
		n += r;
	for (unsigned long p = 0; p + 16 <= n;) {
		unsigned tag = *(unsigned *)(b + p);
		unsigned long sz = *(unsigned long *)(b + p + 8);
		if (tag == 0x600d) {
			unsigned long d = compression_decode_buffer(o, CAP, b + p + 16, sz, 0, COMPRESSION_LZBITMAP);
			sets++;
			bad += d == 0;
			for (unsigned long i = 0; i + l <= d; i++) {
				if (memcmp(o + i, v[2], l))
					continue;
				hits++;
				unsigned long a = i > (unsigned long)around ? i - around : 0, z = i + around < d ? i + around : d;
				printf("tzbm: %lu+%lu: ", sets, i);
				for (int gap = 0; a < z; a++) {
					int ok = o[a] >= 0x20 && o[a] < 0x7f;
					if (ok || !gap)
						printf("%c", ok ? o[a] : '|');
					gap = !ok;
				}
				printf("\n");
				i += around;
			}
		}
		p += 16 + ((sz + 7) & ~7ul);
	}
	printf("tzbm: %s: %lu バイト、chunkset %lu (ほどけない %lu)、当たり %lu\n", v[1], n, sets, bad, hits);
	return 0;
}