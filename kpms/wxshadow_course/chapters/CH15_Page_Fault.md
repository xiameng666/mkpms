# 第十五章: ARM64 异常与缺页处理

## 本章概述

当用户程序访问 shadow 页面时可能触发权限错误。本章讲解 ARM64 的异常处理机制和 wxshadow 如何处理权限错误。

## 15.1 ESR_EL1 寄存器

### 15.1.1 ESR 结构

```
ESR_EL1 (Exception Syndrome Register):
┌─────────────────────────────────────────────────────────────┐
│ 63   37 │ 36  32 │ 31   26 │ 25 │ 24                       0 │
├─────────────────────────────────────────────────────────────┤
│   RES0  │  ISS2  │   EC    │ IL │         ISS              │
└─────────────────────────────────────────────────────────────┘

EC (Exception Class): bits [31:26]
IL (Instruction Length): bit [25], 1 = 32-bit
ISS (Instruction Specific Syndrome): bits [24:0]
```

### 15.1.2 关键 EC 值

| EC | 名称 | 描述 |
|----|------|------|
| 0x20 | IABT_LOW | 用户态指令终止 |
| 0x21 | IABT_CUR | 内核态指令终止 |
| 0x24 | DABT_LOW | 用户态数据终止 |
| 0x25 | DABT_CUR | 内核态数据终止 |

### 15.1.3 ISS 字段 (Data Abort)

```
ISS for Data Abort (EC=0x24/0x25):
┌────────────────────────────────────────────────────────────────┐
│ 24  │ 23:22│ 21 │ 20:16│ 15 │ 14 │ 13 │12:11│ 10 │ 9│ 8│ 7│ 6│ 5:0│
├────────────────────────────────────────────────────────────────┤
│ ISV │ SAS  │SSE │ SRT  │ SF │ AR │VNCR│ SET │FnV │EA│CM│S1│Wn│DFSC│
└────────────────────────────────────────────────────────────────┘

ISV (Valid): bit [24] - ISS 有效 (SAS/SSE/SRT/SF/AR 字段仅在 ISV=1 时有效)
CM (Cache Maintenance): bit [8] - 缓存维护操作
S1PTW (Stage 1 PTW): bit [7] - 在 Stage 1 页表遍历时触发
WnR (Write not Read): bit [6] - 写操作
DFSC (Data Fault Status Code): bits [5:0] - 错误类型
```

### 15.1.4 FSC 编码

| FSC | 名称 | 描述 |
|-----|------|------|
| 0x04 | Translation fault (L0) | 地址翻译失败 |
| 0x05 | Translation fault (L1) | |
| 0x06 | Translation fault (L2) | |
| 0x07 | Translation fault (L3) | |
| 0x0C | Permission fault (L1) | **权限错误** |
| 0x0D | Permission fault (L2) | **权限错误** |
| 0x0E | Permission fault (L3) | **权限错误** |
| 0x21 | Alignment fault | 对齐错误 |

---

## 15.2 wxshadow 的异常解析

### 15.2.1 解析宏

```c
/* ESR 解析宏 */
#define ESR_ELx_EC_SHIFT        26
#define ESR_ELx_EC_MASK         (0x3FUL << ESR_ELx_EC_SHIFT)
#define ESR_ELx_EC(esr)         (((esr) & ESR_ELx_EC_MASK) >> ESR_ELx_EC_SHIFT)

#define ESR_ELx_IL_SHIFT        25
#define ESR_ELx_IL              (1UL << ESR_ELx_IL_SHIFT)

#define ESR_ELx_ISS_MASK        0x01FFFFFFUL
#define ESR_ELx_WNR_SHIFT       6
#define ESR_ELx_WNR             (1UL << ESR_ELx_WNR_SHIFT)
#define ESR_ELx_S1PTW_SHIFT     7
#define ESR_ELx_S1PTW           (1UL << ESR_ELx_S1PTW_SHIFT)
#define ESR_ELx_CM_SHIFT        8
#define ESR_ELx_CM              (1UL << ESR_ELx_CM_SHIFT)
```

### 15.2.2 判断函数

```c
static inline bool is_el0_instruction_abort(unsigned int esr)
{
    return ESR_ELx_EC(esr) == ESR_ELx_EC_IABT_LOW;  // 0x20
}

static inline bool is_el0_data_abort(unsigned int esr)
{
    return ESR_ELx_EC(esr) == ESR_ELx_EC_DABT_LOW;  // 0x24
}

static inline bool is_permission_fault(unsigned int esr)
{
    unsigned int fsc = esr & 0x3F;
    return (fsc & 0x3C) == 0x0C;  // FSC in [0x0C, 0x0D, 0x0E, 0x0F]
}
```

### 15.2.3 分类权限错误

```c
enum wxshadow_fault_access {
    WXSHADOW_FAULT_NONE = 0,
    WXSHADOW_FAULT_EXEC,   // 执行权限错误
    WXSHADOW_FAULT_READ,   // 读权限错误
    WXSHADOW_FAULT_WRITE,  // 写权限错误
};

static inline enum wxshadow_fault_access
wxshadow_classify_permission_fault(unsigned int esr)
{
    if (!is_permission_fault(esr))
        return WXSHADOW_FAULT_NONE;

    if (is_el0_instruction_abort(esr))
        return WXSHADOW_FAULT_EXEC;  // I-Cache 取指失败

    if (!is_el0_data_abort(esr))
        return WXSHADOW_FAULT_NONE;

    /* CM (Cache Maintenance) 操作视为读 */
    if (esr & ESR_ELx_CM)
        return WXSHADOW_FAULT_READ;

    /* S1PTW (Stage 1 Page Table Walk) 忽略 */
    if (esr & ESR_ELx_S1PTW)
        return WXSHADOW_FAULT_NONE;

    return (esr & ESR_ELx_WNR) ? WXSHADOW_FAULT_WRITE
                               : WXSHADOW_FAULT_READ;
}
```

---

## 15.3 缺页处理流程

### 15.3.1 do_page_fault 调用链

```
异常向量 (el0_sync)
    │
    ▼
el0_da (Data Abort handler)
    │
    ├─→ 读取 FAR_EL1 (故障地址)
    ├─→ 读取 ESR_EL1 (异常信息)
    │
    ▼
do_page_fault(regs, error_code, addr)
    │
    ├─→ find_vma(mm, addr)
    │       │
    │       └─→ 地址不在 VMA? → SIGSEGV
    │
    ├─→ handle_mm_fault(mm, vma, addr, flags)
    │       │
    │       ├─→ __handle_mm_fault
    │       │       │
    │       │       ├─→ pte_alloc (分配页表)
    │       │       │
    │       │       └─→ handle_pte_fault
    │       │               │
    │       │               ├─→ do_anonymous_page (匿名页)
    │       │               │
    │       │               └─→ do_wp_page (写时复制)
    │       │
    │       └─→ 返回 VM_FAULT_xxx
    │
    ▼
处理返回值 (重试/信号/完成)
```

### 15.3.2 wxshadow hook do_page_fault

```c
void do_page_fault_before(hook_fargs3_t *args, void *udata)
{
    struct pt_regs *regs = (struct pt_regs *)args->arg0;
    unsigned int esr = (unsigned int)args->arg1;
    unsigned long addr = args->arg2;  // FAR_EL1 值
    enum wxshadow_fault_access access;
    struct wxshadow_page *page;
    void *mm;
    int ret;

    WX_HANDLER_ENTER();

    /* 只处理权限错误 */
    if (!is_permission_fault(esr))
        goto out;

    /* 分类访问类型 */
    access = wxshadow_classify_permission_fault(esr);
    if (access == WXSHADOW_FAULT_NONE)
        goto out;

    mm = kfunc_get_task_mm(current);
    if (!mm)
        goto out;

    /* 查找对应的 shadow 页面 */
    page = wxshadow_find_page(mm, addr);
    if (!page) {
        kfunc_mmput(mm);
        goto out;
    }

    /* 根据访问类型处理 */
    switch (access) {
    case WXSHADOW_FAULT_EXEC:
        /* SHADOW_X 状态下执行 - 不应该触发 */
        pr_warn("wxshadow: exec fault on shadow page %lx\n", addr);
        break;

    case WXSHADOW_FAULT_READ:
        /* ORIGINAL 状态下读 - 切回 SHADOW_X */
        if (page->state == WX_STATE_ORIGINAL) {
            ret = wxshadow_page_resume_shadow(page, vma, addr);
            if (ret == 0)
                args->skip_origin = 1;  // 跳过原始 handler
        }
        break;

    case WXSHADOW_FAULT_WRITE:
        /* 写操作 - 可能需要处理写时复制 */
        ret = wxshadow_handle_write_fault(mm, addr);
        if (ret == 0)
            args->skip_origin = 1;
        break;
    }

    wxshadow_page_put(page);
    kfunc_mmput(mm);

out:
    WX_HANDLER_EXIT();
}
```

---

## 15.4 本章小结

### 关键要点

1. **ESR_EL1**: 记录异常类型和原因
2. **EC 字段**: 区分指令终止/数据终止
3. **FSC 字段**: 识别权限错误
4. **WnR 位**: 区分读/写操作
5. **do_page_fault**: 处理缺页异常

### 权限错误处理

```
访问 shadow 页面
    │
    ├─→ 执行 (--x 页) → 正常执行 BRK
    │
    ├─→ 读取 (r-- 页) → 切回 shadow
    │
    └─→ 写入 → 写时复制处理
```

---

## 参考资料

1. [ARM Architecture Reference Manual](https://developer.arm.com/documentation/)
2. [Linux内核缺页处理](https://www.kernel.org/doc/html/latest/admin-guide/mm/index.html)
