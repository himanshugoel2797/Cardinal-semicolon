#include "SysPhysicalMemory/phys_mem.h"
#include "SysReg/registry.h"
#include "SysVirtualMemory/vmem.h"
#include "elf.h"

#include <cardinal/local_spinlock.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdqueue.h>
#include <string.h>
#include <types.h>

// Compute the space needed for three levels of bitmaps, 1GiB, 2MiB, 4KiB and
// allocate them
// For the higher levels, 1GiB and 2MiB, allocate an additional bitmap, use to
// determine if the subtree is in use

// If SUBMP_PRESENT, don't touch, treat as used for allocations, recurse for
// free

// If SUBMP_ABSENT, may touch, further state depends on FREE/USED

#define BTM_LEVEL (KiB(4))
#define ADDR_SHAMT (8)
#define MAX_ENTRIES (1 << (12 + ADDR_SHAMT))
#define PHYS_32BIT_LIMIT (0x100000000ull)

#define BUILD_ADDR(addr) ((addr & ~(BTM_LEVEL - 1)) << ADDR_SHAMT)
#define BUILD_PAGES(pages) ((pages - 1) & (MAX_ENTRIES - 1))
#define BUILD_ENTRY(addr, pages) (BUILD_ADDR(addr) | BUILD_PAGES(pages))

#define GET_ADDR(e) ((e >> ADDR_SHAMT) & ~(BTM_LEVEL - 1))
#define GET_PG_CNT(e) ((e & (MAX_ENTRIES - 1)) + 1)

static queue_t btm_level;
static uint64_t mem_size;
static uint64_t free_mem;

// The free-list (btm_level), free_mem, and the compaction scratch are shared by
// every core: vmem_map allocates page-table pages and SysMemory grows its heap,
// both through physmem_alloc, from any core. The underlying queue is a plain
// non-atomic ring buffer, so concurrent alloc/free corrupt it (handing out
// overlapping physical pages -> memory corruption). Serialise every mutation on
// this leaf spinlock. Taken after cli() so a same-core interrupt that allocates
// cannot deadlock against the holder; it is the innermost lock (it nests inside
// vmem's kmem.lock and SysMemory's alloc_lock and takes no other lock itself).
static int physmem_lock = 0;

// Resolved lazily: SysPhysicalMemory is loaded before SysVirtualMemory, so a
// direct reference to vmem_phystovirt would fail symbol resolution at load
// time. Only zero-flagged allocations need it, and those are only requested
// after the kernel virtual-memory manager is initialised.
static intptr_t (*vmem_phystovirt_fn)(intptr_t, size_t, vmem_flags_t) = NULL;

static uint64_t data_multiple;
static uint64_t instr_multiple;
static uint64_t pagetable_multiple;

static int32_t partition_pgs(uint64_t *data, int32_t lo, int32_t hi,
                             int32_t sz) {
    // Median-of-three pivot moved to hi for Lomuto partitioning.
    int32_t mid = lo + (hi - lo) / 2;
    uint64_t a = GET_ADDR(data[lo % sz]);
    uint64_t b = GET_ADDR(data[mid % sz]);
    uint64_t c = GET_ADDR(data[hi % sz]);
    int32_t piv_idx;
    if ((a <= b && b <= c) || (c <= b && b <= a))
        piv_idx = mid;
    else if ((b <= a && a <= c) || (c <= a && a <= b))
        piv_idx = lo;
    else
        piv_idx = hi;

    uint64_t tmp = data[piv_idx % sz];
    data[piv_idx % sz] = data[hi % sz];
    data[hi % sz] = tmp;

    uint64_t pivot = GET_ADDR(data[hi % sz]);
    int32_t i = lo;
    for (int32_t j = lo; j < hi; j++) {
        if (GET_ADDR(data[j % sz]) <= pivot) {
            uint64_t t = data[i % sz];
            data[i % sz] = data[j % sz];
            data[j % sz] = t;
            i++;
        }
    }

    tmp = data[i % sz];
    data[i % sz] = data[hi % sz];
    data[hi % sz] = tmp;
    return i;
}

static void quicksort_pgs(uint64_t *data, int32_t lo, int32_t hi, int32_t sz) {
    while (lo < hi) {
        int32_t p = partition_pgs(data, lo, hi, sz);

        // Ensure log(n) stack usage by always recursing the smaller partition.
        if (p - lo < hi - p) {
            quicksort_pgs(data, lo, p - 1, sz);
            lo = p + 1;
        } else {
            quicksort_pgs(data, p + 1, hi, sz);
            hi = p - 1;
        }
    }
}

static void compact_queue() {
    int32_t count = btm_level.ent_cnt;
    if (count < 2)
        return;

    int32_t size = btm_level.size;
    int32_t head = btm_level.head;
    if (size <= 0 || head < 0 || head >= size)
        return;

    int32_t last = head + count - 1;
    quicksort_pgs(btm_level.queue, head, last, size);

    // Compact in place from head. Each output slot is written at or behind the
    // slot currently being read, so no unread entry is overwritten.
    int32_t out = 0;
    for (int32_t i = 0; i < count; i++) {
        uint64_t ent = btm_level.queue[(head + i) % size];
        if (out > 0) {
            int32_t prev_idx = (head + out - 1) % size;
            uint64_t prev = btm_level.queue[prev_idx];
            uint64_t prev_addr = GET_ADDR(prev);
            uint64_t prev_cnt = GET_PG_CNT(prev);
            uint64_t cur_addr = GET_ADDR(ent);
            uint64_t cur_cnt = GET_PG_CNT(ent);

            if (prev_addr + prev_cnt * (uint64_t)BTM_LEVEL == cur_addr &&
                prev_cnt + cur_cnt <= MAX_ENTRIES) {
                btm_level.queue[prev_idx] =
                    BUILD_ENTRY(prev_addr, prev_cnt + cur_cnt);
                continue;
            }
        }

        btm_level.queue[(head + out) % size] = ent;
        out++;
    }

    for (int32_t i = out; i < count; i++)
        btm_level.queue[(head + i) % size] = 0;

    btm_level.ent_cnt = out;
    btm_level.tail = (head + out) % size;
}

static void insert_queue(uint64_t val) {
    if (!queue_tryenqueue(&btm_level, val)) {
        compact_queue();

        if (!queue_tryenqueue(&btm_level, val))
            PANIC("Failed to enqueue entry.");
    }
}

static void insert_queue_front(uint64_t val) {
    if (!queue_tryenqueue_front(&btm_level, val)) {
        compact_queue();

        if (!queue_tryenqueue_front(&btm_level, val))
            PANIC("Failed to enqueue entry.");
    }
}

void physmem_free(uintptr_t addr, size_t size) {

    if (addr % BTM_LEVEL != 0)
        PANIC("Misaligned address");

    if (size % BTM_LEVEL != 0)
        PANIC("Misaligned size");

    uint64_t page_cnt = size / BTM_LEVEL;

    int cli_state = cli();
    local_spinlock_lock(&physmem_lock);

    free_mem += size;

#ifdef PHYSMEM_DEBUG_VERBOSE_HIGH
    {
        char tmp_buf[20];
        DEBUG_PRINT("SysPhysicalMemory: Free addr=");
        DEBUG_PRINT(ltoa(addr, tmp_buf, 16));
        DEBUG_PRINT(" size=");
        DEBUG_PRINT(ltoa(size, tmp_buf, 16));
        DEBUG_PRINT("\r\n");
    }
#endif

    for (uint64_t pg_0 = 0; pg_0 < page_cnt; pg_0 += MAX_ENTRIES) {
        uint64_t cur_pg = 0;
        if (page_cnt - pg_0 >= MAX_ENTRIES)
            cur_pg = MAX_ENTRIES;
        else
            cur_pg = page_cnt - pg_0;

        uint64_t val = BUILD_ENTRY(addr, cur_pg);
        addr += cur_pg * BTM_LEVEL;
        insert_queue(val);
    }

    local_spinlock_unlock(&physmem_lock);
    sti(cli_state);
}

uintptr_t physmem_alloc(int domain, int color, physmem_alloc_flags_t flags,
                          size_t size) {

    domain = 0;
    color = 0;

    // determine how to compute cache coloring
    // Get associated cache size
    // Divide by page size to get the number of slots
    // Divide by the number of associativity to get the number of colors
    // Page index % number of colors to get the page color
    // Thus, change the page increment appropriately
    // Coloring only matters for single page allocations of cache age size

    // Reject zero-sized requests (they would round to a zero page count and
    // hand back a free-list entry while leaving it linked), and reject sizes
    // whose alignment or page-count computation would overflow.
    if (size == 0 ||
        size > (~(size_t)0) - ((size_t)BTM_LEVEL - 1))
        return PHYSMEM_NO_ALLOC;

    // allocations are multiples of BTM_LEVEL pages. pg_cnt is 64-bit: a request
    // so large it would overflow a 32-bit page count (> ~8 TiB) must still fail
    // cleanly as OOM, not wrap to a tiny/zero count and spuriously "succeed".
    size = ALIGN_UP(size, BTM_LEVEL);
    uint64_t pg_cnt = size / BTM_LEVEL;
    if (pg_cnt == 0 || pg_cnt > MAX_ENTRIES)
        return PHYSMEM_NO_ALLOC;
    uint64_t req_bytes = pg_cnt * (uint64_t)BTM_LEVEL;

    int cli_state = cli();
    local_spinlock_lock(&physmem_lock);

    // dequeue and enqueue until a unit large enough for this allocation is found
    for (int32_t j = 0; j < 2; j++) {
        int32_t max_iter = queue_entcnt(&btm_level);
        for (int32_t i = 0; i < max_iter; i++) {
            uint64_t deq = 0;
            if (queue_trydequeue(&btm_level, &deq) == false)
                break; // free list drained mid-scan; fall through to OOM return

            /*{
                    char tmp_buf[20];
                    DEBUG_PRINT("SysPhysicalMemory: Deq=");
                    DEBUG_PRINT(ltoa(deq, tmp_buf, 16));
                    DEBUG_PRINT("\r\n");
            }*/

            // Ensure allocations required to be 32-bit fit entirely below 4GiB
            // (both the start address and the end of the requested range).
            if (flags & physmem_alloc_flags_32bit) {
                uint64_t block_addr = GET_ADDR(deq);
                if (block_addr >= PHYS_32BIT_LIMIT ||
                    req_bytes > PHYS_32BIT_LIMIT - block_addr) {
                    insert_queue(deq);
                    continue;
                }
            }

            if ((uint64_t)GET_PG_CNT(deq) >= pg_cnt) {
                uint64_t ret_addr = GET_ADDR(deq);
                uint64_t n_addr = ret_addr + req_bytes;
                int32_t n_pg_cnt = (int32_t)(GET_PG_CNT(deq) - pg_cnt);
                if (n_pg_cnt > 0)
                    insert_queue_front(BUILD_ENTRY(n_addr, n_pg_cnt));

                free_mem -= size;

#ifdef PHYSMEM_DEBUG_VERBOSE_HIGH
                {
                    char tmp_buf[20];
                    DEBUG_PRINT("SysPhysicalMemory: Allocated addr=");
                    DEBUG_PRINT(ltoa(ret_addr, tmp_buf, 16));
                    DEBUG_PRINT("\r\n");
                }
#endif

                intptr_t (*zero_fn)(intptr_t, size_t, vmem_flags_t) = NULL;
                if (flags & physmem_alloc_flags_zero) {
                    if (vmem_phystovirt_fn == NULL) {
                        vmem_phystovirt_fn =
                            (intptr_t (*)(intptr_t, size_t, vmem_flags_t))
                                elf_resolvefunction("vmem_phystovirt");
                        if (vmem_phystovirt_fn == NULL)
                            PANIC("SysPhysicalMemory: vmem_phystovirt unavailable.");
                    }
                    zero_fn = vmem_phystovirt_fn;
                }

                local_spinlock_unlock(&physmem_lock);
                sti(cli_state);

                if (zero_fn != NULL) {
                    uint8_t *virt = (uint8_t *)zero_fn(
                        (intptr_t)ret_addr, size,
                        vmem_flags_cachewriteback | vmem_flags_kernel |
                            vmem_flags_rw);
                    memset(virt, 0, size);
                }

                return ret_addr;
            } else
                insert_queue(deq);
        }
        compact_queue();
    }

    local_spinlock_unlock(&physmem_lock);
    sti(cli_state);
    return PHYSMEM_NO_ALLOC;
}

int physmem_init() {
    //TODO: use registry to allocate memory for the queue, ensuring enough is available
    // initialize allocator as normal
    mem_size = 0;
    if (registry_readkey_uint("HW/BOOTINFO", "MEMSIZE", &mem_size) !=
            CS_OK)
        PANIC("Failed to read registry.");

    // Compute the number of bits
    int32_t btm_sz = ALIGN_UP(mem_size, BTM_LEVEL) / BTM_LEVEL;
    //TODO: queue size becomes large with memory size increase, figure out how to keep it manageable
    //TODO: also fix memsize calculation so it reflects usable memory size, rather than address space size

    // Allocate the blocks
    if (queue_init(&btm_level,
                   btm_sz / 2 + 1) !=
            0) // Worst case requires half the number of entries as are pages
        PANIC("Queue init failure!");

    // parse each memory map entry and free the regions
    {
        uint64_t entry_cnt = 0;
        if (registry_readkey_uint("HW/PHYS_MEM", "ENTRY_COUNT", &entry_cnt) !=
                CS_OK)
            PANIC("Failed to read registry.");

        for (uint64_t i = 0; i < entry_cnt; i++) {
            char idx_str[10];
            char key_str[256] = "HW/PHYS_MEM/";
            char *key_idx = strncat(key_str, itoa(i, idx_str, 16), 255);

            uint64_t addr = 0;
            uint64_t len = 0;

            if (registry_readkey_uint(key_str, "ADDR", &addr) != CS_OK)
                PANIC("Failed to read registry.");

            if (registry_readkey_uint(key_str, "LEN", &len) != CS_OK)
                PANIC("Failed to read registry.");



            if (len % BTM_LEVEL != 0)
                len -= len % BTM_LEVEL;

            addr = ALIGN_UP(addr, BTM_LEVEL);

#ifdef PHYSMEM_DEBUG_VERBOSE_MID
            {
                char tmp_buf[20];
                DEBUG_PRINT("SysPhysicalMemory: Free zones, addr=");
                DEBUG_PRINT(ltoa(addr, tmp_buf, 16));
                DEBUG_PRINT(" len=");
                DEBUG_PRINT(itoa((int)len, tmp_buf, 16));
                DEBUG_PRINT("\r\n");
            }
#endif

            //if(addr <= initrd_addr && addr + len >= initrd_addr + initrd_len) {
            //    if(initrd_addr > addr) physmem_free(addr, initrd_addr - addr);
            //    if(initrd_addr + initrd_len < addr + len) physmem_free(initrd_addr + initrd_len, (addr + len) - (initrd_addr + initrd_len));
            //}else
            physmem_free(addr, len);

        }
    }

    data_multiple = 1;
    instr_multiple = 1;
    pagetable_multiple = 1;
    // TODO: Load these with actual data

    return 0;
}
