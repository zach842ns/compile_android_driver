/*
 * 硬件断点追踪（DEV 驱动）
 * ------------------------------------------------------------------
 * 用内核 hw_breakpoint 框架在用户地址上装执行断点；
 * 命中回调里改该线程的 FP/SIMD V3/V4/V5（ShootBullet 的 StartRot）。
 * 只改 V 寄存器（浮点），X 寄存器不参与 StartRot，改了没用。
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
#include <asm/fpsimd.h>
#include <asm/neon.h>
#include <asm/ptrace.h>
#include "hwbp.h"

#define MAX_BP_EVENTS 1024

static struct perf_event *g_ev[MAX_BP_EVENTS];
static int g_ev_cnt;
static pid_t g_bp_pid;
static uintptr_t g_bp_addr;

static atomic_t g_fp_on = ATOMIC_INIT(0);
static u32 g_fp_val[10];
static u8  g_fp_idx[10];
static int g_fp_cnt;

/* 5.15+ 是 thread.uw.fpsimd_state，旧内核是 thread.fpsimd_state */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
#define USER_FPSIMD (current->thread.uw.fpsimd_state)
#else
#define USER_FPSIMD (current->thread.fpsimd_state)
#endif

static void bp_handler(struct perf_event *bp, struct perf_sample_data *data,
                       struct pt_regs *regs)
{
    int i;
    struct user_fpsimd_state *st;

    if (!atomic_read(&g_fp_on) || g_fp_cnt <= 0)
        return;

    /* 保存当前用户 FP 状态到线程结构 → 改 vregs → 返回用户态时自动恢复 */
    kernel_neon_begin();
    st = &USER_FPSIMD;
    for (i = 0; i < g_fp_cnt; i++) {
        int idx = g_fp_idx[i];
        if (idx >= 0 && idx < 32) {
            __uint128_t v = st->vregs[idx];
            v &= ~((__uint128_t)0xffffffffULL);
            v |= (__uint128_t)g_fp_val[i];
            st->vregs[idx] = v;
        }
    }
    kernel_neon_end();
}

static int install_one(struct task_struct *task, uintptr_t addr, int type, int len)
{
    struct perf_event_attr attr;
    struct perf_event *ev;

    memset(&attr, 0, sizeof(attr));
    attr.type = PERF_TYPE_BREAKPOINT;
    attr.size = sizeof(attr);
    attr.bp_addr = addr;
    attr.bp_len = len;
    attr.bp_type = type;
    attr.sample_period = 1;
    attr.disabled = 1;

    ev = register_user_hw_breakpoint(&attr, bp_handler, NULL, task);
    if (IS_ERR(ev))
        return -1;

    if (g_ev_cnt < MAX_BP_EVENTS)
        g_ev[g_ev_cnt++] = ev;
    else
        unregister_hw_breakpoint(ev);
    return 0;
}

bool hwbp_add(HW_BP_INFO *info)
{
    struct task_struct *g, *t;
    struct task_struct *tasks[512];
    int n = 0, i;

    if (!info || info->pid <= 0 || info->addr == 0)
        return false;

    /* 先清掉旧断点 */
    hwbp_cleanup();

    g_bp_pid = info->pid;
    g_bp_addr = info->addr;

    rcu_read_lock();
    for_each_process_thread(g, t) {
        if (t->tgid != info->pid)
            continue;
        if (n >= 512)
            break;
        get_task_struct(t);
        tasks[n++] = t;
    }
    rcu_read_unlock();

    for (i = 0; i < n; i++) {
        install_one(tasks[i], info->addr,
                    info->type ? info->type : HW_BREAKPOINT_X,
                    info->len ? info->len : HW_BREAKPOINT_LEN_4);
        put_task_struct(tasks[i]);
    }
    return n > 0 && g_ev_cnt > 0;
}

bool hwbp_enable(HW_BP_INFO *info)
{
    int i;

    if (!info)
        return false;

    /* 更新 fp 寄存器配置（123: is_write_fp_regs=false 表示清除写回） */
    if (info->is_write_fp_regs && info->fp_reg_count > 0) {
        int n = info->fp_reg_count > 10 ? 10 : info->fp_reg_count;
        for (i = 0; i < n; i++) {
            g_fp_idx[i] = (u8)info->fp_reg_indices[i];
            g_fp_val[i] = (u32)info->fp_reg_values[i][0];
        }
        g_fp_cnt = n;
        atomic_set(&g_fp_on, 1);
    } else {
        g_fp_cnt = 0;
        atomic_set(&g_fp_on, 0);
    }

    for (i = 0; i < g_ev_cnt; i++)
        perf_event_enable(g_ev[i]);
    return g_ev_cnt > 0;
}

bool hwbp_clear(void)
{
    int i;
    g_fp_cnt = 0;
    atomic_set(&g_fp_on, 0);
    for (i = 0; i < g_ev_cnt; i++)
        perf_event_enable(g_ev[i]);   /* 继续命中但不改寄存器 */
    return true;
}

bool hwbp_disable(HW_BP_INFO *info)
{
    int i;
    (void)info;
    for (i = 0; i < g_ev_cnt; i++)
        perf_event_disable(g_ev[i]);
    return true;
}

void hwbp_cleanup(void)
{
    int i;
    for (i = 0; i < g_ev_cnt; i++) {
        if (g_ev[i]) {
            perf_event_disable(g_ev[i]);
            unregister_hw_breakpoint(g_ev[i]);
            g_ev[i] = NULL;
        }
    }
    g_ev_cnt = 0;
    g_fp_cnt = 0;
    atomic_set(&g_fp_on, 0);
}
