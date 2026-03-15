# 第十六章: Shadow Page 技术原理

## 本章概述

Shadow Page 是 wxshadow 的核心技术，通过在用户进程代码段设置隐藏断点，实现调试器无法检测的断点功能。本章深入讲解 Shadow Page 的原理和实现。

## 16.1 W^X 保护

### 16.1.1 什么是 W^X

W^X (Write XOR Execute) 是一种安全策略：
- 页面不能同时可写和可执行
- 防止代码注入攻击

```
传统内存权限:
  rwx - 可读可写可执行 (危险)

W^X 保护:
  r--  可读
  -w-  可写
  --x  可执行
  rw-  可读可写
  r-x  可读可执行
  -wx  可写可执行 (禁止)
  rwx  可读可写可执行 (禁止)
```

### 16.1.2 传统软件断点

```c
/* GDB 设置断点 */
ptrace(PTRACE_POKETEXT, pid, addr, BRK_INSN);

/* 问题: 可以通过读取内存检测到 */
ptrace(PTRACE_PEEKTEXT, pid, addr, &data);
// data == BRK_INSN → 检测到断点
```

---

## 16.2 Shadow Page 原理

### 16.2.1 核心思想

使用两个物理页映射到同一个虚拟地址：
- **原始页**: 包含原始代码
- **Shadow 页**: 包含修改后的代码 (带 BRK)

```
┌─────────────────────────────────────────────────────────────┐
│                    Shadow Page 机制                          │
├─────────────────────────────────────────────────────────────┤
│                                                              │
│   用户虚拟地址 0x7b5c001000                                  │
│         │                                                    │
│         │ PTE 根据状态指向不同物理页                         │
│         │                                                    │
│    ┌────┴────┐                                              │
│    │         │                                               │
│    ▼         ▼                                               │
│ ┌──────┐  ┌──────┐                                          │
│ │Orig  │  │Shadow│                                          │
│ │Page  │  │Page  │                                          │
│ │      │  │      │                                          │
│ │mov x0│  │BRK #7│ ← 断点指令                               │
│ │add x1│  │add x1│                                          │
│ │ret   │  │ret   │                                          │
│ └──────┘  └──────┘                                          │
│   r--       --x                                              │
│                                                              │
│ 读取时 → 映射到原始页 (r--) → 看到原始代码                   │
│ 执行时 → 映射到 shadow 页 (--x) → 触发 BRK                  │
└─────────────────────────────────────────────────────────────┘
```

### 16.2.2 页面状态机

```c
enum wxshadow_state {
    WX_STATE_NONE = 0,      /* 无 shadow */
    WX_STATE_ORIGINAL,      /* VA → 原始页 (r--) */
    WX_STATE_SHADOW_X,      /* VA → shadow 页 (--x) */
    WX_STATE_STEPPING,      /* VA → 原始页 (r-x) 单步 */
    WX_STATE_DORMANT,       /* hook 已退休，shadow 保留 */
};
```

### 16.2.3 状态转换图

```
                    设置断点
    NONE ───────────────────────→ SHADOW_X
     │                               │
     │                          执行 BRK
     │                               │
     │                               ▼
     │     ┌────────────────── ORIGINAL
     │     │                       │
     │     │   begin_stepping      │
     │     │       │               │
     │     │       ▼               │ 读取操作
     │     │   STEPPING            │
     │     │       │               │
     │     │   finish_stepping     │
     │     │       │               │
     │     └───────┴───────────────┘
     │                               │
     │                         resume_shadow
     │                               │
     └───────────────────────────────┘
                                     │
                               释放断点
                                     │
                                     ▼
                                   NONE
```

---

## 16.3 页面状态详解

### 16.3.1 SHADOW_X (--x)

- **PTE 指向**: Shadow 页面
- **权限**: 仅执行 (--x)
- **效果**:
  - 执行时触发 BRK
  - 读取时触发权限错误 (然后切换到 ORIGINAL)

```c
/* 激活 shadow 页面 */
int wxshadow_page_activate_shadow(struct wxshadow_page *page, void *vma,
                                  unsigned long addr)
{
    u64 entry = make_pte(page->pfn_shadow, 0);  // prot=0 → --x
    set_pte(pte, entry);
    wxshadow_flush_tlb_page(vma, addr);
    page->state = WX_STATE_SHADOW_X;
    return 0;
}
```

### 16.3.2 ORIGINAL (r--)

- **PTE 指向**: 原始页面
- **权限**: 仅读 (r--)
- **效果**:
  - 读取时看到原始代码
  - 执行时触发权限错误 (然后切换到 STEPPING)

```c
/* 进入原始页面 (读保护) */
int wxshadow_page_enter_original(struct wxshadow_page *page, void *vma,
                                 unsigned long addr)
{
    u64 entry = wxshadow_build_hidden_original_pte(page);
    // entry |= PTE_USER | PTE_RDONLY | PTE_UXN
    set_pte(pte, entry);
    wxshadow_flush_tlb_page(vma, addr);
    page->state = WX_STATE_ORIGINAL;
    return 0;
}
```

### 16.3.3 STEPPING (r-x)

- **PTE 指向**: 原始页面
- **权限**: 可读可执行 (r-x)
- **效果**:
  - 单步执行原始指令
  - 完成后切回 SHADOW_X

```c
/* 进入单步状态 */
int wxshadow_page_begin_stepping(struct wxshadow_page *page, void *vma,
                                 unsigned long addr, void *task)
{
    u64 entry = wxshadow_build_stepping_original_pte(page);
    // entry |= PTE_USER | PTE_RDONLY
    // entry &= ~PTE_UXN (允许执行)
    set_pte(pte, entry);
    wxshadow_flush_tlb_page(vma, addr);
    page->state = WX_STATE_STEPPING;
    page->stepping_task = task;
    kfunc_user_enable_single_step(task);
    return 0;
}
```

---

## 16.4 断点处理流程

### 16.4.1 BRK Handler

```c
int wxshadow_brk_handler(struct pt_regs *regs, unsigned int esr)
{
    unsigned long addr = regs->pc;
    struct wxshadow_page *page;
    void *mm = kfunc_get_task_mm(current);
    int i, j;

    /* 检查 imm */
    if ((esr & 0xFFFF) != WXSHADOW_BRK_IMM)
        return DBG_HOOK_ERROR;

    /* 查找 shadow 页面 */
    page = wxshadow_find_page(mm, addr);
    if (!page || page->state != WX_STATE_SHADOW_X) {
        wxshadow_page_put(page);
        return DBG_HOOK_ERROR;
    }

    /* 应用寄存器修改 */
    for (i = 0; i < page->nr_bps; i++) {
        struct wxshadow_bp *bp = &page->bps[i];
        if (bp->addr == addr && bp->active) {
            for (j = 0; j < bp->nr_reg_mods; j++) {
                struct wxshadow_reg_mod *mod = &bp->reg_mods[j];
                if (mod->enabled) {
                    if (mod->reg_idx <= 30)
                        regs->regs[mod->reg_idx] = mod->value;
                    else if (mod->reg_idx == 31)
                        regs->sp = mod->value;
                }
            }
        }
    }

    /* 进入单步执行 */
    wxshadow_page_begin_stepping(page, vma, addr, current);
    wxshadow_page_put(page);
    kfunc_mmput(mm);

    return DBG_HOOK_HANDLED;
}
```

### 16.4.2 Step Handler

```c
int wxshadow_step_handler(struct pt_regs *regs, unsigned int esr)
{
    unsigned long addr = regs->pc;
    struct wxshadow_page *page;
    void *mm = kfunc_get_task_mm(current);

    page = wxshadow_find_page(mm, addr);
    if (!page || page->state != WX_STATE_STEPPING) {
        wxshadow_page_put(page);
        return DBG_HOOK_ERROR;
    }

    /* 禁用单步 */
    kfunc_user_disable_single_step(current);

    /* 切回 shadow 页面 */
    wxshadow_page_finish_stepping(page, vma, addr, current);

    wxshadow_page_put(page);
    kfunc_mmput(mm);

    return DBG_HOOK_HANDLED;
}
```

---

## 16.5 隐藏效果

### 16.5.1 为什么无法检测

| 检测方法 | 结果 | 原因 |
|----------|------|------|
| `ptrace(PTRACE_PEEKTEXT)` | 原始代码 | PTE 指向原始页 (r--) |
| `/proc/pid/mem` 读取 | 原始代码 | 同上 |
| `mprotect` 检查 | 正常权限 | PTE 权限看起来正常 |
| 代码校验和 | 匹配 | 读取的是原始代码 |
| 执行代码 | 触发 BRK | 执行时 PTE 指向 shadow |

### 16.5.2 攻击者视角

```c
/* 攻击者尝试检测断点 */
void detect_breakpoint(void *addr)
{
    unsigned int code;

    /* 方法1: 读取内存 */
    code = *(unsigned int *)addr;
    if (code == 0xD4200000) {
        printf("检测到断点!\n");  // 不会触发
    }

    /* 方法2: 通过 /proc/self/mem */
    read(mem_fd, &code, sizeof(code));
    if (code == 0xD4200000) {
        printf("检测到断点!\n");  // 不会触发
    }

    /* 方法3: 执行代码 */
    ((void (*)(void))addr)();  // 触发 BRK
}
```

---

## 16.6 本章小结

### 关键要点

1. **Shadow Page**: 两份物理页映射同一虚拟地址
2. **状态机**: SHADOW_X ↔ ORIGINAL ↔ STEPPING
3. **读执行分离**: 读取原始代码，执行 shadow 代码
4. **隐藏断点**: 无法通过读取内存检测
5. **单步恢复**: 执行原始指令后切回 shadow

### 优势

- 完全隐藏的软件断点
- 支持寄存器修改
- 支持代码 patch
- 绕过反调试检测

---

## 参考资料

1. [ARM64 Memory Management](https://developer.arm.com/documentation/)
2. [W^X 安全策略](https://en.wikipedia.org/wiki/W%5EX)
