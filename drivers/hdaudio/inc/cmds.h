// Copyright (c) 2018 hgoel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_DRIVERS_HDAUDIO_CMDS_H
#define CARDINAL_DRIVERS_HDAUDIO_CMDS_H

#include <stdint.h>

typedef enum
{
    hdaudio_param_vendor_device_id = 0x0,
    hdaudio_param_revision_id = 0x2,
    hdaudio_param_node_cnt = 0x4,
    hdaudio_param_func_grp_type = 0x5,
    hdaudio_param_audio_grp_caps = 0x8,
    hdaudio_param_audio_widget_caps = 0x9,
    hdaudio_param_pcm_rate_caps = 0xa,
    hdaudio_param_fmt_caps = 0xb,
    hdaudio_param_pin_caps = 0xc,
    hdaudio_param_input_amp_caps = 0xd,
    hdaudio_param_output_amp_caps = 0x12,
    hdaudio_param_conn_list_len = 0xe,
    hdaudio_param_pwr_caps = 0xf,
    hdaudio_param_processing_caps = 0x10,
    hdaudio_param_gpio_cnt = 0x11,
    hdaudio_param_volume_caps = 0x13,
} hdaudio_param_type_t;

typedef enum
{
    hdaudio_widget_audio_output = 0,
    hdaudio_widget_audio_input = 1,
    hdaudio_widget_audio_mixer = 2,
    hdaudio_widget_audio_selector = 3,
    hdaudio_widget_pin_complex = 4,
    hdaudio_widget_power = 5,
    hdaudio_widget_volume_knob = 6,
} hdaudio_widget_type_t;

#define GET_PARAM(param_type) (0xF0000 | (param_type))
#define GET_PARAMTYPE_FRM_PAYLOAD(payload) ((payload) & 0xFF)
#define GET_CONN_LIST(idx) (0xF0200 | (idx))
#define GET_CONN_LIST_OFF(payload) ((payload) & 0xFF)

#define GET_CFG_DEFAULT (0xF1C00)
#define GET_CONN_SEL (0xF0100)
#define SET_CONN_SEL (0x70100)
#define GET_PIN_SENSE (0xF0900)

// 12-bit verb + 8-bit data / 4-bit verb + 16-bit data packed into a payload.
#define HDA_V12(verb, data) ((((uint32_t)(verb)) << 8) | ((uint32_t)(data) & 0xFFu))
#define HDA_V4(verb, data) ((((uint32_t)(verb)) << 16) | ((uint32_t)(data) & 0xFFFFu))

#define HDA_VERB_SET_CONVERTER_FORMAT 0x2
#define HDA_VERB_SET_AMP_GAIN_MUTE     0x3
#define HDA_VERB_SET_CONN_SELECT       0x701
#define HDA_VERB_SET_POWER_STATE       0x705
#define HDA_VERB_SET_STREAM_CHANNEL    0x706
#define HDA_VERB_SET_PIN_CONTROL       0x707
#define HDA_VERB_SET_EAPD_BTL          0x70C
#define HDA_VERB_GET_PIN_SENSE         0xF09

// Stream format word: 48 kHz, 16-bit, stereo.
#define HDA_FMT_48K_16_STEREO 0x0011u

// Amplifier gain/mute payload bits.
#define HDA_AMP_OUT_PAYLOAD(gain, mute) \
    (0xB000u | ((mute) ? 0x80u : 0u) | ((uint32_t)(gain) & 0x7Fu))
#define HDA_AMP_IN_PAYLOAD(gain, mute) \
    (0x7000u | ((mute) ? 0x80u : 0u) | ((uint32_t)(gain) & 0x7Fu))

#define HDA_PIN_CAP_PRESENT_DETECT (1u << 2)
#define HDA_PIN_CAP_OUTPUT  (1u << 4)
#define HDA_PIN_CAP_INPUT   (1u << 5)
#define HDA_PIN_SENSE_PRESENT (1u << 31)
#define HDA_CONFIG_DEVICE(cfg) (((cfg) >> 20) & 0xFu)
#define HDA_CONFIG_CONNECTIVITY(cfg) (((cfg) >> 30) & 0x3u)

#define HDA_WIDGET_HAS_OUT_AMP(caps) (((caps) & (1u << 2)) != 0)
#define HDA_WIDGET_HAS_IN_AMP(caps)  (((caps) & (1u << 1)) != 0)

#endif
