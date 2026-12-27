/**
 * Copyright (c) 2026 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 * cardfs -- a minimal, kvs-inspired persistent OBJECT STORE on a CoreStorage
 * block device. This is an EXPLORATION of the relational/object filesystem
 * direction (notes/servers/CoreStorage/filesystem-direction.md), NOT the final
 * design: it is a flat key -> object map (the simplest expression of the
 * "objects with keys" model) so the on-disk persistence path can be exercised
 * end-to-end on real hardware before the real log-structured/COW design lands.
 *
 * It is a standalone filesystem-provider module: it registers a
 * storage_fsprovider_t with CoreStorage and is offered each block device via its
 * probe. The probe is read-only by default -- it mounts an existing cardfs
 * volume and otherwise declines, NEVER formatting a device implicitly. The old
 * destructive format-on-boot behaviour now lives behind CARDFS_SELFTEST (off by
 * default; see below).
 *
 * On-disk layout (block_size B):
 *   LBA 0                 : superblock
 *   LBA 1 .. table_blocks : object table (array of 128-byte entries)
 *   LBA data_start ..     : object data blocks (bump-allocated)
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>

#include "CoreStorage/storage.h"

// Exploration self-test. DESTRUCTIVE: formats whatever block device CoreStorage
// hands the probe, writes a couple of objects, and reads them back. Off by
// default so cardfs never eats a real disk on boot; set to 1 to exercise the
// persistence path end-to-end.
#define CARDFS_SELFTEST 0

#define CARDFS_MAGIC "CARDFS01"
#define CARDFS_TABLE_BLOCKS 8
#define CARDFS_KEY_LEN 64
#define CARDFS_ENTRY_SIZE 128

typedef struct {
    char magic[8];
    uint32_t block_size;
    uint32_t table_blocks;
    uint64_t table_lba;
    uint64_t data_start_lba;
    uint64_t next_free_lba;
    uint64_t next_obj_id;
    uint64_t obj_count;
} PACKED cardfs_super_t;

typedef struct {
    uint64_t id;
    char key[CARDFS_KEY_LEN];
    uint64_t data_lba;
    uint64_t size;
    uint32_t valid;
    uint8_t pad[CARDFS_ENTRY_SIZE - 8 - CARDFS_KEY_LEN - 8 - 8 - 4];
} PACKED cardfs_obj_t;

static int blk_read(void *bdev, uint64_t lba, void *buf) {
    return storage_blockdev_read(bdev, lba, 1, buf);
}
static int blk_write(void *bdev, uint64_t lba, const void *buf) {
    return storage_blockdev_write(bdev, lba, 1, buf);
}

static uint32_t fs_bs(void *bdev) {
    const storage_blockdev_t *info = storage_blockdev_info(bdev);
    if (info == NULL || info->block_size < sizeof(cardfs_super_t) ||
        info->block_size < CARDFS_ENTRY_SIZE)
        return 0;
    return info->block_size;
}

static int cardfs_validate_super(void *bdev, const cardfs_super_t *sb) {
    const storage_blockdev_t *info = storage_blockdev_info(bdev);
    if (info == NULL)
        return -1;
    uint32_t bs = info->block_size;
    uint64_t blocks = info->block_count;
    if (bs < sizeof(cardfs_super_t) || bs < CARDFS_ENTRY_SIZE || blocks < 2)
        return -1;
    if (sb->block_size != bs)
        return -1;
    if (sb->table_blocks == 0 || sb->table_blocks > blocks)
        return -1;
    if (sb->table_lba == 0 || sb->table_lba > blocks ||
        (uint64_t)sb->table_blocks > blocks - sb->table_lba)
        return -1;
    uint64_t table_end = sb->table_lba + (uint64_t)sb->table_blocks;
    if (sb->data_start_lba < table_end || sb->data_start_lba > blocks)
        return -1;
    if (sb->next_free_lba < sb->data_start_lba || sb->next_free_lba > blocks)
        return -1;
    uint64_t max_objs = (uint64_t)sb->table_blocks * (bs / CARDFS_ENTRY_SIZE);
    if (sb->obj_count > max_objs)
        return -1;
    return 0;
}

static int read_super(void *bdev, cardfs_super_t *sb) {
    uint32_t bs = fs_bs(bdev);
    if (bs < sizeof(*sb))
        return -1;
    uint8_t *blk = (uint8_t *)malloc(bs);
    if (blk == NULL)
        return -1;
    int r = blk_read(bdev, 0, blk);
    if (r == 0) {
        memcpy(sb, blk, sizeof(*sb));
        if (memcmp(sb->magic, CARDFS_MAGIC, 8) != 0 ||
            cardfs_validate_super(bdev, sb) != 0)
            r = -1;
    }
    free(blk);
    return r;
}

#if CARDFS_SELFTEST
static int cardfs_format(void *bdev) {
    uint32_t bs = fs_bs(bdev);
    const storage_blockdev_t *info = storage_blockdev_info(bdev);
    if (info == NULL || bs == 0 ||
        info->block_count < 1u + CARDFS_TABLE_BLOCKS)
        return -1;
    uint8_t *blk = (uint8_t *)malloc(bs);
    if (blk == NULL)
        return -1;

    // Zero the object table.
    memset(blk, 0, bs);
    for (uint32_t i = 0; i < CARDFS_TABLE_BLOCKS; i++) {
        if (blk_write(bdev, 1 + i, blk) != 0) {
            free(blk);
            return -1;
        }
    }

    // Superblock.
    memset(blk, 0, bs);
    cardfs_super_t *sb = (cardfs_super_t *)blk;
    memcpy(sb->magic, CARDFS_MAGIC, 8);
    sb->block_size = bs;
    sb->table_blocks = CARDFS_TABLE_BLOCKS;
    sb->table_lba = 1;
    sb->data_start_lba = 1 + CARDFS_TABLE_BLOCKS;
    sb->next_free_lba = sb->data_start_lba;
    sb->next_obj_id = 1;
    sb->obj_count = 0;
    int r = blk_write(bdev, 0, blk);

    free(blk);
    return r;
}

// Store `data` (len bytes) under `key`. Bump-allocates data blocks.
static int cardfs_put(void *bdev, const char *key, const void *data, uint32_t len) {
    cardfs_super_t sb;
    if (read_super(bdev, &sb) != 0)
        return -1;
    const storage_blockdev_t *info = storage_blockdev_info(bdev);
    if (info == NULL)
        return -1;
    uint32_t bs = info->block_size;
    uint64_t blocks = info->block_count;
    uint64_t need64 = ((uint64_t)len + bs - 1) / bs;
    if (need64 == 0)
        need64 = 1;
    if (need64 > blocks || sb.next_free_lba > blocks ||
        need64 > blocks - sb.next_free_lba)
        return -1;
    uint32_t need = (uint32_t)need64;

    uint64_t data_lba = sb.next_free_lba;
    uint8_t *blk = (uint8_t *)malloc(bs);
    if (blk == NULL)
        return -1;
    const uint8_t *src = (const uint8_t *)data;
    for (uint32_t i = 0; i < need; i++) {
        memset(blk, 0, bs);
        uint64_t off = (uint64_t)i * bs;
        uint32_t chunk = 0;
        if (off < len) {
            uint64_t remain = (uint64_t)len - off;
            chunk = remain > bs ? bs : (uint32_t)remain;
            if (chunk > 0)
                memcpy(blk, src + off, chunk);
        }
        if (blk_write(bdev, data_lba + i, blk) != 0) {
            free(blk);
            return -1;
        }
    }

    // Find a free table slot.
    int per_blk = bs / CARDFS_ENTRY_SIZE;
    int placed = 0;
    for (uint32_t tb = 0; tb < sb.table_blocks && !placed; tb++) {
        if (blk_read(bdev, sb.table_lba + tb, blk) != 0) {
            free(blk);
            return -1;
        }
        for (int e = 0; e < per_blk; e++) {
            cardfs_obj_t *obj = (cardfs_obj_t *)(blk + e * CARDFS_ENTRY_SIZE);
            if (!obj->valid) {
                memset(obj, 0, CARDFS_ENTRY_SIZE);
                obj->id = sb.next_obj_id++;
                strncpy(obj->key, key, CARDFS_KEY_LEN - 1);
                obj->data_lba = data_lba;
                obj->size = len;
                obj->valid = 1;
                if (blk_write(bdev, sb.table_lba + tb, blk) != 0) {
                    free(blk);
                    return -1;
                }
                placed = 1;
                break;
            }
        }
    }
    free(blk);
    if (!placed)
        return -1;

    sb.next_free_lba += need;
    sb.obj_count++;
    uint8_t *sblk = (uint8_t *)malloc(bs);
    if (sblk == NULL)
        return -1;
    memset(sblk, 0, bs);
    memcpy(sblk, &sb, sizeof(sb));
    int wr = blk_write(bdev, 0, sblk);
    free(sblk);
    return wr;
}

// Look up `key`; copies up to `maxlen` bytes into buf, writes the true size.
static int cardfs_get(void *bdev, const char *key, void *buf, uint32_t maxlen, uint32_t *out_size) {
    cardfs_super_t sb;
    if (read_super(bdev, &sb) != 0)
        return -1;
    const storage_blockdev_t *info = storage_blockdev_info(bdev);
    if (info == NULL)
        return -1;
    uint32_t bs = info->block_size;
    uint64_t blocks = info->block_count;
    uint8_t *blk = (uint8_t *)malloc(bs);
    if (blk == NULL)
        return -1;

    int per_blk = bs / CARDFS_ENTRY_SIZE;
    cardfs_obj_t found;
    int hit = 0;
    for (uint32_t tb = 0; tb < sb.table_blocks && !hit; tb++) {
        if (blk_read(bdev, sb.table_lba + tb, blk) != 0) {
            free(blk);
            return -1;
        }
        for (int e = 0; e < per_blk; e++) {
            cardfs_obj_t *obj = (cardfs_obj_t *)(blk + e * CARDFS_ENTRY_SIZE);
            if (obj->valid && strncmp(obj->key, key, CARDFS_KEY_LEN) == 0) {
                found = *obj;
                hit = 1;
                break;
            }
        }
    }
    if (!hit) {
        free(blk);
        return -1;
    }

    if (found.size > 0xFFFFFFFFull || found.data_lba < sb.data_start_lba ||
        found.data_lba > blocks) {
        free(blk);
        return -1;
    }
    uint64_t need64 = (found.size + bs - 1) / bs;
    if (need64 > blocks - found.data_lba) {
        free(blk);
        return -1;
    }

    uint32_t copied = 0;
    for (uint64_t i = 0; i < need64 && copied < maxlen; i++) {
        if (blk_read(bdev, found.data_lba + i, blk) != 0) {
            free(blk);
            return -1;
        }
        uint64_t off = i * bs;
        uint64_t remain = found.size - off;
        uint32_t chunk = remain > bs ? bs : (uint32_t)remain;
        if (copied + chunk > maxlen)
            chunk = (copied < maxlen) ? (maxlen - copied) : 0;
        if (chunk > 0)
            memcpy((uint8_t *)buf + copied, blk, chunk);
        copied += chunk;
    }
    free(blk);
    if (out_size)
        *out_size = (uint32_t)found.size;
    return 0;
}

// Format the device, write a couple of objects, read them back. DESTRUCTIVE.
static void cardfs_selftest(void *bdev) {
    DEBUG_PRINT("[cardfs] SELFTEST: formatting block device (DESTRUCTIVE)\r\n");
    if (cardfs_format(bdev) != 0) {
        DEBUG_PRINT("[cardfs] format failed\r\n");
        return;
    }

    if (cardfs_put(bdev, "greeting", "hello cardinal", 14) != 0 ||
        cardfs_put(bdev, "answer", "forty-two", 9) != 0) {
        DEBUG_PRINT("[cardfs] put failed\r\n");
        return;
    }

    char out[64];
    uint32_t sz = 0;
    memset(out, 0, sizeof(out));
    if (cardfs_get(bdev, "greeting", out, sizeof(out) - 1, &sz) == 0) {
        out[sz < sizeof(out) ? sz : sizeof(out) - 1] = 0;
        DEBUG_PRINT("[cardfs] get greeting -> '");
        DEBUG_PRINT(out);
        DEBUG_PRINT("'\r\n");
    } else {
        DEBUG_PRINT("[cardfs] get greeting failed\r\n");
    }

    memset(out, 0, sizeof(out));
    if (cardfs_get(bdev, "answer", out, sizeof(out) - 1, &sz) == 0) {
        out[sz < sizeof(out) ? sz : sizeof(out) - 1] = 0;
        DEBUG_PRINT("[cardfs] get answer -> '");
        DEBUG_PRINT(out);
        DEBUG_PRINT("'\r\n");
    }

    DEBUG_PRINT("[cardfs] self-test done\r\n");
}
#endif  // CARDFS_SELFTEST

// CoreStorage fs-provider probe. Read-only: mount an existing cardfs volume,
// otherwise decline. Never formats implicitly (the destructive path is the
// CARDFS_SELFTEST exploration only).
static int cardfs_probe(void *bdev) {
    cardfs_super_t sb;
    if (read_super(bdev, &sb) == 0) {
        DEBUG_PRINT("[cardfs] mounted existing cardfs volume\r\n");
        return 0;
    }
#if CARDFS_SELFTEST
    cardfs_selftest(bdev);
    return 0;
#else
    return -1;  // not a cardfs volume; leave it untouched
#endif
}

int module_init() {
    storage_fsprovider_t prov;
    memset(&prov, 0, sizeof(prov));
    strncpy(prov.name, "cardfs", sizeof(prov.name) - 1);
    prov.probe = cardfs_probe;
    storage_register_fsprovider(&prov);
    DEBUG_PRINT("[cardfs] registered fs provider\r\n");
    return 0;
}
