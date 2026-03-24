/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * W^X Shadow Memory KPM Module - Exception Handlers
 *
 * Page fault handlers, exit_mmap hook, fork protection, GUP hiding.
 *
 * Copyright (C) 2024
 */

#include "wxshadow_internal.h"

#ifndef CLONE_VM
#define CLONE_VM 0x00000100
#endif

/*
 * do_page_fault hook - intercept page faults for wxshadow pages
 * Signature: int do_page_fault(unsigned long far, unsigned int esr, struct pt_regs *regs)
 */
static void do_page_fault_before_impl(hook_fargs3_t *args, void *udata)
{
    unsigned long far = (unsigned long)args->arg0;
    unsigned int esr = (unsigned int)(unsigned long)args->arg1;
    struct pt_regs *regs = (struct pt_regs *)args->arg2;
    enum wxshadow_fault_access access;
    void *mm;
    struct wxshadow_page *page;

    mm = kfunc_get_task_mm(current);
    if (!mm)
        return;

    access = wxshadow_classify_permission_fault(esr);
    if (access == WXSHADOW_FAULT_NONE) {
        kfunc_mmput(mm);
        return;
    }

    /* Check if this is a wxshadow page at this address */
    page = wxshadow_find_page(mm, far);
    if (!page) {
        kfunc_mmput(mm);
        return;
    }

    if (access == WXSHADOW_FAULT_EXEC) {
        /*
         * Exec fault on a shadow page should not happen: PTE is always --x
         * in SHADOW_X state and never switches to ORIGINAL.  If we get here,
         * something is wrong — log and let the kernel handle it.
         */
        pr_err("wxshadow: unexpected exec fault at %lx (state should be SHADOW_X)\n", far);
    } else if (access == WXSHADOW_FAULT_READ) {
        /*
         * Emulate the faulting load instruction.
         * PTE stays --x (SHADOW_X) permanently — no page switching,
         * no race with concurrent execution threads.
         */
        bool should_emul;

        spin_lock(&global_lock);
        should_emul = regs && !page->dead &&
                      page->state == WX_STATE_SHADOW_X;
        spin_unlock(&global_lock);

        if (should_emul &&
            wxshadow_emulate_read(page, regs, far, mm, esr) == 0) {
            args->ret = 0;
            args->skip_origin = true;
            wxshadow_page_put(page);
            kfunc_mmput(mm);
            return;
        }

        /* Emulation failed — let kernel deliver SIGSEGV */
        pr_err("wxshadow: read fault at %lx UNHANDLED (insn at pc=%lx not emulatable)\n",
               far, regs ? regs->pc : 0);
    } else {
        /* Write fault - auto cleanup */
        wxshadow_handle_write_fault(mm, far);
    }

    wxshadow_page_put(page);   /* release our find_page ref */
    kfunc_mmput(mm);
}

void do_page_fault_before(hook_fargs3_t *args, void *udata)
{
    WX_HANDLER_ENTER();
    do_page_fault_before_impl(args, udata);
    WX_HANDLER_EXIT();
}

/* ========== follow_page_pte hook (GUP hiding) ========== */

/*
 * Hook follow_page_pte to hide shadow pages from cross-process reads.
 *
 * /proc/pid/mem, process_vm_readv, ptrace all use GUP which calls
 * follow_page_pte to resolve a user PTE to a struct page.  This bypasses
 * user-space page faults entirely.
 *
 * Strategy: In the before hook, temporarily swap the PTE from shadow to the
 * live original page so follow_page_pte reads the current original PFN.
 * In the after hook,
 * swap it back.  We do NOT flush TLB, so the target process's execution
 * (which uses cached TLB entries pointing to shadow) is unaffected.
 *
 * follow_page_pte(vma, address, pmd, flags, pgmap)
 *   arg0 = vma, arg1 = address, arg2 = pmd, arg3 = flags, arg4 = pgmap
 *
 * We use arg5 (unused, hook_fargs5_t is hook_fargs8_t) to pass state
 * from before to after: arg5 = wxshadow_page ptr (with refcount held),
 * arg6 = original PTE value to restore.
 */

#define FOLL_WRITE 0x01

static void follow_page_pte_before_impl(hook_fargs5_t *args, void *udata)
{
    void *vma = (void *)args->arg0;
    unsigned long address = (unsigned long)args->arg1;
    unsigned int flags = (unsigned int)(unsigned long)args->arg3;
    void *mm;
    struct wxshadow_page *page;
    u64 *ptep;
    u64 orig_pte;

    args->arg5 = 0;  /* default: no restore needed */

    /* Fast path: no shadow pages at all */
    if (list_empty(&page_list))
        return;

    /* Only intercept reads */
    if (flags & FOLL_WRITE)
        return;

    mm = vma_mm(vma);
    if (!mm)
        return;

    page = wxshadow_find_page(mm, address);  /* takes ref */
    if (!page)
        return;

    spin_lock(&global_lock);
    if (page->dead || page->state != WX_STATE_SHADOW_X ||
        page->logical_release_pending) {
        spin_unlock(&global_lock);
        wxshadow_page_put(page);
        return;
    }
    spin_unlock(&global_lock);

    if (wxshadow_page_begin_gup_hide(page, mm, page->page_addr, &ptep,
                                     &orig_pte) != 0) {
        wxshadow_page_put(page);
        return;
    }

    /* Pass state to after hook (page ref still held) */
    args->arg5 = (unsigned long)page;
    args->arg6 = orig_pte;
    args->arg7 = (unsigned long)ptep;
}

static void follow_page_pte_after_impl(hook_fargs5_t *args, void *udata)
{
    struct wxshadow_page *page = (void *)args->arg5;
    u64 orig_pte;
    u64 *ptep;
    void *vma;

    if (!page)
        return;

    orig_pte = (u64)args->arg6;
    ptep = (u64 *)args->arg7;
    vma = (void *)args->arg0;

    wxshadow_page_finish_gup_hide(page, vma, page->page_addr, ptep, orig_pte);
    wxshadow_page_put(page);  /* release ref from before hook */
}

void follow_page_pte_before(hook_fargs5_t *args, void *udata)
{
    WX_HANDLER_ENTER();
    follow_page_pte_before_impl(args, udata);
    WX_HANDLER_EXIT();
}

void follow_page_pte_after(hook_fargs5_t *args, void *udata)
{
    WX_HANDLER_ENTER();
    follow_page_pte_after_impl(args, udata);
    WX_HANDLER_EXIT();
}

/* ========== exit_mmap hook ========== */

/*
 * exit_mmap_before - called before exit_mmap runs zap_pte_range.
 *
 * Restores all shadow PTEs to original PTEs for this mm to prevent
 * "Bad page map" errors during exit_mmap's zap_pte_range pass.
 *
 * Uses an iterative pop-under-lock pattern (no fixed-size array) so it
 * handles any number of shadow pages.  Each iteration pops exactly one page:
 *   - Shadow pointer is captured and NULLed under lock → prevents double-free
 *     with the module exit loop.
 *   - PTE is restored to original before freeing the shadow page memory.
 *   - Page struct is released via wxshadow_page_put() (list's ref).
 */
static void exit_mmap_before_impl(hook_fargs1_t *args, void *udata)
{
    void *mm = (void *)args->arg0;
    int nr;

    if (!mm)
        return;

    nr = wxshadow_teardown_pages_for_mm(mm, "exit_mmap");
    if (nr > 0)
        pr_info("wxshadow: [exit_mmap] cleaned %d pages for mm=%px\n",
                nr, mm);
}

void exit_mmap_before(hook_fargs1_t *args, void *udata)
{
    WX_HANDLER_ENTER();
    exit_mmap_before_impl(args, udata);
    WX_HANDLER_EXIT();
}

/* ========== Fork protection handler ========== */

/*
 * Max shadow pages to pause/resume per fork pass. Stack array avoids
 * allocation in the copy_process callbacks.
 */
#define FORK_FIX_BATCH  32

struct fork_fix_entry {
    struct wxshadow_page *page;
    unsigned long page_addr;
};

/*
 * copy_process snapshots the parent's page tables before the child runs.
 * If the parent still has shadow PFNs installed, the child inherits them
 * and the kernel accounts those private shadow pages during fork.  Rewriting
 * the child PTEs afterwards leaves fork-time RSS/rmap accounting attached to
 * the shadow PFN and later teardown trips Bad rss-counter / Bad page map.
 *
 * To avoid that, pause the parent's live shadow mappings before copy_process
 * clones the mm, then reactivate them afterwards in the parent only.
 */
static bool wxshadow_copy_process_needs_fork_fix(unsigned long clone_flags)
{
    /*
     * CLONE_VM shares the caller's mm, so there is no duplicated page-table
     * snapshot to sanitize. Restrict fork protection to real mm-copy forks.
     */
    return !(clone_flags & CLONE_VM);
}

static bool wxshadow_page_has_active_mods_locked(struct wxshadow_page *page)
{
    int i;

    if (!page)
        return false;

    for (i = 0; i < page->nr_patches; i++) {
        if (page->patches[i].active)
            return true;
    }

    return false;
}

static void wxshadow_pause_parent_shadow_pages(void *parent_mm)
{
    struct fork_fix_entry batch[FORK_FIX_BATCH];
    int nr, i, progress, total_progress = 0;
    struct list_head *pos;

    do {
        nr = 0;
        progress = 0;

        /* Collect a batch of pages under lock */
        spin_lock(&global_lock);
        list_for_each(pos, &page_list) {
            struct wxshadow_page *p =
                container_of(pos, struct wxshadow_page, list);
            if (p->mm == parent_mm && !p->dead &&
                p->state == WX_STATE_SHADOW_X &&
                !p->fork_paused &&
                !p->logical_release_pending &&
                p->pfn_original && p->pfn_shadow) {
                p->refcount++;
                batch[nr].page = p;
                batch[nr].page_addr = p->page_addr;
                if (++nr >= FORK_FIX_BATCH)
                    break;
            }
        }
        spin_unlock(&global_lock);

        if (nr == 0)
            break;

        /* Pause each collected parent mapping outside the global lock. */
        for (i = 0; i < nr; i++) {
            struct wxshadow_page *page = batch[i].page;
            void *vma;
            int ret = -1;

            wxshadow_page_pte_lock(page);

            spin_lock(&global_lock);
            if (!page->dead &&
                page->state == WX_STATE_SHADOW_X &&
                !page->fork_paused &&
                !page->logical_release_pending) {
                spin_unlock(&global_lock);

                vma = kfunc_find_vma ? kfunc_find_vma(parent_mm, batch[i].page_addr) : NULL;
                if (vma && vma_start(vma) <= batch[i].page_addr) {
                    ret = wxshadow_page_enter_dormant_locked(page, vma,
                                                             batch[i].page_addr);
                    if (ret == 0) {
                        spin_lock(&global_lock);
                        if (!page->dead && page->state == WX_STATE_DORMANT)
                            page->fork_paused = true;
                        spin_unlock(&global_lock);
                        progress++;
                        total_progress++;
                    }
                }
            } else {
                spin_unlock(&global_lock);
            }

            if (ret != 0) {
                pr_warn("wxshadow: [fork] pause failed for addr=%lx mm=%px: %d\n",
                        batch[i].page_addr, parent_mm, ret);
            }

            wxshadow_page_pte_unlock(page);
            wxshadow_page_put(batch[i].page);
        }

        if (progress == 0)
            break;

    } while (nr == FORK_FIX_BATCH);

    if (total_progress > 0) {
        pr_info("wxshadow: [fork] paused %d parent shadow PTEs (mm=%px)\n",
                total_progress, parent_mm);
    }
}

static void wxshadow_resume_parent_shadow_pages(void *parent_mm)
{
    struct fork_fix_entry batch[FORK_FIX_BATCH];
    int nr, i, progress, total_progress = 0;
    struct list_head *pos;

    do {
        nr = 0;
        progress = 0;

        spin_lock(&global_lock);
        list_for_each(pos, &page_list) {
            struct wxshadow_page *p =
                container_of(pos, struct wxshadow_page, list);
            if (p->mm == parent_mm && !p->dead && p->fork_paused &&
                p->state == WX_STATE_DORMANT &&
                p->pfn_original && p->pfn_shadow &&
                wxshadow_page_has_active_mods_locked(p)) {
                p->refcount++;
                batch[nr].page = p;
                batch[nr].page_addr = p->page_addr;
                if (++nr >= FORK_FIX_BATCH)
                    break;
            }
        }
        spin_unlock(&global_lock);

        if (nr == 0)
            break;

        for (i = 0; i < nr; i++) {
            struct wxshadow_page *page = batch[i].page;
            void *vma;
            int ret = -1;

            wxshadow_page_pte_lock(page);

            spin_lock(&global_lock);
            if (!page->dead && page->fork_paused &&
                page->state == WX_STATE_DORMANT &&
                page->pfn_shadow &&
                wxshadow_page_has_active_mods_locked(page)) {
                spin_unlock(&global_lock);

                vma = kfunc_find_vma ? kfunc_find_vma(parent_mm, batch[i].page_addr) : NULL;
                if (vma && vma_start(vma) <= batch[i].page_addr) {
                    ret = wxshadow_page_activate_shadow_locked(page, vma,
                                                               batch[i].page_addr);
                    if (ret == 0) {
                        spin_lock(&global_lock);
                        if (!page->dead && page->state == WX_STATE_SHADOW_X)
                            page->fork_paused = false;
                        spin_unlock(&global_lock);
                        progress++;
                        total_progress++;
                    }
                }
            } else {
                if (!page->dead && page->fork_paused &&
                    (!page->pfn_shadow ||
                     !wxshadow_page_has_active_mods_locked(page))) {
                    page->fork_paused = false;
                }
                spin_unlock(&global_lock);
            }

            if (ret != 0) {
                pr_warn("wxshadow: [fork] resume failed for addr=%lx mm=%px: %d\n",
                        batch[i].page_addr, parent_mm, ret);
            }

            wxshadow_page_pte_unlock(page);
            wxshadow_page_put(page);
        }

        if (progress == 0)
            break;

    } while (nr == FORK_FIX_BATCH);

    if (total_progress > 0) {
        pr_info("wxshadow: [fork] resumed %d parent shadow PTEs (mm=%px)\n",
                total_progress, parent_mm);
    }
}

void before_dup_mmap_wx(hook_fargs2_t *args, void *udata)
{
    void *oldmm = (void *)args->arg1;

    (void)udata;

    WX_HANDLER_ENTER();
    args->local.data0 = 0;
    if (!oldmm) {
        WX_HANDLER_EXIT();
        return;
    }

    args->local.data0 = 1;
    wxshadow_pause_parent_shadow_pages(oldmm);
    WX_HANDLER_EXIT();
}

void after_dup_mmap_wx(hook_fargs2_t *args, void *udata)
{
    void *oldmm = (void *)args->arg1;

    (void)udata;

    WX_HANDLER_ENTER();
    if (!args->local.data0 || !oldmm) {
        WX_HANDLER_EXIT();
        return;
    }

    wxshadow_resume_parent_shadow_pages(oldmm);
    WX_HANDLER_EXIT();
}

void before_uprobe_dup_mmap_wx(hook_fargs2_t *args, void *udata)
{
    void *oldmm = (void *)args->arg0;

    (void)udata;

    WX_HANDLER_ENTER();
    args->local.data0 = 0;
    if (!oldmm) {
        WX_HANDLER_EXIT();
        return;
    }

    args->local.data0 = 1;
    wxshadow_pause_parent_shadow_pages(oldmm);
    WX_HANDLER_EXIT();
}

void after_uprobe_dup_mmap_wx(hook_fargs2_t *args, void *udata)
{
    void *oldmm = (void *)args->arg0;

    (void)udata;

    WX_HANDLER_ENTER();
    if (!args->local.data0 || !oldmm) {
        WX_HANDLER_EXIT();
        return;
    }

    wxshadow_resume_parent_shadow_pages(oldmm);
    WX_HANDLER_EXIT();
}

void before_copy_process_wx(hook_fargs8_t *args, void *udata)
{
    void *parent_mm;
    unsigned long clone_flags = (unsigned long)args->arg0;

    (void)udata;

    WX_HANDLER_ENTER();
    args->local.data0 = 0;
    if (!wxshadow_copy_process_needs_fork_fix(clone_flags)) {
        WX_HANDLER_EXIT();
        return;
    }

    args->local.data0 = 1;
    parent_mm = kfunc_get_task_mm(current);
    if (parent_mm) {
        wxshadow_pause_parent_shadow_pages(parent_mm);
        kfunc_mmput(parent_mm);
    }
    WX_HANDLER_EXIT();
}

void after_copy_process_wx(hook_fargs8_t *args, void *udata)
{
    void *parent_mm;

    (void)udata;

    WX_HANDLER_ENTER();
    if (!args->local.data0) {
        WX_HANDLER_EXIT();
        return;
    }

    parent_mm = kfunc_get_task_mm(current);
    if (parent_mm) {
        wxshadow_resume_parent_shadow_pages(parent_mm);
        kfunc_mmput(parent_mm);
    }
    WX_HANDLER_EXIT();
}

