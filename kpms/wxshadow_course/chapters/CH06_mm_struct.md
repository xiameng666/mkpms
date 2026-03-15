# 第六章: Linux 内存管理 - mm_struct

## 本章概述

`mm_struct` 是 Linux 内核中描述进程虚拟地址空间的核心数据结构。每个用户进程都有一个 `mm_struct`，包含页表、内存区域、统计信息等。wxshadow 通过 `mm_struct` 访问目标进程的页表来操作 shadow 页面。

## 6.1 mm_struct 结构体

### 6.1.1 核心字段

```c
/* include/linux/mm_types.h */
struct mm_struct {
    struct {
        struct mm_struct *mm_rb;      /* 红黑树根节点 */
        unsigned long mmap_base;       /* mmap 区域起始地址 */
        unsigned long total_vm;        /* 总虚拟内存页数 */
        unsigned long locked_vm;       /* 被锁定不能换出的页数 */
        atomic64_t pinned_vm;          /* 被固定的页数 */
        unsigned long data_vm;         /* 数据段页数 */
        unsigned long exec_vm;         /* 代码段页数 */
        unsigned long stack_vm;        /* 栈页数 */
        // ...
    };

    unsigned long start_code, end_code;    /* 代码段范围 */
    unsigned long start_data, end_data;    /* 数据段范围 */
    unsigned long start_brk, brk;          /* 堆范围 */
    unsigned long start_stack;             /* 栈起始地址 */
    unsigned long arg_start, arg_end;      /* 命令行参数 */
    unsigned long env_start, env_end;      /* 环境变量 */

    unsigned long saved_auxv[AT_VECTOR_SIZE]; /* ELF 辅助向量 */

    struct vm_area_struct *mmap;           /* VMA 链表头 */
    struct rb_root mm_rb;                  /* VMA 红黑树 */
    u64 mm_rb_seq;                         /* 红黑树序列号 */

    struct list_head mmlist;               /* 所有 mm_struct 的链表 */

    spinlock_t page_table_lock;            /* 页表自旋锁 */
    struct rw_semaphore mmap_lock;         /* mmap 读写信号量 */

    struct mmu_notifier_subscriptions *notifier_subscriptions;

    unsigned long hiwater_rss;             /* RSS 高水位 */
    unsigned long hiwater_vm;              /* 虚拟内存高水位 */

    unsigned long def_flags;

    pgd_t *pgd;                            /* 页全局目录指针 */

#ifdef CONFIG_MEMBARRIER
    atomic_t membarrier_state;
#endif

    unsigned long flags;                   /* mm 标志 */

    struct user_namespace *user_ns;
    struct file __rcu *exe_file;

#ifdef CONFIG_MMU
    atomic_long_t hugetlb_usage;
#endif

    struct work_struct async_put_work;

#ifdef CONFIG_MMU
    struct context_t context;              /* 架构相关上下文 (ASID 等) */
#endif

#ifdef CONFIG_NUMA_BALANCING
    struct numa_balancing_info numa_balancing;
#endif

    // ... 更多字段
};
```

### 6.1.2 关键字段解释

| 字段 | 类型 | 描述 |
|------|------|------|
| `pgd` | `pgd_t *` | 页全局目录指针，页表的根 |
| `mmap` | `vm_area_struct *` | VMA 链表头 |
| `mm_rb` | `rb_root` | VMA 红黑树根 |
| `mmap_lock` | `rw_semaphore` | 保护 VMA 的读写信号量 |
| `page_table_lock` | `spinlock_t` | 保护页表的自旋锁 |
| `context` | `mm_context_t` | 架构相关上下文 (ASID) |
| `total_vm` | `unsigned long` | 总虚拟内存页数 |
| `start_code/end_code` | `unsigned long` | 代码段范围 |

### 6.1.3 参考资源

- [Linux内存管理 - mm_struct](https://blog.csdn.net/weixin_41028621/article/details/104455327)
- [Linux内核 - 内存描述符源码解析](https://zhuanlan.zhihu.com/p/579144065)
- [Kernel.org - Process Address Space](https://www.kernel.org/doc/gorman/html/understand/understand007.html)

---

## 6.2 pgd 指针

### 6.2.1 pgd 的作用

`pgd` (Page Global Directory) 是进程页表的根指针：

```
进程地址空间
    │
    ▼
mm_struct.pgd ──→ PGD (页全局目录)
                        │
                        ▼
                    PUD (页上级目录)
                        │
                        ▼
                    PMD (页中目录)
                        │
                        ▼
                    PTE (页表项)
                        │
                        ▼
                    物理页面
```

### 6.2.2 wxshadow 中获取 pgd

在 `wxshadow_internal.h` 中：

```c
static inline void *mm_pgd(void *mm) {
    /* Use KP framework's mm_struct_offset.pgd_offset */
    if (mm_struct_offset.pgd_offset < 0) {
        pr_err("wxshadow: mm_struct_offset.pgd_offset not initialized!\n");
        return NULL;
    }
    return GET_FIELD(mm, mm_struct_offset.pgd_offset, void *);
}

#define GET_FIELD(ptr, offset, type) (*(type *)((char *)(ptr) + (offset)))
```

### 6.2.3 pgd_offset 函数

在 `wxshadow_pgtable.c` 中：

```c
static inline void *wxshadow_pgd_offset(void *mm, unsigned long addr)
{
    void *pgd = mm_pgd(mm);
    if (!pgd) return NULL;
    return (void *)((u64 *)pgd + pgd_index(addr));
}
```

---

## 6.3 mm->context.id 与 ASID

### 6.3.1 mm_context_t 结构

在 ARM64 上，`mm_context_t` 包含 ASID 等信息：

```c
/* arch/arm64/include/asm/mmu.h */
typedef struct {
    atomic64_t id;           /* ASID + 版本号 */
    void *vdso;              /* VDSO 基址 */
    unsigned long flags;     /* MMU 标志 */
#ifdef CONFIG_COMPAT
    void *sigpage;           /* 信号页面 */
#endif
#ifdef CONFIG_ARM64_MTE
    u64 tcf0;                /* Tag Check Fault */
#endif
} mm_context_t;
```

### 6.3.2 ASID 的存储

`mm->context.id` 包含：
- **低 16 位**: ASID (Address Space ID)
- **高位**: 版本号 (用于 ASID 滚动)

```
mm->context.id:
┌────────────────────────────────────────────────────────┐
│ 63       48 │ 47                                     0 │
├────────────────────────────────────────────────────────┤
│  版本号     │              ASID                       │
└────────────────────────────────────────────────────────┘
```

### 6.3.3 wxshadow 中检测 context.id 偏移

在 `wxshadow_scan.c` 中：

```c
int16_t mm_context_id_offset = -1;  // -1 表示未检测

static int scan_by_ttbr0_asid(struct mm_struct *mm)
{
    u64 ttbr0_val, asid;
    int offset;

    /* Read TTBR0_EL1 to get ASID */
    asm volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0_val));
    asid = (ttbr0_val >> 48) & 0xFFFF;

    /* Search for context.id in mm_struct */
    for (offset = 0x100; offset < 0x400; offset += 8) {
        u64 val;
        if (!safe_read_u64((unsigned long)mm + offset, &val))
            continue;

        /* Check if low 16 bits match ASID */
        if ((val & 0xFFFF) == asid) {
            mm_context_id_offset = offset;
            return offset;
        }
    }
    return -1;
}
```

### 6.3.4 wxshadow 中使用 ASID

在 `wxshadow_pgtable.c` 中：

```c
static inline u64 mm_get_asid(void *mm)
{
    u64 context_id;

    if (!mm || mm_context_id_offset < 0)
        return 0;

    context_id = *(u64 *)((char *)mm + mm_context_id_offset);

    /* ASID is typically in low 16 bits */
    return context_id & 0xFFFF;
}

static void wxshadow_tlbi_page(void *mm, unsigned long uaddr)
{
    u64 asid = mm_get_asid(mm);
    u64 tlbi_val = (asid << 48) | ((uaddr >> 12) & 0xFFFFFFFFFFFFUL);

    if (asid != 0) {
        asm volatile("tlbi vale1is, %0" : : "r"(tlbi_val) : "memory");
    } else {
        asm volatile("tlbi vaale1is, %0" : : "r"(uaddr >> 12) : "memory");
    }
}
```

---

## 6.4 引用计数管理

### 6.4.1 mm_count 与 mm_users

`mm_struct` 有两个引用计数：

| 字段 | 描述 | 何时增加 |
|------|------|----------|
| `mm_count` | 主引用计数 | 进程使用该 mm |
| `mm_users` | 用户引用计数 | 线程共享、get_task_mm 等 |

```c
/* mm_count vs mm_users */
mm_count:  /* 核心引用，mm_struct 本身存在 */
    - 初始值: 1
    - mmput() 递减，到 0 时释放 mm_struct

mm_users:  /* 用户引用，可访问 mm 内容 */
    - 初始值: 1
    - CLONE_VM 增加此计数
    - mmput() 递减，到 0 时递减 mm_count
```

### 6.4.2 wxshadow 中的 mm 引用

```c
/* 获取 mm 引用 */
static void *resolve_pid_to_mm(pid_t pid)
{
    void *mm;

    if (pid == 0)
        return kfunc_get_task_mm(current);

    kfunc_rcu_read_lock();
    {
        void *task = wxfunc(find_task_by_vpid)(pid);
        if (!task) {
            kfunc_rcu_read_unlock();
            return NULL;
        }
        mm = kfunc_get_task_mm(task);  // 增加引用计数
    }
    kfunc_rcu_read_unlock();
    return mm;
}

/* 使用后释放引用 */
void prctl_before(hook_fargs4_t *args, void *udata)
{
    // ...
    mm = resolve_pid_to_mm(pid);
    if (!mm) { args->ret = -3; args->skip_origin = 1; break; }

    ret = wxshadow_do_set_bp(mm, arg3);
    kfunc_mmput(mm);  // 释放引用
    // ...
}
```

### 6.4.3 get_task_mm 与 mmput

```c
/* get_task_mm: 获取 task 的 mm 引用 */
void *kfunc_get_task_mm(void *task);

/* mmput: 释放 mm 引用 */
void kfunc_mmput(void *mm);
```

---

## 6.5 进程退出与 mm 清理

### 6.5.1 exit_mmap 流程

当进程退出时，内核调用 `exit_mmap` 清理地址空间：

```
do_exit (进程退出)
    │
    ▼
exit_mm
    │
    ▼
exit_mmap (清理用户地址空间)
    │
    ├─→ tlb_gather_mmu
    │
    ├─→ free_pgtables (释放页表)
    │
    ├─→ remove_vma_list (释放 VMA)
    │
    ▼
tlb_finish_mmu
```

### 6.5.2 wxshadow hook exit_mmap

为了在进程退出时清理 shadow 页面，wxshadow hook 了 `exit_mmap`：

```c
// 在 wxshadow_handlers.c 中
void exit_mmap_before(hook_fargs1_t *args, void *udata)
{
    void *mm = (void *)args->arg0;

    WX_HANDLER_ENTER();

    /* 释放该 mm 的所有 shadow 页面 */
    wxshadow_teardown_pages_for_mm(mm, "exit_mmap");

    WX_HANDLER_EXIT();
}

// 在 wxshadow.c 中安装 hook
if (kfunc_exit_mmap) {
    hook_wrap1(kfunc_exit_mmap, exit_mmap_before, NULL, NULL);
}
```

### 6.5.3 参考资源

- [Linux内核 - 进程地址空间](https://www.kernel.org/doc/gorman/html/understand/understand007.html)

---

## 6.6 wxshadow 中的 mm 操作

### 6.6.1 查找 VMA

```c
/* 使用内核的 find_vma 函数 */
void *vma = kfunc_find_vma(mm, addr);
if (!vma || vma_start(vma) > addr) {
    pr_err("wxshadow: no vma for %lx\n", addr);
    return -1;
}
```

### 6.6.2 遍历页表

```c
u64 *get_user_pte(void *mm, unsigned long addr, void **ptlp)
{
    void *pgd, *pud, *pmd;
    u64 *pte;

    pgd = wxshadow_pgd_offset(mm, addr);
    if (!pgd) return NULL;

    pud = wxshadow_pud_offset(pgd, addr);
    if (!pud) return NULL;

    pmd = wxshadow_pmd_offset(pud, addr);
    if (!pmd) return NULL;

    pte = pte_offset_kernel_local(pmd, addr);
    return pte;
}
```

---

## 6.7 本章小结

### 关键要点

1. **mm_struct**: 描述进程的整个虚拟地址空间
2. **pgd**: 页表根指针，用于地址翻译
3. **context.id**: 包含 ASID，用于 TLB 刷新
4. **引用计数**: 使用 `get_task_mm`/`mmput` 管理生命周期
5. **exit_mmap**: 进程退出时清理地址空间

### 与 wxshadow 的关联

```
用户调用 prctl(pid, addr)
        │
        ▼
resolve_pid_to_mm(pid)
        │
        ├─→ find_task_by_vpid
        │
        ▼
    get_task_mm
        │
        ▼
mm_pgd(mm) 获取页表
        │
        ├─→ 遍历页表找到 PTE
        │
        ├─→ 操作 shadow 页面
        │
        ▼
    mmput(mm)
```

### 下一章预告

下一章将深入讲解 **Linux 内存管理 - VMA**，包括:
- vm_area_struct 结构体
- VMA 操作 (find_vma, 插入, 删除)
- VMA 权限位

---

## 参考资料

1. [Linux内存管理 - mm_struct](https://blog.csdn.net/weixin_41028621/article/details/104455327)
2. [Linux内核 - 内存描述符源码解析](https://zhuanlan.zhihu.com/p/579144065)
3. [Kernel.org - Process Address Space](https://www.kernel.org/doc/gorman/html/understand/understand007.html)
4. [Linux进程地址空间简介](https://terenceli.github.io/%E6%8A%80%E6%9C%AF/2014/10/10/linux-process-vm)
