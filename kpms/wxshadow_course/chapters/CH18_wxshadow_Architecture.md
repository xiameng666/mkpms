# 第十八章: wxshadow 模块架构总览

## 本章概述

本章综合前面所学知识，全面梳理 wxshadow 模块的整体架构、工作流程和各组件之间的协作关系。

## 18.1 模块结构

### 18.1.1 文件组织

```
kpms/wxshadow/
├── wxshadow.h              # 公共接口和数据结构定义
├── wxshadow_internal.h     # 内部接口和辅助宏
├── wxshadow.c              # 模块入口和核心实现
├── wxshadow_bp.c           # 断点操作和 prctl hook
├── wxshadow_pgtable.c      # 页表操作
├── wxshadow_scan.c         # 符号解析和偏移扫描
└── wxshadow_client.c       # 用户态客户端
```

### 18.1.2 模块职责

| 文件 | 职责 |
|------|------|
| `wxshadow.c` | 模块初始化/卸载、全局状态、页面管理 |
| `wxshadow_bp.c` | 断点设置/删除、寄存器修改、patch |
| `wxshadow_pgtable.c` | 页表遍历、PTE 修改、TLB 刷新 |
| `wxshadow_scan.c` | 内核符号解析、结构体偏移检测 |
| `wxshadow_handlers.c` | BRK/Step/缺页/Fork 处理函数 |

---

## 18.2 核心数据结构

### 18.2.1 全局状态

```c
/* 全局变量 */
spinlock_t global_lock;              /* 保护 page_list */
struct list_head page_list;          /* 所有 shadow 页面链表 */
atomic_t wx_in_flight;               /* 正在执行的 handler 数量 */
int tlb_flush_mode;                  /* TLB 刷新模式 */
int16_t mm_context_id_offset;        /* mm->context.id 偏移 */
int16_t vma_vm_mm_offset;            /* VMA.vm_mm 偏移 */
```

### 18.2.2 wxshadow_page 结构

```c
struct wxshadow_page {
    struct list_head list;           /* 链接到全局 page_list */
    void *mm;                        /* 所属的 mm_struct */
    unsigned long page_addr;         /* 页面起始地址 */

    unsigned long pfn_original;      /* 原始页面 PFN */
    u64 pte_original;                /* 原始 PTE 快照 */
    unsigned long pfn_shadow;        /* Shadow 页面 PFN */
    void *shadow_page;               /* Shadow 页面内核 VA */

    enum wxshadow_state state;       /* 当前状态 */
    void *stepping_task;             /* 正在单步的 task */
    int brk_in_flight;               /* 处理中的 BRK 数量 */

    int refcount;                    /* 引用计数 */
    bool dead;                       /* 已标记死亡 */
    bool release_pending;            /* 等待释放 */
    bool logical_release_pending;    /* 逻辑释放待处理 */
    bool fork_paused;                /* fork 期间暂停 */
    atomic_t pte_lock;               /* per-page PTE 锁 */

    struct wxshadow_bp bps[128];     /* 断点数组 */
    int nr_bps;                      /* 断点数量 */
    struct wxshadow_patch patches[128]; /* Patch 数组 */
    int nr_patches;                  /* Patch 数量 */
    u64 next_mod_serial;             /* 修改序列号 */
};
```

### 18.2.3 wxshadow_bp 结构

```c
struct wxshadow_bp {
    unsigned long addr;              /* 断点地址 */
    bool active;                     /* 是否激活 */
    u64 serial;                      /* 写入顺序号 */
    struct wxshadow_reg_mod reg_mods[4]; /* 寄存器修改 */
    int nr_reg_mods;                 /* 修改数量 */
};

struct wxshadow_reg_mod {
    u8 reg_idx;                      /* 寄存器索引 (0-30, 31=SP) */
    bool enabled;                    /* 是否启用 */
    u64 value;                       /* 设置的值 */
};
```

---

## 18.3 初始化流程

```
module_init(wxshadow_init)
    │
    ├─→ resolve_symbols()           /* 解析内核符号 */
    │       │
    │       ├─→ 内存管理函数
    │       ├─→ 页面分配函数
    │       ├─→ 调试函数
    │       └─→ TLB 刷新函数
    │
    ├─→ scan_mm_struct_offsets()    /* 扫描 mm_struct 偏移 */
    │
    ├─→ scan_vma_struct_offsets()   /* 扫描 VMA 偏移 */
    │
    ├─→ detect_task_struct_offsets() /* 扫描 task_struct 偏移 */
    │
    ├─→ try_scan_mm_context_id_offset() /* 扫描 ASID 偏移 */
    │
    ├─→ 安装各种 hooks
    │       │
    │       ├─→ prctl hook
    │       ├─→ brk_handler hook
    │       ├─→ single_step_handler hook
    │       ├─→ exit_mmap hook
    │       ├─→ do_page_fault hook (可选)
    │       ├─→ follow_page_pte hook (可选)
    │       └─→ fork 相关 hooks (可选)
    │
    └─→ pr_info("wxshadow: initialized")
```

---

## 18.4 设置断点流程

```
用户态调用:
prctl(PR_WXSHADOW_SET_BP, pid, addr, 0, 0)
    │
    ▼
prctl_before() [hook]
    │
    ├─→ resolve_pid_to_mm(pid)
    │       │
    │       └─→ find_task_by_vpid → get_task_mm
    │
    ├─→ wxshadow_do_set_bp(mm, addr)
    │       │
    │       ├─→ 验证地址在 VMA 中
    │       │
    │       ├─→ try_split_pmd() (分割大页)
    │       │
    │       ├─→ wxshadow_create_page()
    │       │       │
    │       │       ├─→ 分配 wxshadow_page 结构
    │       │       ├─→ 获取原始 PTE 和 PFN
    │       │       ├─→ __get_free_pages() 分配 shadow 页
    │       │       └─→ 复制原始内容到 shadow
    │       │
    │       ├─→ 写入 BRK 指令到 shadow
    │       │
    │       └─→ wxshadow_page_activate_shadow()
    │               │
    │               └─→ 修改 PTE 指向 shadow (--x)
    │
    └─→ mmput(mm)
```

---

## 18.5 断点触发流程

```
用户程序执行到断点地址
    │
    ▼
CPU 执行 shadow 页中的 BRK 指令
    │
    ▼
触发异常，进入 EL1
    │
    ▼
brk_handler() [内核]
    │
    ▼
brk_handler_before() [hook]
    │
    ├─→ 检查 imm == WXSHADOW_BRK_IMM
    │
    ├─→ wxshadow_find_page(mm, addr)
    │
    ├─→ 应用寄存器修改
    │       for each bp.reg_mods:
    │           regs[reg_idx] = value
    │
    ├─→ wxshadow_page_begin_stepping()
    │       │
    │       ├─→ 修改 PTE 指向原始页 (r-x)
    │       ├─→ 刷新 TLB 和 I-Cache
    │       └─→ user_enable_single_step()
    │
    └─→ skip_origin = 1 (跳过原始 handler)

用户程序执行原始指令
    │
    ▼
触发 Software Step 异常
    │
    ▼
single_step_handler() [内核]
    │
    ▼
single_step_handler_before() [hook]
    │
    ├─→ wxshadow_find_page(mm, addr)
    │
    ├─→ user_disable_single_step()
    │
    ├─→ wxshadow_page_finish_stepping()
    │       │
    │       ├─→ 修改 PTE 指向 shadow (--x)
    │       └─→ 刷新 TLB 和 I-Cache
    │
    └─→ skip_origin = 1

用户程序继续执行 (下一条指令)
```

---

## 18.6 模块卸载流程

```
module_exit(wxshadow_exit)
    │
    ├─→ wxshadow_unhook_all()
    │       │
    │       ├─→ unhook brk_handler
    │       ├─→ unhook single_step_handler
    │       ├─→ unhook prctl
    │       ├─→ unhook exit_mmap
    │       └─→ unhook 其他 hooks
    │
    ├─→ 等待 wx_in_flight == 0
    │
    ├─→ wxshadow_teardown_all_pages()
    │       │
    │       └─→ 释放所有 shadow 页面和结构
    │
    └─→ synchronize_rcu() / kick_all_cpus_sync()
```

---

## 18.7 关键设计决策

### 18.7.1 无锁设计

- **page_table_lock**: 不使用，直接操作 PTE
- **global_lock**: 仅保护链表和状态
- **pte_lock**: per-page 串行化 PTE 修改

### 18.7.2 引用计数

- `refcount`: 防止使用中释放
- `get_task_mm/mmput`: mm 生命周期管理

### 18.7.3 状态机驱动

- 所有操作基于状态机
- 状态转换原子化
- 错误路径安全恢复

### 18.7.4 缓存一致性

- D-Cache → PoU: `dc cvau`
- I-Cache: `ic ialluis`
- 屏障: `dsb ish` + `isb`

---

## 18.8 本章小结

### 核心组件

| 组件 | 功能 |
|------|------|
| **符号解析** | 获取内核函数地址和偏移量 |
| **页表操作** | 遍历和修改用户进程页表 |
| **Shadow 页面** | 存储修改后的代码副本 |
| **BRK Handler** | 处理断点异常 |
| **Step Handler** | 处理单步异常 |
| **GUP 保护** | 防止内存读取检测 |
| **Fork 保护** | 防止状态不一致 |

### 设计原则

1. **最小侵入**: 只 hook 必要的函数
2. **无锁优先**: 减少锁竞争
3. **引用计数**: 安全的生命周期管理
4. **状态驱动**: 清晰的状态转换
5. **缓存正确**: 确保代码可见性

---

## 课程总结

通过本课程的学习，你应该已经掌握了：

1. **ARM64 体系结构**: EL 级别、页表、TLB、异常处理
2. **Linux 内存管理**: mm_struct、VMA、页表操作
3. **Linux 进程管理**: task_struct、进程链表
4. **内核同步**: Spinlock、原子操作、RCU
5. **Shadow Page 技术**: 隐藏断点的实现原理

wxshadow 是一个复杂的内核模块，综合运用了 Linux 内核和 ARM64 体系结构的多个知识点。希望本课程能帮助你深入理解这些技术！

---

## 参考资料

1. [ARM Architecture Reference Manual](https://developer.arm.com/documentation/)
2. [Linux Kernel Documentation](https://www.kernel.org/doc/html/latest/)
3. [KernelPatch 项目](https://github.com/Ant-Nazi/KP-Mod)
4. 本课程各章节引用的资料
