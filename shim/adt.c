/*
 * Minimal, freestanding, unaligned-safe Apple Device Tree (ADT) reader and
 * /chosen/<child> property patcher (SYS-51).
 *
 * ADT binary format (little-endian):
 *   node = { u32 nprops, u32 nchildren, prop[nprops], child[nchildren] }
 *   prop = { char name[32], u32 size (bit 31 = placeholder flag), u8 val[size], pad to 4B }
 */
#include "adt.h"
#define NAMI_DT_RAW_VOLATILE 1
#include "../xnu/src/bsd/dev/nami/core/nami_dt_raw.h"

#define ADT_PROP_NAME_LEN	NAMI_ADT_PROP_NAME_LEN
#define ADT_PROP_HDR_LEN	NAMI_ADT_PROP_HDR_LEN

static inline uint8_t rd_u8(uintptr_t a)
{
	return nami_dt_rd_u8((const uint8_t *)a);
}

static inline void wr_u8(uintptr_t a, uint8_t v)
{
	*(volatile uint8_t *)a = v;
}

static inline uint32_t rd_le32(uintptr_t a)
{
	return nami_dt_rd_le32((const uint8_t *)a);
}

static inline uint64_t rd_le64(uintptr_t a)
{
	return nami_dt_rd_le64((const uint8_t *)a);
}

static void wr_le32(uintptr_t a, uint32_t v)
{
	wr_u8(a, (uint8_t)(v & 0xffU));
	wr_u8(a + 1, (uint8_t)((v >> 8) & 0xffU));
	wr_u8(a + 2, (uint8_t)((v >> 16) & 0xffU));
	wr_u8(a + 3, (uint8_t)((v >> 24) & 0xffU));
}

static inline uint32_t align4_u32(uint32_t n)
{
	return nami_dt_align4_u32(n);
}

/* Locate `/chosen/<child_name>` inside `adt` via shared nami_dt_raw primitives. */
static int find_chosen_child(uintptr_t adt, uint32_t adt_size, const char *child_name,
			     struct nami_adt_node_loc *out_loc)
{
	if (!adt || adt_size < 8U || !child_name || !child_name[0])
		return 0;
	const uint8_t *base = (const uint8_t *)adt;
	struct nami_adt_node_loc root_loc, chosen_loc;
	if (!nami_adt_inspect_node(base, adt_size, 0U, (const char *)0, 0U, &root_loc, (bool *)0))
		return 0;
	if (!nami_adt_find_child_slice(base, adt_size, &root_loc, "chosen", 6U, &chosen_loc))
		return 0;
	size_t clen = 0;
	while (child_name[clen])
		clen++;
	return nami_adt_find_child_slice(base, adt_size, &chosen_loc, child_name, clen, out_loc) ? 1 : 0;
}

int adt_read_chosen_child_prop(uintptr_t adt, uint32_t adt_size,
			       const char *child_name, const char *prop_name,
			       void *out, uint32_t max_len, uint32_t *out_len)
{
	if (!prop_name || !prop_name[0])
		return 0;
	struct nami_adt_node_loc loc;
	if (!find_chosen_child(adt, adt_size, child_name, &loc))
		return 0;
	return nami_adt_read_prop((const uint8_t *)adt, adt_size, &loc,
				  prop_name, out, max_len, out_len) ? 1 : 0;
}

int adt_board_u64(uintptr_t adt, uint32_t adt_size, const char *prop_name, uint64_t *out)
{
	uint8_t buf[8];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len == 8U) {
		if (out)
			*out = rd_le64((uintptr_t)buf);
		return 1;
	}
	if (len == 4U) {
		if (out)
			*out = (uint64_t)rd_le32((uintptr_t)buf);
		return 1;
	}
	return 0;
}

int adt_board_u32(uintptr_t adt, uint32_t adt_size, const char *prop_name, uint32_t *out)
{
	uint8_t buf[4];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len != 4U)
		return 0;
	if (out)
		*out = rd_le32((uintptr_t)buf);
	return 1;
}

int adt_board_u32_cells(uintptr_t adt, uint32_t adt_size, const char *prop_name,
			uint32_t *a, uint32_t *b)
{
	uint8_t buf[8];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len == 4U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = 0;
		return 1;
	}
	if (len == 8U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = rd_le32((uintptr_t)(buf + 4));
		return 2;
	}
	return 0;
}

int adt_board_u32_triple(uintptr_t adt, uint32_t adt_size, const char *prop_name,
			 uint32_t *a, uint32_t *b, uint32_t *c)
{
	uint8_t buf[12];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len == 4U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = 0;
		if (c) *c = 0;
		return 1;
	}
	if (len == 8U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = rd_le32((uintptr_t)(buf + 4));
		if (c) *c = 0;
		return 2;
	}
	if (len == 12U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = rd_le32((uintptr_t)(buf + 4));
		if (c) *c = rd_le32((uintptr_t)(buf + 8));
		return 3;
	}
	return 0;
}

int adt_board_str(uintptr_t adt, uint32_t adt_size, const char *prop_name,
		  char *out, uint32_t cap)
{
	if (!out || cap == 0)
		return 0;
	out[0] = '\0';
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, out, cap, &len))
		return 0;
	if (len >= cap) {
		/* Allow exact-cap string only if its trailing byte is NUL. */
		if (len > cap || out[cap - 1] != '\0') {
			out[0] = '\0';
			return 0;
		}
	} else {
		out[len] = '\0';
	}
	return 1;
}

static void memmove_dev(uintptr_t dst, uintptr_t src, uint32_t len)
{
	if (dst == src || len == 0)
		return;
	if (dst < src) {
		for (uint32_t i = 0; i < len; i++)
			wr_u8(dst + i, rd_u8(src + i));
	} else {
		for (uint32_t i = len; i > 0; i--)
			wr_u8(dst + i - 1, rd_u8(src + i - 1));
	}
}

static void write_prop_entry(uintptr_t at, const char *prop_name, const void *val, uint32_t val_len)
{
	uint32_t i = 0;
	while (i < ADT_PROP_NAME_LEN && prop_name[i]) {
		wr_u8(at + i, (uint8_t)prop_name[i]);
		i++;
	}
	while (i < ADT_PROP_NAME_LEN)
		wr_u8(at + i++, 0);
	wr_le32(at + ADT_PROP_NAME_LEN, val_len);
	const uint8_t *src = (const uint8_t *)val;
	for (uint32_t k = 0; k < val_len; k++)
		wr_u8(at + ADT_PROP_HDR_LEN + k, src[k]);
	uint32_t al = align4_u32(val_len);
	for (uint32_t k = val_len; k < al; k++)
		wr_u8(at + ADT_PROP_HDR_LEN + k, 0);
}

int adt_set_chosen_child_prop(uintptr_t adt, uint32_t *adt_size, uint32_t max_size,
			      const char *child_name, const char *prop_name,
			      const void *val, uint32_t val_len)
{
	if (!adt || !adt_size || !prop_name || !prop_name[0] || (!val && val_len))
		return 0;
	/* Ensure prop_name fits in ADT's 32-byte fixed NUL-terminated slot. */
	uint32_t nlen = 0;
	while (nlen < ADT_PROP_NAME_LEN && prop_name[nlen])
		nlen++;
	if (nlen == 0 || nlen >= ADT_PROP_NAME_LEN)
		return 0;

	uint32_t cur_size = *adt_size;
	struct nami_adt_node_loc loc;
	if (!find_chosen_child(adt, cur_size, child_name, &loc))
		return 0;

	uint32_t new_al = align4_u32(val_len);

	/* 1. Check if property already exists in `/chosen/<child_name>`. */
	struct nami_adt_prop_view pv;
	if (nami_adt_find_prop((const uint8_t *)adt, cur_size, &loc, prop_name, &pv)) {
		uint32_t old_end = pv.prop_off + ADT_PROP_HDR_LEN + pv.aligned_len;
		uint32_t new_end = pv.prop_off + ADT_PROP_HDR_LEN + new_al;
		uint32_t tail_len = cur_size - old_end;
		if (new_al > pv.aligned_len) {
			uint32_t grow = new_al - pv.aligned_len;
			if (grow > max_size - cur_size)
				return 0;
			memmove_dev(adt + new_end, adt + old_end, tail_len);
			*adt_size = cur_size + grow;
		} else if (new_al < pv.aligned_len) {
			uint32_t shrink = pv.aligned_len - new_al;
			memmove_dev(adt + new_end, adt + old_end, tail_len);
			*adt_size = cur_size - shrink;
		}
		write_prop_entry(adt + pv.prop_off, prop_name, val, val_len);
		return 1;
	}

	/* 2. Insert new property at the end of `/chosen/<child_name>`'s property list. */
	uint32_t entry_bytes = ADT_PROP_HDR_LEN + new_al;
	if (entry_bytes > max_size - cur_size)
		return 0;
	uint32_t insert_off = loc.props_end;
	uint32_t tail_len = cur_size - insert_off;
	memmove_dev(adt + insert_off + entry_bytes, adt + insert_off, tail_len);
	write_prop_entry(adt + insert_off, prop_name, val, val_len);
	wr_le32(adt + loc.node_off, loc.nprops + 1U);
	*adt_size = cur_size + entry_bytes;
	return 1;
}
