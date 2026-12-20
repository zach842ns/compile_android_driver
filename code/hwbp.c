/*
 * 硬件断点追踪（Arlo dev / 驱动 9）
 * ------------------------------------------------------------------
 * 用内核 hw_breakpoint 框架在用户地址上装执行断点；
 * 命中回调运行在 EL1 调试异常上下文，不能调用 kernel_neon_begin()/
 * fpsimd_save()（它们要求进程上下文，开火命中时会卡死）。
 *
 * 这里直接在命中上下文写当前仍保存在硬件里的 S3/S4/S5：
 * 用户态从 EL0 进来时 FPSIMD 状态还没有被内核保存，内核也没有用过
 * 浮点寄存器，所以硬件寄存器里就是游戏用户的 StartRot。
 * 用 .inst 写 FMOV S3/S4/S5,W9，避免编译器生成需要进程上下文的
 * 浮点保存/恢复序列。
 *
 * 注意：不要换回 task_work + kernel_neon_begin 的写法，部分 5.10
 * 目标内核在开火命中断点时会卡住整个游戏线程。
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/pid.h>
#include <linux/version.h>
#include <linux/err.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <asm/ptrace.h>
#include "hwbp.h"

#define MAX_BP_EVENTS 1024
#define MAX_BP_TASKS 512

static struct perf_event *g_ev[MAX_BP_EVENTS];
static int g_ev_cnt;
static bool g_events_enabled;
static DEFINE_MUTEX(g_hwbp_lock);

static atomic_t g_fp_on = ATOMIC_INIT(0);
static u32 g_fp_val[10];
static u8  g_fp_idx[10];
static int g_fp_cnt;

/* 命中上下文里直接写硬件 S3/S4/S5（FMOV Sd, W9） */
static inline void write_hw_fp(int idx, u32 val)
{
    switch (idx) {
    case 3: asm volatile("mov w9, %w0\n\t.inst 0x1E270123" : : "r"(val) : "x9"); break;
    case 4: asm volatile("mov w9, %w0\n\t.inst 0x1E270124" : : "r"(val) : "x9"); break;
    case 5: asm volatile("mov w9, %w0\n\t.inst 0x1E270125" : : "r"(val) : "x9"); break;
    default: break;
    }
}

static void bp_handler(struct perf_event *bp, struct perf_sample_data *data,
                       struct pt_regs *regs)
{
    int i;
    int cnt;

    (void)bp;
    (void)data;
    (void)regs;

    if (!atomic_read(&g_fp_on))
        return;

    cnt = READ_ONCE(g_fp_cnt);
    if (cnt <= 0)
        return;
    if (cnt > 10)
        cnt = 10;

    for (i = 0; i < cnt; i++)
        write_hw_fp(g_fp_idx[i], READ_ONCE(g_fp_val[i]));
}

static int install_one(struct task_struct *task, uintptr_t addr, int type, int len)
{
    struct perf_event_attr attr;
    struct perf_event *ev;

    if (g_ev_cnt >= MAX_BP_EVENTS)
        return -1;

    memset(&attr, 0, sizeof(attr));
    attr.type = PERF_TYPE_BREAKPOINT;
    attr.size = sizeof(attr);
    attr.bp_addr = addr;
    attr.bp_len = len;
    attr.bp_type = type;
    attr.sample_period = 1;
    attr.disabled = 1;
    attr.exclude_kernel = 1;

    ev = register_user_hw_breakpoint(&attr, bp_handler, NULL, task);
    if (IS_ERR_OR_NULL(ev))
        return -1;

    g_ev[g_ev_cnt++] = ev;
    return 0;
}

static void __hwbp_cleanup(void)
{
    int i;

    atomic_set(&g_fp_on, 0);
    WRITE_ONCE(g_fp_cnt, 0);
    g_events_enabled = false;

    for (i = 0; i < g_ev_cnt; i++) {
        if (g_ev[i]) {
            perf_event_disable(g_ev[i]);
            unregister_hw_breakpoint(g_ev[i]);
            g_ev[i] = NULL;
        }
    }
    g_ev_cnt = 0;
}

bool hwbp_add(HW_BP_INFO *info)
{
    struct task_struct *g, *t;
    struct task_struct **tasks;
    int n = 0, i;
    int btype, blen;
    bool ret;

    if (!info || info->pid <= 0 || info->addr == 0)
        return false;

    btype = info->type ? info->type : HW_BREAKPOINT_X;
    if (btype < HW_BREAKPOINT_R || btype > HW_BREAKPOINT_X)
        return false;

    blen = info->len;
    if (btype == HW_BREAKPOINT_X)
        blen = HW_BREAKPOINT_LEN_4;
    if (blen != HW_BREAKPOINT_LEN_1 && blen != HW_BREAKPOINT_LEN_2 &&
        blen != HW_BREAKPOINT_LEN_4 && blen != HW_BREAKPOINT_LEN_8)
        blen = HW_BREAKPOINT_LEN_4;

    tasks = kmalloc_array(MAX_BP_TASKS, sizeof(*tasks), GFP_KERNEL);
    if (!tasks)
        return false;

    mutex_lock(&g_hwbp_lock);
    __hwbp_cleanup();

    rcu_read_lock();
    for_each_process_thread(g, t) {
        if (t->tgid != info->pid)
            continue;
        if (n >= MAX_BP_TASKS)
            break;
        get_task_struct(t);
        tasks[n++] = t;
    }
    rcu_read_unlock();

    for (i = 0; i < n; i++) {
        install_one(tasks[i], info->addr, btype, blen);
        put_task_struct(tasks[i]);
    }

    ret = n > 0 && g_ev_cnt > 0;
    mutex_unlock(&g_hwbp_lock);
    kfree(tasks);
    return ret;
}

bool hwbp_enable(HW_BP_INFO *info)
{
    int i, n;

    if (!info)
        return false;

    mutex_lock(&g_hwbp_lock);
    if (g_ev_cnt == 0) {
        mutex_unlock(&g_hwbp_lock);
        return false;
    }

    /* 先把写回关掉，再整体换值，避免命中线程看到半更新状态。 */
    atomic_set(&g_fp_on, 0);
    WRITE_ONCE(g_fp_cnt, 0);

    if (info->is_write_fp_regs && info->fp_reg_count > 0) {
        int out = 0;
        n = info->fp_reg_count > 10 ? 10 : info->fp_reg_count;
        for (i = 0; i < n; i++) {
            int reg = info->fp_reg_indices[i];
            if (reg != 3 && reg != 4 && reg != 5)
                continue;
            WRITE_ONCE(g_fp_idx[out], (u8)reg);
            WRITE_ONCE(g_fp_val[out], (u32)info->fp_reg_values[i][0]);
            out++;
        }
        WRITE_ONCE(g_fp_cnt, out);
        atomic_set(&g_fp_on, out > 0);
    }

    if (!g_events_enabled) {
        for (i = 0; i < g_ev_cnt; i++)
            perf_event_enable(g_ev[i]);
        g_events_enabled = true;
    }

    mutex_unlock(&g_hwbp_lock);
    return true;
}

bool hwbp_clear(void)
{
    int i;

    mutex_lock(&g_hwbp_lock);
    atomic_set(&g_fp_on, 0);
    WRITE_ONCE(g_fp_cnt, 0);
    /* 继续命中但不修改寄存器；不要写 0 到 s3/s4/s5。 */
    if (!g_events_enabled) {
        for (i = 0; i < g_ev_cnt; i++)
            perf_event_enable(g_ev[i]);
        g_events_enabled = true;
    }
    mutex_unlock(&g_hwbp_lock);
    return true;
}

bool hwbp_disable(HW_BP_INFO *info)
{
    int i;
    (void)info;

    mutex_lock(&g_hwbp_lock);
    for (i = 0; i < g_ev_cnt; i++)
        perf_event_disable(g_ev[i]);
    g_events_enabled = false;
    mutex_unlock(&g_hwbp_lock);
    return true;
}

void hwbp_cleanup(void)
{
    mutex_lock(&g_hwbp_lock);
    __hwbp_cleanup();
    mutex_unlock(&g_hwbp_lock);
}
