/*
 * NamiOS audio & voice route hooks registered by platform audio drivers
 * (qcom/sweet_sound.c, qcom/sweet_voice.c) into core/sweet_audio.c (SYS-12 step 5).
 */
#ifndef _NAMI_AUDIO_H_
#define _NAMI_AUDIO_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nami_mic_ops {
	void     (*start)(void);
	void     (*stop)(void);
	uint32_t (*read)(int16_t *out, uint32_t frames);
};

void     nami_audio_register_speaker_io(void (*fn)(bool active));
void     nami_audio_register_voice_route(int (*fn)(int route));
void     nami_audio_register_mic(const struct nami_mic_ops *ops);
void     nami_mic_kernel_start(void);
void     nami_mic_kernel_stop(void);
uint32_t nami_mic_kernel_read(int16_t *out, uint32_t frames);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_AUDIO_H_ */
