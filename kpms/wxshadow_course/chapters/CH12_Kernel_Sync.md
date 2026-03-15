# 第十二章: Linux 内核同步机制

## 本章概述

wxshadow 在多核环境下操作共享数据，必须使用正确的同步机制来避免竞态条件。本章讲解 wxshadow 中使用的同步原语。

## 12.1 Spinlock (自旋锁)

### 12.1.1 概念

自旋锁是一种忙等待锁，适用于短时间持锁的场景：

```c
/* 定义和初始化 */
DEFINE_SPINLOCK(my_lock);
// 或
spinlock_t my_lock;
spin_lock_init(&my_lock);

/* 使用 */
spin_lock(&my_lock);
// 临界区
spin_unlock(&my_lock);

/* 带中断保存 */
spin_lock_irqsave(&my_lock, flags);
// 临界区
spin_unlock_irqrestore(&my_lock, flags);
```

### 12.1.2 wxshadow 中的 global_lock

```c
/* wxshadow_internal.h */
extern spinlock_t global_lock;

/* 保护 page_list 和 page_info 状态 */
static inline struct wxshadow_page *wxshadow_find_page(void *mm, unsigned long addr)
{
    struct wxshadow_page *page_info;

    spin_lock(&global_lock);
    list_for_each_entry(page_info, &page_list, list) {
        if (page_info->mm == mm &&
            page_info->page_addr == (addr & PAGE_MASK) &&
            !page_info->dead) {
            page_info->refcount++;  // 增加引用计数
            spin_unlock(&global_lock);
            return page_info;
        }
    }
    spin_unlock(&global_lock);
    return NULL;
}
```

### 12.1.3 per-page PTE lock

```c
/* 每个 shadow 页面的 PTE 操作锁 */
static inline void wxshadow_page_pte_lock(struct wxshadow_page *page)
{
    while (atomic_cmpxchg(&page->pte_lock, 0, 1) != 0)
        cpu_relax();  // yield
}

static inline void wxshadow_page_pte_unlock(struct wxshadow_page *page)
{
    atomic_set(&page->pte_lock, 0);
}

/* 使用示例 */
void wxshadow_page_enter_original(struct wxshadow_page *page, ...)
{
    wxshadow_page_pte_lock(page);

    // 修改 PTE
    // ...

    wxshadow_page_pte_unlock(page);
}
```

---

## 12.2 原子操作

### 12.2.1 atomic_t 操作

```c
/* 定义 */
atomic_t counter = ATOMIC_INIT(0);

/* 操作 */
atomic_inc(&counter);         // ++
atomic_dec(&counter);         // --
atomic_add(5, &counter);      // += 5
atomic_sub(3, &counter);      // -= 3

atomic_read(&counter);        // 读取值
atomic_set(&counter, 10);     // 设置值

/* 比较并交换 */
int old = atomic_cmpxchg(&counter, expected, new);
```

### 12.2.2 wxshadow 中的应用

```c
/* 引用计数 */
struct wxshadow_page {
    int refcount;
    atomic_t pte_lock;
    // ...
};

/* 增加/减少引用计数 */
static inline void wxshadow_page_get(struct wxshadow_page *page)
{
    spin_lock(&global_lock);
    page->refcount++;
    spin_unlock(&global_lock);
}

static inline void wxshadow_page_put(struct wxshadow_page *page)
{
    bool should_free = false;

    spin_lock(&global_lock);
    if (--page->refcount == 0)
        should_free = true;
    spin_unlock(&global_lock);

    if (should_free)
        kfunc_kfree(page);
}

/* in-flight 计数 */
extern atomic_t wx_in_flight;

#define WX_HANDLER_ENTER() atomic_inc(&wx_in_flight)
#define WX_HANDLER_EXIT()  atomic_dec(&wx_in_flight)
```

---

## 12.3 内存屏障

### 12.3.1 屏障类型

| 屏障 | 描述 |
|------|------|
| `barrier()` | 编译器屏障 |
| `smp_wmb()` | 写内存屏障 (SMP) |
| `smp_rmb()` | 读内存屏障 (SMP) |
| `smp_mb()` | 全内存屏障 (SMP) |
| `mb()` | 硬件内存屏障 |

### 12.3.2 ARM64 汇编屏障

```asm
/* 数据同步屏障 */
DSB ISH   // Inner Shareable 数据同步
DMB ISH   // Inner Shareable 数据内存屏障

/* 指令同步屏障 */
ISB       // 指令同步屏障，刷新流水线
```

### 12.3.3 wxshadow 中的屏障

```c
/* TLB 刷新后 */
asm volatile("tlbi vale1is, %0" : : "r"(tlbi_val) : "memory");
asm volatile("dsb ish" : : : "memory");  // 数据同步屏障
asm volatile("isb" : : : "memory");      // 指令同步屏障

/* PTE 写入 */
static inline void set_pte(u64 *ptep, u64 pte)
{
    *(volatile u64 *)ptep = pte;  // volatile 确保不被优化
}
```

---

## 12.4 RCU (Read-Copy-Update)

### 12.4.1 RCU 概念

RCU 是一种高效的读端同步机制：

- **读者**: 无锁访问
- **写者**: 复制-修改-替换旧版本
- **等待**: 所有读者离开临界区后释放旧数据

### 12.4.2 wxshadow 中的 RCU 使用

```c
/* 查找进程时使用 RCU */
static void *resolve_pid_to_mm(pid_t pid)
{
    void *mm;

    if (pid == 0)
        return kfunc_get_task_mm(current);

    kfunc_rcu_read_lock();
    {
        void *task = wxfunc(find_task_by_vpid)(pid);
        if (!task) {
            kfunc_rcu_read_unlock();
            return NULL;
        }
        mm = kfunc_get_task_mm(task);
    }
    kfunc_rcu_read_unlock();

    return mm;
}

/* 等待所有读者完成 */
kfunc_synchronize_rcu();
kfunc_kick_all_cpus_sync();
```

---

## 12.5 本章小结

### 关键要点

1. **Spinlock**: 短时间持锁，忙等待
2. **global_lock**: 保护 page_list 和状态
3. **per-page PTE lock**: 串行化单页 PTE 操作
4. **原子操作**: 引用计数、cmpxchg
5. **内存屏障**: DSB/ISB 确保 TLB 刷新完成
6. **RCU**: 无锁读，写时复制

### 同步策略

```
操作                      锁
──────────────────────────────────
查找/添加/删除页面        global_lock
修改 PTE                  pte_lock (per-page)
引用计数                  global_lock
handler 进出计数          atomic_t
进程查找                  RCU
```

---

## 参考资料

1. [Linux内核同步](https://www.kernel.org/doc/html/latest/locking/index.html)
2. [RCU文档](https://www.kernel.org/doc/html/latest/RCU/whatisRCU.html)
