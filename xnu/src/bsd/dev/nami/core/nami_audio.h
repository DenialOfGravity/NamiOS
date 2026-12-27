/*
 * NamiOS audio & voice route hooks registered by platform audio drivers
 * (qcom/sweet_sound.c, qcom/sweet_voice.c) into core/sweet_audio.c (SYS-12 step 5).
 */
#ifndef _NAMI_AUDIO_H_
#define _NAMI_AUDIO_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_MIC_OPS_ABI_VERSION       1u
#define NAMI_MIC_CODEC_OPS_ABI_VERSION 1u

struct nami_mic_ops {
	NAMI_ABI_HEADER;
	void     (*start)(void);
	void     (*stop)(void);
	uint32_t (*read)(int16_t *out, uint32_t frames);
};

/* External microphone codec ops (e.g. periph/nami_rt5514.c -> qcom/sweet_mic.c via core; SYS-15). */
struct nami_mic_codec_ops {
	NAMI_ABI_HEADER;
	const char *name;
	bool        (*init)(uint32_t initial_gain);
	bool        (*power_on)(void);
	void        (*power_off)(void);
	bool        (*set_gain)(uint32_t gain);
	const char *(*variant)(void);
};

void     nami_audio_register_speaker_io(void (*fn)(bool active));
void     nami_audio_register_voice_route(int (*fn)(int route));
int      nami_audio_register_mic(const struct nami_mic_ops *ops);
int      nami_audio_register_mic_codec(const struct nami_mic_codec_ops *ops);
const struct nami_mic_codec_ops *nami_audio_mic_codec(void);
void     nami_mic_kernel_start(void);
void     nami_mic_kernel_stop(void);
uint32_t nami_mic_kernel_read(int16_t *out, uint32_t frames);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_AUDIO_H_ */
