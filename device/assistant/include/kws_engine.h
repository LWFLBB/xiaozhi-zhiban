#ifndef KWS_ENGINE_H
#define KWS_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct kws_engine kws_engine_t;

/**
 * @brief Load pure-C streaming KWS model from binary file (e.g. /mnt/udisk/kws_nihaoxiaozhi.bin)
 * @param model_path Path to ZKWS binary weight file
 * @return Engine handle on success, NULL on failure
 */
kws_engine_t *kws_engine_create(const char *model_path);

/**
 * @brief Load pure-C streaming KWS model directly from an in-memory ZKWS buffer
 */
kws_engine_t *kws_engine_create_from_mem(const void *data, size_t len);

/**
 * @brief Release engine resources
 */
void kws_engine_destroy(kws_engine_t *eng);

/**
 * @brief Reset sliding ring buffer & trigger debounce state
 */
void kws_engine_reset(kws_engine_t *eng);

/**
 * @brief Set detection probability threshold (0.50 .. 0.99); <=0 keeps model default
 */
void kws_engine_set_threshold(kws_engine_t *eng, float threshold);

/**
 * @brief Feed 16kHz mono int16_t PCM samples into streaming KWS engine.
 *        Runs inference every 160ms (16 frames) with 2-hit / high-peak debounce + 2s cooldown.
 * @param eng        Engine handle
 * @param pcm        16kHz mono int16 samples
 * @param n_samples  Number of samples
 * @param out_prob   Optional: receives max probability seen during this call
 * @return 1 if wake word triggered, 0 otherwise
 */
int kws_engine_feed_mono(kws_engine_t *eng, const int16_t *pcm, int n_samples, float *out_prob);

/**
 * @brief Feed 16kHz 3-channel interleaved (2mic+1ref) int16_t PCM from audio_dispatcher.
 *        Extracts channel 0 (primary mic) and feeds kws_engine_feed_mono().
 */
int kws_engine_feed_3ch(kws_engine_t *eng, const int16_t *pcm_3ch, int n_frames, float *out_prob);

/**
 * @brief Run one-shot inference directly on a single 20,720-sample (1.295s) mono window.
 *        Used for offline WAV verification & exact Python/C parity checks.
 */
float kws_engine_score_window(kws_engine_t *eng, const int16_t *pcm_win, int n_samples);

#ifdef __cplusplus
}
#endif

#endif /* KWS_ENGINE_H */
