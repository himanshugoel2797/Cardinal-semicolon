/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * CoreAudio: registry of audio cards and their endpoints. Drivers (currently
 * hdaudio) register a card descriptor with handlers; CoreAudio stores the
 * descriptor and dispatches playback/volume/mute/jack-poll requests to it.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdlist.h>
#include <cardinal/local_spinlock.h>

#include "CoreAudio/audio.h"

static list_t card_list;
static int card_lock = 0;
static bool cards_initialized = false;
static bool tests_registered = false;

static void ensure_init_locked(void) {
    if (!cards_initialized) {
        list_init(&card_list);
        cards_initialized = true;
    }
}

int audio_register_card(audio_card_desc_t *desc) {
    if (desc == NULL || desc->endpoint_count > AUDIO_MAX_ENDPOINTS)
        return -1;

    local_spinlock_lock(&card_lock);
    ensure_init_locked();
    int err = list_append(&card_list, desc);
    local_spinlock_unlock(&card_lock);
    if (err != list_error_none)
        return -2;

    DEBUG_PRINT("[CoreAudio] Registered card: ");
    DEBUG_PRINT(desc->name);
    DEBUG_PRINT("\r\n");
    return 0;
}

int audio_unregister_card(audio_card_desc_t *desc) {
    if (desc == NULL)
        return -1;

    local_spinlock_lock(&card_lock);
    ensure_init_locked();
    int found = list_remove_value(&card_list, desc);
    local_spinlock_unlock(&card_lock);
    return found ? 0 : -1;
}

int audio_card_count(void) {
    local_spinlock_lock(&card_lock);
    ensure_init_locked();
    int n = (int)list_len(&card_list);
    local_spinlock_unlock(&card_lock);
    return n;
}

// Returned card pointers are borrowed from the registry; callers must not
// retain them across unregistration of the card.
audio_card_desc_t *audio_card_get(int idx) {
    if (idx < 0)
        return NULL;
    local_spinlock_lock(&card_lock);
    ensure_init_locked();
    audio_card_desc_t *card = NULL;
    if (idx < (int)list_len(&card_list))
        card = (audio_card_desc_t *)list_at(&card_list, (uint64_t)idx);
    local_spinlock_unlock(&card_lock);
    return card;
}

audio_card_desc_t *audio_card_find(const char *name) {
    if (name == NULL)
        return NULL;
    local_spinlock_lock(&card_lock);
    ensure_init_locked();
    audio_card_desc_t *found = NULL;
    int n = (int)list_len(&card_list);
    for (int i = 0; i < n; i++) {
        audio_card_desc_t *card =
            (audio_card_desc_t *)list_at(&card_list, (uint64_t)i);
        if (card != NULL && strncmp(card->name, name, sizeof(card->name)) == 0) {
            found = card;
            break;
        }
    }
    local_spinlock_unlock(&card_lock);
    return found;
}

static audio_endpoint_desc_t *find_endpoint(audio_card_desc_t *card, uint32_t id) {
    if (card == NULL)
        return NULL;
    for (uint32_t i = 0; i < card->endpoint_count && i < AUDIO_MAX_ENDPOINTS; i++)
        if (card->endpoints[i].id == id)
            return &card->endpoints[i];
    return NULL;
}

int audio_card_play_tone(audio_card_desc_t *card, uint32_t freq_hz, uint32_t amp, uint32_t frames) {
    if (card == NULL || card->handlers.play_tone == NULL)
        return -1;
    return card->handlers.play_tone(card->state, freq_hz, amp, frames);
}

int audio_card_set_volume(audio_card_desc_t *card, uint32_t endpoint_id, uint32_t volume) {
    if (card == NULL || card->handlers.set_volume == NULL)
        return -1;
    local_spinlock_lock(&card_lock);
    audio_endpoint_desc_t *ep = find_endpoint(card, endpoint_id);
    local_spinlock_unlock(&card_lock);
    if (ep == NULL)
        return -1;
    if (volume > 100)
        volume = 100;
    int rc = card->handlers.set_volume(card->state, endpoint_id, volume);
    if (rc == 0) {
        local_spinlock_lock(&card_lock);
        ep = find_endpoint(card, endpoint_id);
        if (ep != NULL)
            ep->volume = volume;
        local_spinlock_unlock(&card_lock);
    }
    return rc;
}

int audio_card_set_mute(audio_card_desc_t *card, uint32_t endpoint_id, bool mute) {
    if (card == NULL || card->handlers.set_mute == NULL)
        return -1;
    local_spinlock_lock(&card_lock);
    audio_endpoint_desc_t *ep = find_endpoint(card, endpoint_id);
    local_spinlock_unlock(&card_lock);
    if (ep == NULL)
        return -1;
    int rc = card->handlers.set_mute(card->state, endpoint_id, mute);
    if (rc == 0) {
        local_spinlock_lock(&card_lock);
        ep = find_endpoint(card, endpoint_id);
        if (ep != NULL)
            ep->muted = mute;
        local_spinlock_unlock(&card_lock);
    }
    return rc;
}

int audio_card_refresh(audio_card_desc_t *card) {
    if (card == NULL)
        return -1;
    if (card->handlers.get_endpoint == NULL)
        return 0;
    for (uint32_t i = 0; i < card->endpoint_count && i < AUDIO_MAX_ENDPOINTS; i++) {
        local_spinlock_lock(&card_lock);
        uint32_t id = card->endpoints[i].id;
        local_spinlock_unlock(&card_lock);
        audio_endpoint_desc_t cur;
        memset(&cur, 0, sizeof(cur));
        if (card->handlers.get_endpoint(card->state, id, &cur) == 0) {
            local_spinlock_lock(&card_lock);
            for (uint32_t j = 0; j < card->endpoint_count && j < AUDIO_MAX_ENDPOINTS; j++) {
                if (card->endpoints[j].id == id) {
                    card->endpoints[j] = cur;
                    break;
                }
            }
            local_spinlock_unlock(&card_lock);
        }
    }
    return 0;
}

int audio_card_poll_jacks(audio_card_desc_t *card) {
    if (card == NULL || card->handlers.poll_jacks == NULL)
        return -1;
    int changes = card->handlers.poll_jacks(card->state);
    if (changes >= 0)
        audio_card_refresh(card);
    return changes;
}

void coreaudio_register_tests(void);

int module_init() {
    local_spinlock_lock(&card_lock);
    ensure_init_locked();
    local_spinlock_unlock(&card_lock);
    DEBUG_PRINT("[CoreAudio] card registry up\r\n");
    if (!tests_registered) {
        tests_registered = true;
        coreaudio_register_tests();
    }
    return 0;
}
