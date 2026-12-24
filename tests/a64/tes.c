/*
 * EndpointSecurity の口が生きているか (本物の EndpointSecurity.kext を載せた環境と、載せない環境で比べる)。
 * es_new_client の答え: 0 成功、1 引数、2 INTERNAL (ドライバーにつなげない)、3 entitlement なし、4 TCC、5 root でない
 */
int printf(const char *, ...);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
void *IOServiceMatching(const char *);
unsigned IOServiceGetMatchingService(unsigned, void *);
int IOServiceOpen(unsigned, unsigned, unsigned, unsigned *);
extern unsigned mach_task_self_;
extern void *_NSConcreteGlobalBlock[];
static void
handler(void *b, void *c, const void *m)
{
	(void)b, (void)c, (void)m;
}
static struct { unsigned long res, size; } desc = { 0, 32 };
static struct { void *isa; int flags, res; void (*fn)(void *, void *, const void *); void *desc; } blk;
int
main(void)
{
	unsigned s = IOServiceGetMatchingService(0, IOServiceMatching("EndpointSecurityDriver")), c = 0;
	printf("tes: EndpointSecurityDriver %#x\n", s);
	for (int t = 0; s && t < 3; t++)
		printf("tes: IOServiceOpen type %d = %#x\n", t, IOServiceOpen(s, mach_task_self_, t, &c));
	void *l = dlopen("/usr/lib/libEndpointSecurity.dylib", 2), *cl = 0;
	int (*nw)(void **, void *) = l ? (int (*)(void **, void *))dlsym(l, "es_new_client") : 0;
	if (!nw)
		return printf("tes: libEndpointSecurity が無い\n"), 1;
	blk.isa = _NSConcreteGlobalBlock;
	blk.flags = 1 << 28;
	blk.fn = handler;
	blk.desc = &desc;
	printf("tes: es_new_client = %d\n", nw(&cl, &blk));
	return 0;
}