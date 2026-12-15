/* Zumungo shim: the box drives its own lights. */
#pragma once
#include <stddef.h>
#include <stdint.h>
static inline void led_audio_feed(const int16_t *pcm, size_t stereo_samples) { (void)pcm; (void)stereo_samples; }
static inline void led_audio_feed_q31(const int32_t *pcm, size_t stereo_samples) { (void)pcm; (void)stereo_samples; }
