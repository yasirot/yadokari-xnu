/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: hostFS (ホストのフォルダ。ydkd-xnu の --share と --share-drives。host ops 版 30〜32 の share_call。
 * internal/todo/plan-hostfs.md)。ファイルシステムの種類の名前は "ydkhost"。
 *
 * 段 1: 読むだけ。lookup、getattr、readdir、read、pagein。
 * 段 3: ホストが --share-write の時だけ書ける mount にする (STATFS の YDK_SHARE_F_WRITABLE)。create、mkdir、remove、rmdir、
 *   rename (renamex は EXCL だけ)、write、setattr (大きさ、時刻、読み取り専用、隠し)、pageout (書ける mmap)。
 *   - 書くのはホストへ直に (写したページに溜めない)。写したページ (mmap) があれば、その範囲の汚れを先にホストへ出す
 *   - 読み書きにはノードのファイル ID を付ける。rename で置き換えられた古いノードのパスが別のファイルを指していたら、
 *     ホストが ESTALE を返す (別の Windows のファイルに書かない)
 *   - 消したノードと、rename で置き換えられたノードは死んだ印を付け、表から外して vnode を回収に出す。開いたまま消した
 *     ファイルは、その後は読めない (Windows のフォルダに何も残さないため。本物の macOS とは違う)
 *   - 拡張属性は付けられない (EPERM。ENOTSUP だと XNU が ._ のファイルを作りに行く)
 *   - 実行の形の写し (mmap の PROT_EXEC) は macf_ydk.c が断る (パッチ 0009 の書き換えがホストのファイルに書かれないように)
 * - ノードは Windows のファイル ID の表で引く (大文字小文字の違う名前で引いても同じノード)。ノードは親と名前を持ち、
 *   ホストのパスは使う時に組み立てる (rename で古くならない)。子のノードがある間は親を残す (refs)
 * - Windows も同じファイルを触るので、名前のキャッシュは作らず (VNFS_NOCACHE | VNFS_CANTCACHE)、lookup と getattr の
 *   たびにホストで stat し直す。大きさか更新時刻が変わっていたら、写していたページを捨てる
 * - mount: loginwindow の exec (macf_ydk.c の ydk_vnode_check_signature) を合図に、3 秒遅らせて /Volumes/<名前> に
 *   カーネルが付ける (ゲストに何も入れない)。印は読むだけ、noexec (パッチ 0009 の書き換えがホストのファイルに
 *   書かれる道を開けない)、nosuid、nodev、MNT_IGNORE_OWNERSHIP (root 以外には「自分の持ち物」に見える)
 * - local の印を付けない (VFS_TBLLOCALVOL なし。Spotlight の索引や .fseventsd を Windows のフォルダに作らせない)
 *
 * 錠は全体で 1 つ (hfs_mtx)。ホストを呼ぶ間 (Windows の I/O) と vnode を得る・作る間は外す
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/namei.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/ubc.h>
#include <sys/kauth.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/attr.h>
#include <sys/xattr.h>
#include <sys/errno.h>
#include <sys/vnode_internal.h>
#include <sys/mount_internal.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/memory_object_types.h>
#include <ydk_xnu/host.h>
#include <pexpert/pexpert.h>

#define VOPFUNC int (*)(void *)

extern const struct ydk_host_ops *ydk_host;
extern int vn_default_error(void);
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern int kernel_mount(const char *fstype, vnode_t pvp, vnode_t vp, const char *path, void *data, size_t datalen,
    int syscall_flags, uint32_t kern_flags, vfs_context_t ctx);

#define HN_CREATING 0x1
#define HN_WANT     0x2
#define HN_DEAD     0x4     /* 消した (表から外した。パスでの操作は ENOENT) */
#define HN_VIRT     0x8     /* 見せかけのファイル (根の .VolumeIcon.icns。ホストには無い。読むだけ) */

/*
 * ボリュームの絵柄: Finder は根の FinderInfo に「独自の絵柄あり」(kHasCustomIcon) の印があれば、根の .VolumeIcon.icns を
 * 絵柄に使う。ディスクの絵柄は普通は IOMedia の IOMediaIcon (IOStorageFamily の Internal.icns など) から引くが、このカーネルは
 * kext を KC から読まないので kernelmanagerd が kext の場所を答えず、絵柄が白くなる (起動ディスクも)。共有のボリュームには
 * ゲストの External.icns を見せかけの .VolumeIcon.icns として見せ、根の FinderInfo に印を立てて返す (Windows には何も書かない)
 */
#define HFS_ICON_FILEID 0xFFFFFFFFFFFFFFF0ULL /* NTFS のファイル ID には無い値 (MFT の番号が 48 ビットに収まらない) */
#define HFS_ICON_NAME   ".VolumeIcon.icns"
#define HFS_ICON_SRC    "/System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/External.icns"
static uint8_t *hfs_icon;
static size_t hfs_icon_len;

#define HFS_BUCKETS 256
#define HFS_RETRY   (-1)
#define HFS_BOUNCE  (64 * 1024)

struct hmount;

struct hnode {
	struct hnode *parent;   /* ルートは NULL */
	struct hnode *hnext;    /* ファイル ID の表の鎖 */
	char *name;             /* ルートは "" */
	size_t namelen;
	uint64_t fileid;
	enum vtype type;
	struct ydk_share_attr attr; /* 最後にホストから引いた属性 */
	vnode_t vp;
	uint32_t state;
	uint32_t refs;          /* このノードを親に持つノードの数 */
	struct hmount *hm;
};

struct hmount {
	mount_t mp;
	uint32_t share;         /* 共有の番号 (版 32。要求の share) */
	struct hnode *root;
	struct hnode *table[HFS_BUCKETS];
};

static lck_grp_t *hfs_lck_grp;
static lck_mtx_t *hfs_mtx;
static vfstable_t hfs_vfstable;
int(**hfs_vnodeop_p)(void *);
static int hfs_registered;
static void hfs_note(const char *op, const char *name, int err);

/*
 * 調べ (起動の引数 ydk_hfstrace=1 の時だけ): hostFS に来た操作を名前とプロセスの名前で記録に出す (2000 行まで)。
 * アプリの保存がどこで断られるか (こちらに来る前に MAC が断ったか) を見るため
 */
static int hfs_trace_on = -1;
static void
hfs_tr(const char *op, const char *name, int len, int err)
{
	if (hfs_trace_on < 0) {
		int v = 0;
		hfs_trace_on = PE_parse_boot_argn("ydk_hfstrace", &v, sizeof(v)) && v;
	}
	if (!hfs_trace_on) {
		return;
	}
	static volatile SInt32 ntr;
	if (OSIncrementAtomic(&ntr) >= 2000) {
		return;
	}
	char p[32] = "";
	proc_selfname(p, sizeof(p));
	if (name == NULL) {
		name = "";
		len = 0;
	} else if (len < 0) {
		len = (int)strlen(name);
	}
	kprintf("hostfs-tr: %s %.*s → %d (%s)\n", op, len, name, err, p);
}

/*
 * 調べ (起動の引数 ydk_hfscount=1 の時だけ): hostFS への操作をプロセスの名前ごとに数え、1、10、100…回に達した時に
 * 記録に出す (ローカルの印の試しで、mds や mdworker、fseventsd がどれだけ読むかを測るため)
 */
static int hfs_count_on = -1;
static lck_spin_t *hfs_cnt_lock;
static struct {
	char name[17];
	uint32_t n;
} hfs_cnt_tab[32];

static void
hfs_cnt(const char *op)
{
	if (hfs_count_on < 0) {
		int v = 0;
		hfs_count_on = PE_parse_boot_argn("ydk_hfscount", &v, sizeof(v)) && v;
	}
	if (!hfs_count_on || hfs_cnt_lock == NULL) {
		return;
	}
	char p[17] = "";
	proc_selfname(p, sizeof(p));
	uint32_t n = 0;
	lck_spin_lock(hfs_cnt_lock);
	for (int i = 0; i < 32; i++) {
		if (hfs_cnt_tab[i].name[0] == 0) {
			strlcpy(hfs_cnt_tab[i].name, p, sizeof hfs_cnt_tab[i].name);
		}
		if (strcmp(hfs_cnt_tab[i].name, p) == 0) {
			n = ++hfs_cnt_tab[i].n;
			break;
		}
	}
	lck_spin_unlock(hfs_cnt_lock);
	if (n == 1 || n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000 || n == 1000000) {
		kprintf("hostfs-cnt: %s %u 回 (今は %s)\n", p, n, op);
	}
}
/* ---- ホスト ---- */

/* 共有の数 (版 32。ydkd-xnu の --share と --share-drives) */
static uint32_t
hfs_share_count(void)
{
	if (ydk_host->share_names == NULL || ydk_host->share_call == NULL) {
		return 0;
	}
	return ydk_host->share_count > YDK_SHARE_MAX ? YDK_SHARE_MAX : ydk_host->share_count;
}

/* 共有の番号を付けてホストに頼む */
static int
host_req_share(uint32_t share, struct ydk_share_req *r)
{
	if (share >= hfs_share_count()) {
		return ENXIO;
	}
	r->share = share;
	return ydk_host->share_call(r);
}

static int
host_req(struct hmount *hm, struct ydk_share_req *r)
{
	if (hm == NULL) {
		return ENXIO;
	}
	return host_req_share(hm->share, r);
}

static int
host_stat(struct hmount *hm, const char *path, struct ydk_share_attr *a)
{
	struct ydk_share_req r;
	bzero(&r, sizeof r);
	r.op = YDK_SHARE_STAT;
	r.path = path;
	int err = host_req(hm, &r);
	if (err == 0) {
		*a = r.attr;
	}
	return err;
}

static enum vtype
attr_vtype(const struct ydk_share_attr *a)
{
	return a->type == YDK_SHARE_T_DIR ? VDIR : a->type == YDK_SHARE_T_FILE ? VREG : VBAD;
}

static struct timespec
ns_ts(int64_t ns)
{
	struct timespec t;
	t.tv_sec = (time_t)(ns / 1000000000);
	t.tv_nsec = (long)(ns % 1000000000);
	if (t.tv_nsec < 0) {
		t.tv_nsec += 1000000000;
		t.tv_sec--;
	}
	return t;
}

/* ---- ノード ---- */

static struct hnode **
bucket(struct hmount *hm, uint64_t fileid)
{
	return &hm->table[(fileid ^ (fileid >> 17)) % HFS_BUCKETS];
}

static struct hnode *
node_find(struct hmount *hm, uint64_t fileid)
{
	for (struct hnode *n = *bucket(hm, fileid); n; n = n->hnext) {
		if (n->fileid == fileid) {
			return n;
		}
	}
	return NULL;
}

static void
node_setname(struct hnode *n, const char *name, size_t len)
{
	char *nm = kalloc_data(len + 1, Z_WAITOK | Z_NOFAIL);
	memcpy(nm, name, len);
	nm[len] = 0;
	if (n->name) {
		kfree_data(n->name, n->namelen + 1);
	}
	n->name = nm;
	n->namelen = len;
}

/* 親を付け替える (錠を持って呼ぶ) */
static void
node_setparent(struct hnode *n, struct hnode *p)
{
	if (n->parent == p) {
		return;
	}
	if (p) {
		p->refs++;
	}
	struct hnode *old = n->parent;
	n->parent = p;
	if (old) {
		old->refs--;
	}
}

/*
 * 要らなくなったノードを外して解放する (錠を持って呼ぶ)。vnode も子も無く、作っている途中でもないもの。親も同じ形に
 * なれば続けて解放する。ルートは解放しない (unmount で)
 */
static void
node_release_locked(struct hnode *n)
{
	while (n && n != n->hm->root && n->vp == NULLVP && n->refs == 0 && !(n->state & HN_CREATING)) {
		struct hnode **pp = bucket(n->hm, n->fileid);
		while (*pp && *pp != n) {
			pp = &(*pp)->hnext;
		}
		if (*pp == n) {
			*pp = n->hnext;
		}
		struct hnode *p = n->parent;
		if (p) {
			p->refs--;
		}
		if (n->name) {
			kfree_data(n->name, n->namelen + 1);
		}
		kfree_type(struct hnode, n);
		n = p;
	}
}

/* 表から外す (錠を持って呼ぶ。消したノード。node_release_locked は外れていても構わない) */
static void
node_unhash_locked(struct hnode *n)
{
	struct hnode **pp = bucket(n->hm, n->fileid);
	while (*pp && *pp != n) {
		pp = &(*pp)->hnext;
	}
	if (*pp == n) {
		*pp = n->hnext;
		n->hnext = NULL;
	}
}

/* ノードのホストのパスを buf に (錠を持って呼ぶ)。0 か ENAMETOOLONG */
static int
node_path_locked(struct hnode *n, char *buf, size_t cap)
{
	/* 後ろから詰めてから前に寄せる */
	size_t pos = cap - 1;
	buf[pos] = 0;
	for (struct hnode *c = n; c && c->parent; c = c->parent) {
		size_t need = c->namelen + (pos == cap - 1 ? 0 : 1);
		if (need > pos) {
			return ENAMETOOLONG;
		}
		if (pos != cap - 1) {
			buf[--pos] = '/';
		}
		pos -= c->namelen;
		memcpy(buf + pos, c->name, c->namelen);
	}
	memmove(buf, buf + pos, cap - pos);
	return 0;
}

/* 親のパス + 「/」 + 名前 (錠を持って呼ぶ) */
static int
child_path_locked(struct hnode *dn, const char *name, size_t len, char *buf, size_t cap)
{
	int err = node_path_locked(dn, buf, cap);
	if (err) {
		return err;
	}
	size_t at = strlen(buf);
	if (at + (at ? 1 : 0) + len + 1 > cap) {
		return ENAMETOOLONG;
	}
	if (at) {
		buf[at++] = '/';
	}
	memcpy(buf + at, name, len);
	buf[at + len] = 0;
	return 0;
}

/*
 * ノードの vnode を iocount 付きで得る (無ければ作る)。hfs_mtx を持って呼び、必ず外して戻る。HFS_RETRY なら探し直す。
 * dvp と cnp は作る時の親と名前 (パスを引く F_GETPATH や Sandbox が使う)
 */
static int
node_getvp_locked(struct hnode *n, vnode_t dvp, struct componentname *cnp, vnode_t *vpp)
{
	if (n->vp) {
		vnode_t vp = n->vp;
		uint32_t vid = vnode_vid(vp);
		lck_mtx_unlock(hfs_mtx);
		if (vnode_getwithvid(vp, vid) == 0) {
			*vpp = vp;
			return 0;
		}
		return HFS_RETRY;
	}
	if (n->state & HN_CREATING) {
		n->state |= HN_WANT;
		msleep(n, hfs_mtx, PINOD | PDROP, "hostfsvn", NULL);
		return HFS_RETRY;
	}
	n->state |= HN_CREATING;
	int isroot = (n == n->hm->root);
	struct vnode_fsparam p = {
		.vnfs_mp = n->hm->mp,
		.vnfs_vtype = n->type,
		.vnfs_str = "ydkhost",
		.vnfs_dvp = isroot ? NULLVP : dvp,
		.vnfs_fsnode = n,
		.vnfs_vops = hfs_vnodeop_p,
		.vnfs_markroot = isroot,
		.vnfs_marksystem = 0,
		.vnfs_rdev = 0,
		.vnfs_filesize = (off_t)n->attr.size,
		.vnfs_cnp = isroot ? NULL : cnp,
		.vnfs_flags = VNFS_NOCACHE | VNFS_CANTCACHE,
	};
	lck_mtx_unlock(hfs_mtx);
	vnode_t vp = NULLVP;
	int err = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &p, &vp);
	lck_mtx_lock(hfs_mtx);
	n->state &= ~HN_CREATING;
	if (err == 0) {
		n->vp = vp;
	}
	if (n->state & HN_WANT) {
		n->state &= ~HN_WANT;
		wakeup(n);
	}
	if (err != 0) {
		node_release_locked(n);
	}
	lck_mtx_unlock(hfs_mtx);
	if (err == 0) {
		*vpp = vp;
	}
	return err;
}

/*
 * 引いた属性でノードを得る (無ければ作る) か直す (錠を持って呼ぶ)。dn は親 (ルートは NULL)。変わったか (大きさか更新
 * 時刻) を *changed に
 */
static struct hnode *
node_get_locked(struct hmount *hm, struct hnode *dn, const char *name, size_t len, const struct ydk_share_attr *a,
    int *changed, int *moved)
{
	*changed = 0;
	if (moved) {
		*moved = 0;
	}
	struct hnode *n = node_find(hm, a->fileid);
	if (n == NULL) {
		n = kalloc_type(struct hnode, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		n->hm = hm;
		n->fileid = a->fileid;
		n->type = attr_vtype(a);
		n->attr = *a;
		node_setname(n, name, len);
		node_setparent(n, dn);
		struct hnode **pp = bucket(hm, a->fileid);
		n->hnext = *pp;
		*pp = n;
		return n;
	}
	if (n != hm->root) {
		/* Windows の側で名前か場所が変わった (または大文字小文字の違う名前で引いた) */
		if (n->namelen != len || memcmp(n->name, name, len) != 0) {
			node_setname(n, name, len);
			if (moved) {
				*moved = 1;
			}
		}
		if (n->parent != dn && moved) {
			*moved = 1;
		}
		node_setparent(n, dn);
	}
	if (n->attr.size != a->size || n->attr.mtime_ns != a->mtime_ns) {
		*changed = 1;
	}
	n->attr = *a;
	return n;
}

/*
 * 中身が変わったので、写していたページを捨てて大きさを合わせる (錠を持たずに、iocount の付いた vp で)。書ける mmap の
 * 汚れたページは捨てずに先にホストへ出す
 */
static void
node_invalidate(vnode_t vp, uint64_t size)
{
	if (vnode_isreg(vp)) {
		if (ubc_pages_resident(vp)) {
			ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC | UBC_INVALIDATE);
		}
		ubc_setsize(vp, (off_t)size);
	}
}

/* 書く操作の後の属性をノードに入れる (同じファイルの時だけ。次の引き直しで自分の書き込みを「外で変わった」と見ないため) */
static void
node_take_attr(struct hnode *n, const struct ydk_share_attr *a)
{
	lck_mtx_lock(hfs_mtx);
	if (a->fileid == n->fileid) {
		n->attr = *a;
	}
	lck_mtx_unlock(hfs_mtx);
}

/* ノードのパスとファイル ID (消したノードは ENOENT) */
static int
node_target(struct hnode *n, char *path, uint64_t *id)
{
	lck_mtx_lock(hfs_mtx);
	int err = (n->state & HN_DEAD) ? ENOENT : (n->state & HN_VIRT) ? EPERM : node_path_locked(n, path, MAXPATHLEN);
	*id = n->fileid;
	lck_mtx_unlock(hfs_mtx);
	return err;
}

/* ノードの属性をホストから引き直す (iocount の付いた vp)。0 か errno */
static int
node_refresh(vnode_t vp)
{
	struct hnode *n = vnode_fsnode(vp);
	if (n->state & HN_VIRT) {
		return 0; /* 見せかけのファイル: ホストに引き直す物は無い */
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	struct ydk_share_attr a;
	if (err == 0) {
		err = host_stat(n->hm, path, &a);
	}
	kfree_data(path, MAXPATHLEN);
	if (err) {
		return err;
	}
	int changed = 0;
	lck_mtx_lock(hfs_mtx);
	if (a.fileid != n->fileid) {
		/* 同じ名前が別のファイルになった (Windows で消して作り直した) */
		lck_mtx_unlock(hfs_mtx);
		return ENOENT;
	}
	if (n->attr.size != a.size || n->attr.mtime_ns != a.mtime_ns) {
		changed = 1;
	}
	n->attr = a;
	lck_mtx_unlock(hfs_mtx);
	if (changed) {
		node_invalidate(vp, a.size);
	}
	return 0;
}

/* ---- VFS ---- */

static uint32_t hfs_mount_share; /* hfs_do_mount が今付けている共有の番号 (kernel_mount の間だけ) */
static int hfs_mount_local;      /* 同じく、ローカルのボリュームとして付けるか (--share-local。試し) */

static int
hfs_mount(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
	(void)devvp;
	(void)data;
	(void)ctx;
	if (vfs_isupdate(mp)) {
		return 0;
	}
	/* 付けるのはカーネル (hfs_do_mount) だけ。ユーザーの mount -t ydkhost は断る */
	if (!vfs_iskernelmount(mp)) {
		return EPERM;
	}
	uint32_t share = hfs_mount_share;
	if (share >= hfs_share_count()) {
		return ENXIO;
	}
	struct hmount *hm = kalloc_type(struct hmount, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	hm->share = share;
	struct ydk_share_attr a;
	int err = host_stat(hm, "", &a);
	if (err == 0 && a.type != YDK_SHARE_T_DIR) {
		err = ENOTDIR;
	}
	if (err) {
		kfree_type(struct hmount, hm);
		return err;
	}
	hm->mp = mp;
	struct hnode *r = kalloc_type(struct hnode, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	r->hm = hm;
	r->fileid = a.fileid;
	r->type = VDIR;
	r->attr = a;
	node_setname(r, "", 0);
	hm->root = r;
	*bucket(hm, a.fileid) = r;
	vfs_setfsprivate(mp, hm);
	vfs_getnewfsid(mp);
	vfs_setlocklocal(mp); /* flock と fcntl の錠は VFS が持つ */
	if (hfs_mount_local) {
		/* ローカルの印 (試し): Finder がディスクとして扱う。Spotlight や fseventsd も寄ってくる (plan-hostfs.md) */
		vfs_setflags(mp, MNT_LOCAL);
	}
	struct vfsstatfs *sf = vfs_statfs(mp);
	strlcpy(sf->f_mntfromname, ydk_host->share_names[share], sizeof sf->f_mntfromname);
	return 0;
}

static int
hfs_start(mount_t mp, int flags, vfs_context_t ctx)
{
	(void)mp;
	(void)flags;
	(void)ctx;
	return 0;
}

static int
hfs_unmount(mount_t mp, int mntflags, vfs_context_t ctx)
{
	(void)ctx;
	struct hmount *hm = vfs_fsprivate(mp);
	int err = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);
	if (err) {
		return err;
	}
	vfs_setfsprivate(mp, NULL);
	/* vnode はもう無いので、残ったノード (ルートだけのはず) を全部解放する */
	lck_mtx_lock(hfs_mtx);
	for (int i = 0; i < HFS_BUCKETS; i++) {
		struct hnode *n = hm->table[i];
		while (n) {
			struct hnode *next = n->hnext;
			if (n->name) {
				kfree_data(n->name, n->namelen + 1);
			}
			kfree_type(struct hnode, n);
			n = next;
		}
	}
	lck_mtx_unlock(hfs_mtx);
	kfree_type(struct hmount, hm);
	return 0;
}

static int
hfs_root(mount_t mp, vnode_t *vpp, vfs_context_t ctx)
{
	(void)ctx;
	struct hmount *hm = vfs_fsprivate(mp);
	for (;;) {
		lck_mtx_lock(hfs_mtx);
		int err = node_getvp_locked(hm->root, NULLVP, NULL, vpp);
		if (err != HFS_RETRY) {
			return err;
		}
	}
}

static int
hfs_vfs_getattr(mount_t mp, struct vfs_attr *fsap, vfs_context_t ctx)
{
	(void)ctx;
	struct ydk_share_req r;
	bzero(&r, sizeof r);
	r.op = YDK_SHARE_STATFS;
	uint64_t total = 0, avail = 0;
	if (host_req(vfs_fsprivate(mp), &r) == 0) {
		total = r.total / 4096;
		avail = r.avail / 4096;
	}
	VFSATTR_RETURN(fsap, f_bsize, 4096);
	VFSATTR_RETURN(fsap, f_iosize, HFS_BOUNCE);
	VFSATTR_RETURN(fsap, f_blocks, total);
	VFSATTR_RETURN(fsap, f_bfree, avail);
	VFSATTR_RETURN(fsap, f_bavail, avail);
	VFSATTR_RETURN(fsap, f_bused, total > avail ? total - avail : 0);
	VFSATTR_RETURN(fsap, f_files, 0);
	VFSATTR_RETURN(fsap, f_ffree, 0);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	struct hmount *hmv = vfs_fsprivate(mp);
	if (VFSATTR_IS_ACTIVE(fsap, f_vol_name) && hmv != NULL && hmv->share < hfs_share_count()) {
		strlcpy(fsap->f_vol_name, ydk_host->share_names[hmv->share], MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *c = &fsap->f_capabilities;
		/* 大文字小文字は区別しないが保つ (Windows と同じ)。シンボリックリンクとハードリンクは無い。生きているノードは ID からパスを引ける (fsgetpath) */
		uint32_t fmt = VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE |
		    VOL_CAP_FMT_PATH_FROM_ID;
		/* rename の EXCL は Windows の置き換えない rename で不可分にできる。SWAP はできない */
		uint32_t intf = VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_RENAME_EXCL;
		c->capabilities[VOL_CAPABILITIES_FORMAT] = fmt;
		c->valid[VOL_CAPABILITIES_FORMAT] = fmt | VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_SYMBOLICLINKS |
		    VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_JOURNAL | VOL_CAP_FMT_SPARSE_FILES;
		c->capabilities[VOL_CAPABILITIES_INTERFACES] = intf;
		c->valid[VOL_CAPABILITIES_INTERFACES] = intf | VOL_CAP_INT_EXTENDED_ATTR | VOL_CAP_INT_RENAME_SWAP;
		c->capabilities[VOL_CAPABILITIES_RESERVED1] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED1] = 0;
		c->capabilities[VOL_CAPABILITIES_RESERVED2] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED2] = 0;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	(void)mp;
	return 0;
}

static int
hfs_sync(mount_t mp, int waitfor, vfs_context_t ctx)
{
	(void)mp;
	(void)waitfor;
	(void)ctx;
	return 0;
}

/*
 * fileid から vnode を得る (fsgetpath(2) や build_path が使う)。
 * dyld の共有キャッシュを hostFS 上に置く arm64 環境では、_dyld_shared_cache_file_path() や
 * ReportCrash/spindump が (sharedCacheFSID, sharedCacheFSObjID) で fsgetpath(2) を呼ぶ。
 * 生きているノード (および子の親として残っているノード) を hm->table[] から引く。
 * vnode が回収済み (n->vp == NULLVP) なら先に親の vnode を取って v_parent/v_name を繋ぐ
 */
static int
hfs_vget_depth(mount_t mp, ino64_t ino, vnode_t *vpp, vfs_context_t ctx, int depth)
{
	*vpp = NULLVP;
	if (depth > 64) {
		return ELOOP;
	}
	struct hmount *hm = vfs_fsprivate(mp);
	if (hm == NULL) {
		return ENOENT;
	}
	for (;;) {
		lck_mtx_lock(hfs_mtx);
		struct hnode *n = node_find(hm, (uint64_t)ino);
		if (n == NULL || (n->state & HN_DEAD)) {
			lck_mtx_unlock(hfs_mtx);
			return ENOENT;
		}
		if (n == hm->root || n->vp != NULLVP || (n->state & HN_CREATING)) {
			int err = node_getvp_locked(n, NULLVP, NULL, vpp);
			if (err != HFS_RETRY) {
				return err;
			}
			continue;
		}
		struct hnode *p = n->parent;
		if (p == NULL) {
			lck_mtx_unlock(hfs_mtx);
			return ENOENT;
		}
		uint64_t pino = p->fileid;
		lck_mtx_unlock(hfs_mtx);

		vnode_t dvp = NULLVP;
		int err = hfs_vget_depth(mp, (ino64_t)pino, &dvp, ctx, depth + 1);
		if (err != 0) {
			return err;
		}
		char *nbuf = kalloc_data(256, Z_WAITOK | Z_NOFAIL);
		lck_mtx_lock(hfs_mtx);
		n = node_find(hm, (uint64_t)ino);
		if (n == NULL || (n->state & HN_DEAD)) {
			lck_mtx_unlock(hfs_mtx);
			kfree_data(nbuf, 256);
			vnode_put(dvp);
			return ENOENT;
		}
		if (n->vp != NULLVP || (n->state & HN_CREATING)) {
			err = node_getvp_locked(n, NULLVP, NULL, vpp);
			kfree_data(nbuf, 256);
			vnode_put(dvp);
			if (err != HFS_RETRY) {
				return err;
			}
			continue;
		}
		struct componentname cn;
		bzero(&cn, sizeof cn);
		if (n->name != NULL && n->namelen > 0 && n->namelen < 256) {
			memcpy(nbuf, n->name, n->namelen);
			nbuf[n->namelen] = 0;
			cn.cn_nameptr = nbuf;
			cn.cn_namelen = (int)n->namelen;
		}
		err = node_getvp_locked(n, dvp, cn.cn_nameptr ? &cn : NULL, vpp);
		kfree_data(nbuf, 256);
		vnode_put(dvp);
		if (err != HFS_RETRY) {
			return err;
		}
	}
}

static int
hfs_vget(mount_t mp, ino64_t ino, vnode_t *vpp, vfs_context_t ctx)
{
	return hfs_vget_depth(mp, ino, vpp, ctx, 0);
}

static int
hfs_init(struct vfsconf *vfsp)
{
	(void)vfsp;
	return 0;
}

static struct vfsops hfs_vfsops = {
	.vfs_mount = hfs_mount,
	.vfs_start = hfs_start,
	.vfs_unmount = hfs_unmount,
	.vfs_root = hfs_root,
	.vfs_getattr = hfs_vfs_getattr,
	.vfs_sync = hfs_sync,
	.vfs_vget = hfs_vget,
	.vfs_init = hfs_init,
};

/* ---- vnode の操作 ---- */

static int
hfs_lookup(struct vnop_lookup_args *ap)
{
	hfs_cnt("lookup");
	vnode_t dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct hnode *dn = vnode_fsnode(dvp);
	int islast = (cnp->cn_flags & ISLASTCN) != 0;
	*ap->a_vpp = NULLVP;
	if (dn->type != VDIR) {
		return ENOTDIR;
	}
	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		if (vnode_get(dvp) != 0) {
			return ENOENT;
		}
		*ap->a_vpp = dvp;
		return 0;
	}
	struct hmount *hm = dn->hm;
	if (cnp->cn_flags & ISDOTDOT) {
		for (;;) {
			lck_mtx_lock(hfs_mtx);
			struct hnode *p = dn->parent ? dn->parent : dn;
			if (p == dn) {
				lck_mtx_unlock(hfs_mtx);
				if (vnode_get(dvp) != 0) {
					return ENOENT;
				}
				*ap->a_vpp = dvp;
				return 0;
			}
			int err = node_getvp_locked(p, NULLVP, NULL, ap->a_vpp);
			if (err != HFS_RETRY) {
				return err;
			}
		}
	}
	if (cnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	int err;
	for (;;) {
		lck_mtx_lock(hfs_mtx);
		err = child_path_locked(dn, cnp->cn_nameptr, (size_t)cnp->cn_namelen, path, MAXPATHLEN);
		lck_mtx_unlock(hfs_mtx);
		if (err) {
			break;
		}
		struct ydk_share_attr a;
		err = host_stat(hm, path, &a);
		int virt = 0;
		if (err == ENOENT && hfs_icon != NULL && dn == hm->root && cnp->cn_nameiop == LOOKUP &&
		    cnp->cn_namelen == (int)strlen(HFS_ICON_NAME) && strncasecmp(cnp->cn_nameptr, HFS_ICON_NAME, cnp->cn_namelen) == 0) {
			/* ホストに無い根の .VolumeIcon.icns: 見せかけのファイル (ボリュームの絵柄) */
			bzero(&a, sizeof a);
			a.type = YDK_SHARE_T_FILE;
			a.size = hfs_icon_len;
			a.fileid = HFS_ICON_FILEID;
			lck_mtx_lock(hfs_mtx);
			a.atime_ns = a.mtime_ns = a.ctime_ns = a.btime_ns = hm->root->attr.mtime_ns;
			lck_mtx_unlock(hfs_mtx);
			err = 0;
			virt = 1;
		}
		if (err == ENOENT && islast && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
			err = EJUSTRETURN;
			break;
		}
		if (err) {
			break;
		}
		if (attr_vtype(&a) == VBAD) {
			err = ENOENT;
			break;
		}
		int changed = 0, moved = 0;
		lck_mtx_lock(hfs_mtx);
		struct hnode *n = node_get_locked(hm, dn, cnp->cn_nameptr, (size_t)cnp->cn_namelen, &a, &changed, &moved);
		if (virt) {
			n->state |= HN_VIRT;
		}
		if (n == dn || n == hm->root) {
			/* 自分自身か根 (Windows のハードリンクなどでは起きない見込み) */
			lck_mtx_unlock(hfs_mtx);
			err = ENOENT;
			break;
		}
		err = node_getvp_locked(n, dvp, cnp, ap->a_vpp);
		if (err == HFS_RETRY) {
			continue;
		}
		if (err == 0 && moved) {
			/* Windows の側で名前か場所が変わった: vnode の名前と親も直す (本物の Sandbox は vnode からパスを引く) */
			vnode_update_identity(*ap->a_vpp, dvp, cnp->cn_nameptr, cnp->cn_namelen, 0,
			    VNODE_UPDATE_PARENT | VNODE_UPDATE_NAME);
		}
		if (err == 0 && changed) {
			node_invalidate(*ap->a_vpp, a.size);
		}
		break;
	}
	kfree_data(path, MAXPATHLEN);
	hfs_tr(cnp->cn_nameiop == CREATE ? "lookup(create)" : cnp->cn_nameiop == DELETE ? "lookup(delete)" : cnp->cn_nameiop == RENAME ? "lookup(rename)" : "lookup", cnp->cn_nameptr, (int)cnp->cn_namelen, err);
	return err;
}

static int
hfs_open(struct vnop_open_args *ap)
{
	/* 開くたびに引き直す (Windows で変わっていたら写していたページを捨てる) */
	int err = node_refresh(ap->a_vp);
	hfs_tr((ap->a_mode & FWRITE) ? "open(w)" : "open", ((struct hnode *)vnode_fsnode(ap->a_vp))->name, -1, err == ENOENT ? ENOENT : 0);
	return err == ENOENT ? ENOENT : 0;
}

static int
hfs_close(struct vnop_close_args *ap)
{
	(void)ap;
	return 0;
}

static int
hfs_getattr(struct vnop_getattr_args *ap)
{
	hfs_cnt("getattr");
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct hnode *n = vnode_fsnode(vp);
	(void)node_refresh(vp); /* 引けなければ前の属性のまま */
	lck_mtx_lock(hfs_mtx);
	struct ydk_share_attr a = n->attr;
	uint64_t parentid = n->parent ? n->parent->fileid : n->fileid;
	if (VATTR_IS_ACTIVE(vap, va_name) && vap->va_name != NULL && n->name != NULL) {
		strlcpy(vap->va_name, n->name, MAXPATHLEN);
		VATTR_SET_SUPPORTED(vap, va_name);
	}
	lck_mtx_unlock(hfs_mtx);
	int isdir = n->type == VDIR;
	uint32_t mode = isdir ? 0755 : 0644;
	if (a.flags & YDK_SHARE_A_READONLY) {
		mode &= ~0222u;
	}
	VATTR_RETURN(vap, va_type, n->type);
	VATTR_RETURN(vap, va_mode, mode);
	VATTR_RETURN(vap, va_nlink, isdir ? 2 : 1);
	VATTR_RETURN(vap, va_uid, 99);   /* MNT_IGNORE_OWNERSHIP で呼んだ人に見える */
	VATTR_RETURN(vap, va_gid, 99);
	VATTR_RETURN(vap, va_fsid, vfs_statfs(vnode_mount(vp))->f_fsid.val[0]);
	VATTR_RETURN(vap, va_fileid, n->fileid);
	VATTR_RETURN(vap, va_linkid, n->fileid);
	VATTR_RETURN(vap, va_parentid, parentid);
	VATTR_RETURN(vap, va_data_size, a.size);
	VATTR_RETURN(vap, va_data_alloc, round_page_64(a.size));
	VATTR_RETURN(vap, va_total_size, a.size);
	VATTR_RETURN(vap, va_total_alloc, round_page_64(a.size));
	VATTR_RETURN(vap, va_iosize, HFS_BOUNCE);
	VATTR_RETURN(vap, va_rdev, 0);
	/*
	 * 共有の根には隠しの印を写さない: Windows のドライブの根 (C:\ など) は「隠し」と「システム」を持ち、写すとボリューム
	 * ごと隠れて Finder の一覧とサイドバーに出ない (NSURLIsHiddenKey が真になる。12-05 に見た)
	 */
	int hidden = (a.flags & YDK_SHARE_A_HIDDEN) && n != n->hm->root;
	VATTR_RETURN(vap, va_flags, hidden ? UF_HIDDEN : 0);
	VATTR_RETURN(vap, va_gen, 0);
	VATTR_RETURN(vap, va_filerev, 0);
	VATTR_RETURN(vap, va_access_time, ns_ts(a.atime_ns));
	VATTR_RETURN(vap, va_modify_time, ns_ts(a.mtime_ns));
	VATTR_RETURN(vap, va_change_time, ns_ts(a.ctime_ns));
	VATTR_RETURN(vap, va_create_time, ns_ts(a.btime_ns));
	return 0;
}

static int64_t
ts_ns(const struct timespec *t)
{
	return (int64_t)t->tv_sec * 1000000000 + t->tv_nsec;
}

/*
 * 大きさ (TRUNCATE)、時刻、読み取り専用 (持ち主の書く印が無い mode。ファイルだけ)、隠し (UF_HIDDEN) をホストに付ける。
 * 持ち主 (MNT_IGNORE_OWNERSHIP で VFS が落とす)、ほかの mode の印、ほかの flags、ACL は受けて捨てる (断ると cp -p、tar、
 * git が失敗する)
 */
static int
hfs_setattr(struct vnop_setattr_args *ap)
{
	hfs_cnt("setattr");
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct hnode *n = vnode_fsnode(vp);
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	if (err == 0 && VATTR_IS_ACTIVE(vap, va_data_size)) {
		if (n->type == VDIR) {
			err = EISDIR;
		} else if (n->type != VREG) {
			err = EINVAL;
		} else {
			if (ubc_pages_resident(vp)) {
				ubc_msync(vp, 0, ubc_getsize(vp), NULL, UBC_PUSHDIRTY | UBC_SYNC);
			}
			struct ydk_share_req r;
			bzero(&r, sizeof r);
			r.op = YDK_SHARE_TRUNCATE;
			r.path = path;
			r.off = (uint64_t)vap->va_data_size;
			r.fileid = id;
			err = host_req(n->hm, &r);
			if (err == 0) {
				node_take_attr(n, &r.attr);
				ubc_setsize(vp, (off_t)vap->va_data_size);
				VATTR_SET_SUPPORTED(vap, va_data_size);
			}
		}
	}
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_SETTIMES;
		r.path = path;
		r.fileid = id;
		if (VATTR_IS_ACTIVE(vap, va_access_time)) {
			r.attr.atime_ns = ts_ns(&vap->va_access_time);
			r.flags |= YDK_SHARE_SET_ATIME;
		}
		if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
			r.attr.mtime_ns = ts_ns(&vap->va_modify_time);
			r.flags |= YDK_SHARE_SET_MTIME;
		}
		if (VATTR_IS_ACTIVE(vap, va_create_time)) {
			r.attr.btime_ns = ts_ns(&vap->va_create_time);
			r.flags |= YDK_SHARE_SET_BTIME;
		}
		if (VATTR_IS_ACTIVE(vap, va_mode) && n->type == VREG) {
			r.flags |= YDK_SHARE_SET_READONLY;
			if (!(vap->va_mode & S_IWUSR)) {
				r.attr.flags |= YDK_SHARE_A_READONLY;
			}
		}
		if (VATTR_IS_ACTIVE(vap, va_flags)) {
			r.flags |= YDK_SHARE_SET_HIDDEN;
			if (vap->va_flags & UF_HIDDEN) {
				r.attr.flags |= YDK_SHARE_A_HIDDEN;
			}
		}
		if (r.flags) {
			err = host_req(n->hm, &r);
			if (err == 0) {
				node_take_attr(n, &r.attr);
			}
		}
		if (err == 0) {
			VATTR_SET_SUPPORTED(vap, va_access_time);
			VATTR_SET_SUPPORTED(vap, va_modify_time);
			VATTR_SET_SUPPORTED(vap, va_create_time);
			VATTR_SET_SUPPORTED(vap, va_change_time);
			VATTR_SET_SUPPORTED(vap, va_backup_time);
			VATTR_SET_SUPPORTED(vap, va_mode);
			VATTR_SET_SUPPORTED(vap, va_flags);
			VATTR_SET_SUPPORTED(vap, va_uid);
			VATTR_SET_SUPPORTED(vap, va_gid);
			VATTR_SET_SUPPORTED(vap, va_acl);
			VATTR_SET_SUPPORTED(vap, va_uuuid);
			VATTR_SET_SUPPORTED(vap, va_guuid);
			VATTR_SET_SUPPORTED(vap, va_encoding);
		}
	}
	hfs_tr("setattr", path, -1, err);
	if (err != 0) {
		hfs_note("setattr", path, err);
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

/* ホストから読む (iocount の付いた vp)。読めたバイト数を *got に */
static int
node_read(vnode_t vp, uint64_t off, void *buf, uint64_t len, uint64_t *got)
{
	struct hnode *n = vnode_fsnode(vp);
	if (n->state & HN_VIRT) {
		/* 見せかけの .VolumeIcon.icns: 付ける時に読んだ External.icns から */
		*got = 0;
		if (off < hfs_icon_len) {
			uint64_t m = hfs_icon_len - off < len ? hfs_icon_len - off : len;
			memcpy(buf, hfs_icon + off, (size_t)m);
			*got = m;
		}
		return 0;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	*got = 0;
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_READ;
		r.path = path;
		r.off = off;
		r.len = len;
		r.buf = buf;
		r.fileid = id;
		err = host_req(n->hm, &r);
		*got = r.got;
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

/* ホストへ書く (iocount の付いた vp)。書けたバイト数を *got に。後の属性をノードに入れる */
static int
node_write(vnode_t vp, uint64_t off, const void *buf, uint64_t len, uint64_t *got)
{
	struct hnode *n = vnode_fsnode(vp);
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	*got = 0;
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_WRITE;
		r.path = path;
		r.off = off;
		r.len = len;
		r.buf = (void *)(uintptr_t)buf;
		r.fileid = id;
		err = host_req(n->hm, &r);
		*got = r.got;
		if (err == 0 || r.got != 0) {
			node_take_attr(n, &r.attr);
		}
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

static int
hfs_read(struct vnop_read_args *ap)
{
	hfs_cnt("read");
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct hnode *n = vnode_fsnode(vp);
	if (n->type == VDIR) {
		return EISDIR;
	}
	if (n->type != VREG) {
		return EINVAL;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	if (uio_resid(uio) > 0 && ubc_pages_resident(vp)) {
		/* 書ける mmap で汚れたページを先にホストへ出す (読みはホストから直に引くため) */
		ubc_msync(vp, (off_t)trunc_page_64((uint64_t)uio_offset(uio)),
		    (off_t)round_page_64((uint64_t)uio_offset(uio) + (uint64_t)uio_resid(uio)), NULL, UBC_PUSHDIRTY | UBC_SYNC);
	}
	/* 64KB は大きいので Z_NOFAIL は使えない (kalloc が panic する) */
	uint8_t *buf = kalloc_data(HFS_BOUNCE, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	int err = 0;
	while (uio_resid(uio) > 0) {
		uint64_t want = (uint64_t)uio_resid(uio) > HFS_BOUNCE ? HFS_BOUNCE : (uint64_t)uio_resid(uio);
		uint64_t got = 0;
		err = node_read(vp, (uint64_t)uio_offset(uio), buf, want, &got);
		if (err || got == 0) {
			break;
		}
		if ((err = uiomove((const char *)buf, (int)got, uio)) != 0) {
			break;
		}
		if (got < want) {
			break;
		}
	}
	kfree_data(buf, HFS_BOUNCE);
	return err;
}

/*
 * ホストへ直に書く (写したページに溜めない。Windows の側からもすぐ見える)。IO_APPEND はホストの今の大きさから。
 * 写したページ (mmap) があれば、書く範囲の汚れを先にホストへ出してから捨てる
 */
static int
hfs_write(struct vnop_write_args *ap)
{
	hfs_cnt("write");
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct hnode *n = vnode_fsnode(vp);
	if (n->type == VDIR) {
		return EISDIR;
	}
	if (n->type != VREG) {
		return EINVAL;
	}
	if (vfs_isrdonly(vnode_mount(vp))) {
		return EROFS;
	}
	if (ap->a_ioflag & IO_APPEND) {
		int e = node_refresh(vp);
		if (e != 0) {
			return e;
		}
		lck_mtx_lock(hfs_mtx);
		off_t sz = (off_t)n->attr.size;
		lck_mtx_unlock(hfs_mtx);
		uio_setoffset(uio, sz);
	}
	off_t start = uio_offset(uio);
	if (start < 0) {
		return EINVAL;
	}
	if (uio_resid(uio) <= 0) {
		return 0;
	}
	if (ubc_pages_resident(vp)) {
		ubc_msync(vp, (off_t)trunc_page_64((uint64_t)start), (off_t)round_page_64((uint64_t)start + (uint64_t)uio_resid(uio)),
		    NULL, UBC_PUSHDIRTY | UBC_SYNC | UBC_INVALIDATE);
	}
	uint8_t *buf = kalloc_data(HFS_BOUNCE, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	int err = 0;
	while (uio_resid(uio) > 0) {
		uint64_t want = (uint64_t)uio_resid(uio) > HFS_BOUNCE ? HFS_BOUNCE : (uint64_t)uio_resid(uio);
		off_t off = uio_offset(uio);
		if ((err = uiomove((char *)buf, (int)want, uio)) != 0) {
			break;
		}
		uint64_t got = 0;
		err = node_write(vp, (uint64_t)off, buf, want, &got);
		if (err != 0 || got < want) {
			/* 書けなかった分を残りに戻す (write(2) が返すバイト数のため) */
			uio_setoffset(uio, off + (off_t)got);
			uio_setresid(uio, uio_resid(uio) + (user_ssize_t)(want - got));
			if (err == 0) {
				err = EIO;
			}
			break;
		}
	}
	kfree_data(buf, HFS_BOUNCE);
	hfs_tr("write", n->name, -1, err);
	if (err != 0) {
		hfs_note("write", n->name, err);
	}
	lck_mtx_lock(hfs_mtx);
	off_t nsize = (off_t)n->attr.size;
	lck_mtx_unlock(hfs_mtx);
	if (nsize != ubc_getsize(vp)) {
		ubc_setsize(vp, nsize);
	}
	return err;
}

static int
hfs_readdir(struct vnop_readdir_args *ap)
{
	hfs_cnt("readdir");
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct hnode *dn = vnode_fsnode(vp);
	if (ap->a_flags & (VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF)) {
		return EINVAL;
	}
	if (dn->type != VDIR) {
		return ENOTDIR;
	}
	/*
	 * 位置 (uio の offset) は項目の番号: 0 が「.」、1 が「..」、2 から先はホストの一覧の (cookie + 2)。
	 * ホストの一覧をまとめて引き、入るだけ dirent にして写す
	 */
#define HFS_DIRSIZ(namlen) ((sizeof(struct dirent) - (MAXNAMLEN + 1)) + (((namlen) + 1 + 3) & ~3))
	off_t pos = uio_offset(uio);
	if (pos < 0) {
		return EINVAL;
	}
	size_t cap = uio_resid(uio) > HFS_BOUNCE ? HFS_BOUNCE : (size_t)uio_resid(uio);
	uint8_t *out = kalloc_data(HFS_BOUNCE, Z_WAITOK);
	uint8_t *hb = kalloc_data(HFS_BOUNCE, Z_WAITOK);
	if (out == NULL || hb == NULL) {
		if (out) {
			kfree_data(out, HFS_BOUNCE);
		}
		if (hb) {
			kfree_data(hb, HFS_BOUNCE);
		}
		return ENOMEM;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	size_t used = 0;
	int count = 0, eof = 0, err = 0;
	lck_mtx_lock(hfs_mtx);
	uint64_t selfid = dn->fileid, parentid = dn->parent ? dn->parent->fileid : dn->fileid;
	err = node_path_locked(dn, path, MAXPATHLEN);
	lck_mtx_unlock(hfs_mtx);
	while (err == 0) {
		struct dirent d;
		bzero(&d, sizeof d);
		if (pos < 2) {
			const char *nm = pos == 0 ? "." : "..";
			size_t nl = pos == 0 ? 1 : 2;
			size_t reclen = HFS_DIRSIZ(nl);
			if (used + reclen > cap) {
				break;
			}
			d.d_fileno = (ino_t)(pos == 0 ? selfid : parentid);
			d.d_type = DT_DIR;
			d.d_reclen = (uint16_t)reclen;
			d.d_namlen = (uint8_t)nl;
			memcpy(d.d_name, nm, nl);
			memcpy(out + used, &d, reclen);
			used += reclen;
			count++;
			pos++;
			continue;
		}
		/* ホストから、今の位置から先を引く。入りそうな分だけ頼む (名前の長さが分からないので多めに) */
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_READDIR;
		r.path = path;
		r.cookie = (uint64_t)(pos - 2);
		r.buf = hb;
		r.len = HFS_BOUNCE;
		err = host_req(dn->hm, &r);
		if (err) {
			break;
		}
		if (r.count == 0) {
			eof = 1;
			break;
		}
		/*
		 * 返った項目を順に dirent にする。ホストは見せない物 (リパースポイントなど) を飛ばして詰めるので、項目の番号は
		 * ホストの cookie と一致しない。項目ごとの next (その次の cookie) で位置を進める。途中で溢れたら、入れた最後の
		 * 項目の next で止め、次の呼び出しでそこから頼み直す
		 */
		uint8_t *p = hb;
		int full = 0;
		for (uint32_t k = 0; k < r.count; k++) {
			struct ydk_share_dirent *de = (struct ydk_share_dirent *)p;
			size_t reclen = HFS_DIRSIZ(de->namelen);
			if (used + reclen > cap) {
				full = 1;
				break;
			}
			bzero(&d, sizeof d);
			d.d_fileno = (ino_t)de->fileid;
			d.d_type = de->type == YDK_SHARE_T_DIR ? DT_DIR : de->type == YDK_SHARE_T_FILE ? DT_REG : DT_UNKNOWN;
			d.d_reclen = (uint16_t)reclen;
			d.d_namlen = de->namelen;
			memcpy(d.d_name, de->name, de->namelen);
			memcpy(out + used, &d, reclen);
			used += reclen;
			count++;
			pos = (off_t)de->next + 2;
			p += de->reclen;
		}
		if (full) {
			break;
		}
		pos = (off_t)(r.next + 2);
	}
	if (err == 0 && used) {
		err = uiomove((const char *)out, (int)used, uio);
	}
	if (err == 0) {
		uio_setoffset(uio, pos);
	}
	kfree_data(path, MAXPATHLEN);
	kfree_data(hb, HFS_BOUNCE);
	kfree_data(out, HFS_BOUNCE);
	if (ap->a_eofflag) {
		*ap->a_eofflag = eof;
	}
	if (ap->a_numdirent) {
		*ap->a_numdirent = count;
	}
	return err;
}

static int
hfs_inactive(struct vnop_inactive_args *ap)
{
	(void)ap;
	return 0;
}

static int
hfs_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	vnode_clearfsnode(vp);
	lck_mtx_lock(hfs_mtx);
	if (n != NULL) {
		n->vp = NULLVP;
		node_release_locked(n);
	}
	lck_mtx_unlock(hfs_mtx);
	return 0;
}

static int
hfs_pagein(struct vnop_pagein_args *ap)
{
	hfs_cnt("pagein");
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	upl_t upl = ap->a_pl;
	size_t size = ap->a_size;
	off_t off = ap->a_f_offset;
	vm_offset_t addr;
	int nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;
	if (n->type != VREG || off < 0 || ubc_upl_map(upl, &addr) != KERN_SUCCESS) {
		if (!nocommit) {
			ubc_upl_abort_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
		}
		return EINVAL;
	}
	uint8_t *dst = (uint8_t *)(addr + ap->a_pl_offset);
	uint64_t got = 0;
	int err = node_read(vp, (uint64_t)off, dst, size, &got);
	if (err) {
		ubc_upl_unmap(upl);
		if (!nocommit) {
			ubc_upl_abort_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
		}
		return EIO;
	}
	if (got < size) {
		bzero(dst + got, size - got);
	}
	ubc_upl_unmap(upl);
	if (!nocommit) {
		ubc_upl_commit_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
	}
	return 0;
}

/*
 * 書ける mmap で汚れたページをホストへ書く (段 3)。ファイルの終わりより先は書かない。消したファイル (ENOENT、ESTALE)
 * のページは捨てる。ほかの誤りではページを汚れたまま残す (後で VM がまた出す)。読むだけの mount では来ないはずだが、
 * 来たらホストには書かずに捨てる
 */
static int
hfs_pageout(struct vnop_pageout_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	upl_t upl = ap->a_pl;
	upl_offset_t pl_offset = ap->a_pl_offset;
	off_t f_offset = ap->a_f_offset;
	size_t size = ap->a_size;
	int nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;
	if (upl == NULL) {
		return EINVAL;
	}
	off_t fsize = ubc_getsize(vp);
	if (n == NULL || n->type != VREG || vfs_isrdonly(vnode_mount(vp)) || f_offset < 0 || f_offset >= fsize) {
		if (!nocommit) {
			ubc_upl_abort_range(upl, pl_offset, (upl_size_t)size, UPL_ABORT_DUMP_PAGES | UPL_ABORT_FREE_ON_EMPTY);
		}
		return n != NULL && vfs_isrdonly(vnode_mount(vp)) ? EROFS : EINVAL;
	}
	size_t io = size;
	if (f_offset + (off_t)io > fsize) {
		io = (size_t)(fsize - f_offset);
	}
	vm_offset_t addr;
	if (ubc_upl_map(upl, &addr) != KERN_SUCCESS) {
		if (!nocommit) {
			ubc_upl_abort_range(upl, pl_offset, (upl_size_t)size, UPL_ABORT_FREE_ON_EMPTY);
		}
		return EINVAL;
	}
	uint64_t got = 0;
	int err = node_write(vp, (uint64_t)f_offset, (const void *)(addr + pl_offset), io, &got);
	ubc_upl_unmap(upl);
	if (err == 0 && got < io) {
		err = EIO;
	}
	if (!nocommit) {
		if (err == 0) {
			ubc_upl_commit_range(upl, pl_offset, (upl_size_t)size, UPL_COMMIT_CLEAR_DIRTY | UPL_COMMIT_FREE_ON_EMPTY);
		} else {
			ubc_upl_abort_range(upl, pl_offset, (upl_size_t)size,
			    ((err == ENOENT || err == ESTALE) ? UPL_ABORT_DUMP_PAGES : 0) | UPL_ABORT_FREE_ON_EMPTY);
		}
	}
	return err;
}

static int
hfs_mmap(struct vnop_mmap_args *ap)
{
	/*
	 * XNU は VNOP_MMAP の誤りを捨てる (ubc_map) ので、ここでは断れない。実行の形 (PROT_EXEC) は macf_ydk.c の
	 * file_check_mmap が断り、最大の保護からも外す (後の mprotect でも付けられない)
	 */
	(void)ap;
	return 0;
}

/* ---- 作る、消す、名前を変える (段 3) ---- */

/* dvp の下に cnp の名前で作り (op は CREATE か MKDIR)、vnode を iocount 付きで *vpp に */
static int
node_make(vnode_t dvp, struct componentname *cnp, uint32_t op, vnode_t *vpp)
{
	hfs_cnt("make");
	struct hnode *dn = vnode_fsnode(dvp);
	struct hmount *hm = dn->hm;
	*vpp = NULLVP;
	if (dn->type != VDIR) {
		return ENOTDIR;
	}
	if (cnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	lck_mtx_lock(hfs_mtx);
	int err = (dn->state & HN_DEAD) ? ENOENT : child_path_locked(dn, cnp->cn_nameptr, (size_t)cnp->cn_namelen, path, MAXPATHLEN);
	lck_mtx_unlock(hfs_mtx);
	struct ydk_share_req r;
	bzero(&r, sizeof r);
	if (err == 0) {
		r.op = op;
		r.path = path;
		err = host_req(hm, &r);
	}
	hfs_tr(op == YDK_SHARE_CREATE ? "create" : "mkdir", path, -1, err);
	if (err != 0 && err != EEXIST) {
		hfs_note(op == YDK_SHARE_CREATE ? "create" : "mkdir", path, err);
	}
	while (err == 0) {
		int changed = 0;
		lck_mtx_lock(hfs_mtx);
		struct hnode *n = node_get_locked(hm, dn, cnp->cn_nameptr, (size_t)cnp->cn_namelen, &r.attr, &changed, NULL);
		err = node_getvp_locked(n, dvp, cnp, vpp);
		if (err != HFS_RETRY) {
			break;
		}
		err = 0;
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

static int
hfs_create(struct vnop_create_args *ap)
{
	/* 作る時の mode は付けない (0444 で作って書き込む git などのため。読み取り専用は後の chmod で) */
	if (ap->a_vap != NULL && VATTR_IS_ACTIVE(ap->a_vap, va_type) && ap->a_vap->va_type != VREG) {
		return ENOTSUP;
	}
	return node_make(ap->a_dvp, ap->a_cnp, YDK_SHARE_CREATE, ap->a_vpp);
}

static int
hfs_mkdir(struct vnop_mkdir_args *ap)
{
	return node_make(ap->a_dvp, ap->a_cnp, YDK_SHARE_MKDIR, ap->a_vpp);
}

/* ファイルかフォルダを消す (op は REMOVE か RMDIR)。消せたらノードに死んだ印を付け、vnode を回収に出す */
static int
node_unlink(vnode_t vp, uint32_t op)
{
	hfs_cnt("unlink");
	struct hnode *n = vnode_fsnode(vp);
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	if (err == 0 && n == n->hm->root) {
		err = EBUSY;
	}
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = op;
		r.path = path;
		r.fileid = id;
		err = host_req(n->hm, &r);
	}
	hfs_tr(op == YDK_SHARE_REMOVE ? "remove" : "rmdir", path, -1, err);
	if (err != 0 && err != ENOENT && err != ENOTEMPTY) {
		hfs_note(op == YDK_SHARE_REMOVE ? "remove" : "rmdir", path, err);
	}
	if (err == 0 || err == ENOENT) {
		lck_mtx_lock(hfs_mtx);
		if (n != n->hm->root) {
			n->state |= HN_DEAD;
			node_unhash_locked(n);
		}
		lck_mtx_unlock(hfs_mtx);
		if (vnode_isreg(vp)) {
			ubc_setsize(vp, 0); /* 写していたページ (汚れも) を捨てる。ホストのファイルはもう無い */
		}
		vnode_recycle(vp);
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

static int
hfs_remove(struct vnop_remove_args *ap)
{
	return node_unlink(ap->a_vp, YDK_SHARE_REMOVE);
}

static int
hfs_rmdir(struct vnop_rmdir_args *ap)
{
	return node_unlink(ap->a_vp, YDK_SHARE_RMDIR);
}

/*
 * 名前を変える (置き換える。flags に YDK_SHARE_F_EXCL なら置き換えない)。大文字小文字だけの違い (fvp == tvp) も
 * ホストで変える。vnode の名前と親は VFS が直す (renameat_internal の vnode_update_identity)
 */
static int
node_rename(vnode_t fvp, vnode_t tdvp, vnode_t tvp, struct componentname *tcnp, uint32_t flags)
{
	hfs_cnt("rename");
	struct hnode *fn = vnode_fsnode(fvp), *tdn = vnode_fsnode(tdvp);
	struct hnode *tn = tvp != NULLVP ? vnode_fsnode(tvp) : NULL;
	if (tcnp->cn_namelen > 255) {
		return ENAMETOOLONG;
	}
	char *from = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	char *to = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	lck_mtx_lock(hfs_mtx);
	int err = ((fn->state | tdn->state) & HN_DEAD) ? ENOENT : (fn->state & HN_VIRT) ? EPERM : 0;
	if (err == 0 && fn == fn->hm->root) {
		err = EBUSY;
	}
	if (err == 0) {
		err = node_path_locked(fn, from, MAXPATHLEN);
	}
	if (err == 0) {
		err = child_path_locked(tdn, tcnp->cn_nameptr, (size_t)tcnp->cn_namelen, to, MAXPATHLEN);
	}
	if (err == 0 && fn->type == VDIR) {
		/* フォルダを自分の下へは動かせない */
		for (struct hnode *p = tdn; p; p = p->parent) {
			if (p == fn) {
				err = EINVAL;
				break;
			}
		}
	}
	uint64_t id = fn->fileid;
	lck_mtx_unlock(hfs_mtx);
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_RENAME;
		r.path = from;
		r.path2 = to;
		r.fileid = id;
		r.flags = flags;
		err = host_req(fn->hm, &r);
	}
	hfs_tr("rename-from", from, -1, err);
	hfs_tr("rename-to", to, -1, err);
	if (err != 0 && !(err == EEXIST && (flags & YDK_SHARE_F_EXCL))) {
		hfs_note("rename", from, err);
	}
	if (err == 0) {
		lck_mtx_lock(hfs_mtx);
		if (tn != NULL && tn != fn) {
			tn->state |= HN_DEAD;
			node_unhash_locked(tn);
		}
		node_setname(fn, tcnp->cn_nameptr, (size_t)tcnp->cn_namelen);
		node_setparent(fn, tdn);
		lck_mtx_unlock(hfs_mtx);
		if (tvp != NULLVP && tvp != fvp) {
			if (vnode_isreg(tvp)) {
				ubc_setsize(tvp, 0);
			}
			vnode_recycle(tvp);
		}
	}
	kfree_data(to, MAXPATHLEN);
	kfree_data(from, MAXPATHLEN);
	return err;
}

static int
hfs_rename(struct vnop_rename_args *ap)
{
	return node_rename(ap->a_fvp, ap->a_tdvp, ap->a_tvp, ap->a_tcnp, 0);
}

static int
hfs_renamex(struct vnop_renamex_args *ap)
{
	/* EXCL だけ (Windows の置き換えない rename で不可分)。SWAP などは ENOTSUP */
	if (ap->a_flags & ~(uint32_t)VFS_RENAME_EXCL) {
		char fl[24];
		snprintf(fl, sizeof fl, "flags 0x%x", ap->a_flags);
		hfs_note("renamex", fl, ENOTSUP);
		return ENOTSUP;
	}
	return node_rename(ap->a_fvp, ap->a_tdvp, ap->a_tvp, ap->a_tcnp,
	           (ap->a_flags & VFS_RENAME_EXCL) ? YDK_SHARE_F_EXCL : 0);
}

static int
hfs_notsup(void *ap)
{
	const struct vnodeop_desc *d = ((struct vnop_generic_args *)ap)->a_desc;
	hfs_note(d ? d->vdesc_name : "?", NULL, ENOTSUP);
	return ENOTSUP; /* link、symlink、mknod */
}

static int
hfs_fsync(struct vnop_fsync_args *ap)
{
	(void)ap;
	return 0;
}

static int
hfs_select(struct vnop_select_args *ap)
{
	(void)ap;
	return 1;
}

static int
hfs_ioctl(struct vnop_ioctl_args *ap)
{
	switch (ap->a_command) {
	case F_FULLFSYNC:
	case F_BARRIERFSYNC:
		return 0;
	default:
		return ENOTTY;
	}
}


static int
hfs_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 1;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = 255;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = MAXPATHLEN;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
		*ap->a_retval = 0;
		return 0;
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	default:
		return EINVAL;
	}
}

static int
hfs_blktooff(struct vnop_blktooff_args *ap)
{
	*ap->a_offset = (off_t)ap->a_lblkno * PAGE_SIZE;
	return 0;
}

static int
hfs_offtoblk(struct vnop_offtoblk_args *ap)
{
	*ap->a_lblkno = (daddr64_t)(ap->a_offset / PAGE_SIZE);
	return 0;
}

/*
 * 拡張属性: ホストの NTFS の名前付きストリーム「ファイル:名前」(macOS の SMB と同じ形)。付けても元のファイルの更新時刻は
 * 変わらない (ホストが戻す)。ENOTSUP は返さない (XNU が ._ のファイルに落とすため)
 */
static int
hfs_getxattr(struct vnop_getxattr_args *ap)
{
	hfs_cnt("getxattr");
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	uio_t uio = ap->a_uio;
	if (n->state & HN_VIRT) {
		return ENOATTR;
	}
	if (n == n->hm->root && hfs_icon != NULL && strcmp(ap->a_name, XATTR_FINDERINFO_NAME) == 0) {
		/* 根の FinderInfo は見せかけ: frFlags (8 バイト目から、ビッグエンディアン) に kHasCustomIcon (0x0400) */
		uint8_t fi[32];
		bzero(fi, sizeof fi);
		fi[8] = 0x04;
		if (uio == NULL) {
			*ap->a_size = sizeof fi;
			return 0;
		}
		if (uio_offset(uio) != 0) {
			return EINVAL;
		}
		if (uio_resid(uio) < (user_ssize_t)sizeof fi) {
			return ERANGE;
		}
		return uiomove((const char *)fi, (int)sizeof fi, uio);
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	struct ydk_share_req r;
	bzero(&r, sizeof r);
	if (err == 0) {
		r.op = YDK_SHARE_GETXATTR; /* buf なし: 大きさだけ */
		r.path = path;
		r.path2 = ap->a_name;
		r.fileid = id;
		err = host_req(n->hm, &r);
	}
	if (err == 0 && uio == NULL) {
		*ap->a_size = (size_t)r.total;
	} else if (err == 0) {
		uint64_t size = r.total;
		off_t uoff = uio_offset(uio);
		int fork = strcmp(ap->a_name, XATTR_RESOURCEFORK_NAME) == 0;
		if (uoff < 0 || (uoff != 0 && !fork)) {
			err = EINVAL;
		} else if (!fork && size > (uint64_t)uio_resid(uio)) {
			err = ERANGE;
		} else {
			uint8_t *buf = kalloc_data(HFS_BOUNCE, Z_WAITOK);
			if (buf == NULL) {
				err = ENOMEM;
			}
			uint64_t off = (uint64_t)uoff;
			while (err == 0 && uio_resid(uio) > 0 && off < size) {
				uint64_t want = (uint64_t)uio_resid(uio) > HFS_BOUNCE ? HFS_BOUNCE : (uint64_t)uio_resid(uio);
				r.op = YDK_SHARE_GETXATTR;
				r.off = off;
				r.buf = buf;
				r.len = want;
				r.got = 0;
				err = host_req(n->hm, &r);
				if (err || r.got == 0) {
					break;
				}
				err = uiomove((const char *)buf, (int)r.got, uio);
				off += r.got;
				if (r.got < want) {
					break;
				}
			}
			if (buf) {
				kfree_data(buf, HFS_BOUNCE);
			}
		}
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

static void hfs_note(const char *op, const char *name, int err);

static int
hfs_setxattr(struct vnop_setxattr_args *ap)
{
	hfs_cnt("setxattr");
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	uio_t uio = ap->a_uio;
	if (n->state & HN_VIRT) {
		return EPERM;
	}
	if (n == n->hm->root && hfs_icon != NULL && strcmp(ap->a_name, XATTR_FINDERINFO_NAME) == 0) {
		return 0; /* 根の FinderInfo は見せかけ (絵柄の印)。付けても捨てる (ドライブの根にストリームを作らない) */
	}
	if (vfs_isrdonly(vnode_mount(vp))) {
		return EROFS;
	}
	if (uio == NULL || uio_offset(uio) < 0) {
		return EINVAL;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	uint8_t *buf = NULL;
	if (err == 0) {
		buf = kalloc_data(HFS_BOUNCE, Z_WAITOK);
		if (buf == NULL) {
			err = ENOMEM;
		}
	}
	uint64_t off = (uint64_t)uio_offset(uio);
	int first = 1;
	if (err == 0 && off == 0 && uio_resid(uio) == 32 && strcmp(ap->a_name, XATTR_FINDERINFO_NAME) == 0) {
		/*
		 * 全部 0 の FinderInfo は「無い」のと同じ (APFS と HFS+ の扱い。Finder は写した後に 0 に戻す)。Windows のファイルに
		 * 中身の無いストリームを残さないよう、付ける代わりに消す
		 */
		err = uiomove((char *)buf, 32, uio);
		int zero = 1;
		for (int i = 0; i < 32; i++) {
			if (buf[i] != 0) {
				zero = 0;
				break;
			}
		}
		if (err == 0 && zero) {
			struct ydk_share_req r;
			bzero(&r, sizeof r);
			r.op = YDK_SHARE_REMOVEXATTR;
			r.path = path;
			r.path2 = ap->a_name;
			r.fileid = id;
			err = host_req(n->hm, &r);
			if (err == 0) {
				node_take_attr(n, &r.attr);
			} else if (err == ENOATTR && !(ap->a_options & XATTR_REPLACE)) {
				err = 0;
			}
			first = 0; /* 下の輪には入らない (uio は空) */
		} else if (err == 0) {
			/* 0 でない: 読んだ 32 バイトをそのまま 1 回で付ける */
			struct ydk_share_req r;
			bzero(&r, sizeof r);
			r.op = YDK_SHARE_SETXATTR;
			r.path = path;
			r.path2 = ap->a_name;
			r.fileid = id;
			r.buf = buf;
			r.len = 32;
			r.flags = ((ap->a_options & XATTR_CREATE) ? YDK_SHARE_X_CREATE : 0) |
			    ((ap->a_options & XATTR_REPLACE) ? YDK_SHARE_X_REPLACE : 0);
			err = host_req(n->hm, &r);
			if (err == 0) {
				node_take_attr(n, &r.attr);
			}
			first = 0;
		}
	}
	while (err == 0 && (first || uio_resid(uio) > 0)) {
		uint64_t want = (uint64_t)uio_resid(uio) > HFS_BOUNCE ? HFS_BOUNCE : (uint64_t)uio_resid(uio);
		if (want && (err = uiomove((char *)buf, (int)want, uio)) != 0) {
			break;
		}
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_SETXATTR;
		r.path = path;
		r.path2 = ap->a_name;
		r.fileid = id;
		r.buf = buf;
		r.len = want;
		r.off = off;
		if (!first || off != 0) {
			r.flags = YDK_SHARE_X_CONT;
		} else {
			r.flags = ((ap->a_options & XATTR_CREATE) ? YDK_SHARE_X_CREATE : 0) |
			    ((ap->a_options & XATTR_REPLACE) ? YDK_SHARE_X_REPLACE : 0);
		}
		err = host_req(n->hm, &r);
		if (err == 0) {
			node_take_attr(n, &r.attr);
		}
		off += want;
		first = 0;
	}
	if (buf) {
		kfree_data(buf, HFS_BOUNCE);
	}
	hfs_tr("setxattr", ap->a_name, -1, err);
	if (err != 0 && err != EEXIST && err != ENOATTR) {
		hfs_note("setxattr", ap->a_name, err);
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

static int
hfs_removexattr(struct vnop_removexattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	if (n->state & HN_VIRT) {
		return ENOATTR;
	}
	if (n == n->hm->root && hfs_icon != NULL && strcmp(ap->a_name, XATTR_FINDERINFO_NAME) == 0) {
		return 0; /* 根の FinderInfo は見せかけ */
	}
	if (vfs_isrdonly(vnode_mount(vp))) {
		return EROFS;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_REMOVEXATTR;
		r.path = path;
		r.path2 = ap->a_name;
		r.fileid = id;
		err = host_req(n->hm, &r);
		if (err == 0) {
			node_take_attr(n, &r.attr);
		}
	}
	if (err != 0 && err != ENOATTR) {
		hfs_note("removexattr", ap->a_name, err);
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

static int hfs_listxattr_host(struct vnop_listxattr_args *ap);

/* 根には見せかけの com.apple.FinderInfo を足す (ボリュームの絵柄の印)。見せかけのファイルには属性が無い */
static int
hfs_listxattr(struct vnop_listxattr_args *ap)
{
	struct hnode *n = vnode_fsnode(ap->a_vp);
	if (n->state & HN_VIRT) {
		if (ap->a_uio == NULL) {
			*ap->a_size = 0;
		}
		return 0;
	}
	int err = hfs_listxattr_host(ap);
	if (err != 0 || n != n->hm->root || hfs_icon == NULL) {
		return err;
	}
	static const char fname[] = XATTR_FINDERINFO_NAME; /* 0 の終わりまで足す */
	if (ap->a_uio == NULL) {
		*ap->a_size += sizeof fname;
		return 0;
	}
	if (uio_resid(ap->a_uio) < (user_ssize_t)sizeof fname) {
		return ERANGE;
	}
	return uiomove(fname, (int)sizeof fname, ap->a_uio);
}

static int
hfs_listxattr_host(struct vnop_listxattr_args *ap)
{
	hfs_cnt("listxattr");
	vnode_t vp = ap->a_vp;
	struct hnode *n = vnode_fsnode(vp);
	uio_t uio = ap->a_uio;
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	uint64_t id;
	int err = node_target(n, path, &id);
	if (err == 0) {
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_LISTXATTR;
		r.path = path;
		r.fileid = id;
		if (uio == NULL) {
			err = host_req(n->hm, &r);
			if (err == 0) {
				*ap->a_size = (size_t)r.got;
			}
		} else {
			size_t cap = (size_t)uio_resid(uio) > HFS_BOUNCE ? HFS_BOUNCE : (size_t)uio_resid(uio);
			uint8_t *buf = cap ? kalloc_data(cap, Z_WAITOK) : NULL;
			if (cap && buf == NULL) {
				err = ENOMEM;
			} else {
				r.buf = buf;
				r.len = cap;
				err = host_req(n->hm, &r);
				if (err == 0 && r.got > cap) {
					err = ERANGE;
				}
				if (err == 0 && r.got) {
					err = uiomove((const char *)buf, (int)r.got, uio);
				}
			}
			if (buf) {
				kfree_data(buf, cap);
			}
		}
	}
	kfree_data(path, MAXPATHLEN);
	return err;
}

/*
 * 調べ: ゲストの中で断った操作を記録に出す (64 回まで。アプリの保存がなぜ落ちるかを見るため)。表に無い vnode の操作
 * (vn_default_error と同じく ENOTSUP を返す) は、操作の名前ごとに 1 回
 */
static void
hfs_note(const char *op, const char *name, int err)
{
	static volatile SInt32 nnote;
	if (OSIncrementAtomic(&nnote) >= 64) {
		return;
	}
	char p[32] = "";
	proc_selfname(p, sizeof(p));
	kprintf("hostfs: %s %s → %d (%s)\n", op, name ? name : "", err, p);
}

static int
hfs_default(struct vnop_generic_args *ap)
{
	static const struct vnodeop_desc *seen[32];
	static volatile SInt32 nseen;
	const struct vnodeop_desc *d = ap->a_desc;
	int known = 0;
	for (int i = 0; i < 32 && i < nseen; i++) {
		if (seen[i] == d) {
			known = 1;
			break;
		}
	}
	if (!known) {
		SInt32 k = OSIncrementAtomic(&nseen);
		if (k < 32) {
			seen[k] = d;
			hfs_note("表に無い操作", d ? d->vdesc_name : "?", ENOTSUP);
		}
	}
	return ENOTSUP;
}

static const struct vnodeopv_entry_desc hfs_vnodeop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = (VOPFUNC)hfs_default },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = (VOPFUNC)hfs_lookup },
	{ .opve_op = &vnop_create_desc, .opve_impl = (VOPFUNC)hfs_create },
	{ .opve_op = &vnop_mknod_desc, .opve_impl = (VOPFUNC)hfs_notsup },
	{ .opve_op = &vnop_open_desc, .opve_impl = (VOPFUNC)hfs_open },
	{ .opve_op = &vnop_close_desc, .opve_impl = (VOPFUNC)hfs_close },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = (VOPFUNC)hfs_getattr },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = (VOPFUNC)hfs_setattr },
	{ .opve_op = &vnop_read_desc, .opve_impl = (VOPFUNC)hfs_read },
	{ .opve_op = &vnop_write_desc, .opve_impl = (VOPFUNC)hfs_write },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = (VOPFUNC)hfs_ioctl },
	{ .opve_op = &vnop_select_desc, .opve_impl = (VOPFUNC)hfs_select },
	{ .opve_op = &vnop_mmap_desc, .opve_impl = (VOPFUNC)hfs_mmap },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = (VOPFUNC)hfs_fsync },
	{ .opve_op = &vnop_remove_desc, .opve_impl = (VOPFUNC)hfs_remove },
	{ .opve_op = &vnop_link_desc, .opve_impl = (VOPFUNC)hfs_notsup },
	{ .opve_op = &vnop_rename_desc, .opve_impl = (VOPFUNC)hfs_rename },
	{ .opve_op = &vnop_renamex_desc, .opve_impl = (VOPFUNC)hfs_renamex },
	{ .opve_op = &vnop_mkdir_desc, .opve_impl = (VOPFUNC)hfs_mkdir },
	{ .opve_op = &vnop_rmdir_desc, .opve_impl = (VOPFUNC)hfs_rmdir },
	{ .opve_op = &vnop_symlink_desc, .opve_impl = (VOPFUNC)hfs_notsup },
	{ .opve_op = &vnop_readdir_desc, .opve_impl = (VOPFUNC)hfs_readdir },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = (VOPFUNC)hfs_inactive },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = (VOPFUNC)hfs_reclaim },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = (VOPFUNC)hfs_pathconf },
	{ .opve_op = &vnop_pagein_desc, .opve_impl = (VOPFUNC)hfs_pagein },
	{ .opve_op = &vnop_pageout_desc, .opve_impl = (VOPFUNC)hfs_pageout },
	{ .opve_op = &vnop_blktooff_desc, .opve_impl = (VOPFUNC)hfs_blktooff },
	{ .opve_op = &vnop_offtoblk_desc, .opve_impl = (VOPFUNC)hfs_offtoblk },
	{ .opve_op = &vnop_getxattr_desc, .opve_impl = (VOPFUNC)hfs_getxattr },
	{ .opve_op = &vnop_setxattr_desc, .opve_impl = (VOPFUNC)hfs_setxattr },
	{ .opve_op = &vnop_removexattr_desc, .opve_impl = (VOPFUNC)hfs_removexattr },
	{ .opve_op = &vnop_listxattr_desc, .opve_impl = (VOPFUNC)hfs_listxattr },
	{ .opve_op = (struct vnodeop_desc *)NULL, .opve_impl = (VOPFUNC)NULL }
};

static const struct vnodeopv_desc hfs_vnodeop_opv_desc = {
	.opv_desc_vector_p = &hfs_vnodeop_p, .opv_desc_ops = hfs_vnodeop_entries
};

static struct vnodeopv_desc *hfs_opvdescs[] = {
	(struct vnodeopv_desc *)&hfs_vnodeop_opv_desc,
	NULL
};

/* ramfs_ydk.c の ydk_vfs_register から (bsd_init の vfsinit の直後) */
void ydk_hostfs_register(void);
void
ydk_hostfs_register(void)
{
	hfs_lck_grp = lck_grp_alloc_init("ydkhost", LCK_GRP_ATTR_NULL);
	hfs_mtx = lck_mtx_alloc_init(hfs_lck_grp, LCK_ATTR_NULL);
	hfs_cnt_lock = lck_spin_alloc_init(hfs_lck_grp, LCK_ATTR_NULL);
	struct vfs_fsentry vfe;
	bzero(&vfe, sizeof vfe);
	vfe.vfe_vfsops = &hfs_vfsops;
	vfe.vfe_vopcnt = 1;
	vfe.vfe_opvdescs = hfs_opvdescs;
	strlcpy(vfe.vfe_fsname, "ydkhost", sizeof vfe.vfe_fsname);
	/* local の印 (VFS_TBLLOCALVOL) は付けない。拡張属性は自分で答える (AppleDouble の ._ を作らせない) */
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLNOTYPENUM | VFS_TBL64BITREADY | VFS_TBLGENERICMNTARGS | VFS_TBLNATIVEXATTR;
	int err = vfs_fsadd(&vfe, &hfs_vfstable);
	if (err) {
		printf("hostfs: vfs_fsadd failed (%d)\n", err);
		return;
	}
	hfs_registered = 1;
}

/* ---- mount ---- */

/* カーネルの中から mkdir (vfs_syscalls.c の mkdir1at と同じ手順。そちらは static) */
static int
hfs_kmkdir(const char *path, vfs_context_t ctx)
{
	struct nameidata nd;
	NDINIT(&nd, CREATE, OP_MKDIR, LOCKPARENT | AUDITVNPATH1, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	nd.ni_cnd.cn_flags |= WILLBEDIR;
	int err = namei(&nd);
	if (err) {
		return err;
	}
	vnode_t dvp = nd.ni_dvp, vp = nd.ni_vp;
	if (vp != NULLVP) {
		err = EEXIST;
		vnode_put(vp);
	} else {
		struct vnode_attr va;
		VATTR_INIT(&va);
		VATTR_SET(&va, va_type, VDIR);
		VATTR_SET(&va, va_mode, 0755);
		err = vn_mkdir(dvp, &vp, &nd, &va, ctx);
		if (err == 0 && vp != NULLVP) {
			vnode_put(vp);
		}
	}
	nameidone(&nd);
	vnode_put(dvp);
	return err;
}

int ydk_kmkdir(const char *path);
int
ydk_kmkdir(const char *path)
{
	return hfs_kmkdir(path, vfs_context_current());
}

/* ydk_ios=1: 初回起動の DataMigration / PurpleBuddy (Setup) を通過するための設定 plist を書く */
static int
hfs_kwrite_plist(const char *path, const char *text, uid_t uid, gid_t gid, int overwrite, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int flags = overwrite ? (O_CREAT | O_TRUNC | FWRITE) : (O_CREAT | O_EXCL | FWRITE);
	int err = vnode_open(path, flags, 0644, 0, &vp, ctx);
	if (err != 0) {
		return err;
	}
	int len = (int)strlen(text);
	int resid = 0;
	err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)text, len, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	if (err == 0) {
		struct vnode_attr va;
		VATTR_INIT(&va);
		VATTR_SET(&va, va_uid, uid);
		VATTR_SET(&va, va_gid, gid);
		(void)vnode_setattr(vp, &va, ctx);
	}
	(void)vnode_close(vp, FWRITE, ctx);
	return err;
}

static int
hfs_kchmod_chown(const char *path, uid_t uid, gid_t gid, mode_t mode, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int err = vnode_lookup(path, 0, &vp, ctx);
	if (err != 0) {
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_uid, uid);
	VATTR_SET(&va, va_gid, gid);
	VATTR_SET(&va, va_mode, mode);
	err = vnode_setattr(vp, &va, ctx);
	vnode_put(vp);
	return err;
}

static int hfs_each_entry(vnode_t dvp, int (*fn)(const struct dirent *d, void *arg), void *arg, vfs_context_t ctx);

static int
hfs_ios_stage_chown_cb(const struct dirent *d, void *arg)
{
	vfs_context_t ctx = (vfs_context_t)arg;
	char p[256];
	int n = snprintf(p, sizeof(p), "/private/var/staged_system_apps/%.*s", (int)d->d_namlen, d->d_name);
	if (n > 0 && n < (int)sizeof(p)) {
		(void)hfs_kchmod_chown(p, 501, 501, 0775, ctx);
	}
	return 0;
}

static int
hfs_kunlink(const char *path, vfs_context_t ctx)
{
	struct nameidata nd;
	NDINIT(&nd, DELETE, OP_UNLINK, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	int err = namei(&nd);
	if (err != 0) {
		return err;
	}
	vnode_t dvp = nd.ni_dvp, vp = nd.ni_vp;
	if (vp != NULLVP) {
		err = VNOP_REMOVE(dvp, vp, &nd.ni_cnd, 0, ctx);
		vnode_put(vp);
	} else {
		err = ENOENT;
	}
	nameidone(&nd);
	if (dvp != NULLVP) {
		vnode_put(dvp);
	}
	return err;
}

/*
 * MobileGestalt の cache に、画面が P3 だという古い答えが残っていれば消す (無ければ mobilegestalt_helper が作り直す)。
 * cache は iOS の版だけで有効と見なされ、devtree.c の artwork-display-gamut を変えても作り直されない。中は binary plist で、
 * 0x52 'P' '3' が 2 文字の文字列 "P3"。作り直した後の cache には無いので、消すのは 1 回だけ
 */
static void
ydk_ios_drop_p3_gestalt(char *buf, int cap, vfs_context_t ctx)
{
	static const char path[] = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache"
	    "/Library/Caches/com.apple.MobileGestalt.plist";
	vnode_t vp = NULLVP;
	int resid = cap, p3 = 0;
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) != 0) {
		return;
	}
	int err = vn_rdwr(UIO_READ, vp, buf, cap, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)vnode_close(vp, FREAD, ctx);
	for (int i = 0; err == 0 && i + 3 <= cap - resid; i++) {
		if (buf[i] == 0x52 && buf[i + 1] == 'P' && buf[i + 2] == '3') {
			p3 = 1;
			break;
		}
	}
	if (p3) {
		err = hfs_kunlink(path, ctx);
		kprintf("ydk_ios: MobileGestalt の cache (P3) を消した err=%d\n", err);
	}
}

/*
 * IconServices の cache に、全部透明の 28 pt @3x の画像が残っていれば、それと索引を消す (無ければ iconservicesagent がアイコンを作り直す)。
 * CoreImage が使えず (tbfix.h の CIMetalDeviceIsSupported)、Settings の一部のアイコンが空のまま覚えられていた。ファイルの名前は中身の hash なので、
 * この名前があれば空の画像がある。直した後は作られないので、消すのは 1 回だけ。ほかの画像は残す (同じ中身なら同じ名前に戻る)
 */
static void
ydk_ios_drop_blank_icons(vfs_context_t ctx)
{
#define YDK_ICONS "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches" \
	"/com.apple.IconsCache/481149F7-0FDC-3471-8D22-38C4484802E4/"
	if (hfs_kunlink(YDK_ICONS "32DCA34A-26BB-3697-A2AB-2B0BB81EF21F.isdata", ctx) != 0) {
		return;
	}
	int e1 = hfs_kunlink(YDK_ICONS "store.index", ctx);
	int e2 = hfs_kunlink(YDK_ICONS "store-source-registry.map", ctx);
	kprintf("ydk_ios: IconServices の cache (空のアイコン) を消した err=%d/%d\n", e1, e2);
#undef YDK_ICONS
}

/*
 * iOS の configd (InterfaceNamer) が自分から set と service を作るのは、Apple の仮想マシンの装置 (IOKit の道に /AppleVirtIONetwork/ がある) だけで、
 * YdkEthernet の en0 は設定されず、DHCP も始まらない。ConfigureNewInterfaces が真なら、どの装置でも作る。もうあれば触らない
 */
static void
ydk_ios_seed_net(vfs_context_t ctx)
{
	static const char net_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>AllowNewInterfaces</key>\n\t<true/>\n"
	    "\t<key>ConfigureNewInterfaces</key>\n\t<true/>\n"
	    "</dict>\n</plist>\n";
	int err = hfs_kwrite_plist("/private/var/preferences/SystemConfiguration/com.apple.InterfaceNamer.control.plist", net_plist, 0, 0, 0, ctx);
	if (err != EEXIST) {
		kprintf("ydk_ios: seed_net err=%d\n", err);
	}
}

/*
 * .ipa を入れるゲスト側のプログラム (tools/guest/ydkinstall) を、ホストの置き場 (--a64 のフォルダの ydk-ipa) から Data へ写す。置き場からは
 * 実行できない (MNT_NOEXEC) ため。置き場に無ければ何もしない。写せたら ydk_ios_ipa_ready を立て、user_ydk.c の ydk_a64_dsc_path が
 * launchd の起こす /usr/libexec/peakpowermanagerd (Mac の一部の機種だけのもの。iPhone ではいつもすぐ終わる) をこれに読み替える
 */
#define YDK_IPA_MAX (4 * 1024 * 1024)
#define YDK_IPA_AGENT "/private/var/db/ydk/ydkinstalld" /* user_ydk.c と同じ */
int ydk_ios_ipa_ready;
static void
ydk_ios_seed_ipa(vfs_context_t ctx)
{
	extern const char *ydk_a64_dsc_dir(void);
	const char *dir = ydk_a64_dsc_dir();
	char from[320];
	vnode_t vp = NULLVP;
	if (dir == NULL || snprintf(from, sizeof(from), "%s/ydk-ipa/ydkinstalld", dir) >= (int)sizeof(from) ||
	    vnode_open(from, FREAD, 0, 0, &vp, ctx) != 0) {
		return;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	int err = vnode_getattr(vp, &va, ctx), resid = 0;
	size_t len = err == 0 ? (size_t)va.va_data_size : 0;
	uint8_t *buf = NULL;
	if (err == 0 && (len == 0 || len > YDK_IPA_MAX || (buf = kalloc_data(len, Z_WAITOK)) == NULL)) {
		err = EFBIG;
	}
	if (err == 0) {
		err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)len, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		err = err == 0 && resid != 0 ? EIO : err;
	}
	(void)vnode_close(vp, FREAD, ctx);
	if (err == 0) {
		/* 前の起動のものは消してから作る (同じ vnode に残った署名と中身が食い違わないように) */
		(void)hfs_kmkdir("/private/var/db/ydk", ctx);
		(void)hfs_kunlink(YDK_IPA_AGENT, ctx);
		err = vnode_open(YDK_IPA_AGENT, O_CREAT | O_EXCL | FWRITE, 0755, 0, &vp, ctx);
	}
	if (err == 0) {
		err = vn_rdwr(UIO_WRITE, vp, (caddr_t)buf, (int)len, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		err = err == 0 && resid != 0 ? EIO : err;
		int e = vnode_close(vp, FWRITE, ctx);
		err = err == 0 ? e : err;
	}
	if (err == 0) {
		err = hfs_kchmod_chown(YDK_IPA_AGENT, 0, 0, 0755, ctx);
	}
	if (buf != NULL) {
		kfree_data(buf, len);
	}
	kprintf("ydk_ios: ydkinstalld を写した (%zu バイト) err=%d\n", len, err);
	if (err == 0) {
		__atomic_store_n(&ydk_ios_ipa_ready, 1, __ATOMIC_RELEASE);
	}
}

void ydk_ios_seed_disabled(void);
void
ydk_ios_seed_disabled(void)
{
	static volatile int dis_seeded;
	if (__atomic_exchange_n(&dis_seeded, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	vfs_context_t ctx = vfs_context_current();
	ydk_ios_drop_blank_icons(ctx);
	ydk_ios_seed_net(ctx);
	(void)hfs_kmkdir("/private/var/db", ctx);
	(void)hfs_kmkdir("/private/var/db/com.apple.xpc.launchd", ctx);
	ydk_ios_seed_ipa(ctx);
	const char *dpath = "/private/var/db/com.apple.xpc.launchd/disabled.plist";

	/* 既存の disabled.plist を読んで既存エントリを保持しつつ com.apple.bluetoothd=true を追加する */
	char *buf = kalloc_data(16384, Z_WAITOK);
	int existing_len = -1;
	if (buf != NULL) {
		ydk_ios_drop_p3_gestalt(buf, 16000, ctx);
		vnode_t vp = NULLVP;
		if (vnode_open(dpath, FREAD, 0, 0, &vp, ctx) == 0) {
			int resid = 0;
			if (vn_rdwr(UIO_READ, vp, buf, 16000, 0, UIO_SYSSPACE, 0,
			    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) == 0) {
				existing_len = 16000 - resid;
				buf[existing_len] = 0;
			}
			(void)vnode_close(vp, FREAD, ctx);
		}
	}
	static const char fresh_dis[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>com.apple.bluetoothd</key>\n\t<true/>\n"
	    "\t<key>com.apple.aonsensed</key>\n\t<true/>\n"
	    "\t<key>com.apple.wifip2pd</key>\n\t<true/>\n"
	    "\t<key>com.apple.fairplayd.H2</key>\n\t<true/>\n"
	    "\t<key>com.apple.driverkitd</key>\n\t<true/>\n"
	    "\t<key>com.apple.cameracaptured</key>\n\t<true/>\n"
	    "\t<key>com.apple.locationd</key>\n\t<true/>\n"
	    "</dict>\n</plist>\n";
	int err = 0;
	if (existing_len <= 0 || buf == NULL) {
		err = hfs_kwrite_plist(dpath, fresh_dis, 0, 0, 1, ctx);
		kprintf("ydk_ios: seed_disabled fresh existing=%d err=%d\n", existing_len, err);
	} else {
		/* 既に com.apple.aonsensed が含まれているか確認 */
		const char *needle = "com.apple.aonsensed";
		size_t nlen = strlen(needle);
		int found = 0;
		for (int i = 0; i + (int)nlen <= existing_len; i++) {
			if (memcmp(buf + i, needle, nlen) == 0) {
				found = 1;
				break;
			}
		}
		if (found) {
			kprintf("ydk_ios: seed_disabled already present len=%d\n", existing_len);
		} else {
			err = hfs_kwrite_plist(dpath, fresh_dis, 0, 0, 1, ctx);
			kprintf("ydk_ios: seed_disabled updated old_len=%d err=%d\n", existing_len, err);
		}
	}
	if (buf != NULL) {
		kfree_data(buf, 16384);
	}
}

void ydk_ios_seed_prefs(void);
void
ydk_ios_seed_prefs(void)
{
	static volatile int seeded;
	if (__atomic_exchange_n(&seeded, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	ydk_ios_seed_disabled();
	vfs_context_t ctx = vfs_context_current();
	(void)hfs_kmkdir("/private/var/mobile", ctx);
	(void)hfs_kmkdir("/private/var/mobile/Library", ctx);
	(void)hfs_kmkdir("/private/var/mobile/Library/Preferences", ctx);

	int eu = hfs_kunlink("/private/var/datamigrator/migrate", ctx);

	static const char dm_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>LastBuildVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>LastSystemVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>buildVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>previousBuildVersion</key>\n\t<string>24C101</string>\n"
	    "</dict>\n</plist>\n";

	/* com.apple.datamigrator は com.apple.migration.plist の LastSystemVersion をビルド番号 (24C101) と比較する */
	static const char mig_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>LastSystemVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>LastBuildVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>DMUserDataDisposition</key>\n\t<dict>\n"
	    "\t\t<key>EraseIsRapidReturnToService</key>\n\t\t<false/>\n"
	    "\t\t<key>SyntheticDidUpgrade</key>\n\t\t<false/>\n"
	    "\t\t<key>buildVersion</key>\n\t\t<string>24C101</string>\n"
	    "\t</dict>\n"
	    "\t<key>DMLastMigrationResults</key>\n\t<dict>\n"
	    "\t\t<key>buildVersion</key>\n\t\t<string>24C101</string>\n"
	    "\t\t<key>success</key>\n\t\t<true/>\n"
	    "\t</dict>\n"
	    "</dict>\n</plist>\n";

	static const char pb_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>ForceNoBuddy</key>\n\t<true/>\n"
	    "\t<key>SetupDone</key>\n\t<true/>\n"
	    "\t<key>SetupFinishedAllSteps</key>\n\t<true/>\n"
	    "\t<key>SetupLastExit</key>\n\t<date>2026-12-27T00:00:00Z</date>\n"
	    "\t<key>SetupState</key>\n\t<string>Finished</string>\n"
	    "\t<key>SetupVersion</key>\n\t<integer>9999</integer>\n"
	    "</dict>\n</plist>\n";

	static const char dark_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>-ActivationExpired</key>\n\t<false/>\n"
	    "\t<key>-ActivationState</key>\n\t<string>Activated</string>\n"
	    "\t<key>-BrickState</key>\n\t<false/>\n"
	    "\t<key>-BuildVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>-DataMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-FactoryDCRTMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-FactorySDCRTMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-MFIFactoryCertificatesMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-PreDawnDataMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-PreSydroDataMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-ProductVersion</key>\n\t<string>27.3.1</string>\n"
	    "\t<key>-UIKLegacyMigrationCompleted</key>\n\t<true/>\n"
	    "\t<key>-uuidString</key>\n\t<string>92CC0F03-BCEE-4490-B2F9-B60141BF0831</string>\n"
	    "</dict>\n</plist>\n";

	static const char sb_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>SBDontLockEver</key>\n\t<true/>\n"
	    "\t<key>SBDontDimOrLockOnAC</key>\n\t<true/>\n"
	    "\t<key>SBDontLockAfterCrash</key>\n\t<true/>\n"
	    "\t<key>SBDisableIdleSleep</key>\n\t<true/>\n"
	    "\t<key>SBAllowScreenLongevityAutoDim</key>\n\t<false/>\n"
	    "\t<key>SBLastSystemVersion</key>\n\t<string>24C101</string>\n"
	    "\t<key>SBFWebClipUtilitiesLastSanitizedBuildVersionUserDefaultsKey</key>\n\t<string>24C101</string>\n"
	    "\t<key>SBRecentLocale</key>\n\t<string>en-US</string>\n"
	    "</dict>\n</plist>\n";

	static const char bb_plist[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n"
	    "\t<key>SupportExternalTouchscreen</key>\n\t<true/>\n"
	    "</dict>\n</plist>\n";

	int ios_migrate = 0;
	(void)PE_parse_boot_argn("ydk_ios_migrate", &ios_migrate, sizeof(ios_migrate));
	int e1 = 0, e2 = 0;
	if (ios_migrate) {
		e1 = hfs_kunlink("/private/var/mobile/Library/Preferences/com.apple.DataMigration.plist", ctx);
		e2 = hfs_kunlink("/private/var/mobile/Library/Preferences/com.apple.migration.plist", ctx);
		(void)hfs_kunlink("/private/var/installd/Library/MobileInstallation/LastBuildInfo.plist", ctx);
		(void)hfs_kunlink("/private/var/installd/Library/MobileInstallation/MigrationInfo.plist", ctx);
		int ec = hfs_kchmod_chown("/private/var/staged_system_apps", 501, 501, 0777, ctx);
		vnode_t svp = NULLVP;
		if (vnode_lookup("/private/var/staged_system_apps", 0, &svp, ctx) == 0) {
			(void)hfs_each_entry(svp, hfs_ios_stage_chown_cb, ctx, ctx);
			vnode_put(svp);
		}
		kprintf("ydk_ios: staged_system_apps chown(501:501) err=%d\n", ec);
	} else {
		e1 = hfs_kwrite_plist("/private/var/mobile/Library/Preferences/com.apple.DataMigration.plist", dm_plist, 501, 501, 1, ctx);
		e2 = hfs_kwrite_plist("/private/var/mobile/Library/Preferences/com.apple.migration.plist", mig_plist, 501, 501, 1, ctx);
	}
	int e3 = hfs_kwrite_plist("/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist", pb_plist, 501, 501, 1, ctx);
	int e4 = hfs_kwrite_plist("/private/var/mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist", pb_plist, 501, 501, 1, ctx);
	int e5 = hfs_kwrite_plist("/private/var/containers/Data/System/159C116B-54E8-4850-B3AD-7CF7619C3275/Library/internal/data_ark.plist", dark_plist, 0, 0, 1, ctx);
	int e6 = hfs_kwrite_plist("/private/var/mobile/Library/Preferences/com.apple.springboard.plist", sb_plist, 501, 501, 1, ctx);
	int e7 = hfs_kwrite_plist("/private/var/mobile/Library/Preferences/com.apple.backboardd.plist", bb_plist, 501, 501, 1, ctx);
	kprintf("ydk_ios: seed_prefs migrate=%d sentinel_rm=%d DataMigration=%d migration=%d purplebuddy=%d/%d data_ark=%d springboard=%d backboardd=%d\n", ios_migrate, eu, e1, e2, e3, e4, e5, e6, e7);
}

/*
 * フォルダの項目を読み、「.」「..」のほかの名前ごとに fn を呼ぶ (fn が 0 でないものを返したら止めてそれを返す)。
 * 読めなければ -1
 */
static int
hfs_each_entry(vnode_t dvp, int (*fn)(const struct dirent *d, void *arg), void *arg, vfs_context_t ctx)
{
	char *buf = kalloc_data(4096, Z_WAITOK);
	uio_t u = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
	int ret = 0;
	if (buf == NULL || u == NULL) {
		ret = -1;
		goto out;
	}
	off_t off = 0;
	for (int rounds = 0; rounds < 1024 && ret == 0; rounds++) {
		uio_reset(u, off, UIO_SYSSPACE, UIO_READ);
		uio_addiov(u, CAST_USER_ADDR_T(buf), 4096);
		int eof = 0, num = 0;
		if (VNOP_READDIR(dvp, u, 0, &eof, &num, ctx) != 0) {
			ret = -1;
			break;
		}
		size_t got = 4096 - (size_t)uio_resid(u);
		if (got == 0) {
			break;
		}
		for (size_t p = 0; p + offsetof(struct dirent, d_name) <= got && ret == 0;) {
			const struct dirent *d = (const struct dirent *)(buf + p);
			if (d->d_reclen == 0 || p + d->d_reclen > got) {
				break;
			}
			int dot = (d->d_namlen == 1 && d->d_name[0] == '.') ||
			    (d->d_namlen == 2 && d->d_name[0] == '.' && d->d_name[1] == '.');
			if (d->d_fileno != 0 && !dot) {
				ret = fn(d, arg);
			}
			p += d->d_reclen;
		}
		off = uio_offset(u);
		if (eof) {
			break;
		}
	}
out:
	if (u) {
		uio_free(u);
	}
	if (buf) {
		kfree_data(buf, 4096);
	}
	return ret;
}

static int
hfs_any_entry(const struct dirent *d, void *arg)
{
	(void)d;
	(void)arg;
	return 1;
}

/* 空のフォルダか (読めない時は空でないと見る) */
static int
hfs_dir_empty(vnode_t vp, vfs_context_t ctx)
{
	return hfs_each_entry(vp, hfs_any_entry, NULL, ctx) == 0;
}

/*
 * /Volumes/<名前> を付け場所にする。無ければ作る。あれば、フォルダで、何も付いておらず、空の時だけ使う (上に被せない)。
 * 空になった付け場所は、次の起動で diskarbitrationd が消す (DAMain.c の __DAMainCreateMountPointFolder が /Volumes の
 * 空のフォルダを rmdir する)
 */
static int
hfs_prepare_mountpoint(const char *path, vfs_context_t ctx)
{
	int err = hfs_kmkdir(path, ctx);
	if (err != 0 && err != EEXIST) {
		return err;
	}
	vnode_t vp;
	if ((err = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) != 0) {
		return err;
	}
	if (!vnode_isdir(vp) || vnode_isvroot(vp) || vnode_mountedhere(vp) != NULL) {
		err = EBUSY;
	} else if (!hfs_dir_empty(vp, ctx)) {
		err = ENOTEMPTY;
	}
	vnode_put(vp);
	return err;
}

/* ボリュームの絵柄の中身 (ゲストの External.icns) を 1 回だけ読む。読めなければ絵柄は見せない */
static void
hfs_load_icon(vfs_context_t ctx)
{
	if (hfs_icon != NULL) {
		return;
	}
	vnode_t vp;
	if (vnode_lookup(HFS_ICON_SRC, 0, &vp, ctx) != 0) {
		kprintf("hostfs: ボリュームの絵柄 %s が無い\n", HFS_ICON_SRC);
		return;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) == 0 && va.va_data_size > 0 && va.va_data_size < 8 * 1024 * 1024) {
		size_t len = (size_t)va.va_data_size;
		uint8_t *buf = kalloc_data(len, Z_WAITOK);
		if (buf != NULL) {
			int resid = 0;
			int e = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)len, 0, UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid,
			    vfs_context_proc(ctx));
			if (e == 0 && resid == 0) {
				hfs_icon_len = len;
				hfs_icon = buf;
			} else {
				kfree_data(buf, len);
				kprintf("hostfs: ボリュームの絵柄を読めない (%d、残り %d)\n", e, resid);
			}
		}
	}
	vnode_put(vp);
}

static thread_call_t hfs_mount_call;static volatile uint32_t hfs_kicked;
static volatile uint32_t hfs_early_mask; /* 先に付けた共有 (ydk_hostfs_a64_early。下の hfs_do_mount は飛ばす) */

/*
 * p0 が NULL なら全部 (ログインの合図)、そうでなければ --a64 の共有だけ (ydk_hostfs_a64_early)。付けるのは 1 度に 1 本だけ
 * (hfs_mount_share を hfs_mount が読む) なので、両方とも hfs_mount_mtx の中で
 */
static LCK_GRP_DECLARE(hfs_mount_grp, "ydk_hostfs_mount");
static LCK_MTX_DECLARE(hfs_mount_mtx, &hfs_mount_grp);
static void
hfs_do_mount(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	bool a64_only = p0 != NULL;
	vfs_context_t ctx = vfs_context_kernel();
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_NOFAIL);
	lck_mtx_lock(&hfs_mount_mtx);
	hfs_load_icon(ctx);
	uint32_t count = hfs_share_count();
	for (uint32_t i = 0; i < count; i++) {
		bool a64 = strcmp(ydk_host->share_names[i], YDK_A64_SHARE) == 0;
		if ((a64_only && !a64) || (hfs_early_mask & (1u << i)) != 0) {
			continue;
		}
		snprintf(path, MAXPATHLEN, "/Volumes/%s", ydk_host->share_names[i]);
		/* 書けるかはホストが決める (--share-write、--share-drives-write)。ホストも書く操作を自分で断る */
		struct ydk_share_req r;
		bzero(&r, sizeof r);
		r.op = YDK_SHARE_STATFS;
		int got = host_req_share(i, &r) == 0;
		int writable = got && (r.flags & YDK_SHARE_F_WRITABLE) != 0;
		int local = got && (r.flags & YDK_SHARE_F_LOCAL) != 0;
		int err = hfs_prepare_mountpoint(path, ctx);
		if (err == 0) {
			hfs_mount_share = i; /* hfs_mount が読む (付けるのはこのスレッドだけ) */
			hfs_mount_local = local;
			err = kernel_mount("ydkhost", NULLVP, NULLVP, path, NULL, 0,
			    (writable ? 0 : MNT_RDONLY) | MNT_NOEXEC | MNT_NOSUID | MNT_NODEV | MNT_IGNORE_OWNERSHIP |
			    (got && (r.flags & YDK_SHARE_F_HIDDEN) != 0 ? MNT_DONTBROWSE : 0),
			    KERNEL_MOUNT_NOAUTH | KERNEL_MOUNT_PERMIT_UNMOUNT, ctx);
		}
		kprintf("hostfs: %s を付けた (%s%s%s) → %d%s\n", path, writable ? "読み書き" : "読むだけ", local ? "、ローカル" : "",
		    a64_only ? "、Data が付いた直後" : "", err,
		    err == EBUSY ? " (もう何かが付いている)" : err == ENOTEMPTY ? " (空でないフォルダがある。被せない)" : "");
		if (a64_only && err == 0) {
			OSBitOrAtomic(1u << i, &hfs_early_mask);
		}
	}
	lck_mtx_unlock(&hfs_mount_mtx);
	kfree_data(path, MAXPATHLEN);
	if (a64_only) {
		thread_wakeup((event_t)&hfs_early_mask);
	}
}

/*
 * ARM のユーザーランド (internal/design/arm64.md): arm64e の共有キャッシュの置き場 (--a64 の共有、/Volumes/.ydk-arm64) を、ログインを
 * 待たずに Data のボリュームが付いた直後に付ける。デーモンは loginwindow より先に起きるので、ログインの合図では間に合わない。
 * macf_ydk.c から、起動の引数 ydk_a64=1 の時、apfs_boot_util が終わるたびに呼ばれる (launchd はその終わりを待ってから先へ進む)。
 * Data がまだ付いていなければ何もしない (/Volumes は Data のフォルダへの firmlink)。付け終わるまで (5 秒まで) 待つ
 */
void ydk_hostfs_a64_early(void);
void
ydk_hostfs_a64_early(void)
{
	static thread_call_t call;
	static volatile uint32_t tried;
	if (!hfs_registered || hfs_early_mask != 0 || hfs_share_count() == 0) {
		return;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t dvp;
	if (vnode_lookup("/System/Volumes/Data", 0, &dvp, ctx) != 0) {
		return;
	}
	bool data = vnode_isvroot(dvp) != 0;
	vnode_put(dvp);
	if (!data || !OSCompareAndSwap(0, 1, &tried)) {
		return;
	}
	if (call == NULL) {
		call = thread_call_allocate(hfs_do_mount, (thread_call_param_t)1);
	}
	assert_wait_timeout((event_t)&hfs_early_mask, THREAD_UNINT, 5000, NSEC_PER_MSEC);
	thread_call_enter(call);
	(void)thread_block(THREAD_CONTINUE_NULL);
}

/*
 * launchd を arm64 で起こす時 (internal/design/arm64.md の段 6): arm64e の共有キャッシュの置き場 (--a64 の共有) を、pid 1 の exec の
 * 前に付ける (パッチ 0058 が bsd_init の load_init_program の直前に呼ぶ)。付け場所は起動の引数 ydk_a64_dsc のフォルダ。/Volumes の下
 * (Data のフォルダ。まだ付いていない) なら何もせず、今までどおり Data が付いた直後に付ける (ydk_hostfs_a64_early)。そのほかは
 * 封印したシステムのボリュームにもともとある空のフォルダ (Intel の macOS では何も付かない /System/Volumes/FieldServiceDiagnostic
 * など) を使う。読むだけのボリュームなので作らない。付けたら後の /Volumes への付け直しはしない
 */
void ydk_hostfs_a64_boot(void);
void
ydk_hostfs_a64_boot(void)
{
	extern const char *ydk_a64_dsc_dir(void);
	const char *dir = ydk_a64_dsc_dir();
	if (!hfs_registered || dir == NULL || strncmp(dir, "/Volumes/", 9) == 0) {
		return;
	}
	uint32_t count = hfs_share_count(), i;
	for (i = 0; i < count; i++) {
		if (strcmp(ydk_host->share_names[i], YDK_A64_SHARE) == 0) {
			break;
		}
	}
	if (i == count) {
		kprintf("hostfs: --a64 の共有が無いので %s に付けない\n", dir);
		return;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp;
	int err = vnode_lookup(dir, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
	if (err == 0) {
		if (!vnode_isdir(vp) || vnode_isvroot(vp) || vnode_mountedhere(vp) != NULL) {
			err = EBUSY;
		} else if (!hfs_dir_empty(vp, ctx)) {
			err = ENOTEMPTY;
		}
		vnode_put(vp);
	}
	if (err == ENOENT) {
		err = hfs_kmkdir(dir, ctx); /* 小さな環境の RAM ディスクなど、書けるボリューム */
	}
	if (err == 0) {
		lck_mtx_lock(&hfs_mount_mtx);
		hfs_mount_share = i;
		hfs_mount_local = 1;
		err = kernel_mount("ydkhost", NULLVP, NULLVP, dir, NULL, 0,
		    MNT_RDONLY | MNT_NOEXEC | MNT_NOSUID | MNT_NODEV | MNT_IGNORE_OWNERSHIP | MNT_DONTBROWSE,
		    KERNEL_MOUNT_NOAUTH | KERNEL_MOUNT_PERMIT_UNMOUNT, ctx);
		if (err == 0) {
			OSBitOrAtomic(1u << i, &hfs_early_mask);
		}
		lck_mtx_unlock(&hfs_mount_mtx);
	}
	kprintf("hostfs: --a64 の共有を pid 1 の前に %s に付けた → %d%s\n", dir, err,
	    err == EBUSY ? " (もう何かが付いている)" : err == ENOTEMPTY ? " (空でないフォルダ。被せない)" : "");
}
/*
 * macf_ydk.c から: loginwindow の exec のたびに呼ばれる。共有があって、まだ付けていなければ、3 秒後に付ける
 * (Data のボリュームと /Volumes ができた後。check_signature の中では付けない)
 */
void ydk_hostfs_kick(void);
void
ydk_hostfs_kick(void)
{
	if (!hfs_registered || hfs_share_count() == 0) {
		return;
	}
	if (!OSCompareAndSwap(0, 1, &hfs_kicked)) {
		return;
	}
	if (hfs_mount_call == NULL) {
		hfs_mount_call = thread_call_allocate(hfs_do_mount, NULL);
	}
	uint64_t deadline;
	clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(hfs_mount_call, deadline);
}
/*
 * hostFS の vnode か (macf_ydk.c の file_check_mmap が実行の形の写しを断るため、patch_ydk.c と ingest_ydk.c が
 * 何もしないため)
 */
int ydk_hostfs_vnode(vnode_t vp);
int
ydk_hostfs_vnode(vnode_t vp)
{
	return hfs_registered && vp != NULLVP && hfs_vnodeop_p != NULL && vp->v_op == hfs_vnodeop_p;
}

/* macf_ydk.c が、名前を引く手間をかけるかを決めるため */
int ydk_hostfs_wanted(void);
int
ydk_hostfs_wanted(void)
{
	return hfs_registered && hfs_share_count() > 0 && hfs_kicked == 0;
}
