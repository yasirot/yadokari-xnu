/*
 * 実験 E23: GPU の Shared pool (4 GB) を、使うブロックだけコミットする形にできるか。macOS は起動しない、ホストだけ。
 *
 *   gcc -O2 -Wall -o e23.exe e23.c && e23.exe
 *
 * 今の形: physmem_add_device が SEC_COMMIT で 4 GB を丸ごとコミットし、reims (パッチ 0002 の host_range_blocks.rs) が
 * ブロックごとに切り出して GPU に取り込む (VK_EXT_external_memory_host)。
 * 試す形: SEC_RESERVE で作り、ブロックを取り込む直前にその分だけ VirtualAlloc(MEM_COMMIT) する。
 *
 * 両方の形で同じことをして比べる:
 * 1. 作っただけの時と、ブロックを使った後のシステム全体のコミット
 * 2. 子 (ydkproc の役、CREATE_SUSPENDED) に、コミットの前に置いた 4KB / 64KB のビューが、コミットの後に使えるか。保護の変更も
 * 3. GPU: 取り込めるか、GPU の書きが親と子から見えるか、子の書きを GPU が読めるか
 * 4. 返した後: コミットを返せるか (MEM_DECOMMIT)、同じ所をもう一度使えるか
 * コミットしていない番地を GPU に取り込ませることはしない (ドライバーを危ない道に入れない。使う形でも起きない)
 */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define MB (1ull << 20)
#define POOL (4096 * MB)
#define BLOCK (16 * MB)
#define NBLK 20
#define PARENT_BASE 0xe8680000000ull
#define CHILD_BASE 0x7e0000000000ull

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
static VirtualAlloc2_t va2;
static MapViewOfFile3_t mv3;
static LARGE_INTEGER qpf;
static int nbad;

static double now_us(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1e6 / (double)qpf.QuadPart;
}

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

/* システム全体のコミット (MB)。ほかのアプリの揺れを減らすため 9 回の中央値 */
static double commit_mb(void)
{
	double v[9];
	for (int i = 0; i < 9; i++) {
		PERFORMANCE_INFORMATION p = {.cb = sizeof p};
		GetPerformanceInfo(&p, sizeof p);
		v[i] = (double)p.CommitTotal * (double)p.PageSize / (double)MB;
		Sleep(15);
	}
	qsort(v, 9, sizeof *v, cmp_d);
	return v[4];
}

static void check(int ok, const char *what)
{
	printf("   %s %s\n", ok ? "OK" : "NG", what);
	if (!ok)
		nbad++;
}

static int all_u32(const uint8_t *p, uint64_t n, uint32_t v)
{
	for (uint64_t i = 0; i < n; i += 4)
		if (*(const volatile uint32_t *)(p + i) != v)
			return 0;
	return 1;
}

/* ---- Vulkan ---- */
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance inst;
#define IFN(n) PFN_##n n = (PFN_##n)(void *)gipa(inst, #n)
#define DFN(n) PFN_##n n = (PFN_##n)(void *)gdpa(dev, #n)
#define VK(x)                                                       \
	do {                                                        \
		VkResult r_ = (x);                                  \
		if (r_ != VK_SUCCESS) {                             \
			printf("   NG %s = %d\n", #x, (int)r_);     \
			nbad++;                                     \
			return -1;                                  \
		}                                                   \
	} while (0)

struct gpu {
	VkPhysicalDevice pd;
	VkDevice dev;
	VkQueue q;
	VkCommandPool cp;
	PFN_vkGetDeviceProcAddr gdpa;
	uint32_t types_visible;
	uint64_t align;
	char name[256];
};
struct imp {
	VkDeviceMemory mem;
	VkBuffer buf;
};

static int gpu_open(struct gpu *g, VkPhysicalDevice pd)
{
	memset(g, 0, sizeof *g);
	g->pd = pd;
	IFN(vkGetPhysicalDeviceProperties2);
	IFN(vkEnumerateDeviceExtensionProperties);
	IFN(vkGetPhysicalDeviceQueueFamilyProperties);
	IFN(vkCreateDevice);
	IFN(vkGetDeviceProcAddr);
	VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
	VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp};
	vkGetPhysicalDeviceProperties2(pd, &p);
	snprintf(g->name, sizeof g->name, "%s", p.properties.deviceName);
	if (p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
		return 1;
	uint32_t n = 0;
	vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
	VkExtensionProperties *e = calloc(n ? n : 1, sizeof *e);
	vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e);
	int has = 0;
	for (uint32_t i = 0; i < n; i++)
		has |= !strcmp(e[i].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
	free(e);
	if (!has)
		return 1;
	g->align = hp.minImportedHostPointerAlignment;
	VkQueueFamilyProperties qf[16];
	uint32_t nq = 16, fam = UINT32_MAX;
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
	for (uint32_t i = 0; i < nq && fam == UINT32_MAX; i++)
		if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
			fam = i;
	float pr = 1;
	VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = fam, .queueCount = 1,
				      .pQueuePriorities = &pr};
	/* reims の rt と同じく、番地をシェーダーに渡せる形 (buffer device address) で取り込む */
	VkPhysicalDeviceBufferDeviceAddressFeatures bda = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .bufferDeviceAddress = VK_TRUE};
	const char *ext[] = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
	VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &bda, .queueCreateInfoCount = 1,
				 .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = ext};
	VK(vkCreateDevice(pd, &di, NULL, &g->dev));
	g->gdpa = vkGetDeviceProcAddr;
	PFN_vkGetDeviceProcAddr gdpa = g->gdpa;
	VkDevice dev = g->dev;
	DFN(vkGetDeviceQueue);
	DFN(vkCreateCommandPool);
	vkGetDeviceQueue(dev, fam, 0, &g->q);
	VkCommandPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = fam,
				      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
	VK(vkCreateCommandPool(dev, &ci, NULL, &g->cp));
	return 0;
}

static int gpu_import(struct gpu *g, void *at, uint64_t len, struct imp *o)
{
	PFN_vkGetDeviceProcAddr gdpa = g->gdpa;
	VkDevice dev = g->dev;
	DFN(vkGetMemoryHostPointerPropertiesEXT);
	DFN(vkCreateBuffer);
	DFN(vkGetBufferMemoryRequirements);
	DFN(vkAllocateMemory);
	DFN(vkBindBufferMemory);
	DFN(vkGetBufferDeviceAddress);
	const VkExternalMemoryHandleTypeFlagBits ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
	VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
	VK(vkGetMemoryHostPointerPropertiesEXT(dev, ht, at, &mp));
	VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = ht};
	VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = len,
				 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
					  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
	VK(vkCreateBuffer(dev, &bi, NULL, &o->buf));
	VkMemoryRequirements mr;
	vkGetBufferMemoryRequirements(dev, o->buf, &mr);
	uint32_t ok = mr.memoryTypeBits & mp.memoryTypeBits;
	if (!ok) {
		printf("   NG 使えるメモリの型が無い\n");
		nbad++;
		return -1;
	}
	VkMemoryAllocateFlagsInfo af = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
					.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
	VkImportMemoryHostPointerInfoEXT ii = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .pNext = &af,
					       .handleType = ht, .pHostPointer = at};
	VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ii, .allocationSize = len,
				   .memoryTypeIndex = (uint32_t)__builtin_ctz(ok)};
	VK(vkAllocateMemory(dev, &ai, NULL, &o->mem));
	VK(vkBindBufferMemory(dev, o->buf, o->mem, 0));
	VkBufferDeviceAddressInfo da = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = o->buf};
	if (!vkGetBufferDeviceAddress(dev, &da)) {
		printf("   NG GPU の番地が 0\n");
		nbad++;
		return -1;
	}
	return 0;
}

static void gpu_drop(struct gpu *g, struct imp *o)
{
	PFN_vkGetDeviceProcAddr gdpa = g->gdpa;
	VkDevice dev = g->dev;
	DFN(vkDestroyBuffer);
	DFN(vkFreeMemory);
	vkDestroyBuffer(dev, o->buf, NULL);
	vkFreeMemory(dev, o->mem, NULL);
	memset(o, 0, sizeof *o);
}

/* fill が真なら dst を v で埋める。偽なら src から dst へ写す。終わるまで待つ */
static int gpu_run(struct gpu *g, VkBuffer dst, VkBuffer src, uint64_t len, int fill, uint32_t v)
{
	PFN_vkGetDeviceProcAddr gdpa = g->gdpa;
	VkDevice dev = g->dev;
	DFN(vkAllocateCommandBuffers);
	DFN(vkFreeCommandBuffers);
	DFN(vkBeginCommandBuffer);
	DFN(vkEndCommandBuffer);
	DFN(vkCmdFillBuffer);
	DFN(vkCmdCopyBuffer);
	DFN(vkCmdPipelineBarrier);
	DFN(vkQueueSubmit);
	DFN(vkQueueWaitIdle);
	VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g->cp,
					  .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
	VkCommandBuffer cb;
	VK(vkAllocateCommandBuffers(dev, &ai, &cb));
	VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VK(vkBeginCommandBuffer(cb, &bi));
	if (fill) {
		vkCmdFillBuffer(cb, dst, 0, len, v);
	} else {
		VkBufferCopy c = {0, 0, len};
		vkCmdCopyBuffer(cb, src, dst, 1, &c);
	}
	VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			      .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
	VK(vkEndCommandBuffer(cb));
	VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
	VK(vkQueueSubmit(g->q, 1, &si, VK_NULL_HANDLE));
	VK(vkQueueWaitIdle(g->q));
	vkFreeCommandBuffers(dev, g->cp, 1, &cb);
	return 0;
}

/* ---- 子 ---- */
static HANDLE child_proc(PROCESS_INFORMATION *pi)
{
	char self[MAX_PATH], cmd[MAX_PATH + 16];
	GetModuleFileNameA(NULL, self, sizeof self);
	snprintf(cmd, sizeof cmd, "\"%s\" --child", self);
	STARTUPINFOA si = {.cb = sizeof si};
	return CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, pi) ? pi->hProcess : NULL;
}

/* physmem.c と同じ貼り方: 64KB の placeholder を作り、要るなら 4KB を切り出して、ビューに置き換える */
static int child_view(HANDLE ch, HANDLE sec, uint64_t va, uint64_t off, uint64_t size, DWORD prot)
{
	uint64_t b = va & ~0xffffull;
	if (va2(ch, (void *)(uintptr_t)b, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != (void *)(uintptr_t)b)
		return -1;
	if (size < 0x10000 && !VirtualFreeEx(ch, (void *)(uintptr_t)va, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
		return -2;
	return mv3(sec, ch, (void *)(uintptr_t)va, off, size, MEM_REPLACE_PLACEHOLDER, prot, NULL, 0) == (void *)(uintptr_t)va ? 0 : -3;
}
static int child_rd(HANDLE ch, uint64_t va, uint32_t *v)
{
	SIZE_T got = 0;
	return ReadProcessMemory(ch, (void *)(uintptr_t)va, v, 4, &got) && got == 4;
}
static int child_wr(HANDLE ch, uint64_t va, uint32_t v)
{
	SIZE_T got = 0;
	return WriteProcessMemory(ch, (void *)(uintptr_t)va, &v, 4, &got) && got == 4;
}

static int run(int reserve, VkPhysicalDevice *pds, uint32_t npd)
{
	printf("\n== %s ==\n", reserve ? "試す形: SEC_RESERVE + ブロックごとの MEM_COMMIT" : "今の形: SEC_COMMIT");
	PROCESS_INFORMATION pi;
	HANDLE ch = child_proc(&pi);
	if (!ch)
		return -1;
	double c0 = commit_mb();
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | (reserve ? SEC_RESERVE : SEC_COMMIT),
					(DWORD)(POOL >> 32), (DWORD)POOL, NULL);
	uint8_t *pm = (uint8_t *)(uintptr_t)PARENT_BASE;
	if (!sec || va2(GetCurrentProcess(), pm, POOL, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != pm ||
	    mv3(sec, GetCurrentProcess(), pm, 0, POOL, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) != pm) {
		printf("NG プールを作れない err=%lu\n", GetLastError());
		nbad++;
		return -1;
	}
	double c1 = commit_mb();
	printf("1. 作っただけ: コミット %+.0f MB\n", c1 - c0);

	/* 2 の前半: コミットの前に子へ置く。ブロック 1 の頭から 4KB 読み書き、4KB 読むだけ、64KB 読み書き */
	uint64_t o_rw = BLOCK + 0x3000, o_ro = BLOCK + 0x25000, o_big = BLOCK + 0x100000;
	uint64_t v_rw = CHILD_BASE + 0x3000, v_ro = CHILD_BASE + 0x25000, v_big = CHILD_BASE + 0x100000;
	uint32_t x = 0xdead;
	printf("2. 子のビュー (コミットの前に置く)\n");
	int p1 = child_view(ch, sec, v_rw, o_rw, 0x1000, PAGE_READWRITE), p2 = child_view(ch, sec, v_ro, o_ro, 0x1000, PAGE_READONLY),
	    p3 = child_view(ch, sec, v_big, o_big, 0x10000, PAGE_READWRITE);
	check(!p1 && !p2 && !p3, "4KB 読み書き、4KB 読むだけ、64KB を置ける");
	if (reserve)
		check(!child_rd(ch, v_rw, &x) && !child_rd(ch, v_big, &x), "コミットの前は読めない (0 には見えず、例外になる)");

	/* ブロックを使う: 低い所から順に (reims の Free::take と同じ) */
	double tc[NBLK];
	for (int i = 0; i < NBLK; i++) {
		double a = now_us();
		if (reserve && !VirtualAlloc(pm + (uint64_t)i * BLOCK, BLOCK, MEM_COMMIT, PAGE_READWRITE)) {
			printf("NG コミットできない err=%lu\n", GetLastError());
			nbad++;
			return -1;
		}
		tc[i] = now_us() - a;
	}
	double c2 = commit_mb();
	qsort(tc, NBLK, sizeof *tc, cmp_d);
	printf("   %d ブロック (%llu MB) を使えるようにした: コミット %+.0f MB (作る前から)。1 ブロックのコミット 中央値 %.0f µs、最大 %.0f µs\n",
	       NBLK, NBLK * BLOCK / MB, c2 - c0, tc[NBLK / 2], tc[NBLK - 1]);
	check(child_rd(ch, v_rw, &x) && x == 0 && child_rd(ch, v_ro, &x) && x == 0 && child_rd(ch, v_big + 0xf000, &x) && x == 0,
	      "前に置いたビューが、置き直さずに読める (中身 0)");
	check(child_wr(ch, v_rw, 0x11223344) && *(volatile uint32_t *)(pm + o_rw) == 0x11223344, "子の書きが親に見える");
	DWORD old;
	BOOL up = VirtualProtectEx(ch, (void *)(uintptr_t)v_ro, 0x1000, PAGE_READWRITE, &old);
	printf("   -- 読むだけで置いた 4KB を読み書きに上げる: %s (err=%lu)\n", up ? "できた" : "断られた", up ? 0 : GetLastError());
	BOOL d1 = VirtualProtectEx(ch, (void *)(uintptr_t)v_rw, 0x1000, PAGE_READONLY, &old),
	     d2 = VirtualProtectEx(ch, (void *)(uintptr_t)v_rw, 0x1000, PAGE_READWRITE, &old);
	check(d1 && d2 && child_wr(ch, v_rw, 5), "読み書きで置いた 4KB を、読むだけに下げて戻せる");
	uint64_t v_new = CHILD_BASE + 0x205000;
	check(!child_view(ch, sec, v_new, 2 * BLOCK + 0x5000, 0x1000, PAGE_EXECUTE_READWRITE) && child_wr(ch, v_new, 9),
	      "コミットの後に、実行もできる形で新しく置ける");
	/* 初めて触る速さ (Windows が 0 のページを用意する) */
	double a = now_us();
	for (uint64_t o = 10 * BLOCK; o < 14 * BLOCK; o += 4096)
		*(volatile uint8_t *)(pm + o) = 0;
	printf("   初めて触る 64 MB: %.1f ms\n", (now_us() - a) / 1000);

	/* 3. GPU */
	for (uint32_t d = 0; d < npd; d++) {
		struct gpu g;
		int r = gpu_open(&g, pds[d]);
		if (r) {
			printf("3. GPU: %s は飛ばす (%s)\n", g.name, r > 0 ? "取り込みの拡張なし" : "開けない");
			continue;
		}
		printf("3. GPU: %s (番地の揃え %llu)\n", g.name, (unsigned long long)g.align);
		double g0 = commit_mb();
		struct imp im[NBLK] = {0};
		double ti[NBLK];
		int ok = 1;
		for (int i = 0; i < NBLK && ok; i++) {
			a = now_us();
			ok = !gpu_import(&g, pm + (uint64_t)i * BLOCK, BLOCK, &im[i]);
			ti[i] = now_us() - a;
		}
		check(ok, "20 ブロックを取り込める");
		if (!ok)
			continue;
		qsort(ti, NBLK, sizeof *ti, cmp_d);
		printf("   取り込み 1 回 中央値 %.0f µs、取り込みで増えたコミット %+.0f MB\n", ti[NBLK / 2], commit_mb() - g0);
		uint32_t pat = 0xa5000000u | (d << 8) | (uint32_t)reserve;
		int bad = 0;
		for (int i = 0; i < NBLK; i++)
			bad |= gpu_run(&g, im[i].buf, 0, BLOCK, 1, pat + (uint32_t)i * 0x10000);
		for (int i = 0; i < NBLK && !bad; i++)
			bad |= !all_u32(pm + (uint64_t)i * BLOCK, BLOCK, pat + (uint32_t)i * 0x10000);
		check(!bad, "GPU が埋めた全部のブロックが、親から 1 語も違わず読める");
		check(child_rd(ch, v_big + 0x4000, &x) && x == pat + 0x10000, "GPU の書きが、コミットの前に置いた子のビューから見える");
		check(child_wr(ch, v_big, 0xc0ffee00u + d) && !gpu_run(&g, im[7].buf, im[1].buf, BLOCK, 0, 0) &&
			      *(volatile uint32_t *)(pm + 7 * BLOCK + 0x100000) == 0xc0ffee00u + d,
		      "子の書きを GPU が読める (ブロック 1 → 7 の写し)");
		/* 4. 返して、もう一度使う */
		for (int i = 0; i < NBLK; i++)
			gpu_drop(&g, &im[i]);
		struct imp again = {0};
		int rc = reserve ? VirtualAlloc(pm, BLOCK, MEM_COMMIT, PAGE_READWRITE) != NULL : 1;
		check(rc && *(volatile uint32_t *)pm == pat && !gpu_import(&g, pm, BLOCK, &again) &&
			      !gpu_run(&g, again.buf, 0, BLOCK, 1, 7) && all_u32(pm, BLOCK, 7),
		      "4. 返した所をもう一度コミットして (中身は残る)、取り込み直せる");
		if (again.mem)
			gpu_drop(&g, &again);
		PFN_vkGetDeviceProcAddr gdpa = g.gdpa;
		VkDevice dev = g.dev;
		DFN(vkDestroyCommandPool);
		DFN(vkDestroyDevice);
		vkDestroyCommandPool(dev, g.cp, NULL);
		vkDestroyDevice(dev, NULL);
	}
	if (reserve) {
		BOOL f = VirtualFree(pm + 5 * BLOCK, BLOCK, MEM_DECOMMIT);
		DWORD fe = f ? 0 : GetLastError();
		printf("4. MEM_DECOMMIT でコミットを返す: %s (err=%lu)\n", f ? "できた" : "断られた", fe);
	}
	TerminateProcess(ch, 0);
	WaitForSingleObject(ch, INFINITE);
	CloseHandle(pi.hThread);
	CloseHandle(ch);
	UnmapViewOfFile(pm);
	CloseHandle(sec);
	printf("   片付けた後: コミット %+.0f MB (作る前から)\n", commit_mb() - c0);
	return 0;
}

int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc >= 2 && !strcmp(argv[1], "--child")) {
		Sleep(INFINITE);
		return 0;
	}
	QueryPerformanceFrequency(&qpf);
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	va2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	mv3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	HMODULE vk = LoadLibraryA("vulkan-1.dll");
	gipa = vk ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr") : NULL;
	if (!va2 || !mv3 || !gipa) {
		printf("要る関数が無い\n");
		return 1;
	}
	IFN(vkCreateInstance);
	VkApplicationInfo ap = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
	VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ap};
	if (vkCreateInstance(&ic, NULL, &inst) != VK_SUCCESS) {
		printf("Vulkan を始められない\n");
		return 1;
	}
	IFN(vkEnumeratePhysicalDevices);
	VkPhysicalDevice pds[8];
	uint32_t npd = 8;
	vkEnumeratePhysicalDevices(inst, &npd, pds);
	for (int rep = 0; rep < 2; rep++)
		for (int m = 0; m < 2; m++)
			run(m, pds, npd);
	printf("\nNG %d\n", nbad);
	return nbad != 0;
}
