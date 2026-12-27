/**
 * Copyright (c) 2017 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */
#include "kvs.h"
#include "obj.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <cardinal/local_spinlock.h>

static kvs_t *kern_registry;
static int kern_lock = 0;

static bool valid_key_name(const char *name, size_t maxlen) {
    if (name == NULL)
        return false;
    size_t n = strnlen(name, maxlen);
    return n > 0 && n < maxlen;
}

static cs_error obj_walk_locked(const char *path, kvs_t **out) {
    if (path == NULL || out == NULL)
        return CS_INVALIDARG;

    *out = NULL;
    if (kern_registry == NULL)
        return CS_DNE;

    if (path[0] == '\0') {
        *out = kern_registry;
        return CS_OK;
    }

    kvs_t *cur = kern_registry;
    const char *part = path;
    for (;;) {
        const char *slash = strchr(part, '/');
        size_t plen = (slash != NULL) ? (size_t)(slash - part) : strlen(part);
        if (plen == 0 || plen >= MAX_OBJ_KEYLEN)
            return CS_DNE;

        char key[MAX_OBJ_KEYLEN];
        memcpy(key, part, plen);
        key[plen] = '\0';

        kvs_t *ent = NULL;
        if (kvs_find(cur, key, &ent) != kvs_ok)
            return CS_DNE;

        kvs_t *child = NULL;
        if (kvs_get_child(ent, &child) != kvs_ok || child == NULL)
            return CS_TYPEMISMATCH;
        cur = child;

        if (slash == NULL)
            break;
        part = slash + 1;
        if (*part == '\0')
            return CS_DNE;
    }

    *out = cur;
    return CS_OK;
}

static cs_error copy_string_value(const char *src, char *val, size_t *val_len) {
    if (val == NULL && val_len == NULL)
        return CS_INVALIDARG;
    if (val != NULL && val_len == NULL)
        return CS_INVALIDARG;
    if (src == NULL)
        return CS_FAILURE;

    size_t srclen = strlen(src);
    if (val != NULL) {
        size_t cap = *val_len;
        if (cap > 0) {
            size_t copy = MIN(srclen, cap - 1);
            memcpy(val, src, copy);
            val[copy] = '\0';
        }
    }
    *val_len = srclen;
    return CS_OK;
}

cs_error obj_createdirectory(const char *path, const char *dirname)
{
    kvs_t *parent_kvs = NULL;
    kvs_t *n_kvs = NULL;

    if (path == NULL)
        return CS_INVALIDARG;

    if (!valid_key_name(dirname, MAX_OBJ_KEYLEN))
        return CS_INVALIDARG;

    DEBUG_PRINT("[SysReg] CreateDirectory: ");
    DEBUG_PRINT(path);
    DEBUG_PRINT("/");
    DEBUG_PRINT(dirname);
    DEBUG_PRINT("\r\n");

    local_spinlock_lock(&kern_lock);
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    // Check if the requested directory already exists
    if (kvs_find(parent_kvs, dirname, NULL) == kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_EXISTS;
    }

    // Create and add the new directory
    if (kvs_create(&n_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }

    if (kvs_add_child(parent_kvs, dirname, n_kvs) != kvs_ok) {
        kvs_delete(n_kvs);
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }

    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_addkey_uint(const char *path, const char *keyname, uint64_t val)
{
    if (path == NULL || !valid_key_name(keyname, MAX_OBJ_KEYLEN))
        return CS_INVALIDARG;

    DEBUG_PRINT("[SysReg] AddKeyUInt: ");
    DEBUG_PRINT(path);
    DEBUG_PRINT("/");
    DEBUG_PRINT(keyname);
    DEBUG_PRINT("\r\n");

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err == CS_OK)
        err = (kvs_add_uint(parent_kvs, keyname, val) == kvs_ok) ? CS_OK : CS_FAILURE;
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_addkey_ptr(const char *path, const char *keyname, uintptr_t val)
{
    if (path == NULL || !valid_key_name(keyname, MAX_OBJ_KEYLEN))
        return CS_INVALIDARG;

    DEBUG_PRINT("[SysReg] AddKeyPtr: ");
    DEBUG_PRINT(path);
    DEBUG_PRINT("/");
    DEBUG_PRINT(keyname);
    DEBUG_PRINT("\r\n");

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err == CS_OK)
        err = (kvs_add_ptr(parent_kvs, keyname, (void *)val) == kvs_ok) ? CS_OK : CS_FAILURE;
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_addkey_int(const char *path, const char *keyname, int64_t val)
{
    if (path == NULL || !valid_key_name(keyname, MAX_OBJ_KEYLEN))
        return CS_INVALIDARG;

    DEBUG_PRINT("[SysReg] AddKeyInt: ");
    DEBUG_PRINT(path);
    DEBUG_PRINT("/");
    DEBUG_PRINT(keyname);
    DEBUG_PRINT("\r\n");

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err == CS_OK)
        err = (kvs_add_sint(parent_kvs, keyname, val) == kvs_ok) ? CS_OK : CS_FAILURE;
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_addkey_str(const char *path, const char *keyname,
                        const char *val)
{
    if (path == NULL || !valid_key_name(keyname, MAX_OBJ_KEYLEN))
        return CS_INVALIDARG;

    if (val == NULL)
        return CS_INVALIDARG;

    // Reserve room for the NUL terminator: kvs stores the bare pointer and
    // obj_readkey_str does strlen() on it, so the stored copy must be
    // terminated or the reader runs off the end of the allocation.
    size_t storelen = MIN((size_t)(MAX_OBJ_STRLEN - 1), strlen(val)) + 1;
    char *strstore = malloc(storelen);
    if (strstore == NULL)
        return CS_FAILURE;

    memcpy(strstore, val, storelen - 1);
    strstore[storelen - 1] = '\0';

    DEBUG_PRINT("[SysReg] AddKeyStr: ");
    DEBUG_PRINT(path);
    DEBUG_PRINT("/");
    DEBUG_PRINT(keyname);
    DEBUG_PRINT("\r\n");

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err == CS_OK)
        err = (kvs_add_str(parent_kvs, keyname, strstore) == kvs_ok) ? CS_OK : CS_FAILURE;
    local_spinlock_unlock(&kern_lock);
    if (err != CS_OK)
        free(strstore);
    return err;
}

cs_error obj_addkey_bool(const char *path, const char *keyname, bool val)
{
    if (path == NULL || !valid_key_name(keyname, MAX_OBJ_KEYLEN))
        return CS_INVALIDARG;

    DEBUG_PRINT("[SysReg] AddKeyBool: ");
    DEBUG_PRINT(path);
    DEBUG_PRINT("/");
    DEBUG_PRINT(keyname);
    DEBUG_PRINT("\r\n");

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err == CS_OK)
        err = (kvs_add_bool(parent_kvs, keyname, val) == kvs_ok) ? CS_OK : CS_FAILURE;
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_readkey_uint(const char *path, const char *keyname,
                          uint64_t *val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_uint) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (val != NULL && kvs_get_uint(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_readkey_ptr(const char *path, const char *keyname,
                         uintptr_t *val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_ptr) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (val != NULL && kvs_get_ptr(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_readkey_int(const char *path, const char *keyname, int64_t *val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_sint) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (val != NULL && kvs_get_sint(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_readkey_str(const char *path, const char *keyname, char *val,
                         size_t *val_len)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;
    if (val == NULL && val_len == NULL)
        return CS_INVALIDARG;
    if (val != NULL && val_len == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_str) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }

    char *strval = NULL;
    if (kvs_get_str(key_kvs, &strval) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }

    err = copy_string_value(strval, val, val_len);
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_readkey_bool(const char *path, const char *keyname, bool *val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_bool) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (val != NULL && kvs_get_bool(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_writekey_uint(const char *path, const char *keyname,
                           uint64_t val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_uint) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (kvs_set_uint(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_writekey_ptr(const char *path, const char *keyname,
                          uintptr_t val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_ptr) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (kvs_set_ptr(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_writekey_int(const char *path, const char *keyname, int64_t val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_sint) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (kvs_set_sint(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_writekey_str(const char *path, const char *keyname, const char *val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    if (val == NULL)
        return CS_INVALIDARG;

    // Duplicate the caller's string (bounded like obj_addkey_str).  kvs only
    // stores the pointer, so storing `val` directly would leave a dangling
    // pointer as soon as a stack/temporary buffer went away.
    size_t storelen = MIN((size_t)(MAX_OBJ_STRLEN - 1), strlen(val)) + 1;
    char *strstore = malloc(storelen);
    if (strstore == NULL)
        return CS_FAILURE;
    memcpy(strstore, val, storelen - 1);
    strstore[storelen - 1] = '\0';

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        free(strstore);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        free(strstore);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        free(strstore);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_str) {
        local_spinlock_unlock(&kern_lock);
        free(strstore);
        return CS_TYPEMISMATCH;
    }

    char *old = NULL;
    (void)kvs_get_str(key_kvs, &old);
    if (kvs_set_str(key_kvs, strstore) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        free(strstore);
        return CS_FAILURE;
    }
    if (old != NULL)
        free(old);
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_writekey_bool(const char *path, const char *keyname, bool val)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    kvs_val_type valtype = kvs_val_uninit;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    if (kvs_get_type(key_kvs, &valtype) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    if (valtype != kvs_val_bool) {
        local_spinlock_unlock(&kern_lock);
        return CS_TYPEMISMATCH;
    }
    if (kvs_set_bool(key_kvs, val) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_FAILURE;
    }
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_removekey(const char *path, const char *keyname)
{
    if (path == NULL || keyname == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *parent_kvs = NULL;
    cs_error err = obj_walk_locked(path, &parent_kvs);
    if (err != CS_OK) {
        local_spinlock_unlock(&kern_lock);
        return err;
    }

    kvs_t *key_kvs = NULL;
    if (kvs_find(parent_kvs, keyname, &key_kvs) != kvs_ok) {
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }

    int kerr = kvs_remove(parent_kvs, key_kvs);
    local_spinlock_unlock(&kern_lock);
    if (kerr == kvs_ok)
        return CS_OK;
    if (kerr == kvs_error_notfound)
        return CS_DNE;
    return CS_FAILURE;
}

cs_error obj_removedirectory(const char *path, const char *dirname)
{
    return obj_removekey(path, dirname);
}

cs_error obj_getdirectory(const char *path, dir_t *dir)
{
    if (path == NULL || dir == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *kvs = NULL;
    cs_error err = obj_walk_locked(path, &kvs);
    if (err == CS_OK && kvs != NULL) {
        kvs_retain(kvs);
        *dir = (dir_t)kvs;
    } else if (err == CS_OK) {
        err = CS_DNE;
    }
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_release_directory(dir_t dir)
{
    if (dir == NULL)
        return CS_INVALIDARG;
    local_spinlock_lock(&kern_lock);
    kvs_release((kvs_t *)dir);
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_next(dir_t *dir)
{
    if (dir == NULL || *dir == NULL)
        return CS_DNE;

    local_spinlock_lock(&kern_lock);
    kvs_t *cur = (kvs_t *)(*dir);
    kvs_t *next = cur->next;
    if (next == NULL) {
        kvs_release(cur);
        *dir = NULL;
        local_spinlock_unlock(&kern_lock);
        return CS_DNE;
    }
    kvs_retain(next);
    kvs_release(cur);
    *dir = (dir_t)next;
    local_spinlock_unlock(&kern_lock);
    return CS_OK;
}

cs_error obj_readlocal_key(dir_t dir, char *keyname, size_t keyname_len)
{
    if (dir == NULL || keyname == NULL || keyname_len == 0)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    int err = kvs_get_key((kvs_t *)dir, keyname, keyname_len);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_DNE;
    return CS_OK;
}

cs_error obj_readlocal_uint(dir_t dir, uint64_t *val)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_get_uint((kvs_t *)dir, val);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_DNE;
    return CS_OK;
}

cs_error obj_readlocal_bool(dir_t dir, bool *val)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_get_bool((kvs_t *)dir, val);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_DNE;
    return CS_OK;
}

cs_error obj_readlocal_ptr(dir_t dir, void **val)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_get_ptr((kvs_t *)dir, (uintptr_t *)val);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_DNE;
    return CS_OK;
}

cs_error obj_readlocal_int(dir_t dir, int64_t *val)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_get_sint((kvs_t *)dir, val);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_DNE;
    return CS_OK;
}

cs_error obj_readlocal_str(dir_t dir, char *val, size_t *val_len)
{
    if (dir == NULL)
        return CS_INVALIDARG;
    if (val == NULL && val_len == NULL)
        return CS_INVALIDARG;
    if (val != NULL && val_len == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    char *strval = NULL;
    int kerr = kvs_get_str((kvs_t *)dir, &strval);
    cs_error err = (kerr == kvs_ok) ? copy_string_value(strval, val, val_len)
                                    : CS_DNE;
    local_spinlock_unlock(&kern_lock);
    return err;
}

cs_error obj_readlocal_dir(dir_t dir, dir_t *val)
{
    if (dir == NULL || val == NULL)
        return CS_INVALIDARG;

    local_spinlock_lock(&kern_lock);
    kvs_t *child = NULL;
    int err = kvs_get_child((kvs_t *)dir, &child);
    if (err == kvs_ok && child != NULL)
        kvs_retain(child);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok || child == NULL)
        return CS_DNE;
    *val = (dir_t)child;
    return CS_OK;
}

cs_error obj_lock(dir_t dir)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_lockentry((kvs_t *)dir);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_FAILURE;
    return CS_OK;
}

cs_error obj_unlock(dir_t dir)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_unlockentry((kvs_t *)dir);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_FAILURE;
    return CS_OK;
}

cs_error obj_islocked(dir_t dir, bool *status)
{
    local_spinlock_lock(&kern_lock);
    int err = kvs_islocked((kvs_t *)dir, status);
    local_spinlock_unlock(&kern_lock);
    if (err != kvs_ok)
        return CS_DNE;
    return CS_OK;
}

void sysobj_register_tests(void);

int module_init() {
    if (kvs_create(&kern_registry) != kvs_ok)
        PANIC("Failed to initialize object store.");
    sysobj_register_tests();
    return 0;
}
