/*
 * Shared NamiOS bootfish species catalog, 8x16 glyph bitmaps (cp850-8x16,
 * identical to shim/font.h), dynamic resolution layout, and cell renderer.
 *
 * Plain C without kernel or libc headers so shim/bootscreen.c,
 * xnu/src/bsd/dev/nami/core/sweet_bootfish.c, and tools/tests/bootfish-render.c
 * render the exact same species, colors, scale, and coordinates across any
 * display resolution.
 *
 * No pointer fields in static tables (preserves zero R_AARCH64_ABS64 relocs
 * in the unrelocated ARM64 boot shim).
 */
#ifndef _NAMI_BOOTFISH_ART_H_
#define _NAMI_BOOTFISH_ART_H_

#include <stdint.h>

#define NAMI_BOOTFISH_BG        0xff000000U
#define NAMI_BOOTFISH_MAX_CELLS 8
#define NAMI_BOOTFISH_FRAMES    4
#define NAMI_BOOTFISH_MAX_MATCH 3

enum nami_bootfish_role {
	NAMI_BF_ROLE_FIN    = 0,
	NAMI_BF_ROLE_BODY   = 1,
	NAMI_BF_ROLE_ACCENT = 2,
	NAMI_BF_ROLE_EYE    = 3,
};

struct nami_bootfish_spec {
	char     id[16];
	char     match[NAMI_BOOTFISH_MAX_MATCH][24];	/* FDT compat/model substrings (lowercase) */
	uint8_t  len;					/* number of active cells (<= MAX_CELLS) */
	uint8_t  eye_idx;				/* cell index swapped to dead_eye on boot error */
	char     dead_eye;				/* glyph shown on fatal boot error */
	char     cells[NAMI_BOOTFISH_MAX_CELLS];	/* ASCII glyphs */
	uint8_t  roles[NAMI_BOOTFISH_MAX_CELLS];	/* enum nami_bootfish_role per cell */
	uint32_t col_fin;
	uint32_t col_body;
	uint32_t col_accent;
	uint32_t col_eye;
	/* Baseline vertical offset in pixels at reference scale=8 (1080x2340). */
	int8_t   dy[NAMI_BOOTFISH_FRAMES][NAMI_BOOTFISH_MAX_CELLS];
};

struct nami_bootfish_layout {
	int scale;		/* pixel multiplier per 8x16 glyph cell */
	int fish_x;		/* left X coordinate of cell 0 */
	int fish_y;		/* baseline Y coordinate of fish cells */
	int text_scale;		/* caption text scale */
	int text_y;		/* caption Y coordinate */
	int why_y;		/* error reason Y coordinate */
	int log_y;		/* error log start Y coordinate */
};

/*
 * Exact cp850-8x16 bitmaps matching shim/font.h so shim and XNU draw identical
 * pixels for every species. Indexed via nami_bootfish_glyph().
 */
enum {
	NAMI_BF_G_GT = 0,	/* '>' */
	NAMI_BF_G_LT,		/* '<' */
	NAMI_BF_G_LPAREN,	/* '(' */
	NAMI_BF_G_RPAREN,	/* ')' */
	NAMI_BF_G_O_LO,		/* 'o' */
	NAMI_BF_G_O_HI,		/* 'O' */
	NAMI_BF_G_X_LO,		/* 'x' */
	NAMI_BF_G_EQ,		/* '=' */
	NAMI_BF_G_STAR,		/* '*' */
	NAMI_BF_G_COLON,	/* ':' */
	NAMI_BF_G_RBRACE,	/* '}' */
	NAMI_BF_G_LBRACE,	/* '{' */
	NAMI_BF_G_MINUS,	/* '-' */
	NAMI_BF_G_COUNT,
};

static const uint8_t nami_bootfish_glyphs[NAMI_BF_G_COUNT][16] = {
	[NAMI_BF_G_GT]     = { 0x00,0x00,0x00,0x60,0x30,0x18,0x0c,0x06,0x0c,0x18,0x30,0x60,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_LT]     = { 0x00,0x00,0x00,0x06,0x0c,0x18,0x30,0x60,0x30,0x18,0x0c,0x06,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_LPAREN] = { 0x00,0x00,0x0c,0x18,0x30,0x30,0x30,0x30,0x30,0x30,0x18,0x0c,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_RPAREN] = { 0x00,0x00,0x30,0x18,0x0c,0x0c,0x0c,0x0c,0x0c,0x0c,0x18,0x30,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_O_LO]   = { 0x00,0x00,0x00,0x00,0x00,0x7c,0xc6,0xc6,0xc6,0xc6,0xc6,0x7c,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_O_HI]   = { 0x00,0x00,0x7c,0xc6,0xc6,0xc6,0xc6,0xc6,0xc6,0xc6,0xc6,0x7c,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_X_LO]   = { 0x00,0x00,0x00,0x00,0x00,0xc6,0x6c,0x38,0x38,0x38,0x6c,0xc6,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_EQ]     = { 0x00,0x00,0x00,0x00,0x00,0x7e,0x00,0x00,0x7e,0x00,0x00,0x00,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_STAR]   = { 0x00,0x00,0x00,0x00,0x00,0x66,0x3c,0xff,0x3c,0x66,0x00,0x00,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_COLON]  = { 0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_RBRACE] = { 0x00,0x00,0x70,0x18,0x18,0x18,0x0e,0x18,0x18,0x18,0x18,0x70,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_LBRACE] = { 0x00,0x00,0x0e,0x18,0x18,0x18,0x70,0x18,0x18,0x18,0x18,0x0e,0x00,0x00,0x00,0x00 },
	[NAMI_BF_G_MINUS]  = { 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xfe,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 },
};

static inline const uint8_t *
nami_bootfish_glyph(char ch)
{
	switch (ch) {
	case '>': return nami_bootfish_glyphs[NAMI_BF_G_GT];
	case '<': return nami_bootfish_glyphs[NAMI_BF_G_LT];
	case '(': return nami_bootfish_glyphs[NAMI_BF_G_LPAREN];
	case ')': return nami_bootfish_glyphs[NAMI_BF_G_RPAREN];
	case 'o': return nami_bootfish_glyphs[NAMI_BF_G_O_LO];
	case 'O': return nami_bootfish_glyphs[NAMI_BF_G_O_HI];
	case 'x': return nami_bootfish_glyphs[NAMI_BF_G_X_LO];
	case '=': return nami_bootfish_glyphs[NAMI_BF_G_EQ];
	case '*': return nami_bootfish_glyphs[NAMI_BF_G_STAR];
	case ':': return nami_bootfish_glyphs[NAMI_BF_G_COLON];
	case '}': return nami_bootfish_glyphs[NAMI_BF_G_RBRACE];
	case '{': return nami_bootfish_glyphs[NAMI_BF_G_LBRACE];
	case '-': return nami_bootfish_glyphs[NAMI_BF_G_MINUS];
	default:  return nami_bootfish_glyphs[NAMI_BF_G_O_LO];
	}
}

/*
 * Per-device NamiOS bootfish catalog.
 *
 * Index 0 is Pixel 5 ("redfin"): preserved 100% pixel-for-pixel identical to
 * the original redfin bootfish (><(((o>, FIN=0xffff3b30, BODY=0xffff9f8f,
 * exact 4-frame wave, scale=8, x=316, y=1010 at 1080x2340).
 *
 * The final entry is "default": the NamiOS ocean-wave fish used automatically
 * on any device not yet part of NamiOS.
 */
static const struct nami_bootfish_spec nami_bootfish_catalog[] = {
	{
		.id         = "redfin",
		.match      = { "google,redfin", "redfin", "" },
		.len        = 7,
		.eye_idx    = 5,
		.dead_eye   = 'x',
		.cells      = { '>', '<', '(', '(', '(', 'o', '>', 0 },
		.roles      = {
			NAMI_BF_ROLE_FIN, NAMI_BF_ROLE_FIN,
			NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY,
			NAMI_BF_ROLE_EYE, NAMI_BF_ROLE_BODY, 0,
		},
		.col_fin    = 0xffff3b30U,
		.col_body   = 0xffff9f8fU,
		.col_accent = 0xffff9f8fU,
		.col_eye    = 0xffff9f8fU,
		.dy         = {
			{   0,   0,   6,   6,   3,  0,  0, 0 },
			{  18,  13,   6,   0,  -3, -4, -4, 0 },
			{   0,   0,  -6,  -6,  -3,  0,  0, 0 },
			{ -18, -13,  -6,   0,   3,  4,  4, 0 },
		},
	},
	{
		/* Google Pixel 4a ("sunfish"): golden-amber sunfish with starburst scale */
		.id         = "sunfish",
		.match      = { "google,sunfish", "sunfish", "" },
		.len        = 7,
		.eye_idx    = 5,
		.dead_eye   = 'x',
		.cells      = { '>', '<', '(', '(', '*', 'O', '>', 0 },
		.roles      = {
			NAMI_BF_ROLE_FIN, NAMI_BF_ROLE_FIN,
			NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_ACCENT,
			NAMI_BF_ROLE_EYE, NAMI_BF_ROLE_BODY, 0,
		},
		.col_fin    = 0xffffb000U,
		.col_body   = 0xffffe066U,
		.col_accent = 0xffff7b00U,
		.col_eye    = 0xffffffffU,
		.dy         = {
			{   0,   2,   6,   5,   2,  0,  0, 0 },
			{  16,  12,   4,  -1,  -4, -4, -3, 0 },
			{   0,  -2,  -6,  -5,  -2,  0,  0, 0 },
			{ -16, -12,  -4,   1,   4,  4,  3, 0 },
		},
	},
	{
		/* Google Pixel 4a 5G ("bramble"): violet/emerald bramble fish */
		.id         = "bramble",
		.match      = { "google,bramble", "bramble", "" },
		.len        = 7,
		.eye_idx    = 5,
		.dead_eye   = 'x',
		.cells      = { '}', '=', '(', '(', ':', 'o', '>', 0 },
		.roles      = {
			NAMI_BF_ROLE_FIN, NAMI_BF_ROLE_FIN,
			NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_ACCENT,
			NAMI_BF_ROLE_EYE, NAMI_BF_ROLE_BODY, 0,
		},
		.col_fin    = 0xff9b5de5U,
		.col_body   = 0xffc792eaU,
		.col_accent = 0xff34d399U,
		.col_eye    = 0xffffffffU,
		.dy         = {
			{   4,   2,   6,   5,   2,  0, -1, 0 },
			{  18,  11,   4,  -2,  -4, -4, -3, 0 },
			{  -4,  -2,  -6,  -5,  -2,  0,  1, 0 },
			{ -18, -11,  -4,   2,   4,  4,  3, 0 },
		},
	},
	{
		/* Google Pixel 5a ("barbet"): emerald & coral reef fish */
		.id         = "barbet",
		.match      = { "google,barbet", "barbet", "" },
		.len        = 7,
		.eye_idx    = 5,
		.dead_eye   = 'x',
		.cells      = { '>', '{', '(', '(', '(', 'o', '>', 0 },
		.roles      = {
			NAMI_BF_ROLE_FIN, NAMI_BF_ROLE_ACCENT,
			NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY,
			NAMI_BF_ROLE_EYE, NAMI_BF_ROLE_BODY, 0,
		},
		.col_fin    = 0xff10b981U,
		.col_body   = 0xff6ee7b7U,
		.col_accent = 0xfff97316U,
		.col_eye    = 0xffffffffU,
		.dy         = {
			{  -2,   2,   7,   6,   3,  0,  0, 0 },
			{  16,  14,   5,   0,  -3, -4, -4, 0 },
			{   2,  -2,  -7,  -6,  -3,  0,  0, 0 },
			{ -16, -14,  -5,   0,   3,  4,  4, 0 },
		},
	},
	{
		/* Google Pixel 4 ("flame"): vermilion/amber flame fish */
		.id         = "flame",
		.match      = { "google,flame", "flame", "" },
		.len        = 7,
		.eye_idx    = 5,
		.dead_eye   = 'x',
		.cells      = { '>', '>', '(', '(', '(', 'o', '>', 0 },
		.roles      = {
			NAMI_BF_ROLE_FIN, NAMI_BF_ROLE_ACCENT,
			NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_BODY,
			NAMI_BF_ROLE_EYE, NAMI_BF_ROLE_BODY, 0,
		},
		.col_fin    = 0xffff4500U,
		.col_body   = 0xffffaa33U,
		.col_accent = 0xffffdd55U,
		.col_eye    = 0xffffffffU,
		.dy         = {
			{   2,   4,   6,   4,   2, -1, -2, 0 },
			{  20,  14,   6,   0,  -4, -4, -3, 0 },
			{  -2,  -4,  -6,  -4,  -2,  1,  2, 0 },
			{ -20, -14,  -6,   0,   4,  4,  3, 0 },
		},
	},
	{
		/* Default NamiOS ("wave") fish for any device not yet in the catalog. */
		.id         = "default",
		.match      = { "", "", "" },
		.len        = 7,
		.eye_idx    = 5,
		.dead_eye   = 'x',
		.cells      = { '>', '<', '(', '(', '(', 'o', '>', 0 },
		.roles      = {
			NAMI_BF_ROLE_FIN, NAMI_BF_ROLE_FIN,
			NAMI_BF_ROLE_BODY, NAMI_BF_ROLE_ACCENT, NAMI_BF_ROLE_BODY,
			NAMI_BF_ROLE_EYE, NAMI_BF_ROLE_BODY, 0,
		},
		.col_fin    = 0xff0099ffU,
		.col_body   = 0xff7ce0ffU,
		.col_accent = 0xff38bdf8U,
		.col_eye    = 0xffffffffU,
		.dy         = {
			{   0,   0,   6,   6,   3,  0,  0, 0 },
			{  18,  13,   6,   0,  -3, -4, -4, 0 },
			{   0,   0,  -6,  -6,  -3,  0,  0, 0 },
			{ -18, -13,  -6,   0,   3,  4,  4, 0 },
		},
	},
};

#define NAMI_BOOTFISH_COUNT \
	((unsigned)(sizeof(nami_bootfish_catalog) / sizeof(nami_bootfish_catalog[0])))

static inline char
nami_bf_tolower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static inline int
nami_bf_streq_ci(const char *a, const char *b)
{
	if (!a || !b) {
		return 0;
	}
	while (*a && *b) {
		if (nami_bf_tolower(*a++) != nami_bf_tolower(*b++)) {
			return 0;
		}
	}
	return *a == 0 && *b == 0;
}

static inline int
nami_bf_contains_ci(const char *hay, uint32_t hay_len, const char *needle)
{
	if (!hay || !needle || !needle[0]) {
		return 0;
	}
	for (uint32_t i = 0; i < hay_len; i++) {
		uint32_t j = 0;
		while (needle[j] && i + j < hay_len && hay[i + j] != 0 &&
		    nami_bf_tolower(hay[i + j]) == nami_bf_tolower(needle[j])) {
			j++;
		}
		if (!needle[j]) {
			return 1;
		}
	}
	return 0;
}

static inline uint32_t
nami_bf_strlen(const char *s)
{
	uint32_t n = 0;
	if (!s) {
		return 0;
	}
	while (s[n]) {
		n++;
	}
	return n;
}

static inline const struct nami_bootfish_spec *
nami_bootfish_default(void)
{
	return &nami_bootfish_catalog[NAMI_BOOTFISH_COUNT - 1U];
}

static inline const struct nami_bootfish_spec *
nami_bootfish_find_by_id(const char *id)
{
	if (!id || !id[0]) {
		return (const struct nami_bootfish_spec *)0;
	}
	for (unsigned i = 0; i < NAMI_BOOTFISH_COUNT; i++) {
		if (nami_bf_streq_ci(nami_bootfish_catalog[i].id, id)) {
			return &nami_bootfish_catalog[i];
		}
	}
	return (const struct nami_bootfish_spec *)0;
}

/*
 * Select the bootfish species consistently across shim and XNU:
 *   1. Explicit species ID (device.toml [boot].fish or /chosen/nami-board/boot-fish)
 *   2. Device codename (/chosen/nami-board/codename) if it matches a catalog species
 *   3. Live FDT root `compatible` stringlist (compat_len bytes, NUL-separated)
 *   4. Live FDT root `model` string (case-insensitive substring match)
 *   5. Fallback to "default" (the wave-blue NamiOS fish)
 */
static inline const struct nami_bootfish_spec *
nami_bootfish_select(const char *explicit_id, const char *codename,
    const char *fdt_compat, uint32_t fdt_compat_len, const char *fdt_model)
{
	const struct nami_bootfish_spec *s = nami_bootfish_find_by_id(explicit_id);
	if (s) {
		return s;
	}
	s = nami_bootfish_find_by_id(codename);
	if (s) {
		return s;
	}
	if (fdt_compat && fdt_compat_len > 0) {
		for (unsigned i = 0; i < NAMI_BOOTFISH_COUNT - 1U; i++) {
			for (unsigned m = 0; m < NAMI_BOOTFISH_MAX_MATCH; m++) {
				if (nami_bootfish_catalog[i].match[m][0] &&
				    nami_bf_contains_ci(fdt_compat, fdt_compat_len,
				    nami_bootfish_catalog[i].match[m])) {
					return &nami_bootfish_catalog[i];
				}
			}
		}
	}
	if (fdt_model && fdt_model[0]) {
		uint32_t mlen = nami_bf_strlen(fdt_model);
		for (unsigned i = 0; i < NAMI_BOOTFISH_COUNT - 1U; i++) {
			for (unsigned m = 0; m < NAMI_BOOTFISH_MAX_MATCH; m++) {
				if (nami_bootfish_catalog[i].match[m][0] &&
				    nami_bf_contains_ci(fdt_model, mlen,
				    nami_bootfish_catalog[i].match[m])) {
					return &nami_bootfish_catalog[i];
				}
			}
		}
	}
	return nami_bootfish_default();
}

static inline uint32_t
nami_bootfish_cell_color(const struct nami_bootfish_spec *spec, int cell_idx, int dead)
{
	if (dead) {
		return spec->col_fin;
	}
	switch (spec->roles[cell_idx]) {
	case NAMI_BF_ROLE_FIN:    return spec->col_fin;
	case NAMI_BF_ROLE_ACCENT: return spec->col_accent;
	case NAMI_BF_ROLE_EYE:    return spec->col_eye;
	default:                  return spec->col_body;
	}
}

static inline char
nami_bootfish_cell_char(const struct nami_bootfish_spec *spec, int cell_idx, int dead)
{
	if (dead && (uint8_t)cell_idx == spec->eye_idx) {
		return spec->dead_eye;
	}
	return spec->cells[cell_idx];
}

/*
 * Compute dynamic screen layout for any (width, height).
 * Mathematically guaranteed to yield:
 *   scale=8, fish_x=316, fish_y=1010, text_scale=3, text_y=1210, why_y=1330, log_y=1440
 * on 1080x2340 with len=7 (100% identical to pre-SYS-28 Pixel 5).
 */
static inline struct nami_bootfish_layout
nami_bootfish_compute_layout(uint32_t fb_w, uint32_t fb_h, uint8_t ncells)
{
	struct nami_bootfish_layout lay;
	int w = (int)fb_w;
	int h = (int)fb_h;
	int n = ncells ? (int)ncells : 7;
	int min_dim = w < h ? w : h;

	int s = min_dim / 135;
	if (s < 1) {
		s = 1;
	}
	while (s > 1 && (n * 8 * s > (w * 7) / 10 || 16 * s > h / 4)) {
		s--;
	}

	int fish_x = (w - n * 8 * s) / 2;
	if (fish_x < 0) {
		fish_x = 0;
	}
	int fish_y = (int)(((uint64_t)fb_h * 1010ULL) / 2340ULL);
	int max_dy = (24 * s + 7) / 8;
	if (fish_y < max_dy) {
		fish_y = max_dy;
	}
	if (fish_y + 16 * s + max_dy > h) {
		fish_y = h - 16 * s - max_dy;
		if (fish_y < 0) {
			fish_y = 0;
		}
	}

	lay.scale = s;
	lay.fish_x = fish_x;
	lay.fish_y = fish_y;
	lay.text_scale = s >= 7 ? 3 : (s >= 4 ? 2 : 1);
	lay.text_y = fish_y + 25 * s;
	lay.why_y = lay.text_y + 15 * s;
	lay.log_y = lay.why_y + (110 * s) / 8;
	return lay;
}

static inline int
nami_bootfish_scaled_dy(const struct nami_bootfish_spec *spec,
    const struct nami_bootfish_layout *lay, int frame, int cell_idx)
{
	int raw = (int)spec->dy[frame % NAMI_BOOTFISH_FRAMES][cell_idx];
	return (raw * lay->scale) / 8;
}

/*
 * Move cell `i` from vertical offset `from` to `to` relative to `lay->fish_y`.
 * Every pixel in the union vertical span is written once so nothing flickers.
 */
static inline void
nami_bootfish_draw_cell(volatile uint32_t *fb, uint32_t stride_px, uint32_t fb_w, uint32_t fb_h,
    const struct nami_bootfish_spec *spec, const struct nami_bootfish_layout *lay,
    int i, int from, int to, int dead)
{
	if (!fb || !spec || !lay || i < 0 || (uint8_t)i >= spec->len) {
		return;
	}
	int s = lay->scale;
	const uint8_t *g = nami_bootfish_glyph(nami_bootfish_cell_char(spec, i, dead));
	uint32_t fg = nami_bootfish_cell_color(spec, i, dead);
	int cell_x = lay->fish_x + i * 8 * s;
	if (cell_x < 0 || cell_x + 8 * s > (int)fb_w) {
		return;
	}
	int top = from < to ? from : to;
	int bottom = (from > to ? from : to) + 16 * s;

	for (int y = top; y < bottom; y++) {
		int py = lay->fish_y + y;
		if (py < 0 || py >= (int)fb_h) {
			continue;
		}
		volatile uint32_t *line = fb + (uint64_t)py * stride_px + cell_x;
		int gy = y - to;
		uint8_t bits = (gy >= 0 && gy < 16 * s) ? g[gy / s] : 0;
		for (int x = 0; x < 8 * s; x++) {
			line[x] = (bits & (0x80 >> (x / s))) ? fg : NAMI_BOOTFISH_BG;
		}
	}
}

#endif /* !_NAMI_BOOTFISH_ART_H_ */
