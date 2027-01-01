/*
 * KMV-02 / SYS-64: In-kernel FPC TA engine replacing userland phone/fpc/sweetfpcd.
 * Talks directly to SweetMesa.cpp (sweet_mesa_kbackend_*) and core/nami_touchid.h (nami_ta_*),
 * with zero /dev/pmem usage and ~0 idle wakeups.
 *
 * Switch: kern.sweet_qsee_kernel (RW int, default 1; boot-arg sweetqseekernel=0 pins it off so userland
 * sweetfpcd can still attach to SweetMesaBridge as a fallback).
 * Preserves the exact SWCT v1 catacomb format and gatekeeper state (/var/local/tz/gk/handle-7e000001).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/kernel.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <sys/random.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <libkern/OSMalloc.h>
#include <libkern/crc.h>
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_touchid.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern void IOSleep(unsigned milliseconds);

/* SweetMesa.cpp in-kernel backend hooks */
#include "nami_runtime.h"

static void sweet_fpcd_boot_start(void);
static int sweet_fpcd_is_active(void);

#define FSAY(fmt, ...)  printf("SWEET KFPCD: " fmt "\n", ##__VA_ARGS__)

/* ---- FPC TA & Android HardwareAuthToken constants ---- */
#define FPC_GK_UID              0x7e000001u
#define FPC_GK_HANDLE_PATH      "/private/var/local/tz/gk/handle-7e000001"
#define FPC_GK_PW_PATH          "/private/var/local/fpc/gk-test.pw"
#define FPC_HAT_LEN             69

#define FPC_SENSOR_LEN          0x58
/* Pixel 5 vendor-fpc-hal g_5420 error table: -12 is FPC_ERROR_RESET_HARDWARE (not generic busy). */
#define FPC_ERROR_RESET_HARDWARE (-12)
#define FPC_TA_BUSY             FPC_ERROR_RESET_HARDWARE
#define FPC_MAX_FINGERS         5
#define FPC_STORM_IRQS          200

/*
 * fpc_sensor_cmd(): the TA ran and answered a nonzero status. Not an errno: nami_ta_send() reports a
 * failed call as EIO, and a failed call must never look like an answer (a capture would count as good).
 */
#define FPC_R_TA_STATUS         (-1)

#define FPC_DB_LOAD             0xb
#define FPC_DB_STORE            0xc

#define FPC_VFS_FILES           8
#define FPC_VFS_NAME            96

struct fpc_vfile {
	char     name[FPC_VFS_NAME];
	uint8_t *data;
	uint32_t len, cap;
};

struct fpc_vfs {
	char             prefix[96];
	uint32_t         max_size;
	struct fpc_vfile f[FPC_VFS_FILES];
	uint32_t         opens, reads, writes, unlinks, refused;
	uint32_t         bytes_read, bytes_written;
};

struct fpc_hat_info {
	uint8_t  version;
	uint64_t challenge, user_id, authenticator_id, timestamp;
	uint32_t authenticator_type;
};

enum {
	FPC_HAL_GOOD = 0,
	FPC_HAL_CANCEL,
	FPC_HAL_TIMEOUT,
	FPC_HAL_ERR,
	FPC_HAL_FPCERR,
	FPC_HAL_STORM
};

struct fpc_hal_cb {
	void *ctx;
	int slice_ms;
	long cap3_ms;
	long edge_ms;
	int (*stop)(void *ctx);
	void (*finger_up)(void *ctx);   /* cmd 2 (wait_finger_up) + cmd 1 completed: finger is off sensor */
	void (*finger_down)(void *ctx); /* cmd 3 (wait_finger_down) + cmd 4 completed: finger is on sensor */
	void (*retry)(void *ctx, int32_t st4);
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
};

/* ---- FPCD protocol constants (matching phone/fpc/fpcd_bridge.h & SweetMesa.cpp) ---- */
#define SMB_DATA_MAX            16376
#define SMB_SMALL_MAX           4096
#define SMB_REQ_HDR             12
#define SMB_UUID_MAGIC          0x50464d53u

#define FPCD_ABI_VERSION        2
#define FPCD_EV_MAGIC           0x44435046u
#define FPCD_OK                 0
#define FPCD_E_IO               (-5)
#define FPCD_E_BUSY             (-16)
#define FPCD_E_NOENT            (-2)
#define FPCD_E_INVAL            (-22)
#define FPCD_E_NOTREADY         (-35)
#define FPCD_E_NOTAUTH          (-13)
#define FPCD_E_UNSUPPORTED      (-45)

#define FPCD_FID_ALL            0xffffffffu
#define FPCD_CMD_STATUS         0x100
#define FPCD_CMD_WIPE_ALL       0x101
#define FPCD_CMD_PING           0x102
#define FPCD_CMD_CAT_PUT        0x110
#define FPCD_CMD_CAT_GET        0x111
#define FPCD_CMD_WAKEDET        0x120

#define FPCD_WD_PREMATCH        1u
#define FPCD_MM_EXTEND          1u
#define FPCD_MM_PREMATCHED      2u
#define FPCD_CAT_LOAD_MAGIC     0x4c435753u
#define FPCD_CAT_MAX            (1024 * 1024)
#define SWCT_MAGIC              0x54435753u
#define SWCT_VERSION            1

#define FPCD_EF_END_UNAUTH      1u
#define FPCD_MF_HAT_VERIFIED    1u
#define FPCD_MW_NO_ALLOW_FILE   1u
#define FPCD_MW_UNKNOWN_FID     2u
#define FPCD_MW_HAT_REFUSED     3u
#define FPCD_HAT_VERIFIED       0
#define FPCD_HAT_NONE           (-1)
#define FPCD_HAT_BAD            (-2)
#define FPCD_HAT_NO_VERIFIER    (-3)

#define CAT_DIR                 "/data/vendor_de/0/fpdata"
#define CAT_DB                  "user.db"
#define TA_DIR                  "/var/local/fpc/ta"
#define TA_FILE                 "fpctzappfingerprint"
#define ALLOW_MATCH_PATH        "/var/local/fpc/allow-match"

enum {
	FPCD_EV_FINGER_DOWN = 1, FPCD_EV_FINGER_UP, FPCD_EV_IMAGE, FPCD_EV_ENROL_PROGRESS,
	FPCD_EV_ENROL_DONE, FPCD_EV_ENROL_FAILED, FPCD_EV_NOMATCH, FPCD_EV_MATCH,
	FPCD_EV_MATCH_WITHHELD, FPCD_EV_TEMPLATES, FPCD_EV_OP_TIMEOUT, FPCD_EV_ERROR,
	FPCD_EV_TA_FRESH, FPCD_EV_PREMATCH, FPCD_EV_PREMATCH_NOMATCH
};

struct swct_hdr {
	uint32_t magic;
	uint16_t version, hdr_size;
	uint32_t total;
	uint32_t crc;
	uint32_t user;
	uint32_t gid;
	uint64_t dbid;
	uint32_t nfids, fids[5];
	uint32_t nfiles;
	uint32_t flags;
	char ta[16];
	uint32_t reserved[4];
};

struct fpcd_ids {
	uint32_t count;
	uint32_t ids[5];
};

struct fpcd_event {
	uint32_t magic;
	uint16_t version;
	uint16_t code;
	uint32_t evseq;
	uint32_t op_gen;
	int32_t status;
	uint32_t fid;
	int32_t score;
	uint32_t remaining;
	uint32_t samples;
	uint32_t flags;
	uint32_t n;
	uint32_t ids[5];
	uint32_t op;
	uint32_t percent;
	int32_t hat_status;
	uint32_t reserved;
};

struct fpcd_status {
	uint32_t abi, appid, op, op_gen, finger_on, allow_match;
	uint32_t captures, good_images, matches, nomatches, withheld;
	struct fpcd_ids ids;
};

static inline uint32_t rd_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void put_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void put_u64(uint8_t *p, uint64_t v)
{
	put_u32(p, (uint32_t)v); put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t
fpcd_ev_subtype(unsigned code)
{
	switch (code) {
	case FPCD_EV_TEMPLATES: return 0xa;
	case FPCD_EV_MATCH: return 0xb;
	default: return 0x1;
	}
}

static uint64_t
now_ms(void)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static void
sleep_ms(uint32_t ms)
{
	IOSleep(ms);
}

static uint32_t
crc32_le(const uint8_t *p, size_t n)
{
	return crc32(0, p, n);
}

/* ---- State ---- */
enum { OP_NONE = 0, OP_ENROL = 1, OP_MATCH = 2, OP_DETECT = 3 };
enum { JOB_RESET = 1, JOB_ENROL_BEGIN, JOB_DELETE, JOB_WIPE_ALL, JOB_NOCATACOMB };

static lck_grp_t *kfpcd_grp;
static lck_mtx_t *ta_mx;
static lck_mtx_t *st_mx;
static lck_mtx_t *fpc_storm_lock;
static OSMallocTag kfpcd_mtag;

static void
kfpcd_init_locks(void)
{
	if (st_mx == NULL) {
		kfpcd_grp = lck_grp_alloc_init("sweet_fpcd", LCK_GRP_ATTR_NULL);
		ta_mx = lck_mtx_alloc_init(kfpcd_grp, LCK_ATTR_NULL);
		st_mx = lck_mtx_alloc_init(kfpcd_grp, LCK_ATTR_NULL);
		fpc_storm_lock = lck_mtx_alloc_init(kfpcd_grp, LCK_ATTR_NULL);
		kfpcd_mtag = OSMalloc_Tagalloc("sweet_fpcd", OSMT_DEFAULT);
	}
}

static void *
kfpcd_alloc_zero(size_t sz)
{
	if (kfpcd_mtag == NULL) {
		kfpcd_init_locks();
	}
	void *p = OSMalloc((uint32_t)sz, kfpcd_mtag);
	if (p != NULL) {
		bzero(p, sz);
	}
	return p;
}

static void
kfpcd_free(void *p, size_t sz)
{
	if (p != NULL && kfpcd_mtag != NULL) {
		OSFree(p, (uint32_t)sz, kfpcd_mtag);
	}
}

static int g_qsee_kernel = 1;       /* kern.sweet_qsee_kernel (default 1; boot-arg sweetqseekernel=0 pins off) */
static int g_qsee_pinned;
static int g_running, g_stop, g_attached, g_threads_alive;
static uint32_t g_appid;
static int g_ta_resident, g_sensor_ok;

static struct {
	int op, running;
	uint32_t gen, evseq, gid;
	int finger_on, wakedet, fdet, prematch, prematched, pm_have, extend;
	uint32_t up_seq, pm_up;
	int held_image;
	uint64_t held_at;
	uint32_t ids[5], nids;
	uint32_t pre_ids[5], pre_n;
	int ids_valid;
	uint64_t dbid;
	int dbid_valid;
	uint32_t captures, good_images, matches, nomatches, withheld;
	struct fpcd_event last_match;
	int have_last_match;
	uint32_t enrol_samples, enrol_rem;
	int enrol_ready, enrol_auth_err;
} S;

#define JQ_N 16
struct kjob { int kind; uint32_t arg, gen; };
static struct kjob jq[JQ_N];
static unsigned jq_head, jq_tail;

static struct fpc_vfs g_cat_vfs;
static int g_cat_vfs_ready;
static uint8_t *g_cat_out;
static uint32_t g_cat_out_len;
static uint8_t *g_cat_in;
static uint32_t g_cat_in_total, g_cat_in_have;

static uint64_t g_auth_challenge;

/* ---- In-memory virtual filesystem (FPC template DB /data/vendor_de/0/fpdata) ---- */
static void
fpc_vfs_init(struct fpc_vfs *v, const char *prefix, uint32_t max_size)
{
	bzero(v, sizeof(*v));
	snprintf(v->prefix, sizeof(v->prefix), "%s", prefix);
	v->max_size = max_size;
}

static void
fpc_vfs_clear(struct fpc_vfs *v)
{
	for (int i = 0; i < FPC_VFS_FILES; i++) {
		struct fpc_vfile *f = &v->f[i];
		if (f->data && f->cap) {
			bzero(f->data, f->cap);
			kfpcd_free(f->data, f->cap);
		}
		bzero(f, sizeof(*f));
	}
}

static struct fpc_vfile *
fpc_vfs_get(struct fpc_vfs *v, const char *name)
{
	for (int i = 0; i < FPC_VFS_FILES; i++) {
		if (v->f[i].name[0] && strcmp(v->f[i].name, name) == 0) {
			return &v->f[i];
		}
	}
	return NULL;
}

static int
fpc_vfs_find(const struct fpc_vfs *v, const char *rel)
{
	for (int i = 0; i < FPC_VFS_FILES; i++) {
		if (v->f[i].name[0] && strcmp(v->f[i].name, rel) == 0) {
			return i;
		}
	}
	return -1;
}

static const char *
fpc_vfs_rel(const struct fpc_vfs *v, const char *p)
{
	if (!v || !p) return NULL;
	size_t pl = strlen(v->prefix);
	if (strncmp(p, v->prefix, pl) != 0) return NULL;
	if (p[pl] == '\0') return "";
	if (p[pl] != '/') return NULL;
	const char *r = p + pl + 1;
	for (const char *q = r; *q != '\0'; q++) {
		if (*q == '/' || (q[0] == '.' && q[1] == '.')) return NULL;
	}
	return r;
}

static int
fpc_vfs_put(struct fpc_vfs *v, const char *name, const uint8_t *d, uint32_t len)
{
	if (!name[0] || strlen(name) >= FPC_VFS_NAME || strchr(name, '/') || len > v->max_size) {
		return -1;
	}
	struct fpc_vfile *f = fpc_vfs_get(v, name);
	for (int i = 0; !f && i < FPC_VFS_FILES; i++) {
		if (!v->f[i].name[0]) f = &v->f[i];
	}
	if (!f) return -1;
	uint32_t cap = len ? len : 1;
	uint8_t *nd = (uint8_t *)kfpcd_alloc_zero(cap);
	if (!nd) return -1;
	if (len) memcpy(nd, d, len);
	if (f->data && f->cap) {
		bzero(f->data, f->cap);
		kfpcd_free(f->data, f->cap);
	}
	snprintf(f->name, sizeof(f->name), "%s", name);
	f->data = nd; f->cap = cap; f->len = len;
	return 0;
}

static int
fpc_vfs_rename(struct fpc_vfs *v, const char *from, const char *to)
{
	struct fpc_vfile *a = fpc_vfs_get(v, from);
	struct fpc_vfile *b = fpc_vfs_get(v, to);
	if (!a || strlen(to) >= FPC_VFS_NAME || strchr(to, '/')) {
		return -1;
	}
	if (b && b != a) {
		if (b->data && b->cap) {
			bzero(b->data, b->cap);
			kfpcd_free(b->data, b->cap);
		}
		bzero(b, sizeof(*b));
	}
	snprintf(a->name, sizeof(a->name), "%s", to);
	return 0;
}

static bool
fpc_vfs_cb_owns_path(void *ctx, const char *path, bool *is_dir_out)
{
	const struct fpc_vfs *v = (const struct fpc_vfs *)ctx;
	const char *rel = fpc_vfs_rel(v, path);
	if (rel == NULL) {
		return false;
	}
	if (is_dir_out != NULL) {
		*is_dir_out = (rel[0] == '\0');
	}
	return true;
}

static int
fpc_vfs_cb_stat(void *ctx, const char *path, uint64_t *size_out, bool *is_dir_out)
{
	const struct fpc_vfs *v = (const struct fpc_vfs *)ctx;
	const char *rel = fpc_vfs_rel(v, path);
	if (rel == NULL) {
		return ENOENT;
	}
	if (rel[0] == '\0') {
		if (size_out != NULL) *size_out = 4096;
		if (is_dir_out != NULL) *is_dir_out = true;
		return 0;
	}
	int fi = fpc_vfs_find(v, rel);
	if (fi < 0) {
		return ENOENT;
	}
	if (size_out != NULL) *size_out = v->f[fi].len;
	if (is_dir_out != NULL) *is_dir_out = false;
	return 0;
}

static int
fpc_vfs_cb_read(void *ctx, const char *path, uint64_t off, void *buf, size_t len, size_t *got_out)
{
	struct fpc_vfs *v = (struct fpc_vfs *)ctx;
	const char *rel = fpc_vfs_rel(v, path);
	if (rel == NULL || rel[0] == '\0') {
		return ENOENT;
	}
	int fi = fpc_vfs_find(v, rel);
	if (fi < 0) {
		return ENOENT;
	}
	struct fpc_vfile *f = &v->f[fi];
	size_t avail = off < f->len ? (size_t)(f->len - (uint32_t)off) : 0u;
	size_t cnt = len < avail ? len : avail;
	if (cnt > 0u) {
		memcpy(buf, f->data + off, cnt);
	}
	v->reads++;
	v->bytes_read += (uint32_t)cnt;
	if (got_out != NULL) {
		*got_out = cnt;
	}
	return 0;
}

static int
fpc_vfs_cb_write(void *ctx, const char *path, uint64_t off, const void *buf, size_t len, uint32_t flags)
{
	struct fpc_vfs *v = (struct fpc_vfs *)ctx;
	const char *rel = fpc_vfs_rel(v, path);
	if (rel == NULL || rel[0] == '\0' || strlen(rel) >= FPC_VFS_NAME) {
		return EROFS;
	}
	int fi = fpc_vfs_find(v, rel);
	int created = 0;
	if (fi >= 0 && (flags & NAMI_TA_FS_CREATE) && (flags & NAMI_TA_FS_EXCL)) {
		return EEXIST;
	}
	if (fi < 0) {
		if ((flags & NAMI_TA_FS_CREATE) == 0u) {
			return ENOENT;
		}
		for (int i = 0; i < FPC_VFS_FILES; i++) {
			if (!v->f[i].name[0]) {
				snprintf(v->f[i].name, FPC_VFS_NAME, "%s", rel);
				fi = i;
				created = 1;
				v->opens++;
				break;
			}
		}
		if (fi < 0) {
			return ENOSPC;
		}
	}
	struct fpc_vfile *f = &v->f[fi];
	if ((flags & NAMI_TA_FS_TRUNC) != 0u) {
		f->len = 0;
	}
	if (len == 0u) {
		return 0;
	}
	uint64_t end = off + (uint64_t)len;
	if (end < off || end > v->max_size) {
		if (created) {
			bzero(f, sizeof(*f));
		}
		return EFBIG;
	}
	if (end > f->cap) {
		uint32_t nc = f->cap ? f->cap : 0x10000u;
		while (nc < end) nc *= 2u;
		if (nc > v->max_size) nc = v->max_size;
		uint8_t *nd = (uint8_t *)kfpcd_alloc_zero(nc);
		if (!nd) {
			if (created) {
				bzero(f, sizeof(*f));
			}
			return ENOSPC;
		}
		if (f->data && f->cap) {
			memcpy(nd, f->data, f->len);
			bzero(f->data, f->cap);
			kfpcd_free(f->data, f->cap);
		}
		f->data = nd;
		f->cap = nc;
	}
	if (off > f->len) {
		bzero(f->data + f->len, (size_t)(off - f->len));
	}
	memcpy(f->data + off, buf, len);
	if (end > f->len) {
		f->len = (uint32_t)end;
	}
	v->writes++;
	v->bytes_written += (uint32_t)len;
	return 0;
}

static int
fpc_vfs_cb_unlink(void *ctx, const char *path)
{
	struct fpc_vfs *v = (struct fpc_vfs *)ctx;
	const char *rel = fpc_vfs_rel(v, path);
	if (rel == NULL || rel[0] == '\0') {
		return EROFS;
	}
	int fi = fpc_vfs_find(v, rel);
	if (fi < 0) {
		return ENOENT;
	}
	struct fpc_vfile *f = &v->f[fi];
	if (f->data && f->cap) {
		bzero(f->data, f->cap);
		kfpcd_free(f->data, f->cap);
	}
	bzero(f, sizeof(*f));
	v->unlinks++;
	return 0;
}

static int
fpc_vfs_cb_rename(void *ctx, const char *from_path, const char *to_path)
{
	struct fpc_vfs *v = (struct fpc_vfs *)ctx;
	const char *r1 = fpc_vfs_rel(v, from_path);
	const char *r2 = fpc_vfs_rel(v, to_path);
	if (r1 == NULL || r1[0] == '\0' || r2 == NULL || r2[0] == '\0') {
		return EROFS;
	}
	if (fpc_vfs_find(v, r1) < 0) {
		return ENOENT;
	}
	if (strcmp(r1, r2) == 0) {
		return 0;
	}
	return fpc_vfs_rename(v, r1, r2) == 0 ? 0 : ENOSPC;
}

static const struct nami_ta_fs_cb fpc_vfs_fs_cb = {
	NAMI_OPS_INIT(NAMI_TA_FS_CB_ABI_VERSION, struct nami_ta_fs_cb),
	.owns_path = fpc_vfs_cb_owns_path,
	.stat      = fpc_vfs_cb_stat,
	.read      = fpc_vfs_cb_read,
	.write     = fpc_vfs_cb_write,
	.unlink    = fpc_vfs_cb_unlink,
	.rename    = fpc_vfs_cb_rename,
};

/* ---- Secure root-0600 file reader for local enrol credentials ---- */
static int
read_file_root0600(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len)
{
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_create(NULL);
	if (ctx == NULL) {
		return ENOMEM;
	}
	int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (err) {
		vfs_context_rele(ctx);
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_type);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_mode);
	err = vnode_getattr(vp, &va, ctx);
	if (err || va.va_type != VREG || !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size > max_len) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return err ? err : EINVAL;
	}
	if (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
	    va.va_uid != 0 || (va.va_mode & 07777) != 0600) {
		FSAY("refused %s: must be root-owned mode 0600", path);
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return EPERM;
	}
	size_t sz = (size_t)va.va_data_size;
	if (sz == 0) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		*buf_out = NULL;
		*len_out = 0;
		return 0;
	}
	uint8_t *buf = (uint8_t *)kfpcd_alloc_zero(sz);
	if (!buf) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return ENOMEM;
	}
	int resid = 0;
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	vfs_context_rele(ctx);
	if (err || resid != 0) {
		bzero(buf, sz);
		kfpcd_free(buf, sz);
		return err ? err : EIO;
	}
	*buf_out = buf;
	*len_out = sz;
	return 0;
}

/* ---- FPC TA protocol wrappers built on core/nami_ta_* ---- */
static int
fpc_ta_send_inplace(uint32_t appid, uint8_t *data, size_t len, const char *tag,
    uint32_t extra_flags, const struct nami_ta_fs_cb *fs, void *fs_ctx)
{
	struct nami_ta_cmd cmd;
	bzero(&cmd, sizeof(cmd));
	cmd.flags = NAMI_TA_CMD_INPLACE | extra_flags;
	cmd.tag = tag;
	cmd.req = data;
	cmd.req_len = len;
	cmd.resp = data;
	cmd.resp_len = len;
	cmd.fs = fs;
	cmd.fs_ctx = fs_ctx;
	return nami_ta_send(appid, &cmd);
}

static int
fpc_sensor_cmd(uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *status)
{
	static const uint32_t retry_ms[] = { 10, 20 };
	for (int t = 0;; t++) {
		put_u32(d + 0, 10); put_u32(d + 4, cmd); put_u32(d + 8, 0);
		int rc = fpc_ta_send_inplace(appid, d, FPC_SENSOR_LEN, "fpc/g10", 0u, NULL, NULL);
		if (rc) return rc;
		*status = (int32_t)rd_u32(d + 8);
		if (*status != FPC_TA_BUSY || t == 2) {
			return *status ? FPC_R_TA_STATUS : 0;
		}
		sleep_ms(retry_ms[t]);
	}
}

static int
fpc_bio_cmd(uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *status)
{
	put_u32(d + 0, 11); put_u32(d + 4, cmd); put_u32(d + 8, 0);
	int r = fpc_ta_send_inplace(appid, d, FPC_SENSOR_LEN, "fpc/g11", 0u, NULL, NULL);
	*status = (int32_t)rd_u32(d + 8);
	return r;
}

static int
fpc_get_ids(uint32_t appid, uint32_t out[5], uint32_t *count, int32_t *status)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	put_u32(d + 0xc, 5);
	int r = fpc_bio_cmd(appid, d, 7, status);
	if (r) return r;
	uint32_t n = rd_u32(d + 0xc);
	if (n > 5) n = 5;
	for (uint32_t i = 0; i < n; i++) out[i] = rd_u32(d + 0x10 + 4 * i);
	*count = n;
	return 0;
}

static int
fpc_delete_id(uint32_t appid, uint32_t fid)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	put_u32(d + 0xc, fid);
	int r = fpc_bio_cmd(appid, d, 8, &st);
	return r ? r : st ? 5 : 0;
}

static int
fpc_set_auth_challenge(uint32_t fpc_appid, uint64_t challenge, int32_t *ta_status)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	put_u32(d, 3); put_u32(d + 4, 1); put_u64(d + 0x10, challenge);
	int r = fpc_ta_send_inplace(fpc_appid, d, FPC_SENSOR_LEN, "fpc/set_auth_ch", 0u, NULL, NULL);
	*ta_status = (int32_t)rd_u32(d + 8);
	bzero(d, sizeof(d));
	return r;
}

static int
fpc_get_auth_result(uint32_t fpc_appid, uint8_t hat[FPC_HAT_LEN], int32_t *ta_status)
{
	uint8_t d[0x10 + FPC_HAT_LEN] = { 0 };
	put_u32(d, 3); put_u32(d + 4, 4); put_u32(d + 0xc, FPC_HAT_LEN);
	int r = fpc_ta_send_inplace(fpc_appid, d, sizeof(d), "fpc/get_auth_res", 0u, NULL, NULL);
	*ta_status = (int32_t)rd_u32(d + 8);
	if (!r && !*ta_status) memcpy(hat, d + 0x10, FPC_HAT_LEN);
	bzero(d, sizeof(d));
	return r;
}

static void
fpc_hat_parse(const uint8_t t[FPC_HAT_LEN], struct fpc_hat_info *i)
{
	bzero(i, sizeof(*i));
	i->version = t[0];
	for (int k = 8; k >= 1; k--) i->challenge = (i->challenge << 8) | t[k];
	for (int k = 16; k >= 9; k--) i->user_id = (i->user_id << 8) | t[k];
	for (int k = 24; k >= 17; k--) i->authenticator_id = (i->authenticator_id << 8) | t[k];
	i->authenticator_type = ((uint32_t)t[25] << 24) | ((uint32_t)t[26] << 16) | ((uint32_t)t[27] << 8) | t[28];
	for (int k = 29; k <= 36; k++) i->timestamp = (i->timestamp << 8) | t[k];
}

static int
fpc_db_cmd(uint32_t fpc_appid, uint32_t id, const char *path, struct fpc_vfs *v, int32_t *ta_status)
{
	uint8_t d[0x200] = { 0 };
	size_t pl = strlen(path) + 1;
	*ta_status = 0;
	if ((id != FPC_DB_LOAD && id != FPC_DB_STORE) || pl > sizeof(d) - 0x10) {
		return 1;
	}
	v->opens = v->reads = v->writes = v->unlinks = v->refused = 0;
	v->bytes_read = v->bytes_written = 0;
	put_u32(d, 2); put_u32(d + 4, id); put_u32(d + 0xc, (uint32_t)pl);
	memcpy(d + 0x10, path, pl);
	int r = fpc_ta_send_inplace(fpc_appid, d, 0x10 + pl,
	    id == FPC_DB_STORE ? "fpc/db_store" : "fpc/db_load",
	    NAMI_TA_CMD_SERVICES, &fpc_vfs_fs_cb, v);
	*ta_status = (int32_t)rd_u32(d + 8);
	bzero(d, sizeof(d));
	return r;
}

static int
fpc_authorize_enrol(uint32_t fpc_appid, int32_t *ta_status)
{
	uint8_t *pwbuf = NULL;
	size_t pwlen = 0;
	*ta_status = 0;
	if (read_file_root0600(FPC_GK_PW_PATH, &pwbuf, &pwlen, 128) != 0) {
		FSAY("authorize_enrol: cannot read credential password file");
		return 5;
	}
	char pw[80] = { 0 };
	size_t n = pwlen < sizeof(pw) - 1 ? pwlen : sizeof(pw) - 1;
	memcpy(pw, pwbuf, n);
	bzero(pwbuf, pwlen);
	kfpcd_free(pwbuf, pwlen);
	while (n > 0 && (pw[n - 1] == '\n' || pw[n - 1] == '\r')) pw[--n] = 0;
	if (n < 8 || n >= 64) {
		bzero(pw, sizeof(pw));
		return 5;
	}

	uint32_t km = 0;
	int rc = 1;
	if (nami_ta_lookup("keymaster64", &km) != 0) {
		bzero(pw, sizeof(pw));
		return 1;
	}

	uint8_t req[0x40] = { 0 }, rsp[0x3c0] = { 0 }, d[0x400] = { 0 }, hat[FPC_HAT_LEN] = { 0 };
	uint8_t *gk_req = NULL;
	uint8_t gk_rsp[0x100] = { 0 };
	uint8_t *handle = NULL;
	size_t hl = 0;

	/* Step 1: fetch HMAC auth-token key from keymaster64 (0x205) */
	rc = 2;
	put_u32(req, 0x205); put_u32(req + 4, 2);
	struct nami_ta_cmd km_cmd;
	bzero(&km_cmd, sizeof(km_cmd));
	km_cmd.flags = NAMI_TA_CMD_SERVICES;
	km_cmd.tag = "km/get_auth_key";
	km_cmd.req = req;
	km_cmd.req_len = sizeof(req);
	km_cmd.resp = rsp;
	km_cmd.resp_len = sizeof(rsp);
	int r = nami_ta_send(km, &km_cmd);
	int32_t kst = (int32_t)rd_u32(rsp);
	uint32_t koff = rd_u32(rsp + 4), klen = rd_u32(rsp + 8);
	if (r || kst || !klen || klen > sizeof(d) - 0x10 || koff > sizeof(rsp) || klen > sizeof(rsp) - koff) {
		*ta_status = r ? -1 : kst;
		goto out;
	}

	/* Step 2: deliver auth-token key to FPC TA ({3, 5}) */
	rc = 3;
	put_u32(d, 3); put_u32(d + 4, 5); put_u32(d + 0xc, klen);
	memcpy(d + 0x10, rsp + koff, klen);
	bzero(rsp, sizeof(rsp));
	r = fpc_ta_send_inplace(fpc_appid, d, 0x10 + klen, "fpc/init_hw_auth", NAMI_TA_CMD_SERVICES, NULL, NULL);
	*ta_status = (int32_t)rd_u32(d + 8);
	bzero(d, sizeof(d));
	if (r || *ta_status) goto out;

	/* Step 3: request enrolment challenge from FPC TA ({3, 2}) */
	rc = 4;
	put_u32(d, 3); put_u32(d + 4, 2);
	r = fpc_ta_send_inplace(fpc_appid, d, FPC_SENSOR_LEN, "fpc/get_enrol_ch", NAMI_TA_CMD_SERVICES, NULL, NULL);
	uint64_t ch = (uint64_t)rd_u32(d + 0x10) | ((uint64_t)rd_u32(d + 0x14) << 32);
	*ta_status = (int32_t)rd_u32(d + 8);
	bzero(d, sizeof(d));
	if (r || *ta_status || !ch) goto out;

	/* Step 4: verify Gatekeeper handle to mint 69-byte HAT (0x1002) */
	rc = 5;
	if (read_file_root0600(FPC_GK_HANDLE_PATH, &handle, &hl, 512) != 0) {
		FSAY("authorize_enrol: cannot read credential handle file");
		goto out;
	}
	uint32_t plen = (uint32_t)strlen(pw);
	uint32_t gk_req_len = 0x20 + (uint32_t)hl + plen;
	if (gk_req_len > 0x400) {
		goto out;
	}
	gk_req = (uint8_t *)kfpcd_alloc_zero(0x400);
	if (!gk_req) {
		goto out;
	}
	put_u32(gk_req + 0, 0x1002);
	put_u32(gk_req + 4, FPC_GK_UID);
	put_u64(gk_req + 8, ch);
	put_u32(gk_req + 0x10, 0x20);
	put_u32(gk_req + 0x14, (uint32_t)hl);
	put_u32(gk_req + 0x18, 0x20 + (uint32_t)hl);
	put_u32(gk_req + 0x1c, plen);
	memcpy(gk_req + 0x20, handle, hl);
	memcpy(gk_req + 0x20 + hl, pw, plen);
	bzero(handle, hl);
	kfpcd_free(handle, hl);
	handle = NULL;
	hl = 0;

	bzero(&km_cmd, sizeof(km_cmd));
	km_cmd.flags = NAMI_TA_CMD_SERVICES | NAMI_TA_CMD_AUTH_WRITE;
	km_cmd.tag = "gk/verify";
	km_cmd.req = gk_req;
	km_cmd.req_len = gk_req_len;
	km_cmd.resp = gk_rsp;
	km_cmd.resp_len = sizeof(gk_rsp);
	r = nami_ta_send(km, &km_cmd);
	bzero(gk_req, 0x400);
	kfpcd_free(gk_req, 0x400);
	gk_req = NULL;

	int32_t gst = (int32_t)rd_u32(gk_rsp);
	uint32_t hoff = rd_u32(gk_rsp + 4), hlen = rd_u32(gk_rsp + 8);
	if (r || gst || hlen != FPC_HAT_LEN || hoff > sizeof(gk_rsp) || hlen > sizeof(gk_rsp) - hoff) {
		goto out;
	}
	memcpy(hat, gk_rsp + hoff, FPC_HAT_LEN);
	bzero(gk_rsp, sizeof(gk_rsp));

	/* Step 5: authorize enrolment in FPC TA ({3, 3}) */
	rc = 6;
	bzero(d, sizeof(d));
	put_u32(d, 3); put_u32(d + 4, 3); put_u32(d + 0xc, FPC_HAT_LEN);
	memcpy(d + 0x10, hat, FPC_HAT_LEN);
	r = fpc_ta_send_inplace(fpc_appid, d, 0x10 + FPC_HAT_LEN, "fpc/authorize_enrol",
	    NAMI_TA_CMD_SERVICES, NULL, NULL);
	*ta_status = (int32_t)rd_u32(d + 8);
	if (!r && !*ta_status) rc = 0;
out:
	if (handle) { bzero(handle, hl); kfpcd_free(handle, hl); }
	if (gk_req) { bzero(gk_req, 0x400); kfpcd_free(gk_req, 0x400); }
	bzero(pw, sizeof(pw));
	bzero(hat, sizeof(hat));
	bzero(d, sizeof(d));
	bzero(req, sizeof(req));
	bzero(rsp, sizeof(rsp));
	bzero(gk_rsp, sizeof(gk_rsp));
	return rc;
}

/* ---- HAL capture loop (uses nami_fpc_* IRQ hooks via core/nami_touchid.h) ---- */
static uint32_t g_storm_base = 0xffffffffu;
static uint64_t g_storm_t_ms;

static int
fpc_irq_storm(void)
{
	uint32_t v = (uint32_t)nami_bio_irq_ctl(NAMI_BIO_IRQ_COUNT, 0);
	uint64_t now = now_ms();
	int storm = 0;
	uint32_t dv = 0;
	uint64_t dt = 0;
	lck_mtx_lock(fpc_storm_lock);
	if (g_storm_base == 0xffffffffu || now - g_storm_t_ms >= 1000) {
		g_storm_base = v;
		g_storm_t_ms = now;
	} else if (v - g_storm_base > FPC_STORM_IRQS) {
		dv = v - g_storm_base;
		dt = now - g_storm_t_ms;
		g_storm_base = v;
		g_storm_t_ms = now;
		storm = 1;
	}
	lck_mtx_unlock(fpc_storm_lock);
	if (storm) {
		FSAY("IRQ storm: +%u in %llu ms", dv, (unsigned long long)dt);
	}
	return storm;
}

static int
fpc_hal_wait(const struct fpc_hal_cb *cb, uint64_t t0_ms, long deadline_ms, long cap_ms)
{
	uint64_t tw = now_ms();
	uint32_t c0 = (uint32_t)nami_bio_irq_ctl(NAMI_BIO_IRQ_COUNT, 0);
	for (;;) {
		if (fpc_irq_storm()) return -3;
		if (cb && cb->stop && cb->stop(cb->ctx)) {
			return nami_bio_irq_ctl(NAMI_BIO_IRQ_LEVEL, 0) ? 1 : -2;
		}
		if ((uint32_t)nami_bio_irq_ctl(NAMI_BIO_IRQ_COUNT, 0) != c0) return 1;
		long left = deadline_ms ? (deadline_ms - (long)(now_ms() - t0_ms)) : 0x7fffffff;
		if (cap_ms > 0 && cap_ms - (long)(now_ms() - tw) < left) {
			left = cap_ms - (long)(now_ms() - tw);
		}
		if (left <= 0) {
			return nami_bio_irq_ctl(NAMI_BIO_IRQ_LEVEL, 0) ? 1 : 0;
		}
		long edge_sl = (cb && cb->edge_ms > 0) ? cb->edge_ms : 500;
		int hit = (int)nami_bio_irq_ctl(NAMI_BIO_IRQ_WAIT_EDGE, left < edge_sl ? (int)left : (int)edge_sl);
		if (hit == 1 || hit == 2) return 1;
		if (hit < 0) return -1;
		if ((uint32_t)nami_bio_irq_ctl(NAMI_BIO_IRQ_COUNT, 0) != c0) return 1;
	}
}

static int
fpc_hal_cmd(const struct fpc_hal_cb *cb, uint32_t appid, uint8_t *d, uint32_t cmd, int32_t *st)
{
	if (cb && cb->lock) cb->lock(cb->ctx);
	int r = fpc_sensor_cmd(appid, d, cmd, st);
	if (cb && cb->unlock) cb->unlock(cb->ctx);
	return r;
}

static int
fpc_capture_hal(uint32_t appid, long deadline_ms, const struct fpc_hal_cb *cb, int32_t *st4, int *rounds)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0, st5 = 0;
	uint64_t t0 = now_ms();
	*st4 = 0;
	for (int round = 1;; round++) {
		if (rounds) *rounds = round;
		bzero(d, sizeof(d));
		d[0xc] = 1;
		int r = fpc_hal_cmd(cb, appid, d, 2, &st);
		if (r) { *st4 = st; return FPC_HAL_ERR; }
		uint64_t ta = now_ms();
		int hit = fpc_hal_wait(cb, t0, deadline_ms, 0);
		long up_ms = (long)(now_ms() - ta);
		if (hit == -3) {
			if (nami_bio_irq_ctl(NAMI_BIO_IRQ_LEVEL, 0)) fpc_hal_cmd(cb, appid, d, 1, &st);
			fpc_hal_cmd(cb, appid, d, 5, &st5);
			return FPC_HAL_STORM;
		}
		if (hit <= 0) {
			fpc_hal_cmd(cb, appid, d, 5, &st5);
			if (hit == -1) return FPC_HAL_ERR;
			return hit == -2 ? FPC_HAL_CANCEL : FPC_HAL_TIMEOUT;
		}
		r = fpc_hal_cmd(cb, appid, d, 1, &st);
		if (cb && cb->finger_up) cb->finger_up(cb->ctx);
		if (r && r != FPC_R_TA_STATUS) { *st4 = st; fpc_hal_cmd(cb, appid, d, 5, &st5); return FPC_HAL_ERR; }
		if (cb && cb->stop && cb->stop(cb->ctx)) { fpc_hal_cmd(cb, appid, d, 5, &st5); return FPC_HAL_CANCEL; }
		uint64_t t_down = now_ms();
		int tries, why = 0;
		for (tries = 1; tries <= 4; tries++) {
			r = fpc_hal_cmd(cb, appid, d, 3, &st);
			if (r && r != FPC_R_TA_STATUS) { why = 3; break; }
			hit = fpc_hal_wait(cb, t0, deadline_ms, cb ? cb->cap3_ms : 0);
			if (hit <= 0) {
				why = hit == -3 ? 4 : hit == -2 ? 2 : hit == -1 ? 3 : 1;
				break;
			}
			int r4 = fpc_hal_cmd(cb, appid, d, 4, st4);
			if (r4 && r4 != FPC_R_TA_STATUS) { why = 3; break; }
			if (cb && cb->finger_down) cb->finger_down(cb->ctx);
			if (*st4 != 3 || (cb && cb->stop && cb->stop(cb->ctx))) break;
		}
		if (why != 2) {
			FSAY("capture r%d: up=%ldms down=%ldms tries=%d why=%d st4=%d",
			    round, up_ms, (long)(now_ms() - t_down), tries > 4 ? 4 : tries, why, *st4);
		}
		if (!why && *st4 == 0) return FPC_HAL_GOOD;
		if (why == 4 && nami_bio_irq_ctl(NAMI_BIO_IRQ_LEVEL, 0)) fpc_hal_cmd(cb, appid, d, 4, &st5);
		fpc_hal_cmd(cb, appid, d, 5, &st5);
		if (why == 4) return FPC_HAL_STORM;
		if (why == 2) return FPC_HAL_CANCEL;
		if (why == 3) return FPC_HAL_ERR;
		if (!why && *st4 < 0) return FPC_HAL_FPCERR;
		if (cb && cb->retry) cb->retry(cb->ctx, why ? 3 : *st4);
		if (deadline_ms && (long)(now_ms() - t0) >= deadline_ms) return FPC_HAL_TIMEOUT;
	}
}

static int
file_exists(const char *path)
{
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_create(NULL);
	if (ctx == NULL) {
		return 0;
	}
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) == 0) {
		vnode_close(vp, FREAD, ctx);
		vfs_context_rele(ctx);
		return 1;
	}
	vfs_context_rele(ctx);
	return 0;
}

static void
ev_send2(unsigned code, int32_t status, uint32_t fid, int32_t score, uint32_t remaining, uint32_t samples,
    uint32_t flags, uint32_t op, uint32_t pct, int32_t hat_st)
{
	struct fpcd_event ev;
	bzero(&ev, sizeof(ev));
	ev.magic = FPCD_EV_MAGIC;
	ev.version = FPCD_ABI_VERSION;
	ev.code = (uint16_t)code;
	lck_mtx_lock(st_mx);
	ev.evseq = ++S.evseq;
	ev.op_gen = S.gen;
	if (code == FPCD_EV_TEMPLATES) {
		ev.n = S.nids;
		memcpy(ev.ids, S.ids, sizeof(ev.ids));
	}
	lck_mtx_unlock(st_mx);
	ev.status = status;
	ev.fid = fid;
	ev.score = score;
	ev.remaining = remaining;
	ev.samples = samples;
	ev.flags = flags;
	ev.op = op;
	ev.percent = pct;
	ev.hat_status = hat_st;
	struct nami_bio_kbackend_msg kmsg = {
		.cmd_or_subtype = fpcd_ev_subtype(code),
		.cbuf           = (const uint8_t *)&ev,
		.len            = (uint32_t)sizeof(ev),
	};
	(void)nami_bio_kbackend_io(NAMI_BIO_KB_IO_EVENT, &kmsg);
}

static void
ev_send(unsigned code, int32_t status, uint32_t fid, int32_t score, uint32_t remaining, uint32_t samples, uint32_t flags)
{
	lck_mtx_lock(st_mx);
	uint32_t op = (uint32_t)S.op;
	lck_mtx_unlock(st_mx);
	ev_send2(code, status, fid, score, remaining, samples, flags, op, 0, 0);
}

/* ---- TA helpers (caller holds ta_mx) ---- */
static void
dbid_refresh(void)
{
	if (!g_appid) return;
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	if (fpc_bio_cmd(g_appid, d, 10, &st) == 0 && st == 0) {
		uint64_t id = (uint64_t)rd_u32(d + 0x10) | ((uint64_t)rd_u32(d + 0x14) << 32);
		lck_mtx_lock(st_mx);
		S.dbid = id;
		S.dbid_valid = 1;
		lck_mtx_unlock(st_mx);
	}
}

static int
ids_refresh(void)
{
	if (!g_appid) return -1;
	uint32_t list[5] = { 0 }, n = 0;
	int32_t st = 0;
	if (fpc_get_ids(g_appid, list, &n, &st) != 0 || st != 0) return -1;
	lck_mtx_lock(st_mx);
	S.nids = n;
	memcpy(S.ids, list, sizeof(S.ids));
	S.ids_valid = 1;
	lck_mtx_unlock(st_mx);
	return 0;
}

static int
fid_listed(uint32_t fid)
{
	int found = 0;
	lck_mtx_lock(st_mx);
	for (uint32_t i = 0; i < S.nids && i < 5; i++) {
		if (S.ids[i] == fid) { found = 1; break; }
	}
	lck_mtx_unlock(st_mx);
	return found;
}

static int
ta_set_gid(uint32_t gid, int32_t *st)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	put_u32(d + 0xc, gid);
	return fpc_bio_cmd(g_appid, d, 9, st);
}

static int
ta_load_empty_db(int32_t *st)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	return fpc_bio_cmd(g_appid, d, 6, st);
}

static int
ta_sensor_init(void)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	int r = fpc_sensor_cmd(g_appid, d, 0, &st);
	if (r && r != FPC_R_TA_STATUS) return r;
	bzero(d, sizeof(d));
	r = fpc_sensor_cmd(g_appid, d, 5, &st);
	if (r && r != FPC_R_TA_STATUS) return r;
	g_sensor_ok = 1;
	return 0;
}

static void
auth_challenge_set(void)
{
	int32_t st = 0;
	read_random(&g_auth_challenge, sizeof(g_auth_challenge));
	if (!g_auth_challenge) g_auth_challenge = 1;
	(void)fpc_set_auth_challenge(g_appid, g_auth_challenge, &st);
}

static int32_t
fpcd_verify_hat(void)
{
	uint8_t hat[FPC_HAT_LEN] = { 0 };
	int32_t st = 0;
	uint64_t ch = g_auth_challenge;
	g_auth_challenge = 0;
	if (fpc_get_auth_result(g_appid, hat, &st) != 0 || st != 0) {
		return FPCD_HAT_NONE;
	}
	struct fpc_hat_info hi;
	fpc_hat_parse(hat, &hi);
	bzero(hat, sizeof(hat));
	if (hi.version != 0 || hi.authenticator_type != 2 || hi.challenge != ch) {
		return FPCD_HAT_BAD;
	}
	/* Same policy as sweetfpcd built-in "none" verifier (kern.sweet_mesa_match=2 accepts unverified HAT) */
	return FPCD_HAT_NO_VERIFIER;
}

static int
match_deliver_as(unsigned code, int32_t ta_st, uint32_t fid, int32_t score, uint32_t attempts, int32_t hat)
{
	int listed = fid_listed(fid);
	int allow = file_exists(ALLOW_MATCH_PATH);
	if (!listed) {
		lck_mtx_lock(st_mx); S.withheld++; lck_mtx_unlock(st_mx);
		ev_send2(FPCD_EV_MATCH_WITHHELD, ta_st, fid, score, 0, attempts, FPCD_MW_UNKNOWN_FID, OP_MATCH, 0, hat);
		return 0;
	}
	if (!allow) {
		lck_mtx_lock(st_mx); S.withheld++; lck_mtx_unlock(st_mx);
		ev_send2(FPCD_EV_MATCH_WITHHELD, ta_st, fid, score, 0, attempts, FPCD_MW_NO_ALLOW_FILE, OP_MATCH, 0, hat);
		return 0;
	}
	uint32_t mflags = (hat == FPCD_HAT_VERIFIED) ? FPCD_MF_HAT_VERIFIED : 0;
	lck_mtx_lock(st_mx);
	S.matches++;
	bzero(&S.last_match, sizeof(S.last_match));
	S.last_match.magic = FPCD_EV_MAGIC;
	S.last_match.version = FPCD_ABI_VERSION;
	S.last_match.code = (uint16_t)code;
	S.last_match.op_gen = S.gen;
	S.last_match.status = ta_st;
	S.last_match.fid = fid;
	S.last_match.score = score;
	S.last_match.samples = attempts;
	S.last_match.flags = mflags;
	S.last_match.op = OP_MATCH;
	S.last_match.hat_status = hat;
	S.have_last_match = 1;
	lck_mtx_unlock(st_mx);
	ev_send2(code, ta_st, fid, score, 0, attempts, mflags, OP_MATCH, 0, hat);
	return 1;
}

/* ---- Capture callbacks & ops ---- */
struct capctx { uint32_t gen; };

static int
cancelled(uint32_t gen)
{
	lck_mtx_lock(st_mx);
	int c = g_stop || S.gen != gen || S.op == OP_NONE;
	lck_mtx_unlock(st_mx);
	return c;
}

static void
finger_set(int on)
{
	lck_mtx_lock(st_mx);
	int prev = S.finger_on;
	S.finger_on = on;
	if (!on && prev) {
		S.up_seq++;
	}
	lck_mtx_unlock(st_mx);
	if (on != prev) {
		ev_send(on ? FPCD_EV_FINGER_DOWN : FPCD_EV_FINGER_UP, 0, 0, 0, 0, 0, 0);
	}
}

static int cap_stop(void *c) { return cancelled(((struct capctx *)c)->gen); }
static void cap_lock(void *c) { (void)c; lck_mtx_lock(ta_mx); }
static void cap_unlock(void *c) { (void)c; lck_mtx_unlock(ta_mx); }
static void cap_finger_up(void *c) { (void)c; finger_set(0); }
static void cap_finger_down(void *c) { (void)c; finger_set(1); }
static void cap_retry(void *c, int32_t st4) {
	(void)c;
	lck_mtx_lock(st_mx);
	int on = S.finger_on;
	lck_mtx_unlock(st_mx);
	if (st4 == 2 || (st4 == 3 && on)) {
		ev_send(FPCD_EV_IMAGE, st4, 0, 0, 0, 0, 0);
	}
}

static int
capture_once(uint32_t gen, int32_t *st4, long deadline_ms)
{
	struct capctx ctx = { .gen = gen };
	struct fpc_hal_cb cb;
	bzero(&cb, sizeof(cb));
	cb.ctx = &ctx;
	cb.slice_ms = 50;
	cb.cap3_ms = 0;
	lck_mtx_lock(st_mx);
	if (S.wakedet && S.op == OP_DETECT && S.gen == gen) {
		cb.edge_ms = 2000;
	} else {
		cb.edge_ms = 500;
	}
	lck_mtx_unlock(st_mx);
	cb.stop = cap_stop;
	cb.finger_up = cap_finger_up;
	cb.finger_down = cap_finger_down;
	cb.retry = cap_retry;
	cb.lock = cap_lock;
	cb.unlock = cap_unlock;

	int rounds = 0;
	lck_mtx_lock(st_mx); S.captures++; lck_mtx_unlock(st_mx);
	int r = fpc_capture_hal(g_appid, deadline_ms, &cb, st4, &rounds);
	if (r == FPC_HAL_GOOD) {
		lck_mtx_lock(st_mx); S.good_images++; lck_mtx_unlock(st_mx);
		finger_set(1);
	}
	return r;
}

static int
bio_update_template(void)
{
	uint8_t d[FPC_SENSOR_LEN] = { 0 };
	int32_t st = 0;
	int r = fpc_bio_cmd(g_appid, d, 4, &st);
	if (!r && !st && rd_u32(d + 0xc) != 0) {
		ids_refresh();
		dbid_refresh();
		return 1;
	}
	return 0;
}

static void
run_enrol(uint32_t gen)
{
	/* Wait up to 5 s for JOB_ENROL_BEGIN to finish */
	uint64_t t0 = now_ms();
	while (!cancelled(gen)) {
		lck_mtx_lock(st_mx);
		int ready = S.enrol_ready, err = S.enrol_auth_err;
		lck_mtx_unlock(st_mx);
		if (ready) break;
		if (err || now_ms() - t0 > 5000) {
			ev_send(FPCD_EV_ENROL_FAILED, err ? FPCD_E_NOTAUTH : FPCD_E_IO, 0, 0, 0, 0,
			    err ? FPCD_EF_END_UNAUTH : 0);
			return;
		}
		sleep_ms(20);
	}
	uint32_t samples = 0;
	while (!cancelled(gen)) {
		int32_t st4 = 0;
		int cr = capture_once(gen, &st4, 120000);
		if (cr == FPC_HAL_CANCEL) return;
		if (cr == FPC_HAL_TIMEOUT) { ev_send(FPCD_EV_OP_TIMEOUT, 0, 0, 0, 0, samples, 0); return; }
		if (cr != FPC_HAL_GOOD) { ev_send(FPCD_EV_ERROR, st4, 0, 0, 0, samples, 0); return; }

		uint8_t d[FPC_SENSOR_LEN] = { 0 };
		int32_t est = 0;
		lck_mtx_lock(ta_mx);
		int r = fpc_bio_cmd(g_appid, d, 1, &est);
		lck_mtx_unlock(ta_mx);
		if (r) { ev_send(FPCD_EV_ERROR, r, 0, 0, 0, samples, 0); return; }

		uint32_t rem = rd_u32(d + 0xc);
		if (est == 0 || est == 1 || est == 5) samples++;
		uint32_t pct = (est == 0) ? 100 : (samples + rem ? (samples * 100) / (samples + rem) : 0);
		if (pct > 100) pct = 100;
		FSAY("enrol: est=%d rem=%u samples=%u pct=%u", est, rem, samples, pct);
		if (est == 0) {
			ev_send2(FPCD_EV_ENROL_PROGRESS, 0, 0, 0, 0, samples, 0, OP_ENROL, 100, 0);
			uint8_t ed[FPC_SENSOR_LEN] = { 0 };
			int32_t endst = 0;
			lck_mtx_lock(ta_mx);
			int er = fpc_bio_cmd(g_appid, ed, 2, &endst);
			uint32_t fid = rd_u32(ed + 0xc);
			ids_refresh();
			dbid_refresh();
			if (er || endst) {
				/* Remove any stray unauthorised template left behind by the TA */
				uint32_t stray[5] = { 0 }, ns = 0;
				lck_mtx_lock(st_mx);
				for (uint32_t i = 0; i < S.nids && i < 5; i++) {
					int old = 0;
					for (uint32_t j = 0; j < S.pre_n && j < 5; j++) {
						if (S.pre_ids[j] == S.ids[i]) old = 1;
					}
					if (!old) stray[ns++] = S.ids[i];
				}
				lck_mtx_unlock(st_mx);
				for (uint32_t i = 0; i < ns; i++) {
					(void)fpc_delete_id(g_appid, stray[i]);
				}
				if (ns) {
					ids_refresh();
					dbid_refresh();
				}
			}
			lck_mtx_unlock(ta_mx);
			if (er || endst || !fid) {
				ev_send(FPCD_EV_ENROL_FAILED, endst == -1 ? FPCD_E_NOTAUTH : (endst ? endst : FPCD_E_IO),
				    0, 0, 0, samples, endst == -1 ? FPCD_EF_END_UNAUTH : 0);
				ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			} else {
				ev_send2(FPCD_EV_ENROL_DONE, 0, fid, 0, 0, samples, 0, OP_ENROL, 100, 0);
				ev_send(FPCD_EV_TEMPLATES, 0, fid, 0, 0, 0, 0);
			}
			return;
		}
		if (est == 1 || est == 4 || est == 5 || est == 6) {
			ev_send2(FPCD_EV_ENROL_PROGRESS, est, 0, 0, rem, samples, 0, OP_ENROL, pct, 0);
		} else {
			ev_send(FPCD_EV_ENROL_FAILED, est, 0, 0, rem, samples, 0);
			return;
		}
	}
}

static void
run_match(uint32_t gen)
{
	uint32_t attempts = 0, last_up = 0, io_touch = 0;
	int have_last = 0, io_retries = 0;

	lck_mtx_lock(st_mx);
	int ext = S.extend;
	int use_held = (!ext && S.held_image && now_ms() - S.held_at <= 1500);
	S.held_image = 0;
	int pm = S.prematched && !ext;
	if (pm) {
		have_last = 1;
		last_up = S.pm_up;
		use_held = 0;
	}
	S.prematched = 0;
	lck_mtx_unlock(st_mx);

	while (!cancelled(gen)) {
		if (use_held) {
			use_held = 0;
			finger_set(1);
		} else {
			int32_t st4 = 0;
			int cr = capture_once(gen, &st4, 120000);
			if (cr == FPC_HAL_CANCEL) return;
			if (cr == FPC_HAL_TIMEOUT) { ev_send(FPCD_EV_OP_TIMEOUT, 0, 0, 0, 0, attempts, 0); return; }
			if (cr != FPC_HAL_GOOD) { ev_send(FPCD_EV_ERROR, st4, 0, 0, 0, attempts, 0); return; }
		}

		lck_mtx_lock(st_mx);
		uint32_t up_now = S.up_seq;
		int same_touch = have_last && up_now == last_up;
		lck_mtx_unlock(st_mx);
		if (up_now != io_touch) {
			io_touch = up_now;
			io_retries = 0;
		}
		if (same_touch) {
			FSAY("match: same_touch drop (up=%u ext=%d)", up_now, ext);
			continue;
		}

		int reident_left = 1;
		for (;;) {
			uint8_t d[FPC_SENSOR_LEN] = { 0 };
			int32_t ist = 0;
			lck_mtx_lock(ta_mx);
			auth_challenge_set();
			int r = fpc_bio_cmd(g_appid, d, 3, &ist);
			uint32_t fid = rd_u32(d + 0xc);
			uint32_t tres = rd_u32(d + 0x1c);
			int32_t score = (int32_t)rd_u32(d + 0x20);
			int is_match = (!r && ist == 0 && (tres != 0 || fid != 0));
			int32_t hat = is_match ? fpcd_verify_hat() : FPCD_HAT_NONE;
			g_auth_challenge = 0;
			lck_mtx_unlock(ta_mx);

			if (r) { ev_send(FPCD_EV_ERROR, r, 0, 0, 0, attempts, 0); return; }
			FSAY("identify: ist=%d fid=%#x score=%d cov=%u qual=%u tres=%u ext=%d",
			    ist, fid, score, rd_u32(d + 0x10), rd_u32(d + 0x14), tres, ext);
			if (ist == -6 && reident_left > 0 && !cancelled(gen)) {
				reident_left--;
				continue;
			}
			if (ist == -6 && io_retries < 2 && !cancelled(gen)) {
				io_retries++;
				sleep_ms(80);
				break; /* re-capture without counting as a failed attempt */
			}
			attempts++;
			if (ist == 0 && tres == 0 && fid == 0) {
				/* TA no-match (status 0, result 0, fid 0): keep MatchMode running for next touch after lift */
				lck_mtx_lock(st_mx);
				S.nomatches++;
				last_up = S.up_seq;
				lck_mtx_unlock(st_mx);
				have_last = 1;
				ev_send2(FPCD_EV_NOMATCH, 0, 0, score, 0, attempts, 0, OP_MATCH, 0, 0);
				lck_mtx_lock(ta_mx);
				int tpl_upd = bio_update_template();
				lck_mtx_unlock(ta_mx);
				if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
				break;
			}
			if (ist == 0) {
				int delivered = match_deliver_as(FPCD_EV_MATCH, 0, fid, score, attempts, hat);
				/* Update template AFTER delivering match so unlock latency is not delayed */
				lck_mtx_lock(ta_mx);
				int tpl_upd = bio_update_template();
				lck_mtx_unlock(ta_mx);
				if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, fid, 0, 0, 0, 0);
				/* SYS-05: a withheld match reaches iOS as a no-match, so the op goes on as after one */
				if (!ext && delivered) return;
				/* Extend-enrolment (Settings phase 2): keep matching one result per touch until Cancel */
				lck_mtx_lock(st_mx);
				last_up = S.up_seq;
				lck_mtx_unlock(st_mx);
				have_last = 1;
				break;
			}
			lck_mtx_lock(st_mx);
			S.nomatches++;
			last_up = S.up_seq;
			lck_mtx_unlock(st_mx);
			have_last = 1;
			ev_send2(FPCD_EV_NOMATCH, ist, fid, score, 0, attempts, 0, OP_MATCH, 0, 0);
			if (ist > 0) {
				lck_mtx_lock(ta_mx);
				int tpl_upd = bio_update_template();
				lck_mtx_unlock(ta_mx);
				if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			}
			break;
		}
	}
}

static void
prematch_attempt(uint32_t gen)
{
	lck_mtx_lock(st_mx);
	uint32_t up = S.up_seq;
	int same = S.pm_have && S.pm_up == up;
	lck_mtx_unlock(st_mx);
	if (same) {
		sleep_ms(40);
		return;
	}
	for (int pass = 0; pass < 2 && !cancelled(gen); pass++) {
		uint8_t d[FPC_SENSOR_LEN] = { 0 };
		int32_t ist = 0;
		lck_mtx_lock(ta_mx);
		auth_challenge_set();
		int r = fpc_bio_cmd(g_appid, d, 3, &ist);
		uint32_t fid = rd_u32(d + 0xc);
		uint32_t cov = rd_u32(d + 0x10);
		uint32_t tres = rd_u32(d + 0x1c);
		int32_t score = (int32_t)rd_u32(d + 0x20);
		int is_match = (!r && ist == 0 && (tres != 0 || fid != 0));
		int32_t hat = is_match ? fpcd_verify_hat() : FPCD_HAT_NONE;
		g_auth_challenge = 0;
		lck_mtx_unlock(ta_mx);
		if (r || cancelled(gen)) return;
		if (ist == -6 && pass == 0) {
			continue;
		}
		lck_mtx_lock(st_mx);
		S.pm_have = 1;
		S.pm_up = up;
		lck_mtx_unlock(st_mx);
		if (is_match) {
			match_deliver_as(FPCD_EV_PREMATCH, 0, fid, score, 1, hat);
		} else if (ist == 0 && cov >= 50) {
			lck_mtx_lock(st_mx); S.nomatches++; lck_mtx_unlock(st_mx);
			ev_send2(FPCD_EV_PREMATCH_NOMATCH, 0, 0, score, 0, cov, 0, OP_DETECT, 0, 0);
		}
		if (ist >= 0) {
			lck_mtx_lock(ta_mx);
			int tpl_upd = bio_update_template();
			lck_mtx_unlock(ta_mx);
			if (tpl_upd) ev_send(FPCD_EV_TEMPLATES, 0, fid, 0, 0, 0, 0);
		}
		break;
	}
}

static void
run_detect(uint32_t gen)
{
	while (!cancelled(gen)) {
		int32_t st4 = 0;
		lck_mtx_lock(st_mx);
		int wd0 = S.wakedet;
		lck_mtx_unlock(st_mx);
		int cr = capture_once(gen, &st4, 0);
		if (cr == FPC_HAL_CANCEL) return;
		if (cr == FPC_HAL_GOOD) {
			lck_mtx_lock(st_mx);
			int pmode = wd0 && S.prematch;
			int hold = !pmode && wd0;
			if (hold) {
				S.held_image = 1;
				S.held_at = now_ms();
			}
			lck_mtx_unlock(st_mx);
			if (pmode) {
				prematch_attempt(gen);
			} else if (hold) {
				/* Keep wake image in TA up to 1500 ms for the upcoming MatchMode */
				uint64_t t0 = now_ms();
				while (!cancelled(gen) && now_ms() - t0 < 1500) {
					lck_mtx_lock(st_mx);
					int still = S.held_image;
					lck_mtx_unlock(st_mx);
					if (!still) break;
					sleep_ms(30);
				}
			}
		} else if (cr != FPC_HAL_TIMEOUT) {
			sleep_ms(100);
		}
	}
}

static void
kfpcd_capture_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		lck_mtx_lock(st_mx);
		while (!g_stop && S.op == OP_NONE) {
			if (S.wakedet) {
				S.op = OP_DETECT;
				S.gen++;
				break;
			}
			(void)msleep(&S.op, st_mx, PZERO, "kfpcd_cap", NULL);
		}
		if (g_stop) {
			lck_mtx_unlock(st_mx);
			break;
		}
		int op = S.op;
		uint32_t gen = S.gen;
		S.running = 1;
		lck_mtx_unlock(st_mx);

		if (op == OP_ENROL) run_enrol(gen);
		else if (op == OP_MATCH) run_match(gen);
		else if (op == OP_DETECT) run_detect(gen);

		lck_mtx_lock(st_mx);
		S.running = 0;
		if (S.gen == gen) S.op = OP_NONE;
		wakeup(&S.running);
		lck_mtx_unlock(st_mx);
	}
	lck_mtx_lock(st_mx);
	if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
	lck_mtx_unlock(st_mx);
}

static void
op_set_nowait(int op)
{
	lck_mtx_lock(st_mx);
	S.op = op;
	S.gen++;
	wakeup(&S.op);
	lck_mtx_unlock(st_mx);
	(void)nami_bio_irq_ctl(NAMI_BIO_IRQ_WAIT_EDGE, 0); /* kick edge waiter immediately */
}

static int
job_post(int kind, uint32_t arg)
{
	lck_mtx_lock(st_mx);
	unsigned nxt = (jq_tail + 1) % JQ_N;
	if (nxt == jq_head) {
		lck_mtx_unlock(st_mx);
		return -1;
	}
	jq[jq_tail].kind = kind;
	jq[jq_tail].arg = arg;
	jq[jq_tail].gen = S.gen;
	jq_tail = nxt;
	wakeup(&jq_head);
	lck_mtx_unlock(st_mx);
	return 0;
}

static void
jobs_drain(void)
{
	for (int i = 0; i < 300; i++) {
		lck_mtx_lock(st_mx);
		int empty = (jq_head == jq_tail);
		lck_mtx_unlock(st_mx);
		if (empty) break;
		sleep_ms(10);
	}
	lck_mtx_lock(ta_mx);
	lck_mtx_unlock(ta_mx);
}

static void
kfpcd_worker_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		lck_mtx_lock(st_mx);
		while (!g_stop && jq_head == jq_tail) {
			(void)msleep(&jq_head, st_mx, PZERO, "kfpcd_wrk", NULL);
		}
		if (g_stop) {
			lck_mtx_unlock(st_mx);
			break;
		}
		struct kjob j = jq[jq_head];
		jq_head = (jq_head + 1) % JQ_N;
		lck_mtx_unlock(st_mx);

		int32_t st = 0;
		lck_mtx_lock(ta_mx);
		switch (j.kind) {
		case JOB_RESET:
			(void)ta_sensor_init();
			break;
		case JOB_ENROL_BEGIN: {
			lck_mtx_lock(st_mx);
			int stale = (S.gen != j.gen || S.op != OP_ENROL);
			lck_mtx_unlock(st_mx);
			if (stale) break;
			int ar = fpc_authorize_enrol(g_appid, &st);
			if (ar == 0) {
				(void)ta_set_gid(j.arg, &st);
				uint8_t d[FPC_SENSOR_LEN] = { 0 };
				int br = fpc_bio_cmd(g_appid, d, 0, &st);
				lck_mtx_lock(st_mx);
				if (S.gen == j.gen && S.op == OP_ENROL) {
					S.enrol_ready = (!br && !st);
					S.enrol_auth_err = (!S.enrol_ready);
				}
				lck_mtx_unlock(st_mx);
			} else {
				FSAY("enrol authorize failed step=%d st=%d", ar, st);
				lck_mtx_lock(st_mx);
				if (S.gen == j.gen && S.op == OP_ENROL) {
					S.enrol_auth_err = 1;
				}
				lck_mtx_unlock(st_mx);
			}
			break;
		}
		case JOB_DELETE:
			if (j.arg == FPCD_FID_ALL) {
				uint32_t list[5] = { 0 }, n = 0;
				if (fpc_get_ids(g_appid, list, &n, &st) == 0 && st == 0) {
					for (uint32_t i = 0; i < n; i++) (void)fpc_delete_id(g_appid, list[i]);
				}
			} else {
				(void)fpc_delete_id(g_appid, j.arg);
			}
			ids_refresh();
			dbid_refresh();
			lck_mtx_unlock(ta_mx);
			ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			continue;
		case JOB_WIPE_ALL: {
			uint32_t list[5] = { 0 }, n = 0;
			if (fpc_get_ids(g_appid, list, &n, &st) == 0 && st == 0) {
				for (uint32_t i = 0; i < n; i++) (void)fpc_delete_id(g_appid, list[i]);
			}
			ids_refresh();
			dbid_refresh();
			lck_mtx_unlock(ta_mx);
			ev_send(FPCD_EV_TEMPLATES, 0, 0, 0, 0, 0, 0);
			continue;
		}
		case JOB_NOCATACOMB:
			(void)ta_load_empty_db(&st);
			(void)ta_set_gid(0, &st);
			ids_refresh();
			dbid_refresh();
			break;
		}
		lck_mtx_unlock(ta_mx);
	}
	lck_mtx_lock(st_mx);
	if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
	lck_mtx_unlock(st_mx);
}

/* ---- Catacomb (SWCT v1, identical to sweetfpcd.c) ---- */
static void
cat_vfs_setup(void)
{
	if (!g_cat_vfs_ready) {
		fpc_vfs_init(&g_cat_vfs, CAT_DIR, FPCD_CAT_MAX - 4096);
		g_cat_vfs_ready = 1;
	}
}

static void
cat_free(uint8_t **b, uint32_t *len)
{
	if (*b && *len) {
		bzero(*b, *len);
		kfpcd_free(*b, *len);
	}
	*b = NULL;
	*len = 0;
}

static int
h_cat_prepare(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t *out_len)
{
	uint32_t user = in_len >= 4 ? rd_u32(in) : 0;
	int32_t st = 0;
	if (!g_appid) return FPCD_E_NOTREADY;
	cat_vfs_setup();
	cat_free(&g_cat_out, &g_cat_out_len);
	lck_mtx_lock(ta_mx);
	int r = fpc_db_cmd(g_appid, FPC_DB_STORE, CAT_DIR "/" CAT_DB ".bak", &g_cat_vfs, &st);
	if (!r && !st && fpc_vfs_get(&g_cat_vfs, CAT_DB ".bak")) {
		fpc_vfs_rename(&g_cat_vfs, CAT_DB ".bak", CAT_DB);
	}
	ids_refresh();
	dbid_refresh();
	lck_mtx_unlock(ta_mx);
	if (r || st) {
		put_u32(out, (uint32_t)st); *out_len = 4;
		return FPCD_E_IO;
	}
	struct swct_hdr h;
	bzero(&h, sizeof(h));
	h.magic = SWCT_MAGIC; h.version = SWCT_VERSION; h.hdr_size = sizeof(h); h.user = user;
	snprintf(h.ta, sizeof(h.ta), "fingerprint");
	lck_mtx_lock(st_mx);
	h.gid = S.gid; h.dbid = S.dbid_valid ? S.dbid : 0; h.nfids = S.ids_valid ? S.nids : 0;
	memcpy(h.fids, S.ids, sizeof(h.fids));
	lck_mtx_unlock(st_mx);
	uint64_t total = sizeof(h);
	for (int i = 0; i < FPC_VFS_FILES; i++) {
		if (g_cat_vfs.f[i].name[0]) {
			h.nfiles++;
			total += 8 + strlen(g_cat_vfs.f[i].name) + g_cat_vfs.f[i].len;
		}
	}
	if (!fpc_vfs_get(&g_cat_vfs, CAT_DB) || total > FPCD_CAT_MAX) return FPCD_E_IO;
	uint8_t *b = (uint8_t *)kfpcd_alloc_zero((size_t)total);
	if (!b) return FPCD_E_IO;
	size_t o = sizeof(h);
	for (int i = 0; i < FPC_VFS_FILES; i++) {
		struct fpc_vfile *f = &g_cat_vfs.f[i];
		if (!f->name[0]) continue;
		uint32_t nl = (uint32_t)strlen(f->name);
		put_u32(b + o, nl); put_u32(b + o + 4, f->len);
		memcpy(b + o + 8, f->name, nl);
		if (f->len) memcpy(b + o + 8 + nl, f->data, f->len);
		o += 8 + nl + f->len;
	}
	h.total = (uint32_t)total;
	memcpy(b, &h, sizeof(h));
	h.crc = crc32_le(b + 16, (size_t)total - 16);
	memcpy(b, &h, sizeof(h));
	g_cat_out = b; g_cat_out_len = (uint32_t)total;
	put_u32(out, g_cat_out_len); *out_len = 4;
	FSAY("catacomb stored user=%u blob=%u B crc=%08x fids=%u", user, g_cat_out_len, h.crc, h.nfids);
	return FPCD_OK;
}

static int
h_cat_load(const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t *out_len)
{
	if (!g_appid) return FPCD_E_NOTREADY;
	if (in_len < 12 || rd_u32(in) != FPCD_CAT_LOAD_MAGIC) return FPCD_E_UNSUPPORTED;
	uint32_t total = rd_u32(in + 4);
	if (!g_cat_in || total != g_cat_in_total || g_cat_in_have != total || total < sizeof(struct swct_hdr)) {
		return FPCD_E_INVAL;
	}
	struct swct_hdr h;
	memcpy(&h, g_cat_in, sizeof(h));
	if (h.magic != SWCT_MAGIC || h.version != SWCT_VERSION || h.hdr_size != sizeof(h) ||
	    h.total != total || h.crc != crc32_le(g_cat_in + 16, total - 16) || h.nfiles == 0 || h.nfiles > FPC_VFS_FILES) {
		return FPCD_E_INVAL;
	}
	cat_vfs_setup();
	fpc_vfs_clear(&g_cat_vfs);
	size_t o = sizeof(h);
	for (uint32_t i = 0; i < h.nfiles; i++) {
		if (o + 8 > total) { fpc_vfs_clear(&g_cat_vfs); return FPCD_E_INVAL; }
		uint32_t nl = rd_u32(g_cat_in + o), dl = rd_u32(g_cat_in + o + 4);
		o += 8;
		if (!nl || nl >= FPC_VFS_NAME || o + nl + dl > total) { fpc_vfs_clear(&g_cat_vfs); return FPCD_E_INVAL; }
		char nm[FPC_VFS_NAME];
		memcpy(nm, g_cat_in + o, nl); nm[nl] = 0;
		o += nl;
		if (fpc_vfs_put(&g_cat_vfs, nm, g_cat_in + o, dl) != 0) { fpc_vfs_clear(&g_cat_vfs); return FPCD_E_INVAL; }
		o += dl;
	}
	cat_free(&g_cat_in, &g_cat_in_total);
	g_cat_in_have = 0;

	op_set_nowait(OP_NONE);
	jobs_drain();
	int32_t st = 0, gst = 0;
	lck_mtx_lock(ta_mx);
	int r = fpc_db_cmd(g_appid, FPC_DB_LOAD, CAT_DIR "/" CAT_DB, &g_cat_vfs, &st);
	int gr = (!r && !st) ? ta_set_gid(h.gid, &gst) : 0;
	ids_refresh();
	dbid_refresh();
	lck_mtx_unlock(ta_mx);
	if (r || st || gr || gst) {
		put_u32(out, (uint32_t)(st ? st : gst)); *out_len = 4;
		FSAY("catacomb load FAILED r=%d st=%d gr=%d gst=%d", r, st, gr, gst);
		return FPCD_E_IO;
	}
	lck_mtx_lock(st_mx);
	S.gid = h.gid;
	uint32_t nids = S.nids;
	uint64_t dbid = S.dbid;
	lck_mtx_unlock(st_mx);
	FSAY("catacomb LOADED user=%u fids=%u dbid=0x%llx", h.user, nids, (unsigned long long)dbid);
	return FPCD_OK;
}

/* ---- Command dispatcher ---- */
static int
dispatch_cmd(uint32_t cmd, const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t *out_len)
{
	*out_len = 0;
	switch (cmd) {
	case 1: put_u32(out, 2); *out_len = 4; return FPCD_OK;
	case 2: op_set_nowait(OP_NONE); (void)job_post(JOB_RESET, 0); return FPCD_OK;
	case 3: {
		if (!g_appid) return FPCD_E_NOTREADY;
		uint32_t gid = in_len >= 4 ? rd_u32(in) : 0;
		lck_mtx_lock(st_mx);
		S.gid = gid; S.enrol_ready = 0; S.enrol_auth_err = 0;
		S.pre_n = S.ids_valid ? S.nids : 0;
		memcpy(S.pre_ids, S.ids, sizeof(S.pre_ids));
		lck_mtx_unlock(st_mx);
		op_set_nowait(OP_ENROL);
		(void)job_post(JOB_ENROL_BEGIN, gid);
		return FPCD_OK;
	}
	case 14: return FPCD_OK;
	case 4: {
		if (!g_appid) return FPCD_E_NOTREADY;
		uint32_t fl = in_len >= 4 ? rd_u32(in) : 0;
		lck_mtx_lock(st_mx);
		S.extend = (fl & FPCD_MM_EXTEND) != 0;
		S.prematched = ((fl & FPCD_MM_PREMATCHED) != 0) && S.pm_have;
		S.pm_have = 0;
		lck_mtx_unlock(st_mx);
		op_set_nowait(OP_MATCH);
		return FPCD_OK;
	}
	case 12: op_set_nowait(OP_NONE); return FPCD_OK;
	case 13: {
		if (!g_appid) return FPCD_E_NOTREADY;
		uint32_t fid = (in_len >= 12 && rd_u32(in + 4) == SMB_UUID_MAGIC) ? rd_u32(in + 8) :
		    (in_len >= 4 ? rd_u32(in) : 0);
		op_set_nowait(OP_NONE);
		(void)job_post(JOB_DELETE, fid);
		return FPCD_OK;
	}
	case 72: op_set_nowait(OP_NONE); (void)job_post(JOB_WIPE_ALL, 0); return FPCD_OK;
	case 66: {
		struct fpcd_ids ids;
		bzero(&ids, sizeof(ids));
		lck_mtx_lock(st_mx);
		ids.count = S.ids_valid ? S.nids : 0;
		memcpy(ids.ids, S.ids, sizeof(ids.ids));
		lck_mtx_unlock(st_mx);
		memcpy(out, &ids, sizeof(ids)); *out_len = sizeof(ids);
		return FPCD_OK;
	}
	case 65: {
		lck_mtx_lock(st_mx);
		uint32_t n = S.ids_valid ? S.nids : 0;
		lck_mtx_unlock(st_mx);
		put_u32(out, n < 5 ? 5 - n : 0); *out_len = 4;
		return FPCD_OK;
	}
	case 15: put_u32(out, 5); *out_len = 4; return FPCD_OK;
	case 56: {
		lck_mtx_lock(st_mx);
		uint64_t db = S.dbid_valid ? S.dbid : 0;
		lck_mtx_unlock(st_mx);
		put_u64(out, db); *out_len = 8;
		return FPCD_OK;
	}
	case 38:
	case 69: {
		uint32_t en = in_len >= 4 ? rd_u32(in) : 1;
		lck_mtx_lock(st_mx);
		int op = S.op, wd = S.wakedet;
		S.fdet = en != 0;
		lck_mtx_unlock(st_mx);
		if (!en) {
			if (op == OP_DETECT && !wd) op_set_nowait(OP_NONE);
		} else if (op == OP_NONE) {
			op_set_nowait(OP_DETECT);
		}
		return FPCD_OK;
	}
	case 83: put_u32(out, (g_appid && g_sensor_ok) ? 1 : 0); *out_len = 4; return FPCD_OK;
	case 49: {
		uint32_t user = in_len >= 4 ? rd_u32(in) : 0;
		if (user == 0xffffffffu) return FPCD_OK; /* master component */
		op_set_nowait(OP_NONE);
		(void)job_post(JOB_NOCATACOMB, 0);
		return FPCD_OK;
	}
	case 78:
		lck_mtx_lock(st_mx);
		if (S.have_last_match) {
			memcpy(out, &S.last_match, sizeof(S.last_match));
			*out_len = sizeof(S.last_match);
		}
		lck_mtx_unlock(st_mx);
		return FPCD_OK;
	case 61: return h_cat_prepare(in, in_len, out, out_len);
	case 63: cat_free(&g_cat_out, &g_cat_out_len); return FPCD_OK;
	case 64: return h_cat_load(in, in_len, out, out_len);
	case FPCD_CMD_CAT_GET: {
		if (in_len < 8 || !g_cat_out) return FPCD_E_INVAL;
		uint32_t off = rd_u32(in), mx = rd_u32(in + 4);
		if (off >= g_cat_out_len) return FPCD_E_INVAL;
		uint32_t n = g_cat_out_len - off;
		if (n > mx) n = mx;
		if (n > SMB_SMALL_MAX - SMB_REQ_HDR) n = SMB_SMALL_MAX - SMB_REQ_HDR;
		memcpy(out, g_cat_out + off, n); *out_len = n;
		return FPCD_OK;
	}
	case FPCD_CMD_CAT_PUT: {
		if (in_len < 8) return FPCD_E_INVAL;
		uint32_t tot = rd_u32(in), off = rd_u32(in + 4), dlen = in_len - 8;
		if (!tot || tot > FPCD_CAT_MAX || off > tot || dlen > tot - off) return FPCD_E_INVAL;
		if (off == 0) {
			cat_free(&g_cat_in, &g_cat_in_total);
			g_cat_in = (uint8_t *)kfpcd_alloc_zero(tot);
			if (!g_cat_in) return FPCD_E_IO;
			g_cat_in_total = tot; g_cat_in_have = 0;
		}
		if (!g_cat_in || tot != g_cat_in_total) return FPCD_E_INVAL;
		if (dlen) memcpy(g_cat_in + off, in + 8, dlen);
		if (off + dlen > g_cat_in_have) g_cat_in_have = off + dlen;
		return FPCD_OK;
	}
	case FPCD_CMD_WAKEDET: {
		uint32_t on = in_len >= 4 ? rd_u32(in) : 0;
		uint32_t fl = in_len >= 8 ? rd_u32(in + 4) : 0;
		lck_mtx_lock(st_mx);
		uint32_t n = S.ids_valid ? S.nids : 0;
		S.wakedet = (on && n > 0);
		S.prematch = S.wakedet && ((fl & FPCD_WD_PREMATCH) != 0);
		if (!S.wakedet) S.pm_have = 0;
		int wd = S.wakedet, fd = S.fdet, cur = S.op;
		lck_mtx_unlock(st_mx);
		if (wd && cur == OP_NONE) op_set_nowait(OP_DETECT);
		else if (!wd && cur == OP_DETECT && !fd) op_set_nowait(OP_NONE);
		return FPCD_OK;
	}
	case FPCD_CMD_STATUS: {
		struct fpcd_status st;
		bzero(&st, sizeof(st));
		uint32_t allow = (uint32_t)file_exists(ALLOW_MATCH_PATH);
		lck_mtx_lock(st_mx);
		st.abi = FPCD_ABI_VERSION; st.appid = g_appid; st.op = (uint32_t)S.op; st.op_gen = S.gen;
		st.finger_on = (uint32_t)S.finger_on; st.allow_match = allow;
		st.captures = S.captures; st.good_images = S.good_images; st.matches = S.matches;
		st.nomatches = S.nomatches; st.withheld = S.withheld;
		st.ids.count = S.nids; memcpy(st.ids.ids, S.ids, sizeof(st.ids.ids));
		lck_mtx_unlock(st_mx);
		memcpy(out, &st, sizeof(st)); *out_len = sizeof(st);
		return FPCD_OK;
	}
	case FPCD_CMD_WIPE_ALL: op_set_nowait(OP_NONE); (void)job_post(JOB_WIPE_ALL, 0); return FPCD_OK;
	case FPCD_CMD_PING: {
		static const char pstr[] = "kfpcd 2";
		memcpy(out, pstr, sizeof(pstr)); *out_len = sizeof(pstr);
		return FPCD_OK;
	}
	default:
		return FPCD_E_UNSUPPORTED;
	}
}

/* ---- Bridge thread (owns TA startup + SweetMesa wait/reply loop) ---- */
static void
kfpcd_bridge_thread(__unused void *arg, __unused wait_result_t wr)
{
	/*
	 * Start-order safe: if no TEE trusted-app provider is registered yet,
	 * wait until nami_ta_register() wakes us (rechecking every 4 s) rather than
	 * caching ENODEV as a permanent failure.  Once a provider is present,
	 * wait up to 45 s for /var/local/fpc/ta to mount (or already-loaded TA).
	 */
	int lr = ENODEV;
	uint32_t id = 0;
	int wait_logged = 0;
	while (!g_stop) {
		if (!nami_ta_available()) {
			if (!wait_logged) {
				FSAY("no trusted-app provider registered yet; waiting");
				wait_logged = 1;
			}
			/* Bounded: a stop whose wakeup lands just before we sleep is then seen on the next pass. */
			(void)nami_ta_wait_provider(4000);
			continue;
		}
		for (int tries = 0; tries < 180 && !g_stop; tries++) {
			lr = nami_ta_lookup(TA_FILE, &id);
			if (lr == 0) {
				g_ta_resident = 1;
				break;
			}
			if (lr == ENODEV) {
				break;
			}
			lr = nami_ta_load(TA_DIR, TA_FILE, &id);
			if (lr == 0) {
				g_ta_resident = 0;
				break;
			}
			if (lr == ENODEV) {
				break;
			}
			sleep_ms(250);
		}
		if (lr == 0 && id != 0) {
			break;
		}
		if (lr == ENODEV) {
			continue;
		}
		break;
	}
	if (g_stop || lr != 0 || id == 0) {
		if (!g_stop) {
			FSAY("TA load failed after wait (lr=%d); in-kernel backend not attached", lr);
		}
		lck_mtx_lock(st_mx);
		g_stop = 1;
		wakeup(&S.op);
		wakeup(&jq_head);
		if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
		g_running = 0;
		lck_mtx_unlock(st_mx);
		return;
	}
	g_appid = id;
	lck_mtx_lock(ta_mx);
	(void)ta_sensor_init();
	(void)ids_refresh();
	dbid_refresh();
	lck_mtx_unlock(ta_mx);

	nami_bio_kbackend_ctl(NAMI_BIO_KB_ATTACH, 0);
	g_attached = 1;
	FSAY("online: appid=%u resident=%d ids=%u", g_appid, g_ta_resident, S.nids);
	if (!g_ta_resident) {
		ev_send(FPCD_EV_TA_FRESH, 0, 0, 0, 0, 0, 0);
	}

	uint8_t *req_buf = (uint8_t *)kfpcd_alloc_zero(SMB_DATA_MAX);
	uint8_t *rep_buf = (uint8_t *)kfpcd_alloc_zero(SMB_DATA_MAX);
	if (req_buf && rep_buf) {
		while (!g_stop) {
			uint32_t seq = 0, cmd = 0, rlen = 0, olen = 0;
			struct nami_bio_kbackend_msg wmsg = {
				.buf        = req_buf,
				.cap        = SMB_DATA_MAX,
				.timeout_ms = 30000,
			};
			int err = nami_bio_kbackend_io(NAMI_BIO_KB_IO_WAIT, &wmsg);
			seq = wmsg.seq;
			cmd = wmsg.cmd_or_subtype;
			rlen = wmsg.len;
			if (err == ETIMEDOUT || err == EINTR) continue;
			if (err != 0) { sleep_ms(50); continue; }
			int st = dispatch_cmd(cmd, req_buf, rlen, rep_buf, &olen);
			struct nami_bio_kbackend_msg rmsg = {
				.seq    = seq,
				.status = st,
				.cbuf   = rep_buf,
				.len    = olen,
			};
			(void)nami_bio_kbackend_io(NAMI_BIO_KB_IO_REPLY, &rmsg);
		}
	}
	if (req_buf) { bzero(req_buf, SMB_DATA_MAX); kfpcd_free(req_buf, SMB_DATA_MAX); }
	if (rep_buf) { bzero(rep_buf, SMB_DATA_MAX); kfpcd_free(rep_buf, SMB_DATA_MAX); }

	nami_bio_kbackend_ctl(NAMI_BIO_KB_DETACH, 0);
	cat_free(&g_cat_out, &g_cat_out_len);
	cat_free(&g_cat_in, &g_cat_in_total);
	g_cat_in_have = 0;
	if (g_cat_vfs_ready) {
		fpc_vfs_clear(&g_cat_vfs);
	}
	lck_mtx_lock(st_mx);
	g_attached = 0;
	if (g_threads_alive > 0 && --g_threads_alive == 0) wakeup(&g_threads_alive);
	g_running = 0;
	lck_mtx_unlock(st_mx);
	FSAY("stopped");
}

static int
kfpcd_start(void)
{
	lck_mtx_lock(st_mx);
	if (g_running || g_threads_alive > 0) {
		lck_mtx_unlock(st_mx);
		return g_running ? 0 : EBUSY;
	}
	g_stop = 0;
	g_running = 1;
	g_threads_alive = 3;
	lck_mtx_unlock(st_mx);
	thread_t t1 = NULL, t2 = NULL, t3 = NULL;
	if (kernel_thread_start(kfpcd_worker_thread, NULL, &t1) != KERN_SUCCESS ||
	    kernel_thread_start(kfpcd_capture_thread, NULL, &t2) != KERN_SUCCESS ||
	    kernel_thread_start(kfpcd_bridge_thread, NULL, &t3) != KERN_SUCCESS) {
		int started = (t1 != NULL) + (t2 != NULL) + (t3 != NULL);
		lck_mtx_lock(st_mx);
		g_stop = 1;
		g_running = 0;
		g_threads_alive = started;
		wakeup(&S.op);
		wakeup(&jq_head);
		lck_mtx_unlock(st_mx);
		nami_ta_wake_waiters();
		if (t1) thread_deallocate(t1);
		if (t2) thread_deallocate(t2);
		if (t3) thread_deallocate(t3);
		return ENOMEM;
	}
	thread_deallocate(t1);
	thread_deallocate(t2);
	thread_deallocate(t3);
	return 0;
}

static int
sweet_fpcd_is_active(void)
{
	return g_qsee_kernel != 0;
}

static void
sweet_fpcd_boot_start(void)
{
	int v = 1;
	if (PE_parse_boot_argn("sweetqseekernel", &v, sizeof(v))) {
		g_qsee_kernel = v != 0;
		if (!g_qsee_kernel) g_qsee_pinned = 1;
	}
	if (g_qsee_kernel) {
		(void)kfpcd_start();
	}
}

static int
sysctl_sweet_qsee_kernel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = g_qsee_kernel, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) return err;
	if (g_qsee_pinned) return EPERM;
	g_qsee_kernel = v != 0;
	if (g_qsee_kernel && !g_running) {
		return kfpcd_start();
	}
	if (!g_qsee_kernel && g_running) {
		lck_mtx_lock(st_mx);
		g_stop = 1;
		lck_mtx_unlock(st_mx);
		op_set_nowait(OP_NONE);
		nami_bio_kbackend_ctl(NAMI_BIO_KB_WAKE, 0);
		nami_ta_wake_waiters();
		lck_mtx_lock(st_mx);
		wakeup(&S.op);
		wakeup(&jq_head);
		struct timespec ts = { .tv_sec = 5, .tv_nsec = 0 };
		while (g_threads_alive > 0) {
			if (msleep(&g_threads_alive, st_mx, PZERO, "kfpcd_stop", &ts) == EWOULDBLOCK) {
				break;
			}
		}
		lck_mtx_unlock(st_mx);
	}
	return 0;
}
SYSCTL_PROC(_nami_input, OID_AUTO, qsee_kernel, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_qsee_kernel, "I", "KMV-02: in-kernel TEE + FPC backend (1 on, 0 off/fallback to sweetfpcd)");

static int
sysctl_sweet_qsee_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_ta_stats ts = { 0 };
	nami_ta_get_stats(&ts);
	int prov = nami_ta_available() ? 1 : 0;
	lck_mtx_lock(st_mx);
	int running = g_running, attached = g_attached, op = S.op;
	uint32_t gen = S.gen, nids = S.nids, cap = S.captures, good = S.good_images;
	uint32_t match = S.matches, nomatch = S.nomatches;
	lck_mtx_unlock(st_mx);
	char b[256];
	snprintf(b, sizeof(b),
	    "on=%d running=%d attached=%d provider=%d appid=%u resident=%d sensor=%d op=%d gen=%u ids=%u "
	    "cap=%u good=%u match=%u nomatch=%u smcs=%u lsnr=%u errs=%u",
	    g_qsee_kernel, running, attached, prov, g_appid, g_ta_resident, g_sensor_ok, op, gen,
	    nids, cap, good, match, nomatch, ts.calls, ts.service_reqs, ts.errors);
	return SYSCTL_OUT(req, b, strlen(b) + 1);
}
SYSCTL_PROC(_nami_input, OID_AUTO, qsee_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_qsee_state, "A", "KMV-02: in-kernel TEE + FPC backend status and counters");

static const struct nami_bio_daemon_ops sweet_fpcd_ops = {
	NAMI_OPS_INIT(NAMI_BIO_DAEMON_OPS_ABI_VERSION, struct nami_bio_daemon_ops),
	.boot_start = sweet_fpcd_boot_start,
	.is_active  = sweet_fpcd_is_active,
};

static void
sweet_fpcd_startup(void)
{
	kfpcd_init_locks();
	NAMI_SYSCTL_REGISTER(_nami_input, qsee_kernel);
	NAMI_SYSCTL_REGISTER(_nami_input, qsee_state);
	nami_bio_daemon_register(&sweet_fpcd_ops);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_COMMS, "fpcd_hooks", sweet_fpcd_startup);

#endif /* ARM64_BOARD_CONFIG_NAMI */
