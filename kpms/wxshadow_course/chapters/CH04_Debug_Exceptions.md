# 第四章: ARM64 调试异常机制

## 本章概述

本章深入讲解 ARM64 的调试异常机制，包括软件断点 (BRK) 和单步调试 (Single Step)。这些是 wxshadow 实现隐藏断点的核心技术基础。

## 4.1 BRK 指令

### 4.1.1 指令编码

BRK 是 ARM64 的软件断点指令，编码格式：

```
BRK #<imm16>

编码格式 (32位):
┌────────────────────────────────────────────────────────┐
│ 31    16 │ 15                                     0  │
├────────────────────────────────────────────────────────┤
│  0xD420  │              imm16 (16-bit immediate)      │
└────────────────────────────────────────────────────────┘

完整编码: 0xD4200000 | imm16
```

**示例**:
| 指令 | 编码 |
|------|------|
| `BRK #0` | `0xD4200000` |
| `BRK #1` | `0xD4200020` |
| `BRK #0x7` | `0xD42000E0` |
| `BRK #0x1234` | `0xD4224680` |

> **注意**: imm16 编码在 bits [20:5]，所以实际编码为 `0xD4200000 | (imm16 << 5)`，而非简单拼接。

### 4.1.2 wxshadow 中的 BRK 定义

在 `wxshadow.h` 中：

```c
/* BRK immediate value */
#define WXSHADOW_BRK_IMM        0x007

/* BRK instruction encoding */
#define AARCH64_BREAK_MON       0xd4200000
#define WXSHADOW_BRK_INSN       (AARCH64_BREAK_MON | (WXSHADOW_BRK_IMM << 5))
// WXSHADOW_BRK_INSN = 0xD42000E0
```

**注意**: imm16 实际编码在 bits [20:5] (共 16 位)：

```
BRK #imm16 编码细节:
  bits [31:24]: 1101 0100 (0xD4)
  bits [23:21]: 001
  bits [20:5]:  imm16 (16位立即数)
  bits [4:0]:   00000

实际计算: 0xD4200000 | (imm16 << 5)
例如: BRK #7 → 0xD4200000 | (7 << 5) = 0xD42000E0
```

### 4.1.3 BRK 执行行为

当执行 BRK 指令时：

1. **触发异常**: 产生同步异常 (Breakpoint Instruction exception)
2. **进入 EL1**: 异常级别提升到 EL1 (内核态)
3. **记录 ESR_EL1**:
   - EC (Exception Class) = `0x3C` (BRK instruction)
   - ISS[15:0] = imm16 (立即数)

4. **保存返回地址**: ELR_EL1 指向 BRK 指令本身

### 4.1.4 参考资源

- [ARM Documentation - BRK Instruction](https://developer.arm.com/documentation/ddi0602/latest/Base-Instructions/BRK--Breakpoint-instruction-)
- [Stanford ARM64 BRK Reference](https://www.scs.stanford.edu/~zyedidia/arm64/brk.html)

---

## 4.2 ESR_EL1 寄存器

### 4.2.1 ESR_EL1 结构

ESR_EL1 (Exception Syndrome Register) 记录异常的详细信息：

```
ESR_EL1:
┌────────────────────────────────────────────────────────┐
│ 63   37 │ 36  32 │ 31   26 │ 25 │ 24              0  │
├────────────────────────────────────────────────────────┤
│  RES0   │  ISS2  │   EC    │ IL │       ISS         │
└────────────────────────────────────────────────────────┘

EC (Exception Class): bits [31:26]
IL (Instruction Length): bit [25], 1=32-bit instruction
ISS (Instruction Specific Syndrome): bits [24:0]
ISS2 (ISS extension): bits [36:32], 部分异常类型使用
```

### 4.2.2 关键 EC 值

| EC 值 | 描述 |
|-------|------|
| `0x00` | Unknown reason |
| `0x03` | HLT instruction |
| `0x15` | SVC instruction (系统调用) |
| `0x20` | Instruction Abort from lower EL |
| `0x21` | Instruction Abort from same EL |
| `0x24` | Data Abort from lower EL (用户态缺页) |
| `0x25` | Data Abort from same EL |
| `0x32` | Software Step from lower EL (单步调试) |
| `0x33` | Software Step from same EL |
| `0x3C` | BRK instruction (软件断点) |

### 4.2.3 BRK 的 ISS 格式

对于 BRK 指令 (EC = 0x3C)：

```
ISS for BRK:
┌────────────────────────────────────────────────────────┐
│ 24   16 │ 15                                       0  │
├────────────────────────────────────────────────────────┤
│  RES0   │              imm16                         │
└────────────────────────────────────────────────────────┘
```

### 4.2.4 wxshadow 中的 ESR 解析

在 `wxshadow_internal.h` 中：

```c
/* ESR parsing macros */
#define ESR_ELx_EC_SHIFT        26
#define ESR_ELx_EC_MASK         (0x3FUL << ESR_ELx_EC_SHIFT)
#define ESR_ELx_EC(esr)         (((esr) & ESR_ELx_EC_MASK) >> ESR_ELx_EC_SHIFT)

#define ESR_ELx_IL_SHIFT        25
#define ESR_ELx_IL              (1UL << ESR_ELx_IL_SHIFT)

#define ESR_ELx_ISS_MASK        0x01FFFFFFUL

/* BRK immediate extraction */
static inline u16 esr_brk_imm(u32 esr)
{
    return (u16)(esr & 0xFFFF);
}
```

### 4.2.5 参考资源

- [ARM Documentation - ESR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/ESR-EL1--Exception-Syndrome-Register--EL1-)

---

## 4.3 brk_handler 处理流程

### 4.3.1 Linux 内核的 BRK 处理

当 BRK 异常发生时，Linux 内核的处理流程：

```
异常向量表 (vectors)
    │
    ▼
el0_sync (用户态同步异常)
    │
    ├─→ 读取 ESR_EL1
    │
    ├─→ 判断 EC == 0x3C (BRK)
    │
    ▼
call_debug_hook (brk_handler)
    │
    ├─→ 遍历 break_hook 链表
    │
    ├─→ 匹配 imm 值
    │
    ▼
调用对应的 hook 函数
```

### 4.3.2 break_hook 结构

```c
/* Linux 内核的 break_hook 结构 (arch/arm64/include/asm/debug-monitors.h) */
struct break_hook {
    struct list_head node;
    int (*fn)(struct pt_regs *regs, unsigned int esr);
    u16 imm;        /* 要匹配的立即数 */
    u16 mask;       /* 匹配掩码 */
};
```

### 4.3.3 wxshadow 的 BRK Hook

wxshadow 使用两种方式 hook brk_handler：

**方式1: 直接 Hook (优先)**

```c
// 在 wxshadow_handlers.c 中
int wxshadow_brk_handler(struct pt_regs *regs, unsigned int esr)
{
    u32 imm = esr & 0xFFFF;

    /* 检查是否是我们的 BRK */
    if (imm != WXSHADOW_BRK_IMM)
        return DBG_HOOK_ERROR;  // 不处理，传递给下一个 handler

    /* 处理 shadow 页面断点 */
    // ... 断点处理逻辑 ...

    return DBG_HOOK_HANDLED;
}

// 安装 hook
hook_wrap2(kfunc_brk_handler,
           brk_handler_before, NULL, NULL);
```

**方式2: register_user_break_hook API (备选)**

```c
static struct wx_break_hook wx_brk_hook = {
    .fn = wxshadow_brk_handler,
    .imm = WXSHADOW_BRK_IMM,
    .mask = 0xFFFF,  // 精确匹配
};

// 注册
kfunc_register_user_break_hook(&wx_brk_hook);
```

### 4.3.4 参考资源

- [Linux Kernel - debug-monitors.h](https://github.com/torvalds/linux/blob/master/arch/arm64/include/asm/debug-monitors.h)
- [Linux Kernel - traps.c](https://github.com/torvalds/linux/blob/master/arch/arm64/kernel/traps.c)

---

## 4.4 单步调试 (Single Step)

### 4.4.1 单步调试原理

单步调试允许每次执行一条指令后暂停。ARM64 通过以下机制实现：

1. **MDSCR_EL1.SS**: 软件单步使能位
2. **PSTATE.SS**: 当前单步状态

```
单步调试流程:
  1. 设置 MDSCR_EL1.SS = 1
  2. 设置 SPSR.SS = 1 (异常返回后启用单步)
  3. 执行 ERET 返回用户态
  4. 执行一条指令
  5. 触发 Software Step 异常
  6. 进入 single_step_handler
```

### 4.4.2 MDSCR_EL1 寄存器

```
MDSCR_EL1 (Monitor Debug System Control Register):
┌────────────────────────────────────────────────────────┐
│ 31   16 │ 15 │ 14 │ 13 │ 12 │ 11 │ ... │ 0           │
├────────────────────────────────────────────────────────┤
│  RES0   │ SS │ ... │ ... │ ... │ ... │ ...          │
└────────────────────────────────────────────────────────┘

SS (Software Step): bit [15]
  0 = 软件单步禁用
  1 = 软件单步启用
```

### 4.4.3 wxshadow 中的单步使用

当 BRK 触发后，wxshadow 需要单步执行原始指令：

```c
// 在 wxshadow_handlers.c 中
int wxshadow_brk_handler(struct pt_regs *regs, unsigned int esr)
{
    // ... 处理断点逻辑 ...

    /* 切换到原始页面，启用单步 */
    wxshadow_page_begin_stepping(page, vma, addr, current);

    /* 启用单步执行 */
    kfunc_user_enable_single_step(current);

    return DBG_HOOK_HANDLED;
}
```

### 4.4.4 参考资源

- [ARM Documentation - MDSCR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/MDSCR-EL1--Monitor-Debug-System-Control-Register)
- [Exploring Arm Debug Architecture](https://zhuanlan.zhihu.com/p/639899970)

---

## 4.5 single_step_handler 处理流程

### 4.5.1 Software Step 异常

当单步执行完成后，触发 Software Step 异常：

```
异常类型: Software Step exception
ESR_EL1.EC = 0x32 (Software Step from lower EL)
```

### 4.5.2 wxshadow 的 Step Handler

```c
int wxshadow_step_handler(struct pt_regs *regs, unsigned int esr)
{
    struct wxshadow_page *page;
    unsigned long addr = regs->pc;

    /* 查找对应的 shadow 页面 */
    page = wxshadow_find_page(mm, addr);
    if (!page)
        return DBG_HOOK_ERROR;

    /* 检查是否处于 STEPPING 状态 */
    if (page->state != WX_STATE_STEPPING)
        return DBG_HOOK_ERROR;

    /* 禁用单步 */
    kfunc_user_disable_single_step(current);

    /* 切换回 shadow 页面 */
    wxshadow_page_finish_stepping(page, vma, addr, current);

    return DBG_HOOK_HANDLED;
}
```

### 4.5.3 Step Hook 安装

与 BRK hook 类似，wxshadow 使用两种方式：

**方式1: 直接 Hook**

```c
hook_wrap2(kfunc_single_step_handler,
           single_step_handler_before, NULL, NULL);
```

**方式2: register_user_step_hook API**

```c
static struct wx_step_hook wx_step_hook = {
    .fn = wxshadow_step_handler,
};

kfunc_register_user_step_hook(&wx_step_hook);
```

---

## 4.6 wxshadow 的断点处理完整流程

### 4.6.1 状态机

```
                 设置断点
    NONE ─────────────────────→ SHADOW_X
                                  │
                            执行 BRK
                                  │
                                  ▼
    ORIGINAL ←─── enter_original ─┤
       │                          │
       │                    单步执行
       │                          │
       │                          ▼
    STEPPING ←── begin_stepping ──┤
       │                          │
       │                    step handler
       │                          │
       └──────────────────────────┘
                                  │
                            resume_shadow
                                  │
                                  ▼
                              SHADOW_X
```

### 4.6.2 完整流程代码

```c
// 1. BRK Handler
int wxshadow_brk_handler(struct pt_regs *regs, unsigned int esr)
{
    WX_HANDLER_ENTER();

    // 检查 imm
    if ((esr & 0xFFFF) != WXSHADOW_BRK_IMM)
        goto out;

    // 查找 shadow 页面
    page = wxshadow_find_page(mm, addr);
    if (!page || page->state != WX_STATE_SHADOW_X)
        goto out;

    // 应用寄存器修改
    for (i = 0; i < page->nr_bps; i++) {
        if (page->bps[i].addr == addr) {
            for (j = 0; j < page->bps[i].nr_reg_mods; j++) {
                regs->regs[page->bps[i].reg_mods[j].reg_idx] =
                    page->bps[i].reg_mods[j].value;
            }
        }
    }

    // 切换到原始页面 (r--)
    wxshadow_page_enter_original(page, vma, addr);

    // 然后切换到 STEPPING (r-x)
    wxshadow_page_begin_stepping(page, vma, addr, current);

    // 启用单步
    kfunc_user_enable_single_step(current);

    WX_HANDLER_EXIT();
    return DBG_HOOK_HANDLED;

out:
    WX_HANDLER_EXIT();
    return DBG_HOOK_ERROR;
}

// 2. Step Handler
int wxshadow_step_handler(struct pt_regs *regs, unsigned int esr)
{
    WX_HANDLER_ENTER();

    page = wxshadow_find_page(mm, addr);
    if (!page || page->state != WX_STATE_STEPPING)
        goto out;

    // 禁用单步
    kfunc_user_disable_single_step(current);

    // 切换回 shadow 页面
    wxshadow_page_finish_stepping(page, vma, addr, current);

    WX_HANDLER_EXIT();
    return DBG_HOOK_HANDLED;

out:
    WX_HANDLER_EXIT();
    return DBG_HOOK_ERROR;
}
```

---

## 4.7 本章小结

### 关键要点

1. **BRK 指令**: 编码为 `0xD4200000 | (imm16 << 5)`，触发 EC=0x3C 异常
2. **ESR_EL1**: 记录异常信息，EC 字段标识异常类型
3. **brk_handler**: Linux 内核处理 BRK 异常的入口点
4. **单步调试**: 通过 MDSCR_EL1.SS 和 PSTATE.SS 控制
5. **single_step_handler**: 处理 Software Step 异常

### 与 wxshadow 的关联

```
用户程序执行 BRK
        │
        ▼
    brk_handler
        │
        ├──→ 检查 imm == WXSHADOW_BRK_IMM
        │
        ├──→ 应用寄存器修改
        │
        ├──→ 切换到 STEPPING 状态
        │
        ▼
    启用单步执行
        │
        ▼
    执行原始指令
        │
        ▼
    single_step_handler
        │
        ├──→ 禁用单步
        │
        ▼
    切换回 SHADOW_X 状态
```

### 下一章预告

下一章将深入讲解 **ARM64 缓存一致性**，包括:
- D-Cache 与 I-Cache 的分离
- dc cvau 指令
- ic ialluis 指令
- wxshadow 中的缓存刷新策略

---

## 参考资料

1. [ARM Documentation - BRK Instruction](https://developer.arm.com/documentation/ddi0602/latest/Base-Instructions/BRK--Breakpoint-instruction-)
2. [ARM Documentation - MDSCR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/MDSCR-EL1--Monitor-Debug-System-Control-Register)
3. [ARM Documentation - DBGBCR_EL1](https://developer.arm.com/documentation/ddi0601/latest/AArch64-Registers/DBGBCR-n--EL1--Debug-Breakpoint-Control-Registers)
4. [Armv8-A Debug Overview (PDF)](https://developer.arm.com/-/media/Arm%2520Developer%2520Community/PDF/Learn%2520the%2520Architecture/Arm%2520V8A%2520self-hosted%2520debug.pdf)
5. [Stanford ARM64 BRK Reference](https://www.scs.stanford.edu/~zyedidia/arm64/brk.html)
