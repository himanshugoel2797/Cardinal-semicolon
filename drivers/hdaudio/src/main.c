/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * Intel HD Audio driver: controller bring-up (PCI BAR, reset, CORB/RIRB),
 * codec graph enumeration, endpoint classification (outputs/inputs), stream
 * format + BDL + DMA playback of a square-wave tone, per-endpoint volume/mute,
 * and jack-presence polling. Bounded timer waits are used throughout so a
 * missing or unresponsive controller/codec can never hang boot.
 */

#include <types.h>
#include <stdlib.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysTimer/timer.h"
#include "pci/pci_irq.h"
#include "pci/pci_alloc.h"

#include "CoreAudio/audio.h"

#include "regs.h"
#include "cmds.h"
#include "hdaudio.h"

#define HDA_SAMPLE_RATE 48000u
#define HDA_TONE_HZ 500u
#define HDA_TONE_AMP 8000u
#define HDA_TONE_FRAMES 4800u /* 0.1 s at 48 kHz stereo 16-bit */
#define HDA_VERB_TIMEOUT_NS MS(20)
#define HDA_RESET_TIMEOUT_NS MS(100)
#define HDA_STREAM_TIMEOUT_NS MS(100)
#define HDA_GRAPH_DEPTH 4

static int device_init_lock = 0;
static hdaudio_instance_t *instances = NULL;
static uint32_t card_index = 0;

// --- tiny logging helpers ---------------------------------------------------
static void hda_log_dec(const char *label, uint32_t v)
{
    char buf[16];
    DEBUG_PRINT(label);
    DEBUG_PRINT(ltoa((long long)v, buf, 10));
}

static void hda_log_hex(const char *label, uint32_t v)
{
    char buf[20];
    DEBUG_PRINT(label);
    DEBUG_PRINT(ltoa((long long)v, buf, 16));
}

// --- raw MMIO accessors -----------------------------------------------------
static inline uint8_t hda_r8(hdaudio_instance_t *i, uint32_t off)
{
    return *(volatile uint8_t *)(i->mmio + off);
}

static inline uint16_t hda_r16(hdaudio_instance_t *i, uint32_t off)
{
    return *(volatile uint16_t *)(i->mmio + off);
}

static inline uint32_t hda_r32(hdaudio_instance_t *i, uint32_t off)
{
    return *(volatile uint32_t *)(i->mmio + off);
}

static inline void hda_w8(hdaudio_instance_t *i, uint32_t off, uint8_t v)
{
    *(volatile uint8_t *)(i->mmio + off) = v;
}

static inline void hda_w16(hdaudio_instance_t *i, uint32_t off, uint16_t v)
{
    *(volatile uint16_t *)(i->mmio + off) = v;
}

static inline void hda_w32(hdaudio_instance_t *i, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(i->mmio + off) = v;
}

// --- bounded register waits -------------------------------------------------
static bool hda_wait8(hdaudio_instance_t *i, uint32_t off, uint8_t mask,
                      uint8_t val, uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while ((hda_r8(i, off) & mask) != val)
    {
        if (timer_timeout_expired(&to))
            return false;
    }
    return true;
}

static bool hda_wait16(hdaudio_instance_t *i, uint32_t off, uint16_t mask,
                       uint16_t val, uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while ((hda_r16(i, off) & mask) != val)
    {
        if (timer_timeout_expired(&to))
            return false;
    }
    return true;
}

static bool hda_wait32(hdaudio_instance_t *i, uint32_t off, uint32_t mask,
                       uint32_t val, uint64_t timeout_ns)
{
    timer_timeout_t to;
    timer_timeout_start(&to, timeout_ns);
    while ((hda_r32(i, off) & mask) != val)
    {
        if (timer_timeout_expired(&to))
            return false;
    }
    return true;
}

// --- DMA allocation (32-bit physical, uncached, explicitly zeroed) ----------
static void *hda_dma_alloc(size_t size, uintptr_t *phys_out)
{
    if (size == 0)
        return NULL;
    size = ALIGN_UP(size, KiB(4));
    uintptr_t phys = physmem_alloc(0, 0,
        physmem_alloc_flags_data | physmem_alloc_flags_zero |
            physmem_alloc_flags_32bit,
        size);
    if (phys == PHYSMEM_NO_ALLOC)
        return NULL;
    if (phys > 0xFFFFFFFFULL)
    {
        // The HDA rings/BDL use 32-bit lower base registers (the controller
        // may also lack 64OK). Refuse a buffer above 4 GiB rather than DMA to
        // a truncated address.
        physmem_free(phys, size);
        return NULL;
    }
    intptr_t virt = vmem_phystovirt((intptr_t)phys, size,
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (virt == 0)
    {
        physmem_free(phys, size);
        return NULL;
    }
    memset((void *)virt, 0, size);
    *phys_out = phys;
    return (void *)virt;
}

// --- CORB/RIRB sizing -------------------------------------------------------
static uint32_t hda_ring_entries(uint8_t szcap)
{
    if (szcap & (1u << 2))
        return 256;
    if (szcap & (1u << 1))
        return 16;
    if (szcap & (1u << 0))
        return 2;
    return 256; // spec requires at least one size-cap bit
}

static uint8_t hda_ring_sizefield(uint32_t entcnt)
{
    if (entcnt == 16)
        return 1;
    if (entcnt == 256)
        return 2;
    return 0;
}

int hdaudio_setupbuffersz(hdaudio_instance_t *instance, bool corb)
{
    uint32_t off = corb ? HDA_REG_CORBSIZE : HDA_REG_RIRBSIZE;
    uint8_t szreg = hda_r8(instance, off);
    uint32_t entcnt = hda_ring_entries((szreg >> 4) & 0xF);
    uint8_t field = hda_ring_sizefield(entcnt);
    if (corb)
        instance->corb.entcnt = (int)entcnt;
    else
        instance->rirb.entcnt = (int)entcnt;
    hda_w8(instance, off, (uint8_t)((szreg & 0xF0) | field));
    return 0;
}

// --- polled verb transport --------------------------------------------------
static bool hda_send_verb(hdaudio_instance_t *instance, uint8_t addr,
                          uint8_t node, uint32_t payload, uint32_t *resp)
{
    if (instance == NULL || instance->mmio == NULL ||
        instance->corb.entcnt <= 0 || instance->rirb.entcnt <= 0)
        return false;

    uint32_t verb = ((uint32_t)addr << 28) |
                    ((uint32_t)(node & 0x7F) << 20) |
                    (payload & 0xFFFFFu);

    int cidx = (instance->corb_wp + 1) % instance->corb.entcnt;
    uint16_t rwp = (uint16_t)(hda_r16(instance, HDA_REG_RIRBWP) & 0xFF);
    int rslot = (rwp + 1) % instance->rirb.entcnt;

    instance->corb.buffer[cidx] = verb;
    hda_w16(instance, HDA_REG_CORBWP, (uint16_t)(cidx & 0xFF));
    instance->corb_wp = (uint8_t)cidx;

    timer_timeout_t to;
    timer_timeout_start(&to, HDA_VERB_TIMEOUT_NS);
    while ((uint16_t)(hda_r16(instance, HDA_REG_RIRBWP) & 0xFF) != (uint16_t)rslot)
    {
        if (timer_timeout_expired(&to))
            return false;
    }

    // Acknowledge the response interrupt (W1C) and read the response dword.
    hda_w8(instance, HDA_REG_RIRBSTS, HDA_RIRBSTS_RINTFL);
    if (resp != NULL)
        *resp = instance->rirb.buffer[rslot * 2];
    return true;
}

static bool hda_verb_noreply(hdaudio_instance_t *instance, uint8_t addr,
                             uint8_t node, uint32_t payload)
{
    uint32_t dummy = 0;
    return hda_send_verb(instance, addr, node, payload, &dummy);
}

// --- controller reset + CORB/RIRB setup -------------------------------------
static bool hda_reset_controller(hdaudio_instance_t *instance)
{
    uint32_t gctl = hda_r32(instance, HDA_REG_GCTL);
    hda_w32(instance, HDA_REG_GCTL, gctl & ~HDA_GCTL_CRST);
    if (!hda_wait32(instance, HDA_REG_GCTL, HDA_GCTL_CRST, 0,
                    HDA_RESET_TIMEOUT_NS))
        return false;

    gctl = hda_r32(instance, HDA_REG_GCTL);
    hda_w32(instance, HDA_REG_GCTL, gctl | HDA_GCTL_CRST);
    if (!hda_wait32(instance, HDA_REG_GCTL, HDA_GCTL_CRST, HDA_GCTL_CRST,
                    HDA_RESET_TIMEOUT_NS))
        return false;

    // Codecs need ~521us after CRST deassert before reporting in STATESTS.
    timer_busywait_ns(MS(1));
    return true;
}

static bool hda_corb_setup(hdaudio_instance_t *instance)
{
    hda_w8(instance, HDA_REG_CORBCTL,
           (uint8_t)(hda_r8(instance, HDA_REG_CORBCTL) & ~HDA_CORBCTL_RUN));
    if (!hda_wait8(instance, HDA_REG_CORBCTL, HDA_CORBCTL_RUN, 0,
                   HDA_STREAM_TIMEOUT_NS))
        return false;

    hda_w32(instance, HDA_REG_CORBLBASE,
            (uint32_t)(instance->corb.buffer_phys & 0xFFFFFFFFu));
    hda_w32(instance, HDA_REG_CORBUBASE,
            (uint32_t)(instance->corb.buffer_phys >> 32));
    hda_w16(instance, HDA_REG_CORBWP, 0);

    // CORB read pointer reset handshake.
    hda_w16(instance, HDA_REG_CORBRP, HDA_CORBRP_RST);
    if (!hda_wait16(instance, HDA_REG_CORBRP, HDA_CORBRP_RST, HDA_CORBRP_RST,
                    HDA_STREAM_TIMEOUT_NS))
        return false;
    hda_w16(instance, HDA_REG_CORBRP, 0);
    if (!hda_wait16(instance, HDA_REG_CORBRP, HDA_CORBRP_RST, 0,
                    HDA_STREAM_TIMEOUT_NS))
        return false;

    uint8_t szreg = hda_r8(instance, HDA_REG_CORBSIZE);
    hda_w8(instance, HDA_REG_CORBSIZE,
           (uint8_t)((szreg & 0xF0) |
                     hda_ring_sizefield((uint32_t)instance->corb.entcnt)));
    hda_w8(instance, HDA_REG_CORBCTL,
           (uint8_t)(hda_r8(instance, HDA_REG_CORBCTL) | HDA_CORBCTL_RUN));
    if (!hda_wait8(instance, HDA_REG_CORBCTL, HDA_CORBCTL_RUN,
                   HDA_CORBCTL_RUN, HDA_STREAM_TIMEOUT_NS))
        return false;

    instance->corb_wp = 0;
    return true;
}

static bool hda_rirb_setup(hdaudio_instance_t *instance)
{
    hda_w8(instance, HDA_REG_RIRBCTL,
           (uint8_t)(hda_r8(instance, HDA_REG_RIRBCTL) & ~HDA_RIRBCTL_DMAEN));
    if (!hda_wait8(instance, HDA_REG_RIRBCTL, HDA_RIRBCTL_DMAEN, 0,
                   HDA_STREAM_TIMEOUT_NS))
        return false;

    hda_w32(instance, HDA_REG_RIRBLBASE,
            (uint32_t)(instance->rirb.buffer_phys & 0xFFFFFFFFu));
    hda_w32(instance, HDA_REG_RIRBUBASE,
            (uint32_t)(instance->rirb.buffer_phys >> 32));
    hda_w16(instance, HDA_REG_RIRBWP, HDA_RIRBWP_RST);

    uint8_t szreg = hda_r8(instance, HDA_REG_RIRBSIZE);
    hda_w8(instance, HDA_REG_RIRBSIZE,
           (uint8_t)((szreg & 0xF0) |
                     hda_ring_sizefield((uint32_t)instance->rirb.entcnt)));

    hda_w16(instance, HDA_REG_RINTCNT, 1);
    hda_w32(instance, HDA_REG_INTCTL, HDA_INTCTL_GIE | HDA_INTCTL_CIE);
    hda_w8(instance, HDA_REG_RIRBCTL,
           (uint8_t)(hda_r8(instance, HDA_REG_RIRBCTL) | HDA_RIRBCTL_RINTCTL));
    hda_w8(instance, HDA_REG_RIRBCTL,
           (uint8_t)(hda_r8(instance, HDA_REG_RIRBCTL) | HDA_RIRBCTL_DMAEN));
    if (!hda_wait8(instance, HDA_REG_RIRBCTL, HDA_RIRBCTL_DMAEN,
                   HDA_RIRBCTL_DMAEN, HDA_STREAM_TIMEOUT_NS))
        return false;
    return true;
}

// --- codec graph enumeration ------------------------------------------------
static void hda_scan_node_params(hdaudio_instance_t *instance, uint8_t addr,
                                 uint8_t node_id)
{
    hdaudio_node_t *n = &instance->nodes[addr][node_id];
    uint32_t v = 0;

    memset(n, 0, sizeof(*n));
    if (!hda_send_verb(instance, addr, node_id,
                       GET_PARAM(hdaudio_param_node_cnt), &v))
        return; // node does not exist / no response

    n->isValid = true;
    n->starting_sub_node = (uint8_t)((v >> 16) & 0xFF);
    n->sub_node_cnt = (uint8_t)(v & 0xFF);

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_vendor_device_id), &v))
        n->vendor_dev_id = v;

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_func_grp_type), &v))
        n->grp_type = (uint8_t)(v & 0xFF);

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_audio_grp_caps), &v))
    {
        n->input_delay = (uint8_t)((v >> 8) & 0x0F);
        n->output_delay = (uint8_t)(v & 0x0F);
    }

    if (!hda_send_verb(instance, addr, node_id,
                       GET_PARAM(hdaudio_param_audio_widget_caps), &v))
        return;
    n->caps = v;
    n->widgetType = (hdaudio_widget_type_t)((v >> 20) & 0xF);

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_pin_caps), &v))
        n->pin_cap = v;

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_input_amp_caps), &v))
        n->input_amp_cap = v;

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_output_amp_caps), &v))
        n->output_amp_cap = v;

    if (hda_send_verb(instance, addr, node_id,
                      GET_PARAM(hdaudio_param_conn_list_len), &v))
        n->conn_list_len = v;

    if (hda_send_verb(instance, addr, node_id, GET_CONN_SEL, &v))
        n->current_index = (uint8_t)(v & 0x7F);

    if (n->widgetType == hdaudio_widget_pin_complex)
    {
        if (hda_send_verb(instance, addr, node_id, GET_CFG_DEFAULT, &v))
            n->configuration_default = v;
    }
}

static void hda_read_conn_list(hdaudio_instance_t *instance, uint8_t addr,
                               uint8_t node_id)
{
    hdaudio_node_t *n = &instance->nodes[addr][node_id];
    uint32_t raw = n->conn_list_len;
    uint32_t len = raw & 0x7F;
    if (len == 0)
        return;
    if (raw & 0x80)
    {
        DEBUG_PRINT("[HDAudio] warning: long-form connection list unsupported\r\n");
        n->conn_list_len = 0;
        return;
    }
    n->conn_list = (uint8_t *)malloc(len);
    if (n->conn_list == NULL)
    {
        n->conn_list_len = 0;
        return;
    }
    memset(n->conn_list, 0, len);
    for (uint32_t off = 0; off < len; off += 4)
    {
        uint32_t resp = 0;
        if (!hda_send_verb(instance, addr, node_id, GET_CONN_LIST(off), &resp))
            continue;
        for (uint32_t k = 0; k < 4 && off + k < len; k++)
            n->conn_list[off + k] = (uint8_t)((resp >> (8 * k)) & 0xFF);
    }
}

static void hda_enumerate_codec(hdaudio_instance_t *instance, uint8_t addr)
{
    if (instance->nodes[addr] == NULL)
    {
        instance->nodes[addr] =
            (hdaudio_node_t *)malloc(sizeof(hdaudio_node_t) * HDAUDIO_MAX_NODES);
        if (instance->nodes[addr] == NULL)
            return;
    }
    memset(instance->nodes[addr], 0,
           sizeof(hdaudio_node_t) * HDAUDIO_MAX_NODES);

    uint32_t max_node = 1;
    for (uint32_t j = 0; j < max_node && j < HDAUDIO_MAX_NODES; j++)
    {
        hda_scan_node_params(instance, addr, (uint8_t)j);
        hdaudio_node_t *n = &instance->nodes[addr][j];
        if (n->isValid && n->sub_node_cnt != 0)
        {
            uint32_t end = (uint32_t)n->starting_sub_node + n->sub_node_cnt;
            if (end > max_node)
                max_node = end;
        }
    }
    if (max_node > HDAUDIO_MAX_NODES)
        max_node = HDAUDIO_MAX_NODES;

    for (uint32_t j = 0; j < max_node; j++)
    {
        if (!instance->nodes[addr][j].isValid)
            continue;
        hda_read_conn_list(instance, addr, (uint8_t)j);
    }
}

static int hda_node_widget_type(hdaudio_instance_t *instance, uint8_t addr,
                                uint8_t node)
{
    hdaudio_node_t *n = &instance->nodes[addr][node];
    if (!n->isValid)
        return -1;
    return (int)((n->caps >> 20) & 0xF);
}

static int hda_conn_find(hdaudio_instance_t *instance, uint8_t addr,
                         uint8_t node, uint8_t target)
{
    hdaudio_node_t *n = &instance->nodes[addr][node];
    uint32_t len = n->conn_list_len & 0x7F;
    if (n->conn_list == NULL)
        return -1;
    for (uint32_t i = 0; i < len; i++)
        if (n->conn_list[i] == target)
            return (int)i;
    return -1;
}

static int hda_find_conv(hdaudio_instance_t *instance, uint8_t addr,
                         uint8_t node, int want_type, int depth)
{
    if (depth <= 0)
        return -1;
    hdaudio_node_t *n = &instance->nodes[addr][node];
    if (!n->isValid || n->conn_list == NULL)
        return -1;
    uint32_t len = n->conn_list_len & 0x7F;
    for (uint32_t i = 0; i < len; i++)
    {
        uint8_t child = n->conn_list[i];
        if (child == 0)
            continue;
        int ty = hda_node_widget_type(instance, addr, child);
        if (ty == want_type)
            return (int)child;
        if (ty == hdaudio_widget_audio_mixer ||
            ty == hdaudio_widget_audio_selector)
        {
            int r = hda_find_conv(instance, addr, child, want_type, depth - 1);
            if (r >= 0)
                return r;
        }
    }
    return -1;
}

static bool hda_reaches(hdaudio_instance_t *instance, uint8_t addr,
                        uint8_t node, uint8_t target, int depth)
{
    if (depth <= 0)
        return false;
    hdaudio_node_t *n = &instance->nodes[addr][node];
    if (!n->isValid || n->conn_list == NULL)
        return false;
    uint32_t len = n->conn_list_len & 0x7F;
    for (uint32_t i = 0; i < len; i++)
    {
        uint8_t child = n->conn_list[i];
        if (child == 0)
            continue;
        if (child == target)
            return true;
        int ty = hda_node_widget_type(instance, addr, child);
        if (ty == hdaudio_widget_audio_mixer ||
            ty == hdaudio_widget_audio_selector)
        {
            if (hda_reaches(instance, addr, child, target, depth - 1))
                return true;
        }
    }
    return false;
}

static int hda_resolve_input_conv(hdaudio_instance_t *instance, uint8_t addr,
                                  uint8_t afg_start, uint8_t afg_cnt,
                                  uint8_t pin)
{
    for (uint32_t w = afg_start; w < (uint32_t)afg_start + afg_cnt &&
                                w < HDAUDIO_MAX_NODES; w++)
    {
        if (hda_node_widget_type(instance, addr, (uint8_t)w) ==
                hdaudio_widget_audio_input &&
            hda_reaches(instance, addr, (uint8_t)w, pin, HDA_GRAPH_DEPTH))
            return (int)w;
    }
    return -1;
}

static uint32_t hda_amp_gain_steps(uint32_t amp_caps)
{
    uint32_t steps = (amp_caps >> 8) & 0x7F;
    return steps != 0 ? steps : 0x4B;
}

static hdaudio_endpoint_t *hda_add_endpoint(hdaudio_instance_t *instance,
                                            uint8_t addr, uint8_t afg,
                                            uint8_t pin, uint8_t conv,
                                            bool is_input, uint8_t dev_code,
                                            bool present)
{
    if (instance->endpoint_count >= HDAUDIO_MAX_ENDPOINTS)
        return NULL;
    hdaudio_endpoint_t *ep = &instance->endpoints[instance->endpoint_count++];
    memset(ep, 0, sizeof(*ep));
    ep->id = instance->next_endpoint_id++;
    ep->addr = addr;
    ep->afg = afg;
    ep->pin = pin;
    ep->conv = conv;
    ep->is_input = is_input;
    ep->dev_code = dev_code;
    ep->present = present;
    ep->volume = 100;
    ep->muted = false;

    hdaudio_node_t *pin_node = &instance->nodes[addr][pin];
    bool pin_has_amp = is_input ? HDA_WIDGET_HAS_IN_AMP(pin_node->caps)
                                : HDA_WIDGET_HAS_OUT_AMP(pin_node->caps);
    uint8_t amp_node = pin_has_amp ? pin : conv;
    hdaudio_node_t *amp = &instance->nodes[addr][amp_node];
    uint32_t amp_caps = is_input ? amp->input_amp_cap : amp->output_amp_cap;
    ep->amp_node = amp_node;
    ep->amp_steps = (uint8_t)hda_amp_gain_steps(amp_caps);
    ep->amp_valid = true;
    return ep;
}

static void hda_scan_endpoints(hdaudio_instance_t *instance, uint8_t addr)
{
    for (uint32_t afg = 0; afg < HDAUDIO_MAX_NODES; afg++)
    {
        hdaudio_node_t *afg_node = &instance->nodes[addr][afg];
        if (!afg_node->isValid || (afg_node->grp_type & 0x7F) != 1)
            continue;

        uint32_t w0 = afg_node->starting_sub_node;
        uint32_t cnt = afg_node->sub_node_cnt;
        for (uint32_t w = w0; w < w0 + cnt && w < HDAUDIO_MAX_NODES; w++)
        {
            hdaudio_node_t *pin_node = &instance->nodes[addr][w];
            if (!pin_node->isValid ||
                ((pin_node->caps >> 20) & 0xF) != hdaudio_widget_pin_complex)
                continue;

            uint32_t cfg = pin_node->configuration_default;
            uint8_t dev = (uint8_t)HDA_CONFIG_DEVICE(cfg);
            uint32_t conn = HDA_CONFIG_CONNECTIVITY(cfg);
            if (conn == 1) // port connectivity 1 = no physical connection
                continue;

            uint32_t sense = 0;
            bool present = true;
            if (hda_send_verb(instance, addr, (uint8_t)w,
                              HDA_V12(HDA_VERB_GET_PIN_SENSE, 0), &sense))
                present = (sense & HDA_PIN_SENSE_PRESENT) != 0;

            bool out_cap = (pin_node->pin_cap & HDA_PIN_CAP_OUTPUT) != 0;
            bool in_cap = (pin_node->pin_cap & HDA_PIN_CAP_INPUT) != 0;

            if (out_cap)
            {
                int dac = hda_find_conv(instance, addr, (uint8_t)w,
                                        hdaudio_widget_audio_output,
                                        HDA_GRAPH_DEPTH);
                if (dac >= 0)
                    hda_add_endpoint(instance, addr, (uint8_t)afg,
                                     (uint8_t)w, (uint8_t)dac, false, dev,
                                     present);
            }
            if (in_cap)
            {
                int adc = hda_resolve_input_conv(instance, addr,
                                                 (uint8_t)w0, (uint8_t)cnt,
                                                 (uint8_t)w);
                if (adc >= 0)
                    hda_add_endpoint(instance, addr, (uint8_t)afg,
                                     (uint8_t)w, (uint8_t)adc, true, dev,
                                     present);
            }
        }
    }
}

static void hda_log_endpoints(hdaudio_instance_t *instance)
{
    hda_log_dec("[HDAudio] endpoints found: ", instance->endpoint_count);
    DEBUG_PRINT("\r\n");
    for (uint32_t i = 0; i < instance->endpoint_count; i++)
    {
        hdaudio_endpoint_t *ep = &instance->endpoints[i];
        hda_log_dec("[HDAudio]  ep ", ep->id);
        DEBUG_PRINT(ep->is_input ? " in" : " out");
        hda_log_hex(" dev=0x", ep->dev_code);
        hda_log_dec(" pin=", ep->pin);
        hda_log_dec(" conv=", ep->conv);
        DEBUG_PRINT(ep->present ? " present" : " absent");
        DEBUG_PRINT("\r\n");
    }
}

int hdaudio_enumerate_endpoints(hdaudio_instance_t *instance, uint32_t start_id)
{
    if (instance == NULL)
        return -1;
    instance->endpoint_count = 0;
    instance->next_endpoint_id = start_id;

    for (uint8_t addr = 0; addr < 15; addr++)
    {
        uint32_t vid = 0;
        if (!hda_send_verb(instance, addr, 0,
                           GET_PARAM(hdaudio_param_vendor_device_id), &vid))
            continue;
        if (vid == 0)
            continue;

        hda_enumerate_codec(instance, addr);
        hda_scan_endpoints(instance, addr);
    }

    hda_log_endpoints(instance);

    // Configure every output endpoint (power, format, route, amp, EAPD).
    for (uint32_t i = 0; i < instance->endpoint_count; i++)
    {
        if (!instance->endpoints[i].is_input)
            hdaudio_configure_output(instance, &instance->endpoints[i]);
    }
    return (int)instance->endpoint_count;
}

// --- endpoint lookup --------------------------------------------------------
hdaudio_endpoint_t *hdaudio_find_endpoint(hdaudio_instance_t *instance,
                                          uint32_t id)
{
    if (instance == NULL)
        return NULL;
    for (uint32_t i = 0; i < instance->endpoint_count; i++)
        if (instance->endpoints[i].id == id)
            return &instance->endpoints[i];
    return NULL;
}

static hdaudio_endpoint_t *hda_find_ep_dev(hdaudio_instance_t *instance,
                                           bool is_input, uint8_t dev)
{
    for (uint32_t i = 0; i < instance->endpoint_count; i++)
    {
        hdaudio_endpoint_t *ep = &instance->endpoints[i];
        if (ep->is_input == is_input && ep->dev_code == dev)
            return ep;
    }
    return NULL;
}

hdaudio_endpoint_t *hdaudio_primary_output(hdaudio_instance_t *instance)
{
    if (instance == NULL)
        return NULL;
    // Prefer internal speaker (dev 1), then line-out (0), then headphone (2).
    hdaudio_endpoint_t *ep = hda_find_ep_dev(instance, false, 1);
    if (ep != NULL)
        return ep;
    ep = hda_find_ep_dev(instance, false, 0);
    if (ep != NULL)
        return ep;
    ep = hda_find_ep_dev(instance, false, 2);
    if (ep != NULL)
        return ep;
    for (uint32_t i = 0; i < instance->endpoint_count; i++)
        if (!instance->endpoints[i].is_input)
            return &instance->endpoints[i];
    return NULL;
}

// --- path configuration -----------------------------------------------------
int hdaudio_configure_output(hdaudio_instance_t *instance,
                             hdaudio_endpoint_t *ep)
{
    if (instance == NULL || ep == NULL || ep->is_input)
        return -1;
    uint8_t addr = ep->addr;
    uint8_t afg = ep->afg;
    uint8_t dac = ep->conv;
    uint8_t pin = ep->pin;
    uint32_t dac_gain = hda_amp_gain_steps(
        instance->nodes[addr][dac].output_amp_cap);
    uint32_t pin_gain = hda_amp_gain_steps(
        instance->nodes[addr][pin].output_amp_cap);

    hda_verb_noreply(instance, addr, afg,
                     HDA_V12(HDA_VERB_SET_POWER_STATE, 0));
    hda_verb_noreply(instance, addr, dac,
                     HDA_V12(HDA_VERB_SET_POWER_STATE, 0));
    hda_verb_noreply(instance, addr, pin,
                     HDA_V12(HDA_VERB_SET_POWER_STATE, 0));

    // DAC: 48 kHz/16-bit/stereo, stream tag + channel 0, unmute output amp.
    hda_verb_noreply(instance, addr, dac,
                     HDA_V4(HDA_VERB_SET_CONVERTER_FORMAT,
                            HDA_FMT_48K_16_STEREO));
    hda_verb_noreply(instance, addr, dac,
                     HDA_V12(HDA_VERB_SET_STREAM_CHANNEL,
                             (uint32_t)(instance->stream_num & 0xF) << 4));
    hda_verb_noreply(instance, addr, dac,
                     HDA_V4(HDA_VERB_SET_AMP_GAIN_MUTE,
                            HDA_AMP_OUT_PAYLOAD(dac_gain, false)));

    // Pin: route to DAC (if present in its connection list), enable output
    // drive + headphone amp, unmute its own output amp, enable EAPD/BTL.
    int ci = hda_conn_find(instance, addr, pin, dac);
    if (ci >= 0)
        hda_verb_noreply(instance, addr, pin,
                         HDA_V12(HDA_VERB_SET_CONN_SELECT, (uint32_t)ci));
    hda_verb_noreply(instance, addr, pin,
                     HDA_V12(HDA_VERB_SET_PIN_CONTROL, 0xC0));
    hda_verb_noreply(instance, addr, pin,
                     HDA_V4(HDA_VERB_SET_AMP_GAIN_MUTE,
                            HDA_AMP_OUT_PAYLOAD(pin_gain, false)));
    hda_verb_noreply(instance, addr, pin,
                     HDA_V12(HDA_VERB_SET_EAPD_BTL, 0x02));
    return 0;
}

int hdaudio_configure_input(hdaudio_instance_t *instance,
                            hdaudio_endpoint_t *ep, uint8_t stream_num)
{
    if (instance == NULL || ep == NULL || !ep->is_input)
        return -1;
    uint8_t addr = ep->addr;
    uint8_t afg = ep->afg;
    uint8_t adc = ep->conv;
    uint8_t pin = ep->pin;
    uint32_t gain = hda_amp_gain_steps(
        instance->nodes[addr][adc].input_amp_cap);

    hda_verb_noreply(instance, addr, afg,
                     HDA_V12(HDA_VERB_SET_POWER_STATE, 0));
    hda_verb_noreply(instance, addr, adc,
                     HDA_V12(HDA_VERB_SET_POWER_STATE, 0));
    hda_verb_noreply(instance, addr, pin,
                     HDA_V12(HDA_VERB_SET_POWER_STATE, 0));

    hda_verb_noreply(instance, addr, pin,
                     HDA_V12(HDA_VERB_SET_PIN_CONTROL, 0x20));
    hda_verb_noreply(instance, addr, pin,
                     HDA_V4(HDA_VERB_SET_AMP_GAIN_MUTE,
                            HDA_AMP_IN_PAYLOAD(gain, false)));

    int ci = hda_conn_find(instance, addr, adc, pin);
    if (ci >= 0)
        hda_verb_noreply(instance, addr, adc,
                         HDA_V12(HDA_VERB_SET_CONN_SELECT, (uint32_t)ci));
    hda_verb_noreply(instance, addr, adc,
                     HDA_V4(HDA_VERB_SET_CONVERTER_FORMAT,
                            HDA_FMT_48K_16_STEREO));
    hda_verb_noreply(instance, addr, adc,
                     HDA_V12(HDA_VERB_SET_STREAM_CHANNEL,
                             (uint32_t)(stream_num & 0xF) << 4));
    hda_verb_noreply(instance, addr, adc,
                     HDA_V4(HDA_VERB_SET_AMP_GAIN_MUTE,
                            HDA_AMP_IN_PAYLOAD(gain, false)));
    return 0;
}

// --- stream descriptor + BDL + tone synthesis -------------------------------
static uint32_t hda_out_sd_base(hdaudio_instance_t *instance)
{
    uint16_t gcap = hda_r16(instance, HDA_REG_GCAP);
    uint32_t iss = (gcap >> 8) & 0xF;
    return HDA_SD_BASE + iss * HDA_SD_STRIDE;
}

static void hda_bdl_entry(uint8_t *bdl, uint32_t off, uint64_t addr,
                          uint32_t len)
{
    *(volatile uint32_t *)(bdl + off) = (uint32_t)(addr & 0xFFFFFFFFu);
    *(volatile uint32_t *)(bdl + off + 4) = (uint32_t)(addr >> 32);
    *(volatile uint32_t *)(bdl + off + 8) = len;
    *(volatile uint32_t *)(bdl + off + 12) = 1; // IOC
}

static bool hda_stream_run(hdaudio_instance_t *instance, uint32_t sd,
                           uint8_t *bdl, uintptr_t bdl_phys,
                           uintptr_t buf_phys, uint32_t total_bytes,
                           uint8_t stream_num)
{
    if (total_bytes < 2)
        return false;
    uint32_t half = total_bytes / 2;
    hda_bdl_entry(bdl, 0, buf_phys, half);
    hda_bdl_entry(bdl, 16, buf_phys + half, total_bytes - half);

    // Reset the stream descriptor (SRST 1 -> wait -> 0 -> wait).
    hda_w8(instance, sd + HDA_SD_CTL, (uint8_t)HDA_SD_CTL_SRST);
    if (!hda_wait8(instance, sd + HDA_SD_CTL, HDA_SD_CTL_SRST,
                   HDA_SD_CTL_SRST, HDA_STREAM_TIMEOUT_NS))
        return false;
    hda_w8(instance, sd + HDA_SD_CTL, 0);
    if (!hda_wait8(instance, sd + HDA_SD_CTL, HDA_SD_CTL_SRST, 0,
                   HDA_STREAM_TIMEOUT_NS))
        return false;

    hda_w8(instance, sd + HDA_SD_STS, HDA_SD_STS_CLEAR);
    hda_w32(instance, sd + HDA_SD_BDPL, (uint32_t)(bdl_phys & 0xFFFFFFFFu));
    hda_w32(instance, sd + HDA_SD_BDPU, (uint32_t)(bdl_phys >> 32));
    hda_w32(instance, sd + HDA_SD_CBL, total_bytes);
    hda_w16(instance, sd + HDA_SD_LVI, 1);
    hda_w16(instance, sd + HDA_SD_FMT, (uint16_t)HDA_FMT_48K_16_STEREO);
    hda_w8(instance, sd + HDA_SD_CTL2,
           (uint8_t)((stream_num & 0xF) << 4));
    hda_w8(instance, sd + HDA_SD_CTL, (uint8_t)HDA_SD_CTL_RUN);
    if (!hda_wait8(instance, sd + HDA_SD_CTL, HDA_SD_CTL_RUN,
                   HDA_SD_CTL_RUN, HDA_STREAM_TIMEOUT_NS))
        return false;
    return true;
}

static void hda_stream_stop(hdaudio_instance_t *instance, uint32_t sd)
{
    hda_w8(instance, sd + HDA_SD_CTL,
           (uint8_t)(hda_r8(instance, sd + HDA_SD_CTL) & ~HDA_SD_CTL_RUN));
    hda_wait8(instance, sd + HDA_SD_CTL, HDA_SD_CTL_RUN, 0,
              HDA_STREAM_TIMEOUT_NS);
}

static void hda_fill_tone(uint8_t *buf, uint32_t frames, uint32_t freq,
                          uint32_t amp)
{
    uint32_t half = HDA_SAMPLE_RATE / (2u * freq);
    if (half == 0)
        half = 1;
    uint16_t pos = (uint16_t)amp;
    uint16_t neg = (uint16_t)(0u - amp);
    for (uint32_t i = 0; i < frames; i++)
    {
        uint16_t v = (((i / half) & 1u) == 0) ? pos : neg;
        uint32_t off = i * 4u;
        *(volatile uint16_t *)(buf + off) = v;
        *(volatile uint16_t *)(buf + off + 2u) = v;
    }
}

int hdaudio_play_tone(hdaudio_instance_t *instance, uint32_t freq_hz,
                      uint32_t amp, uint32_t frames)
{
    if (instance == NULL)
        return -1;
    if (freq_hz == 0 || freq_hz > HDA_SAMPLE_RATE / 2 || amp == 0 ||
        amp >= 32768u || frames == 0 || frames > HDA_SAMPLE_RATE * 60u)
    {
        DEBUG_PRINT("[HDAudio] play: invalid parameters\r\n");
        return -1;
    }
    if (frames > 0xFFFFFFFFu / 4u)
        return -1;

    hdaudio_endpoint_t *ep = hdaudio_primary_output(instance);
    if (ep == NULL)
    {
        DEBUG_PRINT("[HDAudio] play: no output endpoint\r\n");
        return -1;
    }
    hdaudio_configure_output(instance, ep);

    if (instance->playback_running)
        hdaudio_stop_playback(instance);
    if (instance->play_buf != NULL)
    {
        physmem_free(instance->play_buf_phys,
                     ALIGN_UP(instance->play_bytes, KiB(4)));
        instance->play_buf = NULL;
        instance->play_buf_phys = 0;
        instance->play_bytes = 0;
    }
    if (instance->play_bdl != NULL)
    {
        physmem_free(instance->play_bdl_phys, KiB(4));
        instance->play_bdl = NULL;
        instance->play_bdl_phys = 0;
    }

    uint32_t total = frames * 4u;
    uintptr_t buf_phys = 0;
    uintptr_t bdl_phys = 0;
    uint8_t *buf = (uint8_t *)hda_dma_alloc((size_t)total, &buf_phys);
    if (buf == NULL)
    {
        DEBUG_PRINT("[HDAudio] play: DMA buffer alloc failed\r\n");
        return -1;
    }
    uint8_t *bdl = (uint8_t *)hda_dma_alloc(KiB(4), &bdl_phys);
    if (bdl == NULL)
    {
        physmem_free(buf_phys, ALIGN_UP((size_t)total, KiB(4)));
        DEBUG_PRINT("[HDAudio] play: BDL alloc failed\r\n");
        return -1;
    }

    hda_fill_tone(buf, frames, freq_hz, amp);

    uint16_t gcap = hda_r16(instance, HDA_REG_GCAP);
    if (((gcap >> 12) & 0xF) == 0)
    {
        DEBUG_PRINT("[HDAudio] play: controller has no output streams\r\n");
        physmem_free(buf_phys, ALIGN_UP((size_t)total, KiB(4)));
        physmem_free(bdl_phys, KiB(4));
        return -1;
    }
    uint32_t sd = hda_out_sd_base(instance);
    if (!hda_stream_run(instance, sd, bdl, bdl_phys, buf_phys, total,
                        instance->stream_num))
    {
        DEBUG_PRINT("[HDAudio] play: stream start failed\r\n");
        physmem_free(buf_phys, ALIGN_UP((size_t)total, KiB(4)));
        physmem_free(bdl_phys, KiB(4));
        return -1;
    }

    instance->play_buf = buf;
    instance->play_buf_phys = buf_phys;
    instance->play_bytes = total;
    instance->play_bdl = bdl;
    instance->play_bdl_phys = bdl_phys;
    instance->playback_running = true;
    instance->play_frames = frames;
    instance->play_freq = freq_hz;
    instance->play_amp = amp;

    hda_log_dec("[HDAudio] playback started: ", freq_hz);
    DEBUG_PRINT(" Hz, ");
    hda_log_dec("", frames);
    DEBUG_PRINT(" frames, amp=");
    {
        char tmp[16];
        DEBUG_PRINT(ltoa((long long)amp, tmp, 10));
    }
    DEBUG_PRINT("\r\n");
    return 0;
}

int hdaudio_stop_playback(hdaudio_instance_t *instance)
{
    if (instance == NULL)
        return -1;
    if (instance->playback_running)
    {
        hda_stream_stop(instance, hda_out_sd_base(instance));
        instance->playback_running = false;
        DEBUG_PRINT("[HDAudio] playback done\r\n");
    }
    return 0;
}

// --- per-endpoint volume / mute --------------------------------------------
static int hda_apply_amp(hdaudio_instance_t *instance, hdaudio_endpoint_t *ep,
                         uint32_t gain, bool mute)
{
    uint32_t payload = ep->is_input
                           ? HDA_AMP_IN_PAYLOAD(gain, mute)
                           : HDA_AMP_OUT_PAYLOAD(gain, mute);
    if (!hda_send_verb(instance, ep->addr, ep->amp_node,
                       HDA_V4(HDA_VERB_SET_AMP_GAIN_MUTE, payload), NULL))
        return -1;
    return 0;
}

int hdaudio_set_endpoint_volume(hdaudio_instance_t *instance, uint32_t ep_id,
                                uint32_t volume)
{
    hdaudio_endpoint_t *ep = hdaudio_find_endpoint(instance, ep_id);
    if (ep == NULL || !ep->amp_valid)
        return -1;
    if (volume > 100)
        volume = 100;
    uint32_t gain = (volume * ep->amp_steps) / 100u;
    if (gain > 127u)
        gain = 127u;
    bool mute = (volume == 0);
    if (hda_apply_amp(instance, ep, gain, mute) != 0)
        return -1;
    ep->volume = (uint8_t)volume;
    ep->muted = mute;
    return 0;
}

int hdaudio_set_endpoint_mute(hdaudio_instance_t *instance, uint32_t ep_id,
                              bool mute)
{
    hdaudio_endpoint_t *ep = hdaudio_find_endpoint(instance, ep_id);
    if (ep == NULL || !ep->amp_valid)
        return -1;
    uint32_t gain = ((uint32_t)ep->volume * ep->amp_steps) / 100u;
    if (gain > 127u)
        gain = 127u;
    if (hda_apply_amp(instance, ep, gain, mute) != 0)
        return -1;
    ep->muted = mute;
    return 0;
}

// --- jack presence / controller state-change --------------------------------
int hdaudio_poll_jacks(hdaudio_instance_t *instance)
{
    if (instance == NULL)
        return -1;
    int changes = 0;
    for (uint32_t i = 0; i < instance->endpoint_count; i++)
    {
        hdaudio_endpoint_t *ep = &instance->endpoints[i];
        uint32_t sense = 0;
        if (!hda_send_verb(instance, ep->addr, ep->pin,
                           HDA_V12(HDA_VERB_GET_PIN_SENSE, 0), &sense))
            continue;
        bool present = (sense & HDA_PIN_SENSE_PRESENT) != 0;
        if (present != ep->present)
        {
            ep->present = present;
            changes++;
            hda_log_dec("[HDAudio] jack change ep ", ep->id);
            DEBUG_PRINT(present ? " inserted" : " removed");
            DEBUG_PRINT("\r\n");
        }
    }
    return changes;
}

uint16_t hdaudio_poll_state_change(hdaudio_instance_t *instance)
{
    if (instance == NULL || instance->mmio == NULL)
        return 0;
    uint16_t sts = hda_r16(instance, HDA_REG_STATESTS);
    if (sts != 0)
    {
        hda_w16(instance, HDA_REG_STATESTS, sts);
        instance->codec_changed = true;
        instance->codecs |= sts;
        hda_log_hex("[HDAudio] codec state change: ", sts);
        DEBUG_PRINT("\r\n");
    }
    return sts;
}

// --- controller bring-up ----------------------------------------------------
int hdaudio_initialize(hdaudio_instance_t *instance)
{
    if (instance == NULL || instance->mmio == NULL)
        return -1;

    hda_w16(instance, HDA_REG_WAKEEN, 0xFFFF);

    if (!hda_corb_setup(instance))
    {
        DEBUG_PRINT("[HDAudio] CORB setup timeout\r\n");
        return -1;
    }
    if (!hda_rirb_setup(instance))
    {
        DEBUG_PRINT("[HDAudio] RIRB setup timeout\r\n");
        return -1;
    }

    uint16_t sts = hda_r16(instance, HDA_REG_STATESTS);
    hda_w16(instance, HDA_REG_STATESTS, sts); // W1C boot state-change bits
    instance->codecs = sts;

    hda_log_hex("[HDAudio] controller ready: codecs=0x", sts);
    hda_log_dec(" corb_entries=", (uint32_t)instance->corb.entcnt);
    hda_log_dec(" rirb_entries=", (uint32_t)instance->rirb.entcnt);
    DEBUG_PRINT("\r\n");

    hdaudio_enumerate_endpoints(instance, 0);
    return 0;
}

static void hda_power_on_d0(pci_config_t *device)
{
    if (device->capabilitiesPtr == 0)
        return;
    uint8_t ptr = (uint8_t)device->capabilitiesPtr;
    int guard = 0;
    while (ptr != 0 && guard++ < 48)
    {
        pci_cap_header_t *cap = (pci_cap_header_t *)((uint8_t *)device + ptr);
        if (cap->capID == pci_cap_pwm)
        {
            volatile uint16_t *pmcsr =
                (volatile uint16_t *)((uint8_t *)device + ptr + 4);
            uint16_t v = *pmcsr;
            if (v & 0x3)
            {
                *pmcsr = (uint16_t)(v & ~0x3);
                timer_busywait_ns(MS(10));
            }
            return;
        }
        ptr = cap->nextPtr;
    }
}

static uint64_t hda_bar0(pci_config_t *device)
{
    uint32_t b = device->bar[0];
    if (b & 0x1)
        return 0; // I/O BAR -- not the HDA register block
    uint64_t base = (uint64_t)(b & 0xFFFFFFF0u);
    if ((b & 0x6) == 0x4)
        base |= ((uint64_t)(device->bar[1] & 0xFFFFFFF0u) << 32);
    return base;
}

static void hda_irq_handler(int int_num)
{
    hdaudio_instance_t *inst = instances;
    while (inst != NULL)
    {
        if (inst->interrupt_vec == int_num)
        {
            if (inst->mmio != NULL)
            {
                uint32_t intsts = hda_r32(inst, HDA_REG_INTSTS);
                if (intsts & 0xC0000000u)
                {
                    if (hda_r8(inst, HDA_REG_RIRBSTS) & HDA_RIRBSTS_RINTFL)
                        hda_w8(inst, HDA_REG_RIRBSTS, HDA_RIRBSTS_RINTFL);
                    uint16_t sts = hda_r16(inst, HDA_REG_STATESTS);
                    if (sts != 0)
                    {
                        hda_w16(inst, HDA_REG_STATESTS, sts);
                        inst->codec_changed = true;
                    }
                }
            }
            return;
        }
        inst = inst->next;
    }
}

static int hda_setup_msi(hdaudio_instance_t *instance, pci_config_t *device)
{
    int int_cnt = 0;
    int msi_val = pci_getmsiinfo(device, &int_cnt);
    if (msi_val < 0)
        return -1;

    int int_val = 0;
    if (interrupt_allocate(1, interrupt_flags_none, &int_val) < 0)
        return -1;

    instance->interrupt_vec = int_val;
    interrupt_register_handler(int_val, hda_irq_handler);

    uintptr_t msi_addr = (uintptr_t)interrupt_msi_register_addr(0);
    uint32_t msi_msg = interrupt_msi_register_data(int_val);
    pci_setmsiinfo(device, msi_val, &msi_addr, &msi_msg, 1);
    return int_val;
}

// --- CoreAudio glue ---------------------------------------------------------
static audio_device_type_t hda_map_device(uint8_t code)
{
    switch (code)
    {
    case 0x0:
        return audio_device_line_out;
    case 0x1:
        return audio_device_speaker;
    case 0x2:
        return audio_device_headphone;
    case 0x4:
        return audio_device_spdif_out;
    case 0x5:
        return audio_device_digital_out;
    case 0x8:
        return audio_device_line_in;
    case 0x9:
        return audio_device_aux;
    case 0xA:
        return audio_device_mic;
    case 0xC:
        return audio_device_spdif_in;
    case 0xD:
        return audio_device_digital_in;
    default:
        return audio_device_other;
    }
}

static void hda_fill_audio_endpoint(const hdaudio_endpoint_t *ep,
                                    audio_endpoint_desc_t *out)
{
    memset(out, 0, sizeof(*out));
    out->id = ep->id;
    out->dir = ep->is_input ? audio_endpoint_dir_input
                            : audio_endpoint_dir_output;
    out->dev = hda_map_device(ep->dev_code);
    out->pin = ep->pin;
    out->conv = ep->conv;
    out->present = ep->present;
    out->volume = ep->volume;
    out->muted = ep->muted;
}

static int hda_ca_play_tone(void *state, uint32_t freq_hz, uint32_t amp,
                            uint32_t frames)
{
    return hdaudio_play_tone((hdaudio_instance_t *)state, freq_hz, amp, frames);
}

static int hda_ca_set_volume(void *state, uint32_t endpoint_id,
                             uint32_t volume)
{
    return hdaudio_set_endpoint_volume((hdaudio_instance_t *)state, endpoint_id,
                                       volume);
}

static int hda_ca_set_mute(void *state, uint32_t endpoint_id, bool mute)
{
    return hdaudio_set_endpoint_mute((hdaudio_instance_t *)state, endpoint_id,
                                     mute);
}

static int hda_ca_get_endpoint(void *state, uint32_t endpoint_id,
                               audio_endpoint_desc_t *out)
{
    hdaudio_endpoint_t *ep =
        hdaudio_find_endpoint((hdaudio_instance_t *)state, endpoint_id);
    if (ep == NULL || out == NULL)
        return -1;
    hda_fill_audio_endpoint(ep, out);
    return 0;
}

static int hda_ca_poll_jacks(void *state)
{
    return hdaudio_poll_jacks((hdaudio_instance_t *)state);
}

static void hda_register_coreaudio(hdaudio_instance_t *instance)
{
    audio_card_desc_t *card = (audio_card_desc_t *)malloc(sizeof(*card));
    if (card == NULL)
        return;
    memset(card, 0, sizeof(*card));

    card->name[0] = 'h';
    card->name[1] = 'd';
    card->name[2] = 'a';
    char idxbuf[12];
    itoa((int)card_index++, idxbuf, 10);
    strncpy(&card->name[3], idxbuf, sizeof(card->name) - 4);

    card->state = instance;
    card->handlers.play_tone = hda_ca_play_tone;
    card->handlers.set_volume = hda_ca_set_volume;
    card->handlers.set_mute = hda_ca_set_mute;
    card->handlers.get_endpoint = hda_ca_get_endpoint;
    card->handlers.poll_jacks = hda_ca_poll_jacks;

    uint32_t n = instance->endpoint_count;
    if (n > AUDIO_MAX_ENDPOINTS)
        n = AUDIO_MAX_ENDPOINTS;
    card->endpoint_count = n;
    for (uint32_t i = 0; i < n; i++)
        hda_fill_audio_endpoint(&instance->endpoints[i], &card->endpoints[i]);

    if (audio_register_card(card) == 0)
    {
        instance->coreaudio_card = card;
        DEBUG_PRINT("[HDAudio] registered with CoreAudio as ");
        DEBUG_PRINT(card->name);
        DEBUG_PRINT("\r\n");
    }
    else
    {
        free(card);
        DEBUG_PRINT("[HDAudio] CoreAudio registration failed\r\n");
    }
}

int module_init(void *ecam_addr)
{
    DEBUG_PRINT("[HDAudio] init\r\n");

    if (ecam_addr == NULL)
    {
        DEBUG_PRINT("[HDAudio] no ECAM address; controller unavailable\r\n");
        return 0;
    }

    pci_config_t *device = (pci_config_t *)vmem_phystovirt(
        (intptr_t)ecam_addr, KiB(4),
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (device == NULL)
    {
        DEBUG_PRINT("[HDAudio] config space map failed\r\n");
        return 0;
    }

    device->command.mem_space = 1;
    device->command.busmaster = 1;
    hda_power_on_d0(device);

    uint64_t bar = hda_bar0(device);
    if (bar == 0)
    {
        DEBUG_PRINT("[HDAudio] BAR0 unassigned; self-assigning\r\n");
        bar = pci_assign_bars(device, (uint64_t)ecam_addr);
        if (bar == 0)
        {
            DEBUG_PRINT("[HDAudio] BAR assignment failed; controller unavailable\r\n");
            return 0;
        }
    }

    hdaudio_instance_t *instance =
        (hdaudio_instance_t *)malloc(sizeof(hdaudio_instance_t));
    if (instance == NULL)
    {
        DEBUG_PRINT("[HDAudio] OOM allocating instance\r\n");
        return 0;
    }
    memset(instance, 0, sizeof(*instance));
    instance->interrupt_vec = -1;
    instance->stream_num = 1;
    instance->mmio = (volatile uint8_t *)vmem_phystovirt(
        (intptr_t)bar, KiB(4),
        vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (instance->mmio == NULL)
    {
        DEBUG_PRINT("[HDAudio] BAR0 map failed\r\n");
        free(instance);
        return 0;
    }
    instance->cfg_regs = (hdaudio_regs_t *)instance->mmio;

    instance->nodes =
        (hdaudio_node_t **)malloc(sizeof(hdaudio_node_t *) * HDAUDIO_MAX_CODECS);
    if (instance->nodes == NULL)
    {
        DEBUG_PRINT("[HDAudio] OOM allocating node table\r\n");
        free(instance);
        return 0;
    }
    memset(instance->nodes, 0,
           sizeof(hdaudio_node_t *) * HDAUDIO_MAX_CODECS);

    if (!hda_reset_controller(instance))
    {
        DEBUG_PRINT("[HDAudio] controller reset timeout\r\n");
        free(instance->nodes);
        free(instance);
        return 0;
    }

    hdaudio_setupbuffersz(instance, false);
    hdaudio_setupbuffersz(instance, true);

    size_t ring_bytes = (size_t)instance->corb.entcnt * sizeof(uint32_t) +
                        (size_t)instance->rirb.entcnt * 2 * sizeof(uint32_t);
    uintptr_t ring_phys = 0;
    uint32_t *ring = (uint32_t *)hda_dma_alloc(ring_bytes, &ring_phys);
    if (ring == NULL)
    {
        DEBUG_PRINT("[HDAudio] CORB/RIRB DMA alloc failed\r\n");
        free(instance->nodes);
        free(instance);
        return 0;
    }
    instance->corb.buffer = ring;
    instance->corb.buffer_phys = ring_phys;
    instance->rirb.buffer =
        (uint32_t *)((uint8_t *)ring +
                     (size_t)instance->corb.entcnt * sizeof(uint32_t));
    instance->rirb.buffer_phys =
        ring_phys + (uintptr_t)((size_t)instance->corb.entcnt *
                                sizeof(uint32_t));

    // Register in the instance list before enabling MSI so the IRQ handler
    // can find this instance immediately.
    int state = cli();
    local_spinlock_lock(&device_init_lock);
    instance->next = instances;
    instances = instance;
    local_spinlock_unlock(&device_init_lock);
    sti(state);

    int vec = hda_setup_msi(instance, device);
    if (vec < 0)
        DEBUG_PRINT("[HDAudio] NO MSI\r\n");
    else
    {
        hda_log_dec("[HDAudio] MSI vector ", (uint32_t)vec);
        DEBUG_PRINT("\r\n");
    }

    if (hdaudio_initialize(instance) != 0)
    {
        DEBUG_PRINT("[HDAudio] controller initialization failed\r\n");
        return 0;
    }

    hda_register_coreaudio(instance);

    if (hdaudio_primary_output(instance) != NULL)
    {
        if (hdaudio_play_tone(instance, HDA_TONE_HZ, HDA_TONE_AMP,
                              HDA_TONE_FRAMES) != 0)
            DEBUG_PRINT("[HDAudio] bring-up tone playback failed\r\n");
    }
    else
    {
        DEBUG_PRINT("[HDAudio] no output endpoint; skipping bring-up tone\r\n");
    }

    return 0;
}
