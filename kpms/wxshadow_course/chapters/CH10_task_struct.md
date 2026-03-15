# 第十章: Linux 进程管理 - task_struct

## 本章概述

`task_struct` 是 Linux 内核描述进程/线程的核心数据结构。wxshadow 需要遍历进程链表、获取进程的 mm_struct、识别当前进程等操作，这些都依赖于对 task_struct 的理解。

## 10.1 task_struct 结构体

### 10.1.1 关键字段

```c
/* include/linux/sched.h */
struct task_struct {
    struct thread_info thread_info;       /* 线程信息 */
    unsigned int __state;                  /* 进程状态 */

    void *stack;                           /* 内核栈 */

    unsigned int flags;                    /* 进程标志 */
    unsigned int ptrace;                   /* ptrace 标志 */

    int prio, static_prio, normal_prio;   /* 优先级 */
    unsigned int rt_priority;              /* 实时优先级 */

    const struct sched_class *sched_class; /* 调度类 */
    struct sched_entity se;                /* 调度实体 */
    struct sched_rt_entity rt;             /* 实时调度实体 */
    struct sched_dl_entity dl;             /* 截止时间调度实体 */

    struct hlist_head preempt_notifiers;   /* 抢占通知器 */

    unsigned int policy;                   /* 调度策略 */
    int nr_cpus_allowed;                   /* 允许的 CPU 数 */
    cpumask_t cpus_mask;                   /* CPU 掩码 */

    struct sched_info sched_info;          /* 调度统计 */

    struct list_head tasks;                /* 进程链表 (所有进程) */

    struct mm_struct *mm;                  /* 用户地址空间 */
    struct mm_struct *active_mm;           /* 内核线程借用的 mm */

    struct vmacache vmacache;              /* VMA 缓存 */

    pid_t pid;                             /* 进程 ID */
    pid_t tgid;                            /* 线程组 ID */
    struct task_struct *group_leader;      /* 线程组领导 */

    struct pid_link pids[PIDTYPE_MAX];     /* PID 链接 */

    struct list_head thread_group;         /* 线程组链表 */
    struct list_head thread_node;          /* 线程节点 */

    unsigned long flags;                   /* 任务标志 */

    char comm[TASK_COMM_LEN];              /* 进程名 (16 字节) */

    struct cred __rcu *ptracer_cred;       /* ptracer 凭据 */
    const struct cred __rcu *real_cred;    /* 实际凭据 */
    const struct cred __rcu *cred;         /* 有效凭据 */

    // ... 更多字段
};
```

### 10.1.2 关键偏移量

wxshadow 需要动态检测这些偏移量：

| 字段 | 典型偏移 | 描述 |
|------|----------|------|
| `tasks` | 0x298 | 进程链表节点 |
| `mm` | 0x2B0 | 用户地址空间 |
| `active_mm` | 0x2B8 | 内核线程借用的 mm |
| `pid` | 0x2C0 | 进程 ID |
| `tgid` | 0x2C4 | 线程组 ID |
| `comm` | 0x2F0 | 进程名 (16字节) |
| `cred` | 0x2E0 | 凭据 |

### 10.1.3 参考资源

- [Linux内核 - task_struct](https://www.kernel.org/doc/html/latest/scheduler/sched-design.html)

---

## 10.2 进程链表遍历

### 10.2.1 tasks 链表

所有进程通过 `task_struct.tasks` 字段连接成一个双向循环链表：

```
init_task (swapper)
    │
    │ tasks.next
    ▼
进程1 ──→ 进程2 ──→ 进程3 ──→ ...
    ▲                         │
    └─────────────────────────┘
```

### 10.2.2 wxshadow 中的链表遍历

```c
/* 修正的 next_task 实现 */
static inline struct task_struct *wx_next_task(struct task_struct *task)
{
    struct list_head *head = (struct list_head *)((char *)task + task_struct_offset.tasks_offset);
    struct list_head *next = head->next;
    return (struct task_struct *)((char *)next - task_struct_offset.tasks_offset);
}

/* 遍历所有进程 */
void debug_print_tasks_list(int max_count)
{
    struct task_struct *p;
    int count = 0;

    for (p = wx_init_task; (p = wx_next_task(p)) != wx_init_task && count < max_count; ) {
        pid_t pid = wxfunc(__task_pid_nr_ns)(p, PIDTYPE_PID, NULL);
        pid_t tgid = wxfunc(__task_pid_nr_ns)(p, PIDTYPE_TGID, NULL);
        const char *comm = get_task_comm(p);

        pr_info("wxshadow: [%d] task=%px pid=%d tgid=%d comm=\"%.16s\"\n",
                count, p, pid, tgid, comm);
        count++;
    }
}
```

### 10.2.3 偏移量检测

在 `wxshadow_scan.c` 中：

```c
int detect_task_struct_offsets(void)
{
    int search_start, search_end;
    int i;

    /* 使用框架提供的 comm_offset */
    if (task_struct_offset.comm_offset <= 0) {
        comm_offset = find_comm_offset(wx_init_task);
        task_struct_offset.comm_offset = comm_offset;
    }

    /* 使用框架提供的 active_mm_offset */
    active_mm_off = task_struct_offset.active_mm_offset;

    /* 基于 active_mm_offset 搜索 tasks_offset */
    if (active_mm_off > 0) {
        search_start = active_mm_off > 0x200 ? active_mm_off - 0x200 : 0x100;
        search_end = active_mm_off;
    } else {
        search_start = 0x100;
        search_end = task_struct_offset.comm_offset;
    }

    /* 搜索有效的 list_head */
    for (i = search_start; i < search_end; i += sizeof(u64)) {
        unsigned long list_addr = (unsigned long)wx_init_task + i;
        u64 next_va, prev_va;

        if (!safe_read_u64(list_addr, &next_va) ||
            !safe_read_u64(list_addr + 8, &prev_va))
            continue;

        if (!is_kva(next_va) || !is_kva(prev_va))
            continue;

        /* 验证 next->prev == self */
        u64 next_prev;
        if (!safe_read_u64(next_va + 8, &next_prev))
            continue;
        if (next_prev != list_addr)
            continue;

        /* 验证下一个进程的 comm == "init" */
        void *candidate = (void *)(next_va - i);
        char comm_buf[8];
        if (!safe_read_str((unsigned long)candidate + comm_offset, comm_buf, sizeof(comm_buf)))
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

## 10.3 进程标识

### 10.3.1 PID 与 TGID

| 标识 | 描述 |
|------|------|
| **PID** | 进程/线程的唯一标识 |
| **TGID** | 线程组 ID (主线程的 PID) |

```c
/* 获取 PID/TGID */
pid_t wxfunc(__task_pid_nr_ns)(struct task_struct *task, enum pid_type type, struct pid_namespace *ns);

/* 使用示例 */
pid_t pid = wxfunc(__task_pid_nr_ns)(task, PIDTYPE_PID, NULL);   // 进程/线程 ID
pid_t tgid = wxfunc(__task_pid_nr_ns)(task, PIDTYPE_TGID, NULL); // 线程组 ID
```

### 10.3.2 查找进程

```c
/* 通过 PID 查找 task_struct */
struct task_struct *find_task_by_vpid(pid_t nr);

/* wxshadow 中的使用 */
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
```

---

## 10.4 进程状态

### 10.4.1 状态值

| 状态 | 值 | 描述 |
|------|-----|------|
| `TASK_RUNNING` | 0 | 运行或就绪 |
| `TASK_INTERRUPTIBLE` | 1 | 可中断睡眠 |
| `TASK_UNINTERRUPTIBLE` | 2 | 不可中断睡眠 |
| `__TASK_STOPPED` | 4 | 停止 |
| `__TASK_TRACED` | 8 | 被 ptrace 跟踪 |
| `EXIT_ZOMBIE` | 32 | 僵尸进程 |
| `EXIT_DEAD` | 64 | 已死亡 |

---

## 10.5 本章小结

### 关键要点

1. **task_struct**: 描述进程的核心数据结构
2. **tasks 链表**: 连接所有进程
3. **mm/active_mm**: 进程的地址空间
4. **comm**: 进程名 (16 字节)
5. **PID/TGID**: 进程标识

### 与 wxshadow 的关联

```
prctl(pid, addr)
    │
    ▼
find_task_by_vpid(pid)
    │
    ▼
get_task_mm(task)
    │
    ▼
操作目标进程的地址空间
```

---

## 参考资料

1. [Linux内核 - task_struct](https://www.kernel.org/doc/html/latest/scheduler/sched-design.html)
2. [深入理解Linux内核 - 进程管理](https://www.kernel.org/doc/html/latest/scheduler/)
