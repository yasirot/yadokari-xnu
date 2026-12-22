/*
 * work_interval_instance_start / _update / _finish (work_interval_ctl の操作 6、7、8) が通るか。coreaudiod が I/O の 1 周ごとに
 * os_workgroup_interval_start から使う。公開の xnu には無く、パッチ 0062 で足した。
 * libSystem に動的に結ぶ arm64 のプログラム (A64_DYN=twi bash tests/a64/build-dyn.sh)。終了コードは外れた数
 */
typedef unsigned long long u64;
typedef unsigned int u32;
extern int printf(const char *, ...);
extern int *__error(void);
extern u64 mach_absolute_time(void);
extern u32 mach_thread_self(void);
extern int thread_policy_set(u32, u32, u32 *, u32);
extern int work_interval_create(void **, u32);
extern int work_interval_join(void *);
extern int work_interval_leave(void);
extern int work_interval_destroy(void *);
extern void *work_interval_instance_alloc(void *);
extern void work_interval_instance_free(void *);
extern void work_interval_instance_clear(void *);
extern void work_interval_instance_set_start(void *, u64);
extern void work_interval_instance_set_deadline(void *, u64);
extern void work_interval_instance_set_finish(void *, u64);
extern u64 work_interval_instance_get_id(void *);
extern int work_interval_instance_start(void *);
extern int work_interval_instance_update(void *);
extern int work_interval_instance_finish(void *);

static int bad;
static void want(const char *what, int r, int err)
{
	int e = r ? *__error() : 0, ok = err ? (r == -1 && e == err) : r == 0;
	if (!ok)
		bad++;
	printf("twi: %s %s: 戻り %d errno %d\n", ok ? "ok" : "だめ", what, r, e);
}

int main(void)
{
	void *wi = 0;
	u64 last = 0;
	int i, up = 1;

	/* JOINABLE | GROUP | UNRESTRICTED | COREAUDIO: 権限の要らない形 */
	want("create", work_interval_create(&wi, 0x10000007), 0);
	if (!wi)
		return 1;
	void *in = work_interval_instance_alloc(wi);
	work_interval_instance_set_start(in, mach_absolute_time());
	work_interval_instance_set_deadline(in, mach_absolute_time() + 10000000);
	want("加わる前の start は EINVAL", work_interval_instance_start(in), 22);
	want("実時間でないスレッドの join は EINVAL", work_interval_join(wi), 22);
	u32 tc[4] = {10000000, 3000000, 5000000, 1};	/* THREAD_TIME_CONSTRAINT_POLICY: 周期、計算、期限 (ns)、割り込み可 */
	int kr = thread_policy_set(mach_thread_self(), 2, tc, 4);
	printf("twi: %s thread_policy_set %d\n", kr ? "だめ" : "ok", kr);
	bad += kr != 0;
	want("join", work_interval_join(wi), 0);
	for (i = 0; i < 3; i++) {
		u64 t = mach_absolute_time();
		work_interval_instance_clear(in);
		work_interval_instance_set_start(in, t);
		work_interval_instance_set_deadline(in, t + 10000000);
		want("start", work_interval_instance_start(in), 0);
		if (work_interval_instance_get_id(in) <= last)
			up = 0;
		last = work_interval_instance_get_id(in);
		work_interval_instance_set_deadline(in, t + 12000000);
		want("update", work_interval_instance_update(in), 0);
		work_interval_instance_set_finish(in, mach_absolute_time());
		want("finish", work_interval_instance_finish(in), 0);
	}
	if (!up)
		bad++;
	printf("twi: %s instance の番号が増える (最後 %llu)\n", up ? "ok" : "だめ", last);
	work_interval_instance_free(in);
	want("leave", work_interval_leave(), 0);
	want("destroy", work_interval_destroy(wi), 0);
	printf("twi: 外れ %d 個\n", bad);
	return bad;
}
