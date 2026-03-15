# 第八章: Linux 页表操作

## 本章概述

本章深入讲解 Linux 内核中的页表遍历和修改操作。wxshadow 需要直接操作用户进程的页表来实现 shadow 页面切换，因此必须理解页表操作的细节。

## 8.1 页表遍历函数

### 8.1.1 标准页表遍历宏

```c
/* include/asm-generic/pgtable.h */

/* 获取 PGD 项 */
#define pgd_offset(mm, addr) \
    ((mm)->pgd + pgd_index(addr))

/* 获取 P4D 项 (ARM64 通常折叠到 PGD) */
#define p4d_offset(pgd, addr) \
    ((p4d_t *)(pgd))

/* 获取 PUD 项 */
#define pud_offset(p4d, addr) \
    ((pud_t *)__va(p4d_val(*p4d) & PUD_TABLE_MASK) + pud_index(addr))

/* 获取 PMD 项 */
#define pmd_offset(pud, addr) \
    ((pmd_t *)__va(pud_val(*pud) & PMD_TABLE_MASK) + pmd_index(addr))

/* 获取 PTE 项 */
#define pte_offset_kernel(pmd, addr) \
    ((pte_t *)__va(pmd_val(*pmd) & PTE_TABLE_MASK) + pte_index(addr))
```

### 8.1.2 wxshadow 的无锁页表遍历

在 `wxshadow_pgtable.c` 中：

```c
u64 *get_user_pte(void *mm, unsigned long addr, void **ptlp)
{
    void *pgd, *pud, *pmd;
    u64 *pte;
    u64 pgd_val, pud_val, pmd_val;

    /* 遍历 PGD */
    pgd = wxshadow_pgd_offset(mm, addr);
    if (!pgd || !is_kva((unsigned long)pgd))
        return NULL;
    if (!safe_read_u64((unsigned long)pgd, &pgd_val))
        return NULL;
    if (pgd_val == 0)
        return NULL;

    /* 遍历 PUD (4级页表) 或直接到 PMD (3级页表) */
    if (wx_page_level == 4) {
        pud = wxshadow_pud_offset(pgd, addr);
        if (!pud)
            return NULL;
        if (!safe_read_u64((unsigned long)pud, &pud_val))
            return NULL;
        if (pud_val == 0)
            return NULL;
        pmd = wxshadow_pmd_offset(pud, addr);
    } else {
        pmd = wxshadow_pmd_offset(pgd, addr);
    }
    if (!pmd)
        return NULL;
    if (!safe_read_u64((unsigned long)pmd, &pmd_val))
        return NULL;
    if (pmd_val == 0)
        return NULL;

    /* 检查是否为 block 映射 (大页) */
    if (pmd_sect(pmd_val)) {
        pr_warn("wxshadow: addr 0x%lx is PMD block, call wxshadow_try_split_pmd() first\n", addr);
        return NULL;
    }

    /* 获取 PTE 指针 */
    pte = pte_offset_kernel_local(pmd, addr);
    if (!pte || !is_kva((unsigned long)pte))
        return NULL;

    return pte;
}
```

### 8.1.3 索引计算

```c
/* 页表索引计算 */
static inline unsigned long pgd_index(unsigned long addr)
{
    int pxd_bits = wx_page_shift - 3;  // 9 for 4KB pages
    int pgdir_shift = wx_page_shift + (wx_page_level - 1) * pxd_bits;
    return (addr >> pgdir_shift) & ((1UL << pxd_bits) - 1);
}

static inline unsigned long pte_index(unsigned long addr)
{
    return (addr >> PAGE_SHIFT) & (512 - 1);  // PTRS_PER_PTE = 512
}
```

---

## 8.2 PTE 读写操作

### 8.2.1 set_pte_at

```c
/* 写入 PTE 值 */
static inline void set_pte(u64 *ptep, u64 pte)
{
    *(volatile u64 *)ptep = pte;
}

/* wxshadow 的原始 PTE 写入 */
static void wxshadow_set_pte_at_raw(void *mm, unsigned long addr,
                                    u64 *ptep, u64 pte)
{
    set_pte(ptep, pte);
}
```

### 8.2.2 make_pte 构造 PTE

```c
u64 make_pte(unsigned long pfn, u64 prot)
{
    return (pfn << PAGE_SHIFT) | prot | PTE_VALID | PTE_TYPE_PAGE |
           PTE_AF | PTE_SHARED | PTE_NG | PTE_ATTRINDX_NORMAL;
}
```

### 8.2.3 替换 PTE 中的 PFN

```c
static inline u64 wxshadow_replace_pte_pfn(u64 pte_template, unsigned long pfn)
{
    u64 entry = pte_template;

    /* 清除原有 PFN */
    entry &= ~0x0000FFFFFFFFF000UL;

    /* 设置新 PFN */
    entry |= (pfn << PAGE_SHIFT) & 0x0000FFFFFFFFF000UL;
    entry |= PTE_VALID | PTE_TYPE_PAGE;
    return entry;
}
```

---

## 8.3 THP (Transparent Huge Pages) 与大页分割

### 8.3.1 大页类型

| 类型 | 粒度 | 描述 |
|------|------|------|
| **PMD block** | 2MB (4KB 页) | PMD 直接指向物理页 |
| **PUD block** | 1GB | PUD 直接指向物理页 |
| **hugetlbfs** | 2MB/1GB/... | 显式大页 |

### 8.3.2 检测 block 映射

```c
#define PXD_TYPE_MASK   0x3UL
#define PXD_TYPE_SECT   0x1UL   /* Block/Section entry */
#define PXD_TYPE_TABLE  0x3UL   /* Table entry */

static inline bool pmd_sect(u64 pmd)
{
    return (pmd & PXD_TYPE_MASK) == PXD_TYPE_SECT;
}

static inline bool pmd_table(u64 pmd)
{
    return (pmd & PXD_TYPE_MASK) == PXD_TYPE_TABLE;
}
```

### 8.3.3 分割大页

```c
int wxshadow_try_split_pmd(void *mm, void *vma, unsigned long addr)
{
    void *pgd, *pud, *pmd;
    u64 pmd_val;

    /* 遍历到 PMD */
    pgd = wxshadow_pgd_offset(mm, addr);
    // ... 遍历 PUD ...

    pmd = wxshadow_pmd_offset(pud, addr);
    if (!safe_read_u64((unsigned long)pmd, &pmd_val) || pmd_val == 0)
        return 0;

    /* 如果已经是 table，无需分割 */
    if (!pmd_sect(pmd_val))
        return 0;

    /* 调用内核的 __split_huge_pmd */
    if (!kfunc___split_huge_pmd) {
        pr_err("wxshadow: __split_huge_pmd not available\n");
        return -38;  /* ENOSYS */
    }

    pr_info("wxshadow: splitting PMD block at %lx\n", addr);
    kfunc___split_huge_pmd(vma, pmd, addr, false, NULL);

    /* 验证分割成功 */
    if (!safe_read_u64((unsigned long)pmd, &pmd_val))
        return -14;
    if (pmd_sect(pmd_val)) {
        pr_err("wxshadow: PMD still block after split\n");
        return -1;
    }

    return 0;
}
```

---

## 8.4 wxshadow 的页面状态切换

### 8.4.1 状态机

```
              设置断点
NONE ──────────────────→ SHADOW_X
                            │
                      执行 BRK
                            │
                            ▼
         ┌──── enter_original ────┐
         │                        │
         ▼                        ▼
     ORIGINAL               (读操作)
         │                        │
    begin_stepping          resume_shadow
         │                        │
         ▼                        │
     STEPPING                     │
         │                        │
    finish_stepping               │
         │                        │
         └────────────────────────┘
                    │
              resume_shadow
                    │
                    ▼
                 SHADOW_X
```

### 8.4.2 切换到 Shadow 页

```c
int wxshadow_page_activate_shadow(struct wxshadow_page *page, void *vma,
                                  unsigned long addr)
{
    void *mm = vma_mm(vma);
    u64 *pte;
    u64 entry;
    unsigned long shadow_pfn;

    wxshadow_page_pte_lock(page);

    shadow_pfn = page->pfn_shadow;

    /* 获取 PTE */
    pte = get_user_pte(mm, addr, NULL);
    if (!pte) {
        wxshadow_page_pte_unlock(page);
        return -1;
    }

    /* 构造 shadow PTE (--x 权限) */
    entry = make_pte(shadow_pfn, 0);  // prot=0 意味着仅执行

    /* 写入 PTE */
    set_pte(pte, entry);

    /* 刷新 TLB */
    wxshadow_flush_tlb_page(vma, addr);
    wxshadow_flush_icache_page(addr);

    page->state = WX_STATE_SHADOW_X;

    wxshadow_page_pte_unlock(page);
    return 0;
}
```

### 8.4.3 切换到原始页 (r--)

```c
int wxshadow_page_enter_original(struct wxshadow_page *page, void *vma,
                                 unsigned long addr)
{
    void *mm = vma_mm(vma);
    u64 *pte;
    u64 entry;

    entry = wxshadow_build_hidden_original_pte(page);
    // entry |= PTE_USER | PTE_RDONLY | PTE_UXN (r--)

    pte = get_user_pte(mm, addr, NULL);
    set_pte(pte, entry);
    wxshadow_flush_tlb_page(vma, addr);

    page->state = WX_STATE_ORIGINAL;
    return 0;
}
```

### 8.4.4 进入单步状态 (r-x)

```c
int wxshadow_page_begin_stepping(struct wxshadow_page *page, void *vma,
                                 unsigned long addr, void *task)
{
    void *mm = vma_mm(vma);
    u64 *pte;
    u64 entry;

    entry = wxshadow_build_stepping_original_pte(page);
    // entry |= PTE_USER | PTE_RDONLY
    // entry &= ~PTE_UXN (允许执行 r-x)

    pte = get_user_pte(mm, addr, NULL);
    set_pte(pte, entry);
    wxshadow_flush_tlb_page(vma, addr);
    wxshadow_flush_icache_page(addr);

    page->state = WX_STATE_STEPPING;
    page->stepping_task = task;
    return 0;
}
```

---

## 8.5 本章小结

### 关键要点

1. **页表遍历**: PGD → PUD → PMD → PTE
2. **无锁操作**: wxshadow 不使用 page_table_lock
3. **PTE 修改**: set_pte + flush_tlb_page
4. **大页分割**: __split_huge_pmd 将 2MB 大页分割为 4KB 页
5. **状态切换**: SHADOW_X ↔ ORIGINAL ↔ STEPPING

### 与 wxshadow 的关联

```
设置断点
    │
    ├─→ get_user_pte(mm, addr)
    │       │
    │       └─→ 遍历页表
    │
    ├─→ 分配 shadow 页面
    │
    ├─→ make_pte(shadow_pfn, prot)
    │
    ├─→ set_pte(pte, entry)
    │
    ▼
wxshadow_flush_tlb_page()
```

### 下一章预告

下一章将讲解 **Linux 页面分配**，包括 GFP 标志、__get_free_pages、free_pages 等。

---

## 参考资料

1. [Linux内核 - 页表操作](https://www.kernel.org/doc/html/latest/admin-guide/mm/pagemap.html)
2. [ARM64 页表结构](https://developer.arm.com/documentation/)
3. [THP - Transparent Huge Pages](https://www.kernel.org/doc/html/latest/admin-guide/mm/transhuge.html)
