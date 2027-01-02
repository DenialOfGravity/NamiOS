/*
 * Bootstrap early-boot framebuffer console. No allocation, locks, ADT parsing or
 * per-CPU state: panic() can reach this before a current thread exists.
 * start.s maps the splash framebuffer (from boot_args.Video) VA=PA as Device-GRE
 * memory (aligned 32-bit stores only).
 * arm_vm_init installs a reserved kernel VA alias before removing TTBR0;
 * retain this console until the normal framebuffer serial console is ready.
 */
#include <arm64/sweet_early.h>

#if defined(SWEET)
#include <stdint.h>
#include <arm/smp.h>
#include <arm64/proc_reg.h>
#include <kern/misc_protos.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <pexpert/arm64/nami_board.h>
#endif

static volatile uint32_t *early_fb;
static unsigned int early_width, early_height, early_stride_px;
static unsigned int early_rows, early_cols;

#define EARLY_SCALE 2u
#define EARLY_CELL_W (8u * EARLY_SCALE)
#define EARLY_CELL_H (16u * EARLY_SCALE)

extern unsigned char iso_font[256 * 16];

/* Initialized data must remain writable until disable, including panics. */
static unsigned int early_row, early_col;
static unsigned int early_started, early_disabled, early_panicking;

/* KRN-16: the shim asked for a clean boot screen (kBootFlagsSweetQuiet). Panics are drawn all the same. */
int sweet_quiet = 0;

void
sweet_early_set_quiet(uint64_t boot_flags)
{
	sweet_quiet = (boot_flags & kBootFlagsSweetQuiet) != 0;
}

void
sweet_early_init(const boot_args *args)
{
	if (args == NULL) {
		early_disabled = 1;
		return;
	}
	sweet_early_set_quiet(args->bootFlags);
	uint64_t base = args->Video.v_baseAddr;
	uint64_t width = args->Video.v_width;
	uint64_t height = args->Video.v_height;
	uint64_t rowbytes = args->Video.v_rowBytes;
	uint64_t fb_bytes = rowbytes * height;
	if (base == 0 || width < EARLY_CELL_W || height < (32u + EARLY_CELL_H) ||
	    rowbytes < width * 4u || (rowbytes & 3u) != 0 || fb_bytes / rowbytes != height) {
		early_fb = NULL;
		early_disabled = 1;
		return;
	}
	early_width = (unsigned int)width;
	early_height = (unsigned int)height;
	early_stride_px = (unsigned int)(rowbytes / 4u);
	early_rows = (early_height - 32u) / EARLY_CELL_H;
	early_cols = early_width / EARLY_CELL_W;
	if (early_rows == 0 || early_cols == 0) {
		early_fb = NULL;
		early_disabled = 1;
		return;
	}
	/*
	 * SYS-55: start.s maps the V=P splash FB into L1 slot 0 only when both
	 * physBase and [base, base + fb_bytes) are strictly below 64 GiB. Keep
	 * early_fb NULL until sweet_early_relocate() installs a KVA alias.
	 */
	if (args->physBase >= (1ULL << 36) ||
	    base >= (1ULL << 36) || fb_bytes > (1ULL << 36) - base) {
		early_fb = NULL;
		return;
	}
	early_fb = (volatile uint32_t *)(uintptr_t)base;
}

static void
sweet_early_clear_row(void)
{
	for (unsigned int y = 0; y < EARLY_CELL_H; y++) {
		volatile uint32_t *line = early_fb + (early_row * EARLY_CELL_H + y) * early_stride_px;
		for (unsigned int x = 0; x < early_width; x++) {
			line[x] = 0xff000000u;
		}
	}
}

void
sweet_early_putc(char c)
{
	if (early_disabled || early_fb == NULL || early_rows == 0 || early_cols == 0) {
		return;
	}
	if (!early_started) {
		early_started = 1;
		sweet_early_clear_row();
	}
	if (c == '\r') {
		early_col = 0;
		return;
	}
	if (c == '\n' || early_col == early_cols) {
		early_col = 0;
		early_row = (early_row + 1) % early_rows;
		sweet_early_clear_row();
		if (c == '\n') {
			return;
		}
	}
	const unsigned char *glyph = iso_font + (unsigned char)c * 16;
	for (unsigned int gy = 0; gy < 16; gy++) {
		for (unsigned int sy = 0; sy < EARLY_SCALE; sy++) {
			volatile uint32_t *line = early_fb +
			    (early_row * EARLY_CELL_H + gy * EARLY_SCALE + sy) * early_stride_px +
			    early_col * EARLY_CELL_W;
			for (unsigned int gx = 0; gx < 8; gx++) {
				uint32_t pixel = (glyph[gy] & (1u << gx)) ? 0xffffffffu : 0xff000000u;
				for (unsigned int sx = 0; sx < EARLY_SCALE; sx++) {
					line[gx * EARLY_SCALE + sx] = pixel;
				}
			}
		}
	}
	early_col++;
}

static void
sweet_early_string(const char *s)
{
	while (*s) {
		sweet_early_putc(*s++);
	}
}

void
sweet_early_mark(unsigned int stage, const char *label)
{
	if (early_disabled || early_fb == NULL || sweet_quiet || stage > 20) {
		return;
	}
	if ((stage + 1u) * 48u <= early_width && early_height >= 32u) {
		uint32_t color = 0xff00ff00u | ((stage & 7u) * 32u << 16);
		for (unsigned int y = early_height - 32u; y < early_height; y++) {
			for (unsigned int x = stage * 48u; x < (stage + 1u) * 48u; x++) {
				early_fb[y * early_stride_px + x] = color;
			}
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
	sweet_early_string("SWEET EARLY ");
	if (stage >= 10) {
		sweet_early_putc((char)('0' + stage / 10));
	}
	sweet_early_putc((char)('0' + stage % 10));
	sweet_early_string(": ");
	sweet_early_string(label);
	sweet_early_putc('\n');
}

void
sweet_early_panic(const char *fmt, va_list *args)
{
	if (early_disabled || early_fb == NULL || early_panicking) {
		return;
	}
	early_panicking = 1;
	sweet_early_string("\nSWEET EARLY PANIC: ");
	va_list copy;
	va_copy(copy, *args);
	_doprnt(fmt, &copy, sweet_early_putc, 16);
	va_end(copy);
	sweet_early_putc('\n');
	__asm__ volatile("dsb sy" ::: "memory");
}

void
sweet_early_relocate(uint64_t base)
{
	if (early_disabled || early_rows == 0 || early_cols == 0 || base == 0) {
		return;
	}
	if (early_fb != NULL) {
		sweet_early_mark(8, "leaving bootstrap TTBR0");
	}
	early_fb = (volatile uint32_t *)(uintptr_t)base;
	__asm__ volatile("dsb sy" ::: "memory");
	sweet_early_mark(9, "kernel framebuffer VA live");
}

void
sweet_early_disable(void)
{
	early_disabled = 1;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t nami_amp_on = 1;
static uint32_t nami_amp_first_p = 0;
static int nami_ampp_present = 0;

void
nami_cpu_topology_init(uint32_t *cpu_boot_arg, int cpus_boot_arg_present, uint32_t max_cpus)
{
	/* Opt in to SMP: cpus=N (N <= MAX_CPUS). */
	if (!cpus_boot_arg_present || *cpu_boot_arg == 0) {
		*cpu_boot_arg = 1;
	}
	if (*cpu_boot_arg > max_cpus) {
		*cpu_boot_arg = max_cpus;
	}
#if defined(SWEET_AMP)
	nami_amp_on = 1;
	nami_amp_first_p = max_cpus;
	nami_ampp_present = 0;
	PE_parse_boot_argn("sweetamp", &nami_amp_on, sizeof(nami_amp_on));
	nami_ampp_present = PE_parse_boot_argn("sweetampp", &nami_amp_first_p, sizeof(nami_amp_first_p)) ? 1 : 0;
#endif
}

int
nami_resolve_cpu_cluster_type(int dt_cluster_type, uint64_t phys_id, uint32_t cpu_id)
{
	int cluster_type = dt_cluster_type;
	if (!nami_amp_on) {
		cluster_type = 0;
	} else if (nami_ampp_present) {
		cluster_type = (cpu_id >= nami_amp_first_p) ? 'P' : 'E';
	} else if (cluster_type != 'E' && cluster_type != 'P' && cluster_type != 'M') {
#if defined(ARM64_BOARD_CONFIG_NAMI)
		int fdt_ct = nami_board_cpu_cluster_type(phys_id, cpu_id);
		cluster_type = (fdt_ct >= 0) ? fdt_ct : 0;
#else
		(void)phys_id;
		cluster_type = 0;
#endif
	}
#if !HAS_MCORE
	if (cluster_type == 'M') {
		cluster_type = 'P';
	}
#endif
#if defined(SWEET_AMP) && __AMP__
	if (cluster_type != 'E' && cluster_type != 'M' && cluster_type != 'P') {
		/* Under __AMP__, symmetric/unclassified SMP cores form a single P-cluster. */
		cluster_type = 'P';
	}
#endif
	return cluster_type;
}

uint32_t
nami_resolve_phys_cluster_id(uint32_t default_id, uint64_t phys_id, uint32_t cpu_id,
    uint32_t max_phy_id)
{
	uint32_t phys_cluster_id = default_id;
#if defined(ARM64_BOARD_CONFIG_NAMI) && (MAX_CPU_CLUSTERS > 2)
	if (nami_amp_on && !nami_ampp_present) {
		int tier = nami_board_cpu_tier_index(phys_id, cpu_id);
		if (tier >= 0) {
			phys_cluster_id = (uint32_t)tier;
			if (phys_cluster_id > max_phy_id) {
				phys_cluster_id = max_phy_id;
			}
		}
	}
#else
	(void)phys_id;
	(void)cpu_id;
	(void)max_phy_id;
#endif
	return phys_cluster_id;
}

uint64_t
nami_sanitize_cntkctl(uint64_t cntkctl)
{
	/* Clear any EL0 timer access bits left enabled by the bootloader/hypervisor before applying policy. */
	return cntkctl & ~(uint64_t)(CNTKCTL_EL1_EVENTI_MASK | CNTKCTL_EL1_PL0PCTEN |
	    CNTKCTL_EL1_PL0VCTEN | CNTKCTL_EL1_PL0VTEN | CNTKCTL_EL1_PL0PTEN);
}
#endif /* SWEET */
