/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include <stdqueue.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <cardinal/local_spinlock.h>

int queue_init(queue_t *q, int32_t sz)
{
    if (q == NULL || sz <= 0)
        return -1;

    q->queue = malloc((size_t)sz * sizeof(uint64_t));

    if (q->queue == NULL)
        return -1;

    memset(q->queue, 0, (size_t)sz * sizeof(uint64_t));

    q->size = sz;
    __atomic_store_n(&q->ent_cnt, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&q->head, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&q->tail, 0, __ATOMIC_RELAXED);

    return 0;
}

void queue_fini(queue_t *q)
{
    if (q == NULL)
        return;

    free(q->queue);
    q->size = 0;
}

int32_t queue_size(queue_t *q)
{
    if (q == NULL)
        return 0;

    return q->size;
}

int32_t queue_entcnt(queue_t *q)
{
    if (q == NULL)
        return 0;

    return __atomic_load_n(&q->ent_cnt, __ATOMIC_ACQUIRE);
}

bool queue_full(queue_t *q)
{
    return queue_entcnt(q) == queue_size(q);
}

bool queue_tryenqueue(queue_t *q, uint64_t val)
{
    if (q == NULL)
        return false;

    int32_t curTail = __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE);
    int32_t curHead = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
    if (curHead == (curTail + 1) % q->size)
        return false;

    q->queue[curTail] = val;
    __atomic_store_n(&q->tail, (curTail + 1) % q->size, __ATOMIC_RELEASE);
    __atomic_fetch_add(&q->ent_cnt, 1, __ATOMIC_RELAXED);

    return true;
}

bool queue_tryenqueue_front(queue_t *q, uint64_t val)
{
    if (q == NULL)
        return false;

    int32_t curTail = __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE);
    int32_t curHead = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
    if (curHead == (curTail + 1) % q->size)
        return false;

    int32_t newHead;
    if (curHead > 0)
        newHead = (curHead - 1) % q->size;
    else
        newHead = (q->size - 1);

    q->queue[newHead] = val;
    __atomic_store_n(&q->head, newHead, __ATOMIC_RELEASE);
    __atomic_fetch_add(&q->ent_cnt, 1, __ATOMIC_RELAXED);

    return true;
}

bool queue_trydequeue(queue_t *q, uint64_t *val)
{
    if (q == NULL)
        return false;

    int32_t curHead = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
    int32_t curTail = __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE);
    if (curHead == curTail)
        return false;

    *val = q->queue[curHead];
    q->queue[curHead] = 0;

    __atomic_store_n(&q->head, (curHead + 1) % q->size, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&q->ent_cnt, 1, __ATOMIC_RELAXED);

    return true;
}

bool queue_peek(queue_t *q, uint64_t *val)
{
    if (q == NULL)
        return false;

    int32_t curHead = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
    int32_t curTail = __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE);
    if (curHead == curTail)
        return false;

    *val = q->queue[curHead];
    return true;
}