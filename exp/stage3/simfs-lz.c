/* simfs.py 用: tools/aea/aeadec.c の LZFSE の展開だけを DLL にする。作り方は simfs.py の頭 */
#define main aeamain
#include "../../tools/aea/aeadec.c"
#undef main
__declspec(dllexport) int lz(const u8 *s, size_t n, u8 *o, size_t c)
{
	static int k;
	if (!k) {
		lz_init();
		k = 1;
	}
	return lzfse(s, n, o, c);
}