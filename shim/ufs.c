/*
 * Polled UFS access for the shim, on the host ABL leaves running, gated
 * strictly on FDT discovery (`qcom,ufshc`, `google,gs101-ufs`, `samsung,exynos-ufs`,
 * or generic `jedec,ufs-*`) and explicit device-pack write policy (default-deny).
 *
 * Runs with the MMU off (all memory Device, so DMA needs no cache
 * maintenance). Takes over the transfer request list with our own buffers
 * and issues one SCSI command at a time on LUN 0 with inline-crypto UTRD/PRDT
 * bits explicitly cleared. Writes are restricted to the scratch/rescue tail of
 * the explicitly permitted partition (`part_name`), and refused completely when
 * no partition is permitted or `-DSHIM_NO_UFS_WRITE` is set.
 *
 * Register layout and descriptor formats: JEDEC UFSHCI (JESD223).
 */
#include <stdint.h>
#include "log.h"
#include "ufs.h"
#include "util.h"
#if defined(__aarch64__) && !defined(__linux__) && !defined(__APPLE__)
#include "decon.h"
#endif

#define REG_CAP		0x00
#define REG_VER		0x08
#define REG_HCDDID	0x10
#define REG_HCPMID	0x14
#define REG_IS		0x20
#define REG_HCS		0x30
#define REG_HCE		0x34
#define REG_UTRLBA	0x50
#define REG_UTRLBAU	0x54
#define REG_UTRLDBR	0x58
#define REG_UTRLCLR	0x5c
#define REG_UTRLRSR	0x60
#define REG_UICCMD	0x90
#define REG_UICCMDARG1	0x94
#define REG_UICCMDARG2	0x98
#define REG_UICCMDARG3	0x9c

/* Exynos / GS201 vendor-specific UFSHCI registers (offset from HCI base). */
#define EXYNOS_VS_UTRL_NEXUS_TYPE	0x1140u
#define EXYNOS_VS_CLKSTOP_CTRL		0x11b0u
#define EXYNOS_VS_CLKSTOP_MASK		0x1fu

#define CAP_64AS	(1u << 24)
#define CAP_CRYPTO	(1u << 28)
#define HCE_CGE		(1u << 1)
#define HCS_DP		(1u << 0)
#define HCS_UTRLRDY	(1u << 1)
#define HCS_UCRDY	(1u << 3)
#define IS_UHXS		(1u << 6)
#define IS_UCCS		(1u << 10)
#define UIC_DME_HIBER_EXIT	0x18u
#define UFS_MID_SAMSUNG	0x01ceu

#define BLOCK		4096u
#define XFER_BLOCKS	64u		/* one PRDT entry of 256 KiB */

static uintptr_t ufs_base;
static int is_exynos;

static inline void ufs_mb(void)
{
#ifdef __aarch64__
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif
}

#ifdef HOST_TEST_UFS_MMIO
extern uint32_t ufs_test_rd32(uintptr_t base, uint32_t off);
extern void ufs_test_wr32(uintptr_t base, uint32_t off, uint32_t v);
static inline uint32_t ufs_rd(uint32_t off) { return ufs_test_rd32(ufs_base, off); }
static inline void ufs_wr(uint32_t off, uint32_t v) { ufs_test_wr32(ufs_base, off, v); }
#else
static inline uint32_t ufs_rd(uint32_t off) { return *(volatile uint32_t *)(ufs_base + off); }
static inline void ufs_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(ufs_base + off) = v; }
#endif

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct ufs_prdt_entry prdt[XFER_BLOCKS];
};

static struct ufs_utrd utrl[32] __attribute__((aligned(1024)));
static struct ucd ucd __attribute__((aligned(128)));
static uint8_t data[XFER_BLOCKS * BLOCK] __attribute__((aligned(4096)));

static int ready;
static int write_allowed;
static char active_part[UFS_PART_NAME_MAX];
static uint64_t part_first, part_blocks;	/* permitted partition, in 4K blocks */
static uint64_t scratch_first;

static int is_part_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '_' || c == '-';
}

static char to_lower_ascii(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int streq_ci(const char *a, const char *b)
{
	while (*a && *b) {
		if (to_lower_ascii(*a++) != to_lower_ascii(*b++))
			return 0;
	}
	return *a == '\0' && *b == '\0';
}

int ufs_policy_normalize_part(const char *part, char *out, uint32_t cap)
{
	if (out && cap)
		out[0] = '\0';
	if (!part || !part[0] || !out || cap < 2u)
		return 0;
	if (streq_ci(part, "none"))
		return 0;
	uint32_t len = 0;
	while (part[len]) {
		if (len >= UFS_PART_NAME_MAX - 1u || len >= cap - 1u || !is_part_char(part[len])) {
			out[0] = '\0';
			return 0;
		}
		out[len] = part[len];
		len++;
	}
	out[len] = '\0';
	return len > 0u ? 1 : 0;
}

int ufs_parse_bootarg_part(const char *bootargs, const char *key, char *out, uint32_t cap)
{
	if (out && cap)
		out[0] = '\0';
	if (!bootargs || !key || !key[0] || !out || cap == 0u)
		return 0;
	uint32_t klen = 0;
	while (key[klen])
		klen++;
	int found = 0;
	const char *p = bootargs;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			p++;
		if (!*p)
			break;
		const char *tok = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
			p++;
		uint32_t tlen = (uint32_t)(p - tok);
		if (tlen > klen && tok[klen] == '=') {
			int match = 1;
			for (uint32_t i = 0; i < klen; i++) {
				if (tok[i] != key[i]) {
					match = 0;
					break;
				}
			}
			if (match) {
				const char *val = tok + klen + 1u;
				uint32_t vlen = tlen - klen - 1u;
				uint32_t copy = vlen < cap - 1u ? vlen : cap - 1u;
				for (uint32_t i = 0; i < copy; i++)
					out[i] = val[i];
				out[copy] = '\0';
				found = 1;
			}
		}
	}
	return found;
}

int ufs_fill_utrd_prdt(struct ufs_utrd *u, struct ufs_prdt_entry *p,
		       uint64_t ucd_pa, uint64_t buf_pa, uint32_t len, int dir)
{
	if (!u)
		return -1;
	vzero(u, sizeof(*u));
	if (p)
		vzero(p, sizeof(*p));
	if (len > UFS_PRDT_MAX_BYTES)
		return -1;

	/*
	 * CT=1 (UFS storage), DD=dir (0 none, 1 mem->dev, 2 dev->mem), I=1.
	 * Explicitly clear inline-crypto CE (bit 23), CCI ([7:0]), DUNL (dw1),
	 * and DUNU (dw3) so controllers left with HCE.CGE=1 by ABL do not
	 * encrypt/decrypt shim scratch or GPT reads.
	 */
	uint32_t dw0 = (1u << 28) | ((uint32_t)(dir & 3) << 25) | (1u << 24);
	dw0 &= ~(UFS_UTRD_DW0_CRYPTO_EN | UFS_UTRD_DW0_CCI_MASK);
	u->dw0 = dw0;
	u->dw1 = 0;
	u->dw2 = 0x0f;
	u->dw3 = 0;
	u->ucdba = (uint32_t)ucd_pa;
	u->ucdbau = (uint32_t)(ucd_pa >> 32);
	u->resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		if (!p)
			return -1;
		p->addr_lo = (uint32_t)buf_pa;
		p->addr_hi = (uint32_t)(buf_pa >> 32);
		p->rsvd = 0;
		p->dbc = (len - 1u) & UFS_PRDT_DBC_MASK;
		u->prdt = (1024u / 4) << 16 | 1u;
	}
	return 0;
}

/*
 * One SCSI command in slot 0. dir: 0 none, 1 data out (to the device),
 * 2 data in. Returns 0 on success, else the failing stage.
 */
static uint8_t cur_lun;	/* 0, or a W-LUN like 0xd0 for one command */

static uint32_t scsi(const uint8_t *cdb, unsigned cdb_len, void *buf, uint32_t len, int dir)
{
	static uint8_t tag;
	vzero(&ucd, sizeof(ucd));

	ucd.cmd[0] = 0x01;				/* COMMAND UPIU */
	ucd.cmd[1] = dir == 1 ? 0x20 : dir == 2 ? 0x40 : 0;	/* W / R flag */
	ucd.cmd[2] = cur_lun;				/* LUN 0 unless cur_lun */
	ucd.cmd[3] = ++tag;
	ucd.cmd[12] = len >> 24;
	ucd.cmd[13] = len >> 16;
	ucd.cmd[14] = len >> 8;
	ucd.cmd[15] = len;
	for (unsigned i = 0; i < cdb_len; i++)
		ucd.cmd[16 + i] = cdb[i];

	if (ufs_fill_utrd_prdt(&utrl[0], &ucd.prdt[0], (uint64_t)(uintptr_t)&ucd,
			       (uint64_t)(uintptr_t)buf, len, dir) != 0)
		return 2;
	if (is_exynos && len > BLOCK) {
		/* GS201 ABL sets VS_TXPRDT/RXPRDT_ENTRY_SIZE=0xc (4 KiB max per PRDT entry). */
		uint32_t off = 0, n = 0;
		uint64_t bpa = (uint64_t)(uintptr_t)buf;
		while (off < len && n < XFER_BLOCKS) {
			uint32_t chunk = len - off;
			if (chunk > BLOCK)
				chunk = BLOCK;
			ucd.prdt[n].addr_lo = (uint32_t)(bpa + off);
			ucd.prdt[n].addr_hi = (uint32_t)((bpa + off) >> 32);
			ucd.prdt[n].rsvd = 0;
			ucd.prdt[n].dbc = (chunk - 1u) & UFS_PRDT_DBC_MASK;
			off += chunk;
			n++;
		}
		if (off != len)
			return 2;
		utrl[0].prdt = (1024u / 4) << 16 | n;
	}
	ufs_mb();

	ufs_wr(REG_UTRLDBR, 1);
	uint64_t start = ticks_now();
	uint64_t timeout = ms_to_ticks(5000);
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (ticks_now() - start > timeout) {
			/*
			 * UFSHCI_QUIRK_BROKEN_REQ_LIST_CLR on Exynos/GS201:
			 * REG_UTRLCLR is active-HIGH (1u << slot) rather than JEDEC active-LOW (~1u).
			 */
			ufs_wr(REG_UTRLCLR, is_exynos ? 1u : ~1u);
			uint64_t cstart = ticks_now();
			uint64_t cwait = ms_to_ticks(50);
			while ((ufs_rd(REG_UTRLDBR) & 1) && ticks_now() - cstart < cwait)
				;
			return 1;
		}
	}
	ufs_mb();
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	if (utrl[0].dw2 & 0xff)
		return 0x100 | (utrl[0].dw2 & 0xff);	/* OCS */
	if (ucd.resp[0] != 0x21)
		return 3;
	if (ucd.resp[6] || ucd.resp[7])
		return 0x200 | ucd.resp[6] << 8 | ucd.resp[7];
	return 0;
}

static uint32_t read_blocks(uint64_t lba, uint32_t count, void *buf)
{
	uint8_t cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };
	return scsi(cdb, sizeof(cdb), buf, count * BLOCK, 2);
}

static uint64_t le64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static uint32_t le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static int find_partition(const char *want)
{
	if (!want || !want[0])
		return -5;
	uint32_t wlen = 0;
	while (want[wlen] && wlen < UFS_PART_NAME_MAX - 1u)
		wlen++;
	if (wlen == 0u || want[wlen] != '\0')
		return -5;
	if (read_blocks(1, 1, data))
		return -1;
	static const char sig[] = "EFI PART";
	for (int i = 0; i < 8; i++)
		if (data[i] != (uint8_t)sig[i])
			return -2;
	uint64_t entry_lba = le64(data + 72);
	uint32_t nent = le32(data + 80), esz = le32(data + 84);
	if (esz != 128 || nent == 0 || nent * esz > sizeof(data))
		return -3;
	if (read_blocks(entry_lba, (nent * esz + BLOCK - 1) / BLOCK, data))
		return -4;
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = data + i * esz;
		int match = 1;
		for (uint32_t c = 0; c <= wlen; c++) {
			uint8_t exp = (c < wlen) ? (uint8_t)want[c] : 0u;
			if (e[56 + 2 * c] != exp || e[57 + 2 * c] != 0u) {
				match = 0;
				break;
			}
		}
		if (!match)
			continue;
		uint64_t first = le64(e + 32);
		uint64_t last = le64(e + 40);
		if (last < first)
			return -6;
		part_first = first;
		part_blocks = last - first + 1;
		return 0;
	}
	return -5;
}

static int ufs_dme_hiber_exit(void)
{
	if (!(ufs_rd(REG_HCS) & HCS_UCRDY))
		return -1;
	ufs_wr(REG_IS, IS_UCCS | IS_UHXS);
	ufs_wr(REG_UICCMDARG1, 0);
	ufs_wr(REG_UICCMDARG2, 0);
	ufs_wr(REG_UICCMDARG3, 0);
	ufs_mb();
	ufs_wr(REG_UICCMD, UIC_DME_HIBER_EXIT);
	uint64_t start = ticks_now();
	uint64_t timeout = ms_to_ticks(500);
	while (!(ufs_rd(REG_IS) & IS_UCCS)) {
		if (ticks_now() - start > timeout)
			return -2;
	}
	uint32_t err = ufs_rd(REG_UICCMDARG2) & 0xffu;
	ufs_wr(REG_IS, IS_UCCS | IS_UHXS);
	return err ? -(int)err : 0;
}

static int ufs_detect_exynos(uint32_t ver, uint32_t cap, uint32_t hcpmid)
{
	if ((hcpmid & 0xffffu) == UFS_MID_SAMSUNG)
		return 1;
#if defined(__aarch64__) && !defined(__linux__) && !defined(__APPLE__)
	if (decon.decon_base != 0)
		return 1;
#endif
	/* GS201 UFSHCI 3.0 signature (verified live; disjoint from SM7250 UFSHCI 2.1). */
	if (ver == 0x300u && cap == 0x1303ff1fu)
		return 1;
	return 0;
}

int ufs_init(uintptr_t base, const char *part_name, int allow_write)
{
	ready = 0;
	write_allowed = 0;
	is_exynos = 0;
	part_first = 0;
	part_blocks = 0;
	scratch_first = 0;
	active_part[0] = '\0';
	ufs_base = base;
	if (!ufs_base) {
		log_printf("ufs: absent in FDT, skipped\n");
		return -1;
	}
	if (!ufs_policy_normalize_part(part_name, active_part, sizeof(active_part))) {
		log_printf("ufs: no partition allowed by policy, skipped\n");
		return -1;
	}
	uint32_t ver = ufs_rd(REG_VER), cap = ufs_rd(REG_CAP);
	uint32_t hcs = ufs_rd(REG_HCS), hce = ufs_rd(REG_HCE);
	uint32_t hcddid = ufs_rd(REG_HCDDID), hcpmid = ufs_rd(REG_HCPMID);
	is_exynos = ufs_detect_exynos(ver, cap, hcpmid);
	log_printf("ufs: base=%lx ver=%x cap=%x hce=%x hcs=%x is=%x rsr=%x dbr=%x utrlba=%x:%x crypto=%u/%u id=%x/%x exynos=%d\n",
		   (uint64_t)ufs_base, ver, cap, hce, hcs, ufs_rd(REG_IS), ufs_rd(REG_UTRLRSR),
		   ufs_rd(REG_UTRLDBR), ufs_rd(REG_UTRLBAU), ufs_rd(REG_UTRLBA),
		   (cap & CAP_CRYPTO) ? 1u : 0u, (hce & HCE_CGE) ? 1u : 0u,
		   hcddid, hcpmid, is_exynos);
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		log_printf("ufs: host not enabled/ready\n");
		return -1;
	}
	if (!(cap & CAP_64AS) &&
	    (((uint64_t)(uintptr_t)utrl >> 32) || ((uint64_t)(uintptr_t)&ucd >> 32) ||
	     ((uint64_t)(uintptr_t)data >> 32))) {
		log_printf("ufs: host lacks 64-bit DMA (CAP_64AS=0) for shim buffers >= 4 GiB\n");
		return -1;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		log_printf("ufs: requests outstanding\n");
		return -1;
	}
	if (is_exynos) {
		/*
		 * GS201 cloudripper ABL handoff: unstop VS clocks, switch slot 0 from I_T
		 * (0xfffffffe) to I_T_L_Q (0xffffffff), and wake UniPro out of Hibern8.
		 */
		uint32_t clkstop = ufs_rd(EXYNOS_VS_CLKSTOP_CTRL);
		if (clkstop & EXYNOS_VS_CLKSTOP_MASK)
			ufs_wr(EXYNOS_VS_CLKSTOP_CTRL, clkstop & ~EXYNOS_VS_CLKSTOP_MASK);
		if (ufs_rd(EXYNOS_VS_UTRL_NEXUS_TYPE) != 0xffffffffu)
			ufs_wr(EXYNOS_VS_UTRL_NEXUS_TYPE, 0xffffffffu);
		int hrc = ufs_dme_hiber_exit();
		log_printf("ufs: exynos dme_hiber_exit rc=%d hcs=%x nexus=%x\n",
			   hrc, ufs_rd(REG_HCS), ufs_rd(EXYNOS_VS_UTRL_NEXUS_TYPE));
	}
	ufs_wr(REG_UTRLRSR, 0);
	uintptr_t list = (uintptr_t)utrl;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	/* Never ring a doorbell unless the host really uses our list. */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		log_printf("ufs: list base not taken\n");
		return -1;
	}
	static const uint8_t tur[6] = { 0 };
	static const uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
	if (is_exynos) {
		/* GS201 ABL leaves the UFS device in Sleep; wake W-LUN 0xd0 before LUN 0 TUR. */
		for (int i = 0; i < 3; i++) {
			cur_lun = 0xd0;
			uint32_t src = scsi(ssu, sizeof(ssu), 0, 0, 0);
			cur_lun = 0;
			log_printf("ufs: exynos ssu active (wlun d0) rc=%x key %x asc %x\n", src,
				   ucd.resp[36] & 0xf, ucd.resp[46]);
			if (!src)
				break;
		}
	}
	uint32_t rc = 0;
	for (int i = 0; i < 3; i++) {
		rc = scsi(tur, sizeof(tur), 0, 0, 0);
		if (!rc)
			break;
	}
	log_printf("ufs: test unit ready rc=%x\n", rc);
	if (rc & 0x200) {
		/* sense data: resp[32..33] length, then fixed-format sense */
		log_printf("ufs: sense len %x key %x asc %x ascq %x\n",
			   ucd.resp[32] << 8 | ucd.resp[33], ucd.resp[36] & 0xf,
			   ucd.resp[46], ucd.resp[47]);
		/*
		 * Some ABLs leave the UFS device powered down. Wake it like
		 * ufshcd does: START STOP UNIT, power condition ACTIVE, to the
		 * UFS Device W-LUN (0xd0), then retry LUN 0.
		 */
		for (int i = 0; i < 3; i++) {
			cur_lun = 0xd0;
			uint32_t src = scsi(ssu, sizeof(ssu), 0, 0, 0);
			cur_lun = 0;
			log_printf("ufs: ssu active (wlun d0) rc=%x key %x asc %x\n", src,
				   ucd.resp[36] & 0xf, ucd.resp[46]);
			if (!src)
				break;
		}
		for (int i = 0; i < 5; i++) {
			rc = scsi(tur, sizeof(tur), 0, 0, 0);
			if (!rc)
				break;
		}
		log_printf("ufs: tur after ssu rc=%x key %x asc %x ascq %x\n", rc,
			   ucd.resp[36] & 0xf, ucd.resp[46], ucd.resp[47]);
	}
	int prc = find_partition(active_part);
	if (prc) {
		log_printf("ufs: partition '%s' not found (%d)\n", active_part, prc);
		return -1;
	}
	if (part_blocks < UFS_SCRATCH_TAIL + UFS_RESCUE_BLOCKS + 16) {
		log_printf("ufs: partition '%s' too small\n", active_part);
		return -1;
	}
	scratch_first = part_first + part_blocks - UFS_SCRATCH_TAIL;
	ready = 1;
#ifdef SHIM_NO_UFS_WRITE
	(void)allow_write;
	write_allowed = 0;
#else
	write_allowed = allow_write ? 1 : 0;
#endif
	log_printf("ufs: part='%s' first=%lx blocks=%lx scratch=%lx+%x write=%d\n",
		   active_part, part_first, part_blocks, scratch_first, UFS_SCRATCH_BLOCKS,
		   write_allowed);
	return 0;
}

int ufs_write_is_allowed(void)
{
	return ready && write_allowed;
}

/*
 * Read count blocks starting at block index idx of the scratch area. Reads
 * may go on into the XNU log after it (idx up to UFS_SCRATCH_TAIL).
 */
int ufs_scratch_read(uint32_t idx, uint32_t count, void *buf)
{
	if (!ready || count > XFER_BLOCKS || idx >= UFS_SCRATCH_TAIL ||
	    count > UFS_SCRATCH_TAIL - idx)
		return -1;
	uint32_t rc = read_blocks(scratch_first + idx, count, data);
	if (rc)
		return -(int)rc;
	vcopy(buf, data, count * BLOCK);
	return 0;
}

static int write_lba(uint64_t lba, uint32_t count, const void *buf);

/* Write count blocks to the scratch area, then flush the device cache. */
int ufs_scratch_write(uint32_t idx, uint32_t count, const void *buf)
{
	if (!ready || !write_allowed || count == 0 || count > XFER_BLOCKS ||
	    idx >= UFS_SCRATCH_BLOCKS || count > UFS_SCRATCH_BLOCKS - idx)
		return -1;
	return write_lba(scratch_first + idx, count, buf);
}

/* Write count blocks to the rescue area just below the scratch area. */
int ufs_rescue_write(uint32_t idx, uint32_t count, const void *buf)
{
	if (!ready || !write_allowed || count == 0 || count > XFER_BLOCKS ||
	    idx >= UFS_RESCUE_BLOCKS || count > UFS_RESCUE_BLOCKS - idx)
		return -1;
	return write_lba(scratch_first - UFS_RESCUE_BLOCKS + idx, count, buf);
}

static int write_lba(uint64_t lba, uint32_t count, const void *buf)
{
#ifdef SHIM_NO_UFS_WRITE
	(void)lba; (void)count; (void)buf;
	return -1;
#endif
	if (!ready || !write_allowed)
		return -1;
	if (lba < part_first || lba + count > part_first + part_blocks)
		return -1;
	vcopy(data, buf, count * BLOCK);
	uint8_t cdb[10] = { 0x2a, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };
	uint32_t rc = scsi(cdb, sizeof(cdb), data, count * BLOCK, 1);
	if (rc)
		return -(int)rc;
	static const uint8_t sync[10] = { 0x35 };
	rc = scsi(sync, sizeof(sync), 0, 0, 0);
	return rc ? -(int)rc : 0;
}
