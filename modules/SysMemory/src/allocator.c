/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include <cardinal/local_spinlock.h>

#include "SysVirtualMemory/vmem.h"
#include "SysPhysicalMemory/phys_mem.h"

// Node header size is a multiple of 16 so data[] stays 16-byte aligned (the
// chunk base from vmem_phystovirt is page-aligned, and splits advance by a
// 16-byte-aligned payload size).
typedef struct mem_node
{
    struct mem_node *next;
    uint64_t len;
    uintptr_t phys_base;
    size_t chunk_size;
    struct mem_node *chunk;
    uint8_t isFree;
    uint8_t pad[7];
    uint8_t data[0];
} mem_node_t;

_Static_assert(sizeof(mem_node_t) % 16 == 0,
               "mem_node_t header must keep data 16-byte aligned");

static mem_node_t *root = NULL;
static _Atomic uint32_t node_cnt = 0;
//Guards the shared free list across cores. cli() only blocks local-core
//preemption; this lock blocks concurrent malloc/free on other cores. Always
//taken after cli() so an interrupt on this core cannot deadlock against itself.
static int alloc_lock = 0;

//Lock-free allocation core. Callers MUST already hold alloc_lock (taken after
//cli()). Factored out so realloc can malloc/free while holding the lock once,
//without recursively re-acquiring alloc_lock.
static void *malloc_unlocked(size_t sz)
{
    if (sz == 0)
        return NULL;

    //Align size with 16 bytes, so all allocations are 16-byte aligned
    if (sz > (~(size_t)0) - 15)
        return NULL;
    sz = (sz + 15) & ~(size_t)15;

    //Search list for best fitting free region
    mem_node_t *cur_best_fit = NULL;
    mem_node_t *iter = root;
    while (iter != NULL)
    {
        if (iter->isFree && iter->len >= sz)
        {
            if (cur_best_fit != NULL)
            {
                if (iter->len < cur_best_fit->len)
                    cur_best_fit = iter;
            }
            else
                cur_best_fit = iter;
        }
        iter = iter->next;
    }

    //If none found, allocate a new set of pages
    if (cur_best_fit == NULL)
    {
        //allocate new page set, checking for size arithmetic overflow
        if (sz > (~(size_t)0) - sizeof(mem_node_t))
            return NULL;
        size_t alloc_sz = sz + sizeof(mem_node_t);
        if (alloc_sz > (~(size_t)0) - ((size_t)KiB(4) - 1))
            return NULL;
        alloc_sz = (alloc_sz + ((size_t)KiB(4) - 1)) & ~((size_t)KiB(4) - 1);

        uintptr_t phys = physmem_alloc(0, 0, physmem_alloc_flags_data, alloc_sz);
        if (phys == PHYSMEM_NO_ALLOC)
        {
            //Out of physical memory: fail the allocation gracefully.
            return NULL;
        }

        //setup a mem_node_t at the top
        mem_node_t *n_node = (mem_node_t *)vmem_phystovirt(phys, alloc_sz, vmem_flags_cachewriteback | vmem_flags_kernel | vmem_flags_rw);
        n_node->next = NULL;
        n_node->len = (uint64_t)(alloc_sz - sizeof(mem_node_t));
        n_node->phys_base = phys;
        n_node->chunk_size = alloc_sz;
        n_node->chunk = n_node;
        n_node->isFree = false;

        cur_best_fit = n_node;
        node_cnt++;

        //insert the node into the list
        if (root == NULL)
        {
            root = n_node;
        }
        else
        {
            n_node->next = root->next;
            root->next = n_node;
        }
    }

    if (cur_best_fit->len - (uint64_t)sz > (uint64_t)sizeof(mem_node_t))
    {
        //Create a new free node with the remaining memory
        mem_node_t *n_node = (mem_node_t *)(cur_best_fit->data + sz);
        n_node->next = NULL;
        n_node->len = cur_best_fit->len - sz - sizeof(mem_node_t);
        n_node->phys_base = cur_best_fit->phys_base;
        n_node->chunk_size = cur_best_fit->chunk_size;
        n_node->chunk = cur_best_fit->chunk;
        n_node->isFree = true;

        node_cnt++;

        //insert the node into the list
        n_node->next = cur_best_fit->next;
        cur_best_fit->next = n_node;

        //shrink the best fit node to fully fit
        cur_best_fit->len = sz;
    }

    cur_best_fit->isFree = false;
    return cur_best_fit->data;
}

void *WEAK malloc(size_t sz)
{
    if (sz == 0)
        return NULL;

    int cli_state = cli();
    local_spinlock_lock(&alloc_lock);

    void *retAddr = malloc_unlocked(sz);

    local_spinlock_unlock(&alloc_lock);
    sti(cli_state);

    return retAddr;
}

static void remove_node(mem_node_t *node)
{
    if (node == NULL)
        return;

    if (root == node)
    {
        root = node->next;
        return;
    }

    mem_node_t *iter = root;
    while (iter != NULL && iter->next != node)
        iter = iter->next;

    if (iter != NULL)
        iter->next = node->next;
}

//Merge `desc` with an adjacent free node belonging to the same physical chunk.
//Returns the surviving node, or NULL if no merge was possible. Only nodes from
//the same chunk are coalesced so a chunk can later be identified and returned
//to SysPhysicalMemory as a whole.
static mem_node_t *merge_adjacent(mem_node_t *desc)
{
    uint8_t *next_addr =
        (uint8_t *)desc + sizeof(mem_node_t) + (size_t)desc->len;

    for (mem_node_t *iter = root; iter != NULL; iter = iter->next)
    {
        if (iter != desc && iter->isFree && iter->chunk == desc->chunk &&
            (uint8_t *)iter == next_addr)
        {
            desc->len += (uint64_t)sizeof(mem_node_t) + iter->len;
            remove_node(iter);
            if (node_cnt > 0)
                node_cnt--;
            return desc;
        }
    }

    for (mem_node_t *iter = root; iter != NULL; iter = iter->next)
    {
        if (iter != desc && iter->isFree && iter->chunk == desc->chunk &&
            (uint8_t *)iter + sizeof(mem_node_t) + (size_t)iter->len ==
                (uint8_t *)desc)
        {
            iter->len += (uint64_t)sizeof(mem_node_t) + desc->len;
            remove_node(desc);
            if (node_cnt > 0)
                node_cnt--;
            return iter;
        }
    }

    return NULL;
}

static void reclaim_chunk_if_empty(mem_node_t *node)
{
    if (!node->isFree || node != node->chunk)
        return;
    if ((uint64_t)sizeof(mem_node_t) + node->len !=
        (uint64_t)node->chunk_size)
        return;

    uintptr_t phys = node->phys_base;
    size_t chunk_size = node->chunk_size;

    remove_node(node);
    if (node_cnt > 0)
        node_cnt--;
    physmem_free(phys, chunk_size);
}

static void coalesce_node(mem_node_t *desc)
{
    bool merged = true;
    while (merged)
    {
        mem_node_t *survivor = merge_adjacent(desc);
        if (survivor != NULL)
            desc = survivor;
        else
            merged = false;
    }

    reclaim_chunk_if_empty(desc);
}

static void *doublefree_addr = NULL;
void print_free_addr()
{
    char tmp[20];
    DEBUG_PRINT("At ");
    DEBUG_PRINT(ltoa((uint64_t)doublefree_addr, tmp, 16));
    DEBUG_PRINT("\r\n");
}

//Lock-free deallocation core. Callers MUST already hold alloc_lock.
static void free_unlocked(void *sz)
{
    if (sz == NULL)
        return;

    //access the node info
    mem_node_t *desc = (mem_node_t *)((intptr_t)sz - sizeof(mem_node_t));

    //Mark the remaining space as available
    if (desc->isFree)
    {
        doublefree_addr = __builtin_return_address(0);
        PANIC("Double free detected.");
    }

    desc->isFree = true;

    //Coalesce with neighbouring free blocks and return a fully-free chunk to
    //the physical allocator.
    coalesce_node(desc);
}

void WEAK free(void *sz)
{
    if (sz == NULL)
        return;

    int cli_state = cli();
    local_spinlock_lock(&alloc_lock);

    free_unlocked(sz);

    local_spinlock_unlock(&alloc_lock);
    sti(cli_state);
}

void *WEAK realloc(void *ptr, size_t size)
{
    //Match standard / bootstrap realloc semantics.
    if (ptr == NULL)
        return malloc(size);

    int cli_state = cli();
    local_spinlock_lock(&alloc_lock);

    if (size == 0)
    {
        free_unlocked(ptr);
        local_spinlock_unlock(&alloc_lock);
        sti(cli_state);
        return NULL;
    }

    if (size > (~(size_t)0) - 15)
    {
        local_spinlock_unlock(&alloc_lock);
        sti(cli_state);
        return NULL;
    }

    //Round up exactly like malloc_unlocked so the in-place comparison matches
    //the size the original allocation was actually rounded to.
    size_t req = (size + 15) & ~(size_t)15;

    //Recover the existing block's size from its node metadata.
    mem_node_t *desc = (mem_node_t *)((intptr_t)ptr - sizeof(mem_node_t));
    size_t old_len = (size_t)desc->len;

    //If the existing block already satisfies the request, keep it in place.
    //(No splitting on shrink: the allocator only ever tracks whole-node sizes,
    //so leaving the slack avoids fragmenting the node list.)
    if (old_len >= req)
    {
        local_spinlock_unlock(&alloc_lock);
        sti(cli_state);
        return ptr;
    }

    //Otherwise allocate a new block, copy the old contents, free the old.
    void *n = malloc_unlocked(size);
    if (n == NULL)
    {
        //Allocation failed: leave the old block intact, per C realloc semantics.
        local_spinlock_unlock(&alloc_lock);
        sti(cli_state);
        return NULL;
    }

    memcpy(n, ptr, old_len);
    free_unlocked(ptr);

    local_spinlock_unlock(&alloc_lock);
    sti(cli_state);
    return n;
}
