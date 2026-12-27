// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_DRIVERS_HDAUDIO_HDAUDIO_H
#define CARDINAL_DRIVERS_HDAUDIO_HDAUDIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "regs.h"
#include "cmds.h"

#define HDAUDIO_MAX_ENDPOINTS 32
#define HDAUDIO_MAX_CODECS 16
#define HDAUDIO_MAX_NODES 256

typedef struct
{
    uint32_t vendor_dev_id;
    uint8_t starting_sub_node;
    uint8_t sub_node_cnt;
    uint8_t grp_type;

    uint8_t input_delay;
    uint8_t output_delay;

    uint8_t isValid;
    uint8_t current_index;
    uint32_t caps;

    uint32_t pcm_rates;
    uint32_t stream_formats;
    uint32_t pin_cap;
    uint32_t input_amp_cap;
    uint32_t output_amp_cap;
    uint32_t conn_list_len;
    uint32_t pwr_states;
    uint32_t process_caps;
    uint32_t gpio_count;
    uint32_t volume_caps;

    uint32_t configuration_default;
    hdaudio_widget_type_t widgetType;

    uint8_t *conn_list;
} hdaudio_node_t;

typedef struct
{
    uint32_t id;
    uint8_t addr;          // codec address
    uint8_t afg;           // audio function group node
    uint8_t pin;           // pin complex node
    uint8_t conv;          // DAC (output) or ADC (input) node
    uint8_t dev_code;      // pin configuration-default device code
    bool is_input;
    bool present;
    bool presence_detect;
    bool muted;
    uint8_t volume;        // 0..100
    uint8_t amp_node;      // node carrying the endpoint's amp
    uint8_t amp_steps;     // max gain index (0..127)
    bool amp_valid;
} hdaudio_endpoint_t;

typedef struct
{
    uint32_t *buffer;
    uintptr_t buffer_phys;
    int entcnt;
} hdaudio_buffer_def_t;

typedef struct hdaudio_instance
{
    volatile uint8_t *mmio;
    hdaudio_regs_t *cfg_regs;
    hdaudio_buffer_def_t corb;
    hdaudio_buffer_def_t rirb;

    int interrupt_vec;
    uint16_t codecs;
    uint8_t rirb_rp;
    uint8_t corb_wp;
    bool codec_changed;

    hdaudio_node_t **nodes;   // nodes[codec_addr] -> array of HDAUDIO_MAX_NODES

    hdaudio_endpoint_t endpoints[HDAUDIO_MAX_ENDPOINTS];
    uint32_t endpoint_count;
    uint32_t next_endpoint_id;

    // Active output stream / tone buffers (retained for as long as DMA runs).
    uint8_t stream_num;
    uint8_t *play_buf;
    uintptr_t play_buf_phys;
    size_t play_bytes;
    uint8_t *play_bdl;
    uintptr_t play_bdl_phys;
    bool playback_running;
    uint32_t play_frames;
    uint32_t play_freq;
    uint32_t play_amp;

    void *coreaudio_card;

    struct hdaudio_instance *next;
} hdaudio_instance_t;

int hdaudio_setupbuffersz(hdaudio_instance_t *instance, bool corb);
int hdaudio_initialize(hdaudio_instance_t *instance);
int hdaudio_enumerate_endpoints(hdaudio_instance_t *instance, uint32_t start_id);

hdaudio_endpoint_t *hdaudio_find_endpoint(hdaudio_instance_t *instance, uint32_t id);
hdaudio_endpoint_t *hdaudio_primary_output(hdaudio_instance_t *instance);
int hdaudio_configure_output(hdaudio_instance_t *instance, hdaudio_endpoint_t *ep);
int hdaudio_configure_input(hdaudio_instance_t *instance, hdaudio_endpoint_t *ep, uint8_t stream_num);

int hdaudio_play_tone(hdaudio_instance_t *instance, uint32_t freq_hz, uint32_t amp, uint32_t frames);
int hdaudio_stop_playback(hdaudio_instance_t *instance);
int hdaudio_set_endpoint_volume(hdaudio_instance_t *instance, uint32_t ep_id, uint32_t volume);
int hdaudio_set_endpoint_mute(hdaudio_instance_t *instance, uint32_t ep_id, bool mute);
int hdaudio_poll_jacks(hdaudio_instance_t *instance);
uint16_t hdaudio_poll_state_change(hdaudio_instance_t *instance);

#endif
