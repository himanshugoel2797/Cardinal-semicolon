/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include "kvs.h"

#include <hash.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

static int kvs_current_owner(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    return (int)(b >> 24); // initial APIC id
}

static void kvs_destroy_list(kvs_t *head);

static void kvs_free_node(kvs_t *r) {
    if (r->val_type == kvs_val_str && r->str != NULL)
        free(r->str);
    free(r);
}

static void kvs_release_node(kvs_t *r) {
    if (r == NULL)
        return;
    if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (r->val_type == kvs_val_child && r->child != NULL) {
            kvs_t *c = r->child;
            r->child = NULL;
            kvs_destroy_list(c);
        }
        kvs_free_node(r);
    }
}

// Drop the tree/list owner reference from every node in a list.  Nodes still
// referenced by a caller handle survive (detached from the list so iteration
// terminates safely) until kvs_release() drops their last reference.
static void kvs_destroy_list(kvs_t *head) {
    kvs_t *cur = head;
    while (cur != NULL) {
        kvs_t *next = cur->next;
        cur->next = NULL;
        if (cur->val_type == kvs_val_child && cur->child != NULL) {
            kvs_t *c = cur->child;
            cur->child = NULL;
            kvs_destroy_list(c);
        }
        kvs_release_node(cur);
        cur = next;
    }
}

void kvs_retain(kvs_t *r) {
    if (r != NULL)
        __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
}

void kvs_release(kvs_t *r) {
    kvs_release_node(r);
}

int kvs_create(kvs_t **r NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    kvs_t *k = malloc(sizeof(kvs_t));
    if (k == NULL)
        return kvs_error_outofmemory;

    memset(k->key, 0, sizeof(k->key));
    k->owner_locked = false;
    k->lock_owner = -1;
    k->refs = 1;
    k->key_hash = 0;
    k->val_type = kvs_val_uninit;
    k->u_val = 0; // zero the whole union (pointer/bool/int variants)
    k->next = NULL;
    *r = k;
    return kvs_ok;
}

int kvs_islocked(kvs_t *r NULLABLE, bool *status) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (status == NULL)
        return kvs_error_invalidargs;

    *status = r->owner_locked;
    return kvs_ok;
}

int kvs_lockentry(kvs_t *r NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (r->owner_locked)
        return kvs_error_exists;

    r->lock_owner = kvs_current_owner();
    r->owner_locked = true;
    return kvs_ok;
}

int kvs_unlockentry(kvs_t *r NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (!r->owner_locked)
        return kvs_error_notfound;

    if (r->lock_owner != kvs_current_owner())
        return kvs_error_invalidargs;

    r->owner_locked = false;
    r->lock_owner = -1;
    return kvs_ok;
}

static int kvs_add_internal(kvs_t *r NULLABLE, const char *key, void *val,
                            kvs_val_type val_type) {

    if (r == NULL || key == NULL)
        return kvs_error_invalidargs;

    if (kvs_find(r, key, NULL) == kvs_ok)
        return kvs_error_exists;

    size_t keylen = strnlen(key, key_len);
    if (keylen >= key_len)
        keylen = key_len - 1;
    uint32_t key_hash = fnv1a_hash(key, keylen);

    kvs_t *v = malloc(sizeof(kvs_t));
    if (v == NULL)
        return kvs_error_outofmemory;

    // common's strncpy pads but does not guarantee termination if the source
    // fills the buffer; copy explicitly and terminate.
    memcpy(v->key, key, keylen);
    v->key[keylen] = '\0';
    v->owner_locked = false;
    v->lock_owner = -1;
    v->refs = 1;
    v->key_hash = key_hash;
    v->val_type = val_type;
    v->ptr = val;

    v->next = r->next;
    r->next = v;

    return kvs_ok;
}

int kvs_add_sint(kvs_t *r, const char *key, int64_t sval) {
    return kvs_add_internal(r, key, (void *)sval, kvs_val_sint);
}

int kvs_add_bool(kvs_t *r, const char *key, bool sval) {
    return kvs_add_internal(r, key, (void *)(uint64_t)sval, kvs_val_bool);
}

int kvs_add_uint(kvs_t *r NULLABLE, const char *key, uint64_t uval) {
    return kvs_add_internal(r, key, (void *)uval, kvs_val_uint);
}

int kvs_add_str(kvs_t *r NULLABLE, const char *key, char *strval NULLABLE) {
    return kvs_add_internal(r, key, (void *)strval, kvs_val_str);
}

int kvs_add_ptr(kvs_t *r NULLABLE, const char *key, void *ptrval NULLABLE) {
    return kvs_add_internal(r, key, (void *)ptrval, kvs_val_ptr);
}

int kvs_add_child(kvs_t *r NULLABLE, const char *key,
                  kvs_t *childval NULLABLE) {
    return kvs_add_internal(r, key, (void *)childval, kvs_val_child);
}

int kvs_next(kvs_t **r NULLABLE) {
    if (r != NULL && *r != NULL && (*r)->next != NULL) {
        *r = (*r)->next;
        return kvs_ok;
    }
    return kvs_error_notfound;
}

static int kvs_get_internal(kvs_t *r NULLABLE, uint64_t *key, kvs_val_type valType) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (key == NULL)
        return kvs_error_invalidargs;

    if (r->val_type != valType)
        return kvs_error_invalidargs;

    *key = r->u_val;
    return kvs_ok;
}

int kvs_get_key(kvs_t *r NULLABLE, char *key NULLABLE, size_t cap) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (key == NULL || cap == 0)
        return kvs_error_invalidargs;

    size_t len = strnlen(r->key, key_len);
    if (len >= cap) {
        // Never overflow the caller's buffer; copy a truncated, terminated
        // prefix and report the error so the caller knows it did not fit.
        memcpy(key, r->key, cap - 1);
        key[cap - 1] = '\0';
        return kvs_error_invalidargs;
    }
    memcpy(key, r->key, len);
    key[len] = '\0';
    return kvs_ok;
}

int kvs_get_ptr(kvs_t *r NULLABLE, uintptr_t *key NULLABLE) {
    return kvs_get_internal(r, (uint64_t *)key, kvs_val_ptr);
}

int kvs_get_uint(kvs_t *r NULLABLE, uint64_t *key NULLABLE) {
    return kvs_get_internal(r, (uint64_t *)key, kvs_val_uint);
}

int kvs_get_bool(kvs_t *r NULLABLE, bool *key NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (key == NULL)
        return kvs_error_invalidargs;

    if (r->val_type != kvs_val_bool)
        return kvs_error_invalidargs;

    *key = r->b_val;
    return kvs_ok;
}

int kvs_get_sint(kvs_t *r NULLABLE, int64_t *key NULLABLE) {
    return kvs_get_internal(r, (uint64_t *)key, kvs_val_sint);
}

int kvs_get_str(kvs_t *r NULLABLE, char **key NULLABLE) {
    return kvs_get_internal(r, (uint64_t *)key, kvs_val_str);
}

int kvs_get_child(kvs_t *r NULLABLE, kvs_t **key NULLABLE) {
    return kvs_get_internal(r, (uint64_t *)key, kvs_val_child);
}

static int kvs_set_internal(kvs_t *r NULLABLE, uint64_t key, kvs_val_type valType) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (r->val_type != valType)
        return kvs_error_invalidargs;

    r->u_val = key;
    return kvs_ok;
}

int kvs_set_key(kvs_t *r NULLABLE, char *key NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (key == NULL)
        return kvs_error_invalidargs;

    size_t keylen = strnlen(key, key_len);
    if (keylen >= key_len)
        keylen = key_len - 1;
    memcpy(r->key, key, keylen);
    r->key[keylen] = '\0';
    // Keep the lookup hash in sync with the new key, otherwise a renamed entry
    // becomes unfindable / leaves a stale hash in the directory chain.
    r->key_hash = fnv1a_hash(r->key, keylen);
    return kvs_ok;
}

int kvs_set_ptr(kvs_t *r NULLABLE, uintptr_t key NULLABLE) {
    return kvs_set_internal(r, (uint64_t)key, kvs_val_ptr);
}

int kvs_set_uint(kvs_t *r NULLABLE, uint64_t key NULLABLE) {
    return kvs_set_internal(r, key, kvs_val_uint);
}

int kvs_set_bool(kvs_t *r NULLABLE, bool key NULLABLE) {
    return kvs_set_internal(r, (uint64_t)key, kvs_val_bool);
}

int kvs_set_sint(kvs_t *r NULLABLE, int64_t key NULLABLE) {
    return kvs_set_internal(r, (uint64_t)key, kvs_val_sint);
}

int kvs_set_str(kvs_t *r NULLABLE, char *key NULLABLE) {
    return kvs_set_internal(r, (uint64_t)key, kvs_val_str);
}

int kvs_find(kvs_t *r NULLABLE, const char *key, kvs_t **res) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (key == NULL)
        return kvs_error_invalidargs;

    size_t keylen = strnlen(key, key_len);
    uint32_t key_hash = fnv1a_hash(key, keylen);

    kvs_t *iter = r;
    do {
        if (iter->key_hash == key_hash && iter->val_type != kvs_val_uninit) {
            size_t iterlen = strnlen(iter->key, key_len);
            if (iterlen == keylen && memcmp(key, iter->key, keylen) == 0) {
                if (res != NULL)
                    *res = iter;
                return kvs_ok;
            }
        }
        iter = iter->next;
    } while (iter != NULL);

    return kvs_error_notfound;
}

int kvs_get_type(kvs_t *idx NULLABLE,
                 kvs_val_type *val_type NULLABLE) {
    if (idx == NULL)
        return kvs_error_invalidargs;

    if (val_type == NULL)
        return kvs_error_invalidargs;

    *val_type = idx->val_type;
    return kvs_ok;
}

static void kvs_detach_and_release(kvs_t *idx) {
    idx->next = NULL;
    if (idx->val_type == kvs_val_child && idx->child != NULL) {
        kvs_t *c = idx->child;
        idx->child = NULL;
        kvs_destroy_list(c);
    }
    kvs_release_node(idx);
}

int kvs_remove(kvs_t *r NULLABLE, kvs_t *idx NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    if (idx == NULL)
        return kvs_error_invalidargs;

    if (idx->owner_locked)
        return kvs_error_invalidargs;

    if (r->next == idx) {
        r->next = idx->next;
        kvs_detach_and_release(idx);
        return kvs_ok;
    }

    kvs_t *iter = r;
    do {
        iter = iter->next;
        if (iter == NULL)
            return kvs_error_notfound;
    } while (iter->next != idx);

    iter->next = idx->next;
    kvs_detach_and_release(idx);
    return kvs_ok;
}

int kvs_delete(kvs_t *r NULLABLE) {
    if (r == NULL)
        return kvs_error_invalidargs;

    kvs_destroy_list(r);
    return kvs_ok;
}

int kvs_walk_path(kvs_t *root, int *lock, int max_keylen,
                  const char *path, kvs_t **out) {
    char kvs_key[key_len];

    if (root == NULL || lock == NULL || path == NULL || out == NULL)
        return CS_INVALIDARG;

    *out = NULL;
    if (max_keylen <= 0 || max_keylen >= key_len)
        max_keylen = key_len - 1;

    if (path[0] == '\0') {
        *out = root;
        return CS_OK;
    }

    local_spinlock_lock(lock);
    const char *part = path;
    for (;;) {
        const char *slash = strchr(part, '/');
        size_t plen = (slash != NULL) ? (size_t)(slash - part) : strlen(part);
        if (plen == 0 || plen > (size_t)max_keylen || plen >= key_len) {
            local_spinlock_unlock(lock);
            return CS_DNE;
        }

        memcpy(kvs_key, part, plen);
        kvs_key[plen] = '\0';

        kvs_t *ent = NULL;
        if (kvs_find(root, kvs_key, &ent) != kvs_ok) {
            local_spinlock_unlock(lock);
            return CS_DNE;
        }

        kvs_t *child = NULL;
        if (kvs_get_child(ent, &child) != kvs_ok || child == NULL) {
            // A scalar value cannot be traversed as a directory component.
            local_spinlock_unlock(lock);
            return CS_TYPEMISMATCH;
        }
        root = child;

        if (slash == NULL)
            break;
        part = slash + 1;
        if (*part == '\0') {
            local_spinlock_unlock(lock);
            return CS_DNE;
        }
    }
    local_spinlock_unlock(lock);

    *out = root;
    return CS_OK;
}
