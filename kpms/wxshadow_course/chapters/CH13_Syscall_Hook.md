# 第十三章: Linux 系统调用与 Hook

## 本章概述

wxshadow 通过 hook prctl 系统调用提供用户态接口，同时 hook 内核调试处理函数实现断点功能。本章讲解系统调用机制和 KernelPatch 的 hook 技术。

## 13.1 ARM64 系统调用

### 13.1.1 SVC 指令

ARM64 使用 `SVC #0` 指令触发系统调用：

```asm
/* 用户态系统调用 */
mov x8, #167        // prctl 系统调用号
svc #0              // 进入内核
```

### 13.1.2 系统调用入口

```
SVC #0
    │
    ▼
el0_svc (异常向量)
    │
    ▼
el0_svc_common
    │
    ├─→ 获取系统调用号 (x8)
    │
    ├─→ 查找 sys_call_table
    │
    ▼
__arm64_sys_prctl
    │
    ▼
返回用户态
```

### 13.1.3 prctl 系统调用

```c
/* 系统调用原型 */
int prctl(int option, unsigned long arg2, unsigned long arg3,
          unsigned long arg4, unsigned long arg5);

/* wxshadow 定义的选项 */
#define PR_WXSHADOW_SET_BP      0x57580001  // 设置断点
#define PR_WXSHADOW_SET_REG     0x57580002  // 设置寄存器修改
#define PR_WXSHADOW_DEL_BP      0x57580003  // 删除断点
#define PR_WXSHADOW_SET_TLB_MODE 0x57580004 // 设置 TLB 模式
#define PR_WXSHADOW_GET_TLB_MODE 0x57580005 // 获取 TLB 模式
#define PR_WXSHADOW_PATCH       0x57580006  // Patch 代码
#define PR_WXSHADOW_RELEASE     0x57580008  // 释放 shadow
```

---

## 13.2 KernelPatch hook 机制

### 13.2.1 hook_wrap 函数

```c
/* hook_wrap4: hook 4 参数函数 */
int hook_wrap4(void *func, void *before, void *after, void *udata);

/* 参数结构 */
typedef struct {
    u64 ret;            // 返回值 (before 可修改)
    u64 skip_origin;    // 跳过原始函数
    u64 arg0;           // 参数 0
    u64 arg1;           // 参数 1
    u64 arg2;           // 参数 2
    u64 arg3;           // 参数 3
} hook_fargs4_t;
```

### 13.2.2 prctl hook 实现

```c
/* prctl syscall number */
#ifndef __NR_prctl
#define __NR_prctl 167
#endif

/* prctl hook before 函数 */
void prctl_before(hook_fargs4_t *args, void *udata)
{
    int option = (int)args->arg0;
    unsigned long arg2 = args->arg1;
    unsigned long arg3 = args->arg2;
    unsigned long arg4 = args->arg3;
    void *mm;
    int ret;
    pid_t pid;

    /* 只处理 wxshadow 选项 */
    if (option < PR_WXSHADOW_SET_BP || option > PR_WXSHADOW_RELEASE)
        return;

    WX_HANDLER_ENTER();

    switch (option) {
    case PR_WXSHADOW_SET_BP:
        pid = (pid_t)arg2;
        mm = resolve_pid_to_mm(pid);
        if (!mm) { args->ret = -3; args->skip_origin = 1; break; }
        ret = wxshadow_do_set_bp(mm, arg3);
        kfunc_mmput(mm);
        args->ret = ret;
        args->skip_origin = 1;
        break;

    case PR_WXSHADOW_SET_REG:
        pid = (pid_t)arg2;
        mm = resolve_pid_to_mm(pid);
        if (!mm) { args->ret = -3; args->skip_origin = 1; break; }
        ret = wxshadow_do_set_reg(mm, arg3, (unsigned int)arg4, args->arg4);
        kfunc_mmput(mm);
        args->ret = ret;
        args->skip_origin = 1;
        break;

    case PR_WXSHADOW_DEL_BP:
        pid = (pid_t)arg2;
        mm = resolve_pid_to_mm(pid);
        if (!mm) { args->ret = -3; args->skip_origin = 1; break; }
        if (arg3 == 0) {
            ret = wxshadow_release_pages_for_mm(mm, "del_all_bp");
        } else {
            ret = wxshadow_do_del_bp(mm, arg3);
        }
        kfunc_mmput(mm);
        args->ret = ret;
        args->skip_origin = 1;
        break;

    case PR_WXSHADOW_PATCH:
        pid = (pid_t)arg2;
        mm = resolve_pid_to_mm(pid);
        if (!mm) { args->ret = -3; args->skip_origin = 1; break; }
        ret = wxshadow_do_patch(mm, arg3, (void __user *)arg4, args->arg4);
        kfunc_mmput(mm);
        args->ret = ret;
        args->skip_origin = 1;
        break;

    case PR_WXSHADOW_RELEASE:
        pid = (pid_t)arg2;
        mm = resolve_pid_to_mm(pid);
        if (!mm) { args->ret = -3; args->skip_origin = 1; break; }
        if (arg3 == 0) {
            ret = wxshadow_release_pages_for_mm(mm, "release_all");
        } else {
            ret = wxshadow_do_release(mm, arg3);
        }
        kfunc_mmput(mm);
        args->ret = ret;
        args->skip_origin = 1;
        break;
    }

    WX_HANDLER_EXIT();
}

/* 安装 prctl hook */
int wxshadow_install_prctl_hook(void)
{
    return hook_syscalln(__NR_prctl, 4, prctl_before, NULL, NULL);
}
```

---

## 13.3 内核函数 Hook

### 13.3.1 hook_wrap2

```c
/* hook 2 参数函数 */
int hook_wrap2(void *func, void *before, void *after, void *udata);

/* 参数结构 */
typedef struct {
    u64 ret;
    u64 skip_origin;
    u64 arg0;
    u64 arg1;
} hook_fargs2_t;
```

### 13.3.2 brk_handler hook

```c
/* brk_handler: void (struct pt_regs *regs, unsigned int esr) */
void brk_handler_before(hook_fargs2_t *args, void *udata)
{
    struct pt_regs *regs = (struct pt_regs *)args->arg0;
    unsigned int esr = (unsigned int)args->arg1;

    WX_HANDLER_ENTER();

    /* 调用 wxshadow 的 handler */
    int ret = wxshadow_brk_handler(regs, esr);
    if (ret == DBG_HOOK_HANDLED) {
        args->skip_origin = 1;  // 不调用原始 handler
    }

    WX_HANDLER_EXIT();
}

/* 安装 */
hook_wrap2(kfunc_brk_handler, brk_handler_before, NULL, NULL);
```

### 13.3.3 single_step_handler hook

```c
void single_step_handler_before(hook_fargs2_t *args, void *udata)
{
    struct pt_regs *regs = (struct pt_regs *)args->arg0;
    unsigned int esr = (unsigned int)args->arg1;

    WX_HANDLER_ENTER();

    int ret = wxshadow_step_handler(regs, esr);
    if (ret == DBG_HOOK_HANDLED) {
        args->skip_origin = 1;
    }

    WX_HANDLER_EXIT();
}
```

---

## 13.4 Hook 清理

### 13.4.1 unhook_all

```c
void wxshadow_unhook_all(void)
{
    /* 1. 先 unhook handler，防止新的入口 */
    if (kfunc_brk_handler && brk_hook_installed)
        unhook_wrap2(kfunc_brk_handler);
    if (kfunc_single_step_handler && step_hook_installed)
        unhook_wrap2(kfunc_single_step_handler);

    /* 2. 等待所有 handler 完成 */
    atomic_t zero = { .counter = 0 };
    while (atomic_read(&wx_in_flight) > 0) {
        cpu_relax();
    }

    /* 3. unhook 其他函数 */
    if (kfunc_exit_mmap && exit_mmap_hook_installed)
        unhook_wrap1(kfunc_exit_mmap);
    if (kfunc_do_page_fault && page_fault_hook_installed)
        unhook_wrap3(kfunc_do_page_fault);
    // ... 更多 unhook ...
}
```

---

## 13.5 本章小结

### 关键要点

1. **SVC 指令**: ARM64 系统调用入口
2. **prctl**: wxshadow 的用户态接口
3. **hook_wrap**: KernelPatch 的 hook 机制
4. **skip_origin**: 跳过原始函数执行
5. **handler 清理**: unhook + 等待完成

---

## 参考资料

1. [ARM64 系统调用](https://developer.arm.com/documentation/)
2. [KernelPatch Hook 机制](https://github.com/Ant-Nazi/KP-Mod)
