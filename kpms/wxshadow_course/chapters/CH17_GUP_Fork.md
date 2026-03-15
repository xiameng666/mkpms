# 第十七章: GUP 隐藏与 Fork 保护

## 本章概述

除了正常的内存读取，还有多种方式可以访问进程内存，如 `/proc/pid/mem`、`ptrace`、`process_vm_readv` 等。wxshadow 需要保护 shadow 页面不被这些机制读取。同时，fork 时需要防止子进程继承 shadow 页面。

## 17.1 GUP (get_user_pages) 机制

### 17.1.1 什么是 GUP

GUP 是内核获取用户页面物理地址的机制：

```c
/* 获取用户页面 */
long get_user_pages_remote(struct mm_struct *mm,
                           unsigned long start, unsigned long nr_pages,
                           unsigned int gup_flags, struct page **pages,
                           struct vm_area_struct **vmas, int *locked);
```

### 17.1.2 使用 GUP 的场景

| 机制 | 描述 |
|------|------|
| `/proc/pid/mem` | 读取进程内存 |
| `ptrace` | 调试器读取 |
| `process_vm_readv` | 跨进程内存读取 |
| `migrate_pages` | 内存迁移 |
| `userfaultfd` | 用户态缺页处理 |

### 17.1.3 follow_page_pte

```c
/* follow_page_pte 是 GUP 的核心 */
struct page *follow_page_pte(struct vm_area_struct *vma,
                             unsigned long address,
                             pmd_t *pmd,
                             unsigned int flags);
```

---

## 17.2 wxshadow 的 GUP 隐藏

### 17.2.1 hook follow_page_pte

```c
void follow_page_pte_before(hook_fargs5_t *args, void *udata)
{
    struct vm_area_struct *vma = (void *)args->arg0;
    unsigned long addr = args->arg1;
    void *mm = vma_mm(vma);
    struct wxshadow_page *page;

    WX_HANDLER_ENTER();

    page = wxshadow_find_page(mm, addr);
    if (!page)
        goto out;

    /* 如果当前映射到 shadow，临时切换到原始页 */
    if (page->state == WX_STATE_SHADOW_X) {
        wxshadow_page_begin_gup_hide(page, mm, addr, &args->arg4, &args->arg5);
        // 保存原始 PTE，切换到原始页
    }

    wxshadow_page_put(page);

out:
    WX_HANDLER_EXIT();
}

void follow_page_pte_after(hook_fargs5_t *args, void *udata)
{
    /* 恢复 shadow 映射 */
    // ...
}
```

### 17.2.2 GUP 隐藏实现

```c
int wxshadow_page_begin_gup_hide(struct wxshadow_page *page, void *mm,
                                 unsigned long addr, u64 **out_ptep,
                                 u64 *out_orig_pte)
{
    u64 *ptep;
    u64 orig_pte;
    unsigned long current_pfn;
    u64 hidden_entry;

    wxshadow_page_pte_lock(page);

    /* 检查状态 */
    if (page->state != WX_STATE_SHADOW_X)
        goto err;

    /* 获取当前 PTE */
    ptep = get_user_pte(mm, addr, NULL);
    if (!ptep)
        goto err;

    orig_pte = *(volatile u64 *)ptep;
    current_pfn = (orig_pte & 0x0000FFFFFFFFF000UL) >> PAGE_SHIFT;

    /* 确认当前是 shadow 页 */
    if (current_pfn != page->pfn_shadow)
        goto err;

    /* 构造原始页 PTE (r--) */
    hidden_entry = wxshadow_build_restore_original_pte(page);

    /* 写入 PTE (不刷新 TLB，因为我们只是让 GUP 看到原始页) */
    set_pte(ptep, hidden_entry);

    *out_ptep = ptep;
    *out_orig_pte = orig_pte;
    return 0;

err:
    wxshadow_page_pte_unlock(page);
    return -1;
}
```

---

## 17.3 Fork 保护

### 17.3.1 fork 时的页表复制

```
fork()
    │
    ▼
copy_process
    │
    ▼
copy_mm
    │
    ▼
dup_mmap
    │
    ├─→ 遍历父进程所有 VMA
    │
    ├─→ 复制页表项
    │
    └─→ 子进程继承相同的 PTE
```

### 17.3.2 问题

如果父进程的 PTE 指向 shadow 页：
- 子进程继承 shadow PFN
- 子进程没有对应的 `wxshadow_page` 结构
- 状态不一致导致崩溃

### 17.3.3 解决方案

hook `dup_mmap` 和 `copy_process`：

```c
/* dup_mmap hook */
void before_dup_mmap_wx(hook_fargs2_t *args, void *udata)
{
    void *parent_mm = (void *)args->arg0;
    struct wxshadow_page *page;
    struct list_head *pos;

    WX_HANDLER_ENTER();

    spin_lock(&global_lock);
    list_for_each(pos, &page_list) {
        page = list_entry(pos, struct wxshadow_page, list);
        if (page->mm == parent_mm && !page->dead) {
            /* 临时恢复父进程原始页 */
            if (page->state == WX_STATE_SHADOW_X) {
                wxshadow_page_restore_original_for_teardown_locked(page, NULL, page->page_addr);
                page->fork_paused = true;
            }
        }
    }
    spin_unlock(&global_lock);

    WX_HANDLER_EXIT();
}

void after_dup_mmap_wx(hook_fargs2_t *args, void *udata)
{
    void *parent_mm = (void *)args->arg0;
    struct wxshadow_page *page;
    struct list_head *pos;

    WX_HANDLER_ENTER();

    spin_lock(&global_lock);
    list_for_each(pos, &page_list) {
        page = list_entry(pos, struct wxshadow_page, list);
        if (page->mm == parent_mm && page->fork_paused) {
            /* 恢复 shadow 映射 */
            page->fork_paused = false;
            // 重新激活 shadow
        }
    }
    spin_unlock(&global_lock);

    WX_HANDLER_EXIT();
}

/* copy_process hook - 修复子进程 */
void after_copy_process_wx(hook_fargs8_t *args, void *udata)
{
    void *child = (void *)args->ret;
    void *child_mm;
    struct wxshadow_page *page;
    struct list_head *pos;

    if (!child || IS_ERR(child))
        return;

    child_mm = kfunc_get_task_mm(child);
    if (!child_mm)
        return;

    WX_HANDLER_ENTER();

    spin_lock(&global_lock);
    list_for_each(pos, &page_list) {
        page = list_entry(pos, struct wxshadow_page, list);
        if (page->fork_paused) {
            /* 修复子进程 PTE */
            wxshadow_page_restore_child_original_locked(page, child_mm, page->page_addr);
        }
    }
    spin_unlock(&global_lock);

    kfunc_mmput(child_mm);
    WX_HANDLER_EXIT();
}
```

---

## 17.4 exit_mmap 清理

### 17.4.1 进程退出

当进程退出时，需要清理所有相关的 shadow 页面：

```c
void exit_mmap_before(hook_fargs1_t *args, void *udata)
{
    void *mm = (void *)args->arg0;

    WX_HANDLER_ENTER();

    /* 释放该 mm 的所有 shadow 页面 */
    wxshadow_teardown_pages_for_mm(mm, "exit_mmap");

    WX_HANDLER_EXIT();
}
```

### 17.4.2 teardown 实现

```c
int wxshadow_teardown_pages_for_mm(void *mm, const char *reason)
{
    struct wxshadow_page *page, *tmp;
    LIST_HEAD(to_free);

    spin_lock(&global_lock);
    list_for_each_entry_safe(page, tmp, &page_list, list) {
        if (page->mm == mm) {
            page->dead = true;
            page->release_pending = true;
            list_del_init(&page->list);
            list_add(&page->list, &to_free);
        }
    }
    spin_unlock(&global_lock);

    /* 在锁外释放 */
    list_for_each_entry_safe(page, tmp, &to_free, list) {
        list_del(&page->list);
        if (page->shadow_page)
            kfunc_free_pages((unsigned long)page->shadow_page, 0);
        kfunc_kfree(page);
    }

    return 0;
}
```

---

## 17.5 本章小结

### 关键要点

1. **GUP**: 获取用户页面物理地址的机制
2. **follow_page_pte hook**: 临时切换到原始页
3. **fork 保护**: 临时恢复父进程原始页，修复子进程
4. **exit_mmap hook**: 清理进程的 shadow 页面

### 保护矩阵

| 机制 | 保护方法 |
|------|----------|
| `/proc/pid/mem` | follow_page_pte hook |
| `ptrace` | follow_page_pte hook |
| `process_vm_readv` | follow_page_pte hook |
| `fork` | dup_mmap/copy_process hook |
| `exit` | exit_mmap hook |

---

## 参考资料

1. [Linux GUP 机制](https://www.kernel.org/doc/html/latest/core-api/mm-api.html)
2. [fork 实现原理](https://www.kernel.org/doc/html/latest/core-api/pinning-user-pages.html)
