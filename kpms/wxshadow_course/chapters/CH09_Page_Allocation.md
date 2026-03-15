# 第九章: Linux 页面分配

## 本章概述

wxshadow 需要分配物理页面来存储 shadow 代码副本。本章讲解 Linux 内核的页面分配机制，包括 GFP 标志、`__get_free_pages` 和 `free_pages` 函数。

## 9.1 页面分配基础

### 9.1.1 Buddy System (伙伴系统)

Linux 使用伙伴系统管理物理页面：

```
Order 0:  4KB  (1 页)
Order 1:  8KB  (2 页)
Order 2:  16KB (4 页)
Order 3:  32KB (8 页)
...
Order 10: 4MB  (1024 页)
```

### 9.1.2 __get_free_pages 函数

```c
unsigned long __get_free_pages(gfp_t gfp_mask, unsigned int order);
```

| 参数 | 描述 |
|------|------|
| `gfp_mask` | 分配标志 |
| `order` | 分配大小 = 2^order 页 |

**返回**: 内核虚拟地址，失败返回 0

### 9.1.3 free_pages 函数

```c
void free_pages(unsigned long addr, unsigned int order);
```

| 参数 | 描述 |
|------|------|
| `addr` | 要释放的内核虚拟地址 |
| `order` | 分配时使用的 order |

---

## 9.2 GFP 标志

### 9.2.1 常用 GFP 标志

| 标志 | 值 | 描述 |
|------|-----|------|
| `GFP_KERNEL` | 0xcc0 | 内核正常分配，可睡眠 |
| `GFP_ATOMIC` | 0x20 | 原子分配，不可睡眠 |
| `GFP_USER` | 0x100 | 用户空间分配 |
| `GFP_HIGHUSER` | 0x180 | 高端内存用户分配 |
| `GFP_DMA` | 0x01 | DMA 可访问区域 |
| `GFP_DMA32` | 0x02 | 32位 DMA 区域 |
| `GFP_ZERO` | 0x8000 | 分配后清零 |

### 9.2.2 GFP 标志组合

```c
/* 常见组合 */
GFP_KERNEL          /* 普通内核分配 */
GFP_KERNEL | __GFP_ZERO  /* 分配并清零 (等同于 kzalloc) */
GFP_ATOMIC          /* 中断上下文或持锁时使用 */
GFP_USER            /* 用户空间映射 */
```

### 9.2.3 wxshadow 中的使用

```c
/* 分配 shadow 页面 (单页, order=0) */
shadow_vaddr = kfunc___get_free_pages(0xcc0, 0);  /* GFP_KERNEL */
if (!shadow_vaddr) {
    pr_err("wxshadow: failed to allocate shadow page\n");
    return -12;  /* ENOMEM */
}

/* 释放 shadow 页面 */
kfunc_free_pages(shadow_vaddr, 0);
```

---

## 9.3 内核内存分配

### 9.3.1 kmalloc / kzalloc

```c
void *kmalloc(size_t size, gfp_t flags);
void *kzalloc(size_t size, gfp_t flags);  /* 分配并清零 */
void kfree(const void *objp);
```

### 9.3.2 kcalloc

```c
void *kcalloc(size_t n, size_t size, gfp_t flags);  /* 数组分配并清零 */
```

### 9.3.3 wxshadow 中的使用

```c
/* 分配 wxshadow_page 结构 */
page_info = kfunc_kzalloc(sizeof(*page_info), 0xcc0);
if (!page_info)
    return -12;

/* 分配 patch 数据 */
patch_data = kfunc_kzalloc(len, 0xcc0);

/* 分配操作数组 */
ops = safe_kcalloc(nr_ops_max, sizeof(*ops), 0xcc0);

/* 释放 */
kfunc_kfree(page_info);
```

---

## 9.4 物理地址与虚拟地址转换

### 9.4.1 转换函数

```c
/* 虚拟地址 → 物理地址 */
static inline unsigned long kaddr_to_phys(unsigned long vaddr)
{
    if (physvirt_offset_valid)
        return vaddr - detected_physvirt_offset;
    else if (kvar_physvirt_offset)
        return vaddr - *kvar_physvirt_offset;
    else
        return (vaddr - page_offset_base) + *kvar_memstart_addr;
}

/* 物理地址 → 虚拟地址 */
static inline unsigned long phys_to_virt_safe(unsigned long pa)
{
    if (physvirt_offset_valid)
        return pa + detected_physvirt_offset;
    else if (kvar_physvirt_offset)
        return pa + *kvar_physvirt_offset;
    else
        return (pa - *kvar_memstart_addr) + page_offset_base;
}

/* 虚拟地址 → PFN */
static inline unsigned long kaddr_to_pfn(unsigned long vaddr)
{
    return kaddr_to_phys(vaddr) >> PAGE_SHIFT;
}

/* PFN → 虚拟地址 */
static inline void *pfn_to_kaddr(unsigned long pfn)
{
    unsigned long pa = pfn << PAGE_SHIFT;
    return (void *)phys_to_virt_safe(pa);
}
```

### 9.4.2 wxshadow 中的使用

```c
/* 分配 shadow 页面后计算 PFN */
shadow_vaddr = kfunc___get_free_pages(0xcc0, 0);
page_info->pfn_shadow = kaddr_to_pfn(shadow_vaddr);
page_info->shadow_page = (void *)shadow_vaddr;

/* 获取原始页面内核地址 */
orig_kaddr = pfn_to_kaddr(page_info->pfn_original);

/* 复制原始内容到 shadow */
memcpy(page_info->shadow_page, orig_kaddr, PAGE_SIZE);
```

---

## 9.5 页面分配流程

### 9.5.1 wxshadow 创建 shadow 页面

```c
struct wxshadow_page *wxshadow_create_page(void *mm, unsigned long page_addr)
{
    struct wxshadow_page *page_info;
    u64 *pte;
    unsigned long orig_pfn;
    unsigned long shadow_vaddr;

    /* 1. 分配 wxshadow_page 结构 */
    page_info = kfunc_kzalloc(sizeof(*page_info), 0xcc0);
    if (!page_info)
        return NULL;

    /* 2. 初始化 */
    INIT_LIST_HEAD(&page_info->list);
    page_info->mm = mm;
    page_info->page_addr = page_addr;
    page_info->refcount = 1;
    atomic_set(&page_info->pte_lock, 0);

    /* 3. 获取原始 PTE */
    pte = get_user_pte(mm, page_addr, NULL);
    if (!pte || !(*pte & PTE_VALID)) {
        kfunc_kfree(page_info);
        return NULL;
    }

    /* 4. 提取原始 PFN */
    orig_pfn = (*pte >> PAGE_SHIFT) & 0xFFFFFFFFFUL;
    page_info->pfn_original = orig_pfn;
    page_info->pte_original = *pte;

    /* 5. 分配 shadow 页面 */
    shadow_vaddr = kfunc___get_free_pages(0xcc0, 0);
    if (!shadow_vaddr) {
        kfunc_kfree(page_info);
        return NULL;
    }

    page_info->pfn_shadow = kaddr_to_pfn(shadow_vaddr);
    page_info->shadow_page = (void *)shadow_vaddr;

    /* 6. 复制原始内容 */
    memcpy((void *)shadow_vaddr, pfn_to_kaddr(orig_pfn), PAGE_SIZE);

    /* 7. 添加到全局列表 */
    spin_lock(&global_lock);
    list_add(&page_info->list, &page_list);
    spin_unlock(&global_lock);

    return page_info;
}
```

### 9.5.2 释放 shadow 页面

```c
void wxshadow_free_page(struct wxshadow_page *page_info)
{
    unsigned long shadow_vaddr;

    if (!page_info)
        return;

    /* 从列表移除 */
    spin_lock(&global_lock);
    if (!list_empty(&page_info->list)) {
        list_del_init(&page_info->list);
    }
    spin_unlock(&global_lock);

    /* 释放 shadow 页面 */
    if (page_info->shadow_page) {
        shadow_vaddr = (unsigned long)page_info->shadow_page;
        kfunc_free_pages(shadow_vaddr, 0);
        page_info->shadow_page = NULL;
    }

    /* 释放 patch 数据 */
    for (i = 0; i < page_info->nr_patches; i++) {
        if (page_info->patches[i].data) {
            kfunc_kfree(page_info->patches[i].data);
        }
    }

    /* 释放结构体 */
    kfunc_kfree(page_info);
}
```

---

## 9.6 本章小结

### 关键要点

1. **__get_free_pages**: 分配连续物理页，返回内核虚拟地址
2. **GFP_KERNEL**: 普通内核分配，可能睡眠
3. **GFP_ATOMIC**: 原子分配，不可睡眠
4. **kzalloc/kfree**: 小对象内存分配
5. **phys_to_virt/virt_to_phys**: 物理地址与虚拟地址转换

### 与 wxshadow 的关联

```
创建 shadow 页面
    │
    ├─→ kzalloc(sizeof(wxshadow_page))
    │
    ├─→ __get_free_pages(GFP_KERNEL, 0)
    │
    ├─→ kaddr_to_pfn(shadow_vaddr)
    │
    ├─→ memcpy(shadow, original)
    │
    ▼
释放 shadow 页面
    │
    ├─→ free_pages(shadow_vaddr, 0)
    │
    ▼
    kfree(page_info)
```

---

## 参考资料

1. [Linux内核 - 内存分配](https://www.kernel.org/doc/html/latest/core-api/memory-allocation.html)
2. [GFP Flags](https://www.kernel.org/doc/html/latest/core-api/mm-api.html)
