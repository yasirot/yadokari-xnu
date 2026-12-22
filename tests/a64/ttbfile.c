/*
 * 共有キャッシュの外の Mach-O (src/a64/tbfile.h) の時刻の決め打ちが、読み込んだ後に直っているか。引数はそのファイルの道
 * (小さな環境では CoreAudio.component と AudioDSP.component の本体を /apple に置く。Apple のファイルなので、リポジトリには入れない)
 */
#include <stdint.h>
typedef unsigned long long u64;
extern int printf(const char *, ...);
extern void *dlopen(const char *, int);
extern char *dlerror(void);
extern unsigned _dyld_image_count(void);
extern const void *_dyld_get_image_header(unsigned);
extern const char *_dyld_get_image_name(unsigned);
extern int memcmp(const void *, const void *, unsigned long);
#include "../../src/a64/tbfix.h"
#include "../../src/a64/tbfile.h"

int main(int argc, char **argv)
{
	int bad = 0, seen = 0;
	for (int a = 1; a < argc; a++) {
		if (!dlopen(argv[a], 1)) {
			printf("ttbfile: dlopen %s: %s\n", argv[a], dlerror());
			bad++;
		}
	}
	for (unsigned i = 0; i < _dyld_image_count(); i++) {
		const uint8_t *h = _dyld_get_image_header(i);
		const uint32_t *w = (const uint32_t *)h;
		for (uint32_t k = 0, o = 32; k < w[4]; k++, o += *(const uint32_t *)(h + o + 4)) {
			if (*(const uint32_t *)(h + o) != 0x1b)
				continue;
			for (unsigned t = 0; t < sizeof tb_files / sizeof *tb_files; t++) {
				if (memcmp(tb_files[t].uuid, h + o + 8, 16))
					continue;
				int put = 0, old = 0, other = 0;
				for (uint32_t j = 0; j < tb_files[t].n; j++) {
					const struct tb_fix *f = &tb_files[t].fx[j];
					if (!memcmp(h + f->va, f->put, f->n * 4))
						put++;
					else if (!memcmp(h + f->va, f->old, f->n * 4))
						old++;
					else
						other++;
				}
				printf("ttbfile: %s: 直した %d、元のまま %d、ほか %d\n", _dyld_get_image_name(i), put, old, other);
				seen++;
				bad += old + other;
			}
		}
	}
	printf("ttbfile: %s (%d 個)\n", bad || !seen ? "だめ" : "OK", seen);
	return bad || !seen;
}
