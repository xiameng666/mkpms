# 第二章: ARM64 虚拟内存系统

## 本章概述

本章深入讲解 ARM64 的虚拟内存系统，包括地址空间布局、页表结构、PTE 权限位等核心概念。这些知识是理解 wxshadow 模块如何操作页表的基础。

## 2.1 虚拟地址空间布局

### 2.1.1 TTBR0 与 TTBR1

ARM64 使用两个翻译表基址寄存器将虚拟地址空间分为两部分：

| 寄存器 | 地址范围 | 用途 |
|--------|----------|------|
| **TTBR0_EL1** | 0x0000_0000_0000_0000 - 0x0000_FFFF_FFFF_FFFF | 用户空间 |
| **TTBR1_EL1** | 0xFFFF_0000_0000_0000 - 0xFFFF_FFFF_FFFF_FFFF | 内核空间 |

每个地址空间的大小由 TCR_EL1 中的 T0SZ/T1SZ 字段控制。

### 2.1.2 wxshadow 中的地址验证

在 `wxshadow_internal.h` 中：

```c
/*
 * is_kva - check if address is a valid kernel virtual address
 * ARM64 TTBR1 addresses have high 16 bits set to 0xffff
 */
static inline bool is_kva(unsigned long addr)
{
    return (addr >> 48) == 0xffff;
}
```

这反映了 ARM64 的地址空间划分：
- 高 16 位为 `0x0000`: 用户空间地址 (TTBR0)
- 高 16 位为 `0xffff`: 内核空间地址 (TTBR1)

### 2.1.3 参考资源

- [ARM Documentation - TCR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/TCR-EL1--Translation-Control-Register--EL1-)
- [一文搞懂 ARM MMU](https://cloud.tencent.com/developer/article/1950803)

---

## 2.2 TCR_EL1 寄存器

### 2.2.1 关键字段

TCR_EL1 (Translation Control Register) 控制地址翻译行为：

| 字段 | 位 | 描述 |
|------|-----|------|
| **T0SZ** | [5:0] | TTBR0 区域大小 (64-T0SZ = VA 位数) |
| **T1SZ** | [21:16] | TTBR1 区域大小 |
| **TG0** | [15:14] | TTBR0 页粒度 (0=4KB, 1=64KB, 2=16KB) |
| **TG1** | [31:30] | TTBR1 页粒度 (1=16KB, 2=4KB, 3=64KB) |
| **SH0/SH1** | [13:12], [29:28] | 共享属性 |
| **ORGN0/IRGN0** | [11:10], [9:8] | 缓存属性 |
| **IPS** | [34:32] | 中间物理地址大小 |

> **注意**: TG0 和 TG1 的编码值含义不同。TG0: 0=4KB, 1=64KB, 2=16KB; TG1: 1=16KB, 2=4KB, 3=64KB。参见 [ARM TCR_EL1 文档](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/TCR-EL1--Translation-Control-Register--EL1-)。

### 2.2.2 wxshadow 中的 TCR_EL1 读取

在 `wxshadow_scan.c` 中，模块读取 TCR_EL1 确定页表配置：

```c
u64 tcr_el1;
u64 t1sz, tg1, va_bits;
asm volatile("mrs %0, tcr_el1" : "=r"(tcr_el1));

t1sz = (tcr_el1 >> 16) & 0x3f;
va_bits = 64 - t1sz;  // 计算虚拟地址位数

tg1 = (tcr_el1 >> 30) & 0x3;  // 页粒度
wx_page_shift = 12;  // 默认 4KB
if (tg1 == 1) {
    wx_page_shift = 14;  // 64KB
} else if (tg1 == 3) {
    wx_page_shift = 16;  // 16KB
}

wx_page_level = (va_bits - 4) / (wx_page_shift - 3);  // 页表级数
```

### 2.2.3 常见配置

| VA 位数 | 页大小 | 页表级数 | T0SZ/T1SZ |
|---------|--------|----------|-----------|
| 39-bit | 4KB | 3 | 25 |
| 48-bit | 4KB | 4 | 16 |
| 47-bit | 16KB | 4 | 17 |
| 52-bit | 64KB | 3 | 12 |

### 2.2.4 参考资源

- [ARM Documentation - TCR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/TCR-EL1--Translation-Control-Register--EL1-)
- [TCR寄存器详解](https://juejin.cn/post/7353152184274927670)

---

## 2.3 页表结构

### 2.3.1 页表层级

ARM64 支持多级页表，级数取决于 VA 位数和页粒度：

```
4KB 页粒度, 48-bit VA (4级页表):

VA[47:39] ──→ PGD 索引 (512 entries)
                │
VA[38:30] ──→ PUD 索引 (512 entries)
                │
VA[29:21] ──→ PMD 索引 (512 entries)
                │
VA[20:12] ──→ PTE 索引 (512 entries)
                │
VA[11:00] ──→ 页内偏移
```

### 2.3.2 Linux 命名对照

| ARM 架构名称 | Linux 名称 | 描述 |
|-------------|-----------|------|
| Level 0 | PGD | 页全局目录 |
| Level 1 | PUD | 页上级目录 |
| Level 2 | PMD | 页中目录 |
| Level 3 | PTE | 页表项 |

### 2.3.3 wxshadow 中的页表遍历

在 `wxshadow_pgtable.c` 中实现了无锁页表遍历：

```c
/* Page table index calculation */
static inline unsigned long pgd_index(unsigned long addr)
{
    int pxd_bits = wx_page_shift - 3;  // 9 for 4KB pages
    int pgdir_shift = wx_page_shift + (wx_page_level - 1) * pxd_bits;
    return (addr >> pgdir_shift) & ((1UL << pxd_bits) - 1);
}

static inline unsigned long pmd_index(unsigned long addr)
{
    int pxd_bits = wx_page_shift - 3;
    int pmd_shift = wx_page_shift + 1 * pxd_bits;  // 21 for 4KB
    return (addr >> pmd_shift) & ((1UL << pxd_bits) - 1);
}

static inline unsigned long pte_index(unsigned long addr)
{
    return (addr >> PAGE_SHIFT) & (512 - 1);  // PTRS_PER_PTE = 512
}
```

### 2.3.4 Block vs Page 映射

| 类型 | 粒度 | 描述 |
|------|------|------|
| **Page** | 4KB/16KB/64KB | 最小映射单位 |
| **Block** | 2MB (4KB页) / 32MB (16KB页) | 大页映射，跳过最后一级 |

在 `wxshadow_pgtable.c` 中检测 block 映射：

```c
#define PXD_TYPE_MASK   0x3UL
#define PXD_TYPE_SECT   0x1UL   /* Block/Section entry */
#define PXD_TYPE_TABLE  0x3UL   /* Table entry */

static inline bool pmd_sect(u64 pmd)
{
    return (pmd & PXD_TYPE_MASK) == PXD_TYPE_SECT;
}
```

### 2.3.5 参考资源

- [Arm64 Linux Page Table Walk - Stack Overflow](https://stackoverflow.com/questions/42963312/arm64-linux-page-table-walk)
- [AArch64 Kernel Page Tables](https://wenboshen.github.io/posts/2018-09-09-page-table)

---

## 2.4 PTE 权限位

### 2.4.1 硬件权限位

ARM64 PTE 的关键权限位：

| 位 | 名称 | 描述 |
|----|------|------|
| 0 | Valid | 页表项有效 |
| 6 | AP[1] | 用户访问许可 |
| 7 | AP[2] | 只读标志 |
| 10 | AF | 访问标志 |
| 11 | nG | 非 Global (ASID 绑定) |
| 53 | PXN | 特权执行禁止 |
| 54 | XN/UXN | 用户执行禁止 |
| 55 | nT | 不是 Translation table |

### 2.4.2 Linux 软件定义

在 `wxshadow.h` 中定义了 Linux 内核使用的 PTE 位：

```c
/* PTE bits - use pgtable.h definitions if available */
#ifndef PTE_VALID
#define PTE_VALID           (1UL << 0)
#endif
#ifndef PTE_USER
#define PTE_USER            (1UL << 6)   // AP[1]
#endif
#ifndef PTE_RDONLY
#define PTE_RDONLY          (1UL << 7)   // AP[2]
#endif
#ifndef PTE_UXN
#define PTE_UXN             (1UL << 54)  // Execute Never
#endif
#ifndef PTE_NG
#define PTE_NG              (1UL << 11)  // not Global
#endif
#ifndef PTE_AF
#define PTE_AF              (1UL << 10)  // Access Flag
#endif
```

### 2.4.3 AP 位详解

AP (Access Permission) 位控制访问权限：

| AP[2] | AP[1] | EL0 (用户) | EL1 (内核) |
|-------|-------|------------|------------|
| 0 | 0 | 无访问 | 读写 |
| 0 | 1 | 读写 | 读写 |
| 1 | 0 | 无访问 | 只读 |
| 1 | 1 | 只读 | 只读 |

### 2.4.4 wxshadow 中的 PTE 权限组合

wxshadow 使用不同的 PTE 权限组合实现 shadow 页面状态：

| 状态 | PTE 权限 | 效果 |
|------|----------|------|
| **SHADOW_X** | `prot=0` (--x) | 执行触发 BRK，读取触发 fault |
| **ORIGINAL** | `PTE_USER|PTE_RDONLY|PTE_UXN` (r--) | 读取原始内容，执行触发 fault |
| **STEPPING** | `PTE_USER|PTE_RDONLY` (r-x) | 单步执行原始指令 |

```c
// wxshadow_pgtable.c
static inline u64 wxshadow_build_hidden_original_pte(struct wxshadow_page *page)
{
    u64 entry = wxshadow_get_original_pte_template(page);
    entry = wxshadow_replace_pte_pfn(entry, page->pfn_original);
    entry |= PTE_USER | PTE_RDONLY | PTE_UXN;  // r-- 权限
    return entry;
}

static inline u64 wxshadow_build_stepping_original_pte(struct wxshadow_page *page)
{
    u64 entry = wxshadow_get_original_pte_template(page);
    entry = wxshadow_replace_pte_pfn(entry, page->pfn_original);
    entry |= PTE_USER | PTE_RDONLY;
    entry &= ~PTE_UXN;  // 清除 UXN，允许执行 -> r-x
    return entry;
}
```

### 2.4.5 参考资源

- [ARM Documentation - Stage 1 Permissions](https://developer.arm.com/documentation/ddi0487/maa/-Part-D-The-AArch64-System-Level-Architecture/-Chapter-D8-The-AArch64-Virtual-Memory-System-Architecture/-D8-4-Memory-access-control/-D8-4-1-Stage-1-permissions)
- [Linux Kernel pgtable-hwdef.h](https://github.com/torvalds/linux/blob/master/arch/arm64/include/asm/pgtable-hwdef.h)

---

## 2.5 地址翻译指令 (AT)

### 2.5.1 AT 指令

AT (Address Translate) 指令用于手动触发地址翻译：

```asm
AT S1E1R, Xn   // Stage 1 EL1 读翻译
AT S1E1W, Xn   // Stage 1 EL1 写翻译
AT S1E0R, Xn   // Stage 1 EL0 读翻译
AT S1E0W, Xn   // Stage 1 EL0 写翻译
```

翻译结果存储在 PAR_EL1 寄存器中。

### 2.5.2 wxshadow 中的地址翻译

在 `wxshadow_internal.h` 中：

```c
static inline unsigned long vaddr_to_paddr_at(unsigned long vaddr)
{
    u64 par;
    asm volatile("at s1e1r, %0" : : "r"(vaddr));  // 触发翻译
    asm volatile("isb");                          // 指令同步屏障
    asm volatile("mrs %0, par_el1" : "=r"(par));  // 读取结果

    if (par & 1)          // bit 0 = 1 表示翻译失败
        return 0;

    // 提取物理地址: bits [51:12] + 页内偏移
    return (par & 0x0000FFFFFFFFF000UL) | (vaddr & 0xFFF);
}
```

这个函数在模块初始化时用于检测 `physvirt_offset`：

```c
// wxshadow_scan.c
unsigned long test_vaddr = kfunc___get_free_pages(0xcc0, 0);
unsigned long real_paddr = vaddr_to_paddr_at(test_vaddr);
detected_physvirt_offset = (s64)test_vaddr - (s64)real_paddr;
```

### 2.5.3 PAR_EL1 格式

| 位 | 名称 | 描述 |
|----|------|------|
| 0 | F | 故障标志 (1=失败) |
| [51:12] | PA | 物理地址 (成功时) |
| [63:56] | ATTR | 内存属性 (成功时) |

---

## 2.6 物理地址与虚拟地址转换

### 2.6.1 转换公式

Linux 内核使用线性映射将物理地址映射到内核虚拟地址：

```c
// 带 physvirt_offset (现代内核)
kva = pa + physvirt_offset
pa = kva - physvirt_offset

// 传统方式 (使用 memstart_addr)
kva = (pa - memstart_addr) + PAGE_OFFSET
pa = (kva - PAGE_OFFSET) + memstart_addr
```

### 2.6.2 wxshadow 中的转换函数

```c
// wxshadow_internal.h
static inline unsigned long phys_to_virt_safe(unsigned long pa)
{
    if (physvirt_offset_valid)
        return pa + detected_physvirt_offset;
    else if (kvar_physvirt_offset)
        return pa + *kvar_physvirt_offset;
    else
        return (pa - *kvar_memstart_addr) + page_offset_base;
}

static inline unsigned long kaddr_to_phys(unsigned long vaddr)
{
    if (physvirt_offset_valid)
        return vaddr - detected_physvirt_offset;
    else if (kvar_physvirt_offset)
        return vaddr - *kvar_physvirt_offset;
    else
        return (vaddr - page_offset_base) + *kvar_memstart_addr;
}

static inline unsigned long kaddr_to_pfn(unsigned long vaddr)
{
    return kaddr_to_phys(vaddr) >> PAGE_SHIFT;
}

static inline void *pfn_to_kaddr(unsigned long pfn)
{
    unsigned long pa = pfn << PAGE_SHIFT;
    return (void *)phys_to_virt_safe(pa);
}
```

---

## 2.7 本章小结

### 关键要点

1. **地址空间划分**: TTBR0 对应用户空间，TTBR1 对应内核空间
2. **TCR_EL1**: 控制页粒度、VA 位数、缓存属性
3. **页表层级**: 通常 4 级 (PGD→PUD→PMD→PTE)
4. **PTE 权限**: AP 位控制读写，UXN/PXN 控制执行
5. **地址翻译**: AT 指令 + PAR_EL1 可手动翻译地址

### 与 wxshadow 的关联

```
用户程序读取代码
    |
    | PTE 指向 ORIGINAL 页 (r--)
    v
读取成功，看到原始代码

用户程序执行代码
    |
    | PTE 指向 SHADOW 页 (--x)
    v
执行 BRK 指令，触发异常
    |
    v
wxshadow 处理断点
```

### 下一章预告

下一章将深入讲解 **TLB (Translation Lookaside Buffer)**，包括:
- TLB 结构与工作原理
- TLBI 指令详解
- ASID 的作用
- wxshadow 中的 TLB 刷新策略

---

## 参考资料

1. [ARM Documentation - TCR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/TCR-EL1--Translation-Control-Register--EL1-)
2. [Arm64 Linux Page Table Walk](https://stackoverflow.com/questions/42963312/arm64-linux-page-table-walk)
3. [ARM Documentation - Stage 1 Permissions](https://developer.arm.com/documentation/ddi0487/maa/-Part-D-The-AArch64-System-Level-Architecture/-Chapter-D8-The-AArch64-Virtual-Memory-System-Architecture/-D8-4-Memory-access-control/-D8-4-1-Stage-1-permissions)
4. [Linux Kernel pgtable-hwdef.h](https://github.com/torvalds/linux/blob/master/arch/arm64/include/asm/pgtable-hwdef.h)
