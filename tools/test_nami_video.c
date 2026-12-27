/*
 * test_nami_video.c — Standalone host unit test suite for core/nami_video.{c,h} (SYS-27).
 *
 * Verifies:
 *   1. Absent-driver fail-closed ENODEV behavior across every entry point and "none" caps format.
 *   2. Backend registration validation (NULL/incomplete ops rejected with EINVAL, hot-swap,
 *      unregister back to ENODEV).
 *   3. Capability query, default driver_name fallback, error zeroing, and string formatting.
 *   4. Full session lifecycle (open, decode/encode configure, submit_bitstream, wait_output
 *      including ENOSPC resize retry, set_rate, flush flags, query_status, close) and
 *      argument bounds checking.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_video.h"

struct mock_video_state {
	uint32_t magic;
	int      next_session;
	int      open_sessions;
	int      last_closed_session;
	bool     fail_caps;
	bool     leave_caps_name_blank;

	/* Recorded last calls */
	struct nami_video_config last_cfg;
	uint32_t                 last_cfg_tmo;
	struct nami_video_packet last_tx;
	uint8_t                  last_tx_data[64];
	uint32_t                 last_tx_tmo;
	uint32_t                 last_flush_flags;
	uint32_t                 last_flush_tmo;
	struct nami_video_rate   last_rate;
	uint32_t                 last_rate_tmo;

	/* Staged output for wait_output() */
	struct nami_video_packet next_rx;
	uint8_t                  next_rx_data[64];
	uint32_t                 next_rx_len;
	bool                     has_rx;
};

static int
mock_query_caps(void *ctx, struct nami_video_caps *out)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	if (st->fail_caps) {
		return EIO;
	}
	if (!st->leave_caps_name_blank) {
		snprintf(out->driver_name, sizeof(out->driver_name), "mock-vcodec-v2");
	}
	out->dec_codecs      = NAMI_VIDEO_CODEC_MASK_H264 | NAMI_VIDEO_CODEC_MASK_HEVC | NAMI_VIDEO_CODEC_MASK_AV1;
	out->enc_codecs      = NAMI_VIDEO_CODEC_MASK_H264 | NAMI_VIDEO_CODEC_MASK_HEVC;
	out->profiles        = NAMI_VIDEO_PROF_H264_HIGH | NAMI_VIDEO_PROF_HEVC_MAIN10 | NAMI_VIDEO_PROF_AV1_MAIN;
	out->pixel_formats   = NAMI_VIDEO_FMT_NV12 | NAMI_VIDEO_FMT_P010;
	out->flags           = NAMI_VIDEO_CAP_DECODE | NAMI_VIDEO_CAP_ENCODE |
	                       NAMI_VIDEO_CAP_10BIT_DECODE | NAMI_VIDEO_CAP_HW_RATE_CTRL |
	                       NAMI_VIDEO_CAP_ZERO_COPY_SURFACE | NAMI_VIDEO_CAP_POWER_COLLAPSE;
	out->max_dec_width   = 4096;
	out->max_dec_height  = 2304;
	out->max_enc_width   = 3840;
	out->max_enc_height  = 2160;
	out->max_sessions    = 16;
	out->max_hw_sessions = 2;
	return 0;
}

static int
mock_session_open(void *ctx, int *session_out)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	*session_out = st->next_session++;
	st->open_sessions++;
	return 0;
}

static void
mock_session_close(void *ctx, int session)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	st->last_closed_session = session;
	if (st->open_sessions > 0) {
		st->open_sessions--;
	}
}

static int
mock_configure(void *ctx, int session, const struct nami_video_config *cfg, uint32_t timeout_ms)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	(void)session;
	st->last_cfg = *cfg;
	st->last_cfg_tmo = timeout_ms;
	return 0;
}

static int
mock_submit_bitstream(void *ctx, int session, const struct nami_video_packet *pkt, uint32_t timeout_ms)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	(void)session;
	st->last_tx = *pkt;
	st->last_tx_tmo = timeout_ms;
	if (!pkt->data_is_user && pkt->data_kptr != NULL && pkt->data_len > 0) {
		size_t n = pkt->data_len < sizeof(st->last_tx_data) ? pkt->data_len : sizeof(st->last_tx_data);
		memcpy(st->last_tx_data, pkt->data_kptr, n);
	}
	return 0;
}

static int
mock_wait_output(void *ctx, int session, struct nami_video_packet *pkt_out,
    uint32_t timeout_ms, uint32_t *needed_len_out)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	(void)session;
	(void)timeout_ms;
	if (!st->has_rx) {
		return ETIMEDOUT;
	}
	if (st->next_rx_len > pkt_out->data_cap) {
		if (needed_len_out != NULL) {
			*needed_len_out = st->next_rx_len;
		}
		return ENOSPC;
	}
	void *kptr = pkt_out->data_kptr;
	uint32_t cap = pkt_out->data_cap;
	bool is_user = pkt_out->data_is_user;
	*pkt_out = st->next_rx;
	pkt_out->data_kptr = kptr;
	pkt_out->data_cap = cap;
	pkt_out->data_is_user = is_user;
	pkt_out->data_len = st->next_rx_len;
	if (!is_user && kptr != NULL && st->next_rx_len > 0) {
		memcpy(kptr, st->next_rx_data, st->next_rx_len);
	}
	st->has_rx = false;
	return 0;
}

static int
mock_flush(void *ctx, int session, uint32_t flags, uint32_t timeout_ms)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	(void)session;
	st->last_flush_flags = flags;
	st->last_flush_tmo = timeout_ms;
	return 0;
}

static int
mock_set_rate(void *ctx, int session, const struct nami_video_rate *rate, uint32_t timeout_ms)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	(void)session;
	st->last_rate = *rate;
	st->last_rate_tmo = timeout_ms;
	return 0;
}

static int
mock_query_status(void *ctx, struct nami_video_status *out)
{
	struct mock_video_state *st = (struct mock_video_state *)ctx;
	assert(st != NULL && st->magic == 0x56494431u);
	out->abi_version = 1;
	out->driver_active = 1;
	out->hw_powered = 1;
	out->active_sessions = (uint32_t)st->open_sessions;
	out->session_codec = NAMI_VIDEO_CODEC_HEVC;
	out->width = 1920;
	out->height = 1080;
	return 0;
}

static const struct nami_video_ops mock_ops_full = {
	NAMI_OPS_INIT(NAMI_VIDEO_OPS_ABI_VERSION, struct nami_video_ops),
	.name             = "mock-vcodec",
	.query_caps       = mock_query_caps,
	.session_open     = mock_session_open,
	.session_close    = mock_session_close,
	.configure        = mock_configure,
	.submit_bitstream = mock_submit_bitstream,
	.wait_output      = mock_wait_output,
	.flush            = mock_flush,
	.set_rate         = mock_set_rate,
	.query_status     = mock_query_status,
};

static const struct nami_video_ops mock_ops_no_status = {
	NAMI_OPS_INIT(NAMI_VIDEO_OPS_ABI_VERSION, struct nami_video_ops),
	.name             = "mock-nostatus",
	.query_caps       = mock_query_caps,
	.session_open     = mock_session_open,
	.session_close    = mock_session_close,
	.configure        = mock_configure,
	.submit_bitstream = mock_submit_bitstream,
	.wait_output      = mock_wait_output,
	.flush            = mock_flush,
	.set_rate         = mock_set_rate,
	.query_status     = NULL,
};

static void
test_absent_driver_enodev(void)
{
	nami_video_unregister_ops();
	assert(!nami_video_is_registered());
	assert(strcmp(nami_video_driver_name(), "none") == 0);

	struct nami_video_caps caps;
	memset(&caps, 0xaa, sizeof(caps));
	assert(nami_video_query_caps(&caps) == ENODEV);
	assert(caps.valid == 0);
	assert(caps.dec_codecs == 0);

	char buf[128];
	nami_video_caps_format(NULL, buf, sizeof(buf));
	assert(strcmp(buf, "none") == 0);
	nami_video_caps_format(&caps, buf, sizeof(buf));
	assert(strcmp(buf, "none") == 0);

	struct nami_video_status status;
	memset(&status, 0x55, sizeof(status));
	assert(nami_video_query_status(&status) == ENODEV);
	assert(status.driver_active == 0);

	int sid = 42;
	assert(nami_video_session_open(&sid) == ENODEV);
	assert(sid == -1);
	assert(nami_video_session_close(0) == ENODEV);

	struct nami_video_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	assert(nami_video_configure(0, &cfg, 1000) == ENODEV);

	struct nami_video_packet pkt;
	memset(&pkt, 0, sizeof(pkt));
	uint32_t needed = 999;
	assert(nami_video_submit_bitstream(0, &pkt, 1000) == ENODEV);
	assert(nami_video_wait_output(0, &pkt, 1000, &needed) == ENODEV);
	assert(needed == 0);

	assert(nami_video_flush(0, NAMI_VIDEO_FLUSH_EOS, 1000) == ENODEV);

	struct nami_video_rate rate;
	memset(&rate, 0, sizeof(rate));
	rate.flags = NAMI_VIDEO_RATE_BITRATE;
	rate.bitrate_bps = 4000000;
	assert(nami_video_set_rate(0, &rate, 1000) == ENODEV);

	printf("[PASS] absent driver fails closed with ENODEV across all ops\n");
}

static void
test_registration_validation(void)
{
	struct nami_video_ops bad = mock_ops_full;

	bad.name = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);
	assert(!nami_video_is_registered());

	bad = mock_ops_full;
	bad.name = "";
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.query_caps = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.session_open = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.session_close = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.configure = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.submit_bitstream = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.wait_output = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.flush = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);

	bad = mock_ops_full;
	bad.set_rate = NULL;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);
	assert(!nami_video_is_registered());

	/* Optional query_status == NULL is allowed and returns ENOTSUP */
	struct mock_video_state st;
	memset(&st, 0, sizeof(st));
	st.magic = 0x56494431u;
	assert(nami_video_register_ops(&mock_ops_no_status, &st) == 0);
	assert(nami_video_is_registered());
	assert(strcmp(nami_video_driver_name(), "mock-nostatus") == 0);

	struct nami_video_status status;
	assert(nami_video_query_status(&status) == ENOTSUP);

	/* Hot-swap to full backend (exercises double-buffered slot swap) */
	assert(nami_video_register_ops(&mock_ops_full, &st) == 0);
	assert(strcmp(nami_video_driver_name(), "mock-vcodec") == 0);
	assert(nami_video_query_status(&status) == 0);
	assert(status.driver_active == 1);

	/* Unregister restores ENODEV */
	nami_video_unregister_ops();
	assert(!nami_video_is_registered());
	assert(nami_video_query_status(&status) == ENODEV);

	printf("[PASS] registration validation, hot-swap, and unregister\n");
}

static void
test_caps_query_and_format(void)
{
	struct mock_video_state st;
	memset(&st, 0, sizeof(st));
	st.magic = 0x56494431u;

	assert(nami_video_register_ops(&mock_ops_full, &st) == 0);
	assert(nami_video_query_caps(NULL) == EINVAL);

	struct nami_video_caps caps;
	assert(nami_video_query_caps(&caps) == 0);
	assert(caps.valid == 1);
	assert(strcmp(caps.driver_name, "mock-vcodec-v2") == 0);
	assert((caps.dec_codecs & NAMI_VIDEO_CODEC_MASK_H264) != 0);
	assert((caps.dec_codecs & NAMI_VIDEO_CODEC_MASK_HEVC) != 0);
	assert((caps.dec_codecs & NAMI_VIDEO_CODEC_MASK_AV1) != 0);
	assert(caps.max_dec_width == 4096 && caps.max_dec_height == 2304);
	assert(caps.max_enc_width == 3840 && caps.max_enc_height == 2160);
	assert(caps.max_sessions == 16 && caps.max_hw_sessions == 2);

	char buf[384];
	nami_video_caps_format(&caps, buf, sizeof(buf));
	assert(strstr(buf, "driver=mock-vcodec-v2") != NULL);
	assert(strstr(buf, "dec=h264,hevc,av1") != NULL);
	assert(strstr(buf, "enc=h264,hevc") != NULL);
	assert(strstr(buf, "max_dec=4096x2304") != NULL);
	assert(strstr(buf, "max_enc=3840x2160") != NULL);
	assert(strstr(buf, "hevc-main10") != NULL);
	assert(strstr(buf, "nv12,p010") != NULL);
	assert(strstr(buf, "sessions=16/2") != NULL);

	/* Default driver_name fallback when backend leaves driver_name blank */
	st.leave_caps_name_blank = true;
	assert(nami_video_query_caps(&caps) == 0);
	assert(strcmp(caps.driver_name, "mock-vcodec") == 0);

	/* Backend query_caps error zeros output */
	st.fail_caps = true;
	assert(nami_video_query_caps(&caps) == EIO);
	assert(caps.valid == 0);
	assert(caps.dec_codecs == 0);

	/* Small buffer truncation safety */
	st.fail_caps = false;
	assert(nami_video_query_caps(&caps) == 0);
	char tiny[12];
	nami_video_caps_format(&caps, tiny, sizeof(tiny));
	assert(tiny[sizeof(tiny) - 1] == '\0');
	assert(strncmp(tiny, "driver=mock", 11) == 0);

	nami_video_unregister_ops();
	printf("[PASS] capability query, fallback name, error zeroing, and formatting\n");
}

static void
test_session_lifecycle_and_validation(void)
{
	struct mock_video_state st;
	memset(&st, 0, sizeof(st));
	st.magic = 0x56494431u;
	st.next_session = 7;

	assert(nami_video_register_ops(&mock_ops_full, &st) == 0);

	/* Open */
	assert(nami_video_session_open(NULL) == EINVAL);
	int sid = -1;
	assert(nami_video_session_open(&sid) == 0);
	assert(sid == 7);
	assert(st.open_sessions == 1);

	/* Configure encode session */
	struct nami_video_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.dir = NAMI_VIDEO_DIR_ENCODE;
	cfg.codec = NAMI_VIDEO_CODEC_HEVC;
	cfg.width = 1920;
	cfg.height = 1080;
	cfg.has_enc_params = true;
	cfg.enc.fps_q16 = 60u << 16;
	cfg.enc.bitrate = 12000000u;
	assert(nami_video_configure(-1, &cfg, 500) == EINVAL);
	assert(nami_video_configure(sid, NULL, 500) == EINVAL);
	assert(nami_video_configure(sid, &cfg, 1500) == 0);
	assert(st.last_cfg.dir == NAMI_VIDEO_DIR_ENCODE);
	assert(st.last_cfg.codec == NAMI_VIDEO_CODEC_HEVC);
	assert(st.last_cfg.enc.bitrate == 12000000u);
	assert(st.last_cfg_tmo == 1500);

	/* Submit bitstream + bounds checks */
	uint8_t au[8] = { 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1f };
	struct nami_video_packet tx;
	memset(&tx, 0, sizeof(tx));
	tx.kind = NAMI_VIDEO_PKT_BITSTREAM;
	tx.pts = 123456;
	tx.seq = 3;
	tx.data_kptr = au;
	tx.data_len = sizeof(au);
	tx.data_is_user = false;
	assert(nami_video_submit_bitstream(-1, &tx, 500) == EINVAL);
	assert(nami_video_submit_bitstream(sid, NULL, 500) == EINVAL);
	assert(nami_video_submit_bitstream(sid, &tx, 2000) == 0);
	assert(memcmp(st.last_tx_data, au, sizeof(au)) == 0);
	assert(st.last_tx.pts == 123456 && st.last_tx_tmo == 2000);

	/* Invalid packet payload args */
	struct nami_video_packet bad_tx = tx;
	bad_tx.data_kptr = NULL;
	assert(nami_video_submit_bitstream(sid, &bad_tx, 500) == EINVAL);
	bad_tx = tx;
	bad_tx.data_is_user = true;
	bad_tx.data_uaddr = 0;
	assert(nami_video_submit_bitstream(sid, &bad_tx, 500) == EINVAL);
	bad_tx = tx;
	bad_tx.data_len = NAMI_VIDEO_MAX_PACKET_BYTES + 1u;
	assert(nami_video_submit_bitstream(sid, &bad_tx, 500) == EINVAL);

	/* Wait output: empty -> ETIMEDOUT, undersized -> ENOSPC + needed, retry -> success */
	struct nami_video_packet rx;
	memset(&rx, 0, sizeof(rx));
	uint32_t needed = 0;
	assert(nami_video_wait_output(-1, &rx, 100, &needed) == EINVAL);
	assert(nami_video_wait_output(sid, NULL, 100, &needed) == EINVAL);
	assert(nami_video_wait_output(sid, &rx, 100, &needed) == ETIMEDOUT);

	const uint8_t payload[] = { 0xde, 0xad, 0xbe, 0xef, 0x11, 0x22 };
	memset(&st.next_rx, 0, sizeof(st.next_rx));
	st.next_rx.kind = NAMI_VIDEO_PKT_ENCODED_DATA;
	st.next_rx.pts = 123456;
	st.next_rx.seq = 3;
	st.next_rx.surface_id = 42;
	memcpy(st.next_rx_data, payload, sizeof(payload));
	st.next_rx_len = sizeof(payload);
	st.has_rx = true;

	uint8_t small_buf[2];
	rx.data_kptr = small_buf;
	rx.data_cap = sizeof(small_buf);
	rx.data_is_user = false;
	assert(nami_video_wait_output(sid, &rx, 250, &needed) == ENOSPC);
	assert(needed == sizeof(payload));

	uint8_t full_buf[16];
	memset(full_buf, 0, sizeof(full_buf));
	rx.data_kptr = full_buf;
	rx.data_cap = sizeof(full_buf);
	assert(nami_video_wait_output(sid, &rx, 250, &needed) == 0);
	assert(rx.kind == NAMI_VIDEO_PKT_ENCODED_DATA);
	assert(rx.data_len == sizeof(payload));
	assert(rx.surface_id == 42);
	assert(memcmp(full_buf, payload, sizeof(payload)) == 0);

	/* Rate control */
	struct nami_video_rate rate;
	memset(&rate, 0, sizeof(rate));
	assert(nami_video_set_rate(sid, &rate, 500) == EINVAL);
	rate.flags = NAMI_VIDEO_RATE_BITRATE | NAMI_VIDEO_RATE_QP;
	rate.bitrate_bps = 8000000u;
	rate.qp_i = 24;
	rate.qp_p = 26;
	assert(nami_video_set_rate(-1, &rate, 500) == EINVAL);
	assert(nami_video_set_rate(sid, &rate, 750) == 0);
	assert(st.last_rate.bitrate_bps == 8000000u && st.last_rate.qp_i == 24 && st.last_rate_tmo == 750);

	/* Flush */
	assert(nami_video_flush(sid, 0, 500) == EINVAL);
	assert(nami_video_flush(sid, 0x8000u, 500) == EINVAL);
	assert(nami_video_flush(-1, NAMI_VIDEO_FLUSH_EOS, 500) == EINVAL);
	assert(nami_video_flush(sid, NAMI_VIDEO_FLUSH_EOS | NAMI_VIDEO_FLUSH_DROP_OUTPUTS, 1200) == 0);
	assert(st.last_flush_flags == (NAMI_VIDEO_FLUSH_EOS | NAMI_VIDEO_FLUSH_DROP_OUTPUTS));
	assert(st.last_flush_tmo == 1200);

	/* Query status */
	struct nami_video_status status;
	assert(nami_video_query_status(NULL) == EINVAL);
	assert(nami_video_query_status(&status) == 0);
	assert(status.active_sessions == 1 && status.width == 1920 && status.height == 1080);

	/* Close */
	assert(nami_video_session_close(-1) == EINVAL);
	assert(nami_video_session_close(sid) == 0);
	assert(st.last_closed_session == 7);
	assert(st.open_sessions == 0);

	nami_video_unregister_ops();
	printf("[PASS] full session lifecycle and parameter validation\n");
}

int
main(void)
{
	test_absent_driver_enodev();
	test_registration_validation();
	test_caps_query_and_format();
	test_session_lifecycle_and_validation();
	printf("ALL test_nami_video TESTS PASSED\n");
	return 0;
}
