#pragma once
#include <stdint.h>

/*
 * Text console on the runtime framebuffer discovered from SDE or FDT
 * `simple-framebuffer`; 32 bpp, little-endian a8r8g8b8.
 */
#define RED	0xffff0000U
#define BLUE	0xff0000a0U
#define WHITE	0xffffffffU
#define YELLOW	0xffffff00U
#define GREEN	0xff00ff00U

/*
 * Configure console geometry at runtime. If `region_size` != 0, validates that
 * `[base, base + stride * height)` fits inside `[region_base, region_base + region_size)`.
 * Returns 0 if the buffer is usable.
 */
int con_init(uintptr_t base, uint32_t stride, uint32_t width, uint32_t height,
	     uintptr_t region_base, uint64_t region_size);

uint32_t con_width(void);
uint32_t con_height(void);
uint32_t con_stride_bytes(void);
uintptr_t con_base_addr(void);
uintptr_t con_region_base_addr(void);
uint64_t con_region_size_bytes(void);
int con_top_y(void);
int con_line_h(void);
int con_text_scale(void);

void con_clear(uint32_t bg);
void con_skip(void);
void con_home(void);
void con_at(int r, uint32_t bg);			/* next text row and its background */
void con_glyph(int x, int y, int scale, char ch, uint32_t fg, uint32_t bg);
void con_bitmap(int x, int y, int scale, const uint8_t *glyph16, uint32_t fg, uint32_t bg);
int con_rows(void);
unsigned con_text(const char *s, unsigned len, uint32_t fg);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
