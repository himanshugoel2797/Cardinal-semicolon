/**
 * Copyright (c) 2018 Himanshu Goel
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <cardinal/local_spinlock.h>

#include "SysMP/mp.h"
#include "SysFP/fp.h"
#include "SysPhysicalMemory/phys_mem.h"
#include "SysVirtualMemory/vmem.h"
#include "SysMemory/memory.h"
#include "SysUser/syscall.h"
#include "SysTimer/timer.h"
#include "SysInterrupts/interrupts.h"
#include "SysReg/registry.h"

#include "elf.h"
#include "task_priv.h"
#include "error.h"
#include "cs_syscall.h"

#define MAX_CORES 256

#define USER_ADDR_LIMIT ((uintptr_t)1 << 47)
#define KERNEL_ADDR_MIN ((uintptr_t)0xffff800000000000ULL)
#define TASK_MAX_MAP_SIZE GiB(1)

// thread/process id allocator
static cs_id cur_id = 1;

static int process_count = 0;

// Per-core run queues. Shared-nothing scheduling: a task is created, scheduled,
// and freed by a single owning core, so the cross-core use-after-free of an
// exited task's stack/reg_state that the old global run queue raced on is now
// impossible by construction.
//
// These are plain globals (absolute addresses) -- indexed by a core's sequential
// registration index (core_desc_t.core_idx, NOT its sparse APIC id) -- so any
// core may enqueue work onto another core or look a task up by id. The per-core
// core_desc_t itself lives in gs-relative TLS and is only addressable by its
// owner, so the shareable parts of a queue (its head + lock) must live here.
static process_desc_t *run_queues[MAX_CORES] = {0};
static int rq_locks[MAX_CORES] = {0};
static int registered_cores = 0; // also the next free run-queue index
static int rr_cursor = 0;        // round-robin assignment cursor

// current core description
static TLS core_desc_t *core_descs = NULL;

// The TLS offset of the per-core core_desc_t, allocated ONCE and shared by every
// core. mp_tls_alloc bumps a single global cursor, so it must be called once per
// logical TLS slot -- not once per core. Guarding the call on the (per-core, TLS)
// `core_descs == NULL` would re-run it on every core, handing each core a
// different offset and burning (cores-1) * sizeof(core_desc_t) of the fixed TLS
// block. Instead allocate the offset behind this shared latch; each core then
// resolves the same offset against its own gs base.
static int core_descs_off = -1;
static int core_descs_off_lock = 0;

static TLS core_desc_t *tls_core_descs(void)
{
    local_spinlock_lock(&core_descs_off_lock);
    if (core_descs_off < 0)
        core_descs_off = mp_tls_alloc(sizeof(core_desc_t));
    int off = core_descs_off;
    local_spinlock_unlock(&core_descs_off_lock);
    return (TLS core_desc_t *)mp_tls_get(off);
}

static process_desc_t *current_task(void)
{
    if (core_descs == NULL)
        return NULL;
    return core_descs->cur_task;
}

static bool caller_is_kernel(void)
{
    process_desc_t *cur = current_task();
    return (cur == NULL) || ((cur->permissions & task_permissions_kernel) != 0);
}

// A task may only be manipulated by the kernel, itself, or the task that
// created it. This keeps user-mode syscalls from touching idle/servicescript or
// another process's descriptors.
static bool task_caller_allowed(process_desc_t *target)
{
    if (target == NULL)
        return false;
    process_desc_t *cur = current_task();
    if (cur == NULL)
        return true;
    if ((cur->permissions & task_permissions_kernel) != 0)
        return true;
    if ((target->permissions & task_permissions_kernel) != 0)
        return false;
    if (cur->id == target->id)
        return true;
    return (target->owner_id != 0) && (target->owner_id == cur->id);
}

// Validate that [addr, addr+len) is canonical and mapped in the task's address
// space (or the shared kernel map for kernel addresses). There is no per-page
// read/write query exposed by vmem; callers must keep accesses bounded to the
// validated range.
static bool validate_mapped_range(process_desc_t *task, uintptr_t addr, size_t len)
{
    if (len == 0 || addr == 0)
        return false;
    if (addr + len < addr)
        return false;

    if ((intptr_t)addr < 0)
    {
        if (addr < KERNEL_ADDR_MIN)
            return false;
        if ((intptr_t)(addr + len - 1) >= 0)
            return false;
    }
    else
    {
        if (addr >= USER_ADDR_LIMIT || len > USER_ADDR_LIMIT - addr)
            return false;
    }

    uintptr_t start = addr & ~(uintptr_t)(KiB(4) - 1);
    uintptr_t last = (addr + len - 1) & ~(uintptr_t)(KiB(4) - 1);
    vmem_t *vm = (task != NULL) ? task->mem : NULL;
    for (uintptr_t p = start;; p += KiB(4))
    {
        intptr_t phys = 0;
        if (vmem_virttophys(vm, (intptr_t)p, &phys) != CS_OK)
            return false;
        if (p >= last)
            break;
    }
    return true;
}

// Validate a user-visible pointer: mapped and, when the task is a user task,
// restricted to the lower canonical user half (never a kernel address).
static bool validate_task_range(process_desc_t *task, uintptr_t addr, size_t len, bool write)
{
    (void)write;
    if (task != NULL && (task->permissions & task_permissions_kernel) == 0 &&
        (intptr_t)addr < 0)
        return false;
    return validate_mapped_range(task, addr, len);
}

static bool copy_task_string(process_desc_t *task, const char *src, char *dst, size_t dst_len)
{
    if (src == NULL || dst == NULL || dst_len == 0)
        return false;
    for (size_t i = 0; i + 1 < dst_len; i++)
    {
        if (!validate_task_range(task, (uintptr_t)src + i, 1, false))
            return false;
        dst[i] = src[i];
        if (dst[i] == '\0')
            return true;
    }
    dst[dst_len - 1] = '\0';
    return false;
}

static int task_vmem_flags(process_desc_t *task, task_map_perms_t perms)
{
    int map_perms = 0;
    if (perms & task_map_perm_writeonly)
        map_perms |= vmem_flags_rw;
    if (perms & task_map_perm_execute)
        map_perms |= vmem_flags_exec;
    if (perms & task_map_perm_cachewritethrough)
        map_perms |= vmem_flags_cachewritethrough;
    else if (perms & task_map_perm_cachewriteback)
        map_perms |= vmem_flags_cachewriteback;
    else if (perms & task_map_perm_cachewritecomplete)
        map_perms |= vmem_flags_cachewritecomplete;
    else if (perms & task_map_perm_uncached)
        map_perms |= vmem_flags_uncached;

    if (task->permissions & task_permissions_kernel)
        map_perms |= vmem_flags_kernel;
    else
        map_perms |= vmem_flags_user;
    return map_perms;
}

// Insert a freshly-built task into core `idx`'s run queue.
static void rq_insert(int idx, process_desc_t *t)
{
    int cli_state = cli();
    local_spinlock_lock(&rq_locks[idx]);
    t->owner_core = idx;
    t->next = run_queues[idx];
    run_queues[idx] = t;
    local_spinlock_unlock(&rq_locks[idx]);
    sti(cli_state);
}

// Choose a core to host a newly-created task. Round-robins across the cores that
// have come online so far. While booting single-core (registered_cores == 1)
// everything lands on the BSP, which is required: the boot/servicescript task
// must run on the BSP, and APs only begin pulling work once they register.
static int pick_target_core(void)
{
    int n = __atomic_load_n(&registered_cores, __ATOMIC_ACQUIRE);
    if (n <= 1)
        return 0;
    return __atomic_fetch_add(&rr_cursor, 1, __ATOMIC_RELAXED) % n;
}

// Find a task by id across every core's run queue. On success returns the task
// with its ->lock held (caller must unlock); returns NULL if no such id exists.
// At most one rq_lock is held at a time, and always acquired before ->lock, so
// this cannot deadlock against a core's scheduler (which locks its own rq_lock,
// then a task ->lock).
//
// PRECONDITION: the caller must have interrupts disabled (cli()). This routine
// takes rq_locks[i]; if a timer tick fired on this core while we held our own
// core's rq_lock, task_switch_handler would spin on that same lock with no way
// to make progress -> per-core self-deadlock. All callers cli() first; the
// assert below catches any future caller that forgets.
static process_desc_t *find_task_locked(cs_id id)
{
    // cli() returns the prior IF state and disables interrupts. If interrupts
    // were enabled on entry the precondition is violated; restore and panic.
    int irqs_were_on = cli();
    if (irqs_were_on)
    {
        sti(irqs_were_on);
        PANIC("[SysTaskMgr] find_task_locked called with interrupts enabled.");
    }

    int n = __atomic_load_n(&registered_cores, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
    {
        local_spinlock_lock(&rq_locks[i]);
        for (process_desc_t *it = run_queues[i]; it != NULL; it = it->next)
        {
            if (it->id == id)
            {
                local_spinlock_lock(&it->lock);
                local_spinlock_unlock(&rq_locks[i]);
                return it;
            }
        }
        local_spinlock_unlock(&rq_locks[i]);
    }
    return NULL;
}

static cs_error create_task_core(const char *name, task_permissions_t perms, cs_id *id, int target_core)
{
    if (name == NULL || id == NULL)
        return CS_INVALIDARG;
    if (perms != task_permissions_none && perms != task_permissions_kernel)
        return CS_INVALIDARG;

    cs_id alloc_id = __atomic_fetch_add(&cur_id, 1, __ATOMIC_RELAXED);
    uint8_t *kernel_stack = NULL;

    //Create the process address space and add it to the list
    process_desc_t *proc_info = malloc(sizeof(process_desc_t));
    if (proc_info == NULL)
        return CS_OUTOFMEM;

    memset(proc_info, 0, sizeof(process_desc_t));
    size_t name_len = 0;
    while (name_len + 1 < TASK_NAME_LEN && name[name_len] != '\0')
    {
        proc_info->name[name_len] = name[name_len];
        name_len++;
    }
    proc_info->name[name_len] = '\0';

    DEBUG_PRINT("[SysTaskMgr] Process Created: ");
    DEBUG_PRINT(proc_info->name);
    DEBUG_PRINT("\r\n");

    proc_info->id = alloc_id;
    proc_info->lock = 0;
    process_desc_t *creator = current_task();
    proc_info->owner_id = (creator != NULL) ? creator->id : 0;
    proc_info->state = task_state_uninitialized;
    proc_info->permissions = perms;

    if (vmem_create(&proc_info->mem) != 0)
    {
        free(proc_info);
        return CS_OUTOFMEM;
    }

    //Allocate the kernel level stack
    kernel_stack = malloc(KERNEL_STACK_LEN);
    if (kernel_stack == NULL)
        goto fail;
    proc_info->kernel_stack = kernel_stack + KERNEL_STACK_LEN;

    proc_info->user_stack = NULL;
    proc_info->syscall_data = NULL;

    if (perms == task_permissions_none)
    {
        proc_info->syscall_data = malloc(syscall_getfullstate_size());
        if (proc_info->syscall_data == NULL)
            goto fail;
        syscall_getdefaultstate(proc_info->syscall_data, proc_info->kernel_stack, proc_info->user_stack, NULL);
    }

    proc_info->fpu_state = malloc(fp_platform_getstatesize() + fp_platform_getalign());
    proc_info->fpu_state_unaligned = proc_info->fpu_state;
    if (proc_info->fpu_state == NULL)
        goto fail;

    //Align the FPU state properly
    if ((uintptr_t)proc_info->fpu_state % fp_platform_getalign() != 0)
        proc_info->fpu_state += fp_platform_getalign() - ((uintptr_t)proc_info->fpu_state % fp_platform_getalign());

    fp_platform_getdefaultstate(proc_info->fpu_state);

    proc_info->reg_state = malloc(mp_platform_getstatesize());
    if (proc_info->reg_state == NULL)
        goto fail;
    mp_platform_getdefaultstate(proc_info->reg_state, proc_info->kernel_stack, NULL, NULL, NULL);

    //Assign to a core's run queue
    if (target_core < 0)
        target_core = pick_target_core();
    if (target_core < 0 || target_core >= MAX_CORES)
        target_core = 0;
    rq_insert(target_core, proc_info);

    __atomic_fetch_add(&process_count, 1, __ATOMIC_RELAXED);
    *id = alloc_id;
    return CS_OK;

fail:
    free(proc_info->reg_state);
    free(proc_info->fpu_state_unaligned);
    free(proc_info->syscall_data);
    free(kernel_stack);
    if (proc_info->mem != NULL)
        vmem_destroy(proc_info->mem);
    free(proc_info);
    return CS_OUTOFMEM;
}

cs_error task_create_kernel(const char *name, task_permissions_t perms, cs_id *id)
{
    return create_task_core(name, perms, id, -1);
}

//Create a kernel task pinned to a specific core (its sequential run-queue index,
//0..task_corecount()-1 -- NOT the sparse APIC id). Used by SysTest to fan a
//per-CPU test onto every online core. An out-of-range core falls back to the
//normal round-robin placement.
cs_error task_create_kernel_oncore(const char *name, task_permissions_t perms, int core, cs_id *id)
{
    if (core < 0 || core >= __atomic_load_n(&registered_cores, __ATOMIC_ACQUIRE))
        core = -1;
    return create_task_core(name, perms, id, core);
}

//Number of cores that have joined the scheduler so far (each owns run-queue
//index 0..task_corecount()-1). Grows as APs come online after task_release_aps.
int task_corecount(void)
{
    return __atomic_load_n(&registered_cores, __ATOMIC_ACQUIRE);
}

static void NORETURN kernel_entry_handler(void *handler, void *arg)
{
    ((void(*)(void*))handler)(arg);
    task_end_kernel(task_current());
    while(true)
        task_yield();
}

cs_error task_start_kernel(cs_id id, void *handler, void *arg)
{
    if (handler == NULL)
        return CS_INVALIDARG;

    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }

    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    bool caller_kernel = caller_is_kernel();
    if (!caller_kernel)
    {
        // User callers may only start their own unstarted user task, with a
        // handler that is actually mapped in that task's user address space.
        if (iter->permissions != task_permissions_none ||
            iter->state != task_state_uninitialized ||
            !validate_task_range(iter, (uintptr_t)handler, 1, false))
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_INVALIDARG;
        }
    }
    else if (iter->permissions == task_permissions_none)
    {
        // Kernel callers starting a user task must still supply a mapped user
        // entry point, not a kernel address.
        if ((intptr_t)handler < 0 ||
            !validate_task_range(iter, (uintptr_t)handler, 1, false))
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_INVALIDARG;
        }
    }

    DEBUG_PRINT("[SysTaskMgr] Process Started: ");
    DEBUG_PRINT(iter->name);
    DEBUG_PRINT("\r\n");

    if (iter->permissions == task_permissions_none)
    {
        uintptr_t pmem = physmem_alloc(0, 0, physmem_alloc_flags_data | physmem_alloc_flags_zero, USER_STACK_LEN);
        if (pmem == PHYSMEM_NO_ALLOC)
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_OUTOFMEM;
        }

        cs_error map_err = vmem_map(iter->mem, (intptr_t)0x100000000, (intptr_t)pmem, USER_STACK_LEN,
                                    vmem_flags_cachewriteback | vmem_flags_rw | vmem_flags_user, 0);
        if (map_err != CS_OK)
        {
            physmem_free(pmem, USER_STACK_LEN);
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return map_err;
        }

        iter->user_stack_phys = (intptr_t)pmem;
        iter->user_stack = (uint8_t *)0x100000000;
        iter->user_stack += USER_STACK_LEN - sizeof(struct cardinal_program_setup_params);

        iter->usersetup_params = (struct cardinal_program_setup_params *)vmem_phystovirt(
            iter->user_stack_phys + USER_STACK_LEN - sizeof(struct cardinal_program_setup_params),
            sizeof(struct cardinal_program_setup_params), vmem_flags_cachewriteback | vmem_flags_rw);
        iter->usersetup_params->ver = 1;
        iter->usersetup_params->page_size = KiB(4);
        iter->usersetup_params->argc = 0;
        iter->usersetup_params->pid = iter->id;
        iter->usersetup_params->rng_seed = 0;
        iter->usersetup_params->entry_point = (uintptr_t)handler;
        iter->usersetup_params->envp = NULL;
        iter->usersetup_params->argv = NULL;

        //setup userspace transition
        syscall_getdefaultstate(iter->syscall_data, iter->kernel_stack, iter->user_stack, (void *)handler);
        mp_platform_getdefaultstate(iter->reg_state, iter->kernel_stack, (void *)syscall_touser, iter->user_stack, NULL); //Rebuild stack state
    }
    else
    {
        mp_platform_getdefaultstate(iter->reg_state, iter->kernel_stack, (void*)kernel_entry_handler, handler, arg); //Rebuild stack state
    }
    iter->state = task_state_pending; //Set task to initialized

    local_spinlock_unlock(&iter->lock);
    sti(cli_state);
    return CS_OK;
}

cs_error task_end_kernel(cs_id id)
{
    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }

    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    //Lock is held from find_task_locked
    DEBUG_PRINT("[SysTaskMgr] Process Exited: ");
    DEBUG_PRINT(iter->name);
    DEBUG_PRINT("\r\n");

    iter->state = task_state_exited; //Set task to exited

    local_spinlock_unlock(&iter->lock);
    sti(cli_state);
    return CS_OK;
}

cs_error task_create_syscall(char *name, cs_id *id)
{
    if (name == NULL || id == NULL)
        return CS_INVALIDARG;

    process_desc_t *cur = current_task();
    if (cur != NULL && (cur->permissions & task_permissions_kernel) == 0)
    {
        if (!validate_task_range(cur, (uintptr_t)id, sizeof(cs_id), true))
            return CS_INVALIDARG;

        char kname[TASK_NAME_LEN];
        if (!copy_task_string(cur, name, kname, sizeof(kname)))
            return CS_INVALIDARG;

        cs_id new_id = 0;
        cs_error err = task_create_kernel(kname, task_permissions_none, &new_id);
        if (err != CS_OK)
            return err;
        *id = new_id;
        return CS_OK;
    }

    cs_id new_id = 0;
    cs_error err = task_create_kernel(name, task_permissions_none, &new_id);
    if (err != CS_OK)
        return err;
    *id = new_id;
    return CS_OK;
}

cs_error task_start_syscall(cs_id id, void (*handler)(void *arg), void *arg)
{
    if (handler == NULL)
        return CS_INVALIDARG;
    return task_start_kernel(id, (void *)handler, arg);
}

cs_error task_end_syscall()
{
    int cli_state = cli();
    cs_error retVal = task_end_kernel(task_current());
    sti(cli_state);

    if (retVal == CS_OK)
        while (1)
            task_yield();
    return retVal;
}

cs_error openspecialset_syscall(uint32_t set_id, uint32_t *call_idx)
{
    if (call_idx == NULL)
        return CS_INVALIDARG;
    if (set_id >= SYSCALL_SET_COUNT)
        return CS_INVALIDARG;

    process_desc_t *cur = current_task();
    if (cur != NULL && (cur->permissions & task_permissions_kernel) == 0)
    {
        if (!validate_task_range(cur, (uintptr_t)call_idx, sizeof(uint32_t), true))
            return CS_INVALIDARG;
    }

    void **set = syscall_get_syscallset((int)set_id);
    if (set == NULL)
    {
        // Until a global table of special sets exists, expose the default
        // dispatch table for a newly-opened set instead of storing NULL (which
        // would panic on the next syscall through that set).
        set = syscall_get_syscallset(CS_SYSCALLSET_DEFAULT);
        if (set == NULL)
            return CS_DNE;
    }

    cs_error err = syscall_set_syscallset((int)set_id, set);
    if (err != CS_OK)
        return err;

    *call_idx = set_id;
    return CS_OK;
}

static cs_id alloc_descriptor(process_desc_t *pinfo, descriptor_type_t ntype, descriptor_entry_t **entry)
{
    cs_id id = 0;

    if (entry != NULL)
        *entry = NULL;

    descriptor_entry_t *d = pinfo->descriptors;

    for (int i = 0; i < MAX_DESCRIPTOR_COUNT; i++)
    {
        if (i == MAX_DESCRIPTOR_COUNT - 1 && d[i].type == descriptor_type_unused_entry)
        {
            //Allocate a new descriptor table
            descriptor_entry_t *sub = malloc(sizeof(descriptor_entry_t) * MAX_DESCRIPTOR_COUNT);
            if (sub == NULL)
                return (cs_id)-1;
            memset(sub, 0, sizeof(descriptor_entry_t) * MAX_DESCRIPTOR_COUNT);
            d[i].type = descriptor_type_descriptor_entry;
            d[i].desc_entry = sub;
        }
        if (d[i].type == descriptor_type_descriptor_entry)
        {
            //Follow the chain pointer (always the last slot) into the sub-table.
            //This table held i real descriptors (indices 0..i-1), so the
            //sub-table's ids continue at id + i. Advance id and follow d[i]
            //BEFORE resetting i -- doing i=-1 first would read d[-1] (OOB) and
            //add -1 to id.
            if (d[i].desc_entry == NULL)
                return (cs_id)-1;
            id += i;
            d = d[i].desc_entry;
            i = -1;  //the loop's i++ makes this 0
            continue;
        }
        if (d[i].type == descriptor_type_unused_entry)
        {
            //Valid entry found
            d[i].type = ntype;
            d[i].desc_entry = NULL;
            if (entry != NULL)
                *entry = &d[i];
            return id + i;
        }
    }

    return (cs_id)-1;
}

static descriptor_entry_t *read_descriptor(process_desc_t *pinfo, cs_id id)
{
    cs_id base_id = 0;
    descriptor_entry_t *d = pinfo->descriptors;

    for (int i = 0; i < MAX_DESCRIPTOR_COUNT; i++)
    {
        if (d[i].type == descriptor_type_descriptor_entry)
        {
            //Follow the chain pointer (always the last slot) into the sub-table.
            //Advance base_id by the i real descriptors in this table and follow
            //d[i] BEFORE resetting i -- doing i=-1 first would read d[-1] (OOB).
            if (d[i].desc_entry == NULL)
                return NULL;
            base_id += i;
            d = d[i].desc_entry;
            i = -1;  //the loop's i++ makes this 0
            continue;
        }
        if ((d[i].type != descriptor_type_unused_entry) && (base_id + i == id))
        {
            //Valid entry found
            return &d[i];
        }
    }

    return NULL;
}

//Tear down descriptors directly from the process's own table. This runs outside
//rq_lock/t->lock (from the reclaim drain in idle_task), so it must not call
//find_task_locked/task_unmap/task_freedescriptor (which would relock or, since
//the task has been unlinked from its run queue, fail to find it).
static void destroy_descriptors(process_desc_t *pinfo, descriptor_entry_t *desc_table)
{
    if (desc_table == NULL)
        return;

    for (int i = 0; i < MAX_DESCRIPTOR_COUNT; i++)
    {
        switch (desc_table[i].type)
        {
        case descriptor_type_map_entry:
        {
            map_entry_t *me = desc_table[i].map_entry;
            if (me != NULL)
            {
                if (pinfo->mem != NULL && me->sz != 0)
                {
                    vmem_unmap(pinfo->mem, me->vaddr, me->sz);
                    // Kernel-half mappings are shared by every address space;
                    // invalidate other cores before returning the frame.
                    if (me->vaddr < 0)
                        vmem_shootdown(me->vaddr, me->sz, -1);
                }
                if (me->is_owner && me->sz != 0)
                    physmem_free(me->paddr, me->sz);
                free(me);
            }
            desc_table[i].map_entry = NULL;
            desc_table[i].type = descriptor_type_unused_entry;
        }
        break;
        case descriptor_type_resource_entry:
        {
            resource_entry_t *re = desc_table[i].resource_entry;
            if (re != NULL)
            {
                if (re->action != NULL)
                    re->action(re->state);
                free(re);
            }
            desc_table[i].resource_entry = NULL;
            desc_table[i].type = descriptor_type_unused_entry;
        }
        break;
        case descriptor_type_descriptor_entry:
        {
            descriptor_entry_t *sub = desc_table[i].desc_entry;
            if (sub != NULL)
            {
                destroy_descriptors(pinfo, sub);
                free(sub);
            }
            desc_table[i].desc_entry = NULL;
            desc_table[i].type = descriptor_type_unused_entry;
        }
        break;
        default:
            break;
        }
    }
}

static void destroy_task(process_desc_t *t)
{
    if (t->mem != NULL)
    {
        destroy_descriptors(t, t->descriptors);
        if (t->user_stack != NULL)
        {
            // drain_reclaim only destroys tasks whose address space is no longer
            // active on any core (active_apic == -1), so a local unmap is enough:
            // no core can hold a stale translation for this PML4.
            vmem_unmap(t->mem, 0x100000000, USER_STACK_LEN);
            physmem_free(t->user_stack_phys, USER_STACK_LEN);
        }
        vmem_destroy(t->mem);
        t->mem = NULL;
    }

    free(t->syscall_data);
    free(t->fpu_state_unaligned);
    free(t->reg_state);
    if (t->kernel_stack != NULL)
        free(t->kernel_stack - KERNEL_STACK_LEN);
    free(t);
    __atomic_fetch_sub(&process_count, 1, __ATOMIC_RELAXED);
}

// Global reclaim list drained by the idle task with interrupts enabled and no
// scheduler/task locks held, so descriptor teardown can safely unmap, shoot down
// kernel mappings, free physical frames and run resource callbacks.
static process_desc_t *reclaim_head = NULL;
static int reclaim_lock = 0;

static void enqueue_reclaim(process_desc_t *t)
{
    int cli_state = cli();
    local_spinlock_lock(&reclaim_lock);
    t->next = reclaim_head;
    reclaim_head = t;
    local_spinlock_unlock(&reclaim_lock);
    sti(cli_state);
}

static void drain_reclaim(void)
{
    while (true)
    {
        int cli_state = cli();
        local_spinlock_lock(&reclaim_lock);
        process_desc_t *t = reclaim_head;
        if (t == NULL)
        {
            local_spinlock_unlock(&reclaim_lock);
            sti(cli_state);
            return;
        }
        // Never tear down an address space still loaded on any core.
        if (t->mem != NULL && vmem_active_apic(t->mem) >= 0)
        {
            local_spinlock_unlock(&reclaim_lock);
            sti(cli_state);
            return;
        }
        reclaim_head = t->next;
        t->next = NULL;
        local_spinlock_unlock(&reclaim_lock);
        sti(cli_state);
        destroy_task(t);
    }
}

//Unlink a task this core retired and hand it to the idle-task reclaim drain.
//Caller holds rq_locks[self]. By now the core has switched onto another task's
//stack, so the task is no longer executing and can be reclaimed asynchronously.
static void free_task(int self, process_desc_t *t)
{
    //Unlink from this core's run queue.
    if (run_queues[self] == t)
        run_queues[self] = t->next;
    else
    {
        for (process_desc_t *p = run_queues[self]; p != NULL; p = p->next)
            if (p->next == t)
            {
                p->next = t->next;
                break;
            }
    }

    //The unlink above ran under rq_locks[self], and every cross-core management
    //call (task_sleep/task_monitor/...) can only reach this task through
    //find_task_locked, which must hold rq_locks[self] to find it -- so once we
    //have unlinked it under that lock, no NEW holder of t->lock can appear. A
    //holder that found t just before the unlink may still be mid-call; acquiring
    //t->lock here drains that last in-flight holder. After this point t is on no
    //queue and unreachable, so it is safe to queue it for deferred teardown.
    local_spinlock_lock(&t->lock);
    local_spinlock_unlock(&t->lock);
    t->next = NULL;
    enqueue_reclaim(t);
}

//Reap tasks that were ended (end_task) while NOT running -- i.e. exited while
//pending/sleeping in this core's queue. The prev_dead path only frees a task
//that exits while it is cur_task; an exited pending task is never re-selected
//(task_runnable_locked is false for it) and would otherwise leak and clog the
//queue forever. Such a task is on no core's kernel stack (it was not running),
//so it is safe to hand off for reclaim. `keep` is this core's cur_task, handled
//separately via prev_dead -- never freed here. Caller holds rq_locks[self].
static void reap_exited(int self, process_desc_t *keep)
{
    process_desc_t *t = run_queues[self];
    while (t != NULL)
    {
        process_desc_t *next = t->next;  //free_task unlinks t but leaves next valid
        if (t != keep && t->state == task_state_exited)
            free_task(self, t);
        t = next;
    }
}

//Caller holds t->lock and rq_locks[self].
static bool task_runnable_locked(process_desc_t *t)
{
    switch (t->state)
    {
    case task_state_pending:
        return true;
    case task_state_suspended_monitor_mem_32:
        return (t->monitor_tgt != NULL) && (*t->monitor_tgt != t->monitor_value);
    case task_state_sleep:
        return timer_timestamp_ns() >= t->sleep_end;
    default:
        return false;
    }
}

//Pick the next runnable task from this core's run queue: first the tasks after
//the just-run one (round-robin fairness), then a full scan from the head. Caller
//holds rq_locks[self]. Returns with the selected task's ->lock held so the
//scheduler can recheck/commit state atomically without a window where another
//core could sleep or end it between selection and dispatch. Never returns NULL
//in practice -- every core owns an always-runnable idle task.
static process_desc_t *select_next(int self, process_desc_t *after)
{
    for (int pass = 0; pass < 2; pass++)
    {
        if (pass == 1 && after == NULL)
            break;
        process_desc_t *t = (pass == 0 && after != NULL) ? after->next : run_queues[self];
        while (t != NULL)
        {
            local_spinlock_lock(&t->lock);
            if (task_runnable_locked(t))
                return t;
            local_spinlock_unlock(&t->lock);
            t = t->next;
        }
    }
    return NULL;
}

static void task_switch_handler(int irq)
{
    irq = 0;

    int cli_state = cli();
    int self = core_descs->core_idx;
    local_spinlock_lock(&rq_locks[self]);

    //Free the task we retired on the previous pass; we have since switched onto a
    //different task's stack, so this is safe.
    if (core_descs->prev_dead != NULL)
    {
        free_task(self, core_descs->prev_dead);
        core_descs->prev_dead = NULL;
    }

    process_desc_t *cur = core_descs->cur_task;
    if (cur != NULL)
    {
        local_spinlock_lock(&cur->lock);

        if (cur->state == task_state_exited)
        {
            //Switching away from an exited task. We are still on its kernel stack
            //(the interrupt epilogue + iret run after this returns), so we cannot
            //free it yet. Defer to the next pass, by which point this core has
            //iret'd onto the next task's stack. Do not save its state -- it is dead.
            core_descs->prev_dead = cur;
            local_spinlock_unlock(&cur->lock);
        }
        else
        {
            if (cur->state == task_state_running)
                cur->state = task_state_pending;  //Set the cur_task to pending again
            fp_platform_getstate(cur->fpu_state); //Save the current task's fpu state
            mp_platform_getstate(cur->reg_state); //Save the current task's register state
            if (cur->syscall_data != NULL)
                syscall_getfullstate(cur->syscall_data);
            local_spinlock_unlock(&cur->lock);
        }
    }

    reap_exited(self, cur);  //free tasks ended while pending/sleeping (not cur)

    process_desc_t *ntask = select_next(self, cur);
    if (ntask == NULL)
        PANIC("[SysTaskMgr] Out of Processes!\r\n");

    //switch to this task; select_next returned with ntask->lock held and the
    //runnable check already performed under that lock.
    core_descs->cur_task = ntask;

    ntask->state = task_state_running;
    vmem_setactive(ntask->mem);             //Set virtual memory
    fp_platform_setstate(ntask->fpu_state); //Set fpu state
    mp_platform_setstate(ntask->reg_state); //Set registers
    if (ntask->syscall_data != NULL)
        syscall_setfullstate(ntask->syscall_data);
    local_spinlock_unlock(&ntask->lock);

    local_spinlock_unlock(&rq_locks[self]);
    sti(cli_state);
}

static void task_yield_stage2(interrupt_register_state_t *mp_state){
    int self = core_descs->core_idx;
    local_spinlock_lock(&rq_locks[self]);

    //Free the task we retired on the previous pass; we have since switched onto a
    //different task's stack, so this is safe.
    if (core_descs->prev_dead != NULL)
    {
        free_task(self, core_descs->prev_dead);
        core_descs->prev_dead = NULL;
    }

    process_desc_t *cur = core_descs->cur_task;
    if (cur != NULL)
    {
        local_spinlock_lock(&cur->lock);

        if (cur->state == task_state_exited)
        {
            //Yielding out of an exited task (e.g. the tail of task_end_syscall).
            //task_yield restores registers and irets off this same kernel stack
            //after we return, so we cannot free it yet. Defer to the next pass;
            //skip the save -- it is dead.
            core_descs->prev_dead = cur;
            local_spinlock_unlock(&cur->lock);
        }
        else
        {
            if (cur->state == task_state_running)
                cur->state = task_state_pending;  //Set the cur_task to pending again
            fp_platform_getstate(cur->fpu_state); //Save the current task's fpu state
            memcpy(cur->reg_state, mp_state, sizeof(interrupt_register_state_t)); //Save the current task's register state
            if (cur->syscall_data != NULL)
                syscall_getfullstate(cur->syscall_data);
            local_spinlock_unlock(&cur->lock);
        }
    }

    reap_exited(self, cur);  //free tasks ended while pending/sleeping (not cur)

    process_desc_t *ntask = select_next(self, cur);
    if (ntask == NULL)
        PANIC("[SysTaskMgr] Out of Processes!\r\n");

    //switch to this task; select_next returned with ntask->lock held and the
    //runnable check already performed under that lock.
    core_descs->cur_task = ntask;

    ntask->state = task_state_running;
    vmem_setactive(ntask->mem);             //Set virtual memory
    fp_platform_setstate(ntask->fpu_state); //Set fpu state
    //mp_platform_setstate(ntask->reg_state); //Set registers
    memcpy(mp_state, ntask->reg_state, sizeof(interrupt_register_state_t));
    if (ntask->syscall_data != NULL)
        syscall_setfullstate(ntask->syscall_data);
    local_spinlock_unlock(&ntask->lock);

    local_spinlock_unlock(&rq_locks[self]);
}

void task_yield(){
    //turn off interrupts
    interrupt_register_state_t state;
    int cli_state = cli();
    //save state
    //register uint64_t rax __asm__("rax") = (uint64_t)&state;
    __asm__ volatile(
        "mov %%r15, (%%rax)\r\n"
        "mov %%r14, 0x8(%%rax)\r\n"
        "mov %%r13, 0x10(%%rax)\r\n"
        "mov %%r12, 0x18(%%rax)\r\n"
        "mov %%r11, 0x20(%%rax)\r\n"
        "mov %%r10, 0x28(%%rax)\r\n"
        "mov %%r9, 0x30(%%rax)\r\n"
        "mov %%r8, 0x38(%%rax)\r\n"
        "mov %%rdi, 0x40(%%rax)\r\n"
        "mov %%rsi, 0x48(%%rax)\r\n"
        "mov %%rdx, 0x50(%%rax)\r\n"
        "mov %%rcx, 0x58(%%rax)\r\n"
        "mov %%rbx, 0x60(%%rax)\r\n"
        "movq %%rax, 0x68(%%rax)\r\n"

        //rflags
        "pushfq\r\n"
        "pop %%rbx\r\n"
        "mov %%rbx, 0x70(%%rax)\r\n"

        //rip
        "movabsq $resume_from_yield, %%rbx\r\n"
        "mov %%rbx, 0x78(%%rax)\r\n"

        //cs
        "mov %%cs, 0x80(%%rax)\r\n"

        //ss
        "mov %%ss, 0x88(%%rax)\r\n"

        "mov %%rbp, 0x90(%%rax)\r\n"
        "mov %%rsp, 0x98(%%rax)\r\n"
        ::"a"(&state): "rbx"
    );
    //find new task
    task_yield_stage2(&state);

    //restore state
    __asm__ volatile(
        "mov (%%rax), %%r15\r\n"
        "mov 0x8(%%rax), %%r14\r\n"
        "mov 0x10(%%rax), %%r13\r\n"
        "mov 0x18(%%rax), %%r12\r\n"
        "mov 0x20(%%rax), %%r11\r\n"
        "mov 0x28(%%rax), %%r10\r\n"
        "mov 0x30(%%rax), %%r9\r\n"
        "mov 0x38(%%rax), %%r8\r\n"
        "mov 0x40(%%rax), %%rdi\r\n"
        "mov 0x48(%%rax), %%rsi\r\n"
        "mov 0x50(%%rax), %%rdx\r\n"
        "mov 0x58(%%rax), %%rcx\r\n"
        "mov 0x60(%%rax), %%rbx\r\n"
        "mov 0x88(%%rax), %%rbp\r\n" //push ss, using rbp as a temp
        "push %%rbp\r\n"
        "mov 0x98(%%rax), %%rbp\r\n" //push rsp, using rbp as a temp
        "push %%rbp\r\n"
        "mov 0x70(%%rax), %%rbp\r\n" //push rflags, using rbp as a temp
        "push %%rbp\r\n"
        "mov 0x80(%%rax), %%rbp\r\n" //push cs, using rbp as a temp
        "push %%rbp\r\n"
        "mov 0x78(%%rax), %%rbp\r\n" //push rip, using rbp as a temp
        "push %%rbp\r\n"
        "mov 0x90(%%rax), %%rbp\r\n" //correct rbp
        "mov 0x68(%%rax), %%rax\r\n" //correct rax
        "iretq\r\n"
    ::"a"(&state):);

    __asm__ volatile("resume_from_yield:\r\n");
    //turn on interrupts
    sti(cli_state);
    return;
}

cs_error task_virttophys(cs_id id, intptr_t vaddr, intptr_t *phys)
{
    if (phys == NULL)
        return CS_INVALIDARG;

    int cli_state = cli();
    cs_error res_cs = CS_UNKN;
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }
    if (iter->permissions == task_permissions_none && vaddr < 0)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_INVALIDARG;
    }

    int res = vmem_virttophys(iter->mem, vaddr, phys);
    if (res == 0)
        res_cs = CS_OK;
    else
        res_cs = CS_DNE;

    local_spinlock_unlock(&iter->lock);
    sti(cli_state);
    return res_cs;
}

cs_id task_current()
{
    if (core_descs == NULL || core_descs->cur_task == NULL)
        return 0;
    return core_descs->cur_task->id;
}

cs_error task_monitor_noyield(cs_id id, uint32_t *tgt, uint32_t cur_val)
{
    if (tgt == NULL)
        return CS_INVALIDARG;
    if (((uintptr_t)tgt & (sizeof(uint32_t) - 1)) != 0)
        return CS_INVALIDARG;

    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    if (!validate_mapped_range(iter, (uintptr_t)tgt, sizeof(uint32_t)))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_INVALIDARG;
    }

    intptr_t phys_ptr = 0;
    if (vmem_virttophys(iter->mem, (intptr_t)tgt, &phys_ptr) != CS_OK)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_INVALIDARG;
    }

    intptr_t alias = vmem_phystovirt(phys_ptr, sizeof(uint32_t), vmem_flags_uncached | vmem_flags_kernel);
    if (alias == 0)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_INVALIDARG;
    }

    iter->monitor_tgt = (volatile uint32_t *)alias;
    iter->monitor_value = cur_val;
    iter->state = task_state_suspended_monitor_mem_32;

    local_spinlock_unlock(&iter->lock);
    sti(cli_state);
    return CS_OK;
}

cs_error task_monitor(cs_id id, uint32_t *tgt, uint32_t cur_val)
{
    cs_error err = task_monitor_noyield(id, tgt, cur_val);
    if (err != CS_OK)
        return err;
    task_yield();
    return CS_OK;
}

static bool ranges_overlap(intptr_t vaddr, size_t sz, intptr_t other, size_t osz)
{
    if (sz == 0 || osz == 0)
        return false;
    if ((vaddr < 0) != (other < 0))
        return false;
    uint64_t a = (uint64_t)vaddr;
    uint64_t b = (uint64_t)other;
    uint64_t ae = a + sz;
    uint64_t be = b + osz;
    if (ae < a || be < b)
        return false;
    return (a < be) && (b < ae);
}

static bool descriptor_ranges_overlap(descriptor_entry_t *table, intptr_t vaddr, size_t sz)
{
    if (table == NULL)
        return false;
    for (int i = 0; i < MAX_DESCRIPTOR_COUNT; i++)
    {
        if (table[i].type == descriptor_type_map_entry && table[i].map_entry != NULL)
        {
            if (ranges_overlap(vaddr, sz, table[i].map_entry->vaddr, table[i].map_entry->sz))
                return true;
        }
        else if (table[i].type == descriptor_type_descriptor_entry)
        {
            if (descriptor_ranges_overlap(table[i].desc_entry, vaddr, sz))
                return true;
        }
    }
    return false;
}

cs_error task_map(cs_id id, const char *name, intptr_t vaddr, size_t sz, task_map_flags_t flags, task_map_perms_t owner_perms, task_map_perms_t child_perms, int child_count, cs_id *shmem_id)
{
    if (shmem_id == NULL)
        return CS_INVALIDARG;
    if (name == NULL && (flags & task_map_shared) != 0)  //shared mappings require a name
        return CS_INVALIDARG;
    if ((flags & task_map_oneway) != 0 && (flags & task_map_shared) == 0) //oneway mapping is only valid with shared memory
        return CS_INVALIDARG;
    if ((flags & task_map_oneuse) != 0 && (flags & task_map_shared) == 0) //oneuse mapping is only valid with shared memory
        return CS_INVALIDARG;
    if (((unsigned)flags & ~(unsigned)(task_map_oneway | task_map_shared | task_map_oneuse)) != 0)
        return CS_INVALIDARG;
    if ((flags & task_map_shared) != 0)
        return CS_INVALIDARG; //TODO: handle shared memory tree

    if (sz == 0 || (sz & (KiB(4) - 1)) != 0)
        return CS_INVALIDARG;
    if ((uint64_t)sz > TASK_MAX_MAP_SIZE)
        return CS_INVALIDARG;
    if (((uintptr_t)vaddr & (KiB(4) - 1)) != 0)
        return CS_INVALIDARG;

    process_desc_t *caller = current_task();
    if (caller != NULL && (caller->permissions & task_permissions_kernel) == 0)
    {
        if (!validate_task_range(caller, (uintptr_t)shmem_id, sizeof(cs_id), true))
            return CS_INVALIDARG;
    }

    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    if (iter->permissions == task_permissions_none && vaddr < 0)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_INVALIDARG;
    }

    if (vaddr < 0)
    {
        if ((uintptr_t)vaddr < KERNEL_ADDR_MIN)
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_INVALIDARG;
        }
        if ((uintptr_t)vaddr + sz < (uintptr_t)vaddr)
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_INVALIDARG;
        }
        if ((intptr_t)((uintptr_t)vaddr + sz - 1) >= 0)
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_INVALIDARG;
        }
    }
    else
    {
        if ((uintptr_t)vaddr >= USER_ADDR_LIMIT || sz > USER_ADDR_LIMIT - (uintptr_t)vaddr)
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_INVALIDARG;
        }
    }

    if (descriptor_ranges_overlap(iter->descriptors, vaddr, sz))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_ALREADYMAPPED;
    }

    uint64_t pages = (uint64_t)sz / KiB(4);
    uint64_t base = (uint64_t)vaddr;
    for (uint64_t i = 0; i < pages; i++)
    {
        intptr_t existing = 0;
        intptr_t page = (intptr_t)(base + i * KiB(4));
        if (vmem_virttophys(iter->mem, page, &existing) == CS_OK)
        {
            local_spinlock_unlock(&iter->lock);
            sti(cli_state);
            return CS_ALREADYMAPPED;
        }
    }

    map_entry_t *me = malloc(sizeof(map_entry_t));
    if (me == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_OUTOFMEM;
    }
    me->vaddr = vaddr;
    me->paddr = 0;
    me->sz = sz;
    me->owner_perms = owner_perms;
    me->child_perms = child_perms;
    me->effective_perms = owner_perms;
    me->flags = flags;
    me->is_owner = true;
    me->child_count = child_count;

    uintptr_t pmem = physmem_alloc(0, 0, physmem_alloc_flags_data | physmem_alloc_flags_instr | physmem_alloc_flags_zero, sz);
    if (pmem == PHYSMEM_NO_ALLOC)
    {
        free(me);
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_OUTOFMEM;
    }

    int active_apic = vmem_active_apic(iter->mem);
    int map_perms = task_vmem_flags(iter, owner_perms);
    cs_error map_err = vmem_map(iter->mem, vaddr, (intptr_t)pmem, sz, (vmem_flags_t)map_perms, 0);
    if (map_err != CS_OK)
    {
        // Roll back any partial mapping left behind by a failed vmem_map.
        vmem_unmap(iter->mem, vaddr, sz);
        free(me);
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        vmem_shootdown(vaddr, sz, active_apic);
        physmem_free(pmem, sz);
        return map_err;
    }

    me->paddr = pmem;
    descriptor_entry_t *d = NULL;
    cs_id shmem_k_id = alloc_descriptor(iter, descriptor_type_map_entry, &d);
    if (shmem_k_id == (cs_id)-1 || d == NULL)
    {
        vmem_unmap(iter->mem, vaddr, sz);
        free(me);
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        vmem_shootdown(vaddr, sz, active_apic);
        physmem_free(pmem, sz);
        return CS_OUTOFMEM;
    }
    d->map_entry = me;

    *shmem_id = shmem_k_id;
    local_spinlock_unlock(&iter->lock);
    sti(cli_state);
    return CS_OK;
}

cs_error task_updatemap(cs_id id, cs_id shmem_id, task_map_perms_t perms)
{
    bool do_shootdown = false;
    bool rollback_failed = false;
    bool free_phys_on_fail = false;
    uintptr_t fail_paddr = 0;
    intptr_t fl_vaddr = 0;
    size_t fl_sz = 0;
    int fl_apic = -1;

    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    descriptor_entry_t *d = read_descriptor(iter, shmem_id);
    if (d == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }
    if (d->type != descriptor_type_map_entry || d->map_entry == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_TYPEMISMATCH;
    }

    map_entry_t *me = d->map_entry;
    task_map_perms_t max_perms = me->is_owner ? me->owner_perms : me->child_perms;
    task_map_perms_t old_perms = me->effective_perms;
    task_map_perms_t new_perms = (task_map_perms_t)(perms & max_perms & old_perms);

    if (new_perms == old_perms)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_OK;
    }

    fl_vaddr = me->vaddr;
    fl_sz = me->sz;
    fl_apic = vmem_active_apic(iter->mem);

    int old_flags = task_vmem_flags(iter, old_perms);
    int new_flags = task_vmem_flags(iter, new_perms);
    cs_error unmap_err = vmem_unmap(iter->mem, fl_vaddr, fl_sz);
    if (unmap_err != CS_OK)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return unmap_err;
    }

    cs_error map_err = vmem_map(iter->mem, fl_vaddr, (intptr_t)me->paddr, fl_sz, (vmem_flags_t)new_flags, 0);
    if (map_err != CS_OK)
    {
        cs_error rollback_err = vmem_map(iter->mem, fl_vaddr, (intptr_t)me->paddr, fl_sz, (vmem_flags_t)old_flags, 0);
        if (rollback_err != CS_OK)
        {
            // Cannot restore the mapping; drop the descriptor and release the
            // frame after invalidating any stale TLB entry below.
            rollback_failed = true;
            if (me->is_owner)
            {
                free_phys_on_fail = true;
                fail_paddr = me->paddr;
            }
            free(me);
            d->map_entry = NULL;
            d->type = descriptor_type_unused_entry;
        }
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        if (rollback_failed)
        {
            vmem_shootdown(fl_vaddr, fl_sz, fl_apic);
            if (free_phys_on_fail)
                physmem_free(fail_paddr, fl_sz);
            return CS_FAILURE;
        }
        return map_err;
    }

    me->effective_perms = new_perms;
    do_shootdown = true;
    local_spinlock_unlock(&iter->lock);
    sti(cli_state);

    //Interrupts on, no lock held (see vmem_shootdown). Ensures the reduced
    //permissions are enforced on every core, not just the one that edited.
    if (do_shootdown)
        vmem_shootdown(fl_vaddr, fl_sz, fl_apic);

    return CS_OK;
}

cs_error task_unmap(cs_id id, cs_id shmem_id)
{
    bool do_shootdown = false;
    bool free_phys = false;
    intptr_t fl_vaddr = 0;
    size_t fl_sz = 0;
    int fl_apic = -1;
    uintptr_t fl_paddr = 0;

    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    descriptor_entry_t *d = read_descriptor(iter, shmem_id);
    if (d == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }
    if (d->type != descriptor_type_map_entry || d->map_entry == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_TYPEMISMATCH;
    }

    //Unmap (this also flushes the local core's TLB) and capture what the
    //cross-core shootdown and the physical free -- both deferred until
    //after we drop iter->lock -- will need. The shootdown must complete
    //before the frame is returned for reuse, and vmem_active_apic must be
    //read while the address space is still pinned by iter->lock.
    map_entry_t *me = d->map_entry;
    fl_vaddr = me->vaddr;
    fl_sz = me->sz;
    fl_apic = vmem_active_apic(iter->mem);
    cs_error unmap_err = vmem_unmap(iter->mem, fl_vaddr, fl_sz);
    if (unmap_err != CS_OK)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return unmap_err;
    }
    do_shootdown = true;

    if (me->is_owner)
    {
        free_phys = true;
        fl_paddr = me->paddr;
    }

    free(me);
    d->map_entry = NULL;
    d->type = descriptor_type_unused_entry;

    local_spinlock_unlock(&iter->lock);
    sti(cli_state);

    //vmem_shootdown busy-waits for the target core to ack from interrupt context,
    //so it must run with interrupts on and no lock held; it must also precede the
    //physmem_free so no core can touch the frame through a stale TLB entry once it
    //is reusable.
    if (do_shootdown)
        vmem_shootdown(fl_vaddr, fl_sz, fl_apic);
    if (free_phys)
        physmem_free(fl_paddr, fl_sz);

    return CS_OK;
}

cs_error task_allocdescriptor(cs_id id, DescriptorResourceFreeAction action, void *state NULLABLE, cs_id *descriptor NULLABLE)
{
    if (action == NULL)
        return CS_INVALIDARG;

    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    resource_entry_t *re = malloc(sizeof(resource_entry_t));
    if (re == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_OUTOFMEM;
    }
    re->action = action;
    re->state = state;

    descriptor_entry_t *d = NULL;
    cs_id shmem_k_id = alloc_descriptor(iter, descriptor_type_resource_entry, &d);
    if (shmem_k_id == (cs_id)-1 || d == NULL)
    {
        free(re);
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_OUTOFMEM;
    }
    d->resource_entry = re;

    if (descriptor != NULL)
        *descriptor = shmem_k_id;
    local_spinlock_unlock(&iter->lock);
    sti(cli_state);
    return CS_OK;
}

cs_error task_freedescriptor(cs_id id, cs_id descriptor)
{
    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    descriptor_entry_t *d = read_descriptor(iter, descriptor);
    if (d == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }
    if (d->type != descriptor_type_resource_entry || d->resource_entry == NULL)
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_TYPEMISMATCH;
    }

    resource_entry_t *re = d->resource_entry;
    d->resource_entry = NULL;
    d->type = descriptor_type_unused_entry;
    local_spinlock_unlock(&iter->lock);
    sti(cli_state);

    if (re->action != NULL)
        re->action(re->state);
    free(re);
    return CS_OK;
}

cs_error task_sleep(cs_id id, uint64_t ns)
{
    int cli_state = cli();
    process_desc_t *iter = find_task_locked(id);
    if (iter == NULL)
    {
        //No such task: nothing to put to sleep, and yielding here would be
        //wrong (it would deschedule whatever unrelated task is running now).
        sti(cli_state);
        return CS_DNE;
    }
    if (!task_caller_allowed(iter))
    {
        local_spinlock_unlock(&iter->lock);
        sti(cli_state);
        return CS_DNE;
    }

    iter->sleep_end = timer_timestamp_ns() + ns;
    iter->state = task_state_sleep;
    //Whether we just put *this core's* running task to sleep. Captured under
    //cli() before we drop the lock so it can't change under us.
    bool is_self = (iter == current_task());
    local_spinlock_unlock(&iter->lock);
    sti(cli_state);

    //A task that put itself to sleep must yield so the core actually switches
    //away; otherwise it keeps running (merely mislabelled task_state_sleep)
    //until the next preemption tick -- and a caller holding cli() never gets
    //one. Sleeping another task only marks it; this core keeps running.
    if (is_self)
        task_yield();
    return CS_OK;
}

cs_error nanosleep_syscall(uint64_t ns)
{
    if (ns == 0)
        return CS_OK;
    return task_sleep(task_current(), ns);
}

static cs_error task_write_syscall(const char *buf, uint64_t len)
{
    if (len == 0)
        return CS_OK;
    if (buf == NULL || len > 1024)
        return CS_INVALIDARG;
    process_desc_t *cur = current_task();
    if (cur == NULL)
        return CS_DNE;
    if (!validate_task_range(cur, (uintptr_t)buf, (size_t)len, false))
        return CS_INVALIDARG;
    char tmp[129];
    uint64_t off = 0;
    bool user = (cur->permissions & task_permissions_kernel) == 0;
    while (off < len) {
        size_t n = (size_t)(len - off);
        if (n > 128)
            n = 128;
        if (!user) {
            for (size_t i = 0; i < n; i++)
                tmp[i] = buf[off + i];
        } else {
            // Kernel access to user pages faults under SMAP; copy through the
            // physical alias of the validated page instead.
            uintptr_t va = (uintptr_t)buf + off;
            intptr_t phys = 0;
            if (vmem_virttophys(cur->mem, (intptr_t)(va & ~(uintptr_t)(KiB(4) - 1)), &phys) != CS_OK)
                return CS_INVALIDARG;
            intptr_t kv = vmem_phystovirt(phys, KiB(4), vmem_flags_cachewriteback);
            size_t page_off = (size_t)(va & (KiB(4) - 1));
            size_t avail = (size_t)KiB(4) - page_off;
            if (n > avail)
                n = avail;
            const uint8_t *src = (const uint8_t *)(uintptr_t)kv + page_off;
            for (size_t i = 0; i < n; i++)
                tmp[i] = (char)src[i];
        }
        tmp[n] = 0;
        print_str(tmp);
        off += n;
    }
    return CS_OK;
}

void semaphore_init(semaphore_t *sema)
{
    sema->count = 0;
    sema->spinlock = 0;
}

void semaphore_signal(semaphore_t *sema)
{
    int cli_state = cli();
    local_spinlock_lock(&sema->spinlock);
    sema->count++;
    local_spinlock_unlock(&sema->spinlock);
    sti(cli_state);
}

void semaphore_wait(semaphore_t *sema)
{
    while (true)
    {
        int cli_state = cli();
        local_spinlock_lock(&sema->spinlock);
        if (sema->count > 0)
        {
            --sema->count;
            local_spinlock_unlock(&sema->spinlock);
            sti(cli_state);
            return;
        }
        local_spinlock_unlock(&sema->spinlock);
        sti(cli_state);

        // Publish the monitor without holding sema->spinlock (avoiding lock
        // inversion with rq_locks/t->lock inside task_monitor_noyield). The
        // monitor compares count != 0, so a signal landing before the state is
        // published still makes the task immediately runnable -- no lost wakeup.
        cs_error err = task_monitor_noyield(task_current(), (uint32_t *)&sema->count, 0);
        if (err != CS_OK)
        {
            task_yield();
            continue;
        }
        task_yield();
    }
}

int servicescript_execute();
static void task_ap_entry(void); //defined below; released by task_release_aps()
void servicescript_handler(void *arg)
{
    arg = NULL;
    servicescript_execute();
}

//Releases the application processors into the scheduler once every Core* server and
//device driver has been loaded (the kernel module loader is single-threaded-only, so
//the APs stay parked in mp_signalready() throughout loading). Each AP then runs
//task_ap_entry: per-core setup (interrupt stack + run queue + idle task), then joins
//scheduling.
//
//With per-core run queues each AP schedules only the tasks on its own queue. Tasks
//created after the APs come online round-robin across cores (see pick_target_core);
//boot-time tasks stay on the BSP. See notes/AUDIT.md.
int task_release_aps()
{
    DEBUG_PRINT("[SysTaskMgr] Boot services loaded; releasing APs into scheduler\r\n");
    mp_set_ap_entry(task_ap_entry);
    return 0;
}

static void NORETURN idle_task(void *arg)
{
    arg = NULL;
    //Always-runnable fallback so a core with no other work never starves the
    //scheduler (which would otherwise PANIC in the scheduler). Also drains the
    //deferred task reclaim list in normal task context (interrupts enabled, no
    //scheduler/task locks) where teardown and TLB shootdown are safe.
    while (true)
    {
        drain_reclaim();
        halt();
    }
}

//Per-core scheduler bring-up, run on the BSP and every AP: register this core's
//run queue, allocate its interrupt stack, and create its idle task. Does NOT arm
//the preemption timer -- call task_core_arm() only once every task this core might
//immediately schedule exists, so the first tick cannot fire into an empty run queue.
static void task_core_setup()
{
    //Allocate and setup interrupt stack
    uint8_t *stack_base = malloc(KERNEL_STACK_LEN);
    if (stack_base == NULL)
        PANIC("[SysTaskMgr] Out of memory allocating interrupt stack.");
    uint8_t *interrupt_stack = stack_base + KERNEL_STACK_LEN;

    core_descs->interrupt_stack = interrupt_stack;
    core_descs->cur_task = NULL;
    core_descs->prev_dead = NULL;

    //Claim a run-queue slot. The index is sequential (not the sparse APIC id) so
    //it can index run_queues[]/rq_locks[]. The slot's head/lock are statically
    //zero-initialized, so publishing the index (the atomic increment) is enough
    //to make the queue usable by other cores.
    int idx = __atomic_fetch_add(&registered_cores, 1, __ATOMIC_ACQ_REL);
    if (idx >= MAX_CORES)
        PANIC("[SysTaskMgr] Too many cores.");
    core_descs->core_idx = idx;

    interrupt_setstack(interrupt_stack);

    //Each core needs an always-runnable idle task, pinned to this core.
    cs_id idle_id = 0;
    if (create_task_core("idle", task_permissions_kernel, &idle_id, idx) != CS_OK)
        PANIC("[SysTaskMgr] Failed to create idle task.");
    if (task_start_kernel(idle_id, idle_task, NULL) != CS_OK)
        PANIC("[SysTaskMgr] Failed to start idle task.");
}

//Arm this core's periodic preemption timer and enable interrupts. Must be the
//last bring-up step: the first tick abandons the current (boot/AP) context for a
//scheduled task and never returns to it.
static void task_core_arm()
{
    if (timer_request(timer_features_periodic | timer_features_local, 50000, task_switch_handler))
        PANIC("[SysTaskMgr] Failed to allocate periodic timer!");

    __asm__ volatile("sti");
}

//Entry point handed to SysMP via mp_set_ap_entry; each application processor
//runs this once the scheduler is online. It allocates the core's per-core state,
//joins scheduling, then idles until the preemption timer switches it to a task.
static void task_ap_entry(void)
{
    if (core_descs == NULL)
        core_descs = tls_core_descs();
    core_descs->interrupt_stack = NULL;
    core_descs->cur_task = NULL;
    core_descs->prev_dead = NULL;

    task_core_setup();
    task_core_arm();

    while (true)
        halt();
}

void task_startnew_user(void *elf, size_t elf_len)
{
    cs_id elf_id = 0;
    cs_error elf_err = task_create_kernel("elf_test", task_permissions_none, &elf_id);
    if (elf_err != CS_OK)
    {
        DEBUG_PRINT("[SysTaskMgr] Failed to create elf_test task.\r\n");
        return;
    }

    void (*entry_pt)(void *) = NULL;
    if (user_elf_load(elf_id, elf, elf_len, &entry_pt) != 0 || entry_pt == NULL)
    {
        DEBUG_PRINT("[SysTaskMgr] Failed to load user ELF.\r\n");
        task_end_kernel(elf_id);
        return;
    }
    elf_err = task_start_kernel(elf_id, entry_pt, NULL);
    if (elf_err != CS_OK)
    {
        DEBUG_PRINT("[SysTaskMgr] Failed to start user ELF task.\r\n");
        task_end_kernel(elf_id);
    }
}

void systaskmgr_register_tests(void);

int module_init()
{
    //Allocate core memory
    if (core_descs == NULL)
        core_descs = tls_core_descs();
    core_descs->interrupt_stack = NULL;
    core_descs->cur_task = NULL;
    core_descs->prev_dead = NULL;

    registry_createdirectory("", "procs");

    //Per-core bring-up for the BSP (run queue + interrupt stack + its idle task)
    task_core_setup();

    //One-time global tasks. Created during single-core boot, so they land on the
    //BSP's run queue (see pick_target_core).
    cs_id ss_id = 0;
    if (task_create_kernel("servicescript", task_permissions_kernel, &ss_id) != CS_OK)
        PANIC("[SysTaskMgr] Failed to create servicescript task.");
    if (task_start_kernel(ss_id, servicescript_handler, NULL) != CS_OK)
        PANIC("[SysTaskMgr] Failed to start servicescript task.");

    syscall_sethandler(1, (void *)nanosleep_syscall);

    syscall_sethandler(2, (void *)task_map);
    syscall_sethandler(3, (void *)task_updatemap);
    syscall_sethandler(4, (void *)task_unmap);

    syscall_sethandler(5, (void *)task_create_syscall);
    syscall_sethandler(6, (void *)task_start_syscall);
    syscall_sethandler(7, (void *)task_end_syscall);

    syscall_sethandler(8, (void *)openspecialset_syscall); //Request a special set of syscalls to be enabled for this process
    syscall_sethandler(9, (void *)task_write_syscall); //Write bytes to the debug serial log

    //TODO: consider adding code to SysDebug to allow it to provide support for user mode debuggers

    //NOTE: the application processors are released into the scheduler later, at
    //the end of servicescript_handler -- only once every Core* server/driver has
    //been loaded. The kernel module loader is single-threaded-only, so the APs
    //must stay parked in mp_signalready() until loading is complete.

    //Register the SysTest suite (no-op on a normal boot; executed only under the
    //"cardinal.test" cmdline). Done after setup is complete and before the BSP
    //hands itself off to the scheduler below.
    systaskmgr_register_tests();

    //Arm the BSP's preemption timer last, so nothing above can be cut short by a tick
    task_core_arm();

    //The first timer tick abandons this boot thread for a scheduled task.
    while (true)
        halt();

    return 0;
}
