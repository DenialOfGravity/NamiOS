/*
 * Minimal text console on the runtime splash/simple framebuffer. With the MMU
 * off every access is Device memory, so stay aligned (-mstrict-align).
 */
#include "console.h"
#include "copy.h"
#include "font.h"

#define LABEL_COLS	8

static volatile uint32_t *con_fb;
static uintptr_t con_reg_base;
static uint64_t con_reg_size;
static uint32_t con_w, con_h;
static uint32_t con_stride;	/* in pixels */
static int con_scale = 3;
static int con_ch_w = 24;
static int con_ch_h = 48;
static int con_margin = 24;
static int con_top = 120;
static uint32_t con_bg;
static int row;

int con_init(uintptr_t base, uint32_t stride, uint32_t width, uint32_t height,
	     uintptr_t region_base, uint64_t region_size)
{
	con_fb = 0;
	if (!base || width < 64 || height < 64 || stride < width * 4U || (stride & 3U))
		return -1;
	uint64_t fb_bytes = (uint64_t)stride * height;
	if (region_size != 0) {
		if (base < region_base || base - region_base > region_size ||
		    fb_bytes > region_size - (base - region_base))
			return -1;
	}
	con_fb = (volatile uint32_t *)base;
	con_reg_base = region_size ? region_base : base;
	con_reg_size = region_size ? region_size : fb_bytes;
	con_w = width;
	con_h = height;
	con_stride = stride / 4U;

	/* Reproduces scale=3, margin=24, top=120, ch_h=48 on 1080x2340. */
	con_scale = width >= 1000 ? 3 : (width >= 640 ? 2 : 1);
	con_ch_w = 8 * con_scale;
	con_ch_h = 16 * con_scale;
	con_margin = 8 * con_scale;
	con_top = height >= 2000 ? 120 : (int)(height / 20);
	return 0;
}

uint32_t con_width(void) { return con_w; }
uint32_t con_height(void) { return con_h; }
uint32_t con_stride_bytes(void) { return con_stride * 4U; }
uintptr_t con_base_addr(void) { return (uintptr_t)con_fb; }
uintptr_t con_region_base_addr(void) { return con_reg_base; }
uint64_t con_region_size_bytes(void) { return con_reg_size; }
int con_top_y(void) { return con_top; }
int con_line_h(void) { return con_ch_h; }
int con_text_scale(void) { return con_scale; }

void con_clear(uint32_t bg)
{
	con_bg = bg;
	row = 0;
	if (!con_fb)
		return;
	uint64_t fill_len = ((uint64_t)con_w * 4U) & ~15ULL;
	for (uint32_t y = 0; y < con_h; y++) {
		volatile uint32_t *line = con_fb + (uint64_t)y * con_stride;
		if (fill_len)
			fill_wide((uintptr_t)line, (uint64_t)bg << 32 | bg, fill_len);
		for (uint32_t x = (uint32_t)(fill_len / 4U); x < con_w; x++)
			line[x] = bg;
	}
}

void con_at(int r, uint32_t bg)
{
	row = r < 0 ? 0 : r;
	con_bg = bg;
}

void con_bitmap(int x, int y, int scale, const uint8_t *g, uint32_t fg, uint32_t bg)
{
	if (!con_fb || !g || scale <= 0 || x < 0 || y < 0 ||
	    x + 8 * scale > (int)con_w || y + 16 * scale > (int)con_h)
		return;
	for (int py = 0; py < 16 * scale; py++) {
		volatile uint32_t *p = con_fb + (uint64_t)(y + py) * con_stride + x;
		uint8_t bits = g[py / scale];
		for (int px = 0; px < 8 * scale; px++)
			p[px] = (bits & (0x80 >> (px / scale))) ? fg : bg;
	}
}

void con_glyph(int x, int y, int scale, char ch, uint32_t fg, uint32_t bg)
{
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	con_bitmap(x, y, scale, font8x16[ch - 0x20], fg, bg);
}

static void put_char(int col, char ch, uint32_t fg)
{
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	int x0 = con_margin + col * con_ch_w, y0 = con_top + row * con_ch_h;
	if (!con_fb || x0 + con_ch_w > (int)con_w || y0 + con_ch_h > (int)con_h)
		return;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : con_bg;
			for (int sy = 0; sy < con_scale; sy++) {
				volatile uint32_t *p = con_fb + (uint64_t)(y0 + gy * con_scale + sy) * con_stride
						       + x0 + gx * con_scale;
				for (int sx = 0; sx < con_scale; sx++)
					p[sx] = c;
			}
		}
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

void con_skip(void)
{
	row++;
}

void con_home(void)
{
	row = 0;
}

int con_rows(void)
{
	if (con_h <= (uint32_t)con_top || con_ch_h <= 0)
		return 0;
	return ((int)con_h - con_top) / con_ch_h;
}

/*
 * Wrapped text from the current row down; returns how many bytes of s fit.
 * Non-printable bytes show as '?', tabs as one space, "\r" is dropped.
 * fg 0 only measures: rows advance, nothing is drawn.
 */
unsigned con_text(const char *s, unsigned len, uint32_t fg)
{
	const int cols = ((int)con_w - 2 * con_margin) / con_ch_w;
	if (cols <= 0)
		return 0;
	int col = 0;
	unsigned i = 0;
	while (i < len) {
		if (row >= con_rows())
			return i;
		char c = s[i];
		if (c == '\n' || col == cols) {
			row++;
			col = 0;
			if (c == '\n')
				i++;
			continue;
		}
		i++;
		if (c == '\r')
			continue;
		if (fg)
			put_char(col, c == '\t' ? ' ' : c, fg);
		col++;
	}
	if (col)
		row++;
	return i;
}

void con_str(const char *label, const char *s)
{
	put_str(0, label, YELLOW);
	put_str(LABEL_COLS, s, WHITE);
	row++;
}

void con_hex(const char *label, uint64_t v)
{
	char buf[17];
	fmt_hex(buf, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9];
	int col = put_str(0, label, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, YELLOW);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	if (b) {
		col = put_str(col + 1, b, YELLOW);
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
	}
	row++;
}
