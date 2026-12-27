// Copyright (c) 2026 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_COREAUDIO_AUDIO_H
#define CARDINAL_COREAUDIO_AUDIO_H

#include <stdint.h>
#include <stdbool.h>

#define AUDIO_MAX_ENDPOINTS 32

typedef enum {
    audio_endpoint_dir_output = 0,
    audio_endpoint_dir_input = 1,
} audio_endpoint_dir_t;

typedef enum {
    audio_device_other = 0,
    audio_device_line_out,
    audio_device_speaker,
    audio_device_headphone,
    audio_device_spdif_out,
    audio_device_digital_out,
    audio_device_line_in,
    audio_device_aux,
    audio_device_mic,
    audio_device_spdif_in,
    audio_device_digital_in,
} audio_device_type_t;

typedef struct {
    uint32_t id;
    audio_endpoint_dir_t dir;
    audio_device_type_t dev;
    uint32_t pin;
    uint32_t conv;
    bool present;
    uint32_t volume;   // 0..100
    bool muted;
} audio_endpoint_desc_t;

typedef struct audio_card_handlers {
    // Play a square-wave tone on the card's primary output (or the endpoint
    // selected by the driver). Returns 0 on success, <0 on error/unavailable.
    int (*play_tone)(void *state, uint32_t freq_hz, uint32_t amp, uint32_t frames);
    // Set endpoint volume (0..100) without changing mute state. Returns 0 on
    // success, <0 on error.
    int (*set_volume)(void *state, uint32_t endpoint_id, uint32_t volume);
    // Mute/unmute an endpoint without changing its stored volume.
    int (*set_mute)(void *state, uint32_t endpoint_id, bool mute);
    // Copy the current state of one endpoint into *out. Optional.
    int (*get_endpoint)(void *state, uint32_t endpoint_id, audio_endpoint_desc_t *out);
    // Re-read jack presence. Returns number of changes (>=0) or <0 on error.
    int (*poll_jacks)(void *state);
} audio_card_handlers_t;

typedef struct audio_card_desc {
    char name[64];
    void *state;
    audio_card_handlers_t handlers;
    audio_endpoint_desc_t endpoints[AUDIO_MAX_ENDPOINTS];
    uint32_t endpoint_count;
} audio_card_desc_t;

int audio_register_card(audio_card_desc_t *desc);
int audio_unregister_card(audio_card_desc_t *desc);

int audio_card_count(void);
audio_card_desc_t *audio_card_get(int idx);
audio_card_desc_t *audio_card_find(const char *name);

int audio_card_play_tone(audio_card_desc_t *card, uint32_t freq_hz, uint32_t amp, uint32_t frames);
int audio_card_set_volume(audio_card_desc_t *card, uint32_t endpoint_id, uint32_t volume);
int audio_card_set_mute(audio_card_desc_t *card, uint32_t endpoint_id, bool mute);
int audio_card_poll_jacks(audio_card_desc_t *card);
int audio_card_refresh(audio_card_desc_t *card);

#endif
