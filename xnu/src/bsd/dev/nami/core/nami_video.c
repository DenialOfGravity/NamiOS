/*
 * NamiOS vendor-neutral hardware video codec registry and capability
 * publication (SYS-27).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Contains zero hardware- or vendor-specific codec references.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "nami_sysctl.h"
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_video.h"

struct nami_video_binding {
	const struct nami_video_ops *ops;
	void                        *ctx;
};

#ifdef KERNEL
LCK_GRP_DECLARE(nami_video_lck_grp, "nami_video");
LCK_MTX_DECLARE(nami_video_lck, &nami_video_lck_grp);
#endif

/*
 * Double-buffered registration slots so lock-free acquire loads on the data
 * path always observe a self-consistent (ops, ctx) pair.
 */
static struct nami_video_binding g_video_slots[2];
static uint32_t g_video_slot_gen;
static const struct nami_video_binding *g_video_active;

static inline const struct nami_video_binding *
nami_video_load_active(void)
{
	return __atomic_load_n(&g_video_active, __ATOMIC_ACQUIRE);
}

int
nami_video_register_ops(const struct nami_video_ops *ops, void *ctx)
{
	ops = NAMI_ABI_ADOPT("nami_video_ops", ops, NAMI_VIDEO_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}

	if (ops->name == NULL || ops->name[0] == '\0' ||
	    ops->query_caps == NULL ||
	    ops->session_open == NULL ||
	    ops->session_close == NULL ||
	    ops->configure == NULL ||
	    ops->submit_bitstream == NULL ||
	    ops->wait_output == NULL ||
	    ops->flush == NULL ||
	    ops->set_rate == NULL) {
		return EINVAL;
	}

#ifdef KERNEL
	lck_mtx_lock(&nami_video_lck);
#endif
	uint32_t idx = (g_video_slot_gen++) & 1u;
	g_video_slots[idx].ops = ops;
	g_video_slots[idx].ctx = ctx;
	__atomic_store_n(&g_video_active, &g_video_slots[idx], __ATOMIC_RELEASE);
#ifdef KERNEL
	lck_mtx_unlock(&nami_video_lck);
#endif
	return 0;
}

void
nami_video_unregister_ops(void)
{
#ifdef KERNEL
	lck_mtx_lock(&nami_video_lck);
#endif
	__atomic_store_n(&g_video_active, (const struct nami_video_binding *)NULL,
	    __ATOMIC_RELEASE);
#ifdef KERNEL
	lck_mtx_unlock(&nami_video_lck);
#endif
}

bool
nami_video_is_registered(void)
{
	return nami_video_load_active() != NULL;
}

const char *
nami_video_driver_name(void)
{
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->name == NULL || b->ops->name[0] == '\0') {
		return "none";
	}
	return b->ops->name;
}

int
nami_video_query_caps(struct nami_video_caps *caps_out)
{
	if (caps_out == NULL) {
		return EINVAL;
	}
	memset(caps_out, 0, sizeof(*caps_out));
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->query_caps == NULL) {
		return ENODEV;
	}
	int err = b->ops->query_caps(b->ctx, caps_out);
	if (err != 0) {
		memset(caps_out, 0, sizeof(*caps_out));
		return err;
	}
	if (caps_out->driver_name[0] == '\0' && b->ops->name != NULL) {
		snprintf(caps_out->driver_name, sizeof(caps_out->driver_name), "%s", b->ops->name);
	}
	caps_out->driver_name[NAMI_VIDEO_NAME_MAX - 1] = '\0';
	caps_out->valid = 1;
	return 0;
}

int
nami_video_query_status(struct nami_video_status *status_out)
{
	if (status_out == NULL) {
		return EINVAL;
	}
	memset(status_out, 0, sizeof(*status_out));
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL) {
		return ENODEV;
	}
	if (b->ops->query_status == NULL) {
		return ENOTSUP;
	}
	return b->ops->query_status(b->ctx, status_out);
}

int
nami_video_session_open(int *session_out)
{
	if (session_out != NULL) {
		*session_out = -1;
	}
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->session_open == NULL) {
		return ENODEV;
	}
	if (session_out == NULL) {
		return EINVAL;
	}
	return b->ops->session_open(b->ctx, session_out);
}

int
nami_video_session_close(int session)
{
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->session_close == NULL) {
		return ENODEV;
	}
	if (session < 0) {
		return EINVAL;
	}
	b->ops->session_close(b->ctx, session);
	return 0;
}

int
nami_video_configure(int session, const struct nami_video_config *cfg, uint32_t timeout_ms)
{
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->configure == NULL) {
		return ENODEV;
	}
	if (session < 0 || cfg == NULL) {
		return EINVAL;
	}
	return b->ops->configure(b->ctx, session, cfg, timeout_ms);
}

int
nami_video_submit_bitstream(int session, const struct nami_video_packet *pkt, uint32_t timeout_ms)
{
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->submit_bitstream == NULL) {
		return ENODEV;
	}
	if (session < 0 || pkt == NULL || pkt->data_len > NAMI_VIDEO_MAX_PACKET_BYTES) {
		return EINVAL;
	}
	if (pkt->data_len > 0) {
		if (pkt->data_is_user ? (pkt->data_uaddr == 0) : (pkt->data_kptr == NULL)) {
			return EINVAL;
		}
	}
	return b->ops->submit_bitstream(b->ctx, session, pkt, timeout_ms);
}

int
nami_video_wait_output(int session, struct nami_video_packet *pkt_out,
    uint32_t timeout_ms, uint32_t *needed_len_out)
{
	if (needed_len_out != NULL) {
		*needed_len_out = 0;
	}
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->wait_output == NULL) {
		return ENODEV;
	}
	if (session < 0 || pkt_out == NULL) {
		return EINVAL;
	}
	return b->ops->wait_output(b->ctx, session, pkt_out, timeout_ms, needed_len_out);
}

int
nami_video_flush(int session, uint32_t flags, uint32_t timeout_ms)
{
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->flush == NULL) {
		return ENODEV;
	}
	if (session < 0 || flags == 0 || (flags & ~NAMI_VIDEO_FLUSH_ALL_MASK) != 0) {
		return EINVAL;
	}
	return b->ops->flush(b->ctx, session, flags, timeout_ms);
}

int
nami_video_set_rate(int session, const struct nami_video_rate *rate, uint32_t timeout_ms)
{
	const struct nami_video_binding *b = nami_video_load_active();
	if (b == NULL || b->ops == NULL || b->ops->set_rate == NULL) {
		return ENODEV;
	}
	if (session < 0 || rate == NULL || rate->flags == 0) {
		return EINVAL;
	}
	return b->ops->set_rate(b->ctx, session, rate, timeout_ms);
}

struct nami_video_bitname {
	uint32_t    bit;
	const char *name;
};

static void
nami_video_fmt_mask(uint32_t mask, const struct nami_video_bitname *tbl, size_t n,
    char *buf, size_t len)
{
	if (len == 0) {
		return;
	}
	size_t pos = 0;
	buf[0] = '\0';
	for (size_t i = 0; i < n; i++) {
		if ((mask & tbl[i].bit) == 0) {
			continue;
		}
		int w = snprintf(buf + pos, len - pos, "%s%s",
		    pos > 0 ? "," : "", tbl[i].name);
		if (w <= 0) {
			break;
		}
		if ((size_t)w >= len - pos) {
			pos = len - 1;
			break;
		}
		pos += (size_t)w;
	}
	if (pos == 0) {
		snprintf(buf, len, "none");
	}
}

void
nami_video_caps_format(const struct nami_video_caps *caps, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	if (caps == NULL || caps->valid == 0) {
		snprintf(buf, len, "none");
		return;
	}

	static const struct nami_video_bitname codec_names[] = {
		{ NAMI_VIDEO_CODEC_MASK_H264, "h264" },
		{ NAMI_VIDEO_CODEC_MASK_HEVC, "hevc" },
		{ NAMI_VIDEO_CODEC_MASK_VP8,  "vp8" },
		{ NAMI_VIDEO_CODEC_MASK_VP9,  "vp9" },
		{ NAMI_VIDEO_CODEC_MASK_AV1,  "av1" },
	};
	static const struct nami_video_bitname prof_names[] = {
		{ NAMI_VIDEO_PROF_H264_BASELINE, "h264-base" },
		{ NAMI_VIDEO_PROF_H264_MAIN,     "h264-main" },
		{ NAMI_VIDEO_PROF_H264_HIGH,     "h264-high" },
		{ NAMI_VIDEO_PROF_HEVC_MAIN,     "hevc-main" },
		{ NAMI_VIDEO_PROF_HEVC_MAIN10,   "hevc-main10" },
		{ NAMI_VIDEO_PROF_VP9_0,         "vp9-0" },
		{ NAMI_VIDEO_PROF_VP9_2,         "vp9-2" },
		{ NAMI_VIDEO_PROF_AV1_MAIN,      "av1-main" },
	};
	static const struct nami_video_bitname fmt_names[] = {
		{ NAMI_VIDEO_FMT_NV12,      "nv12" },
		{ NAMI_VIDEO_FMT_P010,      "p010" },
		{ NAMI_VIDEO_FMT_NV12_COMP, "nv12-comp" },
		{ NAMI_VIDEO_FMT_P010_COMP, "p010-comp" },
	};
	static const struct nami_video_bitname cap_names[] = {
		{ NAMI_VIDEO_CAP_DECODE,            "dec" },
		{ NAMI_VIDEO_CAP_ENCODE,            "enc" },
		{ NAMI_VIDEO_CAP_10BIT_DECODE,      "10bit" },
		{ NAMI_VIDEO_CAP_HW_RATE_CTRL,      "hwrc" },
		{ NAMI_VIDEO_CAP_ZERO_COPY_SURFACE, "zc" },
		{ NAMI_VIDEO_CAP_POWER_COLLAPSE,    "pc" },
	};

	char dec_s[48], enc_s[48], prof_s[96], fmt_s[48], fl_s[64];
	nami_video_fmt_mask(caps->dec_codecs, codec_names,
	    sizeof(codec_names) / sizeof(codec_names[0]), dec_s, sizeof(dec_s));
	nami_video_fmt_mask(caps->enc_codecs, codec_names,
	    sizeof(codec_names) / sizeof(codec_names[0]), enc_s, sizeof(enc_s));
	nami_video_fmt_mask(caps->profiles, prof_names,
	    sizeof(prof_names) / sizeof(prof_names[0]), prof_s, sizeof(prof_s));
	nami_video_fmt_mask(caps->pixel_formats, fmt_names,
	    sizeof(fmt_names) / sizeof(fmt_names[0]), fmt_s, sizeof(fmt_s));
	nami_video_fmt_mask(caps->flags, cap_names,
	    sizeof(cap_names) / sizeof(cap_names[0]), fl_s, sizeof(fl_s));

	snprintf(buf, len,
	    "driver=%s dec=%s enc=%s max_dec=%ux%u max_enc=%ux%u profiles=0x%x(%s) fmts=0x%x(%s) flags=0x%x(%s) sessions=%u/%u",
	    caps->driver_name[0] ? caps->driver_name : "unknown",
	    dec_s, enc_s,
	    caps->max_dec_width, caps->max_dec_height,
	    caps->max_enc_width, caps->max_enc_height,
	    caps->profiles, prof_s,
	    caps->pixel_formats, fmt_s,
	    caps->flags, fl_s,
	    caps->max_sessions, caps->max_hw_sessions);
}

#ifdef KERNEL
static int
sysctl_nami_cam_video_caps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_video_caps caps;
	char buf[384];
	if (nami_video_query_caps(&caps) == 0) {
		nami_video_caps_format(&caps, buf, sizeof(buf));
	} else {
		nami_video_caps_format(NULL, buf, sizeof(buf));
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_cam, OID_AUTO, video_caps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_cam_video_caps, "A",
    "SYS-27: vendor-neutral hardware video codec capabilities");
#endif /* KERNEL */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
