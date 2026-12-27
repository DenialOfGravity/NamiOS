/*
 * NamiOS audio & voice route hooks registered by platform audio drivers
 * (qcom/sweet_sound.c, qcom/sweet_voice.c) into core/sweet_audio.c (SYS-12 step 5).
 */
#ifndef _NAMI_AUDIO_H_
#define _NAMI_AUDIO_H_

#include <stdbool.h>

void nami_audio_register_speaker_io(void (*fn)(bool active));
void nami_audio_register_voice_route(int (*fn)(int route));

#endif /* _NAMI_AUDIO_H_ */
