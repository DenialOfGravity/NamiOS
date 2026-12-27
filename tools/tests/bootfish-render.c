/*
 * Host renderer and verification test for the shared NamiOS bootfish catalog
 * (xnu/src/bsd/dev/nami/core/nami_bootfish_art.h).
 *
 * Usage:
 *   cc -O2 -Wall -Wextra -o t tools/tests/bootfish-render.c
 *   ./t OUTDIR           -> renders redfin @ 1080x2340 to OUTDIR/frame0..3.ppm
 *   ./t --test [OUTDIR]  -> runs full parity, font-match, selection, and
 *                           multi-species / multi-resolution tests (writing
 *                           sample PPMs if OUTDIR is given)
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "../../xnu/src/bsd/dev/nami/core/nami_bootfish_art.h"
#include "../../shim/font.h"

static uint64_t fnv1a_64(const uint8_t *data, size_t len)
{
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < len; i++) {
		h ^= data[i];
		h *= 1099511628211ULL;
	}
	return h;
}

static void write_ppm_crop(const char *path, const uint32_t *fb, uint32_t w, uint32_t h,
			   int y0, int y1)
{
	if (y0 < 0) y0 = 0;
	if (y1 > (int)h) y1 = (int)h;
	FILE *o = fopen(path, "wb");
	if (!o) {
		perror(path);
		exit(2);
	}
	fprintf(o, "P6\n%u %d\n255\n", w, y1 - y0);
	for (int y = y0; y < y1; y++) {
		const uint32_t *row = fb + (size_t)y * w;
		for (uint32_t x = 0; x < w; x++) {
			fputc((int)((row[x] >> 16) & 0xff), o);
			fputc((int)((row[x] >> 8) & 0xff), o);
			fputc((int)(row[x] & 0xff), o);
		}
	}
	fclose(o);
}

static int render_legacy_redfin(const char *outdir)
{
	uint32_t *fb = malloc(1080UL * 2340UL * 4UL);
	if (!fb) return 1;
	for (size_t i = 0; i < 1080UL * 2340UL; i++)
		fb[i] = 0xff000000U;
	const struct nami_bootfish_spec *redfin = nami_bootfish_find_by_id("redfin");
	struct nami_bootfish_layout lay = nami_bootfish_compute_layout(1080, 2340, redfin->len);
	int at[NAMI_BOOTFISH_MAX_CELLS] = { 0 };
	for (int n = 0; n < 2 * NAMI_BOOTFISH_FRAMES; n++) {
		for (int i = 0; i < (int)redfin->len; i++) {
			int to = redfin->dy[n % NAMI_BOOTFISH_FRAMES][i];
			nami_bootfish_draw_cell(fb, 1080, 1080, 2340, redfin, &lay, i, at[i], to, 0);
			at[i] = to;
		}
		char name[512];
		snprintf(name, sizeof(name), "%s/frame%d.ppm", outdir, n % NAMI_BOOTFISH_FRAMES);
		write_ppm_crop(name, fb, 1080, 2340, 900, 1300);
	}
	free(fb);
	return 0;
}

static void assert_font_parity(void)
{
	for (unsigned s = 0; s < NAMI_BOOTFISH_COUNT; s++) {
		const struct nami_bootfish_spec *sp = &nami_bootfish_catalog[s];
		if (sp->len == 0 || sp->len > NAMI_BOOTFISH_MAX_CELLS) {
			fprintf(stderr, "FAIL: species %s bad len %u\n", sp->id, sp->len);
			exit(1);
		}
		for (int i = 0; i < (int)sp->len; i++) {
			char ch = sp->cells[i];
			const uint8_t *g1 = nami_bootfish_glyph(ch);
			const uint8_t *g2 = font8x16[(unsigned char)ch - 0x20];
			if (memcmp(g1, g2, 16) != 0) {
				fprintf(stderr, "FAIL: glyph '%c' in %s differs from shim/font.h\n", ch, sp->id);
				exit(1);
			}
		}
		const uint8_t *gd1 = nami_bootfish_glyph(sp->dead_eye);
		const uint8_t *gd2 = font8x16[(unsigned char)sp->dead_eye - 0x20];
		if (memcmp(gd1, gd2, 16) != 0) {
			fprintf(stderr, "FAIL: dead_eye '%c' in %s differs from shim/font.h\n", sp->dead_eye, sp->id);
			exit(1);
		}
	}
	printf("PASS: font8x16 bitmap parity across all %u species\n", NAMI_BOOTFISH_COUNT);
}

static void assert_selection_rules(void)
{
	const struct nami_bootfish_spec *s;

	/* Explicit ID wins over codename & FDT */
	s = nami_bootfish_select("sunfish", "redfin", "google,redfin", 14, "Pixel 5");
	if (strcmp(s->id, "sunfish") != 0) { fprintf(stderr, "FAIL: explicit id\n"); exit(1); }

	/* Codename match when explicit ID absent */
	s = nami_bootfish_select("", "redfin", "acme,other", 11, "Other");
	if (strcmp(s->id, "redfin") != 0) { fprintf(stderr, "FAIL: codename match\n"); exit(1); }

	/* FDT compatible match (multi-string NUL-separated list) */
	const char redfin_compat[] = "google,redfin-sm7250\0qcom,sm7250\0";
	s = nami_bootfish_select(NULL, NULL, redfin_compat, sizeof(redfin_compat) - 1, "Google Pixel 5");
	if (strcmp(s->id, "redfin") != 0) { fprintf(stderr, "FAIL: fdt compat redfin\n"); exit(1); }

	const char bramble_compat[] = "google,bramble-sm7250\0qcom,sm7250\0";
	s = nami_bootfish_select(NULL, NULL, bramble_compat, sizeof(bramble_compat) - 1, "");
	if (strcmp(s->id, "bramble") != 0) { fprintf(stderr, "FAIL: fdt compat bramble\n"); exit(1); }

	/* FDT model fallback */
	s = nami_bootfish_select(NULL, NULL, "qcom,sdm845", 12, "Google Pixel 4 Flame");
	if (strcmp(s->id, "flame") != 0) { fprintf(stderr, "FAIL: fdt model flame\n"); exit(1); }

	/* Unknown device -> default NamiOS fish (distinct from redfin!) */
	s = nami_bootfish_select("", "unknown-phone", "acme,generic-arm64\0arm,virt\0", 28, "Acme Phone");
	if (strcmp(s->id, "default") != 0) { fprintf(stderr, "FAIL: unknown -> default\n"); exit(1); }
	const struct nami_bootfish_spec *rf = nami_bootfish_find_by_id("redfin");
	if (s->col_fin == rf->col_fin || s->col_body == rf->col_body) {
		fprintf(stderr, "FAIL: default fish palette must be distinct from redfin\n");
		exit(1);
	}
	printf("PASS: species selection rules (explicit, codename, FDT compat, FDT model, unknown->default)\n");
}

static void assert_redfin_exact_layout_and_still(void)
{
	const struct nami_bootfish_spec *rf = nami_bootfish_find_by_id("redfin");
	struct nami_bootfish_layout lay = nami_bootfish_compute_layout(1080, 2340, rf->len);
	if (lay.scale != 8 || lay.fish_x != 316 || lay.fish_y != 1010 ||
	    lay.text_scale != 3 || lay.text_y != 1210 || lay.why_y != 1330 || lay.log_y != 1440) {
		fprintf(stderr, "FAIL: redfin 1080x2340 layout drifted: s=%d x=%d y=%d ts=%d ty=%d wy=%d ly=%d\n",
			lay.scale, lay.fish_x, lay.fish_y, lay.text_scale, lay.text_y, lay.why_y, lay.log_y);
		exit(1);
	}

	/* Verify shim still frame matches XNU baseline (from=0, to=0) pixel-for-pixel */
	uint32_t *fb_shim = malloc(1080UL * 2340UL * 4UL);
	uint32_t *fb_xnu  = malloc(1080UL * 2340UL * 4UL);
	for (size_t i = 0; i < 1080UL * 2340UL; i++)
		fb_shim[i] = fb_xnu[i] = NAMI_BOOTFISH_BG;

	/* Replicate exact pre-SYS-28 shim/bootscreen.c still draw */
	const char *row = "><(((o>";
	for (int i = 0; i < 7; i++) {
		const unsigned char *g = font8x16[(unsigned char)row[i] - 0x20];
		uint32_t fg = i < 2 ? 0xffff3b30U : 0xffff9f8fU;
		int x0 = 316 + i * 64, y0 = 1010;
		for (int py = 0; py < 128; py++) {
			for (int px = 0; px < 64; px++) {
				fb_shim[(size_t)(y0 + py) * 1080 + x0 + px] =
					(g[py / 8] & (0x80 >> (px / 8))) ? fg : 0xff000000U;
			}
		}
		nami_bootfish_draw_cell(fb_xnu, 1080, 1080, 2340, rf, &lay, i, 0, 0, 0);
	}
	if (memcmp(fb_shim, fb_xnu, 1080UL * 2340UL * 4UL) != 0) {
		fprintf(stderr, "FAIL: redfin still frame mismatch between pre-SYS-28 shim and shared renderer\n");
		exit(1);
	}
	free(fb_shim);
	free(fb_xnu);
	printf("PASS: redfin 1080x2340 exact layout (scale=8, x=316, y=1010) & still-frame byte parity\n");
}

static void test_species_resolution(const struct nami_bootfish_spec *sp, uint32_t w, uint32_t h,
				    const char *outdir)
{
	struct nami_bootfish_layout lay = nami_bootfish_compute_layout(w, h, sp->len);
	if (lay.scale < 1 || lay.fish_x < 0 || lay.fish_x + (int)sp->len * 8 * lay.scale > (int)w ||
	    lay.fish_y < 0 || lay.fish_y + 16 * lay.scale > (int)h) {
		fprintf(stderr, "FAIL: %s @ %ux%u out of bounds (s=%d x=%d y=%d)\n",
			sp->id, w, h, lay.scale, lay.fish_x, lay.fish_y);
		exit(1);
	}

	size_t npx = (size_t)w * h;
	uint32_t *fb = malloc(npx * 4UL);
	if (!fb) exit(2);
	for (size_t i = 0; i < npx; i++)
		fb[i] = NAMI_BOOTFISH_BG;

	/* Draw initial still frame (matching shim/bootscreen.c) */
	for (int i = 0; i < (int)sp->len; i++)
		nami_bootfish_draw_cell(fb, w, w, h, sp, &lay, i, 0, 0, 0);

	int at[NAMI_BOOTFISH_MAX_CELLS] = { 0 };
	uint64_t round1_hash[NAMI_BOOTFISH_FRAMES] = { 0 };
	uint64_t round2_hash[NAMI_BOOTFISH_FRAMES] = { 0 };

	/* Two full animation cycles: round 2 must hash identically to round 1 (zero leftover pixels!) */
	for (int n = 0; n < 2 * NAMI_BOOTFISH_FRAMES; n++) {
		int f = n % NAMI_BOOTFISH_FRAMES;
		for (int i = 0; i < (int)sp->len; i++) {
			int to = nami_bootfish_scaled_dy(sp, &lay, f, i);
			if (to != at[i]) {
				nami_bootfish_draw_cell(fb, w, w, h, sp, &lay, i, at[i], to, 0);
				at[i] = to;
			}
		}
		size_t lit = 0;
		for (size_t p = 0; p < npx; p++)
			if (fb[p] != NAMI_BOOTFISH_BG) lit++;
		if (lit < 50) {
			fprintf(stderr, "FAIL: %s @ %ux%u frame %d drew too few pixels (%zu)\n",
				sp->id, w, h, f, lit);
			exit(1);
		}
		uint64_t hval = fnv1a_64((const uint8_t *)fb, npx * 4UL);
		if (n < NAMI_BOOTFISH_FRAMES)
			round1_hash[f] = hval;
		else
			round2_hash[f] = hval;

		if (outdir && n >= NAMI_BOOTFISH_FRAMES && f == 1) {
			char path[512];
			int pad = 6 * lay.scale;
			snprintf(path, sizeof(path), "%s/%s-%ux%u-f%d.ppm", outdir, sp->id, w, h, f);
			write_ppm_crop(path, fb, w, h, lay.fish_y - pad, lay.fish_y + 16 * lay.scale + pad);
		}
	}

	for (int f = 0; f < NAMI_BOOTFISH_FRAMES; f++) {
		if (round1_hash[f] != round2_hash[f]) {
			fprintf(stderr, "FAIL: %s @ %ux%u frame %d leftover pixels between round 1 and 2\n",
				sp->id, w, h, f);
			exit(1);
		}
	}
	free(fb);
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "--test") == 0) {
		const char *outdir = argc >= 3 ? argv[2] : NULL;
		assert_font_parity();
		assert_selection_rules();
		assert_redfin_exact_layout_and_still();

		const struct { uint32_t w, h; } modes[] = {
			{ 1080, 2340 },
			{  720, 1600 },
			{ 1440, 3120 },
			{ 1920, 1080 },
		};
		for (unsigned s = 0; s < NAMI_BOOTFISH_COUNT; s++) {
			for (unsigned m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
				test_species_resolution(&nami_bootfish_catalog[s],
							modes[m].w, modes[m].h, outdir);
			}
		}
		printf("PASS: all %u species x %zu resolutions clean (zero leftover pixels)\n",
		       NAMI_BOOTFISH_COUNT, sizeof(modes) / sizeof(modes[0]));
		if (outdir) {
			render_legacy_redfin(outdir);
			printf("Wrote sample PPMs + redfin frame0..3.ppm to %s\n", outdir);
		}
		return 0;
	}
	return render_legacy_redfin(argc > 1 ? argv[1] : ".");
}
