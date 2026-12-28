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
#define NAMI_AMP_OPS_ABI_VERSION       1u
#define NAMI_VOICE_PATH_OPS_ABI_VERSION  1u
#define NAMI_VOICE_MODEM_OPS_ABI_VERSION 1u

/*
 * Voice calls (SYS-62): the audio driver owns the path between the modem's call and the phone's speaker and
 * microphone, the modem driver owns the call. Each tells the other through these, so neither links to the other.
 */
struct nami_voice_path_ops {            /* registered by the audio driver, called by the modem driver */
	NAMI_ABI_HEADER;
	/* A call came up (1 earpiece, 2 speaker) or the last one ended (0): start or stop the voice path. */
	int      (*auto_route)(int target, const char *why);
	uint32_t (*proxy_rate)(void);   /* the voice path's proxy sample rate in Hz, 0 = not running */
	/* DTMF digits of the call, towards the far end (msg is the baseband's request: burst, start or stop). */
	void     (*ul_dtmf)(uint32_t msg, const char *digits, uint32_t ndigits);
};

struct nami_voice_modem_ops {           /* registered by the modem driver, called by the audio driver */
	NAMI_ABI_HEADER;
	/* The voice path of a call went up (up, at rate_hz or 0) or down. */
	void     (*vocoder_note)(uint32_t rate_hz, int up);
};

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

/* External speaker amplifier ops (e.g. periph/nami_cs35l41.c -> qcom/nami_sound.c via core; SYS-34). */
struct nami_amp_ops {
	NAMI_ABI_HEADER;
	bool (*prepare)(void);
	bool (*start)(void);
	void (*stop)(void);
	bool (*volume)(uint32_t below);
	bool (*healthy)(void);
	bool (*ready)(void);
	void (*status)(void);
	void (*reprobe)(void);
	void (*select)(uint32_t mask);
	bool (*dsp_active)(void);
	int  (*set_dsp)(int on);
	/* Legacy optional Qualcomm SPMI PMIC GPIO hook (deprecated for non-Qualcomm boards; NULL if unused). */
	int  (*pmic_gpio)(unsigned sid, unsigned peripheral, int high);
	/* Vendor-neutral optional amplifier GPIO control hook (SYS-44). */
	int  (*gpio_set)(uint32_t gpio_id, int high);
};

void     nami_audio_register_speaker_io(void (*fn)(bool active));
void     nami_audio_register_voice_route(int (*fn)(int route));
int      nami_audio_register_mic(const struct nami_mic_ops *ops);
int      nami_audio_register_mic_codec(const struct nami_mic_codec_ops *ops);
int      nami_audio_register_amp(const struct nami_amp_ops *ops);
int      nami_audio_register_voice_path(const struct nami_voice_path_ops *ops);
int      nami_audio_register_voice_modem(const struct nami_voice_modem_ops *ops);
/* With no driver on the other side these do nothing: ENODEV, rate 0. */
int      nami_voice_auto(int target, const char *why);
uint32_t nami_voice_proxy_rate(void);
void     nami_voice_ul_dtmf(uint32_t msg, const char *digits, uint32_t ndigits);
void     nami_voice_vocoder_note(uint32_t rate_hz, int up);
const struct nami_mic_codec_ops *nami_audio_mic_codec(void);
void     nami_mic_kernel_start(void);
void     nami_mic_kernel_stop(void);
uint32_t nami_mic_kernel_read(int16_t *out, uint32_t frames);

bool     nami_amp_prepare(void);
bool     nami_amp_start(void);
void     nami_amp_stop(void);
bool     nami_amp_volume(uint32_t below);
bool     nami_amp_healthy(void);
bool     nami_amp_ready(void);
void     nami_amp_status(void);
void     nami_amp_reprobe(void);
void     nami_amp_select(uint32_t mask);
bool     nami_amp_dsp_active(void);
int      nami_amp_set_dsp(int on);
int      nami_amp_pmic_gpio(unsigned sid, unsigned peripheral, int high);
int      nami_amp_gpio_set(uint32_t gpio_id, int high);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_AUDIO_H_ */
