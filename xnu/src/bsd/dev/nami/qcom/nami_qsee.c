/*
 * KMV-02: In-kernel QSEECOM + Listeners + Keymaster/Gatekeeper + FPC TA transport for redfin (Pixel 5).
 * Replaces userland phone/qsee/{qsee_lib.c, qsee_lsnr.inc, qsee_gk.c, qsee_wl.c} and eliminates /dev/pmem usage.
 *
 * Safety guarantees preserved from qsee_wl.c / qsee_lsnr.inc:
 *  - Every SMC passes the hard whitelist (qsee_allowed(x0, x1)).
 *  - Keymaster allowlist: only 0x200 (GET_VERSION), 0x205 (GET_AUTH_TOKEN_KEY), 0x1002 (GK VERIFY uid 0x7e000001),
 *    and 0x1001 (GK ENROLL, same uid) only inside sweet_qsee_gk_provision (SYS-05: kern.sweet_gk_provision, owner
 *    approved 2026-12-23; first enroll only, refused while a stored handle exists).
 *    DELETE_USER (0x1003), DELETE_ALL_USERS (0x1004 / 0x21004), and all CBOR 0x2xxxx commands are strictly refused.
 *  - RPMB writes are relayed ONLY during gk_verify / gk_provision, ONLY when kern.sweet_rpmb == 2, and ONLY on GK blocks 1642..1689.
 *  - File system listener (10) serves /persist/data read-only from /var/local/tz/persist/data; writes are allowed
 *    ONLY inside caller-supplied virtual filesystem callbacks (struct nami_ta_fs_cb).
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <sys/kernel.h>
#include <sys/uio.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <sys/proc.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/pmap.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include "nami_kpi.h"
#include "nami_qcom_scm.h"
#include "nami_touchid.h"

#define QSEE_APP_NAME_MAX       NAMI_TA_APP_NAME_MAX
#define QSEE_GK_UID             0x7e000001u
#define QSEE_GK_HANDLE_PATH     "/private/var/local/tz/gk/handle-7e000001"
#define QSEE_GK_PW_PATH         "/private/var/local/fpc/gk-test.pw"
#define QSEE_HAT_LEN            69

extern void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);

extern int sweet_vfs_mkdir(const char *path, int mode);
extern int sweet_vfs_rename(const char *from, const char *to);
extern int sweet_rpmb_mode_kern(void);
extern int sweet_rpmb_set_mode_kern(int mode);
extern int sweet_rpmb_info_kern(uint32_t *size_half, uint32_t *rw_size);
extern int sweet_rpmb_xfer_kern(uint32_t op, uint32_t nf, uint32_t rwc, const uint8_t *in_frames,
    uint8_t *out_frames, uint32_t *out_nframes, int32_t *err_out, uint32_t *scsi_status, uint8_t sense[18]);

#define QSAY(fmt, ...)  printf("SWEET QSEE: " fmt "\n", ##__VA_ARGS__)

/* ---- QSEE SMC definitions & hard whitelist (phone/qsee/qsee_wl.h) ---- */
#define SMC64                           (1ull << 30)
#define TZ_SMC_ID(own, svc, fn)         ((((uint64_t)(own) & 0x3f) << 24) | (((uint64_t)(svc) & 0xff) << 8) | ((uint64_t)(fn) & 0xff))
#define TZ_OWNER_SIP                    2
#define TZ_OWNER_TZ_APPS                48
#define TZ_OWNER_QSEE_OS                50
#define TZ_SVC_APP_MGR                  1
#define TZ_SVC_LISTENER                 2
#define TZ_SVC_APP_ID_PLACEHOLDER       0
#define TZ_SVC_INFO                     6
#define TZ_SVC_MEMORY_PROTECTION        12
#define TZ_ARGS(n)                      ((uint64_t)(n) & 0xf)
#define TZ_ARG(i, t)                    ((uint64_t)(t) << (4 + 2 * (i)))
#define TZ_VAL                          0
#define TZ_BUF_RW                       2

#define QSEE_SMC_FEAT_VERSION           (TZ_SMC_ID(TZ_OWNER_SIP, TZ_SVC_INFO, 0x03) | SMC64)
#define QSEE_SMC_APP_LOOKUP             (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x03) | SMC64)
#define QSEE_SMC_SHMB_CREATE            (TZ_SMC_ID(TZ_OWNER_SIP, TZ_SVC_MEMORY_PROTECTION, 0x1e) | SMC64)
#define QSEE_SMC_SHMB_DELETE            (TZ_SMC_ID(TZ_OWNER_SIP, TZ_SVC_MEMORY_PROTECTION, 0x1d) | SMC64)
#define QSEE_SMC_APP_START              (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x01) | SMC64)
#define QSEE_SMC_APP_SHUTDOWN           (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, 0x02) | SMC64)
#define QSEE_SMC_LSTNR_REG              (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x01) | SMC64)
#define QSEE_SMC_LSTNR_DEREG            (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x02) | SMC64)
#define QSEE_SMC_LSTNR_RESP             (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x03) | SMC64)
#define QSEE_SMC_CONT_BLOCKED           (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x04) | SMC64)
#define QSEE_SMC_LSTNR_RESP_WL          (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x05) | SMC64)
#define QSEE_SMC_LSTNR_REG_SI           (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x06) | SMC64)
#define QSEE_SMC_CONT_BLOCKED_SI        (TZ_SMC_ID(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x07) | SMC64)
#define QSEE_SMC_SEND_DATA              (TZ_SMC_ID(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER, 0x01) | SMC64)
#define QSEE_SMC_SEND_DATA_WL           (TZ_SMC_ID(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER, 0x06) | SMC64)

#define QSEE_ARGS_FEAT_VERSION          (TZ_ARGS(1) | TZ_ARG(0, TZ_VAL))
#define QSEE_ARGS_APP_LOOKUP            (TZ_ARGS(2) | TZ_ARG(0, TZ_BUF_RW) | TZ_ARG(1, TZ_VAL))
#define QSEE_ARGS_SHMB_CREATE           TZ_ARGS(4)
#define QSEE_ARGS_SHMB_DELETE           TZ_ARGS(1)
#define QSEE_ARGS_APP_START             TZ_ARGS(3)
#define QSEE_ARGS_APP_SHUTDOWN          TZ_ARGS(1)
#define QSEE_ARGS_LSTNR_REG             (TZ_ARGS(3) | TZ_ARG(1, TZ_BUF_RW))
#define QSEE_ARGS_LSTNR_DEREG           TZ_ARGS(1)
#define QSEE_ARGS_LSTNR_RESP            TZ_ARGS(2)
#define QSEE_ARGS_LSTNR_RESP_WL         (TZ_ARGS(4) | TZ_ARG(2, TZ_BUF_RW))
#define QSEE_ARGS_CONT_BLOCKED          TZ_ARGS(1)
#define QSEE_ARGS_SEND_DATA             (TZ_ARGS(5) | TZ_ARG(1, TZ_BUF_RW) | TZ_ARG(3, TZ_BUF_RW))
#define QSEE_ARGS_SEND_DATA_WL          (TZ_ARGS(7) | TZ_ARG(1, TZ_BUF_RW) | TZ_ARG(3, TZ_BUF_RW) | TZ_ARG(5, TZ_BUF_RW))

#define QSEE_FEATURE_WHITELIST          15
#define QSEE_WHITELIST_V1               (1u << 22)
#define MAX_ION_FD                      4
#define SGLIST_SET(c, s, i)             ((uint32_t)((((c) & 1u) << 31) | (((s) & 1u) << 30) | ((i) & 0x3fffffffu)))
#define QSEOS_RESULT_SUCCESS            0u
#define QSEOS_RESULT_INCOMPLETE         1u
#define QSEOS_RESULT_BLOCKED            2u
#define QSEOS_RESULT_FAILURE            0xffffffffu
#define QSEOS_APP_ID                    0xee01u
#define SCM_V2_EBUSY                    (-12)
#define MAX_ABORTS                      6

#define RPMB_SERVICE                    0x2000u
#define FS_SERVICE                      10u
#define TIME_SERVICE                    11u
#define GPFS_SERVICE                    0x7000u
#define GPFS_SB                         0x20000u
#define GK_BLK_LO                       1642u
#define GK_BLK_HI                       1690u

#define LX_ENOENT                       2
#define LX_EIO                          5
#define LX_EBADF                        9
#define LX_EACCES                       13
#define LX_EEXIST                       17
#define LX_EINVAL                       22
#define LX_EFBIG                        27
#define LX_ENOSPC                       28
#define LX_EROFS                        30

struct qsee_wl_ent {
	uint64_t x0, arginfo;
	const char *name;
};

static const struct qsee_wl_ent qsee_wl[] = {
	{ QSEE_SMC_FEAT_VERSION,    QSEE_ARGS_FEAT_VERSION,   "TZ_INFO_GET_FEATURE_VERSION" },
	{ QSEE_SMC_APP_LOOKUP,      QSEE_ARGS_APP_LOOKUP,     "TZ_OS_APP_LOOKUP" },
	{ QSEE_SMC_SHMB_CREATE,     QSEE_ARGS_SHMB_CREATE,    "TZ_SHM_BRIDGE_CREATE" },
	{ QSEE_SMC_SHMB_DELETE,     QSEE_ARGS_SHMB_DELETE,    "TZ_SHM_BRIDGE_DELETE" },
	{ QSEE_SMC_APP_START,       QSEE_ARGS_APP_START,      "TZ_OS_APP_START" },
	{ QSEE_SMC_APP_SHUTDOWN,    QSEE_ARGS_APP_SHUTDOWN,   "TZ_OS_APP_SHUTDOWN" },
	{ QSEE_SMC_LSTNR_REG,       QSEE_ARGS_LSTNR_REG,      "TZ_OS_REGISTER_LISTENER" },
	{ QSEE_SMC_LSTNR_REG_SI,    QSEE_ARGS_LSTNR_REG,      "TZ_OS_REGISTER_LISTENER_SI" },
	{ QSEE_SMC_LSTNR_DEREG,     QSEE_ARGS_LSTNR_DEREG,    "TZ_OS_DEREGISTER_LISTENER" },
	{ QSEE_SMC_LSTNR_RESP,      QSEE_ARGS_LSTNR_RESP,     "TZ_OS_LISTENER_RESPONSE" },
	{ QSEE_SMC_LSTNR_RESP_WL,   QSEE_ARGS_LSTNR_RESP_WL,  "TZ_OS_LISTENER_RESPONSE_WL" },
	{ QSEE_SMC_CONT_BLOCKED,    QSEE_ARGS_CONT_BLOCKED,   "TZ_OS_CONTINUE_BLOCKED" },
	{ QSEE_SMC_CONT_BLOCKED_SI, QSEE_ARGS_CONT_BLOCKED,   "TZ_OS_CONTINUE_BLOCKED_SI" },
	{ QSEE_SMC_SEND_DATA,       QSEE_ARGS_SEND_DATA,      "TZ_APP_SEND_DATA" },
	{ QSEE_SMC_SEND_DATA_WL,    QSEE_ARGS_SEND_DATA_WL,   "TZ_APP_SEND_DATA_WL" },
};

static const struct qsee_wl_ent *
qsee_allowed(uint64_t x0, uint64_t x1)
{
	for (unsigned i = 0; i < sizeof(qsee_wl) / sizeof(qsee_wl[0]); i++) {
		if (qsee_wl[i].x0 == x0 && qsee_wl[i].arginfo == x1) {
			return &qsee_wl[i];
		}
	}
	return NULL;
}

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
	put_u32(p, (uint32_t)v);
	put_u32(p + 4, (uint32_t)(v >> 32));
}

static LCK_GRP_DECLARE(qsee_grp, "sweet_qsee");
static LCK_MTX_DECLARE(qsee_lock, &qsee_grp);
static uint32_t _Atomic qsee_stat_smcs;
static uint32_t _Atomic qsee_stat_lsnr;
static uint32_t _Atomic qsee_stat_errs;

static void
qsee_ta_get_stats(struct nami_ta_stats *out)
{
	if (out == NULL) {
		return;
	}
	out->calls = os_atomic_load(&qsee_stat_smcs, relaxed);
	out->service_reqs = os_atomic_load(&qsee_stat_lsnr, relaxed);
	out->errors = os_atomic_load(&qsee_stat_errs, relaxed);
}

extern void IOSleep(unsigned milliseconds);

static void
qsee_sleep_ms(uint32_t ms)
{
	IOSleep(ms);
}

/* ---- Physically contiguous DMA buffer ---- */
struct qbuf {
	vm_offset_t va;
	uint64_t pa;
	vm_size_t size;
};

static int
qbuf_alloc(struct qbuf *b, vm_size_t size, vm_offset_t align)
{
	bzero(b, sizeof(*b));
	if (size == 0) {
		size = PAGE_SIZE;
	}
	vm_size_t rsz = (size + PAGE_MASK) & ~(vm_size_t)PAGE_MASK;
	vm_offset_t mask = align > PAGE_SIZE ? (align - 1) : PAGE_MASK;
	kern_return_t kr = nami_kpi_kmem_alloc_contig(kernel_map, &b->va, rsz, mask, 0, 0,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT);
	if (kr != KERN_SUCCESS && mask != PAGE_MASK) {
		kr = nami_kpi_kmem_alloc_contig(kernel_map, &b->va, rsz, PAGE_MASK, 0, 0,
		    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_IOKIT);
	}
	if (kr != KERN_SUCCESS) {
		QSAY("kmem_alloc_contig %lu failed (kr=%d)", (unsigned long)rsz, kr);
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)b->va);
	if (pn == 0) {
		kmem_free_external(kernel_map, b->va, rsz);
		bzero(b, sizeof(*b));
		return EIO;
	}
	b->pa = ((uint64_t)pn) << PAGE_SHIFT;
	b->size = rsz;
	flush_dcache64((addr64_t)b->pa, (unsigned)b->size, TRUE);
	return 0;
}

static void
qbuf_free(struct qbuf *b)
{
	if (b->va && b->size) {
		bzero((void *)b->va, b->size);
		flush_dcache64((addr64_t)b->pa, (unsigned)b->size, TRUE);
		kmem_free_external(kernel_map, b->va, b->size);
	}
	bzero(b, sizeof(*b));
}

static inline void
qbuf_sync_to_tz(const struct qbuf *b, size_t off, size_t len)
{
	if (len) {
		flush_dcache64((addr64_t)(b->pa + off), (unsigned)len, TRUE);
	}
}

static inline void
qbuf_sync_from_tz(const struct qbuf *b, size_t off, size_t len)
{
	if (len) {
		flush_dcache64((addr64_t)(b->pa + off), (unsigned)len, TRUE);
	}
}

static int64_t
qsmc(uint64_t x[8])
{
	const struct qsee_wl_ent *e = qsee_allowed(x[0], x[1]);
	if (!e) {
		QSAY("REFUSED smc x0 0x%llx x1 0x%llx (not on whitelist)",
		    (unsigned long long)x[0], (unsigned long long)x[1]);
		qsee_stat_errs++;
		return -EPERM;
	}
	x[6] = x[7] = 0;
	uint64_t in[8];
	memcpy(in, x, sizeof(in));
	for (int tries = 0;; tries++) {
		memcpy(x, in, sizeof(in));
		nami_qcom_scm_call(x);
		qsee_stat_smcs++;
		if ((int64_t)x[0] != SCM_V2_EBUSY || tries >= 33) {
			break;
		}
		qsee_sleep_ms(30);
	}
	return (int64_t)x[0];
}

/* ---- Kernel VFS file reader ---- */
static int
read_file_internal(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len, int require_root_0600)
{
	vnode_t vp = NULLVP;
	vfs_context_t ctx = vfs_context_kernel();
	int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (err) {
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	VATTR_WANTED(&va, va_type);
	if (require_root_0600) {
		VATTR_WANTED(&va, va_uid);
		VATTR_WANTED(&va, va_mode);
	}
	err = vnode_getattr(vp, &va, ctx);
	if (err || va.va_type != VREG || !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size > max_len) {
		vnode_close(vp, FREAD, ctx);
		return err ? err : EINVAL;
	}
	if (require_root_0600 &&
	    (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
	    va.va_uid != 0 || (va.va_mode & 07777) != 0600)) {
		QSAY("refused %s: must be root-owned mode 0600 (uid %u mode %o)",
		    path, (unsigned)va.va_uid, (unsigned)(va.va_mode & 07777));
		vnode_close(vp, FREAD, ctx);
		return EPERM;
	}
	size_t sz = (size_t)va.va_data_size;
	if (sz == 0) {
		vnode_close(vp, FREAD, ctx);
		*buf_out = NULL;
		*len_out = 0;
		return 0;
	}
	uint8_t *buf = (uint8_t *)kalloc_data(sz, Z_WAITOK | Z_ZERO);
	if (!buf) {
		vnode_close(vp, FREAD, ctx);
		return ENOMEM;
	}
	int resid = 0;
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	if (err || resid != 0) {
		bzero(buf, sz);
		kfree_data(buf, sz);
		return err ? err : EIO;
	}
	*buf_out = buf;
	*len_out = sz;
	return 0;
}

static int
sweet_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len)
{
	return read_file_internal(path, buf_out, len_out, max_len, 0);
}

/* ---- App lookup / load / unload (caller holds qsee_lock) ---- */
static void
abort_listeners(uint64_t x[8], uint32_t appid, const char *what, unsigned *n_seen)
{
	for (int n = 0; n < MAX_ABORTS && (int64_t)x[0] == 0; n++) {
		uint32_t res = (uint32_t)x[1], type = (uint32_t)x[2], data = (uint32_t)x[3];
		if (res == QSEOS_RESULT_INCOMPLETE) {
			if (n_seen) (*n_seen)++;
			QSAY("%s: aborting unexpected listener %#x", what, data);
			uint64_t y[8] = { QSEE_SMC_LSTNR_RESP, QSEE_ARGS_LSTNR_RESP, data, QSEOS_RESULT_FAILURE };
			qsmc(y);
			memcpy(x, y, 4 * sizeof(uint64_t));
		} else if (res == QSEOS_RESULT_BLOCKED) {
			if (n_seen) (*n_seen)++;
			uint64_t y[8] = { QSEE_SMC_CONT_BLOCKED_SI, QSEE_ARGS_CONT_BLOCKED, type };
			if (qsmc(y)) {
				uint64_t w[8] = { QSEE_SMC_CONT_BLOCKED, QSEE_ARGS_CONT_BLOCKED, appid };
				qsmc(w);
				memcpy(x, w, 4 * sizeof(uint64_t));
			} else {
				memcpy(x, y, 4 * sizeof(uint64_t));
			}
		} else {
			break;
		}
	}
}

static int
lookup_locked(const char *name, uint32_t *id_out)
{
	size_t len = strlen(name);
	if (len == 0 || len >= QSEE_APP_NAME_MAX) {
		return 2;
	}
	struct qbuf b;
	if (qbuf_alloc(&b, PAGE_SIZE, PAGE_SIZE) != 0) {
		return 2;
	}
	memcpy((void *)b.va, name, len);
	qbuf_sync_to_tz(&b, 0, QSEE_APP_NAME_MAX);
	uint64_t x[8] = { QSEE_SMC_APP_LOOKUP, QSEE_ARGS_APP_LOOKUP, b.pa, len };
	int64_t rc = qsmc(x);
	qbuf_free(&b);
	if (rc) {
		return 2;
	}
	uint32_t res = (uint32_t)x[1], type = (uint32_t)x[2], data = (uint32_t)x[3];
	if (res == QSEOS_RESULT_FAILURE) {
		return 1;
	}
	if (res == QSEOS_RESULT_SUCCESS && type == QSEOS_APP_ID) {
		if (id_out) *id_out = data;
		return 0;
	}
	return 2;
}

static int
qsee_ta_lookup(const char *name, uint32_t *appid_out)
{
	lck_mtx_lock(&qsee_lock);
	int r = lookup_locked(name, appid_out);
	lck_mtx_unlock(&qsee_lock);
	if (r == 0) {
		return 0;
	}
	return r == 1 ? ENOENT : EIO;
}

static int
qsee_ta_load(const char *dir, const char *name, uint32_t *appid_out)
{
	if (!dir || !name || strlen(name) >= QSEE_APP_NAME_MAX) {
		return EINVAL;
	}
	lck_mtx_lock(&qsee_lock);
	uint32_t id = 0;
	int lr = lookup_locked(name, &id);
	if (lr == 0) {
		if (appid_out) *appid_out = id;
		QSAY("load %s: already loaded as app id %u", name, id);
		lck_mtx_unlock(&qsee_lock);
		return 0;
	}
	if (lr >= 2) {
		lck_mtx_unlock(&qsee_lock);
		return EIO;
	}
	char path[256];
	snprintf(path, sizeof(path), "%s/%s.mdt", dir, name);
	uint8_t *mdt = NULL;
	size_t mdt_len = 0;
	if (sweet_qsee_read_file(path, &mdt, &mdt_len, 256 * 1024) != 0) {
		lck_mtx_unlock(&qsee_lock);
		return ENOENT; /* files not ready yet */
	}
	if (mdt_len < 0x40 || memcmp(mdt, "\177ELF", 4) != 0 || mdt[4] != 2) {
		kfree_data(mdt, mdt_len);
		lck_mtx_unlock(&qsee_lock);
		return EINVAL;
	}
	unsigned phnum = (unsigned)(mdt[0x38] | ((unsigned)mdt[0x39] << 8));
	if (phnum == 0 || phnum > 32) {
		kfree_data(mdt, mdt_len);
		lck_mtx_unlock(&qsee_lock);
		return EINVAL;
	}
	uint8_t *segs[32] = { 0 };
	size_t slens[32] = { 0 };
	size_t total = mdt_len;
	int ferr = 0;
	for (unsigned i = 0; i < phnum; i++) {
		snprintf(path, sizeof(path), "%s/%s.b%02u", dir, name, i);
		if (sweet_qsee_read_file(path, &segs[i], &slens[i], 4 * 1024 * 1024) != 0) {
			ferr = ENOENT;
			break;
		}
		if (slens[i] > (16 * 1024 * 1024) - total) {
			ferr = EINVAL;
			break;
		}
		total += slens[i];
	}
	struct qbuf img = { 0 };
	int rc = ferr ? ferr : ENOMEM;
	if (!ferr && qbuf_alloc(&img, total, 0x100000) == 0) {
		uint8_t *dst = (uint8_t *)img.va;
		memcpy(dst, mdt, mdt_len);
		size_t off = mdt_len;
		for (unsigned i = 0; i < phnum; i++) {
			if (segs[i] && slens[i]) {
				memcpy(dst + off, segs[i], slens[i]);
				off += slens[i];
			}
		}
		qbuf_sync_to_tz(&img, 0, total);
		uint64_t x[8] = { QSEE_SMC_APP_START, QSEE_ARGS_APP_START, mdt_len, total, img.pa };
		qsmc(x);
		unsigned n_seen = 0;
		abort_listeners(x, 0, "load", &n_seen);
		qbuf_free(&img);
		if ((int64_t)x[0] == 0 && (uint32_t)x[1] == QSEOS_RESULT_SUCCESS && !n_seen) {
			id = (uint32_t)x[3];
			if (appid_out) *appid_out = id;
			QSAY("load %s: SUCCESS app id %u (%u segs, %zu bytes)", name, id, phnum, total);
			rc = 0;
		} else {
			QSAY("load %s: FAILED x0 %lld res 0x%x seen %u", name, (long long)x[0], (unsigned)x[1], n_seen);
			qsee_stat_errs++;
			if (n_seen && lookup_locked(name, &id) == 0) {
				uint64_t y[8] = { QSEE_SMC_APP_SHUTDOWN, QSEE_ARGS_APP_SHUTDOWN, id };
				qsmc(y);
				abort_listeners(y, id, "unload", NULL);
			}
			rc = EIO;
		}
	}
	for (unsigned i = 0; i < phnum; i++) {
		if (segs[i]) kfree_data(segs[i], slens[i]);
	}
	kfree_data(mdt, mdt_len);
	lck_mtx_unlock(&qsee_lock);
	return rc;
}

static int
qsee_ta_unload(uint32_t appid)
{
	lck_mtx_lock(&qsee_lock);
	uint64_t x[8] = { QSEE_SMC_APP_SHUTDOWN, QSEE_ARGS_APP_SHUTDOWN, appid };
	qsmc(x);
	abort_listeners(x, appid, "unload", NULL);
	int rc = ((int64_t)x[0] == 0 && (uint32_t)x[1] == QSEOS_RESULT_SUCCESS) ? 0 : EIO;
	lck_mtx_unlock(&qsee_lock);
	return rc;
}

/* ---- Listeners (RPMB 0x2000, FS 10, TIME 11, GPFS 0x7000) — all under qsee_lock ---- */
struct qsee_lsnr {
	uint32_t id;
	uint32_t sb_len;
	const char *name;
	int optional;
	struct qbuf sb;
	int registered;
};

static struct qsee_lsnr g_lsnrs[] = {
	{ .id = RPMB_SERVICE, .sb_len = 0x6400, .name = "RPMB" },
	{ .id = FS_SERVICE,   .sb_len = 0x5000, .name = "FS" },
	{ .id = TIME_SERVICE, .sb_len = 0x5000, .name = "TIME" },
	{ .id = GPFS_SERVICE, .sb_len = GPFS_SB, .name = "GPFS", .optional = 1 },
};
#define N_LSNR (sizeof(g_lsnrs) / sizeof(g_lsnrs[0]))

static struct qbuf g_sgl;
static int g_gpfs_want;
static int g_gk_writes_allowed;
static int g_gk_enrol_allowed;          /* set only inside sweet_qsee_gk_provision, under qsee_lock */
static uint32_t g_write_attempts;
static uint32_t g_rpmb_size_half, g_rpmb_rwc;
static const struct nami_ta_fs_cb *g_fs_cb;
static void *g_fs_ctx;

static inline bool
fs_cb_owns(const char *path, bool *is_dir_out)
{
	return g_fs_cb != NULL && g_fs_cb->owns_path != NULL &&
	       g_fs_cb->owns_path(g_fs_ctx, path, is_dir_out);
}
static inline int
fs_cb_stat(const char *path, uint64_t *sz_out, bool *is_dir_out)
{
	return (g_fs_cb != NULL && g_fs_cb->stat != NULL) ? g_fs_cb->stat(g_fs_ctx, path, sz_out, is_dir_out) : ENOENT;
}
static inline int
fs_cb_read(const char *path, uint64_t off, void *buf, size_t len, size_t *got_out)
{
	return (g_fs_cb != NULL && g_fs_cb->read != NULL) ? g_fs_cb->read(g_fs_ctx, path, off, buf, len, got_out) : ENOENT;
}
static inline int
fs_cb_write(const char *path, uint64_t off, const void *buf, size_t len, uint32_t flags)
{
	return (g_fs_cb != NULL && g_fs_cb->write != NULL) ? g_fs_cb->write(g_fs_ctx, path, off, buf, len, flags) : EROFS;
}
static inline int
fs_cb_unlink(const char *path)
{
	return (g_fs_cb != NULL && g_fs_cb->unlink != NULL) ? g_fs_cb->unlink(g_fs_ctx, path) : EROFS;
}
static inline int
fs_cb_rename(const char *from_p, const char *to_p)
{
	return (g_fs_cb != NULL && g_fs_cb->rename != NULL) ? g_fs_cb->rename(g_fs_ctx, from_p, to_p) : EROFS;
}
static int32_t g_fs_errno;

#define VFS_FD_BASE 1000
#define VFS_NFD 16
static struct { int used, wr; uint32_t pos; char path[0x101]; } g_vfd[VFS_NFD];

/* Read-only host persist vnode fds for FS listener */
#define RO_FD_BASE 100
#define RO_NFD 16
static struct { int used; vnode_t vp; off_t pos; } g_rofd[RO_NFD];

static void
rofd_close_all(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	for (int i = 0; i < RO_NFD; i++) {
		if (g_rofd[i].used && g_rofd[i].vp) {
			if (vnode_getwithref(g_rofd[i].vp) == 0) {
				(void)vnode_close(g_rofd[i].vp, FREAD, ctx);
			}
		}
		bzero(&g_rofd[i], sizeof(g_rofd[i]));
	}
}

static int32_t
lx_from_errno(int err)
{
	switch (err) {
	case ENOENT: return LX_ENOENT;
	case EIO:    return LX_EIO;
	case EBADF:  return LX_EBADF;
	case EACCES:
	case EPERM:  return LX_EACCES;
	case EEXIST: return LX_EEXIST;
	case EINVAL: return LX_EINVAL;
	case EFBIG:  return LX_EFBIG;
	case ENOSPC: return LX_ENOSPC;
	case EROFS:  return LX_EROFS;
	default:     return LX_EIO;
	}
}

static uint32_t
fs_ret(uint8_t *b, uint32_t cmd, int32_t r)
{
	put_u32(b, cmd);
	put_u32(b + 4, (uint32_t)r);
	return 8;
}

static int32_t
fs_fail(int32_t e)
{
	g_fs_errno = e;
	return -1;
}

static uint32_t
fs_stat_resp(uint8_t *b, uint32_t cmd, int dir, uint64_t sz)
{
	bzero(b + 4, 0x80);
	put_u32(b, cmd);
	/* Linux arm64 struct stat offsets matching libdrmfs */
	put_u32(b + 0x14, dir ? (0040000u | 0700u) : (0100000u | 0600u));
	put_u32(b + 0x18, 1);
	put_u64(b + 0x34, sz);
	put_u32(b + 0x3c, 4096);
	put_u64(b + 0x44, (sz + 511) / 512);
	put_u32(b + 0x84, 0);
	return 0x88;
}

static uint32_t
serve_rpmb(uint8_t *b, uint32_t sb_len)
{
	uint32_t cmd = rd_u32(b);
	if (cmd == 0x101) {
		uint32_t ver = rd_u32(b + 4);
		int32_t st = g_rpmb_size_half ? 0 : -1;
		bzero(b, 0x28);
		put_u32(b, cmd);
		if (ver == 0) {
			put_u32(b + 4, 1); put_u32(b + 8, 0xffffffffu);
			return 0x14;
		}
		put_u32(b + 4, ver == 1 ? 1 : 2);
		put_u32(b + 8, (uint32_t)st);
		put_u32(b + 0xc, g_rpmb_size_half);
		put_u32(b + 0x10, g_rpmb_rwc);
		if (ver == 1) return 0x14;
		put_u32(b + 0x14, 9); /* UFS */
		return 0x28;
	}
	if (cmd == 0x104) {
		bzero(b, 0x10);
		put_u32(b, 0x104); put_u32(b + 4, 0xffffffffu); put_u32(b + 0xc, 0x10);
		return 0x10;
	}
	if (cmd == 0x102 || cmd == 0x103) {
		uint32_t n = rd_u32(b + 4), off = rd_u32(b + 0xc), rwc = rd_u32(b + 0x14);
		int32_t st = -1;
		uint32_t rlen = 0;
		if (cmd == 0x103) {
			if (!g_gk_writes_allowed || sweet_rpmb_mode_kern() != 2) {
				QSAY("RPMB WRITE refused (allowed=%d mode=%d)", g_gk_writes_allowed, sweet_rpmb_mode_kern());
				g_write_attempts++;
				put_u32(b + 4, (uint32_t)-1); put_u32(b + 8, 0); put_u32(b + 0xc, 0x14);
				return 0x14;
			}
			if (!rwc) rwc = n;
			int bad = (n < 1 || n > 64 || rwc < 1 || rwc > 64 || (n % rwc) != 0 ||
			    (uint64_t)off + (uint64_t)n * 512 > sb_len);
			for (uint32_t i = 0; !bad && i < n; i++) {
				const uint8_t *f = b + off + i * 512;
				uint16_t ft = (uint16_t)((f[510] << 8) | f[511]);
				uint32_t addr = (uint32_t)((f[504] << 8) | f[505]);
				uint32_t cnt = (uint32_t)((f[506] << 8) | f[507]);
				if (ft != 3 || addr < GK_BLK_LO || addr + (cnt ? cnt : 1) > GK_BLK_HI) {
					QSAY("RPMB WRITE outside GK range: type 0x%x addr %u cnt %u", ft, addr, cnt);
					bad = 1;
				}
			}
			if (bad) {
				g_write_attempts++;
			} else {
				uint8_t res_frame[512] = { 0 };
				int err = 0;
				for (uint32_t c = 0; !err && c < n / rwc; c++) {
					uint32_t got = 0;
					int32_t xe = 0;
					err = sweet_rpmb_xfer_kern(2, rwc, rwc, b + off + c * rwc * 512,
					    res_frame, &got, &xe, NULL, NULL);
					if (!err && (xe || got != 1)) err = EIO;
				}
				if (g_gk_enrol_allowed) {
					QSAY("gk provision: RPMB write addr %u frames %u -> %d",
					    (uint32_t)((b[off + 504] << 8) | b[off + 505]), n, err);
				}
				if (!err) {
					memcpy(b + 0x14, res_frame, 512);
					st = 0;
					rlen = 512;
				}
			}
		} else if ((uint64_t)off + 512 <= sb_len && n >= 1 && n <= 64 &&
		    (uint64_t)0x14 + (uint64_t)n * 512 <= sb_len) {
			uint32_t per = g_rpmb_rwc ? g_rpmb_rwc : n;
			uint32_t chunks = (n + per - 1) / per;
			uint8_t *out = (uint8_t *)kalloc_data((size_t)n * 512, Z_WAITOK | Z_ZERO);
			int err = (out && (uint64_t)off + (uint64_t)chunks * 512 <= sb_len) ? 0 : ENOMEM;
			uint32_t left = n, got_tot = 0;
			for (uint32_t c = 0; !err && c < chunks; c++) {
				uint32_t k = left < per ? left : per;
				uint32_t got = 0;
				int32_t xe = 0;
				err = sweet_rpmb_xfer_kern(1, k, 0, b + off + c * 512,
				    out + (size_t)got_tot * 512, &got, &xe, NULL, NULL);
				if (!err && (xe || got != k)) err = EIO;
				got_tot += k;
				left -= k;
			}
			if (!err) {
				memcpy(b + 0x14, out, (size_t)n * 512);
				st = 0;
				rlen = n * 512;
			}
			if (out) kfree_data(out, (size_t)n * 512);
		}
		put_u32(b + 4, (uint32_t)st); put_u32(b + 8, rlen); put_u32(b + 0xc, 0x14);
		return 0x14 + rlen;
	}
	put_u32(b + 4, 0xfffffff9u); put_u32(b + 8, 0); put_u32(b + 0xc, 0x14);
	return 0x14;
}

static int
map_persist_path(const char *tz, char *out, size_t len)
{
	if (strnstr(tz, "..", strlen(tz))) return -1;
	if (strncmp(tz, "/persist/", 9) == 0) {
		snprintf(out, len, "/var/local/tz/persist/%s", tz + 9);
		return 0;
	}
	return -1;
}

static uint32_t
serve_fs(uint8_t *b, uint32_t sb_len)
{
	if (sb_len < 0x110) return 0;
	uint32_t cmd = rd_u32(b);
	char p[0x101];
	bool is_dir = false;
	int k;

	/* 1. Try caller-supplied virtual filesystem callbacks first */
	switch (cmd) {
	case 0x202:
	case 0x203: {
		uint32_t fl = rd_u32(b + (cmd == 0x202 ? 0x104 : 0x108));
		memcpy(p, b + (cmd == 0x202 ? 4 : 8), 0x100); p[0x100] = 0;
		if (fs_cb_owns(p, &is_dir)) {
			if (is_dir) {
				return fs_ret(b, cmd, fs_fail(LX_ENOENT));
			}
			uint64_t sz = 0;
			int existed = (fs_cb_stat(p, &sz, NULL) == 0);
			if ((fl & 0x80) && (fl & 0x40) && existed) {
				return fs_ret(b, cmd, fs_fail(LX_EEXIST));
			}
			if (!existed && !(fl & 0x40)) {
				return fs_ret(b, cmd, fs_fail(LX_ENOENT));
			}
			for (k = 0; k < VFS_NFD && g_vfd[k].used; k++) {}
			if (k == VFS_NFD) {
				return fs_ret(b, cmd, fs_fail(LX_EEXIST));
			}
			if (!existed) {
				int we = fs_cb_write(p, 0, NULL, 0, NAMI_TA_FS_CREATE);
				if (we != 0) {
					return fs_ret(b, cmd, fs_fail(lx_from_errno(we)));
				}
				sz = 0;
			} else if ((fl & 0x200) && (fl & 3) != 0) {
				(void)fs_cb_write(p, 0, NULL, 0, NAMI_TA_FS_TRUNC);
				sz = 0;
			}
			g_vfd[k].used = 1;
			g_vfd[k].wr = (fl & 3) != 0;
			g_vfd[k].pos = (fl & 0x400) ? (uint32_t)sz : 0;
			strlcpy(g_vfd[k].path, p, sizeof(g_vfd[k].path));
			return fs_ret(b, cmd, VFS_FD_BASE + k);
		}
		if (fl & (0x40 | 0x200 | 0x400 | 1 | 2)) {
			g_write_attempts++;
			return fs_ret(b, cmd, fs_fail(LX_EROFS));
		}
		char hp[300];
		if (map_persist_path(p, hp, sizeof(hp)) != 0) {
			return fs_ret(b, cmd, fs_fail(LX_ENOENT));
		}
		for (k = 0; k < RO_NFD && g_rofd[k].used; k++) {}
		if (k == RO_NFD) return fs_ret(b, cmd, fs_fail(24));
		vnode_t vp = NULLVP;
		if (vnode_open(hp, FREAD, 0, 0, &vp, vfs_context_kernel()) != 0) {
			return fs_ret(b, cmd, fs_fail(LX_ENOENT));
		}
		vnode_put(vp);  /* retain usecount only; do not hold iocount across unmount */
		g_rofd[k].used = 1; g_rofd[k].vp = vp; g_rofd[k].pos = 0;
		return fs_ret(b, cmd, RO_FD_BASE + k);
	}
	case 0x206: {
		memcpy(p, b + 4, 0x100); p[0x100] = 0;
		if (fs_cb_owns(p, &is_dir)) {
			if (is_dir) {
				return fs_ret(b, cmd, fs_fail(LX_ENOSPC));
			}
			for (k = 0; k < VFS_NFD && g_vfd[k].used; k++) {}
			if (k == VFS_NFD) {
				return fs_ret(b, cmd, fs_fail(LX_ENOSPC));
			}
			int we = fs_cb_write(p, 0, NULL, 0, NAMI_TA_FS_CREATE | NAMI_TA_FS_TRUNC);
			if (we != 0) {
				return fs_ret(b, cmd, fs_fail(lx_from_errno(we)));
			}
			g_vfd[k].used = 1;
			g_vfd[k].wr = 1;
			g_vfd[k].pos = 0;
			strlcpy(g_vfd[k].path, p, sizeof(g_vfd[k].path));
			return fs_ret(b, cmd, VFS_FD_BASE + k);
		}
		g_write_attempts++;
		return fs_ret(b, cmd, fs_fail(LX_EROFS));
	}
	case 0x207: {
		int fd = (int)rd_u32(b + 4);
		uint32_t cnt = rd_u32(b + 8);
		int32_t r = -1;
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_fs_cb != NULL) {
			k = fd - VFS_FD_BASE;
			if (cnt <= 0x4e20 && 0x4e28 <= sb_len) {
				size_t got = 0;
				bzero(b + 4, 0x4e20);
				if (fs_cb_read(g_vfd[k].path, g_vfd[k].pos, b + 4, cnt, &got) == 0) {
					r = (int32_t)got;
					g_vfd[k].pos += (uint32_t)got;
				}
			}
		} else if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
			k = fd - RO_FD_BASE;
			if (cnt <= 0x4e20 && 0x4e28 <= sb_len) {
				bzero(b + 4, 0x4e20);
				int resid = 0;
				vfs_context_t ctx = vfs_context_kernel();
				if (vnode_getwithref(g_rofd[k].vp) == 0) {
					if (!vnode_isrecycled(g_rofd[k].vp) &&
					    vn_rdwr(UIO_READ, g_rofd[k].vp, (caddr_t)(b + 4), (int)cnt, g_rofd[k].pos,
					    UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) == 0) {
						r = (int32_t)cnt - resid;
						g_rofd[k].pos += r;
					}
					vnode_put(g_rofd[k].vp);
				}
			}
		}
		put_u32(b, cmd); put_u32(b + 0x4e24, (uint32_t)r);
		return 0x4e28;
	}
	case 0x208: {
		int fd = (int)rd_u32(b + 4);
		uint32_t cnt = sb_len >= 0x4e2c ? rd_u32(b + 0x4e28) : 0xffffffffu;
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_fs_cb != NULL) {
			k = fd - VFS_FD_BASE;
			if (g_vfd[k].wr && cnt <= 0x4e20 &&
			    fs_cb_write(g_vfd[k].path, g_vfd[k].pos, b + 8, cnt, 0) == 0) {
				g_vfd[k].pos += cnt;
				return fs_ret(b, cmd, (int32_t)cnt);
			}
			return fs_ret(b, cmd, fs_fail(LX_EFBIG));
		}
		g_write_attempts++;
		return fs_ret(b, cmd, fs_fail(LX_EROFS));
	}
	case 0x209: {
		int fd = (int)rd_u32(b + 4);
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used) {
			g_vfd[fd - VFS_FD_BASE].used = 0;
			return fs_ret(b, cmd, 0);
		}
		if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
			if (vnode_getwithref(g_rofd[fd - RO_FD_BASE].vp) == 0) {
				(void)vnode_close(g_rofd[fd - RO_FD_BASE].vp, FREAD, vfs_context_kernel());
			}
			g_rofd[fd - RO_FD_BASE].used = 0;
			g_rofd[fd - RO_FD_BASE].vp = NULLVP;
			return fs_ret(b, cmd, 0);
		}
		return fs_ret(b, cmd, fs_fail(LX_EBADF));
	}
	case 0x20a: { /* lseek */
		int fd = (int)rd_u32(b + 4);
		int32_t off = (int32_t)rd_u32(b + 8);
		uint32_t wh = rd_u32(b + 0xc);
		if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_fs_cb != NULL) {
			k = fd - VFS_FD_BASE;
			uint64_t len = 0;
			if (wh == 2 && fs_cb_stat(g_vfd[k].path, &len, NULL) != 0) {
				return fs_ret(b, cmd, fs_fail(LX_EIO));
			}
			int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)g_vfd[k].pos + off : (int64_t)len + off;
			if (np < 0 || np > 0x7fffffffLL) return fs_ret(b, cmd, fs_fail(LX_EINVAL));
			g_vfd[k].pos = (uint32_t)np;
			return fs_ret(b, cmd, (int32_t)np);
		}
		if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
			k = fd - RO_FD_BASE;
			struct vnode_attr va;
			VATTR_INIT(&va); VATTR_WANTED(&va, va_data_size);
			int ga_err = -1;
			if (vnode_getwithref(g_rofd[k].vp) == 0) {
				ga_err = vnode_isrecycled(g_rofd[k].vp) ? EIO : vnode_getattr(g_rofd[k].vp, &va, vfs_context_kernel());
				vnode_put(g_rofd[k].vp);
			}
			if (ga_err != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size))
				return fs_ret(b, cmd, fs_fail(LX_EIO));
			int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)g_rofd[k].pos + off : (int64_t)va.va_data_size + off;
			if (np < 0 || np > 0x7fffffffLL) return fs_ret(b, cmd, fs_fail(LX_EINVAL));
			g_rofd[k].pos = (off_t)np;
			return fs_ret(b, cmd, (int32_t)np);
		}
		return fs_ret(b, cmd, fs_fail(LX_EBADF));
	}
	case 0x20c: { /* unlink */
		memcpy(p, b + 4, 0x100); p[0x100] = 0;
		if (fs_cb_owns(p, &is_dir) && !is_dir) {
			for (k = 0; k < VFS_NFD; k++) {
				if (g_vfd[k].used && strcmp(g_vfd[k].path, p) == 0) {
					bzero(&g_vfd[k], sizeof(g_vfd[k]));
				}
			}
			int ue = fs_cb_unlink(p);
			return ue == 0 ? fs_ret(b, cmd, 0) : fs_ret(b, cmd, fs_fail(lx_from_errno(ue)));
		}
		g_write_attempts++;
		return fs_ret(b, cmd, fs_fail(LX_EROFS));
	}
	case 0x20e:
	case 0x20f:
	case 0x219: { /* fstat / lstat / stat */
		if (cmd == 0x20e) {
			int fd = (int)rd_u32(b + 4);
			if (fd >= VFS_FD_BASE && fd < VFS_FD_BASE + VFS_NFD && g_vfd[fd - VFS_FD_BASE].used && g_fs_cb != NULL) {
				uint64_t sz = 0;
				if (fs_cb_stat(g_vfd[fd - VFS_FD_BASE].path, &sz, NULL) == 0) {
					return fs_stat_resp(b, cmd, 0, sz);
				}
			}
			if (fd >= RO_FD_BASE && fd < RO_FD_BASE + RO_NFD && g_rofd[fd - RO_FD_BASE].used) {
				struct vnode_attr va;
				VATTR_INIT(&va); VATTR_WANTED(&va, va_data_size);
				int ga_err = -1;
				if (vnode_getwithref(g_rofd[fd - RO_FD_BASE].vp) == 0) {
					ga_err = vnode_isrecycled(g_rofd[fd - RO_FD_BASE].vp) ? EIO :
					    vnode_getattr(g_rofd[fd - RO_FD_BASE].vp, &va, vfs_context_kernel());
					vnode_put(g_rofd[fd - RO_FD_BASE].vp);
				}
				if (ga_err == 0 && VATTR_IS_SUPPORTED(&va, va_data_size)) {
					return fs_stat_resp(b, cmd, 0, va.va_data_size);
				}
			}
		} else {
			memcpy(p, b + 4, 0x100); p[0x100] = 0;
			if (fs_cb_owns(p, &is_dir)) {
				if (is_dir) return fs_stat_resp(b, cmd, 1, 4096);
				uint64_t sz = 0;
				if (fs_cb_stat(p, &sz, NULL) == 0) {
					return fs_stat_resp(b, cmd, 0, sz);
				}
			}
		}
		put_u32(b, cmd); put_u32(b + 0x84, (uint32_t)fs_fail(LX_ENOENT));
		return 0x88;
	}
	case 0x214: { /* testdir */
		memcpy(p, b + 4, 0x100); p[0x100] = 0;
		if (fs_cb_owns(p, &is_dir) && is_dir) {
			return fs_ret(b, cmd, 0);
		}
		return fs_ret(b, cmd, fs_fail(LX_ENOENT));
	}
	case 0x216: /* fsync */
		return fs_ret(b, cmd, 0);
	case 0x21e: /* errno */
		return fs_ret(b, cmd, g_fs_errno);
	default:
		return fs_ret(b, cmd, fs_fail(LX_EINVAL));
	}
}

static uint32_t
serve_gpfs(uint8_t *b, uint32_t sb_len)
{
	if (sb_len < 0x204) return 0;
	uint32_t cmd = rd_u32(b), op = cmd & 3, base = cmd >> 2;
	if (cmd == 12) {
		put_u32(b + 4, 2); put_u32(b + 8, 0);
		return 12;
	}
	if (cmd > 12) {
		put_u32(b + 4, LX_EINVAL); put_u32(b + 8, 0);
		return 12;
	}
	char p[0x101];
	memcpy(p, b + 4, 0x100); p[0x100] = 0;
	bool is_dir = false;
	bool owned = (base == 0 && fs_cb_owns(p, &is_dir) && !is_dir);
	if (!owned) {
		if (op != 0) g_write_attempts++;
		put_u32(b + 4, op == 0 ? LX_ENOENT : LX_EROFS);
		put_u32(b + 8, 0);
		return op <= 1 ? 12 : 8;
	}
	int32_t off = (int32_t)rd_u32(b + 0x104);
	uint32_t len = rd_u32(b + 0x108), e = 0, cnt = 0;
	switch (op) {
	case 0:
		if (off < 0 || 0xc + (uint64_t)len > sb_len) e = LX_EINVAL;
		else {
			size_t got = 0;
			int re = fs_cb_read(p, (uint64_t)off, b + 0xc, len, &got);
			if (re != 0) e = (uint32_t)lx_from_errno(re);
			else cnt = (uint32_t)got;
		}
		put_u32(b + 4, e); put_u32(b + 8, cnt);
		return 0xc + cnt;
	case 1: {
		if (off < 0 || 0x110 + (uint64_t)len > sb_len) e = LX_EINVAL;
		else {
			int we = fs_cb_write(p, (uint64_t)off, b + 0x110, len, NAMI_TA_FS_CREATE);
			if (we != 0) e = (uint32_t)lx_from_errno(we);
			else cnt = len;
		}
		put_u32(b + 4, e); put_u32(b + 8, cnt);
		return 12;
	}
	case 2: {
		int ue = fs_cb_unlink(p);
		if (ue != 0) e = (uint32_t)lx_from_errno(ue);
		put_u32(b + 4, e);
		return 8;
	}
	default: {
		char q[0x101];
		memcpy(q, b + 0x104, 0x100); q[0x100] = 0;
		bool is_dir2 = false;
		if (!fs_cb_owns(q, &is_dir2) || is_dir2) {
			g_write_attempts++;
			e = LX_EROFS;
		} else {
			int rne = fs_cb_rename(p, q);
			if (rne != 0) e = (uint32_t)lx_from_errno(rne);
		}
		put_u32(b + 4, e);
		return 8;
	}
	}
}

static uint32_t
serve_time(uint8_t *b)
{
	uint32_t cmd = rd_u32(b);
	bzero(b, 0x10);
	put_u32(b, cmd); put_u32(b + 4, 0xffffffffu);
	return 0x10;
}

static void
lsnr_down_locked(void)
{
	rofd_close_all();
	for (unsigned i = 0; i < N_LSNR; i++) {
		struct qsee_lsnr *l = &g_lsnrs[i];
		if (!l->registered) continue;
		uint64_t x[8] = { QSEE_SMC_LSTNR_DEREG, QSEE_ARGS_LSTNR_DEREG, l->id };
		int64_t rc = qsmc(x);
		if (rc == 0 && (uint32_t)x[1] == 0) {
			l->registered = 0;
			qbuf_free(&l->sb);
		} else {
			QSAY("listener %#x dereg failed (x0 %lld res %#x); sb leaked", l->id, (long long)rc, (unsigned)x[1]);
		}
	}
	qbuf_free(&g_sgl);
}

static int
lsnr_up_locked(int want_gpfs)
{
	g_gpfs_want = want_gpfs;
	g_fs_errno = 0;
	if (sweet_rpmb_info_kern(&g_rpmb_size_half, &g_rpmb_rwc) != 0) {
		g_rpmb_size_half = 0;
		g_rpmb_rwc = 0;
	}
	if (!g_sgl.va && qbuf_alloc(&g_sgl, PAGE_SIZE, PAGE_SIZE) != 0) return -1;
	for (unsigned i = 0; i < N_LSNR; i++) {
		struct qsee_lsnr *l = &g_lsnrs[i];
		if (l->optional && !g_gpfs_want) continue;
		if (l->registered) {
			/* Prior dereg failed and TZ still holds this listener + sb: reuse it cleanly. */
			if (l->sb.va) {
				bzero((void *)l->sb.va, l->sb.size);
				qbuf_sync_to_tz(&l->sb, 0, l->sb.size);
			}
			continue;
		}
		if (qbuf_alloc(&l->sb, l->sb_len, PAGE_SIZE) != 0) {
			if (l->optional) continue;
			lsnr_down_locked();
			return -1;
		}
		uint64_t x[8] = { QSEE_SMC_LSTNR_REG_SI, QSEE_ARGS_LSTNR_REG, l->id, l->sb.pa, (uint32_t)l->sb.size };
		int64_t rc = qsmc(x);
		if (rc) {
			uint64_t y[8] = { QSEE_SMC_LSTNR_REG, QSEE_ARGS_LSTNR_REG, l->id, l->sb.pa, (uint32_t)l->sb.size };
			rc = qsmc(y);
			memcpy(x, y, sizeof(x));
		}
		if (rc || (uint32_t)x[1]) {
			QSAY("listener %#x (%s) register failed x0 %lld res %#x", l->id, l->name, (long long)rc, (unsigned)x[1]);
			qbuf_free(&l->sb);
			if (l->optional) continue;
			lsnr_down_locked();
			return -1;
		}
		l->registered = 1;
	}
	return 0;
}

static void
serve_one_locked(uint64_t x[8], uint32_t id)
{
	struct qsee_lsnr *l = NULL;
	for (unsigned i = 0; i < N_LSNR; i++) {
		if (g_lsnrs[i].id == id && g_lsnrs[i].registered) { l = &g_lsnrs[i]; break; }
	}
	if (!l) {
		uint64_t y[8] = { QSEE_SMC_LSTNR_RESP, QSEE_ARGS_LSTNR_RESP, id, QSEOS_RESULT_FAILURE };
		qsmc(y);
		memcpy(x, y, 4 * sizeof(uint64_t));
		return;
	}
	qbuf_sync_from_tz(&l->sb, 0, l->sb.size);
	uint8_t *buf = (uint8_t *)l->sb.va;
	uint32_t n = id == RPMB_SERVICE ? serve_rpmb(buf, (uint32_t)l->sb.size) :
	    id == FS_SERVICE ? serve_fs(buf, (uint32_t)l->sb.size) :
	    id == GPFS_SERVICE ? serve_gpfs(buf, (uint32_t)l->sb.size) : serve_time(buf);
	qbuf_sync_to_tz(&l->sb, 0, n);
	qsee_stat_lsnr++;
	uint64_t y[8] = { QSEE_SMC_LSTNR_RESP_WL, QSEE_ARGS_LSTNR_RESP_WL, id, QSEOS_RESULT_SUCCESS, g_sgl.pa, 32 };
	qsmc(y);
	memcpy(x, y, 4 * sizeof(uint64_t));
}

static int
serve_loop_locked(uint64_t x[8], uint32_t appid)
{
	for (int round = 0; round < 4000; round++) {
		if ((int64_t)x[0]) return 0;
		uint32_t res = (uint32_t)x[1], type = (uint32_t)x[2], data = (uint32_t)x[3];
		if (res == QSEOS_RESULT_INCOMPLETE) {
			serve_one_locked(x, data);
			continue;
		}
		if (res == QSEOS_RESULT_BLOCKED) {
			uint64_t y[8] = { QSEE_SMC_CONT_BLOCKED_SI, QSEE_ARGS_CONT_BLOCKED, type };
			if (qsmc(y)) {
				uint64_t w[8] = { QSEE_SMC_CONT_BLOCKED, QSEE_ARGS_CONT_BLOCKED, appid };
				qsmc(w);
				memcpy(x, w, 4 * sizeof(uint64_t));
			} else {
				memcpy(x, y, 4 * sizeof(uint64_t));
			}
			continue;
		}
		return 0;
	}
	return 1;
}

/* ---- Persistent 3-page cache for fpc_send64 (zero per-call kmem_alloc_contig) ---- */
static struct qbuf g_fpc_sb, g_fpc_bulk, g_fpc_arg;

static int
fpc_send64_locked(uint32_t appid, uint8_t *data, size_t len, const char *what, int serve_lsnr)
{
	if (len > PAGE_SIZE) return 2;
	if (!g_fpc_sb.va && qbuf_alloc(&g_fpc_sb, PAGE_SIZE, PAGE_SIZE) != 0) return 2;
	if (!g_fpc_bulk.va && qbuf_alloc(&g_fpc_bulk, PAGE_SIZE, PAGE_SIZE) != 0) return 2;
	if (!g_fpc_arg.va && qbuf_alloc(&g_fpc_arg, PAGE_SIZE, PAGE_SIZE) != 0) return 2;

	uint8_t *sb = (uint8_t *)g_fpc_sb.va;
	uint8_t *bulk = (uint8_t *)g_fpc_bulk.va;
	uint8_t *arg = (uint8_t *)g_fpc_arg.va;
	bzero(sb, 0x80);
	bzero(arg, 0x100);
	memcpy(bulk, data, len);
	if (len < PAGE_SIZE) bzero(bulk + len, PAGE_SIZE - len);

	put_u32(sb + 0, (uint32_t)len);
	put_u64(sb + 4, g_fpc_bulk.pa);
	put_u64(arg + 0, g_fpc_sb.pa + 0x40);
	put_u64(arg + 8, 0x40);
	put_u64(arg + 16, g_fpc_arg.pa + 0x80);
	put_u64(arg + 24, 8 * MAX_ION_FD);
	put_u32(arg + 0x80, SGLIST_SET(1, 1, 4));
	put_u32(arg + 0x84, (uint32_t)g_fpc_bulk.size);

	qbuf_sync_to_tz(&g_fpc_bulk, 0, PAGE_SIZE);
	qbuf_sync_to_tz(&g_fpc_sb, 0, 0x80);
	qbuf_sync_to_tz(&g_fpc_arg, 0, 0x100);

	int rc = 0;
	uint64_t x[8] = { QSEE_SMC_SEND_DATA_WL, QSEE_ARGS_SEND_DATA_WL, appid, g_fpc_sb.pa, 0x40, g_fpc_arg.pa };
	qsmc(x);
	if (serve_lsnr) {
		if (serve_loop_locked(x, appid)) rc = 4;
	} else {
		unsigned n_seen = 0;
		abort_listeners(x, appid, what, &n_seen);
		if (n_seen) rc = 4;
	}
	if (rc == 0 && ((int64_t)x[0] || (uint32_t)x[1] != QSEOS_RESULT_SUCCESS)) {
		QSAY("%s: TZ err x0 %lld res %#x", what, (long long)x[0], (unsigned)x[1]);
		qsee_stat_errs++;
		rc = 3;
	}
	if (rc == 0) {
		qbuf_sync_from_tz(&g_fpc_sb, 0, 0x80);
		qbuf_sync_from_tz(&g_fpc_bulk, 0, len);
		memcpy(data, bulk, len);
	}
	/* Also after a failure: the payload can be a key or an auth token. */
	bzero(bulk, PAGE_SIZE);
	qbuf_sync_to_tz(&g_fpc_bulk, 0, PAGE_SIZE);
	return rc;
}

struct qsee_hat_info {
	uint8_t  version;
	uint64_t challenge;
	uint32_t authenticator_type;
};

static void
qsee_hat_parse(const uint8_t t[QSEE_HAT_LEN], struct qsee_hat_info *i)
{
	bzero(i, sizeof(*i));
	i->version = t[0];
	for (int k = 8; k >= 1; k--) i->challenge = (i->challenge << 8) | t[k];
	i->authenticator_type = ((uint32_t)t[25] << 24) | ((uint32_t)t[26] << 16) | ((uint32_t)t[27] << 8) | t[28];
}

/* ---- Keymaster + Gatekeeper (0x200 / 0x205 / 0x1002 uid 0x7e000001) ---- */
static int
km_send_locked(uint32_t km_id, const uint8_t *req, uint32_t req_len, uint32_t sb_len,
    uint32_t rsp_off, uint32_t tz_rsp_len, uint8_t *resp, uint32_t rsp_len, uint32_t uid)
{
	if (req_len < 4 || req_len > sb_len || rsp_off > sb_len ||
	    tz_rsp_len > sb_len - rsp_off || rsp_len > sb_len - rsp_off) {
		QSAY("REFUSED km bounds req_len %u rsp_off %u tz_rsp_len %u rsp_len %u sb_len %u",
		    req_len, rsp_off, tz_rsp_len, rsp_len, sb_len);
		return -2;
	}
	uint32_t cmd = rd_u32(req);
	if (!(cmd == 0x200 || cmd == 0x205 || (cmd == 0x1002 && uid == QSEE_GK_UID) ||
	    (cmd == 0x1001 && uid == QSEE_GK_UID && g_gk_enrol_allowed && req_len >= 0x20 &&
	    rd_u32(req + 4) == QSEE_GK_UID && rd_u32(req + 0xc) == 0 && rd_u32(req + 0x14) == 0))) {
		QSAY("REFUSED km cmd %#x uid %#x", cmd, uid);
		return -2;
	}
	struct qbuf sb = { 0 }, arg = { 0 };
	if (qbuf_alloc(&sb, sb_len, PAGE_SIZE) != 0) return -1;
	if (qbuf_alloc(&arg, PAGE_SIZE, PAGE_SIZE) != 0) { qbuf_free(&sb); return -1; }

	memcpy((void *)sb.va, req, req_len);
	uint8_t *a = (uint8_t *)arg.va;
	put_u64(a + 0, sb.pa + rsp_off);
	put_u64(a + 8, tz_rsp_len);
	put_u64(a + 16, arg.pa + 0x80);
	put_u64(a + 24, 8 * MAX_ION_FD);
	qbuf_sync_to_tz(&sb, 0, sb_len);
	qbuf_sync_to_tz(&arg, 0, 0x100);

	uint64_t x[8] = { QSEE_SMC_SEND_DATA_WL, QSEE_ARGS_SEND_DATA_WL, km_id, sb.pa, req_len, arg.pa };
	qsmc(x);
	int rc = -1;
	if (serve_loop_locked(x, km_id) == 0 && (int64_t)x[0] == 0 && (uint32_t)x[1] == QSEOS_RESULT_SUCCESS) {
		qbuf_sync_from_tz(&sb, rsp_off, rsp_len);
		memcpy(resp, (const uint8_t *)sb.va + rsp_off, rsp_len);
		rc = 0;
	}
	qbuf_free(&arg);
	qbuf_free(&sb);
	return rc;
}

static int
gk_verify_locked(uint32_t km_id, uint64_t challenge, const char *pw, uint8_t hat[QSEE_HAT_LEN], uint32_t *hat_len)
{
	uint8_t *handle = NULL;
	size_t hl = 0;
	if (read_file_internal(QSEE_GK_HANDLE_PATH, &handle, &hl, 512, 1) != 0) {
		QSAY("gk VERIFY: cannot read %s", QSEE_GK_HANDLE_PATH);
		return -1;
	}
	uint32_t plen = (uint32_t)strlen(pw);
	uint32_t req_len = 0x20 + (uint32_t)hl + plen;
	uint32_t rsp_off = (req_len + 0x3f) & ~0x3fu;
	if (req_len > 0x400 || rsp_off + 0x100 > 0xa000) {
		bzero(handle, hl);
		kfree_data(handle, hl);
		return -1;
	}
	uint8_t *req = (uint8_t *)kalloc_data(0x400, Z_WAITOK | Z_ZERO);
	uint8_t rsp[0x100] = { 0 };
	if (!req) { bzero(handle, hl); kfree_data(handle, hl); return -1; }
	put_u32(req + 0, 0x1002);
	put_u32(req + 4, QSEE_GK_UID);
	put_u64(req + 8, challenge);
	put_u32(req + 0x10, 0x20);
	put_u32(req + 0x14, (uint32_t)hl);
	put_u32(req + 0x18, 0x20 + (uint32_t)hl);
	put_u32(req + 0x1c, plen);
	memcpy(req + 0x20, handle, hl);
	memcpy(req + 0x20 + hl, pw, plen);
	bzero(handle, hl);
	kfree_data(handle, hl);

	int prev_rpmb = sweet_rpmb_set_mode_kern(2);
	g_gk_writes_allowed = 1;
	int rc = km_send_locked(km_id, req, req_len, 0xa000, rsp_off, 0xa000 - rsp_off, rsp, sizeof(rsp), QSEE_GK_UID);
	g_gk_writes_allowed = 0;
	if (prev_rpmb >= 0) {
		(void)sweet_rpmb_set_mode_kern(prev_rpmb);
	}
	bzero(req, 0x400);
	kfree_data(req, 0x400);

	int32_t kst = (int32_t)rd_u32(rsp);
	uint32_t hoff = rd_u32(rsp + 4), hlen = rd_u32(rsp + 8);
	*hat_len = 0;
	if (!rc && !kst && hlen == QSEE_HAT_LEN && hoff <= sizeof(rsp) && hlen <= sizeof(rsp) - hoff) {
		memcpy(hat, rsp + hoff, QSEE_HAT_LEN);
		*hat_len = QSEE_HAT_LEN;
	}
	bzero(rsp, sizeof(rsp));
	return rc ? -1 : kst;
}

/* ---- SYS-05: one-time Gatekeeper credential for the test uid (kern.sweet_gk_provision) ---- */
static int
sweet_qsee_write_file(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int resid = 0;
	(void)sweet_vfs_mkdir(dir, 0755);
	int err = vnode_open(tmp, O_CREAT | O_TRUNC | O_NOFOLLOW | FWRITE, 0600, 0, &vp, ctx);
	if (err) {
		return err;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0600);
	VATTR_SET(&va, va_uid, 0);
	VATTR_SET(&va, va_gid, 0);
	VATTR_SET(&va, va_data_size, 0);
	err = vnode_setattr(vp, &va, ctx);
	if (!err) {
		err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)data, (int)len, 0, UIO_SYSSPACE, IO_UNIT | IO_SYNC,
		    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (!err && resid) {
			err = EIO;
		}
	}
	if (!err) {
		err = VNOP_FSYNC(vp, MNT_WAIT, ctx);
	}
	(void)vnode_close(vp, FWRITE, ctx);
	return err ? err : sweet_vfs_rename(tmp, path);
}

/*
 * First enroll of uid 0x7e000001 (vendor GatekeeperHalDevice::enroll_legacy): {0x1001, uid, handle off/len 0/0,
 * current password off/len 0/0, new password off/len}, sb 0xa000; reply {status, off, len} + handle. The password is
 * random, stored first (so a failure after the TA enrolled can simply be run again) and never logged.
 */
static int
sweet_qsee_gk_provision(void)
{
	static const char hexd[] = "0123456789abcdef";
	uint8_t *old = NULL, *rsp = NULL, *req = NULL;
	size_t ol = 0;
	char pw[80] = { 0 };
	uint8_t hat[QSEE_HAT_LEN] = { 0 };
	uint32_t km = 0, plen = 0, hl = 0;

	int err = read_file_internal(QSEE_GK_HANDLE_PATH, &old, &ol, 512, 0);
	if (err != ENOENT) {
		if (!err) {
			bzero(old, ol);
			kfree_data(old, ol);
			err = EEXIST;
		}
		QSAY("gk provision: refused, %s is present or unreadable (%d)", QSEE_GK_HANDLE_PATH, err);
		return err;
	}
	if (sweet_rpmb_mode_kern() < 1) {
		QSAY("gk provision: refused, kern.sweet_rpmb is off");
		return ENXIO;
	}
	err = read_file_internal(QSEE_GK_PW_PATH, &old, &ol, 64, 1);
	if (!err) {
		plen = (uint32_t)(ol < sizeof(pw) - 1 ? ol : sizeof(pw) - 1);
		memcpy(pw, old, plen);
		bzero(old, ol);
		kfree_data(old, ol);
		while (plen > 0 && (pw[plen - 1] == '\n' || pw[plen - 1] == '\r')) pw[--plen] = 0;
	} else if (err == ENOENT) {
		uint8_t rnd[16];
		read_random(rnd, sizeof(rnd));
		for (unsigned i = 0; i < sizeof(rnd); i++) {
			pw[2 * i] = hexd[rnd[i] >> 4];
			pw[2 * i + 1] = hexd[rnd[i] & 15];
		}
		bzero(rnd, sizeof(rnd));
		plen = 32;
		err = sweet_qsee_write_file("/private/var/local/fpc", QSEE_GK_PW_PATH ".tmp", QSEE_GK_PW_PATH, (const uint8_t *)pw, plen);
	}
	if (err || plen < 8 || plen >= 64) {
		QSAY("gk provision: password file error %d", err);
		bzero(pw, sizeof(pw));
		return err ? err : EINVAL;
	}

	req = (uint8_t *)kalloc_data(0x400, Z_WAITOK | Z_ZERO);
	rsp = (uint8_t *)kalloc_data(0x400, Z_WAITOK | Z_ZERO);
	put_u32(req, 0x1001);
	put_u32(req + 4, QSEE_GK_UID);
	put_u32(req + 0x18, 0x20);
	put_u32(req + 0x1c, plen);
	memcpy(req + 0x20, pw, plen);
	uint32_t req_len = 0x20 + plen, rsp_off = (req_len + 0x3f) & ~0x3fu;

	lck_mtx_lock(&qsee_lock);
	g_write_attempts = 0;
	if (lookup_locked("keymaster64", &km) != 0 || lsnr_up_locked(0) != 0) {
		err = ENXIO;
		goto out;
	}
	int prev = sweet_rpmb_set_mode_kern(2);
	g_gk_enrol_allowed = g_gk_writes_allowed = 1;
	int rc = km_send_locked(km, req, req_len, 0xa000, rsp_off, 0xa000 - rsp_off, rsp, 0x400, QSEE_GK_UID);
	g_gk_enrol_allowed = g_gk_writes_allowed = 0;
	if (prev >= 0) {
		(void)sweet_rpmb_set_mode_kern(prev);
	}
	int32_t kst = (int32_t)rd_u32(rsp);
	uint32_t hoff = rd_u32(rsp + 4), hlen = rd_u32(rsp + 8);
	QSAY("gk provision: ENROLL rc %d status %d handle off %u len %u, refused writes %u", rc, kst, hoff, hlen,
	    (unsigned)g_write_attempts);
	if (rc || kst || !hlen || hlen > 512 || hoff > 0x400 || hlen > 0x400 - hoff) {
		err = EIO;
		goto out;
	}
	err = sweet_qsee_write_file("/private/var/local/tz/gk", QSEE_GK_HANDLE_PATH ".tmp", QSEE_GK_HANDLE_PATH, rsp + hoff, hlen);
	if (err) {
		QSAY("gk provision: storing the handle failed (%d)", err);
		goto out;
	}
	int vr = gk_verify_locked(km, 0x5359533035ull, pw, hat, &hl);
	struct qsee_hat_info hi = { 0 };
	if (hl == QSEE_HAT_LEN) {
		qsee_hat_parse(hat, &hi);
	}
	QSAY("gk provision: VERIFY status %d token len %u type %u challenge %s", vr, hl, hi.authenticator_type,
	    hi.challenge == 0x5359533035ull ? "matches" : "MISMATCH");
	if (vr || hl != QSEE_HAT_LEN || hi.challenge != 0x5359533035ull) {
		err = EAUTH;
	}
out:
	lsnr_down_locked();
	lck_mtx_unlock(&qsee_lock);
	bzero(pw, sizeof(pw));
	bzero(hat, sizeof(hat));
	bzero(req, 0x400);
	kfree_data(req, 0x400);
	bzero(rsp, 0x400);
	kfree_data(rsp, 0x400);
	return err;
}

static int
sysctl_sweet_gk_provision SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	return value == 1 ? sweet_qsee_gk_provision() : EINVAL;
}
SYSCTL_PROC(_nami_sec, OID_AUTO, gk_provision, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_gk_provision, "I", "SYS-05: 1 = create the Touch ID enrol credential (GK uid 0x7e000001) once");

static int
qsee_ta_send(uint32_t appid, struct nami_ta_cmd *cmd)
{
	const char *tag = (cmd->tag && cmd->tag[0]) ? cmd->tag : "ta";

	lck_mtx_lock(&qsee_lock);
	g_write_attempts = 0;

	if ((cmd->flags & NAMI_TA_CMD_INPLACE) != 0u) {
		if (cmd->req_len > PAGE_SIZE) {
			lck_mtx_unlock(&qsee_lock);
			return EINVAL;
		}
		int want_lsnr = ((cmd->flags & NAMI_TA_CMD_SERVICES) != 0u) || (cmd->fs != NULL);
		int want_gpfs = (cmd->fs != NULL);
		if (want_lsnr && lsnr_up_locked(want_gpfs) != 0) {
			lsnr_down_locked();
			lck_mtx_unlock(&qsee_lock);
			return EIO;
		}
		g_fs_cb = cmd->fs;
		g_fs_ctx = cmd->fs_ctx;
		bzero(g_vfd, sizeof(g_vfd));
		int r = fpc_send64_locked(appid, (uint8_t *)cmd->resp, cmd->req_len, tag, want_lsnr);
		g_fs_cb = NULL;
		g_fs_ctx = NULL;
		bzero(g_vfd, sizeof(g_vfd));
		if (want_lsnr) {
			lsnr_down_locked();
		}
		int wa = g_write_attempts;
		lck_mtx_unlock(&qsee_lock);
		if (wa != 0) {
			return EACCES;
		}
		if (r != 0) {
			return EIO;
		}
		cmd->resp_actual = cmd->req_len;
		return 0;
	}

	/* Split request/response buffer: validated Keymaster/Gatekeeper direct shared-buffer transport. */
	if (cmd->req_len < 4u || cmd->req_len > 0x400u || cmd->resp_len > 0x4000u) {
		lck_mtx_unlock(&qsee_lock);
		return EINVAL;
	}
	uint32_t km_cmd = rd_u32((const uint8_t *)cmd->req);
	uint32_t uid = (km_cmd == 0x1002u && cmd->req_len >= 8u) ? rd_u32((const uint8_t *)cmd->req + 4) : 0u;
	uint32_t sb_len = (km_cmd == 0x1002u) ? 0xa000u : 0x1000u;
	uint32_t rsp_off = ((uint32_t)cmd->req_len + 0x3fu) & ~0x3fu;
	if (rsp_off >= sb_len || cmd->resp_len > (size_t)(sb_len - rsp_off)) {
		lck_mtx_unlock(&qsee_lock);
		return EINVAL;
	}
	uint32_t tz_rsp_len = (km_cmd == 0x205u) ? (uint32_t)cmd->resp_len : (sb_len - rsp_off);

	if (lsnr_up_locked(0) != 0) {
		lsnr_down_locked();
		lck_mtx_unlock(&qsee_lock);
		return EIO;
	}
	int prev_rpmb = -1;
	int auth_wr = ((cmd->flags & NAMI_TA_CMD_AUTH_WRITE) != 0u && km_cmd == 0x1002u && uid == QSEE_GK_UID);
	if (auth_wr) {
		prev_rpmb = sweet_rpmb_set_mode_kern(2);
		g_gk_writes_allowed = 1;
	}
	int rc = km_send_locked(appid, (const uint8_t *)cmd->req, (uint32_t)cmd->req_len,
	    sb_len, rsp_off, tz_rsp_len, (uint8_t *)cmd->resp, (uint32_t)cmd->resp_len, uid);
	g_gk_writes_allowed = 0;
	if (prev_rpmb >= 0) {
		(void)sweet_rpmb_set_mode_kern(prev_rpmb);
	}
	lsnr_down_locked();
	int wa = g_write_attempts;
	lck_mtx_unlock(&qsee_lock);
	if (wa != 0) {
		return EACCES;
	}
	if (rc == -2) {
		return EPERM;
	}
	if (rc != 0) {
		return EIO;
	}
	cmd->resp_actual = cmd->resp_len;
	return 0;
}

#include "nami_startup.h"

static const struct nami_qsee_fs_ops sweet_qsee_fs_ops = {
	NAMI_OPS_INIT(NAMI_QSEE_FS_OPS_ABI_VERSION, struct nami_qsee_fs_ops),
	.read_file  = sweet_qsee_read_file,
	.write_file = sweet_qsee_write_file,
};

static const struct nami_ta_ops qsee_ta_ops = {
	NAMI_OPS_INIT(NAMI_TA_OPS_ABI_VERSION, struct nami_ta_ops),
	.lookup    = qsee_ta_lookup,
	.load      = qsee_ta_load,
	.unload    = qsee_ta_unload,
	.send      = qsee_ta_send,
	.get_stats = qsee_ta_get_stats,
};

static void
sweet_qsee_startup(void)
{
	(void)nami_qsee_fs_register(&sweet_qsee_fs_ops);
	(void)nami_ta_register(&qsee_ta_ops);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_COMMS, "qsee_fs_hooks", sweet_qsee_startup);
#endif /* ARM64_BOARD_CONFIG_NAMI */
