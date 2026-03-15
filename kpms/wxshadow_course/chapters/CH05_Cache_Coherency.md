# 第五章: ARM64 缓存一致性

## 本章概述

ARM64 采用哈佛架构，D-Cache (数据缓存) 和 I-Cache (指令缓存) 是分离的。当代码被修改后（如写入 shadow 页面），必须正确刷新缓存才能确保 CPU 执行的是最新代码。本章讲解缓存一致性原理和 wxshadow 的缓存管理策略。

## 5.1 缓存层次结构

### 5.1.1 典型的缓存层次

```
┌─────────────────────────────────────────────────────────────┐
│                        CPU Core                              │
├─────────────────────────────────────────────────────────────┤
│  ┌─────────┐  ┌─────────┐                                   │
│  │ L1 I$   │  │ L1 D$   │  ← 分离的 L1 指令/数据缓存         │
│  │ 64KB    │  │ 64KB    │                                   │
│  └────┬────┘  └────┬────┘                                   │
│       │            │                                        │
│       └─────┬──────┘                                        │
│             │                                               │
│        ┌────▼────┐                                          │
│        │  L2 $   │  ← 统一的 L2 缓存 (可能共享)              │
│        │ 256KB-1MB│                                          │
│        └────┬────┘                                          │
└─────────────┼───────────────────────────────────────────────┘
              │
         ┌────▼────┐
         │  L3 $   │  ← 共享的 Last Level Cache (LLC)
         │  4-64MB │
         └────┬────┘
              │
         ┌────▼────┐
         │  DRAM   │  ← 主内存
         └─────────┘
```

### 5.1.2 PIPT vs VIPT

| 类型 | 全称 | 特点 |
|------|------|------|
| **PIPT** | Physically Indexed, Physically Tagged | 使用物理地址索引和标签 |
| **VIPT** | Virtually Indexed, Physically Tagged | 使用虚拟地址索引，物理地址标签 |

**重要**: ARM64 的 D-Cache 通常是 **PIPT**，意味着通过物理地址可以正确刷新缓存行，无论使用哪个虚拟地址访问。

### 5.1.3 参考资源

- [ARM Cache操作指令详解](https://zhuanlan.zhihu.com/p/687838009)

---

## 5.2 Point of Unification (PoU) 与 Point of Coherency (PoC)

### 5.2.1 概念定义

| 点 | 定义 | 作用 |
|-----|------|------|
| **PoU** (Point of Unification) | I-Cache 和 D-Cache 统一的点 | 确保指令和数据看到相同内容 |
| **PoC** (Point of Coherency) | 所有观察者都能看到相同内存内容的点 | 确保多核/DMA 一致性 |

```
内存层次结构中的位置:

         CPU Core
            │
    ┌───────┴───────┐
    │               │
  L1 I$           L1 D$
    │               │
    └───────┬───────┘
            │
       ════════════  ← PoU (I$ 和 D$ 统一的点)
            │
          L2 $
            │
       ════════════  ← PoC (所有观察者统一的点)
            │
          DRAM
```

### 5.2.2 缓存维护目标

- **`DC CVAU`**: Clean D-Cache to PoU → 确保数据对 I-Cache 可见
- **`DC CVAC`**: Clean D-Cache to PoC → 确保数据对其他观察者可见
- **`DC CIVAC`**: Clean & Invalidate to PoC → 清除并使失效

---

## 5.3 缓存维护指令

### 5.3.1 DC 指令 (Data Cache)

| 指令 | 全称 | 操作 |
|------|------|------|
| `DC CVAU` | Clean by VA to PoU | 将脏数据写回 PoU |
| `DC CVAC` | Clean by VA to PoC | 将脏数据写回 PoC |
| `DC CIVAC` | Clean & Invalidate by VA to PoC | 写回并使失效 |
| `DC IVAC` | Invalidate by VA to PoC | 仅使失效 |
| `DC ZVA` | Zero by VA | 清零缓存行 |

### 5.3.2 IC 指令 (Instruction Cache)

| 指令 | 全称 | 操作 |
|------|------|------|
| `IC IALLUIS` | Invalidate All to PoU, Inner Shareable | 无效化所有 I-Cache (广播) |
| `IC IALLU` | Invalidate All to PoU | 无效化当前核的 I-Cache |
| `IC IVAU` | Invalidate by VA to PoU | 按 VA 无效化 I-Cache |

### 5.3.3 wxshadow 中的缓存刷新

在 `wxshadow_internal.h` 中：

```c
/*
 * wxshadow_flush_kern_dcache_area - clean dcache to PoU for a kernel VA range.
 *
 * After writing to a shadow page via kernel VA (memcpy / copy_from_user),
 * the dirty dcache lines must be cleaned to the Point of Unification so that
 * subsequent instruction fetches (via user VA) see the updated data.
 *
 * Using kernel VA for dc cvau is critical because:
 *  - The kernel VA is always mapped (TTBR1), so dc cvau never silently fails.
 *  - In cross-process patching (pid != 0), the target's user VA is NOT mapped
 *    in the calling process's TTBR0, so dc cvau at user VA would be a NOP.
 *  - dcache is PIPT, so cleaning by kernel VA cleans the same physical line
 *    that instruction fetch via user VA will access.
 */
static inline void wxshadow_flush_kern_dcache_area(unsigned long kva, unsigned long size)
{
    unsigned long addr, end;
    u64 ctr_el0, line_size;

    /* Read cache line size from CTR_EL0.DminLine */
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr_el0));
    line_size = 4 << ((ctr_el0 >> 16) & 0xf);  // DminLine in bits [19:16]

    end = kva + size;
    for (addr = kva & ~(line_size - 1); addr < end; addr += line_size)
        asm volatile("dc cvau, %0" : : "r"(addr) : "memory");

    asm volatile("dsb ish" : : : "memory");  // Data Synchronization Barrier
}
```

### 5.3.4 I-Cache 刷新

```c
static inline void wxshadow_flush_icache_range(unsigned long start, unsigned long end)
{
    if (kfunc___flush_icache_range) {
        kfunc___flush_icache_range(start, end);
        asm volatile("isb" : : : "memory");
        return;
    }
    /* Fallback: global icache invalidate (dcache must already be clean) */
    asm volatile("ic ialluis" : : : "memory");
    asm volatile("dsb ish" : : : "memory");
    asm volatile("isb" : : : "memory");
}

static inline void wxshadow_flush_icache_page(unsigned long addr)
{
    wxshadow_flush_icache_range(addr & PAGE_MASK, (addr & PAGE_MASK) + PAGE_SIZE);
}
```

### 5.3.5 参考资源

- [ARM Documentation - Cache Maintenance Operations](https://developer.arm.com/documentation/100236/0001/Register-Descriptions/AArch64-system-registers/AArch64-Cache-maintenance-operations)
- [AArch64 Cache维护指令](https://zhuanlan.zhihu.com/p/677750807)

---

## 5.4 CTR_EL0 寄存器

### 5.4.1 寄存器结构

CTR_EL0 (Cache Type Register) 提供缓存信息：

```
CTR_EL0:
┌─────────────────────────────────────────────────────────────┐
│ 31   28 │ 27   24 │ 23   20 │ 19   16 │ 15   14 │ 13    0  │
├─────────────────────────────────────────────────────────────┤
│ CWG     │ ERG     │ DminLine │ IminLine │ L1Ip   │ ...     │
└─────────────────────────────────────────────────────────────┘

CWG (Cache Write-back Granule): bits [31:28]
  - 缓存写回粒度的 log2 值

ERG (Exclusives Reservation Granule): bits [27:24]
  - 独占保留粒度的 log2 值

DminLine (D-Cache Minimum Line): bits [19:16]
  - 数据缓存行大小 = 4 << DminLine

IminLine (I-Cache Minimum Line): bits [3:0]
  - 指令缓存行大小 = 4 << IminLine
```

### 5.4.2 获取缓存行大小

```c
// 在 wxshadow_internal.h 中
static inline void wxshadow_flush_kern_dcache_area(unsigned long kva, unsigned long size)
{
    u64 ctr_el0, line_size;

    /* Read cache line size from CTR_EL0.DminLine */
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr_el0));
    line_size = 4 << ((ctr_el0 >> 16) & 0xf);

    // 按 cache line 边界对齐刷新
    for (addr = kva & ~(line_size - 1); addr < end; addr += line_size)
        asm volatile("dc cvau, %0" : : "r"(addr) : "memory");
}
```

### 5.4.3 参考资源

- [ARM Documentation - CTR_EL0](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/CTR-EL0--Cache-Type-Register)

---

## 5.5 内存屏障

### 5.5.1 屏障指令

| 指令 | 全称 | 作用 |
|------|------|------|
| `DSB ISH` | Data Synchronization Barrier, Inner Shareable | 等待所有内存访问完成 |
| `DMB ISH` | Data Memory Barrier, Inner Shareable | 确保内存访问顺序 |
| `ISB` | Instruction Synchronization Barrier | 刷新流水线，重新取指 |

### 5.5.2 缓存刷新的正确顺序

```
代码修改流程:
  1. 写入新代码到内存 (经过 D-Cache)
        │
        ▼
  2. DSB ISH (确保写入完成)
        │
        ▼
  3. DC CVAU (Clean D-Cache to PoU)
        │
        ▼
  4. DSB ISH (确保 Clean 完成)
        │
        ▼
  5. IC IALLUIS (Invalidate I-Cache)
        │
        ▼
  6. DSB ISH (确保 Invalidate 完成)
        │
        ▼
  7. ISB (确保 CPU 重新取指)
        │
        ▼
  8. 执行新代码
```

### 5.5.3 wxshadow 中的完整刷新流程

```c
// 1. 写入 shadow 页面
memcpy((void *)(shadow_vaddr + offset), src, len);

// 2. 刷新 D-Cache 到 PoU
wxshadow_flush_kern_dcache_area(shadow_vaddr, PAGE_SIZE);
// 内部包含: dc cvau 循环 + dsb ish

// 3. 刷新 I-Cache
wxshadow_flush_icache_page(page_addr);
// 内部包含: ic ialluis + dsb ish + isb
```

---

## 5.6 wxshadow 的缓存管理策略

### 5.6.1 何时需要刷新缓存

| 操作 | D-Cache | I-Cache | 原因 |
|------|---------|---------|------|
| 写入 BRK 到 shadow | ✅ CVAU | ✅ IALLUIS | 修改了代码 |
| 写入 patch 到 shadow | ✅ CVAU | ✅ IALLUIS | 修改了代码 |
| 切换到 shadow 页 | ❌ | ✅ IALLUIS | 执行新映射的代码 |
| 切换到 original 页 | ❌ | ✅ IALLUIS | 执行原始代码 |

### 5.6.2 使用内核 VA 刷新的关键

```c
/*
 * 使用内核 VA 进行 dc cvau 的关键原因:
 *
 * 1. 内核 VA 始终映射 (TTBR1)
 *    - 在任何进程上下文中都可以访问
 *    - dc cvau 不会静默失败
 *
 * 2. 跨进程修改 (pid != 0)
 *    - 目标进程的用户 VA 不在当前进程的 TTBR0
 *    - 使用用户 VA 的 dc cvau 会是 NOP
 *
 * 3. D-Cache 是 PIPT
 *    - 通过内核 VA 刷新同一物理缓存行
 *    - 指令取指通过用户 VA 访问相同的物理缓存
 */
```

### 5.6.3 刷新开销优化

```c
enum wxshadow_shadow_flush_mode {
    WXSHADOW_SHADOW_FLUSH_CACHELINE = 0,  // 只刷新修改的缓存行
    WXSHADOW_SHADOW_FLUSH_PAGE,            // 刷新整个页面
};

static int write_shadow_bytes(struct wxshadow_page *page_info,
                              unsigned long page_addr, unsigned long offset,
                              const void *src, unsigned long len,
                              enum wxshadow_shadow_flush_mode flush_mode,
                              bool flush_icache)
{
    unsigned long shadow_vaddr = (unsigned long)page_info->shadow_page;

    memcpy((void *)(shadow_vaddr + offset), src, len);

    if (flush_mode == WXSHADOW_SHADOW_FLUSH_PAGE) {
        wxshadow_flush_kern_dcache_area(shadow_vaddr, PAGE_SIZE);
    } else {
        // 只刷新修改的缓存行 (64 字节对齐)
        wxshadow_flush_kern_dcache_area(shadow_vaddr + (offset & ~63UL), 64);
    }

    if (flush_icache)
        wxshadow_flush_icache_page(page_addr);

    return 0;
}
```

---

## 5.7 本章小结

### 关键要点

1. **D-Cache 与 I-Cache 分离**: 需要手动维护一致性
2. **PoU**: I-Cache 和 D-Cache 统一的点
3. **DC CVAU**: 将 D-Cache 脏数据写回 PoU
4. **IC IALLUIS**: 无效化所有 I-Cache
5. **屏障必不可少**: DSB + ISB 确保操作完成
6. **使用内核 VA**: 跨进程修改时必须使用内核虚拟地址

### 与 wxshadow 的关联

```
写入 shadow 页面 (memcpy)
        │
        ▼
    DC CVAU (D-Cache → PoU)
        │
        ▼
    DSB ISH
        │
        ▼
    IC IALLUIS (Invalidate I-Cache)
        │
        ▼
    DSB ISH + ISB
        │
        ▼
CPU 执行 shadow 页面中的新代码
```

### 下一章预告

下一章将深入讲解 **Linux 内存管理 - mm_struct**，包括:
- mm_struct 结构体详解
- pgd 指针
- mm->context.id 与 ASID
- 引用计数管理

---

## 参考资料

1. [ARM Cache操作指令详解](https://zhuanlan.zhihu.com/p/687838009)
2. [ARM Documentation - Cache Maintenance Operations](https://developer.arm.com/documentation/100236/0001/Register-Descriptions/AArch64-system-registers/AArch64-Cache-maintenance-operations)
3. [AArch64 Cache维护指令](https://zhuanlan.zhihu.com/p/677750807)
4. [Linux内核机制 - 处理器缓存](https://blog.csdn.net/m0_67391870/article/details/123494693)
5. [Android Kernel cache.S](https://android.googlesource.com/kernel/msm.git/+/android-msm-anthias-3.10-lollipop-wear-release/arch/arm64/mm/cache.S)
