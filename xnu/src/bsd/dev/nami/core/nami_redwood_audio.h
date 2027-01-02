/*
 * /dev/redwood-audio: the sound iOS plays, on its way to whatever can make it heard.
 * Also forwarded by xnu/src/bsd/sys/redwood_audio.h.
 */
#ifndef _SYS_REDWOOD_AUDIO_H_
#define _SYS_REDWOOD_AUDIO_H_

#include <stdint.h>

#define REDWOOD_AUDIO_DEVICE    "/dev/redwood-audio"

/* The one format: 16-bit signed little-endian samples, left then right. */
#define REDWOOD_AUDIO_RATE      48000
#define REDWOOD_AUDIO_CHANNELS  2
#define REDWOOD_AUDIO_FRAME     4       /* bytes */

#include <sys/ioccom.h>

struct redwood_audio_volume {
	uint32_t below;                 /* eighths of a dB */
	uint32_t muted;
};
#define REDWOOD_AUDIO_SET_VOLUME _IOW('r', 1, struct redwood_audio_volume)

#ifdef KERNEL
#include <stdbool.h>

typedef uint32_t (*redwood_audio_sink_t)(const int16_t *frames, uint32_t count);

void redwood_audio_set_sink(const char *name, redwood_audio_sink_t sink);
bool redwood_audio_volume(uint32_t *below, bool *muted, uint32_t *generation);
void redwood_audio_init(void);
void redwood_virtio_sound_init(void);
void redwood_speaker_init(void);
void redwood_haptic_init(void);
void redwood_haptic_quiesce(void);
void redwood_haptic_pretend(uint32_t peak);
void redwood_torch_init(void);
void redwood_torch_quiesce(void);
void redwood_camera_init(void);
void redwood_camera_quiesce(void);

bool redwood_speaker_prepare(const uint8_t *acf, uint64_t size);
bool redwood_speaker_start(void);
bool redwood_speaker_volume(uint32_t below, uint32_t step_ms);
bool redwood_speaker_healthy(void);
void redwood_speaker_stop(void);
void redwood_speaker_quiesce(void);
uint32_t redwood_speaker_monitor(bool tell);

#define REDWOOD_GUARD_SILENT    0xffffffffu
struct redwood_guard_report {
	uint32_t blocks, rms_blocks, fast_blocks, slow_blocks;
	uint32_t limited_frames;
	uint32_t peak_in, peak_out;
	uint32_t least_peak_gain;
	uint64_t least_gain, gain;
	uint64_t rms, fast, slow;
};
#define REDWOOD_GUARD_MAX_GAIN  (12 * 8)
void redwood_guard_configure(bool hpf, uint32_t gain);
void redwood_guard_attenuation(uint32_t below);
void redwood_guard_monitor(uint32_t below);
void redwood_guard_process(int16_t *frames, uint32_t count);
void redwood_guard_take_report(struct redwood_guard_report *report);
int redwood_guard_decibels(uint64_t ratio);
bool redwood_audio_recording_fed(void);
void redwood_audio_record_fed(const int16_t *frames, uint32_t count);

struct redwood_apr_answer {
	uint32_t opcode, token, length;
	uint32_t words[64];
	uint16_t port;
};
typedef bool (*redwood_apr_events_t)(uint8_t service, uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload,
    uint32_t length);

bool redwood_adsp_apr(uint8_t service, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t length,
    uint32_t wait_ms, struct redwood_apr_answer *answer);
void redwood_adsp_apr_events(redwood_apr_events_t handler);
bool redwood_adsp_apr_ports(uint8_t service, uint16_t from_port, uint16_t port, uint32_t token, uint32_t opcode,
    const void *payload, uint32_t length, uint32_t wait_ms, struct redwood_apr_answer *answer);
const uint8_t *redwood_adsp_fw_file(const char *name, uint64_t *size);
void redwood_adsp_fw_free(const uint8_t *data, uint64_t size);

void redwood_sound_dsp_up(void);
void redwood_sound_dsp_down(void);
void redwood_sound_quiesce(void);
void redwood_sound_speaker_io(bool active);
bool redwood_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes);
void redwood_audio_dsp_memory_put(void);
void redwood_adsp_apr_events_second(redwood_apr_events_t handler);
void redwood_adsp_apr_events_voice(redwood_apr_events_t handler);
bool redwood_audio_recording_mic(void);
void redwood_mic_dsp_up(void);
void redwood_mic_dsp_down(void);
bool redwood_mic_voice_hold(bool on, uint32_t wait_ms);
void redwood_mic_voice_gain(int db);
bool redwood_sound_voice(uint32_t amps, uint32_t below);
void redwood_adsp_apr_events_proxy(redwood_apr_events_t handler);
bool redwood_sound_dsp_space(bool on);
bool redwood_sound_call_mode_on(bool on);
void redwood_sound_call_mode(bool on);
uint32_t redwood_sound_call_put(const int16_t *stereo, uint32_t frames);
void redwood_sound_call_state(uint32_t *ring_frames, uint32_t *queued_frames, uint32_t *underruns, uint32_t *periods);
uint32_t redwood_sound_call_gain_q15(void);
bool redwood_mic_voice_peek(uint64_t from, int16_t *out, uint32_t count, uint64_t *written);
#endif

#endif /* _SYS_REDWOOD_AUDIO_H_ */
