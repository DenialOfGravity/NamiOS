/*
 * NamiOS vendor-neutral hardware video codec interconnect (SYS-27).
 *
 * Decouples iOS VideoToolbox / IOKit codec frontends from SoC-specific
 * hardware video decoder/encoder drivers. Any hardware codec backend
 * registers its struct nami_video_ops once at startup via
 * nami_video_register_ops().
 *
 * When no hardware video codec driver is registered, every entry point
 * fails closed with ENODEV and the `nami.cam.video_caps` sysctl reports
 * "none", allowing iOS VideoToolbox to fall back cleanly to software
 * decoding/encoding without crashing.
 */
#ifndef _NAMI_VIDEO_H_
#define _NAMI_VIDEO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_VIDEO_NAME_MAX           64u
#define NAMI_VIDEO_MAX_PACKET_BYTES   (8u << 20)

/* Codec identifiers used for session configuration and packet metadata. */
enum nami_video_codec {
	NAMI_VIDEO_CODEC_DEFAULT = 0,          /* backend default (typically H.264) */
	NAMI_VIDEO_CODEC_H264    = 1,
	NAMI_VIDEO_CODEC_HEVC    = 2,
	NAMI_VIDEO_CODEC_VP8     = 3,
	NAMI_VIDEO_CODEC_VP9     = 4,
	NAMI_VIDEO_CODEC_AV1     = 5,
	NAMI_VIDEO_CODEC_INVALID = 0x7fffffff, /* unrecognized codec selector */
};

/* Supported codec bitmasks advertised in struct nami_video_caps. */
#define NAMI_VIDEO_CODEC_MASK_H264    (1u << 0)
#define NAMI_VIDEO_CODEC_MASK_HEVC    (1u << 1)
#define NAMI_VIDEO_CODEC_MASK_VP8     (1u << 2)
#define NAMI_VIDEO_CODEC_MASK_VP9     (1u << 3)
#define NAMI_VIDEO_CODEC_MASK_AV1     (1u << 4)

/* Supported profile bitmasks advertised in struct nami_video_caps. */
#define NAMI_VIDEO_PROF_H264_BASELINE (1u << 0)
#define NAMI_VIDEO_PROF_H264_MAIN     (1u << 1)
#define NAMI_VIDEO_PROF_H264_HIGH     (1u << 2)
#define NAMI_VIDEO_PROF_HEVC_MAIN     (1u << 3)
#define NAMI_VIDEO_PROF_HEVC_MAIN10   (1u << 4)
#define NAMI_VIDEO_PROF_VP9_0         (1u << 5)
#define NAMI_VIDEO_PROF_VP9_2         (1u << 6)
#define NAMI_VIDEO_PROF_AV1_MAIN      (1u << 7)

/* Supported pixel formats advertised in struct nami_video_caps. */
#define NAMI_VIDEO_FMT_NV12           (1u << 0)  /* 8-bit 4:2:0 semi-planar */
#define NAMI_VIDEO_FMT_P010           (1u << 1)  /* 10-bit 4:2:0 semi-planar MSB-aligned */
#define NAMI_VIDEO_FMT_NV12_COMP      (1u << 2)  /* compressed 8-bit 4:2:0 */
#define NAMI_VIDEO_FMT_P010_COMP      (1u << 3)  /* compressed 10-bit 4:2:0 */

/* Backend hardware feature flags advertised in struct nami_video_caps. */
#define NAMI_VIDEO_CAP_DECODE            (1u << 0)
#define NAMI_VIDEO_CAP_ENCODE            (1u << 1)
#define NAMI_VIDEO_CAP_10BIT_DECODE      (1u << 2)
#define NAMI_VIDEO_CAP_HW_RATE_CTRL      (1u << 3)
#define NAMI_VIDEO_CAP_ZERO_COPY_SURFACE (1u << 4)
#define NAMI_VIDEO_CAP_POWER_COLLAPSE    (1u << 5)

struct nami_video_caps {
	uint32_t valid;                            /* non-zero once populated by an active backend */
	char     driver_name[NAMI_VIDEO_NAME_MAX]; /* human-readable backend driver name */
	uint32_t dec_codecs;                       /* NAMI_VIDEO_CODEC_MASK_* */
	uint32_t enc_codecs;                       /* NAMI_VIDEO_CODEC_MASK_* */
	uint32_t profiles;                         /* NAMI_VIDEO_PROF_* */
	uint32_t pixel_formats;                    /* NAMI_VIDEO_FMT_* */
	uint32_t flags;                            /* NAMI_VIDEO_CAP_* */
	uint32_t max_dec_width;
	uint32_t max_dec_height;
	uint32_t max_enc_width;
	uint32_t max_enc_height;
	uint32_t max_sessions;                     /* max open client session handles */
	uint32_t max_hw_sessions;                  /* max concurrent active hardware sessions */
};

/* Session direction for nami_video_configure(). */
enum nami_video_dir {
	NAMI_VIDEO_DIR_DECODE = 0,
	NAMI_VIDEO_DIR_ENCODE = 1,
};

struct nami_video_enc_params {
	uint32_t fps_q16;
	uint32_t bitrate;
	uint32_t qp_i;
	uint32_t qp_p;
	int32_t  gop;
	int32_t  profile;
	int32_t  level;
	int32_t  seqhdr;
	int32_t  full_range;
	int32_t  primaries;
	int32_t  transfer;
	int32_t  matrix;
	uint32_t flags;
	uint32_t rsvd[3];
};

struct nami_video_config {
	uint32_t dir;            /* enum nami_video_dir */
	uint32_t codec;          /* enum nami_video_codec */
	uint32_t width;
	uint32_t height;
	uint32_t flags;
	uint32_t seq;
	bool     has_enc_params;
	struct nami_video_enc_params enc;
};

/* Packet kinds exchanged through submit_bitstream() and wait_output(). */
enum nami_video_pkt_kind {
	NAMI_VIDEO_PKT_UNKNOWN        = 0,
	NAMI_VIDEO_PKT_BITSTREAM      = 1,  /* compressed access unit submitted for decode */
	NAMI_VIDEO_PKT_RAW_FRAME      = 2,  /* raw surface/frame submitted for encode */
	NAMI_VIDEO_PKT_OUTPUT_BUF     = 3,  /* output surface credit supplied to decoder */
	NAMI_VIDEO_PKT_CONFIG_ACK     = 4,  /* decode configure acknowledgement */
	NAMI_VIDEO_PKT_ENC_CONFIG_ACK = 5,  /* encode configure acknowledgement */
	NAMI_VIDEO_PKT_DECODED_FRAME  = 6,  /* decoded picture ready */
	NAMI_VIDEO_PKT_INPUT_DONE     = 7,  /* encode input surface consumed */
	NAMI_VIDEO_PKT_ENCODED_DATA   = 8,  /* encoded bitstream output ready */
	NAMI_VIDEO_PKT_EOS_DONE       = 9,  /* end-of-stream drain complete */
	NAMI_VIDEO_PKT_CLOSED         = 10, /* active codec stream closed */
	NAMI_VIDEO_PKT_OUTPUT_DROPPED = 11, /* output surface credits returned/dropped */
	NAMI_VIDEO_PKT_ERROR          = 12, /* asynchronous session error */
};

struct nami_video_packet {
	uint32_t kind;          /* enum nami_video_pkt_kind */
	int32_t  status;
	uint64_t pts;
	uint32_t flags;
	uint32_t codec;         /* enum nami_video_codec */
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t scanlines;
	uint32_t crop_x;
	uint32_t crop_y;
	uint32_t filled;
	uint32_t pic_type;
	uint32_t seq;
	uint32_t frames;
	uint32_t out_w;
	uint32_t out_h;
	uint32_t out_x;
	uint32_t out_y;
	uint32_t copy_us;
	uint32_t surface_id;
	/*
	 * Optional payload buffer: user virtual address when data_is_user is
	 * true, or kernel/host pointer when data_is_user is false.
	 */
	uint64_t data_uaddr;
	void    *data_kptr;
	uint32_t data_len;      /* input length (submit) or returned length (wait_output) */
	uint32_t data_cap;      /* output buffer capacity (wait_output) */
	bool     data_is_user;
};

/* Flush / lifecycle control flags for nami_video_flush(). */
#define NAMI_VIDEO_FLUSH_EOS          (1u << 0)  /* send end-of-stream / drain pipeline */
#define NAMI_VIDEO_FLUSH_ABORT        (1u << 1)  /* wake blocked callers & abort pending I/O */
#define NAMI_VIDEO_FLUSH_STOP         (1u << 2)  /* close active codec stream, keep handle */
#define NAMI_VIDEO_FLUSH_DROP_OUTPUTS (1u << 3)  /* return/drop queued output buffers */
#define NAMI_VIDEO_FLUSH_ALL_MASK     (NAMI_VIDEO_FLUSH_EOS | NAMI_VIDEO_FLUSH_ABORT | \
                                       NAMI_VIDEO_FLUSH_STOP | NAMI_VIDEO_FLUSH_DROP_OUTPUTS)

/* Dynamic rate/quantizer control flags for nami_video_set_rate(). */
#define NAMI_VIDEO_RATE_BITRATE       (1u << 0)  /* update target bitrate_bps */
#define NAMI_VIDEO_RATE_QP            (1u << 1)  /* update manual I/P quantizers */
#define NAMI_VIDEO_RATE_FPS           (1u << 2)  /* update frame rate (Q16.16) */

struct nami_video_rate {
	uint32_t flags;         /* NAMI_VIDEO_RATE_* bitmask */
	uint32_t bitrate_bps;
	uint32_t qp_i;
	uint32_t qp_p;
	uint32_t fps_q16;
	uint32_t seq;
};

/* Live codec backend status snapshot returned by nami_video_query_status(). */
struct nami_video_status {
	uint32_t abi_version;
	uint32_t driver_active;
	uint32_t hw_powered;
	uint32_t power_collapsed;
	uint32_t faulted;
	uint32_t session_state;
	uint32_t session_is_encode;
	uint32_t session_codec;       /* enum nami_video_codec */
	uint32_t active_sessions;
	uint32_t sessions_total;
	uint32_t power_collapse_count;
	uint32_t frames_total;
	int32_t  last_err;
	uint32_t width;
	uint32_t height;
};

#define NAMI_VIDEO_OPS_ABI_VERSION 1u

/*
 * Vendor-neutral hardware video codec backend operations table.
 * All callbacks except query_status are required when registering.
 */
struct nami_video_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int  (*query_caps)(void *ctx, struct nami_video_caps *caps_out);
	int  (*session_open)(void *ctx, int *session_out);
	void (*session_close)(void *ctx, int session);
	int  (*configure)(void *ctx, int session, const struct nami_video_config *cfg,
	    uint32_t timeout_ms);
	int  (*submit_bitstream)(void *ctx, int session, const struct nami_video_packet *pkt,
	    uint32_t timeout_ms);
	int  (*wait_output)(void *ctx, int session, struct nami_video_packet *pkt_out,
	    uint32_t timeout_ms, uint32_t *needed_len_out);
	int  (*flush)(void *ctx, int session, uint32_t flags, uint32_t timeout_ms);
	int  (*set_rate)(void *ctx, int session, const struct nami_video_rate *rate,
	    uint32_t timeout_ms);
	int  (*query_status)(void *ctx, struct nami_video_status *status_out);
};

/* Backend registration */
int         nami_video_register_ops(const struct nami_video_ops *ops, void *ctx);
void        nami_video_unregister_ops(void);
bool        nami_video_is_registered(void);
const char *nami_video_driver_name(void);

/* Capability & status queries */
int         nami_video_query_caps(struct nami_video_caps *caps_out);
void        nami_video_caps_format(const struct nami_video_caps *caps, char *buf, size_t len);
int         nami_video_query_status(struct nami_video_status *status_out);

/* Session lifecycle & codec operations (return ENODEV when no driver is registered) */
int         nami_video_session_open(int *session_out);
int         nami_video_session_close(int session);
int         nami_video_configure(int session, const struct nami_video_config *cfg,
                uint32_t timeout_ms);
int         nami_video_submit_bitstream(int session, const struct nami_video_packet *pkt,
                uint32_t timeout_ms);
int         nami_video_wait_output(int session, struct nami_video_packet *pkt_out,
                uint32_t timeout_ms, uint32_t *needed_len_out);
int         nami_video_flush(int session, uint32_t flags, uint32_t timeout_ms);
int         nami_video_set_rate(int session, const struct nami_video_rate *rate,
                uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_VIDEO_H_ */
