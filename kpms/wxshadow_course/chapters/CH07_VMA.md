# 第七章: Linux 内存管理 - VMA

## 本章概述

VMA (Virtual Memory Area) 是 Linux 内核描述连续虚拟内存区域的数据结构。每个 VMA 代表进程地址空间中的一段连续区域，具有相同的访问权限。wxshadow 使用 VMA 来验证目标地址是否在合法的代码段内。

## 7.1 vm_area_struct 结构体

### 7.1.1 核心定义

```c
/* include/linux/mm_types.h */
struct vm_area_struct {
    unsigned long vm_start;          /* VMA 起始虚拟地址 (包含) */
    unsigned long vm_end;            /* VMA 结束虚拟地址 (不包含) */

    struct vm_area_struct *vm_next, *vm_prev;  /* 链表指针 */
    struct rb_node vm_rb;            /* 红黑树节点 */

    struct mm_struct *vm_mm;         /* 所属的 mm_struct */

    pgprot_t vm_page_prot;           /* 页面保护属性 */
    unsigned long vm_flags;          /* VMA 标志 */

    struct {
        struct rb_node rb;
        unsigned long rb_subtree_last;
    } shared;

    struct list_head anon_vma_chain;
    struct anon_vma *anon_vma;

    const struct vm_operations_struct *vm_ops;  /* VMA 操作 */
    unsigned long vm_pgoff;          /* 文件偏移 (以页为单位) */
    struct file *vm_file;            /* 关联的文件 */
    void *vm_private_data;           /* 私有数据 */
#ifdef CONFIG_SWAP
    atomic_long_t swap_readahead_info;
#endif
#ifndef CONFIG_MMU
    struct vm_region *vm_region;
#endif
#ifdef CONFIG_NUMA
    struct mempolicy *vm_policy;
#endif
    struct vm_userfaultfd_ctx vm_userfaultfd_ctx;
};
```

### 7.1.2 关键字段

| 字段 | 类型 | 描述 |
|------|------|------|
| `vm_start` | `unsigned long` | VMA 起始地址 (包含) |
| `vm_end` | `unsigned long` | VMA 结束地址 (不包含) |
| `vm_mm` | `mm_struct *` | 所属的 mm_struct |
| `vm_flags` | `unsigned long` | 访问权限标志 |
| `vm_file` | `file *` | 关联的文件 (mmap) |
| `vm_pgoff` | `unsigned long` | 文件偏移 (页单位) |

### 7.1.3 参考资源

- [Linux内核内存管理 - vm_area_struct](https://blog.csdn.net/shulianghan/article/details/124095252)
- [深入Linux内核架构 - vm_area_struct](https://zhuanlan.zhihu.com/p/539591726)

---

## 7.2 VMA 标志位 (vm_flags)

### 7.2.1 常用标志

| 标志 | 值 | 描述 |
|------|-----|------|
| `VM_READ` | 0x00000001 | 可读 |
| `VM_WRITE` | 0x00000002 | 可写 |
| `VM_EXEC` | 0x00000004 | 可执行 |
| `VM_SHARED` | 0x00000008 | 共享映射 |
| `VM_MAYREAD` | 0x00000010 | 可能可读 |
| `VM_MAYWRITE` | 0x00000020 | 可能可写 |
| `VM_MAYEXEC` | 0x00000040 | 可能可执行 |
| `VM_MAYSHARE` | 0x00000080 | 可能共享 |
| `VM_GROWSDOWN` | 0x00000100 | 向下增长 (栈) |
| `VM_UFFD_MISSING` | 0x00000200 | userfaultfd 缺失页 |
| `VM_PFNMAP` | 0x00000400 | 页帧号映射 |
| `VM_UFFD_WP` | 0x00001000 | userfaultfd 写保护 |
| `VM_LOCKED` | 0x00002000 | mlock 锁定 |
| `VM_IO` | 0x00004000 | I/O 映射 |
| `VM_SEQ_READ` | 0x00008000 | 顺序读 |
| `VM_RAND_READ` | 0x00010000 | 随机读 |
| `VM_DONTCOPY` | 0x00020000 | fork 时不复制 |
| `VM_DONTEXPAND` | 0x00040000 | 不可扩展 |
| `VM_LOCKONFAULT` | 0x00080000 | mlock 时按需锁定 |
| `VM_ACCOUNT` | 0x00100000 | 是否计入 committed_as |
| `VM_NORESERVE` | 0x00200000 | 不预留交换空间 |
| `VM_HUGETLB` | 0x00400000 | 大页 |
| `VM_SYNC` | 0x00800000 | 同步写入 |
| `VM_ARCH_1` | 0x01000000 | 架构特定 |
| `VM_WIPEONFORK` | 0x02000000 | fork 后清零 |
| `VM_DONTDUMP` | 0x04000000 | 不包含在 core dump |

### 7.2.2 权限组合

```c
/* 检查 VMA 权限 */
#define VM_READ     0x00000001
#define VM_WRITE    0x00000002
#define VM_EXEC     0x00000004

/* 典型权限组合 */
VM_READ | VM_EXEC           /* 代码段 */
VM_READ | VM_WRITE          /* 数据段 */
VM_READ | VM_WRITE | VM_EXEC /* 动态生成代码 (JIT) */
VM_READ                     /* 只读数据 */
```

---

## 7.3 VMA 组织结构

### 7.3.1 链表与红黑树

Linux 使用两种数据结构组织 VMA：

```
mm_struct
    │
    ├─→ mmap (链表头)
    │       │
    │       ▼
    │   VMA1 ──→ VMA2 ──→ VMA3 ──→ ...
    │
    └─→ mm_rb (红黑树根)
            │
            ▼
        VMA 红黑树 (按地址排序)
```

- **链表 (mmap)**: 便于遍历所有 VMA
- **红黑树 (mm_rb)**: 便于快速查找特定地址的 VMA

### 7.3.2 VMA 查找算法

```c
/* find_vma: 查找包含或大于 addr 的第一个 VMA */
struct vm_area_struct *find_vma(struct mm_struct *mm, unsigned long addr)
{
    struct rb_node *rb_node;
    struct vm_area_struct *vma;

    /* Check the cache first */
    vma = vmacache_find(mm, addr);
    if (likely(vma))
        return vma;

    rb_node = mm->mm_rb.rb_node;
    vma = NULL;

    while (rb_node) {
        struct vm_area_struct *tmp;

        tmp = rb_entry(rb_node, struct vm_area_struct, vm_rb);

        if (tmp->vm_end > addr) {
            vma = tmp;
            if (tmp->vm_start <= addr)
                break;
            rb_node = rb_node->rb_left;
        } else
            rb_node = rb_node->rb_right;
    }

    if (vma)
        vmacache_update(addr, vma);
    return vma;
}
```

### 7.3.3 参考资源

- [Linux内存管理 - VMA操作](https://www.cnblogs.com/arnoldlu/p/8329279.html)

---

## 7.4 wxshadow 中的 VMA 操作

### 7.4.1 VMA 偏移量定义

在 `wxshadow_internal.h` 中：

```c
#define VMA_VM_START_OFFSET     0x00
#define VMA_VM_END_OFFSET       0x08

/* 动态检测的偏移量 */
extern int16_t vma_vm_mm_offset;  /* vm_mm 字段偏移 */
```

### 7.4.2 VMA 辅助函数

```c
static inline void *vma_mm(void *vma) {
    if (vma_vm_mm_offset < 0) {
        pr_err("wxshadow: vma_vm_mm_offset not initialized!\n");
        return NULL;
    }
    return GET_FIELD(vma, vma_vm_mm_offset, void *);
}

static inline unsigned long vma_start(void *vma) {
    return GET_FIELD(vma, VMA_VM_START_OFFSET, unsigned long);
}

static inline unsigned long vma_end(void *vma) {
    return GET_FIELD(vma, VMA_VM_END_OFFSET, unsigned long);
}
```

### 7.4.3 使用 find_vma 验证地址

```c
/* 在设置断点前验证地址 */
static int prepare_shadow_target(void *mm, unsigned long addr,
                                 unsigned long page_addr, const char *op,
                                 void **out_vma)
{
    void *vma;
    int ret;

    /* 查找地址所在的 VMA */
    vma = kfunc_find_vma(mm, addr);
    if (!vma || vma_start(vma) > addr) {
        pr_err("wxshadow: [%s] no vma for %lx\n", op, addr);
        return -1;
    }

    /* 如果是大页映射，需要先分割 */
    ret = wxshadow_try_split_pmd(mm, vma, page_addr);
    if (ret < 0) {
        pr_err("wxshadow: [%s] PMD split failed for %lx: %d\n",
               op, page_addr, ret);
        return ret;
    }

    *out_vma = vma;
    return 0;
}
```

### 7.4.4 vm_mm 偏移扫描

在 `wxshadow_scan.c` 中：

```c
int scan_vma_struct_offsets(void)
{
    void *mm;
    void *vma;
    int i;
    int found = 0;

    /* 使用当前进程的 mm 查找 VMA */
    mm = kfunc_get_task_mm(current);
    if (!mm) {
        pr_warn("wxshadow: current task has no mm\n");
        goto use_default;
    }

    /* 第一个 VMA 在 mm->mmap */
    if (!safe_read_ptr((unsigned long)mm, &vma) || !vma) {
        kfunc_mmput(mm);
        goto use_default;
    }

    /* 搜索 vm_mm 字段 (应该指向 mm) */
    for (i = 0x10; i < 0x80; i += 8) {
        u64 val;
        if (!safe_read_u64((unsigned long)vma + i, &val))
            continue;
        if (val == (u64)mm) {
            vma_vm_mm_offset = i;
            found = 1;
            break;
        }
    }

    kfunc_mmput(mm);

    if (found) {
        pr_info("wxshadow: vm_area_struct.vm_mm offset: 0x%x\n",
                vma_vm_mm_offset);
        return 0;
    }

use_default:
    vma_vm_mm_offset = 0x40;  /* 常见默认值 */
    pr_info("wxshadow: using default vm_mm offset: 0x%x\n", vma_vm_mm_offset);
    return 0;
}
```

---

## 7.5 VMA 与页表的关系

### 7.5.1 映射关系

```
VMA (虚拟内存区域描述)
    │
    │  描述: 地址范围 + 权限
    │
    ▼
页表 (地址翻译)
    │
    │  描述: VA → PA 映射
    │
    ▼
物理页面
```

### 7.5.2 缺页处理流程

```
访问地址 addr
    │
    ├─→ 在 VMA 中?
    │       │
    │       │ 否
    │       ▼
    │   SIGSEGV (段错误)
    │
    │ 是
    ▼
页表中有映射?
    │
    │ 否
    ▼
handle_mm_fault
    │
    ├─→ 匿名页: do_anonymous_page
    │
    ├─→ 文件页: 文件系统相关处理
    │
    ▼
建立页表映射
```

### 7.5.3 wxshadow 与 VMA 的交互

```c
/* 设置断点时 */
int wxshadow_do_set_bp(void *mm, unsigned long addr)
{
    void *vma;
    struct wxshadow_page *page_info;
    unsigned long page_addr = addr & PAGE_MASK;

    /* 1. 验证地址在合法 VMA 内 */
    vma = kfunc_find_vma(mm, addr);
    if (!vma || vma_start(vma) > addr) {
        pr_err("wxshadow: address %lx not in any VMA\n", addr);
        return -1;
    }

    /* 2. 如果是大页，分割成 4KB 页 */
    wxshadow_try_split_pmd(mm, vma, page_addr);

    /* 3. 创建 shadow 页面 */
    page_info = wxshadow_create_page(mm, page_addr);

    /* 4. 写入 BRK 指令 */
    // ...

    return 0;
}
```

---

## 7.6 本章小结

### 关键要点

1. **vm_area_struct**: 描述连续虚拟内存区域
2. **vm_start/vm_end**: 定义地址范围
3. **vm_flags**: 定义访问权限 (VM_READ/WRITE/EXEC)
4. **链表 + 红黑树**: 高效组织 VMA
5. **find_vma**: 查找地址对应的 VMA

### 与 wxshadow 的关联

```
设置断点
    │
    ▼
find_vma(mm, addr)
    │
    ├─→ 地址不在 VMA 中? → 返回错误
    │
    ▼
try_split_pmd(mm, vma, page_addr)
    │
    ├─→ 分割大页 (如果需要)
    │
    ▼
创建/获取 shadow 页面
```

### 下一章预告

下一章将深入讲解 **Linux 页表操作**，包括:
- 页表遍历函数
- get_user_pte 实现
- set_pte_at 操作
- THP 大页分割

---

## 参考资料

1. [Linux内核内存管理 - vm_area_struct](https://blog.csdn.net/shulianghan/article/details/124095252)
2. [深入Linux内核架构 - vm_area_struct](https://zhuanlan.zhihu.com/p/539591726)
3. [Linux内存管理 - VMA操作](https://www.cnblogs.com/arnoldlu/p/8329279.html)
4. [VMA基础 - kk Blog](https://abcdxyzk.github.io/blog/2015/09/09/kernel-mm-vm_area/)
