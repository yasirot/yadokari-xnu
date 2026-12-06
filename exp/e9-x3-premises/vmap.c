/* E9-1: このプロセスの番地の地図のうち、Darwin の共有領域 (0x7FF800000000〜0x7FFFFE000000) と commpage (0x7FFFFFE00000) の
 * あたりに何が置かれているか */
#include <windows.h>
#include <stdio.h>
#include <psapi.h>
int main(void)
{
	unsigned char *p = (unsigned char *)0x7FF000000000ull;
	MEMORY_BASIC_INFORMATION m;
	while ((unsigned long long)p < 0x800000000000ull && VirtualQuery(p, &m, sizeof m)) {
		if (m.State != MEM_FREE) {
			char name[MAX_PATH] = "";
			GetMappedFileNameA(GetCurrentProcess(), m.BaseAddress, name, sizeof name);
			printf("%p-%p %s %s %s\n", m.BaseAddress, (char *)m.BaseAddress + m.RegionSize,
			       m.State == MEM_RESERVE ? "reserve" : "commit",
			       m.Type == MEM_IMAGE ? "image" : m.Type == MEM_MAPPED ? "mapped" : "private", name);
		}
		p = (unsigned char *)m.BaseAddress + m.RegionSize;
	}
	return 0;
}
