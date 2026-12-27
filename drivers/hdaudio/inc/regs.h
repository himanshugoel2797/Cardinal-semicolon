// Copyright (c) 2018 Himanshu Goel
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#ifndef CARDINAL_DRIVERS_HDAUDIO_REGS_H
#define CARDINAL_DRIVERS_HDAUDIO_REGS_H

#include <stdint.h>

typedef union {
    uint16_t is64bit : 1;
    uint16_t nsdo : 2;
    uint16_t bss : 5;
    uint16_t iss : 4;
    uint16_t oss : 4;
} hdaudio_gcap_t;

typedef struct
{
    volatile uint32_t crst : 1;
    uint32_t fcntrl : 1;
    uint32_t rsv0 : 6;
    uint32_t unsol : 1;
    uint32_t rsv1 : 23;
} hdaudio_gctl_t;

typedef struct
{
    uint32_t sie : 30;
    uint32_t cie : 1;
    uint32_t gie : 1;
} hdaudio_intctl_t;

typedef struct
{
    uint32_t sis : 30;
    uint32_t cis : 1;
    uint32_t gis : 1;
} hdaudio_intsts_t;

typedef struct
{
    uint8_t cmeie : 1;
    volatile uint8_t corbrun : 1;
    uint8_t rsv0 : 6;
} hdaudio_corb_ctl_t;

typedef struct
{
    uint8_t cmei : 1;
    uint8_t rsv0 : 7;
} hdaudio_corb_sts_t;

typedef struct
{
    uint8_t sz : 2;
    uint8_t rsv0 : 2;
    uint8_t szcap : 4;
} hdaudio_corb_sz_t;

typedef struct PACKED
{
    uint32_t lower_base;
    uint32_t upper_base;
    volatile uint16_t wp;
    volatile uint16_t rp;
    hdaudio_corb_ctl_t ctl;
    hdaudio_corb_sts_t sts;
    hdaudio_corb_sz_t sz;
} hdaudio_corb_t;

typedef struct
{
    uint8_t rintctl : 1;
    uint8_t dmaen : 1;
    uint8_t oic : 1;
} hdaudio_rirb_ctl_t;

typedef struct
{
    uint8_t rintfl : 1;
    uint8_t rsv0 : 1;
    uint8_t ois : 1;
} hdaudio_rirb_sts_t;

typedef struct
{
    uint8_t sz : 2;
    uint8_t rsv0 : 2;
    uint8_t szcap : 4;
} hdaudio_rirb_sz_t;

typedef struct PACKED
{
    uint32_t lower_base;
    uint32_t upper_base;
    uint16_t wp;
    uint16_t intcnt;
    hdaudio_rirb_ctl_t ctl;
    hdaudio_rirb_sts_t sts;
    hdaudio_rirb_sz_t sz;
} hdaudio_rirb_t;

typedef struct PACKED
{
    hdaudio_gcap_t gcap;
    uint8_t vmin;
    uint8_t vmaj;
    uint16_t outpay;
    uint16_t inpay;
    hdaudio_gctl_t gctl;
    uint16_t wakeen;
    uint16_t statests;
    uint16_t gsts;
    uint8_t rsv0[6];
    uint16_t outstrmpay;
    uint16_t instrmpay;
    uint8_t rsv1[4];
    uint32_t intctl;
    uint32_t intsts;
    uint8_t rsv2[8];
    uint32_t wallclock;
    uint8_t rsv3[4];
    uint32_t ssync;
    uint8_t rsv4[4];
    hdaudio_corb_t corb;
    uint8_t rsv5;
    hdaudio_rirb_t rirb;
    uint32_t dplbase;
    uint32_t dpubase;
} hdaudio_regs_t;


// --- raw register offsets (HDA spec; match the packed struct above) ----------
#define HDA_REG_GCAP        0x00
#define HDA_REG_GCTL        0x08
#define HDA_REG_WAKEEN      0x0C
#define HDA_REG_STATESTS    0x0E
#define HDA_REG_INTCTL      0x20
#define HDA_REG_INTSTS      0x24
#define HDA_REG_CORBLBASE   0x40
#define HDA_REG_CORBUBASE   0x44
#define HDA_REG_CORBWP      0x48
#define HDA_REG_CORBRP      0x4A
#define HDA_REG_CORBCTL     0x4C
#define HDA_REG_CORBSTS     0x4D
#define HDA_REG_CORBSIZE    0x4E
#define HDA_REG_RIRBLBASE   0x50
#define HDA_REG_RIRBUBASE   0x54
#define HDA_REG_RIRBWP      0x58
#define HDA_REG_RINTCNT     0x5A
#define HDA_REG_RIRBCTL     0x5C
#define HDA_REG_RIRBSTS     0x5D
#define HDA_REG_RIRBSIZE    0x5E

#define HDA_GCTL_CRST       (1u << 0)
#define HDA_GCTL_UNSOL      (1u << 8)
#define HDA_CORBCTL_RUN     (1u << 1)
#define HDA_RIRBCTL_RINTCTL (1u << 0)
#define HDA_RIRBCTL_DMAEN   (1u << 1)
#define HDA_RIRBSTS_RINTFL  (1u << 0)
#define HDA_RIRBWP_RST      (1u << 15)
#define HDA_CORBRP_RST      (1u << 15)
#define HDA_INTCTL_GIE      (1u << 31)
#define HDA_INTCTL_CIE      (1u << 30)

// --- stream descriptors (start at 0x80; input streams then output streams) --
#define HDA_SD_BASE         0x80
#define HDA_SD_STRIDE       0x20
#define HDA_SD_CTL          0x00    // u8: bit0 SRST, bit1 RUN, bit2 IOCE
#define HDA_SD_CTL2         0x02    // u8: bits4-7 = stream tag
#define HDA_SD_STS          0x03    // u8: W1C BCIS/FIFOE/DESE
#define HDA_SD_LPIB         0x04    // u32: link position in buffer
#define HDA_SD_CBL          0x08    // u32: cyclic buffer length
#define HDA_SD_LVI          0x0C    // u16: last valid BDL index
#define HDA_SD_FMT          0x12    // u16: stream format
#define HDA_SD_BDPL         0x18    // u32: BDL base lower
#define HDA_SD_BDPU         0x1C    // u32: BDL base upper

#define HDA_SD_CTL_SRST     (1u << 0)
#define HDA_SD_CTL_RUN      (1u << 1)
#define HDA_SD_STS_BCIS     (1u << 2)
#define HDA_SD_STS_CLEAR    0x1C

#endif
