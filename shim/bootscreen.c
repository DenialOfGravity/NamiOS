/*
 * Boot screen: a still picture of the selected device's bootfish. Loading takes
 * under a second; what follows is XNU starting, which keeps its text off the
 * screen (kBootFlagsSweetQuiet) and animates the exact same fish at the exact
 * same coordinates (xnu/src/bsd/dev/nami/core/sweet_bootfish.c, sharing
 * nami_bootfish_art.h) until iOS draws its first frame.
 */
#include "bootscreen.h"
#include "console.h"
#include "log.h"
#include "../xnu/src/bsd/dev/nami/core/nami_bootfish_art.h"

#define LOG_LINES	14

static int on;
static const struct nami_bootfish_spec *cur_fish;

static int length(const char *s)
{
	int n = 0;
	while (s && s[n])
		n++;
	return n;
}

static void centred(const char *s, int y, int scale, uint32_t fg)
{
	int n = length(s);
	int w = (int)con_width();
	int x = (w - n * 8 * scale) / 2;
	if (x < 0)
		x = 0;
	for (int i = 0; i < n; i++)
		con_glyph(x + i * 8 * scale, y, scale, s[i], fg, NAMI_BOOTFISH_BG);
}

static void draw_fish(const struct nami_bootfish_spec *spec,
		      const struct nami_bootfish_layout *lay, int dead)
{
	for (int i = 0; i < (int)spec->len; i++) {
		char c = nami_bootfish_cell_char(spec, i, dead);
		uint32_t fg = nami_bootfish_cell_color(spec, i, dead);
		con_bitmap(lay->fish_x + i * 8 * lay->scale, lay->fish_y,
			   lay->scale, nami_bootfish_glyph(c), fg, NAMI_BOOTFISH_BG);
	}
}

void bs_select(const char *fdt_compat, uint32_t fdt_compat_len, const char *fdt_model)
{
	cur_fish = nami_bootfish_select((const char *)0, (const char *)0,
					fdt_compat, fdt_compat_len, fdt_model);
	log_printf("bootfish: selected %s\n", cur_fish->id);
}

const char *bs_fish_id(void)
{
	return cur_fish ? cur_fish->id : nami_bootfish_default()->id;
}

void bs_start(void)
{
	if (!cur_fish)
		cur_fish = nami_bootfish_default();
	struct nami_bootfish_layout lay =
		nami_bootfish_compute_layout(con_width(), con_height(), cur_fish->len);
	con_clear(NAMI_BOOTFISH_BG);
	draw_fish(cur_fish, &lay, 0);
	centred("NamiOS", lay.text_y, lay.text_scale, WHITE);
	on = 1;
}

void bs_error(const char *why)
{
	if (!on)
		return;
	if (!cur_fish)
		cur_fish = nami_bootfish_default();
	struct nami_bootfish_layout lay =
		nami_bootfish_compute_layout(con_width(), con_height(), cur_fish->len);
	con_clear(NAMI_BOOTFISH_BG);
	draw_fish(cur_fish, &lay, 1);
	centred("NamiOS could not boot", lay.text_y, lay.text_scale, WHITE);
	centred(why ? why : "boot failed", lay.why_y, lay.text_scale, YELLOW);
	/* The last lines of the log. */
	unsigned start = log_len, lines = 0;
	while (start > 0 && lines <= LOG_LINES)
		if (log_buf[--start] == '\n')
			lines++;
	int lh = con_line_h();
	int r = lh > 0 ? (lay.log_y - con_top_y()) / lh : 0;
	con_at(r, NAMI_BOOTFISH_BG);
	con_text(log_buf + start, log_len - start, WHITE);
}
