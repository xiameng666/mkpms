# 第三章: TLB (Translation Lookaside Buffer)

## 本章概述

TLB 是 CPU 缓存虚拟地址到物理地址映射的关键组件。wxshadow 在切换 shadow 页面时必须正确刷新 TLB，否则 CPU 可能使用旧的地址映射。本章深入讲解 TLB 的工作原理和刷新机制。

## 3.1 TLB 概述

### 3.1.1 什么是 TLB

TLB (Translation Lookaside Buffer) 是一个高速缓存，存储最近使用的虚拟地址到物理地址的翻译结果。

```
虚拟地址翻译流程:

CPU 发出虚拟地址
        │
        ▼
   ┌─────────┐     TLB 命中
   │   TLB   │ ──────────────→ 直接获取物理地址
   └─────────┘
        │ TLB 未命中
        ▼
   ┌─────────┐
   │ 页表遍历 │ ──→ 多次内存访问
   └─────────┘
        │
        ▼
   物理地址
```

### 3.1.2 TLB 的重要性

- **性能关键**: 每次 TLB 未命中需要多次内存访问进行页表遍历
- **多级结构**: 现代 CPU 通常有 L1 TLB 和 L2 TLB
- **指令/数据分离**: 通常有独立的 ITLB (指令) 和 DTLB (数据)

### 3.1.3 参考资源

- [ARM Documentation - About the MMU](https://developer.arm.com/documentation/100048/0100/memory-management-unit/about-the-mmu?lang=en)

---

## 3.2 ASID (Address Space Identifier)

### 3.2.1 ASID 的作用

ASID 用于标识不同的地址空间，使 TLB 可以同时缓存多个进程的地址翻译：

```
TLB 条目结构:
┌─────────────────────────────────────────────────────┐
│ VA (虚拟地址) │ PA (物理地址) │ 权限 │ ASID │ ...  │
└─────────────────────────────────────────────────────┘
```

**没有 ASID**:
- 每次进程切换需要刷新整个 TLB
- 切换后性能下降 (大量 TLB 未命中)

**有 ASID**:
- TLB 条目带有进程标识
- 进程切换时只需切换 ASID
- 多个进程的 TLB 条目可以共存

### 3.2.2 ASID 在 ARM64 中的实现

ASID 存储在 TTBR0_EL1 的高 16 位：

```
TTBR0_EL1:
┌─────────────────────────────────────────────────────┐
│ ASID [63:48] │        BADDR [47:1]        │ CnP [0] │
└─────────────────────────────────────────────────────┘
```

在 Linux 内核中，ASID 存储在 `mm->context.id`：

```c
// mm->context.id 的低 16 位是 ASID
static inline u64 mm_get_asid(void *mm)
{
    u64 context_id = *(u64 *)((char *)mm + mm_context_id_offset);
    return context_id & 0xFFFF;
}
```

### 3.2.3 wxshadow 中的 ASID 检测

在 `wxshadow_scan.c` 中，通过读取 TTBR0_EL1 获取当前 ASID：

```c
static int scan_by_ttbr0_asid(struct mm_struct *mm)
{
    u64 ttbr0_val, asid;

    /* Read TTBR0_EL1 to get ASID */
    asm volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0_val));

    /* ASID is in bits [63:48] (16-bit ASID) or [55:48] (8-bit ASID) */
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

### 3.2.4 参考资源

- [进程切换分析：TLB处理](http://www.wowotech.net/process_management/context-switch-tlb.html)
- [context switch的切换过程](https://juejin.cn/post/7353504333998456832)

---

## 3.3 TLBI 指令

### 3.3.1 TLBI 指令命名规则

```
TLBI <operation>{, <Xt>}

操作名格式: <type><level>{<additional>}{<shareability>}

type:
  - VA    : 按虚拟地址
  - VAA   : 按虚拟地址，所有 ASID
  - VMALL : 所有 VMID (虚拟化)
  - ALL   : 所有条目

level:
  - E1 : EL1
  - E2 : EL2
  - E3 : EL3

additional:
  - L : Last level (仅最后一级)
  - IS: Inner Shareable

shareability:
  - IS : Inner Shareable
  - OS : Outer Shareable
```

### 3.3.2 常用 TLBI 指令

| 指令 | 描述 | 使用场景 |
|------|------|----------|
| `TLBI VMALLE1IS` | 刷新所有 EL1 TLB 条目 | 最彻底，但开销最大 |
| `TLBI VALE1IS, Xt` | 按 VA + ASID 刷新最后一级 | 精确刷新，需要 ASID |
| `TLBI VAALE1IS, Xt` | 按 VA 刷新所有 ASID | 广播刷新，不需要 ASID |
| `TLBI ASIDE1IS, Xt` | 按 ASID 刷新所有条目 | 进程退出时 |

### 3.3.3 TLBI 操作数格式

对于 `VALE1IS`，操作数格式为：

```
Xt:
┌─────────────────────────────────────────────────────┐
│ ASID [63:48] │           VA [47:12]                │
└─────────────────────────────────────────────────────┘
```

对于 `VAALE1IS`，只需提供 VA：

```
Xt:
┌─────────────────────────────────────────────────────┐
│                 VA [47:12]                          │
└─────────────────────────────────────────────────────┘
```

### 3.3.4 wxshadow 中的 TLB 刷新实现

在 `wxshadow_pgtable.c` 中实现了多种 TLB 刷新模式：

```c
/* TLB flush modes */
enum wxshadow_tlb_mode {
    WX_TLB_MODE_AUTO = 0,       /* Auto: use ASID if available */
    WX_TLB_MODE_PRECISE,        /* Precise: use ASID (vale1is) */
    WX_TLB_MODE_BROADCAST,      /* Broadcast: flush all ASIDs */
    WX_TLB_MODE_FULL,           /* Full: flush entire TLB */
};

static void wxshadow_tlbi_page(void *mm, unsigned long uaddr)
{
    u64 asid = mm_get_asid(mm);
    u64 tlbi_val;
    int mode = tlb_flush_mode;

    /* Build TLBI operand: ASID in bits [63:48], VA>>12 in bits [47:0] */
    tlbi_val = (asid << 48) | ((uaddr >> 12) & 0xFFFFFFFFFFFFUL);

    switch (mode) {
    case WX_TLB_MODE_PRECISE:
        /* Force precise mode - use ASID */
        asm volatile("tlbi vale1is, %0" : : "r"(tlbi_val) : "memory");
        break;

    case WX_TLB_MODE_BROADCAST:
        /* Broadcast mode - flush all ASIDs for this VA */
        asm volatile("tlbi vaale1is, %0" : : "r"(uaddr >> 12) : "memory");
        break;

    case WX_TLB_MODE_FULL:
        /* Full TLB flush */
        asm volatile("tlbi vmalle1is" : : : "memory");
        break;

    case WX_TLB_MODE_AUTO:
    default:
        /* Auto: use ASID if available, else broadcast */
        if (asid != 0) {
            asm volatile("tlbi vale1is, %0" : : "r"(tlbi_val) : "memory");
        } else {
            asm volatile("tlbi vaale1is, %0" : : "r"(uaddr >> 12) : "memory");
        }
        break;
    }

    /* Ensure TLB invalidation completes */
    asm volatile("dsb ish" : : : "memory");
    asm volatile("isb" : : : "memory");
}
```

### 3.3.5 参考资源

- [ARM Documentation - TLBI VMALLE1IS](https://developer.arm.com/documentation/ddi0601/2024-03/AArch64-Instructions/TLBI-VMALLE1IS--TLB-Invalidate-by-VMID--All-at-stage-1--EL1--Inner-Shareable)
- [ARM Documentation - TLBI VALE1IS](https://developer.arm.com/documentation/ddi0487/latest/-Part-C-The-AArch64-Instruction-Set/-Chapter-C5-The-A64-System-Instruction-Class/-C5-5-A64-System-instructions-for-TLB-maintenance/-C5-5-69-TLBI-VALE1IS)
- [Stanford ARM64 TLBI Reference](https://www.scs.stanford.edu/~zyedidia/arm64/tlbi_sys.html)

---

## 3.4 内存屏障与 TLB 刷新顺序

### 3.4.1 为什么需要屏障

TLB 刷新必须与 PTE 修改正确排序：

```
错误的顺序:
  1. 刷新 TLB
  2. 修改 PTE
  → CPU 可能在步骤 1 之后、步骤 2 之前使用旧的 TLB 条目

正确的顺序:
  1. 修改 PTE
  2. DSB ISH (数据同步屏障)
  3. 刷新 TLB
  4. ISB (指令同步屏障)
  → 确保 PTE 修改对其他 CPU 可见后再刷新 TLB
```

### 3.4.2 屏障指令

| 指令 | 全称 | 作用 |
|------|------|------|
| `DSB ISH` | Data Synchronization Barrier, Inner Shareable | 确保所有内存访问完成 |
| `ISB` | Instruction Synchronization Barrier | 刷新流水线，重新取指 |

### 3.4.3 wxshadow 中的屏障使用

```c
// 在 PTE 修改和 TLB 刷新之间
static void wxshadow_set_pte_at_raw(void *mm, unsigned long addr, u64 *ptep, u64 pte)
{
    set_pte(ptep, pte);  // 修改 PTE
    // 不需要额外屏障，TLB 刷新函数会包含
}

// 在 TLB 刷新之后
static void wxshadow_tlbi_page(void *mm, unsigned long uaddr)
{
    // ... TLBI 指令 ...

    /* Ensure TLB invalidation completes before continuing */
    asm volatile("dsb ish" : : : "memory");  // 数据同步
    asm volatile("isb" : : : "memory");      // 指令同步
}
```

---

## 3.5 wxshadow 的 TLB 刷新策略

### 3.5.1 刷新优先级

wxshadow 按以下优先级选择 TLB 刷新方法：

```
1. kfunc_flush_tlb_page (内核函数)
   ↓ 不可用
2. kfunc___flush_tlb_range (内核函数)
   ↓ 不可用
3. TLBI 指令 (汇编 fallback)
```

```c
void wxshadow_flush_tlb_page(void *vma, unsigned long uaddr)
{
    if (kfunc_flush_tlb_page) {
        kfunc_flush_tlb_page(vma, uaddr);
    } else if (kfunc___flush_tlb_range) {
        kfunc___flush_tlb_range(vma, uaddr, uaddr + PAGE_SIZE,
                                PAGE_SIZE, true, 3);
    } else {
        void *mm = vma ? vma_mm(vma) : NULL;
        wxshadow_tlbi_page(mm, uaddr);  // TLBI fallback
    }
}
```

### 3.5.2 刷新模式选择

| 模式 | ASID | 刷新范围 | 开销 |
|------|------|----------|------|
| PRECISE | 需要 | 单个 VA + 单个 ASID | 最低 |
| BROADCAST | 不需要 | 单个 VA + 所有 ASID | 中等 |
| FULL | 不需要 | 整个 TLB | 最高 |
| AUTO | 自动 | 根据是否有 ASID 自动选择 | 适应性强 |

### 3.5.3 ASID = 0 的情况

当 ASID = 0 时（如内核线程），精确刷新可能失效：

```c
case WX_TLB_MODE_AUTO:
default:
    if (asid != 0) {
        // 有 ASID，使用精确刷新
        asm volatile("tlbi vale1is, %0" : : "r"(tlbi_val) : "memory");
    } else {
        // 无 ASID，使用广播刷新
        asm volatile("tlbi vaale1is, %0" : : "r"(uaddr >> 12) : "memory");
    }
    break;
```

---

## 3.6 本章小结

### 关键要点

1. **TLB 缓存地址翻译**: 避免每次内存访问都进行页表遍历
2. **ASID 标识进程**: 允许多进程 TLB 条目共存，避免进程切换时全量刷新
3. **TLBI 指令**: VALE1IS (精确)、VAALE1IS (广播)、VMALLE1IS (全量)
4. **屏障必不可少**: DSB + ISB 确保 TLB 刷新正确完成

### 与 wxshadow 的关联

```
PTE 修改 (shadow ↔ original)
        │
        ▼
    DSB ISH
        │
        ▼
   TLBI 指令
        │
        ▼
     ISB
        │
        ▼
 CPU 使用新的地址映射
```

### 下一章预告

下一章将深入讲解 **ARM64 调试异常机制**，包括:
- BRK 指令编码
- brk_handler 处理流程
- 单步调试原理
- single_step_handler 处理流程

---

## 参考资料

1. [ARM Documentation - TLBI Instructions](https://developer.arm.com/documentation/ddi0601/2024-03/AArch64-Instructions/TLBI-VMALLE1IS--TLB-Invalidate-by-VMID--All-at-stage-1--EL1--Inner-Shareable)
2. [ARM Documentation - About the MMU](https://developer.arm.com/documentation/100048/0100/memory-management-unit/about-the-mmu?lang=en)
3. [进程切换分析：TLB处理](http://www.wowotech.net/process_management/context-switch-tlb.html)
4. [Stanford ARM64 TLBI Reference](https://www.scs.stanford.edu/~zyedidia/arm64/tlbi_sys.html)
