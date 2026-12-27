/**
 * Copyright (c) 2020 Himanshu Goel
 * 
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include "stdbool.h"
#include "stdint.h"
#include <string.h>
#include "CoreDisplay/edid.h"

bool coredisplay_parse_edid(uint8_t *raw, edid_t *result)
{
    if (raw == NULL || result == NULL)
        return false;

    // Clear the output up front so a failed parse never leaves stale/partial data.
    memset(result, 0, sizeof(*result));

    if (!(raw[0] == 0 && raw[1] == 0xff && raw[2] == 0xff && raw[3] == 0xff &&
          raw[4] == 0xff && raw[5] == 0xff && raw[6] == 0xff && raw[7] == 0x00))
        return false;

    // Validate the 128-byte base-block checksum (sum of all bytes mod 256 == 0).
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++)
        sum = (uint8_t)(sum + raw[i]);
    if (sum != 0)
        return false;

    // Only handle digital ports for now. Reject analog EDIDs explicitly rather
    // than returning success with an undefined port type/bit depth.
    if (!(raw[20] & 0x80))
        return false;

    edid_t parsed;
    memset(&parsed, 0, sizeof(parsed));

    uint8_t port_type = raw[20] & 7;
    parsed.port_type = (port_type <= edid_port_type_displayport)
                           ? (edid_port_type_t)port_type
                           : edid_port_type_undef;
    switch ((raw[20] >> 4) & 7)
    {
    case 0:
        parsed.bit_depth = 0;
        break;
    case 1:
        parsed.bit_depth = 6;
        break;
    case 2:
        parsed.bit_depth = 8;
        break;
    case 3:
        parsed.bit_depth = 10;
        break;
    case 4:
        parsed.bit_depth = 12;
        break;
    case 5:
        parsed.bit_depth = 14;
        break;
    case 6:
        parsed.bit_depth = 16;
        break;
    default:
        return false;
    }

    parsed.gamma = raw[23];
    parsed.established_modes =
        raw[35] | ((uint32_t)raw[36] << 8) | ((uint32_t)raw[37] << 16);

    parsed.standard_timing_count = 0;
    for (int i = 0; i < 16; i += 2)
        if (!(raw[38 + i] == 0x01 &&
              raw[39 + i] == 0x01))
        { // ensure this entry is valid
            parsed.standard_timings[parsed.standard_timing_count].h_res =
                (raw[38 + i] + 31) * 8;
            parsed.standard_timings[parsed.standard_timing_count].v_freq =
                (raw[39 + i] & 0x1F) + 60;
            switch ((raw[39 + i] >> 6))
            {
            case 0:
                parsed.standard_timings[parsed.standard_timing_count].aspect_num = 16;
                parsed.standard_timings[parsed.standard_timing_count].aspect_denom =
                    10;
                break;
            case 1:
                parsed.standard_timings[parsed.standard_timing_count].aspect_num = 4;
                parsed.standard_timings[parsed.standard_timing_count].aspect_denom =
                    3;
                break;
            case 2:
                parsed.standard_timings[parsed.standard_timing_count].aspect_num = 5;
                parsed.standard_timings[parsed.standard_timing_count].aspect_denom =
                    4;
                break;
            case 3:
                parsed.standard_timings[parsed.standard_timing_count].aspect_num = 16;
                parsed.standard_timings[parsed.standard_timing_count].aspect_denom =
                    9;
                break;
            }

            parsed.standard_timings[parsed.standard_timing_count].v_res =
                (parsed.standard_timings[parsed.standard_timing_count].h_res *
                 parsed.standard_timings[parsed.standard_timing_count]
                     .aspect_denom) /
                parsed.standard_timings[parsed.standard_timing_count].aspect_num;

            parsed.standard_timing_count++;
        }

    parsed.detailed_mode_count = 0;
    for (int i = 0; i < 4 * 18; i += 18)
    {
        int base = 54 + i;
        uint16_t pixel_clock =
            (uint16_t)(((uint16_t)raw[base + 1] << 8) + raw[base]);
        if (pixel_clock == 0)
        {
            // 18-byte display descriptor: reserved bytes 2 and 4 must be zero.
            if (raw[base + 2] != 0 || raw[base + 4] != 0)
                return false;
            if (raw[base + 3] == 0xFC)
            {
                for (int n_i = 0; n_i < 13; n_i++)
                    parsed.display_name[n_i] = (char)raw[base + 5 + n_i];
                parsed.display_name[13] = '\0';
            }
        }
        else
        {
            // timing descriptor: reject malformed/analog detailed timings
            if (!((raw[base + 17] >> 4) & 1))
                return false; // don't support analog modes

            edid_detailed_mode_t *mode =
                &parsed.detailed_modes[parsed.detailed_mode_count];
            mode->pixel_clock = pixel_clock;
            mode->hactive =
                raw[base + 2] + ((uint16_t)(raw[base + 4] >> 4) << 8);
            mode->hblank =
                raw[base + 3] + ((uint16_t)(raw[base + 4] & 0xF) << 8);

            mode->vactive =
                raw[base + 5] + ((uint16_t)(raw[base + 7] >> 4) << 8);
            mode->vblank =
                raw[base + 6] + ((uint16_t)(raw[base + 7] & 0xF) << 8);

            mode->hsync_porch =
                raw[base + 8] + ((uint16_t)(raw[base + 11] >> 6) << 8);
            mode->hsync_pulse =
                raw[base + 9] + ((uint16_t)((raw[base + 11] >> 4) & 0x3) << 8);

            mode->vsync_porch =
                (raw[base + 10] >> 4) + ((uint16_t)((raw[base + 11] >> 2) & 0x3)
                                         << 4);
            mode->vsync_pulse =
                (raw[base + 10] & 0xf) + ((uint16_t)(raw[base + 11] & 0x3) << 4);

            mode->hsize_mm =
                raw[base + 12] + (((uint16_t)raw[base + 14] >> 4) << 8);
            mode->vsize_mm =
                raw[base + 13] + (((uint16_t)raw[base + 14] & 0xf) << 8);

            mode->hborder = raw[base + 15];
            mode->vborder = raw[base + 16];

            if ((raw[base + 17] >> 3) & 1)
            {
                mode->v_polarity = (raw[base + 17] >> 2) & 1;
                mode->h_polarity = (raw[base + 17] >> 1) & 1;
            }
            else
            {
                mode->v_polarity = (raw[base + 17] >> 2) & 1;
                mode->h_polarity = (raw[base + 17] >> 2) & 1;
            }

            if (mode->hactive == 0 || mode->vactive == 0)
                return false;
            parsed.detailed_mode_count++;
        }
    }

    if (parsed.detailed_mode_count == 0)
        return false;

    *result = parsed;
    return true;
}
