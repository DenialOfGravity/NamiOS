/*
 * nami_qcom_mhi.c — Standalone portable Qualcomm MHI v1.0 PCIe transport &
 * ath11k Wi-Fi endpoint kext (QCA6390 / WCN6855 / QCN9074) (SYS-77 Stage 1).
 *
 * Registers `struct nami_pcie_driver` with `core/nami_pcie.c` using ONLY
 * portable KPI ABI v2 APIs (zero QcomSoC dependency, zero private XNU headers,
 * zero FROM_MACROS).
 *
 * On boards without a matching MHI PCIe endpoint (e.g. Pixel 5 / SM7250),
 * registers cleanly with zero MMIO/DMA allocations and logs one line.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_abi.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_pcie.h"
#include "nami_startup.h"

#include "nami_qcom_mhi_proto.h"

#define QCOM_MHI_MAX_DEVICES   2u
#define QCOM_MHI_MAX_MSIS      8u
#define QCOM_MHI_STATE_STR_LEN 160u

struct qcom_mhi_dev {
	bool                            used;
	nami_pcie_dev_t                *pdev;
	const struct qcom_mhi_chip_cfg *chip;
	uintptr_t                       bar0_va;
	uint64_t                        bar0_size;

	/* Discovered MHI MMIO header */
	uint32_t                        mhi_ver;
	uint32_t                        mhi_cfg_raw;
	struct mhi_cfg_decoded          mhi_cfg;
	uint32_t                        chdboff;
	uint32_t                        erdboff;
	uint32_t                        bhioff;
	uint32_t                        bhieoff;
	uint32_t                        last_status;
	uint32_t                        last_ee;

	/* DMA-coherent control segment (contexts + rings + BHIe vec) */
	vm_offset_t                     ctrl_va;
	vm_size_t                       ctrl_alloc_sz;
	uint64_t                        ctrl_pa;
	uint64_t                        ctrl_iova;
	bool                            dma_coherent;

	/* Software ring cursors */
	struct mhi_ring_cursor          cmd_cursor;
	struct mhi_ring_cursor          ev_cursor[MHI_CTRL_MAX_EVENTS];

	/* MSI/MSI-X state */
	uint32_t                        msi_count;
	bool                            msi_attached[QCOM_MHI_MAX_MSIS];
	volatile uint32_t               irq_hits;
};

static struct qcom_mhi_dev g_mhi_devs[QCOM_MHI_MAX_DEVICES];
static uint32_t            g_mhi_bound_count;
static char                g_mhi_state_str[QCOM_MHI_STATE_STR_LEN] = "idle (no MHI PCIe endpoint)";
static nami_sysctl_oid_t   g_mhi_sysctl_oid;

static inline uint32_t
mhi_rd32(const struct qcom_mhi_dev *md, uint32_t off)
{
	if (md == NULL || md->bar0_va == 0u || (uint64_t)off + 4u > md->bar0_size) {
		return 0xFFFFFFFFu;
	}
	return *(volatile uint32_t *)(md->bar0_va + (uintptr_t)off);
}

static inline void
mhi_wr32(const struct qcom_mhi_dev *md, uint32_t off, uint32_t val)
{
	if (md == NULL || md->bar0_va == 0u || (uint64_t)off + 4u > md->bar0_size) {
		return;
	}
	*(volatile uint32_t *)(md->bar0_va + (uintptr_t)off) = val;
}

static inline void
mhi_wr64_lo_hi(const struct qcom_mhi_dev *md, uint32_t lo_off, uint32_t hi_off, uint64_t val)
{
	mhi_wr32(md, lo_off, (uint32_t)(val & 0xFFFFFFFFULL));
	mhi_wr32(md, hi_off, (uint32_t)(val >> 32));
}

static void
qcom_mhi_sync_ctrl(const struct qcom_mhi_dev *md)
{
	if (md == NULL || md->ctrl_va == 0u) {
		return;
	}
	uint32_t flags = NAMI_DCACHE_CLEAN |
	    (md->dma_coherent ? NAMI_DCACHE_DMA_COHERENT : 0u);
	nami_kpi_dcache_op((uint64_t)md->ctrl_va, sizeof(struct mhi_control_seg), flags);
}

static void
qcom_mhi_update_state_str(const struct qcom_mhi_dev *md)
{
	if (md == NULL || !md->used || md->chip == NULL) {
		snprintf(g_mhi_state_str, sizeof(g_mhi_state_str),
		    "idle (no MHI PCIe endpoint)");
		return;
	}
	uint32_t st = mhi_decode_status_state(md->last_status);
	snprintf(g_mhi_state_str, sizeof(g_mhi_state_str),
	    "%s %04x:%04x ver=0x%08x state=%s ready=%u ee=%s msi=%u irqs=%u",
	    md->chip->name,
	    QCOM_MHI_PCI_VENDOR_ID, md->chip->device_id,
	    md->mhi_ver,
	    mhi_state_name(st),
	    mhi_decode_status_ready(md->last_status) ? 1u : 0u,
	    mhi_ee_name(md->last_ee),
	    md->msi_count,
	    __atomic_load_n(&md->irq_hits, __ATOMIC_RELAXED));
}

static void
qcom_mhi_msi_isr(void *arg)
{
	struct qcom_mhi_dev *md = (struct qcom_mhi_dev *)arg;
	if (md == NULL || !md->used) {
		return;
	}
	__atomic_fetch_add(&md->irq_hits, 1u, __ATOMIC_ACQ_REL);
	md->last_status = mhi_rd32(md, MHI_REG_MHISTATUS);
	if (md->bhioff != 0u && md->bhioff != 0xFFFFFFFFu) {
		md->last_ee = mhi_rd32(md, md->bhioff + MHI_BHI_EXECENV);
	}
}

static void
qcom_mhi_program_host_contexts(const struct qcom_mhi_dev *md)
{
	if (md == NULL || md->ctrl_iova == 0u) {
		return;
	}
	uint64_t cc_iova = md->ctrl_iova + offsetof(struct mhi_control_seg, chan_ctxt);
	uint64_t ec_iova = md->ctrl_iova + offsetof(struct mhi_control_seg, event_ctxt);
	uint64_t cr_iova = md->ctrl_iova + offsetof(struct mhi_control_seg, cmd_ctxt);
	uint64_t ctrl_limit = md->ctrl_iova + sizeof(struct mhi_control_seg) - 1ULL;

	mhi_wr64_lo_hi(md, MHI_REG_CCABAP_LOWER, MHI_REG_CCABAP_HIGHER, cc_iova);
	mhi_wr64_lo_hi(md, MHI_REG_ECABAP_LOWER, MHI_REG_ECABAP_HIGHER, ec_iova);
	mhi_wr64_lo_hi(md, MHI_REG_CRCBAP_LOWER, MHI_REG_CRCBAP_HIGHER, cr_iova);

	mhi_wr64_lo_hi(md, MHI_REG_CTRLBASE_LOWER, MHI_REG_CTRLBASE_HIGHER, md->ctrl_iova);
	mhi_wr64_lo_hi(md, MHI_REG_CTRLLIMIT_LOWER, MHI_REG_CTRLLIMIT_HIGHER, ctrl_limit);
	mhi_wr64_lo_hi(md, MHI_REG_DATABASE_LOWER, MHI_REG_DATABASE_HIGHER, md->ctrl_iova);
	mhi_wr64_lo_hi(md, MHI_REG_DATALIMIT_LOWER, MHI_REG_DATALIMIT_HIGHER, ctrl_limit);

	if (md->bhioff != 0u && md->bhioff != 0xFFFFFFFFu) {
		mhi_wr32(md, md->bhioff + MHI_BHI_INTVEC, 0u);
	}
}

static void
qcom_mhi_cleanup_dev(struct qcom_mhi_dev *md)
{
	if (md == NULL) {
		return;
	}
	if (md->pdev != NULL) {
		for (uint32_t i = 0u; i < md->msi_count && i < QCOM_MHI_MAX_MSIS; i++) {
			if (md->msi_attached[i]) {
				(void)nami_pcie_msi_detach(md->pdev, i);
				md->msi_attached[i] = false;
			}
		}
		if (md->msi_count > 0u) {
			nami_pcie_free_msi(md->pdev);
			md->msi_count = 0u;
		}
		if (md->ctrl_iova != 0u) {
			nami_pcie_dma_unmap(md->pdev, md->ctrl_iova, md->ctrl_alloc_sz);
			md->ctrl_iova = 0u;
		}
	}
	if (md->ctrl_va != 0u) {
		nami_kpi_kmem_free(md->ctrl_va, md->ctrl_alloc_sz);
		md->ctrl_va = 0u;
		md->ctrl_alloc_sz = 0u;
		md->ctrl_pa = 0u;
	}
	if (md->bar0_va != 0u) {
		nami_pcie_unmap_bar(md->bar0_va, md->bar0_size);
		md->bar0_va = 0u;
		md->bar0_size = 0u;
	}
	if (md->pdev != NULL) {
		nami_pcie_disable_device(md->pdev);
		nami_pcie_dev_set_drvdata(md->pdev, NULL);
		md->pdev = NULL;
	}
	md->used = false;
}

static int
qcom_mhi_probe(nami_pcie_dev_t *dev, const struct nami_pcie_id *id)
{
	if (dev == NULL || id == NULL) {
		return EINVAL;
	}
	const struct qcom_mhi_chip_cfg *chip = qcom_mhi_find_chip_cfg(
	    nami_pcie_dev_vendor_id(dev), nami_pcie_dev_device_id(dev));
	if (chip == NULL) {
		return ENODEV;
	}

	struct qcom_mhi_dev *md = NULL;
	for (uint32_t i = 0u; i < QCOM_MHI_MAX_DEVICES; i++) {
		if (!g_mhi_devs[i].used) {
			md = &g_mhi_devs[i];
			break;
		}
	}
	if (md == NULL) {
		return ENOSPC;
	}
	memset(md, 0, sizeof(*md));
	md->used = true;
	md->pdev = dev;
	md->chip = chip;
	md->dma_coherent = nami_pcie_dev_is_dma_coherent(dev);
	nami_pcie_dev_set_drvdata(dev, md);

	int rc = nami_pcie_enable_device(dev);
	if (rc != 0) {
		printf("NAMI QCOM-MHI: %s enable_device failed (err=%d)\n", chip->name, rc);
		qcom_mhi_cleanup_dev(md);
		return rc;
	}
	(void)nami_pcie_set_master(dev, true);

	md->bar0_va = nami_pcie_map_bar(dev, 0u, NAMI_IO_MAP_DEVICE, &md->bar0_size);
	if (md->bar0_va == 0u || md->bar0_size < 0x100u) {
		printf("NAMI QCOM-MHI: %s BAR0 map failed (size=0x%llx)\n",
		    chip->name, (unsigned long long)md->bar0_size);
		qcom_mhi_cleanup_dev(md);
		return ENOMEM;
	}

	/* Read MHI v1.0 MMIO header */
	md->mhi_ver     = mhi_rd32(md, MHI_REG_VER);
	md->mhi_cfg_raw = mhi_rd32(md, MHI_REG_CFG);
	md->mhi_cfg     = mhi_decode_cfg(md->mhi_cfg_raw);
	md->chdboff     = mhi_rd32(md, MHI_REG_CHDBOFF);
	md->erdboff     = mhi_rd32(md, MHI_REG_ERDBOFF);
	md->bhioff      = mhi_rd32(md, MHI_REG_BHIOFF);
	md->bhieoff     = mhi_rd32(md, MHI_REG_BHIEOFF);
	md->last_status = mhi_rd32(md, MHI_REG_MHISTATUS);
	md->last_ee     = (md->bhioff != 0u && md->bhioff != 0xFFFFFFFFu)
	    ? mhi_rd32(md, md->bhioff + MHI_BHI_EXECENV)
	    : MHI_EE_NOT_SUPPORTED;

	/* Allocate physically contiguous 16 KiB-aligned DMA control segment */
	vm_size_t alloc_sz = (sizeof(struct mhi_control_seg) + 0x3FFFu) & ~(vm_size_t)0x3FFFu;
	kern_return_t kr = nami_kpi_alloc_contig(&md->ctrl_va, alloc_sz, 0x3FFFu, 0u,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA);
	if (kr != KERN_SUCCESS || md->ctrl_va == 0u) {
		printf("NAMI QCOM-MHI: %s control segment alloc failed (kr=%d)\n",
		    chip->name, (int)kr);
		qcom_mhi_cleanup_dev(md);
		return ENOMEM;
	}
	md->ctrl_alloc_sz = alloc_sz;
	md->ctrl_pa = nami_kpi_kvtophys(md->ctrl_va);
	rc = nami_pcie_dma_map(dev, md->ctrl_pa, alloc_sz, NAMI_PCIE_DMA_BIDIR, &md->ctrl_iova);
	if (rc != 0 || md->ctrl_iova == 0u) {
		printf("NAMI QCOM-MHI: %s DMA map failed (err=%d)\n", chip->name, rc);
		qcom_mhi_cleanup_dev(md);
		return (rc != 0) ? rc : EIO;
	}

	/* Allocate MSI/MSI-X vectors (optional fallback if ITS absent) */
	uint32_t want_vecs = chip->msi_vecs_wanted;
	if (want_vecs > QCOM_MHI_MAX_MSIS) {
		want_vecs = QCOM_MHI_MAX_MSIS;
	}
	uint32_t got_vecs = 0u;
	int msi_rc = nami_pcie_alloc_msi(dev, 1u, want_vecs, &got_vecs);
	if (msi_rc == 0 && got_vecs > 0u) {
		md->msi_count = got_vecs;
		for (uint32_t v = 0u; v < got_vecs && v < QCOM_MHI_MAX_MSIS; v++) {
			if (nami_pcie_msi_attach(dev, v, qcom_mhi_msi_isr, md) == 0) {
				md->msi_attached[v] = true;
			}
		}
	}

	/* Initialize MHI contexts & software ring cursors */
	struct mhi_control_seg *seg = (struct mhi_control_seg *)md->ctrl_va;
	(void)mhi_control_seg_init(seg, md->ctrl_iova, chip, md->msi_count);
	(void)mhi_ring_cursor_init(&md->cmd_cursor, seg->cmd_ctxt[0].rbase, MHI_CMD_RING_ELEMENTS);
	for (uint32_t e = 0u; e < chip->max_events && e < MHI_CTRL_MAX_EVENTS; e++) {
		(void)mhi_ring_cursor_init(&md->ev_cursor[e], seg->event_ctxt[e].rbase,
		    MHI_EV_RING_ELEMENTS);
	}
	qcom_mhi_sync_ctrl(md);
	qcom_mhi_program_host_contexts(md);

	g_mhi_bound_count++;
	qcom_mhi_update_state_str(md);
	printf("NAMI QCOM-MHI: bound %s (%04x:%04x) ver=0x%08x ch=%u er=%u state=%s ee=%s msi=%u\n",
	    chip->name, QCOM_MHI_PCI_VENDOR_ID, chip->device_id,
	    md->mhi_ver, md->mhi_cfg.nch, md->mhi_cfg.ner,
	    mhi_state_name(mhi_decode_status_state(md->last_status)),
	    mhi_ee_name(md->last_ee), md->msi_count);
	return 0;
}

static void
qcom_mhi_remove(nami_pcie_dev_t *dev)
{
	if (dev == NULL) {
		return;
	}
	struct qcom_mhi_dev *md = (struct qcom_mhi_dev *)nami_pcie_dev_get_drvdata(dev);
	if (md == NULL || !md->used) {
		return;
	}
	const char *cname = (md->chip != NULL) ? md->chip->name : "?";
	qcom_mhi_cleanup_dev(md);
	if (g_mhi_bound_count > 0u) {
		g_mhi_bound_count--;
	}
	qcom_mhi_update_state_str(NULL);
	printf("NAMI QCOM-MHI: detached %s\n", cname);
}

static const struct nami_pcie_id g_qcom_mhi_pci_ids[] = {
	{
		.vendor_id    = QCOM_MHI_PCI_VENDOR_ID,
		.device_id    = QCOM_MHI_PCI_DEV_QCA6390,
		.subvendor_id = NAMI_PCIE_ANY_ID,
		.subdevice_id = NAMI_PCIE_ANY_ID,
		.driver_data  = QCOM_MHI_CHIP_QCA6390,
	},
	{
		.vendor_id    = QCOM_MHI_PCI_VENDOR_ID,
		.device_id    = QCOM_MHI_PCI_DEV_WCN6855,
		.subvendor_id = NAMI_PCIE_ANY_ID,
		.subdevice_id = NAMI_PCIE_ANY_ID,
		.driver_data  = QCOM_MHI_CHIP_WCN6855,
	},
	{
		.vendor_id    = QCOM_MHI_PCI_VENDOR_ID,
		.device_id    = QCOM_MHI_PCI_DEV_QCN9074,
		.subvendor_id = NAMI_PCIE_ANY_ID,
		.subdevice_id = NAMI_PCIE_ANY_ID,
		.driver_data  = QCOM_MHI_CHIP_QCN9074,
	},
	{ 0 },
};

static const struct nami_pcie_driver g_qcom_mhi_pci_driver = {
	NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
	.name     = "qcom-mhi-ath11k",
	.id_table = g_qcom_mhi_pci_ids,
	.probe    = qcom_mhi_probe,
	.remove   = qcom_mhi_remove,
	.suspend  = NULL,
	.resume   = NULL,
};

static void
nami_qcom_mhi_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		printf("NAMI QCOM-MHI: KPI ABI mismatch; skipping\n");
		nami_iface_decline("nami_pcie_driver", "kpi-abi-mismatch");
		return;
	}

	g_mhi_sysctl_oid = nami_kpi_sysctl_add_string("net", "mhi_state", NAMI_SYSCTL_RD,
	    g_mhi_state_str, sizeof(g_mhi_state_str),
	    "Qualcomm MHI v1.0 PCIe Wi-Fi transport state");

	int rc = nami_pcie_register_driver(&g_qcom_mhi_pci_driver);
	if (rc != 0) {
		printf("NAMI QCOM-MHI: nami_pcie_register_driver failed (err=%d)\n", rc);
		return;
	}

	if (g_mhi_bound_count == 0u) {
		printf("NAMI QCOM-MHI: registered PCIe driver (no MHI endpoint present)\n");
	}
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_COMMS, "qcom-mhi", nami_qcom_mhi_startup);
