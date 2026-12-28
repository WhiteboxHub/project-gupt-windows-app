#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Microphone permission helpers
// Returns: 0 = notDetermined, 1 = restricted, 2 = denied, 3 = authorized
int gupt_mic_permission_status(void);
void gupt_mic_permission_request(void);

// Screen Recording + AAC MP4 Writer + Audio Capture (48 kHz / 16-bit / stereo)
// audio_mode bitmask: bit 0 = microphone, bit 1 = system audio (0 = off, 1 = mic, 2 = system, 3 = both)
bool gupt_rec_start(const char* mp4_path, uint32_t width, uint32_t height, uint32_t fps, int audio_mode);
bool gupt_rec_write_bgra(const uint8_t* bgra, uint32_t width, uint32_t height);
bool gupt_rec_write_audio_pump(uint32_t frames);
bool gupt_rec_stop(void);
bool gupt_rec_is_active(void);
bool gupt_rec_has_audio(void);
uint64_t gupt_rec_video_frames(void);
uint64_t gupt_rec_audio_frames(void);
const char* gupt_rec_last_error(void);
const char* gupt_rec_audio_notes(void);

// Host floating red dot recording indicator (18x18 top-left, click-through, 6s auto-hide)
void gupt_rec_banner_show(bool show);

// Remote audio streaming (Host -> Client AudioData: 12, 48 kHz / 16-bit / stereo PCM)
bool gupt_audio_stream_start(bool include_mic, bool include_system);
void gupt_audio_stream_stop(void);
// Pulls up to `max_frames` stereo frames (max_frames * 2 int16 samples) into `out_pcm`.
// Returns number of stereo frames written.
uint32_t gupt_audio_stream_pull(int16_t* out_pcm, uint32_t max_frames);
bool gupt_audio_stream_active(void);
const char* gupt_audio_stream_notes(void);

// Client remote audio playback (48 kHz / 16-bit / stereo PCM interleaved)
bool gupt_audio_play_pcm(uint32_t sample_rate, uint16_t channels, uint16_t bits_per_sample, const uint8_t* pcm_bytes, uint32_t byte_len);
void gupt_audio_play_stop(void);

#ifdef __cplusplus
}
#endif
