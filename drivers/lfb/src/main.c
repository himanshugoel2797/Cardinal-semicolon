/**
 * Copyright (c) 2018 hgoel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "SysReg/registry.h"
#include "SysVirtualMemory/vmem.h"

#include "CoreDisplay/display.h"

static uint64_t fbuf_phys_addr;
static uint64_t pitch;
static uint64_t width;
static uint64_t height;

static int drv_getframebuffer(void *state, uintptr_t *addr) {
    state = NULL;
    uintptr_t v = (uintptr_t)vmem_phystovirt((intptr_t)fbuf_phys_addr, pitch * height, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (v == 0)
        return -1;
    *addr = v;
    return 0;
}

static int drv_getstatus(void *state, display_status_t *ans) {
    state = NULL;
    *ans = display_status_connected;
    return 0;
}

static int drv_getdisplayinfo(void *state, display_res_info_t *res, int *entcnt) {

    state = NULL;
    *entcnt = 1;
    if(res != NULL) {
        res->w_res = width;
        res->h_res = height;
        res->stride = pitch;
        res->refresh_rate = 60;
    }
    return 0;
}

static display_desc_t display_config = {
    .display_name = "Linear Framebuffer",
    .connection = display_connection_unkn,
    .handlers = {
        .set_resolution = NULL,
        .set_brightness = NULL,
        .set_state = NULL,
        .get_framebuffer = drv_getframebuffer,
        .get_status = drv_getstatus,
        .get_displayinfo = drv_getdisplayinfo,
        .flush = NULL,
    },
    .features = 0,
    .state = NULL,
};

#define LFB_MAX_FRAMEBUFFER_SIZE (256ull * 1024 * 1024)

int module_init(void) {

    if (registry_readkey_uint("HW/BOOTINFO/FRAMEBUFFER", "PHYS_ADDR", &fbuf_phys_addr) != CS_OK ||
        registry_readkey_uint("HW/BOOTINFO/FRAMEBUFFER", "PITCH", &pitch) != CS_OK ||
        registry_readkey_uint("HW/BOOTINFO/FRAMEBUFFER", "WIDTH", &width) != CS_OK ||
        registry_readkey_uint("HW/BOOTINFO/FRAMEBUFFER", "HEIGHT", &height) != CS_OK)
    {
        DEBUG_PRINT("[LFB] Missing framebuffer registry values; not registering.\r\n");
        return 0;
    }

    if (fbuf_phys_addr == 0 || pitch == 0 || width == 0 || height == 0 ||
        width > 0xFFFFu || height > 0xFFFFu ||
        width > (((uint64_t)-1) / 4u) || pitch < width * 4u ||
        pitch > (((uint64_t)-1) / height))
    {
        DEBUG_PRINT("[LFB] Invalid framebuffer geometry; not registering.\r\n");
        return 0;
    }

    uint64_t fb_size = pitch * height;
    if (fb_size == 0 || fb_size > LFB_MAX_FRAMEBUFFER_SIZE ||
        fbuf_phys_addr > ((uint64_t)-1) - fb_size)
    {
        DEBUG_PRINT("[LFB] Framebuffer size out of range; not registering.\r\n");
        return 0;
    }

    if (display_register(&display_config) != 0)
    {
        DEBUG_PRINT("[LFB] display_register failed.\r\n");
        return 0;
    }

    uint32_t *addr = (uint32_t*)vmem_phystovirt((intptr_t)fbuf_phys_addr, pitch * height, vmem_flags_uncached | vmem_flags_kernel | vmem_flags_rw);
    if (addr == NULL)
    {
        DEBUG_PRINT("[LFB] Failed to map framebuffer.\r\n");
        return 0;
    }
    //memset(addr, 0xff, pitch * height);

    return 0;
}