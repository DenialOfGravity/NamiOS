/*
 * Animates the shim's boot fish while XNU and launchd start, in the framebuffer
 * the shim drew it in. Quiet boots only. AppleCLCD::present() calls
 * sweet_bootfish_stop() before iOS's first frame; once that returns, nothing is
 * drawn here any more. The fish also stops for a panic, and after BOOTFISH_MAX
 * frames: by then iOS is stuck, and so is the fish.
 *
 * Shares species catalog, bitmaps, and dynamic layout with shim/bootscreen.c
 * via nami_bootfish_art.h so the shim still frame and XNU swimming animation
 * match pixel-for-pixel across any device and display resolution.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI) || defined(ARM64_BOARD_CONFIG_SWEET)
#include <stdatomic.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_bootfish_art.h"

#define BOOTFISH_MS     250
#define BOOTFISH_MAX    (90 * 1000 / BOOTFISH_MS)

extern int sweet_quiet;
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
void sweet_bootfish_stop(void);

static LCK_GRP_DECLARE(bootfish_grp, "sweet_bootfish");
static LCK_MTX_DECLARE(bootfish_mtx, &bootfish_grp);
static _Atomic int bootfish_stopped;
static uint32_t bootfish_drawn;

void
sweet_bootfish_stop(void)
{
	if (atomic_load_explicit(&bootfish_stopped, memory_order_acquire)) {
		return;
	}
	lck_mtx_lock(&bootfish_mtx);            /* waits for a frame being drawn */
	int was = atomic_exchange(&bootfish_stopped, 1);
	lck_mtx_unlock(&bootfish_mtx);
	if (!was && bootfish_drawn) {
		printf("SWEET FISH: stopped after %u frames, iOS draws now\n", bootfish_drawn);
	}
}

static const struct nami_bootfish_spec *
bootfish_pick_species(void)
{
	const char *fdt_compat = NULL;
	uint32_t fdt_compat_len = 0;
	const char *fdt_model = NULL;

	if (nami_fdt_available()) {
		nami_fdt_node_t root = nami_fdt_root();
		if (root != NAMI_FDT_NODE_INVALID) {
			fdt_compat = (const char *)nami_fdt_get_prop(root, "compatible", &fdt_compat_len);
		}
		fdt_model = nami_fdt_model();
	}
	return nami_bootfish_select(nami_board_boot_fish(), nami_board_codename(),
	    fdt_compat, fdt_compat_len, fdt_model);
}

static void
bootfish_thread(void *arg, wait_result_t w)
{
#pragma unused(arg, w)
	const boot_args *ba = (const boot_args *)PE_state.bootArgs;
	if (ba == NULL) {
		thread_terminate(current_thread());
		return;
	}
	vm_offset_t pa_raw = (vm_offset_t)ba->Video.v_baseAddr;
	vm_offset_t pa_off = pa_raw & (vm_offset_t)PAGE_MASK;
	vm_offset_t pa_fb = pa_raw & ~(vm_offset_t)PAGE_MASK;
	uint32_t stride = (uint32_t)ba->Video.v_rowBytes;
	uint32_t fb_w = (uint32_t)ba->Video.v_width;
	uint32_t fb_h = (uint32_t)ba->Video.v_height;
	volatile uint32_t *fb = NULL;
	const struct nami_bootfish_spec *spec = bootfish_pick_species();
	struct nami_bootfish_layout lay = nami_bootfish_compute_layout(fb_w, fb_h, spec->len);
	int at[NAMI_BOOTFISH_MAX_CELLS] = { 0 };

	if (pa_raw != 0 && fb_w >= 64u && fb_h >= 64u &&
	    stride >= fb_w * 4u && (stride & 3u) == 0u) {
		vm_size_t map_sz = round_page(pa_off + (vm_size_t)stride * fb_h);
		vm_offset_t va = ml_io_map_wcomb(pa_fb, map_sz);
		if (va != 0) {
			fb = (volatile uint32_t *)(va + pa_off);
			printf("SWEET FISH: species=%s %ux%u stride=%u scale=%d pos=(%d,%d)\n",
			    spec->id, fb_w, fb_h, stride, lay.scale, lay.fish_x, lay.fish_y);
		}
	}
	for (uint32_t n = 0; fb != NULL && n < BOOTFISH_MAX; n++) {
		lck_mtx_lock(&bootfish_mtx);
		bool stop = atomic_load(&bootfish_stopped) || panic_active();
		for (int i = 0; !stop && i < (int)spec->len; i++) {
			int to = nami_bootfish_scaled_dy(spec, &lay, (int)(n % NAMI_BOOTFISH_FRAMES), i);
			if (to != at[i]) {
				nami_bootfish_draw_cell(fb, stride / 4u, fb_w, fb_h,
				    spec, &lay, i, at[i], to, 0);
				at[i] = to;
			}
		}
		bootfish_drawn += !stop;
		lck_mtx_unlock(&bootfish_mtx);
		if (stop) {
			break;
		}
		assert_wait_timeout((event_t)&bootfish_drawn, THREAD_UNINT, BOOTFISH_MS, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	thread_terminate(current_thread());
}

static void
bootfish_start(void)
{
	thread_t t;
	if (sweet_quiet && kernel_thread_start(bootfish_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, bootfish_start);
#endif /* ARM64_BOARD_CONFIG_NAMI || ARM64_BOARD_CONFIG_SWEET */
