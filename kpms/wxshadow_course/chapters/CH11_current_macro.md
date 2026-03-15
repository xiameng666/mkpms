# 第十一章: Linux 进程管理 - current 宏

## 本章概述

`current` 是 Linux 内核中获取当前进程 task_struct 的关键宏。理解其实现原理对于内核开发至关重要。

## 11.1 current 宏的实现

### 11.1.1 ARM64 的实现原理

在 ARM64 上，`current` 利用 `sp_el0` 寄存器存储当前进程的 task_struct 指针：

```c
/* arch/arm64/include/asm/current.h */

/*
 * We don't use read_sysreg() directly here, because we don't rely on the
 * local_irq_disable() annotation in the generic implementation.
 */
#define raw_current()   \
    ({                  \
        struct task_struct *__cur;  \
        asm volatile("mrs %0, sp_el0" : "=r"(__cur)); \
        __cur;          \
    })

#define current raw_current()
```

### 11.1.2 为什么是 sp_el0

- **EL1 使用 sp_el1**: 内核栈指针
- **EL0 使用 sp_el0**: 用户栈指针
- **内核模式下 sp_el0 空闲**: Linux 用它存储 task_struct 指针

### 11.1.3 设置 current

当进程切换时，内核更新 `sp_el0`：

```c
/* __switch_to() 中 */
static __always_inline void
__switch_to_ext_fpsimd(struct task_struct *next)
{
    // ... 保存/恢复 FP/SIMD ...
}

__notrace_funcgraph struct task_struct *__switch_to(struct task_struct *prev,
                                                     struct task_struct *next)
{
    // ... 切换逻辑 ...

    /* 更新 sp_el0 为下一个进程的 task_struct */
    asm volatile("msr sp_el0, %0" : : "r"(next) : "memory");

    return prev;
}
```

---

## 11.2 current 的使用

### 11.2.1 获取当前进程信息

```c
/* 获取当前进程 */
struct task_struct *task = current;

/* 获取 PID */
pid_t pid = task_pid_vnr(current);
pid_t tgid = __task_pid_nr_ns(current, PIDTYPE_TGID, NULL);

/* 获取进程名 */
const char *comm = get_task_comm(current);

/* 获取 mm */
struct mm_struct *mm = get_task_mm(current);
```

### 11.2.2 wxshadow 中的使用

```c
/* 获取调用者的 mm */
static void *resolve_pid_to_mm(pid_t pid)
{
    void *mm;

    if (pid == 0)
        return kfunc_get_task_mm(current);  // 当前进程

    // ... 其他进程 ...
}

/* 在 BRK handler 中检查 */
if (page->stepping_task != current) {
    // 不是我们在等待的进程
    return DBG_HOOK_ERROR;
}
```

---

## 11.3 current 与内核栈

### 11.3.1 传统方法 (x86)

在 x86 上，current 通过内核栈计算：

```c
/* 计算当前进程 (x86) */
static inline struct task_struct *get_current(void)
{
    return (struct task_struct *)
        (current_stack_pointer & ~(THREAD_SIZE - 1));
}
```

### 11.3.2 ARM64 的优势

- **直接访问**: 通过 sp_el0 直接获取，无需计算
- **更快**: 单条 MRS 指令
- **更可靠**: 不依赖栈布局

---

## 11.4 本章小结

### 关键要点

1. **ARM64 实现**: 使用 sp_el0 存储 task_struct 指针
2. **访问方式**: `mrs x0, sp_el0`
3. **进程切换**: __switch_to 更新 sp_el0
4. **使用场景**: 获取当前进程信息、验证调用者身份

---

## 参考资料

1. [ARM64 current.h](https://github.com/torvalds/linux/blob/master/arch/arm64/include/asm/current.h)
2. [Linux内核进程切换](https://www.kernel.org/doc/html/latest/scheduler/)
