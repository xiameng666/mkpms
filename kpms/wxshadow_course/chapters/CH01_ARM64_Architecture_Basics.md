# 第一章: ARM64 体系结构基础

## 本章概述

本章介绍 ARM64 (AArch64) 体系结构的基础知识，为后续学习 wxshadow 模块涉及的页表操作、异常处理、缓存管理等高级主题打下基础。

## 1.1 ARM64 异常级别 (Exception Levels)

### 1.1.1 什么是异常级别

ARMv8-A 架构定义了 4 个异常级别 (EL0 - EL3)，用于实现不同级别的软件特权隔离。

| 级别 | 名称 | 特权级别 | 典型用途 |
|------|------|----------|----------|
| **EL0** | 用户态 | 最低 (无特权) | 用户应用程序 |
| **EL1** | 内核态 | 特权 | 操作系统内核 |
| **EL2** | 虚拟化 | 更高特权 | 虚拟机监视器 (Hypervisor) |
| **EL3** | 安全监视器 | 最高 | 安全监视器 (TrustZone) |

### 1.1.2 异常级别切换规则

**关键特性**: 异常级别只能在以下情况改变:

1. 处理器发生异常时
2. 从异常返回时 (ERET 指令)

```asm
// 读取当前异常级别
mrs x0, CurrentEL
ubfx x0, x0, #2, #2  // 提取 bits [3:2]
```

### 1.1.3 wxshadow 中的相关代码

在 `wxshadow_internal.h` 中，代码运行在 EL1 (内核态):

```c
// ARM64 内核虚拟地址高 16 位为 0xffff
static inline bool is_kva(unsigned long addr)
{
    return (addr >> 48) == 0xffff;  // TTBR1 地址范围
}
```

这反映了 ARM64 的地址空间划分:
- **TTBR0**: 用户空间地址 (高 16 位为 0x0000)
- **TTBR1**: 内核空间地址 (高 16 位为 0xffff)

### 1.1.4 参考资源

- [ARM Official Documentation - Exception Levels](https://developer.arm.com/documentation/102412/latest/Privilege-and-Exception-levels/Exception-levels)
- [ArceOS Hypervisor 2024 - EL Architecture](https://github.com/arceos-hypervisor/2024-virtualization-campus/blob/master/hypervisor/aarch64/ch1-el-architecture-runcode.md)
- [ARM64 Exception Levels and Security States](https://duetorun.com/blog/20230603/a64-exception-level/)

---

## 1.2 AArch64 寄存器

### 1.2.1 通用寄存器

AArch64 提供 31 个 64 位通用寄存器 (X0 - X30):

| 寄存器 | 别名 | 用途 |
|--------|------|------|
| X0 - X7 | - | 函数参数 / 返回值 |
| X8 | - | 间接结果寄存器 |
| X9 - X15 | - | 临时寄存器 |
| X16 - X17 | IP0, IP1 | 过程调用临时寄存器 |
| X18 | - | 平台寄存器 |
| X19 - X28 | - | 被调用者保存寄存器 |
| X29 | FP | 帧指针 |
| X30 | LR | 链接寄存器 (返回地址) |
| SP | - | 栈指针 |
| PC | - | 程序计数器 |

### 1.2.2 wxshadow 中的寄存器修改

在 `wxshadow.h` 中定义了寄存器修改结构:

```c
/* Register modification entry */
struct wxshadow_reg_mod {
    u8 reg_idx;             /* Register index (0-30 for x0-x30, 31=sp) */
    bool enabled;           /* Whether this modification is active */
    u64 value;              /* Value to set */
};
```

这允许在断点触发时修改寄存器的值。

### 1.2.3 PSTATE (Processor State)

PSTATE 是处理器状态的抽象，包含:

| 位 | 名称 | 描述 |
|----|------|------|
| N | Negative | 负数标志 |
| Z | Zero | 零标志 |
| C | Carry | 进位标志 |
| V | Overflow | 溢出标志 |
| D | Debug | 调试异常禁用 |
| A | SError | 系统错误异常禁用 |
| I | IRQ | IRQ 中断禁用 |
| F | FIQ | FIQ 中断禁用 |
| SS | Single Step | 单步调试标志 |

---

## 1.3 系统寄存器访问 (MRS/MSR)

### 1.3.1 指令格式

```asm
// MRS: 读取系统寄存器到通用寄存器
MRS Xd, <system_register>

// MSR: 将通用寄存器写入系统寄存器
MSR <system_register>, Xn
```

### 1.3.2 wxshadow 中使用的系统寄存器

在 `wxshadow_scan.c` 中读取 TCR_EL1:

```c
u64 tcr_el1;
asm volatile("mrs %0, tcr_el1" : "=r"(tcr_el1));
```

在 `wxshadow_pgtable.c` 中使用 TLBI 指令:

```c
// TLB 无效化操作
asm volatile("tlbi vale1is, %0" : : "r"(tlbi_val) : "memory");
asm volatile("dsb ish" : : : "memory");
asm volatile("isb" : : : "memory");
```

在 `wxshadow_internal.h` 中的地址转换:

```c
static inline unsigned long vaddr_to_paddr_at(unsigned long vaddr)
{
    u64 par;
    asm volatile("at s1e1r, %0" : : "r"(vaddr));  // 地址转换指令
    asm volatile("isb");
    asm volatile("mrs %0, par_el1" : "=r"(par));  // 读取转换结果
    if (par & 1)
        return 0;
    return (par & 0x0000FFFFFFFFF000UL) | (vaddr & 0xFFF);
}
```

### 1.3.3 常用系统寄存器

| 寄存器 | 用途 | wxshadow 使用场景 |
|--------|------|-------------------|
| CurrentEL | 当前异常级别 | 调试/验证 |
| TCR_EL1 | 翻译控制寄存器 | 获取 VA 位数、页大小 |
| TTBR0_EL1 | 用户空间页表基址 | ASID 检测 |
| TTBR1_EL1 | 内核空间页表基址 | - |
| PAR_EL1 | 物理地址结果 | 地址转换 |
| ESR_EL1 | 异常综合寄存器 | 异常处理 |
| ELR_EL1 | 异常链接寄存器 | 返回地址 |
| FAR_EL1 | 故障地址寄存器 | 缺页地址 |
| CTR_EL0 | 缓存类型寄存器 | 缓存行大小 |

### 1.3.4 参考资源

- [ARM Documentation - MSR (register)](https://developer.arm.com/documentation/ddi0602/2021-12/Base-Instructions/MSR--register---Move-general-purpose-register-to-System-Register-)
- [ARM Documentation - MRS](https://developer.arm.com/documentation/ddi0596/2021-06/Base-Instructions/MRS--Move-System-Register-?lang=en)
- [AArch64 Instruction Set Overview (PDF)](https://armkeil.blob.core.windows.net/developer/Files/pdf/graphics-and-multimedia/ARMv8_InstructionSetOverview.pdf)

---

## 1.4 异常向量表

### 1.4.1 异常类型

ARM64 定义了 4 种异常类型:

| 类型 | 描述 | 典型例子 |
|------|------|----------|
| **Synchronous** | 同步异常 | 系统调用 (SVC)、断点 (BRK)、缺页 |
| **IRQ** | 普通中断 | 定时器、外设中断 |
| **FIQ** | 快速中断 | 高优先级中断 |
| **SError** | 异步外部错误 | 总线错误、内存错误 |

### 1.4.2 向量表结构

每个异常级别 (EL1/EL2/EL3) 都有自己的向量表。向量表包含 16 个入口，每条 128 字节 (32 条指令):

```
Offset  Target EL       Exception Type
------  -----------     --------------
0x000   Current EL      SP_EL0      Synchronous
0x080   Current EL      SP_EL0      IRQ
0x100   Current EL      SP_EL0      FIQ
0x180   Current EL      SP_EL0      SError
0x200   Current EL      SP_ELx      Synchronous
0x280   Current EL      SP_ELx      IRQ
0x300   Current EL      SP_ELx      FIQ
0x380   Current EL      SP_ELx      SError
0x400   Lower EL        AArch64     Synchronous
0x480   Lower EL        AArch64     IRQ
0x500   Lower EL        AArch64     FIQ
0x580   Lower EL        AArch64     SError
0x600   Lower EL        AArch32     Synchronous
0x680   Lower EL        AArch32     IRQ
0x700   Lower EL        AArch32     FIQ
0x780   Lower EL        AArch32     SError
```

### 1.4.3 wxshadow 中的异常处理

wxshadow hook 了 `brk_handler` 和 `single_step_handler`:

```c
// 在 wxshadow_scan.c 中解析
kfunc_brk_handler = (void *)lookup_name_safe("brk_handler");
kfunc_single_step_handler = (void *)lookup_name_safe("single_step_handler");
```

当用户程序执行到 shadow 页中的 BRK 指令时:
1. CPU 触发同步异常 (BRK)
2. 跳转到 EL1 异常向量表
3. 内核调用 brk_handler
4. wxshadow 的 hook 被触发
5. 处理断点逻辑

### 1.4.4 参考资源

- [ARM Official Documentation - AArch64 Exception Model](https://developer.arm.com/documentation/102412/latest/)
- [AArch64 Interrupt and Exception Handling](https://krinkinmu.github.io/2021/01/10/aarch64-interrupt-handling.html)
- [ARM64 启动过程：异常向量表的设定](http://www.wowotech.net/armv8a_arch/238.html)

---

## 1.5 本章小结

### 关键要点

1. **异常级别 (EL)**: ARM64 有 4 个特权级别，wxshadow 运行在 EL1 (内核态)
2. **地址空间**: TTBR0 对应用户空间，TTBR1 对应内核空间
3. **系统寄存器**: 通过 MRS/MSR 指令访问，wxshadow 广泛使用
4. **异常向量表**: 处理各类异常，wxshadow hook 了 BRK 和单步处理

### 与 wxshadow 的关联

```
用户程序 (EL0)
    |
    | BRK 指令执行
    v
异常触发 (进入 EL1)
    |
    v
异常向量表 -> brk_handler
    |
    | wxshadow hook
    v
Shadow 页面处理
    |
    v
单步执行 -> single_step_handler
    |
    v
返回用户程序 (EL0)
```

### 下一章预告

下一章将深入讲解 **ARM64 虚拟内存系统**，包括:
- TCR_EL1 寄存器详解
- 页表结构 (PGD/PUD/PMD/PTE)
- PTE 权限位
- 地址翻译过程

---

## 参考资料

1. [ARM Architecture Reference Manual ARMv8](https://developer.arm.com/documentation/)
2. [ARM Official Documentation - Exception Levels](https://developer.arm.com/documentation/102412/latest/Privilege-and-Exception-levels/Exception-levels)
3. [AArch64 Instruction Set Overview (PDF)](https://armkeil.blob.core.windows.net/developer/Files/pdf/graphics-and-multimedia/ARMv8_InstructionSetOverview.pdf)
4. [Linux kernel source - arch/arm64/kernel/entry.S](https://github.com/torvalds/linux/blob/master/arch/arm64/kernel/entry.S)
