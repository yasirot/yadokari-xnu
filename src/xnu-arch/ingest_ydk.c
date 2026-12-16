/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 書き換えの表に無いコードのファイルをホストに送る (host ops 版 20 の code_ingest)。
 *
 * コードのページの書き換え (patch_ydk.c) は、ホストが前もって調べたファイル (--patchdir) しか直せない。インストールで
 * 入るファイルやマウントしたボリュームのファイルは、書き換えずに走って syscall が Windows に行く。そこで署名を受け
 * 付ける時 (macf_ydk.c の mpo_vnode_check_signature。exec と dyld の F_ADDFILESIGS で、最初のコードのページを置く前)
 * に、ファイルの頭 4KB と大きさをホストに見せ、知らないファイルなら中身を丸ごと送る。ホストはそれを調べて表に足す。
 * 知らないファイルのページは書き換えないので、ここでは元の中身が読める (書き換えた後のページも、vn_rdwr には元の中身が
 * 見える。patch_ydk.c とパッチ 0046)
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/ubc.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void IOSleep(unsigned milliseconds);

#define YDK_INGEST_CHUNK (1u << 20)

static int
ingest_read(struct vnode *vp, void *buf, int len, off_t off)
{
	int resid = 0;
	int e = vn_rdwr(UIO_READ, vp, (caddr_t)buf, len, off, UIO_SYSSPACE, 0, vfs_context_ucred(vfs_context_current()),
	    &resid, current_proc());
	if (e == 0 && resid != 0) {
		e = EIO;
	}
	return e;
}

/*
 * 依存を先に取り込む (起動の引数 ydk_ingest_deps=1。既定 0。todo の firstrun、12-06)。初めて動くライブラリは、dyld が 1 つずつ
 * 読み込む順に取り込まれ、1 つ終わるまで次へ進まない (Safari の更新の後で 30 個余りが数珠つなぎになり 14 秒ほど)。
 * 知らないファイルを送り始める前に、その x86_64 の分の load command から依存 (LC_LOAD_DYLIB など) を読み、パスを解いて、
 * 裏のカーネルのスレッドで取り込み始める (同時に DEP_MAX 本まで。あふれた分はふつうの道で後から取り込む)。依存の依存も
 * 同じ道でたどる。dyld が実際にそこへ来た時は、BEGIN が BUSY (送っている、調べている) か 0 (済み) を返す。
 * パス: 絶対パス、@loader_path、@rpath (LC_RPATH。@loader_path を解く)。@executable_path は分からないので飛ばす。
 * 共有キャッシュの中の dylib はディスクに無いので vnode_lookup が失敗して飛ぶ
 */
extern kern_return_t kernel_thread_start(void (*fn)(void *, int), void *arg, thread_t *new_thread);
extern void thread_deallocate(thread_t thread);
extern kern_return_t thread_terminate(thread_t thread);
extern thread_t current_thread(void);
#define DEP_MAX 8
#define DEP_HDR (64 * 1024)
static int ydk_ingest_deps = -1;
static volatile int dep_active;
static volatile uint64_t dep_started, dep_skipped;

#define DEP_CAND 4
struct dep_job {
	int n;
	char path[DEP_CAND][MAXPATHLEN]; /* 候補 (@rpath の LC_RPATH ごと)。初めに見つかったものを取り込む */
};

static void
dep_thread(void *arg, int wr)
{
	(void)wr;
	struct dep_job *j = arg;
	/* パスを引くのはこのスレッドで (呼んだスレッドは署名の確かめの最中で、錠を持っているかもしれない) */
	for (int i = 0; i < j->n; i++) {
		struct vnode *vp = NULL;
		if (vnode_lookup(j->path[i], 0, &vp, vfs_context_kernel()) != 0) {
			continue;
		}
		if (vnode_isreg(vp)) {
			(void)ydk_code_ingest(vp);
		}
		vnode_put(vp);
		break;
	}
	kfree_data(j, sizeof(*j));
	__atomic_sub_fetch(&dep_active, 1, __ATOMIC_RELAXED);
	thread_terminate(current_thread());
}

static void
dep_start(struct dep_job *cand)
{
	if (__atomic_add_fetch(&dep_active, 1, __ATOMIC_RELAXED) > DEP_MAX) {
		__atomic_sub_fetch(&dep_active, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&dep_skipped, 1, __ATOMIC_RELAXED);
		return;
	}
	struct dep_job *j = kalloc_data(sizeof(*j), Z_WAITOK);
	thread_t th = NULL;
	if (j != NULL) {
		memcpy(j, cand, sizeof(*j));
		if (kernel_thread_start(dep_thread, j, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
			__atomic_fetch_add(&dep_started, 1, __ATOMIC_RELAXED);
			return;
		}
		kfree_data(j, sizeof(*j));
	}
	__atomic_sub_fetch(&dep_active, 1, __ATOMIC_RELAXED);
}

/* name (@loader_path、@rpath を含みうる) を解いて取り込みを始める。dir は読んでいるファイルのフォルダ。cand は作業用 */
static void
dep_resolve(const char *name, const char *dir, const char *const *rpaths, int nrp, struct dep_job *cand)
{
	cand->n = 0;
	if (name[0] == '/') {
		strlcpy(cand->path[cand->n++], name, MAXPATHLEN);
	} else if (strncmp(name, "@loader_path/", 13) == 0) {
		snprintf(cand->path[cand->n++], MAXPATHLEN, "%s/%s", dir, name + 13);
	} else if (strncmp(name, "@rpath/", 7) == 0) {
		for (int i = 0; i < nrp && cand->n < DEP_CAND; i++) {
			const char *rp = rpaths[i];
			if (strncmp(rp, "@loader_path", 12) == 0) {
				snprintf(cand->path[cand->n++], MAXPATHLEN, "%s%s/%s", dir, rp + 12, name + 7);
			} else if (rp[0] == '/') {
				snprintf(cand->path[cand->n++], MAXPATHLEN, "%s/%s", rp, name + 7);
			}
		}
	}
	if (cand->n > 0) {
		dep_start(cand);
	}
}
/* vp (頭 4KB は head) の x86_64 の分の依存を読んで取り込みを始める。path は vp のパス */
static void
dep_scan(struct vnode *vp, const uint8_t *head, off_t size, const char *path)
{
	uint64_t off = 0;
	uint32_t magic = *(const uint32_t *)head;
	if (magic == 0xbebafecau) { /* FAT_CIGAM (fat の頭はビッグエンディアン) */
		uint32_t narch = __builtin_bswap32(*(const uint32_t *)(head + 4));
		int found = 0;
		for (uint32_t i = 0; i < narch && 8 + (i + 1) * 20 <= 4096; i++) {
			const uint8_t *a = head + 8 + i * 20;
			if (__builtin_bswap32(*(const uint32_t *)a) == 0x01000007u) { /* CPU_TYPE_X86_64 */
				off = __builtin_bswap32(*(const uint32_t *)(a + 8));
				found = 1;
				break;
			}
		}
		if (!found) {
			return;
		}
	} else if (magic != 0xfeedfacfu) { /* MH_MAGIC_64 */
		return;
	}
	if ((off_t)off + 32 > size) {
		return;
	}
	uint8_t *h = kalloc_data(DEP_HDR, Z_WAITOK);
	struct dep_job *tmp = kalloc_data(sizeof(struct dep_job), Z_WAITOK);
	char *dir = kalloc_data(MAXPATHLEN, Z_WAITOK);
	if (h == NULL || tmp == NULL || dir == NULL) {
		goto out;
	}
	int n = (int)((off_t)off + DEP_HDR <= size ? DEP_HDR : size - (off_t)off);
	if (ingest_read(vp, h, n, (off_t)off) != 0 || *(const uint32_t *)h != 0xfeedfacfu) {
		goto out;
	}
	uint32_t ncmds = *(const uint32_t *)(h + 16), sizeofcmds = *(const uint32_t *)(h + 20);
	if ((uint64_t)32 + sizeofcmds > (uint64_t)n) {
		goto out;
	}
	strlcpy(dir, path, MAXPATHLEN);
	char *sl = strrchr(dir, '/');
	if (sl == NULL) {
		goto out;
	}
	*sl = 0;
	/* 1 周目で LC_RPATH、2 周目で依存 */
	const char *rpaths[16];
	int nrp = 0;
	for (int pass = 0; pass < 2; pass++) {
		uint32_t o = 32;
		for (uint32_t i = 0; i < ncmds && o + 8 <= 32 + sizeofcmds; i++) {
			uint32_t cmd = *(const uint32_t *)(h + o), cs = *(const uint32_t *)(h + o + 4);
			if (cs < 12 || o + cs > 32 + sizeofcmds) {
				break;
			}
			uint32_t no = *(const uint32_t *)(h + o + 8);
			const char *nm = no < cs ? (const char *)(h + o + no) : NULL;
			if (nm != NULL && memchr(nm, 0, cs - no) == NULL) {
				nm = NULL; /* 終わりの 0 が無い */
			}
			if (pass == 0 && cmd == 0x8000001cu && nm != NULL && nrp < 16) { /* LC_RPATH */
				rpaths[nrp++] = nm;
			}
			if (pass == 1 && nm != NULL &&
			    (cmd == 0xc || cmd == 0x80000018u || cmd == 0x8000001fu || cmd == 0x80000023u || cmd == 0x20)) {
				dep_resolve(nm, dir, rpaths, nrp, tmp);
			}
			o += cs;
		}
	}
out:
	kfree_data(h, DEP_HDR);
	kfree_data(tmp, sizeof(struct dep_job));
	kfree_data(dir, MAXPATHLEN);
}

/* 0 (送らなくてよい、送り終えた) か errno */
int ydk_code_ingest(struct vnode *vp);
int
ydk_code_ingest(struct vnode *vp)
{
	extern int ydk_hostfs_vnode(struct vnode *vp);
	if (ydk_host->version < 20 || ydk_host->code_ingest == NULL || vp == NULL) {
		return 0;
	}
	extern bool ydk_a64_dsc_vnode(struct vnode *vp);
	if (ydk_a64_dsc_vnode(vp)) {
		return 0; /* arm64e の共有キャッシュ。書き換える命令は無い */
	}
	if (ydk_hostfs_vnode(vp)) {
		return EPERM; /* hostFS (noexec) のファイルは実行させない (段 4 の関門まで) */
	}
	off_t size = ubc_getsize(vp);
	if (size < 4096) {
		return 0;               /* ホストの --patchdir も 4KB 未満は調べない */
	}
	/* 実行ファイル・dylib を 8MB 連続物理帯に登録 (band_ydk.c。初回 page-in 前) */
	extern void ydk_execband_vnode(struct vnode *vp, int64_t size);
	ydk_execband_vnode(vp, (int64_t)size);
	uint8_t *buf = kalloc_data(YDK_INGEST_CHUNK, Z_WAITOK);
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (buf == NULL || path == NULL) {
		kfree_data(buf, YDK_INGEST_CHUNK);
		kfree_data(path, MAXPATHLEN);
		return ENOMEM;
	}
	int plen = MAXPATHLEN;
	if (vn_getpath(vp, path, &plen) != 0) {
		path[0] = 0;
	}
	int err = ingest_read(vp, buf, 4096, 0);
	int64_t h = 0;
	for (int tries = 0; err == 0; tries++) {
		h = ydk_host->code_ingest(YDK_INGEST_BEGIN, ydk_host_addr((unsigned long long)(uintptr_t)buf), (uint64_t)size,
		    ydk_host_addr((unsigned long long)(uintptr_t)path), 0);
		/* 同じファイルをほかのスレッドが送っている最中。終わるまで待つ (先に走らせると書き換える前のページを踏む) */
		if (h != YDK_INGEST_BUSY || tries >= 6000) {
			break;
		}
		IOSleep(10);
	}
	if (err == 0 && h < 0) {
		err = EIO;
	}
	/* 知っているファイル: 共有キャッシュの組なら、中身をゲストに読ませる道のために vnode を覚える (dscfill_ydk.c) */
	if (err == 0 && h == 0) {
		extern void ydk_dscfill_ref(struct vnode *vp, const void *head, off_t size);
		ydk_dscfill_ref(vp, buf, size);
	}
	if (err == 0 && h > 0) {
		if (ydk_ingest_deps < 0) {
			int dv = 0;
			(void)PE_parse_boot_argn("ydk_ingest_deps", &dv, sizeof(dv));
			ydk_ingest_deps = dv > 0;
		}
		if (ydk_ingest_deps > 0 && path[0] == '/') {
			dep_scan(vp, buf, size, path); /* 依存を裏で取り込み始める (送るのはこの後) */
		}
		/*
		 * 次に送る所をホストに聞く (YDK_INGEST_WANT。ホストは fat の x86_64 の分の、命令のある segment と関数の先頭の表だけを
		 * 欲しがる。初回の起動の取り込みの時間、todo の firstrun)。知らないホスト (-1) なら頭から全部を送る
		 */
		int want = 1;
		uint64_t rd_abs = 0; /* ファイルを読むのに掛かった時間と回数 (END でホストに渡し、記録に出す。todo の firstfast) */
		uint32_t nrd = 0;
		for (off_t off = 0; off < size && err == 0; off += YDK_INGEST_CHUNK) {
			if (want) {
				int64_t w = ydk_host->code_ingest(YDK_INGEST_WANT, (uint64_t)h, (uint64_t)off, 0, 0);
				if (w < 0) {
					want = 0;
				} else if (w >= size) {
					break;
				} else if (w > off) {
					off = (off_t)w;
				}
			}
			int n = (int)(size - off < YDK_INGEST_CHUNK ? size - off : YDK_INGEST_CHUNK);
			uint64_t t_rd = mach_absolute_time();
			err = ingest_read(vp, buf, n, off);
			rd_abs += mach_absolute_time() - t_rd;
			nrd++;
			if (err == 0 && ydk_host->code_ingest(YDK_INGEST_WRITE, (uint64_t)h, (uint64_t)off,
			    ydk_host_addr((unsigned long long)(uintptr_t)buf), (uint64_t)n) != 0) {
				err = EIO;
			}
		}
		uint64_t rd_ns = 0;
		absolutetime_to_nanoseconds(rd_abs, &rd_ns);
		int64_t e = err == 0 ? ydk_host->code_ingest(YDK_INGEST_END, (uint64_t)h, rd_ns, nrd, 0) : -1;
		if (err == 0 && e < 0) {
			err = EIO;
		}
		if (err != 0) {
			ydk_host->code_ingest(YDK_INGEST_ABORT, (uint64_t)h, 0, 0, 0);
		}
		/*
		 * 共有キャッシュの組がこれでそろい、ホストが調べている (数十秒)。調べ終わるまで待つ (先に dyld が写すと書き換える
		 * 前のページを踏む)。BEGIN は調べている間 BUSY、終われば 0、失敗なら -1
		 */
		if (err == 0 && e == YDK_INGEST_SCANNING) {
			err = ingest_read(vp, buf, 4096, 0);
			for (int tries = 0; err == 0; tries++) {
				int64_t r = ydk_host->code_ingest(YDK_INGEST_BEGIN, ydk_host_addr((unsigned long long)(uintptr_t)buf),
				    (uint64_t)size, ydk_host_addr((unsigned long long)(uintptr_t)path), 0);
				if (r == 0) {
					break;
				}
				/*
				 * 単体の Mach-O も裏のスレッドで調べる (12-06) ので、初めの 20 回は 2 ms ごと、その後は 10 ms ごとに見る (小さいファイルの
				 * 待ちを 10 ms の刻みで延ばさない。todo の firstfast。共有キャッシュの数十秒にも足りるよう、10 分まで)
				 */
				if (r != YDK_INGEST_BUSY || tries >= 60000) {
					err = EIO;
					break;
				}
				IOSleep(tries < 20 ? 2 : 10);
			}
		}
	}
	if (err != 0) {
		printf("ydk: コードのファイルを書き換えの表に取り込めない: %s (%d)\n", path, err);
	}
	kfree_data(buf, YDK_INGEST_CHUNK);
	kfree_data(path, MAXPATHLEN);
	return err;
}
