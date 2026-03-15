# W^X Shadow 内核知识课程

## 课程简介

本课程基于 **wxshadow** 内核模块，系统讲解涉及的 Linux 内核和 ARM64 体系结构知识。通过学习本课程，你将深入理解：

- ARM64 处理器架构与异常处理
- Linux 内存管理机制（页表、VMA、内存分配）
- Linux 进程管理与同步机制
- Shadow Page 隐藏断点技术原理

## 目标读者

- 有一定 C 语言基础的内核开发者
- 想要深入理解 Linux 内核的安全研究人员
- 对 ARM64 架构感兴趣的系统程序员

## 课程结构

### 第一部分: ARM64 体系结构

| 章节 | 标题 | 状态 | 文件 |
|------|------|------|------|
| CH01 | ARM64 体系结构基础 | ✅ 已完成 | [chapters/CH01_ARM64_Architecture_Basics.md](chapters/CH01_ARM64_Architecture_Basics.md) |
| CH02 | ARM64 虚拟内存系统 | ✅ 已完成 | [chapters/CH02_ARM64_Virtual_Memory.md](chapters/CH02_ARM64_Virtual_Memory.md) |
| CH03 | TLB (Translation Lookaside Buffer) | ✅ 已完成 | [chapters/CH03_TLB.md](chapters/CH03_TLB.md) |
| CH04 | ARM64 调试异常机制 | ✅ 已完成 | [chapters/CH04_Debug_Exceptions.md](chapters/CH04_Debug_Exceptions.md) |
| CH05 | ARM64 缓存一致性 | ✅ 已完成 | [chapters/CH05_Cache_Coherency.md](chapters/CH05_Cache_Coherency.md) |

### 第二部分: Linux 内存管理

| 章节 | 标题 | 状态 | 文件 |
|------|------|------|------|
| CH06 | Linux 内存管理 - mm_struct | ✅ 已完成 | [chapters/CH06_mm_struct.md](chapters/CH06_mm_struct.md) |
| CH07 | Linux 内存管理 - VMA | ✅ 已完成 | [chapters/CH07_VMA.md](chapters/CH07_VMA.md) |
| CH08 | Linux 页表操作 | ✅ 已完成 | [chapters/CH08_Page_Table_Ops.md](chapters/CH08_Page_Table_Ops.md) |
| CH09 | Linux 页面分配 | ✅ 已完成 | [chapters/CH09_Page_Allocation.md](chapters/CH09_Page_Allocation.md) |

### 第三部分: Linux 进程管理

| 章节 | 标题 | 状态 | 文件 |
|------|------|------|------|
| CH10 | Linux 进程管理 - task_struct | ✅ 已完成 | [chapters/CH10_task_struct.md](chapters/CH10_task_struct.md) |
| CH11 | Linux 进程管理 - current 宏 | ✅ 已完成 | [chapters/CH11_current_macro.md](chapters/CH11_current_macro.md) |

### 第四部分: 内核同步与机制

| 章节 | 标题 | 状态 | 文件 |
|------|------|------|------|
| CH12 | Linux 内核同步机制 | ✅ 已完成 | [chapters/CH12_Kernel_Sync.md](chapters/CH12_Kernel_Sync.md) |
| CH13 | Linux 系统调用与 Hook | ✅ 已完成 | [chapters/CH13_Syscall_Hook.md](chapters/CH13_Syscall_Hook.md) |
| CH14 | Linux 内核符号解析 | ✅ 已完成 | [chapters/CH14_Kernel_Symbols.md](chapters/CH14_Kernel_Symbols.md) |
| CH15 | ARM64 异常与缺页处理 | ✅ 已完成 | [chapters/CH15_Page_Fault.md](chapters/CH15_Page_Fault.md) |

### 第五部分: wxshadow 核心技术

| 章节 | 标题 | 状态 | 文件 |
|------|------|------|------|
| CH16 | Shadow Page 技术原理 | ✅ 已完成 | [chapters/CH16_Shadow_Page.md](chapters/CH16_Shadow_Page.md) |
| CH17 | GUP 隐藏与 Fork 保护 | ✅ 已完成 | [chapters/CH17_GUP_Fork.md](chapters/CH17_GUP_Fork.md) |
| CH18 | wxshadow 模块架构总览 | ✅ 已完成 | [chapters/CH18_wxshadow_Architecture.md](chapters/CH18_wxshadow_Architecture.md) |

## 源代码参考

本课程基于以下源代码：

```
mkpms/kpms/wxshadow/
├── wxshadow.h              # 数据结构定义
├── wxshadow.c              # 核心实现
├── wxshadow_bp.c           # 断点管理
├── wxshadow_pgtable.c      # 页表操作
├── wxshadow_scan.c         # 偏移量扫描
└── wxshadow_internal.h     # 内部接口
```

## 学习建议

1. **按顺序学习**: 前面的章节为后续章节提供基础知识
2. **结合代码**: 阅读每个章节时，对照 wxshadow 源代码理解
3. **动手实践**: 在 ARM64 设备上加载 wxshadow 模块进行实验
4. **参考内核源码**: 建议对照 Linux 内核源码 (`arch/arm64/`, `mm/`, `kernel/`)

## 知识点速查

### ARM64 核心概念

| 概念 | 章节 | 关键点 |
|------|------|--------|
| EL0-EL3 | CH01 | 异常级别 |
| TCR_EL1 | CH02 | 翻译控制 |
| 页表结构 | CH02 | PGD/PUD/PMD/PTE |
| TLB | CH03 | 地址翻译缓存 |
| TLBI 指令 | CH03 | TLB 刷新 |
| BRK 指令 | CH04 | 软件断点 |
| 单步调试 | CH04 | MDSCR_EL1.SS |
| D/I-Cache | CH05 | 缓存一致性 |

### Linux 内核概念

| 概念 | 章节 | 关键点 |
|------|------|--------|
| mm_struct | CH06 | 进程地址空间 |
| VMA | CH07 | 虚拟内存区域 |
| 页表遍历 | CH08 | get_user_pte |
| 页面分配 | CH09 | __get_free_pages |
| task_struct | CH10 | 进程描述符 |
| current | CH11 | 当前进程 |
| Spinlock | CH12 | 自旋锁 |
| prctl | CH13 | 系统调用接口 |

## 更新日志

- **2026-03-15**: 完成全部 18 章课程内容
