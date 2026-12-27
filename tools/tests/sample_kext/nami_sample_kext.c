/*
 * nami_sample_kext.c — Standalone drop-in NamiOS sample kext (SYS-29).
 *
 * Exercises the full drop-in kext contract against a generic NAMI_NO_DRIVERS=1
 * base kernel:
 *   - NAMI_KEXT_META in __DATA_CONST,__nami_kext_meta
 *   - NAMI_FDT_RESOLVER_ENTRY in __DATA_CONST,__nami_fdt (early pre-VM hook)
 *   - NAMI_IOKIT_PUBLISH_ENTRY in __DATA_CONST,__nami_iokit_pub
 *   - NAMI_STARTUP_ENTRY in __DATA_CONST,__nami_init
 *   - Runtime nami_kpi_abi_version() check
 *
 * Compile with:
 *   python3 tools/mk-nami-kext.py -o /tmp/nami_sample.kext \
 *       tools/tests/sample_kext/nami_sample_kext.c
 *
 * For negative ABI-mismatch testing, pass `-DNAMI_SAMPLE_ABI_OVERRIDE=99`.
 */
#include <stdbool.h>
#include <stdint.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_kext.h"

#ifdef NAMI_SAMPLE_ABI_OVERRIDE
#undef NAMI_KPI_ABI_VERSION
#define NAMI_KPI_ABI_VERSION NAMI_SAMPLE_ABI_OVERRIDE
#endif

NAMI_KEXT_META("nami_sample", "1.0.0");

static volatile uint32_t g_sample_fdt_ran;
static volatile uint32_t g_sample_iokit_pub_ran;
static volatile uint32_t g_sample_startup_ran;

static bool
sample_irq_noop(nami_fdt_node_t ic_node, const uint32_t *cells, uint32_t cell_count, uint32_t *out_intid)
{
	(void)ic_node;
	(void)cells;
	(void)cell_count;
	(void)out_intid;
	return false;
}

static void
sample_kext_fdt_register(void)
{
	g_sample_fdt_ran = 1u;
	(void)nami_fdt_register_irq_domain("nami-sample-noop", sample_irq_noop);
}
NAMI_FDT_RESOLVER_ENTRY("nami-sample", sample_kext_fdt_register);

static void
sample_kext_iokit_pub(void)
{
	g_sample_iokit_pub_ran = 1u;
}
NAMI_IOKIT_PUBLISH_ENTRY("nami-sample", sample_kext_iokit_pub);

static void
sample_kext_startup(void)
{
	uint32_t kpi = nami_kpi_abi_version();
	g_sample_startup_ran = 1u;
	printf("NAMI SAMPLE KEXT: active (kpi_abi=%u fdt_ran=%u iokit_pub=%u fdt_avail=%d)\n",
	    (unsigned)kpi,
	    (unsigned)g_sample_fdt_ran,
	    (unsigned)g_sample_iokit_pub_ran,
	    nami_fdt_available() ? 1 : 0);
}
NAMI_STARTUP_ENTRY(95, "nami-sample", sample_kext_startup);
