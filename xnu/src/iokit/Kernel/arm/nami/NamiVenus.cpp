/*
 * KMV-01 / SYS-27: IOKit service and IOUserClient for the hardware video codec
 * bridge, dispatching through the vendor-neutral core/nami_video interconnect.
 *
 * Preserves the "SweetVenus" base class (subclass NamiVenus) and the
 * NamiVenusUserClient / SVENUS_SEL_* wire ABI so VideoToolbox plug-ins
 * (SYS-04) stay 100% compatible. When no hardware codec backend is registered
 * in core/nami_video (or kern.sweet_venus_kernel == 0), initWithTask() fails
 * closed with ENODEV so VideoToolbox falls back cleanly to software.
 *
 * Kill safety: if a client process crashes or is SIGKILLed, XNU calls
 * clientClose(), which invokes nami_video_session_close() to wake blocked
 * callers, tear down any owned hardware session, and release retained
 * NamiSurface references before recycling the slot.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <sys/errno.h>

extern "C" {
#include "nami_venus_abi.h"
#include "nami_video.h"
}

/* Thin base class preserved so legacy prebuilt VideoToolbox plug-ins matching "SweetVenus" still match NamiVenus. */
class SweetVenus : public IOService {
	OSDeclareDefaultStructors(SweetVenus);
};
OSDefineMetaClassAndStructors(SweetVenus, IOService);

class NamiVenus : public SweetVenus {
	OSDeclareDefaultStructors(NamiVenus);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NamiVenus, SweetVenus);

bool
NamiVenus::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "NamiVenusUserClient");
	registerService();
	return true;
}

class NamiVenusUserClient : public IOUserClient {
	OSDeclareDefaultStructors(NamiVenusUserClient);
	task_t fTask;
	int    fCid;

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NamiVenusUserClient, IOUserClient);

bool
NamiVenusUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fCid = -1;
	int cid = -1;
	if (nami_video_session_open(&cid) != 0) {
		return false;
	}
	fCid = cid;
	return true;
}

IOReturn
NamiVenusUserClient::clientClose(void)
{
	int cid = __atomic_exchange_n(&fCid, -1, __ATOMIC_ACQ_REL);
	if (cid >= 0) {
		(void)nami_video_session_close(cid);
	}
	terminate();
	return kIOReturnSuccess;
}

static IOReturn
sv_errno_to_ior(int err)
{
	switch (err) {
	case 0:
		return kIOReturnSuccess;
	case ETIMEDOUT:
		return kIOReturnTimeout;
	case ENOSPC:
		return kIOReturnNoSpace;
	case EINVAL:
		return kIOReturnBadArgument;
	case ENOMEM:
		return kIOReturnNoMemory;
	case EBUSY:
		return kIOReturnBusy;
	case EPIPE:
	case ECANCELED:
	case EINTR:
		return kIOReturnAborted;
	case ENODEV:
		return kIOReturnNotReady;
	case EFAULT:
		return kIOReturnVMError;
	case ENOTSUP:
		return kIOReturnUnsupported;
	default:
		return kIOReturnError;
	}
}

static uint32_t
sv_msg_codec_to_nami(uint32_t codec)
{
	switch (codec) {
	case 0u:
		return NAMI_VIDEO_CODEC_DEFAULT;
	case SV_CODEC_H264:
		return NAMI_VIDEO_CODEC_H264;
	case SV_CODEC_HEVC:
		return NAMI_VIDEO_CODEC_HEVC;
	default:
		return NAMI_VIDEO_CODEC_INVALID;
	}
}

static uint32_t
sv_nami_codec_to_msg(uint32_t codec)
{
	switch (codec) {
	case NAMI_VIDEO_CODEC_H264:
		return SV_CODEC_H264;
	case NAMI_VIDEO_CODEC_HEVC:
		return SV_CODEC_HEVC;
	default:
		return 0u;
	}
}

static uint16_t
sv_pkt_kind_to_msg_type(uint32_t kind)
{
	switch (kind) {
	case NAMI_VIDEO_PKT_CONFIG_ACK:
		return SV_MSG_OPEN;
	case NAMI_VIDEO_PKT_ENC_CONFIG_ACK:
		return SV_MSG_ENC_OPEN;
	case NAMI_VIDEO_PKT_DECODED_FRAME:
		return SV_MSG_DECODED;
	case NAMI_VIDEO_PKT_INPUT_DONE:
		return SV_MSG_ENC_INDONE;
	case NAMI_VIDEO_PKT_ENCODED_DATA:
		return SV_MSG_ENC_DATA;
	case NAMI_VIDEO_PKT_EOS_DONE:
		return SV_MSG_EOS_DONE;
	case NAMI_VIDEO_PKT_CLOSED:
		return SV_MSG_CLOSE;
	case NAMI_VIDEO_PKT_OUTPUT_DROPPED:
		return SV_MSG_UNCREDIT;
	case NAMI_VIDEO_PKT_ERROR:
		return SV_MSG_ERROR;
	default:
		return 0;
	}
}

static int
sv_dispatch_send(int cid, const struct sweet_venus_msg *m,
    uint64_t uaddr, uint32_t ulen, uint32_t tmo)
{
	switch (m->type) {
	case SV_MSG_OPEN: {
		struct nami_video_config cfg;
		bzero(&cfg, sizeof(cfg));
		cfg.dir    = NAMI_VIDEO_DIR_DECODE;
		cfg.codec  = sv_msg_codec_to_nami(m->codec);
		cfg.width  = m->width;
		cfg.height = m->height;
		cfg.flags  = m->flags;
		cfg.seq    = m->seq;
		return nami_video_configure(cid, &cfg, tmo);
	}
	case SV_MSG_ENC_OPEN: {
		struct nami_video_config cfg;
		bzero(&cfg, sizeof(cfg));
		cfg.dir    = NAMI_VIDEO_DIR_ENCODE;
		cfg.codec  = sv_msg_codec_to_nami(m->codec);
		cfg.width  = m->width;
		cfg.height = m->height;
		cfg.flags  = m->flags;
		cfg.seq    = m->seq;
		if (ulen > 0) {
			struct sweet_venus_enc_open eo;
			bzero(&eo, sizeof(eo));
			uint32_t n = ulen < sizeof(eo) ? ulen : (uint32_t)sizeof(eo);
			if (copyin((user_addr_t)uaddr, &eo, n) != 0) {
				return EFAULT;
			}
			cfg.has_enc_params = true;
			cfg.enc.fps_q16    = eo.fps_q16;
			cfg.enc.bitrate    = eo.bitrate;
			cfg.enc.qp_i       = eo.qp_i;
			cfg.enc.qp_p       = eo.qp_p;
			cfg.enc.gop        = eo.gop;
			cfg.enc.profile    = eo.profile;
			cfg.enc.level      = eo.level;
			cfg.enc.seqhdr     = eo.seqhdr;
			cfg.enc.full_range = eo.full_range;
			cfg.enc.primaries  = eo.primaries;
			cfg.enc.transfer   = eo.transfer;
			cfg.enc.matrix     = eo.matrix;
			cfg.enc.flags      = eo.flags;
		}
		return nami_video_configure(cid, &cfg, tmo);
	}
	case SV_MSG_ENC_RATE: {
		struct nami_video_rate rate;
		bzero(&rate, sizeof(rate));
		rate.flags       = NAMI_VIDEO_RATE_BITRATE;
		rate.bitrate_bps = m->filled;
		rate.seq         = m->seq;
		return nami_video_set_rate(cid, &rate, tmo);
	}
	case SV_MSG_ENC_QP: {
		struct nami_video_rate rate;
		bzero(&rate, sizeof(rate));
		rate.flags = NAMI_VIDEO_RATE_QP;
		rate.qp_i  = m->crop_x;
		rate.qp_p  = m->crop_y;
		rate.seq   = m->seq;
		return nami_video_set_rate(cid, &rate, tmo);
	}
	case SV_MSG_EOS:
		return nami_video_flush(cid, NAMI_VIDEO_FLUSH_EOS, tmo);
	case SV_MSG_CLOSE:
		return nami_video_flush(cid, NAMI_VIDEO_FLUSH_STOP, tmo);
	case SV_MSG_UNCREDIT:
		return nami_video_flush(cid, NAMI_VIDEO_FLUSH_DROP_OUTPUTS, tmo);
	case SV_MSG_FRAME:
	case SV_MSG_ENC_FRAME:
	case SV_MSG_CREDIT:
	default: {
		struct nami_video_packet pkt;
		bzero(&pkt, sizeof(pkt));
		if (m->type == SV_MSG_FRAME) {
			pkt.kind = NAMI_VIDEO_PKT_BITSTREAM;
		} else if (m->type == SV_MSG_ENC_FRAME) {
			pkt.kind = NAMI_VIDEO_PKT_RAW_FRAME;
		} else if (m->type == SV_MSG_CREDIT) {
			pkt.kind = NAMI_VIDEO_PKT_OUTPUT_BUF;
		} else {
			pkt.kind = NAMI_VIDEO_PKT_UNKNOWN;
		}
		pkt.status       = m->status;
		pkt.pts          = m->pts;
		pkt.flags        = m->flags;
		pkt.codec        = sv_msg_codec_to_nami(m->codec);
		pkt.width        = m->width;
		pkt.height       = m->height;
		pkt.stride       = m->stride;
		pkt.scanlines    = m->scanlines;
		pkt.crop_x       = m->crop_x;
		pkt.crop_y       = m->crop_y;
		pkt.filled       = m->filled;
		pkt.pic_type     = m->pic_type;
		pkt.seq          = m->seq;
		pkt.frames       = m->frames;
		pkt.out_w        = m->fbd_w;
		pkt.out_h        = m->fbd_h;
		pkt.out_x        = m->fbd_x;
		pkt.out_y        = m->fbd_y;
		pkt.copy_us      = m->copy_us;
		pkt.surface_id   = m->surface;
		pkt.data_uaddr   = uaddr;
		pkt.data_len     = ulen;
		pkt.data_is_user = true;
		return nami_video_submit_bitstream(cid, &pkt, tmo);
	}
	}
}

IOReturn
NamiVenusUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	int cid = __atomic_load_n(&fCid, __ATOMIC_ACQUIRE);
	if (cid < 0) {
		return kIOReturnNotOpen;
	}

	switch (selector) {
	case SVENUS_SEL_SEND: {
		if (args->structureInput == NULL ||
		    args->structureInputSize != sizeof(struct sweet_venus_msg)) {
			return kIOReturnBadArgument;
		}
		uint64_t uaddr = (args->scalarInput && args->scalarInputCount >= 1) ? args->scalarInput[0] : 0;
		uint32_t ulen  = (args->scalarInput && args->scalarInputCount >= 2) ? (uint32_t)args->scalarInput[1] : 0;
		uint32_t tmo   = (args->scalarInput && args->scalarInputCount >= 3) ? (uint32_t)args->scalarInput[2] : 2000u;
		const struct sweet_venus_msg *m = (const struct sweet_venus_msg *)args->structureInput;
		if (m->magic != SV_MAGIC || ulen != m->len || ulen > SV_MAX_AU || (ulen > 0 && uaddr == 0)) {
			return kIOReturnBadArgument;
		}
		int err = sv_dispatch_send(cid, m, uaddr, ulen, tmo);
		return sv_errno_to_ior(err);
	}
	case SVENUS_SEL_RECV: {
		if (args->structureOutput == NULL ||
		    args->structureOutputSize < sizeof(struct sweet_venus_msg)) {
			return kIOReturnBadArgument;
		}
		uint64_t uaddr = (args->scalarInput && args->scalarInputCount >= 1) ? args->scalarInput[0] : 0;
		uint32_t ucap  = (args->scalarInput && args->scalarInputCount >= 2) ? (uint32_t)args->scalarInput[1] : 0;
		uint32_t tmo   = (args->scalarInput && args->scalarInputCount >= 3) ? (uint32_t)args->scalarInput[2] : 250u;
		struct nami_video_packet pkt;
		bzero(&pkt, sizeof(pkt));
		pkt.data_uaddr   = uaddr;
		pkt.data_cap     = ucap;
		pkt.data_is_user = true;
		uint32_t needed = 0;
		int err = nami_video_wait_output(cid, &pkt, tmo, &needed);
		if (args->scalarOutput && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = needed;
		}
		if (err == ENOSPC) {
			/* XNU IOUserClient skips scalarOutput copyout on error returns; signal needed size via structureOutputSize=0. */
			args->structureOutputSize = 0;
			return kIOReturnSuccess;
		}
		if (err == 0) {
			struct sweet_venus_msg out;
			bzero(&out, sizeof(out));
			out.magic     = SV_MAGIC;
			out.version   = SV_PROTO_VERSION;
			out.type      = sv_pkt_kind_to_msg_type(pkt.kind);
			out.len       = pkt.data_len;
			out.status    = pkt.status;
			out.pts       = pkt.pts;
			out.flags     = pkt.flags;
			out.codec     = sv_nami_codec_to_msg(pkt.codec);
			out.width     = pkt.width;
			out.height    = pkt.height;
			out.stride    = pkt.stride;
			out.scanlines = pkt.scanlines;
			out.crop_x    = pkt.crop_x;
			out.crop_y    = pkt.crop_y;
			out.filled    = pkt.filled;
			out.pic_type  = pkt.pic_type;
			out.seq       = pkt.seq;
			out.frames    = pkt.frames;
			out.fbd_w     = pkt.out_w;
			out.fbd_h     = pkt.out_h;
			out.fbd_x     = pkt.out_x;
			out.fbd_y     = pkt.out_y;
			out.copy_us   = pkt.copy_us;
			out.surface   = pkt.surface_id;
			memcpy(args->structureOutput, &out, sizeof(out));
			args->structureOutputSize = sizeof(out);
		}
		return sv_errno_to_ior(err);
	}
	case SVENUS_SEL_SHUTDOWN: {
		int err = nami_video_flush(cid, NAMI_VIDEO_FLUSH_ABORT, 0);
		return (err == 0 || err == ENODEV) ? kIOReturnSuccess : sv_errno_to_ior(err);
	}
	case SVENUS_SEL_INFO: {
		if (args->structureOutput == NULL ||
		    args->structureOutputSize < sizeof(struct sweet_venus_info)) {
			return kIOReturnBadArgument;
		}
		struct nami_video_status st;
		bzero(&st, sizeof(st));
		int err = nami_video_query_status(&st);
		if (err != 0) {
			return sv_errno_to_ior(err);
		}
		struct sweet_venus_info info;
		bzero(&info, sizeof(info));
		info.abi_version    = st.abi_version;
		info.kernel_active  = st.driver_active;
		info.hw_up          = st.hw_powered;
		info.pc_down        = st.power_collapsed;
		info.fault          = st.faulted;
		info.sess_state     = st.session_state;
		info.sess_enc       = st.session_is_encode;
		info.sess_hevc      = (st.session_codec == NAMI_VIDEO_CODEC_HEVC) ? 1u : 0u;
		info.clients        = st.active_sessions;
		info.sessions_total = st.sessions_total;
		info.pc_count       = st.power_collapse_count;
		info.frames_total   = st.frames_total;
		info.last_err       = st.last_err;
		info.width          = st.width;
		info.height         = st.height;
		memcpy(args->structureOutput, &info, sizeof(info));
		args->structureOutputSize = sizeof(info);
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

static bool nami_venus_published = false;

static void
nami_venus_publish(void)
{
	if (nami_venus_published || !nami_video_is_registered()) {
		return;
	}
	IOService *res = IOService::getResourceService();
	NamiVenus *s = OSTypeAlloc(NamiVenus);
	if (res == NULL || s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return;
	}
	if (!s->attach(res)) {
		s->release();
		return;
	}
	if (!s->start(res)) {
		s->detach(res);
		s->release();
		return;
	}
	nami_venus_published = true;
	IOLog("NAMI VENUS: NamiVenus IOService published (backend '%s')\n",
	    nami_video_driver_name());
}

#include "nami_startup.h"
NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS + 1u, "venus_iokit", nami_venus_publish);
#endif /* ARM64_BOARD_CONFIG_NAMI */
