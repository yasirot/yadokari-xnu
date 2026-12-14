/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: メモリの中のファイルシステム (ramfs)。ルートにする (internal/design/x1-plan.md の「busybox までの道筋」)。
 *
 * XNU 自身にはディスクのファイルシステムが無く (HFS や APFS は kext)、kext も読まない。そこで RAM ディスク
 * (ydkd-xnu --ramdisk) の中身をここに広げてルートにする:
 * - RAM ディスクが cpio (newc、"070701") なら、その木 (ディレクトリ、ファイル、シンボリックリンク) を広げる
 * - そうでなければ (1 つの実行ファイル) /sbin/launchd として置く (それまでの mockfs と同じ形)
 * - /dev は必ず作る (bsd_init が devfs をそこに置く)
 * 中身はカーネルのメモリに写し、書き込み、作る、消す、名前を変える、ディレクトリ、シンボリックリンクができる
 * (Linux の tmpfs に近い)。ハードリンクとデバイスのファイルは作れない。
 *
 * 登録: patches/xnu/0005 が bsd_init の vfsinit の直後に ydk_vfs_register を呼ぶ (vfs_fsadd は静的な表の後ろに
 * 足すので、root を選ぶ vfs_mountroot より前、かつ vfsinit の後に要る)。kext と同じ KPI (vnode.h、mount.h) で書く。
 *
 * 錠は全体で 1 つ (rfs_mtx)。vnode を得る・作る (vnode_getwithvid、vnode_create) 間と、ユーザーのメモリとの写し
 * (uiomove) の間は錠を外す (どちらもページインなどでこのファイルシステムに戻りうる)。ノードは、消されて (RN_DEAD)
 * vnode も無くなったときに解放する。
 *
 * mmap とページ: ページイン/アウトは UPL を写してノードの中身と行き来する。write はノードの中身を書き、UBC の
 * その範囲を捨てる (次のページインで新しい中身を読む)。mmap で書いた (まだページアウトしていない) 中身は read
 * から見えない (今は合わせない)。
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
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
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/memory_object_types.h>
#include <ydk_xnu/host.h>

#define VOPFUNC int (*)(void *)

extern const struct ydk_host_ops *ydk_host;
extern int vn_default_error(void);
extern vm_offset_t ml_static_ptovirt(vm_offset_t paddr);
extern uint64_t max_mem;

#define RN_CREATING 0x1 /* vnode を作っている */
#define RN_WANT     0x2 /* 作り終わりを待つ者がいる */
#define RN_DEAD     0x4 /* 消された (親から外した) */

struct rfs_mount;

/* 拡張属性 (xattr)。メモリの中に持つ (ENOTSUP を返すと XNU は AppleDouble の ._ ファイルに回り、doubleagentd を呼ぶ) */
struct rxattr {
	struct rxattr *next;
	char *name;
	size_t namelen;
	uint8_t *data;
	size_t len;
};

struct rnode {
	struct rnode *parent;   /* ルートは NULL */
	struct rnode *next;     /* 同じディレクトリの次 */
	struct rnode *children; /* ディレクトリの中身 */
	char *name;
	size_t namelen;
	enum vtype type;        /* VDIR、VREG、VLNK、VSOCK */
	uint32_t mode;          /* 許可のビット (07777) */
	uint32_t uid, gid, bsdflags;
	uint64_t ino;
	struct timespec atime, mtime, ctime, btime;
	uint8_t *data;          /* ファイルの中身、またはシンボリックリンクの先 */
	size_t size, cap;
	uint32_t host;          /* ホストのファイル (host ops の hfiles) の番号 + 1。0 なら中身は data。書けない */
	struct rxattr *xattrs;
	vnode_t vp;
	uint32_t state;
	struct rfs_mount *rm;
};

struct rfs_mount {
	mount_t mp;
	struct rnode *root;
	uint64_t next_ino;
	uint64_t nnodes;
	uint64_t bytes;
};

static lck_grp_t *rfs_lck_grp;
static lck_mtx_t *rfs_mtx;
static vfstable_t rfs_vfstable, rfs_tmpfs_vfstable;
int(**rfs_vnodeop_p)(void *);

#define RFS_RETRY (-1) /* 探し直す (vnode が回収の途中だった、または作り終わりを待った) */
#define RFS_BOUNCE 16384

/* ---- ノード ---- */

static struct rnode *
rnode_alloc(struct rfs_mount *rm, enum vtype type, uint32_t mode, uint32_t uid, uint32_t gid)
{
	struct rnode *n = kalloc_type(struct rnode, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	struct timespec now;
	nanotime(&now);
	n->type = type;
	n->mode = mode & 07777;
	n->uid = uid;
	n->gid = gid;
	n->atime = n->mtime = n->ctime = n->btime = now;
	n->rm = rm;
	n->ino = ++rm->next_ino;
	rm->nnodes++;
	return n;
}

static void
rnode_setname(struct rnode *n, const char *name, size_t len)
{
	n->name = kalloc_data(len + 1, Z_WAITOK | Z_NOFAIL);
	memcpy(n->name, name, len);
	n->name[len] = 0;
	n->namelen = len;
}

static void
rxattr_free(struct rxattr *x)
{
	kfree_data(x->name, x->namelen + 1);
	if (x->data) {
		kfree_data(x->data, x->len);
	}
	kfree_type(struct rxattr, x);
}

static void
rnode_free(struct rnode *n)
{
	while (n->xattrs) {
		struct rxattr *x = n->xattrs;
		n->xattrs = x->next;
		rxattr_free(x);
	}
	if (n->data) {
		kfree_data(n->data, n->cap);
		n->rm->bytes -= n->cap;
	}
	if (n->name) {
		kfree_data(n->name, n->namelen + 1);
	}
	n->rm->nnodes--;
	kfree_type(struct rnode, n);
}

/* 中身の置き場を len バイト以上にする (錠を持って呼ぶ。増やした分は 0) */
static int
rnode_reserve(struct rnode *n, size_t len)
{
	if (len <= n->cap) {
		return 0;
	}
	size_t cap = n->cap ? n->cap : 256;
	while (cap < len) {
		if (cap > ((size_t)1 << 40)) {
			return EFBIG;
		}
		cap *= 2;
	}
	uint8_t *d = kalloc_data(cap, Z_WAITOK | Z_ZERO);
	if (d == NULL) {
		return ENOSPC;
	}
	if (n->data) {
		memcpy(d, n->data, n->size);
		kfree_data(n->data, n->cap);
		n->rm->bytes -= n->cap;
	}
	n->data = d;
	n->cap = cap;
	n->rm->bytes += cap;
	return 0;
}

static struct rnode *
child_find(struct rnode *dn, const char *name, size_t len)
{
	for (struct rnode *c = dn->children; c; c = c->next) {
		if (c->namelen == len && memcmp(c->name, name, len) == 0) {
			return c;
		}
	}
	return NULL;
}

static void
child_link(struct rnode *dn, struct rnode *n)
{
	/* 末尾に足す (readdir が作った順に出す) */
	struct rnode **pp = &dn->children;
	while (*pp) {
		pp = &(*pp)->next;
	}
	n->next = NULL;
	*pp = n;
	n->parent = dn;
}

static void
child_unlink(struct rnode *dn, struct rnode *n)
{
	for (struct rnode **pp = &dn->children; *pp; pp = &(*pp)->next) {
		if (*pp == n) {
			*pp = n->next;
			break;
		}
	}
	n->next = NULL;
	n->parent = NULL;
}

static void
touch_dir(struct rnode *dn)
{
	struct timespec now;
	nanotime(&now);
	dn->mtime = dn->ctime = now;
}

static uint32_t
rnode_nlink(struct rnode *n)
{
	if (n->type != VDIR) {
		return (n->state & RN_DEAD) ? 0 : 1;
	}
	uint32_t k = 2;
	for (struct rnode *c = n->children; c; c = c->next) {
		if (c->type == VDIR) {
			k++;
		}
	}
	return k;
}

/*
 * ノードの vnode を iocount 付きで得る (無ければ作る)。rfs_mtx を持って呼び、必ず外して戻る。RFS_RETRY なら、
 * ノードがもう無いかもしれないので、親から探し直す。dvp と cnp は作るときの親と名前 (F_GETPATH が使う)
 */
static int
rnode_getvp_locked(struct rnode *n, vnode_t dvp, struct componentname *cnp, vnode_t *vpp)
{
	if (n->vp) {
		vnode_t vp = n->vp;
		uint32_t vid = vnode_vid(vp);
		lck_mtx_unlock(rfs_mtx);
		if (vnode_getwithvid(vp, vid) == 0) {
			*vpp = vp;
			return 0;
		}
		return RFS_RETRY;
	}
	if (n->state & RN_CREATING) {
		n->state |= RN_WANT;
		msleep(n, rfs_mtx, PINOD | PDROP, "ramfsvn", NULL);
		return RFS_RETRY;
	}
	n->state |= RN_CREATING;
	int isroot = (n->parent == NULL && n == n->rm->root);
	struct vnode_fsparam p = {
		.vnfs_mp = n->rm->mp,
		.vnfs_vtype = n->type,
		.vnfs_str = "ramfs",
		.vnfs_dvp = isroot ? NULLVP : dvp,
		.vnfs_fsnode = n,
		.vnfs_vops = rfs_vnodeop_p,
		.vnfs_markroot = isroot,
		.vnfs_marksystem = 0,
		.vnfs_rdev = 0,
		.vnfs_filesize = (off_t)n->size,
		.vnfs_cnp = isroot ? NULL : cnp,
		.vnfs_flags = VNFS_NOCACHE | VNFS_CANTCACHE,
	};
	lck_mtx_unlock(rfs_mtx);
	vnode_t vp = NULLVP;
	int err = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &p, &vp);
	lck_mtx_lock(rfs_mtx);
	n->state &= ~RN_CREATING;
	if (err == 0) {
		n->vp = vp;
	}
	if (n->state & RN_WANT) {
		n->state &= ~RN_WANT;
		wakeup(n);
	}
	if (err != 0 && (n->state & RN_DEAD)) {
		rnode_free(n);
	}
	lck_mtx_unlock(rfs_mtx);
	if (err == 0) {
		*vpp = vp;
	}
	return err;
}

/* ---- RAM ディスクから木を作る ---- */

static struct rnode *
tree_add(struct rfs_mount *rm, const char *path, enum vtype type, uint32_t mode, uint32_t uid, uint32_t gid,
    uint32_t mtime, const uint8_t *data, size_t size)
{
	while (*path == '/' || (path[0] == '.' && path[1] == '/')) {
		path += (*path == '/') ? 1 : 2;
	}
	struct rnode *dn = rm->root;
	if (*path == 0 || strcmp(path, ".") == 0) {
		if (type == VDIR) {
			dn->mode = mode & 07777;
			dn->uid = uid;
			dn->gid = gid;
		}
		return dn;
	}
	for (;;) {
		const char *slash = strchr(path, '/');
		size_t len = slash ? (size_t)(slash - path) : strlen(path);
		int last = (slash == NULL || slash[1] == 0);
		if (len == 0 || (len == 1 && path[0] == '.')) {
			if (last) {
				return dn;
			}
			path = slash + 1;
			continue;
		}
		if (len > MAXNAMLEN) {
			return NULL;
		}
		struct rnode *c = child_find(dn, path, len);
		if (!last) {
			if (c == NULL) {
				c = rnode_alloc(rm, VDIR, 0755, 0, 0);
				rnode_setname(c, path, len);
				child_link(dn, c);
			} else if (c->type != VDIR) {
				return NULL;
			}
			dn = c;
			path = slash + 1;
			continue;
		}
		if (c != NULL) {
			if (c->type == VDIR && type == VDIR) {
				c->mode = mode & 07777;
				c->uid = uid;
				c->gid = gid;
				return c;
			}
			return NULL; /* 同じ名前が 2 度 (ハードリンクなど) */
		}
		c = rnode_alloc(rm, type, mode, uid, gid);
		rnode_setname(c, path, len);
		if (size) {
			if (rnode_reserve(c, size) != 0) {
				rnode_free(c);
				return NULL;
			}
			memcpy(c->data, data, size);
			c->size = size;
		}
		if (mtime) {
			c->mtime.tv_sec = mtime;
			c->mtime.tv_nsec = 0;
			c->ctime = c->btime = c->atime = c->mtime;
		}
		child_link(dn, c);
		return c;
	}
}

static uint32_t
hex8(const uint8_t *s)
{
	uint32_t v = 0;
	for (int i = 0; i < 8; i++) {
		uint8_t ch = s[i];
		v <<= 4;
		if (ch >= '0' && ch <= '9') {
			v |= ch - '0';
		} else if (ch >= 'a' && ch <= 'f') {
			v |= ch - 'a' + 10;
		} else if (ch >= 'A' && ch <= 'F') {
			v |= ch - 'A' + 10;
		}
	}
	return v;
}

#define ALIGN4(x) (((x) + 3) & ~(size_t)3)

/* cpio (newc) を広げる。広げたファイルの数、壊れていれば -1 */
static int
load_cpio(struct rfs_mount *rm, const uint8_t *p, size_t len)
{
	size_t off = 0;
	int count = 0;
	char name[MAXPATHLEN];
	while (off + 110 <= len) {
		if (memcmp(p + off, "070701", 6) != 0 && memcmp(p + off, "070702", 6) != 0) {
			return -1;
		}
		uint32_t mode = hex8(p + off + 14), uid = hex8(p + off + 22), gid = hex8(p + off + 30);
		uint32_t mtime = hex8(p + off + 46), fsize = hex8(p + off + 54), namesize = hex8(p + off + 94);
		if (namesize == 0 || namesize > sizeof name || off + 110 + namesize > len) {
			return -1;
		}
		memcpy(name, p + off + 110, namesize);
		name[namesize - 1] = 0;
		size_t doff = ALIGN4(off + 110 + namesize);
		if (strcmp(name, "TRAILER!!!") == 0) {
			break;
		}
		if (doff + fsize > len) {
			return -1;
		}
		enum vtype type = VNON;
		switch (mode & S_IFMT) {
		case S_IFDIR:
			type = VDIR;
			break;
		case S_IFREG:
			type = VREG;
			break;
		case S_IFLNK:
			type = VLNK;
			break;
		default:
			break; /* デバイスや FIFO は置かない (/dev は devfs) */
		}
		if (type != VNON) {
			if (tree_add(rm, name, type, mode, uid, gid, mtime, p + doff, type == VDIR ? 0 : fsize) == NULL) {
				printf("ramfs: %s を置けない\n", name);
			} else {
				count++;
			}
		}
		off = ALIGN4(doff + fsize);
	}
	return count;
}

static void
load_ramdisk(struct rfs_mount *rm)
{
	uint64_t pa = ydk_host->ramdisk_pa, size = ydk_host->ramdisk_size;
	if (size == 0) {
		printf("ramfs: RAM ディスクが無い (空のルート)\n");
	} else {
		const uint8_t *p = (const uint8_t *)ml_static_ptovirt((vm_offset_t)pa);
		if (size >= 6 && memcmp(p, "07070", 5) == 0) {
			int n = load_cpio(rm, p, (size_t)size);
			if (n < 0) {
				printf("ramfs: RAM ディスクの cpio が壊れている\n");
			} else {
				printf("ramfs: RAM ディスクの cpio から %d 個を置いた\n", n);
			}
		} else {
			tree_add(rm, "sbin/launchd", VREG, 0755, 0, 0, 0, p, (size_t)size);
			printf("ramfs: RAM ディスク (%llu バイト) を /sbin/launchd に置いた\n", (unsigned long long)size);
		}
	}
	/* ホストのファイル (共有キャッシュなど。中身は読むときにホストから) */
	uint32_t nh = 0;
	for (uint32_t i = 0; i < ydk_host->nhfiles; i++) {
		const struct ydk_hfile *h = &ydk_host->hfiles[i];
		struct rnode *c = tree_add(rm, h->path, VREG, h->mode, 0, 0, (uint32_t)h->mtime, NULL, 0);
		if (c == NULL || c->size != 0 || c->data != NULL) {
			printf("ramfs: ホストのファイル %s を置けない\n", h->path);
			continue;
		}
		c->host = i + 1;
		c->size = (size_t)h->size;
		/*
		 * Mac のシステムから写したもの (共有キャッシュなど)。本物の Mac では SIP で守られ SF_RESTRICTED が付いている。
		 * SIP が有効なとき、XNU は共有キャッシュにこの印を求める (vm_unix.c の shared_region_map_and_slide_setup)
		 */
		c->bsdflags = SF_RESTRICTED;
		nh++;
	}
	if (nh) {
		printf("ramfs: ホストのファイルを %u 個置いた\n", nh);
	}
	tree_add(rm, "dev", VDIR, 0755, 0, 0, 0, NULL, 0);
}

static void
tree_free(struct rnode *n)
{
	struct rnode *c = n->children;
	while (c) {
		struct rnode *next = c->next;
		tree_free(c);
		c = next;
	}
	rnode_free(n);
}

/* ---- VFS ---- */

static int
rfs_mount(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
	(void)devvp;
	(void)data;
	(void)ctx;
	if (vfs_isupdate(mp)) {
		return 0;
	}
	/*
	 * ルートは RAM ディスク (--ramdisk) があるときだけ。無ければ断り、vfs_mountroot が次のファイルシステムを試す
	 * (--disk のディスクのイメージの HFS+ など。ramfs は vfsinit の直後に登録するので、kext の hfs より先に試される)
	 */
	if ((vfs_flags(mp) & MNT_ROOTFS) && ydk_host->ramdisk_size == 0) {
		return ENODEV;
	}
	struct rfs_mount *rm = kalloc_type(struct rfs_mount, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	rm->mp = mp;
	rm->root = rnode_alloc(rm, VDIR, 0755, 0, 0);
	if (vfs_flags(mp) & MNT_ROOTFS) {
		load_ramdisk(rm);
		/* ルートは読み込み専用で付く (macOS では launchd が後で書けるようにする)。ここは最初から書ける */
		vfs_clearflags(mp, MNT_RDONLY);
	}
	vfs_setfsprivate(mp, rm);
	vfs_getnewfsid(mp);
	vfs_setlocklocal(mp); /* flock と fcntl の錠は VFS が持つ */
	return 0;
}

static int
rfs_start(mount_t mp, int flags, vfs_context_t ctx)
{
	(void)mp;
	(void)flags;
	(void)ctx;
	return 0;
}

static int
rfs_unmount(mount_t mp, int mntflags, vfs_context_t ctx)
{
	(void)ctx;
	struct rfs_mount *rm = vfs_fsprivate(mp);
	int err = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);
	if (err) {
		return err;
	}
	vfs_setfsprivate(mp, NULL);
	tree_free(rm->root);
	kfree_type(struct rfs_mount, rm);
	return 0;
}

static int
rfs_root(mount_t mp, vnode_t *vpp, vfs_context_t ctx)
{
	(void)ctx;
	struct rfs_mount *rm = vfs_fsprivate(mp);
	for (;;) {
		lck_mtx_lock(rfs_mtx);
		int err = rnode_getvp_locked(rm->root, NULLVP, NULL, vpp);
		if (err != RFS_RETRY) {
			return err;
		}
	}
}

static int
rfs_vfs_getattr(mount_t mp, struct vfs_attr *fsap, vfs_context_t ctx)
{
	(void)ctx;
	struct rfs_mount *rm = vfs_fsprivate(mp);
	uint64_t used = (rm->bytes + PAGE_SIZE - 1) / PAGE_SIZE;
	uint64_t total = (max_mem / 2) / PAGE_SIZE;
	if (total < used) {
		total = used;
	}
	VFSATTR_RETURN(fsap, f_objcount, rm->nnodes);
	VFSATTR_RETURN(fsap, f_maxobjcount, rm->nnodes + (total - used));
	VFSATTR_RETURN(fsap, f_bsize, PAGE_SIZE);
	VFSATTR_RETURN(fsap, f_iosize, PAGE_SIZE);
	VFSATTR_RETURN(fsap, f_blocks, total);
	VFSATTR_RETURN(fsap, f_bfree, total - used);
	VFSATTR_RETURN(fsap, f_bavail, total - used);
	VFSATTR_RETURN(fsap, f_bused, used);
	VFSATTR_RETURN(fsap, f_files, rm->nnodes + (total - used));
	VFSATTR_RETURN(fsap, f_ffree, total - used);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *c = &fsap->f_capabilities;
		uint32_t fmt = VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE;
		uint32_t intf = VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_ATTR;
		c->capabilities[VOL_CAPABILITIES_FORMAT] = fmt;
		c->valid[VOL_CAPABILITIES_FORMAT] = fmt | VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_PERSISTENTOBJECTIDS |
		    VOL_CAP_FMT_JOURNAL | VOL_CAP_FMT_SPARSE_FILES;
		c->capabilities[VOL_CAPABILITIES_INTERFACES] = intf;
		c->valid[VOL_CAPABILITIES_INTERFACES] = intf;
		c->capabilities[VOL_CAPABILITIES_RESERVED1] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED1] = 0;
		c->capabilities[VOL_CAPABILITIES_RESERVED2] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED2] = 0;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	return 0;
}

static int
rfs_sync(mount_t mp, int waitfor, vfs_context_t ctx)
{
	(void)mp;
	(void)waitfor;
	(void)ctx;
	return 0;
}

static int
rfs_vget(mount_t mp, ino64_t ino, vnode_t *vpp, vfs_context_t ctx)
{
	(void)mp;
	(void)ino;
	(void)vpp;
	(void)ctx;
	return ENOTSUP;
}

static int
rfs_init(struct vfsconf *vfsp)
{
	(void)vfsp;
	return 0;
}

static struct vfsops rfs_vfsops = {
	.vfs_mount = rfs_mount,
	.vfs_start = rfs_start,
	.vfs_unmount = rfs_unmount,
	.vfs_root = rfs_root,
	.vfs_getattr = rfs_vfs_getattr,
	.vfs_sync = rfs_sync,
	.vfs_vget = rfs_vget,
	.vfs_init = rfs_init,
};

/* ---- vnode の操作 ---- */

static int
rfs_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct rnode *dn = vnode_fsnode(dvp);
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
	int dotdot = (cnp->cn_flags & ISDOTDOT) != 0;
	for (;;) {
		lck_mtx_lock(rfs_mtx);
		if (dn->state & RN_DEAD) {
			lck_mtx_unlock(rfs_mtx);
			return ENOENT;
		}
		struct rnode *n = dotdot ? (dn->parent ? dn->parent : dn) : child_find(dn, cnp->cn_nameptr, cnp->cn_namelen);
		if (n == NULL) {
			lck_mtx_unlock(rfs_mtx);
			if (islast && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
				return EJUSTRETURN;
			}
			return ENOENT;
		}
		if (n == dn) {
			lck_mtx_unlock(rfs_mtx);
			if (vnode_get(dvp) != 0) {
				return ENOENT;
			}
			*ap->a_vpp = dvp;
			return 0;
		}
		int err = rnode_getvp_locked(n, dotdot ? NULLVP : dvp, dotdot ? NULL : cnp, ap->a_vpp);
		if (err != RFS_RETRY) {
			return err;
		}
	}
}

/* 新しいノードを作ってディレクトリに入れ、その vnode を返す (create、mkdir、symlink) */
static int
rfs_newnode(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap, enum vtype type,
    const char *target, vfs_context_t ctx)
{
	struct rnode *dn = vnode_fsnode(dvp);
	kauth_cred_t cred = vfs_context_ucred(ctx);
	uint32_t mode = VATTR_IS_ACTIVE(vap, va_mode) ? vap->va_mode : (type == VDIR ? 0755 : 0644);
	uint32_t uid = VATTR_IS_ACTIVE(vap, va_uid) ? vap->va_uid : kauth_cred_getuid(cred);
	uint32_t gid = VATTR_IS_ACTIVE(vap, va_gid) ? vap->va_gid : dn->gid;
	if (type == VLNK) {
		mode = 0755;
	}
	*vpp = NULLVP;
	if (cnp->cn_namelen > MAXNAMLEN) {
		return ENAMETOOLONG;
	}
	lck_mtx_lock(rfs_mtx);
	if (dn->state & RN_DEAD) {
		lck_mtx_unlock(rfs_mtx);
		return ENOENT;
	}
	if (child_find(dn, cnp->cn_nameptr, cnp->cn_namelen)) {
		lck_mtx_unlock(rfs_mtx);
		return EEXIST;
	}
	struct rnode *n = rnode_alloc(dn->rm, type, mode, uid, gid);
	rnode_setname(n, cnp->cn_nameptr, cnp->cn_namelen);
	if (target) {
		size_t len = strlen(target);
		if (rnode_reserve(n, len + 1) != 0) {
			rnode_free(n);
			lck_mtx_unlock(rfs_mtx);
			return ENOSPC;
		}
		memcpy(n->data, target, len);
		n->size = len;
	}
	child_link(dn, n);
	touch_dir(dn);
	VATTR_SET_SUPPORTED(vap, va_mode);
	VATTR_SET_SUPPORTED(vap, va_uid);
	VATTR_SET_SUPPORTED(vap, va_gid);
	int err = rnode_getvp_locked(n, dvp, cnp, vpp);
	return err == RFS_RETRY ? EAGAIN : err;
}

static int
rfs_create(struct vnop_create_args *ap)
{
	return rfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VREG, NULL, ap->a_context);
}

static int
rfs_mkdir(struct vnop_mkdir_args *ap)
{
	return rfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VDIR, NULL, ap->a_context);
}

static int
rfs_symlink(struct vnop_symlink_args *ap)
{
	return rfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VLNK, ap->a_target, ap->a_context);
}

/* ノードを親から外して消す (錠を持って呼ぶ)。vnode が無ければすぐ解放し、あれば reclaim が解放する */
static void
rnode_kill_locked(struct rnode *dn, struct rnode *n)
{
	child_unlink(dn, n);
	n->state |= RN_DEAD;
	touch_dir(dn);
	if (n->vp == NULLVP && !(n->state & RN_CREATING)) {
		rnode_free(n);
	}
}

static int
rfs_remove(struct vnop_remove_args *ap)
{
	struct rnode *dn = vnode_fsnode(ap->a_dvp), *n = vnode_fsnode(ap->a_vp);
	if (n->type == VDIR) {
		return EPERM;
	}
	lck_mtx_lock(rfs_mtx);
	if (n->parent != dn || (n->state & RN_DEAD)) {
		lck_mtx_unlock(rfs_mtx);
		return ENOENT;
	}
	rnode_kill_locked(dn, n);
	lck_mtx_unlock(rfs_mtx);
	return 0;
}

static int
rfs_rmdir(struct vnop_rmdir_args *ap)
{
	struct rnode *dn = vnode_fsnode(ap->a_dvp), *n = vnode_fsnode(ap->a_vp);
	if (n->type != VDIR) {
		return ENOTDIR;
	}
	lck_mtx_lock(rfs_mtx);
	if (n->parent != dn || (n->state & RN_DEAD)) {
		lck_mtx_unlock(rfs_mtx);
		return ENOENT;
	}
	if (n->children) {
		lck_mtx_unlock(rfs_mtx);
		return ENOTEMPTY;
	}
	rnode_kill_locked(dn, n);
	lck_mtx_unlock(rfs_mtx);
	return 0;
}

static int
rfs_rename(struct vnop_rename_args *ap)
{
	struct rnode *fdn = vnode_fsnode(ap->a_fdvp), *fn = vnode_fsnode(ap->a_fvp);
	struct rnode *tdn = vnode_fsnode(ap->a_tdvp), *tn = ap->a_tvp ? vnode_fsnode(ap->a_tvp) : NULL;
	struct componentname *tcnp = ap->a_tcnp;
	if (tcnp->cn_namelen > MAXNAMLEN) {
		return ENAMETOOLONG;
	}
	char *newname = kalloc_data(tcnp->cn_namelen + 1, Z_WAITOK | Z_NOFAIL);
	memcpy(newname, tcnp->cn_nameptr, tcnp->cn_namelen);
	newname[tcnp->cn_namelen] = 0;
	int err = 0;
	lck_mtx_lock(rfs_mtx);
	if (fn->parent != fdn || (fn->state & RN_DEAD) || (tdn->state & RN_DEAD)) {
		err = ENOENT;
		goto out;
	}
	if (tn != NULL) {
		if (tn->parent != tdn || (tn->state & RN_DEAD)) {
			err = ENOENT;
			goto out;
		}
		if (tn == fn) {
			goto out;
		}
		if (tn->type == VDIR && fn->type != VDIR) {
			err = EISDIR;
			goto out;
		}
		if (tn->type != VDIR && fn->type == VDIR) {
			err = ENOTDIR;
			goto out;
		}
		if (tn->type == VDIR && tn->children) {
			err = ENOTEMPTY;
			goto out;
		}
	}
	if (fn->type == VDIR) {
		for (struct rnode *p = tdn; p; p = p->parent) {
			if (p == fn) {
				err = EINVAL; /* 自分の下へは動かせない */
				goto out;
			}
		}
	}
	if (tn != NULL) {
		rnode_kill_locked(tdn, tn);
	}
	child_unlink(fdn, fn);
	touch_dir(fdn);
	char *oldname = fn->name;
	size_t oldlen = fn->namelen;
	fn->name = newname;
	fn->namelen = tcnp->cn_namelen;
	newname = oldname;
	child_link(tdn, fn);
	touch_dir(tdn);
	nanotime(&fn->ctime);
	lck_mtx_unlock(rfs_mtx);
	kfree_data(newname, oldlen + 1);
	return 0;
out:
	lck_mtx_unlock(rfs_mtx);
	kfree_data(newname, tcnp->cn_namelen + 1);
	return err;
}

static int
rfs_open(struct vnop_open_args *ap)
{
	(void)ap;
	return 0;
}

static int
rfs_close(struct vnop_close_args *ap)
{
	(void)ap;
	return 0;
}

static int
rfs_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct rnode *n = vnode_fsnode(vp);
	lck_mtx_lock(rfs_mtx);
	VATTR_RETURN(vap, va_type, n->type);
	VATTR_RETURN(vap, va_mode, n->mode);
	VATTR_RETURN(vap, va_nlink, rnode_nlink(n));
	VATTR_RETURN(vap, va_uid, n->uid);
	VATTR_RETURN(vap, va_gid, n->gid);
	VATTR_RETURN(vap, va_fsid, vfs_statfs(vnode_mount(vp))->f_fsid.val[0]);
	VATTR_RETURN(vap, va_fileid, n->ino);
	VATTR_RETURN(vap, va_linkid, n->ino);
	VATTR_RETURN(vap, va_parentid, n->parent ? n->parent->ino : n->ino);
	VATTR_RETURN(vap, va_data_size, n->size);
	VATTR_RETURN(vap, va_data_alloc, round_page_64(n->size));
	VATTR_RETURN(vap, va_total_size, n->size);
	VATTR_RETURN(vap, va_total_alloc, round_page_64(n->size));
	VATTR_RETURN(vap, va_iosize, PAGE_SIZE);
	VATTR_RETURN(vap, va_rdev, 0);
	VATTR_RETURN(vap, va_flags, n->bsdflags);
	VATTR_RETURN(vap, va_gen, 0);
	VATTR_RETURN(vap, va_filerev, 0);
	VATTR_RETURN(vap, va_access_time, n->atime);
	VATTR_RETURN(vap, va_modify_time, n->mtime);
	VATTR_RETURN(vap, va_change_time, n->ctime);
	VATTR_RETURN(vap, va_create_time, n->btime);
	lck_mtx_unlock(rfs_mtx);
	return 0;
}

static int
rfs_setattr(struct vnop_setattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct rnode *n = vnode_fsnode(vp);
	int err = 0, resized = 0;
	off_t newsize = 0;
	struct timespec now;
	nanotime(&now);
	lck_mtx_lock(rfs_mtx);
	if (VATTR_IS_ACTIVE(vap, va_data_size)) {
		if (n->type == VDIR) {
			err = EISDIR;
			goto out;
		}
		if (n->type != VREG) {
			err = EINVAL;
			goto out;
		}
		if (n->host) {
			err = EROFS;
			goto out;
		}
		size_t sz = (size_t)vap->va_data_size;
		if (sz > n->size) {
			if ((err = rnode_reserve(n, sz)) != 0) {
				goto out;
			}
		} else if (n->data) {
			memset(n->data + sz, 0, n->size - sz);
		}
		n->size = sz;
		n->mtime = n->ctime = now;
		resized = 1;
		newsize = (off_t)sz;
		VATTR_SET_SUPPORTED(vap, va_data_size);
	}
	if (VATTR_IS_ACTIVE(vap, va_mode)) {
		n->mode = vap->va_mode & 07777;
		n->ctime = now;
		VATTR_SET_SUPPORTED(vap, va_mode);
	}
	if (VATTR_IS_ACTIVE(vap, va_uid)) {
		n->uid = vap->va_uid;
		n->ctime = now;
		VATTR_SET_SUPPORTED(vap, va_uid);
	}
	if (VATTR_IS_ACTIVE(vap, va_gid)) {
		n->gid = vap->va_gid;
		n->ctime = now;
		VATTR_SET_SUPPORTED(vap, va_gid);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags)) {
		n->bsdflags = vap->va_flags;
		n->ctime = now;
		VATTR_SET_SUPPORTED(vap, va_flags);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		n->atime = vap->va_access_time;
		VATTR_SET_SUPPORTED(vap, va_access_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		n->mtime = vap->va_modify_time;
		VATTR_SET_SUPPORTED(vap, va_modify_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_change_time)) {
		n->ctime = vap->va_change_time;
		VATTR_SET_SUPPORTED(vap, va_change_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		n->btime = vap->va_create_time;
		VATTR_SET_SUPPORTED(vap, va_create_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_backup_time)) {
		VATTR_SET_SUPPORTED(vap, va_backup_time);
	}
out:
	lck_mtx_unlock(rfs_mtx);
	if (resized) {
		ubc_setsize(vp, newsize);
	}
	return err;
}

static int
rfs_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct rnode *n = vnode_fsnode(vp);
	if (n->type == VDIR) {
		return EISDIR;
	}
	if (n->type != VREG) {
		return EINVAL;
	}
	if (uio_offset(uio) < 0) {
		return EINVAL;
	}
	uint8_t *buf = kalloc_data(RFS_BOUNCE, Z_WAITOK | Z_NOFAIL);
	int err = 0;
	while (uio_resid(uio) > 0) {
		off_t off = uio_offset(uio);
		size_t chunk = 0;
		lck_mtx_lock(rfs_mtx);
		if ((uint64_t)off < n->size) {
			chunk = n->size - (size_t)off;
			if (chunk > RFS_BOUNCE) {
				chunk = RFS_BOUNCE;
			}
			if ((user_ssize_t)chunk > uio_resid(uio)) {
				chunk = (size_t)uio_resid(uio);
			}
			if (!n->host) {
				memcpy(buf, n->data + off, chunk);
			}
		}
		nanotime(&n->atime);
		lck_mtx_unlock(rfs_mtx);
		if (chunk == 0) {
			break;
		}
		if (n->host && ydk_host->hfile_read(n->host - 1, (uint64_t)off, buf, chunk) != 0) {
			err = EIO;
			break;
		}
		if ((err = uiomove((const char *)buf, (int)chunk, uio)) != 0) {
			break;
		}
	}
	kfree_data(buf, RFS_BOUNCE);
	return err;
}

static int
rfs_write(struct vnop_write_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct rnode *n = vnode_fsnode(vp);
	if (n->type == VDIR) {
		return EISDIR;
	}
	if (n->type != VREG) {
		return EINVAL;
	}
	if (n->host) {
		return EROFS;
	}
	if (ap->a_ioflag & IO_APPEND) {
		lck_mtx_lock(rfs_mtx);
		uio_setoffset(uio, (off_t)n->size);
		lck_mtx_unlock(rfs_mtx);
	}
	off_t start = uio_offset(uio);
	if (start < 0) {
		return EINVAL;
	}
	uint8_t *buf = kalloc_data(RFS_BOUNCE, Z_WAITOK | Z_NOFAIL);
	int err = 0, grew = 0;
	off_t end = start, newsize = 0;
	while (uio_resid(uio) > 0) {
		off_t off = uio_offset(uio);
		size_t chunk = uio_resid(uio) > RFS_BOUNCE ? RFS_BOUNCE : (size_t)uio_resid(uio);
		if ((err = uiomove((char *)buf, (int)chunk, uio)) != 0) {
			break;
		}
		lck_mtx_lock(rfs_mtx);
		if ((err = rnode_reserve(n, (size_t)off + chunk)) == 0) {
			memcpy(n->data + off, buf, chunk);
			if ((size_t)off + chunk > n->size) {
				n->size = (size_t)off + chunk;
				grew = 1;
				newsize = (off_t)n->size;
			}
			nanotime(&n->mtime);
			n->ctime = n->mtime;
		}
		lck_mtx_unlock(rfs_mtx);
		if (err) {
			break;
		}
		end = off + (off_t)chunk;
	}
	kfree_data(buf, RFS_BOUNCE);
	if (grew) {
		ubc_setsize(vp, newsize);
	}
	if (end > start) {
		/* UBC に残っている古いページを捨てる (次のページインで新しい中身を読む) */
		(void)ubc_msync(vp, trunc_page_64(start), round_page_64(end), NULL, UBC_INVALIDATE);
	}
	return err;
}

static int
rfs_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct rnode *dn = vnode_fsnode(vp);
	if (ap->a_flags & (VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF)) {
		return EINVAL;
	}
	if (dn->type != VDIR) {
		return ENOTDIR;
	}
	/* devfs と同じく、位置は「.」から並べた dirent の列の中のバイトの位置。錠を持つ間に作り、外してから写す */
#define RFS_DIRSIZ(namlen) ((sizeof(struct dirent) - (MAXNAMLEN + 1)) + (((namlen) + 1 + 3) & ~3))
	size_t cap = uio_resid(uio) > RFS_BOUNCE ? RFS_BOUNCE : (size_t)uio_resid(uio);
	uint8_t *buf = kalloc_data(RFS_BOUNCE, Z_WAITOK | Z_NOFAIL);
	size_t used = 0;
	int count = 0, eof = 1;
	off_t startpos = uio_offset(uio), pos = 0;
	lck_mtx_lock(rfs_mtx);
	struct rnode *c = dn->children;
	for (int k = 0;; k++) {
		struct dirent d;
		const char *name;
		size_t namlen;
		bzero(&d, sizeof d);
		if (k == 0) {
			d.d_fileno = (ino_t)dn->ino;
			name = ".";
			namlen = 1;
			d.d_type = DT_DIR;
		} else if (k == 1) {
			d.d_fileno = (ino_t)(dn->parent ? dn->parent->ino : dn->ino);
			name = "..";
			namlen = 2;
			d.d_type = DT_DIR;
		} else {
			if (c == NULL) {
				break;
			}
			d.d_fileno = (ino_t)c->ino;
			name = c->name;
			namlen = c->namelen;
			d.d_type = c->type == VDIR ? DT_DIR : c->type == VLNK ? DT_LNK : c->type == VSOCK ? DT_SOCK : DT_REG;
			c = c->next;
		}
		size_t reclen = RFS_DIRSIZ(namlen);
		if (pos >= startpos) {
			if (used + reclen > cap) {
				eof = 0;
				break;
			}
			d.d_reclen = (uint16_t)reclen;
			d.d_namlen = (uint8_t)namlen;
			memcpy(d.d_name, name, namlen);
			d.d_name[namlen] = 0;
			memcpy(buf + used, &d, reclen);
			used += reclen;
			count++;
		}
		pos += reclen;
	}
	lck_mtx_unlock(rfs_mtx);
	int err = used ? uiomove((const char *)buf, (int)used, uio) : 0;
	kfree_data(buf, RFS_BOUNCE);
	if (err == 0) {
		uio_setoffset(uio, pos);
	}
	if (ap->a_eofflag) {
		*ap->a_eofflag = eof;
	}
	if (ap->a_numdirent) {
		*ap->a_numdirent = count;
	}
	return err;
}

static int
rfs_readlink(struct vnop_readlink_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	char buf[MAXPATHLEN];
	size_t len;
	if (n->type != VLNK) {
		return EINVAL;
	}
	lck_mtx_lock(rfs_mtx);
	len = n->size < sizeof buf ? n->size : sizeof buf;
	memcpy(buf, n->data, len);
	lck_mtx_unlock(rfs_mtx);
	return uiomove(buf, (int)len, ap->a_uio);
}

static int
rfs_inactive(struct vnop_inactive_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	lck_mtx_lock(rfs_mtx);
	int dead = n != NULL && (n->state & RN_DEAD);
	lck_mtx_unlock(rfs_mtx);
	if (dead) {
		vnode_recycle(ap->a_vp);
	}
	return 0;
}

static int
rfs_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct rnode *n = vnode_fsnode(vp);
	vnode_clearfsnode(vp);
	lck_mtx_lock(rfs_mtx);
	if (n != NULL) {
		n->vp = NULLVP;
		if ((n->state & RN_DEAD) && !(n->state & RN_CREATING)) {
			rnode_free(n);
		}
	}
	lck_mtx_unlock(rfs_mtx);
	return 0;
}

static int
rfs_pagein(struct vnop_pagein_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	upl_t upl = ap->a_pl;
	size_t size = ap->a_size;
	off_t off = ap->a_f_offset;
	vm_offset_t addr;
	int nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;
	if (n->type != VREG || ubc_upl_map(upl, &addr) != KERN_SUCCESS) {
		if (!nocommit) {
			ubc_upl_abort_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
		}
		return EINVAL;
	}
	uint8_t *dst = (uint8_t *)(addr + ap->a_pl_offset);
	lck_mtx_lock(rfs_mtx);
	size_t avail = (off >= 0 && (uint64_t)off < n->size) ? n->size - (size_t)off : 0;
	if (avail > size) {
		avail = size;
	}
	if (avail && !n->host) {
		memcpy(dst, n->data + off, avail);
	}
	lck_mtx_unlock(rfs_mtx);
	if (avail && n->host && ydk_host->hfile_read(n->host - 1, (uint64_t)off, dst, avail) != 0) {
		ubc_upl_unmap(upl);
		if (!nocommit) {
			ubc_upl_abort_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_ERROR | UPL_ABORT_FREE_ON_EMPTY);
		}
		return EIO;
	}
	if (avail < size) {
		bzero(dst + avail, size - avail);
	}
	ubc_upl_unmap(upl);
	if (!nocommit) {
		ubc_upl_commit_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
	}
	return 0;
}

static int
rfs_pageout(struct vnop_pageout_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	upl_t upl = ap->a_pl;
	size_t size = ap->a_size;
	off_t off = ap->a_f_offset;
	vm_offset_t addr;
	int nocommit = (ap->a_flags & UPL_NOCOMMIT) != 0;
	if (n->type != VREG || upl == NULL || ubc_upl_map(upl, &addr) != KERN_SUCCESS) {
		if (!nocommit && upl != NULL) {
			ubc_upl_abort_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_ABORT_FREE_ON_EMPTY);
		}
		return EINVAL;
	}
	const uint8_t *src = (const uint8_t *)(addr + ap->a_pl_offset);
	lck_mtx_lock(rfs_mtx);
	/* ファイルの終わりより先は書かない (大きさは変えない)。ホストのファイルには書かない (変更は捨てる) */
	size_t avail = (off >= 0 && (uint64_t)off < n->size) ? n->size - (size_t)off : 0;
	if (avail > size) {
		avail = size;
	}
	if (avail && !n->host) {
		memcpy(n->data + off, src, avail);
	}
	lck_mtx_unlock(rfs_mtx);
	ubc_upl_unmap(upl);
	if (!nocommit) {
		ubc_upl_commit_range(upl, ap->a_pl_offset, (upl_size_t)size, UPL_COMMIT_FREE_ON_EMPTY | UPL_COMMIT_CLEAR_DIRTY);
	}
	return 0;
}

static int
rfs_mmap(struct vnop_mmap_args *ap)
{
	(void)ap;
	return 0;
}

static int
rfs_fsync(struct vnop_fsync_args *ap)
{
	(void)ap;
	return 0;
}

static int
rfs_select(struct vnop_select_args *ap)
{
	(void)ap;
	return 1; /* いつでも読み書きできる */
}

/* fcntl の F_FULLFSYNC / F_BARRIERFSYNC は VNOP_IOCTL に来る (SQLite などが使う)。中身はメモリにあるので何もしない */
static int
rfs_ioctl(struct vnop_ioctl_args *ap)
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
rfs_link(struct vnop_link_args *ap)
{
	(void)ap;
	return ENOTSUP;
}

/*
 * mknod: UNIX ドメインのソケット (bind が VSOCK で作る) だけ。launchd の Sockets の口 (systemkeychaincheck.socket、
 * mDNSResponder など) が /var/run に作る。FIFO は開くときに fifofs の操作の表が要るので、まだ作れない
 */
static int
rfs_mknod(struct vnop_mknod_args *ap)
{
	if (ap->a_vap->va_type != VSOCK) {
		return ENOTSUP;
	}
	return rfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VSOCK, NULL, ap->a_context);
}

static int
rfs_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 1;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = MAXNAMLEN;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = MAXPATHLEN;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
		*ap->a_retval = 200112;
		return 0;
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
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
rfs_blktooff(struct vnop_blktooff_args *ap)
{
	*ap->a_offset = (off_t)ap->a_lblkno * PAGE_SIZE;
	return 0;
}

static int
rfs_offtoblk(struct vnop_offtoblk_args *ap)
{
	*ap->a_lblkno = (daddr64_t)(ap->a_offset / PAGE_SIZE);
	return 0;
}

/* ---- 拡張属性 ---- */

static struct rxattr *
xattr_find(struct rnode *n, const char *name)
{
	size_t len = strlen(name);
	for (struct rxattr *x = n->xattrs; x; x = x->next) {
		if (x->namelen == len && memcmp(x->name, name, len) == 0) {
			return x;
		}
	}
	return NULL;
}

static int
rfs_getxattr(struct vnop_getxattr_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	int err = 0;
	lck_mtx_lock(rfs_mtx);
	struct rxattr *x = xattr_find(n, ap->a_name);
	if (x == NULL) {
		err = ENOATTR;
	} else if (ap->a_uio == NULL) {
		*ap->a_size = x->len;
	} else if (uio_resid(ap->a_uio) < (user_ssize_t)x->len) {
		err = ERANGE;
	} else {
		size_t len = x->len;
		uint8_t *copy = len ? kalloc_data(len, Z_WAITOK) : NULL;
		if (len && copy == NULL) {
			lck_mtx_unlock(rfs_mtx);
			return ENOMEM;
		}
		if (len) {
			memcpy(copy, x->data, len);
		}
		lck_mtx_unlock(rfs_mtx);
		if (len) {
			err = uiomove((const char *)copy, (int)len, ap->a_uio);
			kfree_data(copy, len);
		}
		return err;
	}
	lck_mtx_unlock(rfs_mtx);
	return err;
}

static int
rfs_setxattr(struct vnop_setxattr_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	user_ssize_t len = uio_resid(ap->a_uio);
	if (len < 0 || len > XATTR_MAXSIZE) {
		return E2BIG;
	}
	/* Z_NOFAIL は大きな割り当て (KALLOC_SAFE_ALLOC_SIZE 超え) で panic する。xattr は 64 MB まであり得る */
	uint8_t *data = len ? kalloc_data((size_t)len, Z_WAITOK) : NULL;
	if (len && data == NULL) {
		return ENOMEM;
	}
	int err = len ? uiomove((char *)data, (int)len, ap->a_uio) : 0;
	if (err) {
		kfree_data(data, (size_t)len);
		return err;
	}
	lck_mtx_lock(rfs_mtx);
	struct rxattr *x = xattr_find(n, ap->a_name);
	if (x && (ap->a_options & XATTR_CREATE)) {
		err = EEXIST;
	} else if (!x && (ap->a_options & XATTR_REPLACE)) {
		err = ENOATTR;
	} else {
		if (x == NULL) {
			x = kalloc_type(struct rxattr, Z_WAITOK | Z_ZERO | Z_NOFAIL);
			x->namelen = strlen(ap->a_name);
			x->name = kalloc_data(x->namelen + 1, Z_WAITOK | Z_NOFAIL);
			memcpy(x->name, ap->a_name, x->namelen + 1);
			x->next = n->xattrs;
			n->xattrs = x;
		} else if (x->data) {
			kfree_data(x->data, x->len);
		}
		x->data = data;
		x->len = (size_t)len;
		data = NULL;
		nanotime(&n->ctime);
	}
	lck_mtx_unlock(rfs_mtx);
	if (data) {
		kfree_data(data, (size_t)len);
	}
	return err;
}

static int
rfs_removexattr(struct vnop_removexattr_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	int err = ENOATTR;
	lck_mtx_lock(rfs_mtx);
	for (struct rxattr **pp = &n->xattrs; *pp; pp = &(*pp)->next) {
		struct rxattr *x = *pp;
		if (strcmp(x->name, ap->a_name) == 0) {
			*pp = x->next;
			rxattr_free(x);
			nanotime(&n->ctime);
			err = 0;
			break;
		}
	}
	lck_mtx_unlock(rfs_mtx);
	return err;
}

/* 名前を NUL で区切って並べる (無ければ 0 バイト) */
static int
rfs_listxattr(struct vnop_listxattr_args *ap)
{
	struct rnode *n = vnode_fsnode(ap->a_vp);
	lck_mtx_lock(rfs_mtx);
	size_t total = 0;
	for (struct rxattr *x = n->xattrs; x; x = x->next) {
		total += x->namelen + 1;
	}
	if (ap->a_uio == NULL) {
		*ap->a_size = total;
		lck_mtx_unlock(rfs_mtx);
		return 0;
	}
	if (uio_resid(ap->a_uio) < (user_ssize_t)total) {
		lck_mtx_unlock(rfs_mtx);
		return ERANGE;
	}
	char *buf = total ? kalloc_data(total, Z_WAITOK) : NULL;
	if (total && buf == NULL) {
		lck_mtx_unlock(rfs_mtx);
		return ENOMEM;
	}
	size_t off = 0;
	for (struct rxattr *x = n->xattrs; x; x = x->next) {
		memcpy(buf + off, x->name, x->namelen + 1);
		off += x->namelen + 1;
	}
	lck_mtx_unlock(rfs_mtx);
	int err = 0;
	if (total) {
		err = uiomove(buf, (int)total, ap->a_uio);
		kfree_data(buf, total);
	}
	return err;
}

static const struct vnodeopv_entry_desc rfs_vnodeop_entries[] = {
	{ .opve_op = &vnop_default_desc, .opve_impl = (VOPFUNC)vn_default_error },
	{ .opve_op = &vnop_lookup_desc, .opve_impl = (VOPFUNC)rfs_lookup },
	{ .opve_op = &vnop_create_desc, .opve_impl = (VOPFUNC)rfs_create },
	{ .opve_op = &vnop_mknod_desc, .opve_impl = (VOPFUNC)rfs_mknod },
	{ .opve_op = &vnop_open_desc, .opve_impl = (VOPFUNC)rfs_open },
	{ .opve_op = &vnop_close_desc, .opve_impl = (VOPFUNC)rfs_close },
	{ .opve_op = &vnop_getattr_desc, .opve_impl = (VOPFUNC)rfs_getattr },
	{ .opve_op = &vnop_setattr_desc, .opve_impl = (VOPFUNC)rfs_setattr },
	{ .opve_op = &vnop_read_desc, .opve_impl = (VOPFUNC)rfs_read },
	{ .opve_op = &vnop_write_desc, .opve_impl = (VOPFUNC)rfs_write },
	{ .opve_op = &vnop_ioctl_desc, .opve_impl = (VOPFUNC)rfs_ioctl },
	{ .opve_op = &vnop_select_desc, .opve_impl = (VOPFUNC)rfs_select },
	{ .opve_op = &vnop_mmap_desc, .opve_impl = (VOPFUNC)rfs_mmap },
	{ .opve_op = &vnop_fsync_desc, .opve_impl = (VOPFUNC)rfs_fsync },
	{ .opve_op = &vnop_remove_desc, .opve_impl = (VOPFUNC)rfs_remove },
	{ .opve_op = &vnop_link_desc, .opve_impl = (VOPFUNC)rfs_link },
	{ .opve_op = &vnop_rename_desc, .opve_impl = (VOPFUNC)rfs_rename },
	{ .opve_op = &vnop_mkdir_desc, .opve_impl = (VOPFUNC)rfs_mkdir },
	{ .opve_op = &vnop_rmdir_desc, .opve_impl = (VOPFUNC)rfs_rmdir },
	{ .opve_op = &vnop_symlink_desc, .opve_impl = (VOPFUNC)rfs_symlink },
	{ .opve_op = &vnop_readdir_desc, .opve_impl = (VOPFUNC)rfs_readdir },
	{ .opve_op = &vnop_readlink_desc, .opve_impl = (VOPFUNC)rfs_readlink },
	{ .opve_op = &vnop_inactive_desc, .opve_impl = (VOPFUNC)rfs_inactive },
	{ .opve_op = &vnop_reclaim_desc, .opve_impl = (VOPFUNC)rfs_reclaim },
	{ .opve_op = &vnop_pathconf_desc, .opve_impl = (VOPFUNC)rfs_pathconf },
	{ .opve_op = &vnop_pagein_desc, .opve_impl = (VOPFUNC)rfs_pagein },
	{ .opve_op = &vnop_pageout_desc, .opve_impl = (VOPFUNC)rfs_pageout },
	{ .opve_op = &vnop_blktooff_desc, .opve_impl = (VOPFUNC)rfs_blktooff },
	{ .opve_op = &vnop_offtoblk_desc, .opve_impl = (VOPFUNC)rfs_offtoblk },
	{ .opve_op = &vnop_getxattr_desc, .opve_impl = (VOPFUNC)rfs_getxattr },
	{ .opve_op = &vnop_setxattr_desc, .opve_impl = (VOPFUNC)rfs_setxattr },
	{ .opve_op = &vnop_removexattr_desc, .opve_impl = (VOPFUNC)rfs_removexattr },
	{ .opve_op = &vnop_listxattr_desc, .opve_impl = (VOPFUNC)rfs_listxattr },
	{ .opve_op = (struct vnodeop_desc *)NULL, .opve_impl = (VOPFUNC)NULL }
};

static const struct vnodeopv_desc rfs_vnodeop_opv_desc = {
	.opv_desc_vector_p = &rfs_vnodeop_p, .opv_desc_ops = rfs_vnodeop_entries
};

static struct vnodeopv_desc *rfs_opvdescs[] = {
	(struct vnodeopv_desc *)&rfs_vnodeop_opv_desc,
	NULL
};

/* patches/xnu/0005 から: bsd_init の vfsinit の直後 */
void ydk_vfs_register(void);
void
ydk_vfs_register(void)
{
	rfs_lck_grp = lck_grp_alloc_init("ramfs", LCK_GRP_ATTR_NULL);
	rfs_mtx = lck_mtx_alloc_init(rfs_lck_grp, LCK_ATTR_NULL);
	struct vfs_fsentry vfe;
	bzero(&vfe, sizeof vfe);
	vfe.vfe_vfsops = &rfs_vfsops;
	vfe.vfe_vopcnt = 1;
	vfe.vfe_opvdescs = rfs_opvdescs;
	strlcpy(vfe.vfe_fsname, "ramfs", sizeof vfe.vfe_fsname);
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLNOTYPENUM | VFS_TBL64BITREADY | VFS_TBLLOCALVOL |
	    VFS_TBLGENERICMNTARGS | VFS_TBLCANMOUNTROOT | VFS_TBLNATIVEXATTR;
	int err = vfs_fsadd(&vfe, &rfs_vfstable);
	if (err) {
		panic("ramfs: vfs_fsadd failed (%d)", err);
	}
	/*
	 * 同じものを "tmpfs" としても登録する。macOS の tmpfs は閉じたソースの kext (tmpfs.kext) で、Recovery の起動の
	 * 作業 (rc.temporaryDataVolume.sh の mount_tmpfs) が /System/Volumes/Data と /Volumes に使う。mount_tmpfs の
	 * 引数 (大きさ、モード) は受け取って捨てる。ルートにはしない
	 */
	strlcpy(vfe.vfe_fsname, "tmpfs", sizeof vfe.vfe_fsname);
	vfe.vfe_flags &= ~VFS_TBLCANMOUNTROOT;
	err = vfs_fsadd(&vfe, &rfs_tmpfs_vfstable);
	if (err) {
		panic("ramfs: vfs_fsadd (tmpfs) failed (%d)", err);
	}
	printf("ramfs: registered (ramfs, tmpfs)\n");
	/* hostFS (hostfs_ydk.c。ydkd-xnu の --share) も同じ時に登録する。付けるのは共有がある時だけ、起動の後 */
	extern void ydk_hostfs_register(void);
	ydk_hostfs_register();
	/* 実行ファイル用連続物理帯 (band_ydk.c。/usr/lib/dyld 等の初回読み込み前に確保) */
	extern void ydk_execband_init(void);
	ydk_execband_init();
}
