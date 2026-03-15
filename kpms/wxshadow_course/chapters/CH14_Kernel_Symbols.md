# 第十四章: Linux 内核符号解析

## 本章概述

wxshadow 需要动态解析内核符号地址来调用内核函数。本章讲解 kallsyms 机制和 wxshadow 的符号解析策略。

## 14.1 kallsyms 机制

### 14.1.1 kallsyms 结构

内核编译时生成 `/proc/kallsyms`：

```
ffff800012345678 T do_page_fault
ffff800012345680 t .Ldo_page_fault.local
ffff800012346000 D some_global_var
ffff800012347000 B bss_var
```

### 14.1.2 kallsyms_lookup_name

```c
/* 查找符号地址 */
unsigned long kallsyms_lookup_name(const char *name);

/* 使用示例 */
void *addr = (void *)kallsyms_lookup_name("do_page_fault");
```

### 14.1.3 kallsyms_on_each_symbol

```c
/* 遍历所有符号 */
int kallsyms_on_each_symbol(
    int (*fn)(void *data, const char *name, struct module *mod, unsigned long addr),
    void *data
);
```

---

## 14.2 wxshadow 的符号解析

### 14.2.1 安全符号查找

```c
/* 避免模块遍历卡死 */
struct lookup_data {
    const char *name;
    unsigned long addr;
};

static int lookup_callback(void *data, const char *name,
                          struct module *mod, unsigned long addr)
{
    struct lookup_data *ld = data;
    if (strcmp(name, ld->name) == 0) {
        ld->addr = addr;
        return 1;  // 停止遍历
    }
    return 0;
}

static unsigned long lookup_name_safe(const char *name)
{
    struct lookup_data ld = { .name = name, .addr = 0 };

    if (kallsyms_on_each_symbol) {
        kallsyms_on_each_symbol(lookup_callback, &ld);
    }
    return ld.addr;
}
```

### 14.2.2 批量解析

```c
/* 宏简化解析 */
#define RESOLVE_SYMBOL(name) \
    do { \
        kfunc_##name = (typeof(kfunc_##name))lookup_name_safe(#name); \
        if (!kfunc_##name) { \
            pr_err("wxshadow: failed to find symbol: %s\n", #name); \
            return -1; \
        } \
    } while (0)

#define RESOLVE_SYMBOL_OPTIONAL(name) \
    do { \
        kfunc_##name = (typeof(kfunc_##name))lookup_name_safe(#name); \
    } while (0)

/* 使用 */
int resolve_symbols(void)
{
    pr_info("wxshadow: resolving symbols...\n");

    RESOLVE_SYMBOL(find_vma);
    RESOLVE_SYMBOL(get_task_mm);
    RESOLVE_SYMBOL(mmput);

    kfunc_exit_mmap = (void *)lookup_name_safe("exit_mmap");
    if (!kfunc_exit_mmap) {
        pr_err("wxshadow: exit_mmap not found\n");
        return -ESRCH;
    }

    // ... 更多符号 ...
    return 0;
}
```

---

## 14.3 偏移量扫描

### 14.3.1 扫描原理

由于内核版本差异，结构体字段偏移量可能不同。wxshadow 通过运行时扫描确定偏移：

```c
/* 扫描 vm_mm 偏移 */
int scan_vma_struct_offsets(void)
{
    void *mm;
    void *vma;
    int i;

    mm = kfunc_get_task_mm(current);
    if (!mm) goto use_default;

    /* 第一个 VMA 在 mm->mmap */
    if (!safe_read_ptr((unsigned long)mm, &vma) || !vma) {
        kfunc_mmput(mm);
        goto use_default;
    }

    /* 搜索 vm_mm 字段 (应该指向 mm) */
    for (i = 0x10; i < 0x80; i += 8) {
        u64 val;
        if (!safe_read_u64((unsigned long)vma + i, &val))
            continue;
        if (val == (u64)mm) {
            vma_vm_mm_offset = i;
            break;
        }
    }

    kfunc_mmput(mm);
    return 0;

use_default:
    vma_vm_mm_offset = 0x40;
    return 0;
}
```

### 14.3.2 task_struct 偏移扫描

```c
int detect_task_struct_offsets(void)
{
    int i;
    int16_t comm_offset;
    int16_t active_mm_off;

    /* 使用框架提供的 comm_offset */
    comm_offset = task_struct_offset.comm_offset;
    if (comm_offset <= 0) {
        comm_offset = find_comm_offset(wx_init_task);
    }

    active_mm_off = task_struct_offset.active_mm_offset;

    /* 搜索 tasks_offset (链表) */
    for (i = search_start; i < search_end; i += sizeof(u64)) {
        u64 next_va, prev_va;

        if (!safe_read_u64((unsigned long)wx_init_task + i, &next_va))
            continue;
        if (!safe_read_u64((unsigned long)wx_init_task + i + 8, &prev_va))
            continue;

        if (!is_kva(next_va) || !is_kva(prev_va))
            continue;

        /* 验证 next->prev == self */
        u64 next_prev;
        if (!safe_read_u64(next_va + 8, &next_prev))
            continue;
        if (next_prev != (unsigned long)wx_init_task + i)
            continue;

        /* 验证下一个进程的 comm == "init" */
        void *candidate = (void *)(next_va - i);
        char comm_buf[8];
        if (!safe_read_str((unsigned long)candidate + comm_offset, comm_buf, 8))
            continue;

        if (comm_buf[0] == 'i' && comm_buf[1] == 'n' &&
            comm_buf[2] == 'i' && comm_buf[3] == 't') {
            task_struct_offset.tasks_offset = i;
            break;
        }
    }

    /* mm_offset = active_mm_offset - 8 */
    if (task_struct_offset.active_mm_offset > 0) {
        task_struct_offset.mm_offset = task_struct_offset.active_mm_offset - 8;
    }

    return 0;
}
```

---

## 14.4 安全内存访问

### 14.4.1 copy_from_kernel_nofault

```c
/* 安全读取内核内存 */
extern long (*kfunc_copy_from_kernel_nofault)(void *dst, const void *src, size_t size);

static inline bool safe_read_u64(unsigned long addr, u64 *out)
{
    if (!is_kva(addr))
        return false;

    if (kfunc_copy_from_kernel_nofault) {
        if (kfunc_copy_from_kernel_nofault(out, (const void *)addr, sizeof(*out)) != 0)
            return false;
    } else {
        /* 直接访问 (不安全) */
        *out = *(u64 *)addr;
    }
    return true;
}
```

---

## 14.5 本章小结

### 关键要点

1. **kallsyms_lookup_name**: 查找符号地址
2. **kallsyms_on_each_symbol**: 遍历所有符号
3. **偏移扫描**: 运行时确定结构体字段偏移
4. **安全访问**: copy_from_kernel_nofault 避免崩溃

---

## 参考资料

1. [Linux内核 kallsyms](https://www.kernel.org/doc/html/latest/core-api/kernel-api.html)
