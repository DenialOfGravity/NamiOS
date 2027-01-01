/*
 * nami_qcom_audio_cfg.h — Qualcomm Q6 AFE TDM & SPMI mic-codec board profile parser (SYS-68).
 *
 * Moved out of pexpert/arm64/nami_board.h into qcom/ so pexpert stays vendor-neutral
 * and exposes only the opaque `/chosen/nami-board` property `"audio-cfg"` via
 * `nami_board_prop_data()` (plus `"audio-mic-codec"` via `nami_board_prop_str()`).
 *
 * Pure C in the top half so host unit tests can include and validate `NAU1` blobs directly.
 */
#ifndef _NAMI_QCOM_AUDIO_CFG_H_
#define _NAMI_QCOM_AUDIO_CFG_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_QCOM_AUDIO_PIN_NONE      0u
#define NAMI_QCOM_AUDIO_PIN_LPI       1u
#define NAMI_QCOM_AUDIO_PIN_APPS      2u
#define NAMI_QCOM_AUDIO_MAX_SLOTS_OFF 8u
#define NAMI_QCOM_AUDIO_MAX_PINS      8u
#define NAMI_QCOM_AUDIO_CFG_MAGIC     0x4e415531u /* "NAU1" */
#define NAMI_QCOM_AUDIO_PORT_WORDS    25u
#define NAMI_QCOM_AUDIO_CFG_WORDS     (1u + 2u * NAMI_QCOM_AUDIO_PORT_WORDS + 4u)
#define NAMI_QCOM_AUDIO_CFG_BYTES     (NAMI_QCOM_AUDIO_CFG_WORDS * sizeof(uint32_t))

struct nami_qcom_audio_port_cfg {
	uint16_t port_id;
	uint16_t group_id;
	uint32_t group_enable;
	uint32_t group_slot_mask;
	uint32_t clk_id;
	uint32_t rate;
	uint16_t channels;
	uint16_t bits;
	uint16_t slots;
	uint16_t slot_bits;
	uint32_t slot_mask;
	uint16_t slot_offsets[NAMI_QCOM_AUDIO_MAX_SLOTS_OFF];
	uint8_t  pin_bus;
	uint8_t  pin_first;
	uint8_t  pin_count;
	uint8_t  pin_func;
	uint8_t  pin_drive;
	uint8_t  pin_pull;
	uint16_t reserved;
};

struct nami_qcom_audio_cfg {
	struct nami_qcom_audio_port_cfg rx;
	struct nami_qcom_audio_port_cfg tx;
	uint32_t mic_codec_addr;
	uint32_t mic_codec_reset_pin;
	uint32_t mic_codec_ldo_sid;
	uint32_t mic_codec_ldo_periph;
	char     mic_codec[32];
};

static inline bool
nami_qcom_audio_cfg_parse(const void *blob, size_t blob_len, const char *mic_codec,
    struct nami_qcom_audio_cfg *out)
{
	uint32_t w[NAMI_QCOM_AUDIO_CFG_WORDS];

	if (blob == NULL || blob_len != sizeof(w) || out == NULL) {
		return false;
	}
	__builtin_memcpy(w, blob, sizeof(w));
	if (w[0] != NAMI_QCOM_AUDIO_CFG_MAGIC) {
		return false;
	}
	__builtin_memset(out, 0, sizeof(*out));
	struct nami_qcom_audio_port_cfg *ports[2] = { &out->rx, &out->tx };
	for (unsigned p = 0; p < 2u; p++) {
		const uint32_t *pw = &w[1u + p * NAMI_QCOM_AUDIO_PORT_WORDS];
		ports[p]->port_id         = (uint16_t)pw[0];
		ports[p]->group_id        = (uint16_t)pw[1];
		ports[p]->group_enable    = pw[2];
		ports[p]->group_slot_mask = pw[3];
		ports[p]->clk_id          = pw[4];
		ports[p]->rate            = pw[5];
		ports[p]->channels        = (uint16_t)pw[6];
		ports[p]->bits            = (uint16_t)pw[7];
		ports[p]->slots           = (uint16_t)pw[8];
		ports[p]->slot_bits       = (uint16_t)pw[9];
		ports[p]->slot_mask       = pw[10];
		ports[p]->pin_bus         = (uint8_t)pw[11];
		ports[p]->pin_first       = (uint8_t)pw[12];
		ports[p]->pin_count       = (uint8_t)pw[13];
		ports[p]->pin_func        = (uint8_t)pw[14];
		ports[p]->pin_drive       = (uint8_t)pw[15];
		ports[p]->pin_pull        = (uint8_t)pw[16];
		for (unsigned k = 0; k < NAMI_QCOM_AUDIO_MAX_SLOTS_OFF; k++) {
			ports[p]->slot_offsets[k] = (uint16_t)pw[17u + k];
		}
	}
	const uint32_t *mw = &w[1u + 2u * NAMI_QCOM_AUDIO_PORT_WORDS];
	out->mic_codec_addr       = mw[0];
	out->mic_codec_reset_pin  = mw[1];
	out->mic_codec_ldo_sid    = mw[2];
	out->mic_codec_ldo_periph = mw[3];
	if (mic_codec != NULL) {
		size_t i = 0;
		while (i + 1u < sizeof(out->mic_codec) && mic_codec[i] != '\0') {
			out->mic_codec[i] = mic_codec[i];
			i++;
		}
		out->mic_codec[i] = '\0';
	}
	return true;
}

#ifdef KERNEL
#include <pexpert/arm64/nami_board.h>

static inline bool
nami_qcom_audio_cfg_load(struct nami_qcom_audio_cfg *out)
{
	uint32_t raw[NAMI_QCOM_AUDIO_CFG_WORDS];
	size_t raw_len = 0;
	char codec[32];

	if (!nami_board_prop_data("audio-cfg", raw, sizeof(raw), &raw_len) ||
	    raw_len != sizeof(raw)) {
		return false;
	}
	codec[0] = '\0';
	(void)nami_board_prop_str("audio-mic-codec", codec, sizeof(codec));
	return nami_qcom_audio_cfg_parse(raw, raw_len, codec, out);
}
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_QCOM_AUDIO_CFG_H_ */
