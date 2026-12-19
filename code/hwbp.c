/*
 * 硬件断点追踪（DEV 驱动）
 * ------------------------------------------------------------------
 * 用内核 hw_breakpoint 框架在用户地址上装执行断点。
 * perf overflow 回调运行在调试异常上下文（IRQ 被屏蔽），不能直接
 * 调用 kernel_neon_begin()（5.10 会 BUG_ON(!may_use_simd())）。
 * 这里在回调里只排队一个 TWA_RESUME task_work，等任务返回用户态前
 * 在任务上下文中保存/改写 FP/SVE 状态。
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/pid.h>
#include <linux/version.h>
#include <linux/err.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/task_work.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <asm/fpsimd.h>
#include <asm/neon.h>
#include <asm/ptrace.h>
#include <asm/thread_info.h>
#include "hwbp.h"

#define MAX_BP_EVENTS 1024
#define MAX_BP_TASKS 512

static struct perf_event *g_ev[MAX_BP_EVENTS];
static struct bp_waiter *g_wait[MAX_BP_EVENTS];
static int g_ev_cnt;

static DEFINE_MUTEX(g_hwbp_lock);

/* 5.10 的 thread_struct 已经是 thread.uw.fpsimd_state */
#define USER_FPSIMD (current->thread.uw.fpsimd_state)

static DEFINE_SPINLOCK(g_fp_lock);
static atomic_t g_fp_on = ATOMIC_INIT(0);
static u64 g_fp_val[10];
static u8 g_fp_idx[10];
static int g_fp_cnt;

struct bp_waiter {
	struct callback_head work;
	atomic_t queued;
	bool dead;
	bool in_use;
	struct list_head node;
};

static LIST_HEAD(g_waiters);
static DEFINE_MUTEX(g_waiters_lock);

static void bp_work_func(struct callback_head *work);

static struct bp_waiter *waiter_get(void)
{
	struct bp_waiter *w;

	mutex_lock(&g_waiters_lock);
	list_for_each_entry(w, &g_waiters, node) {
		if (!w->in_use && atomic_read(&w->queued) == 0) {
			WRITE_ONCE(w->dead, false);
			w->in_use = true;
			mutex_unlock(&g_waiters_lock);
			return w;
		}
	}
	mutex_unlock(&g_waiters_lock);

	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return NULL;

	init_task_work(&w->work, bp_work_func);
	atomic_set(&w->queued, 0);
	WRITE_ONCE(w->dead, false);
	w->in_use = true;
	INIT_LIST_HEAD(&w->node);

	mutex_lock(&g_waiters_lock);
	list_add(&w->node, &g_waiters);
	mutex_unlock(&g_waiters_lock);

	return w;
}

static void waiter_put(struct bp_waiter *w)
{
	if (!w)
		return;

	mutex_lock(&g_waiters_lock);
	WRITE_ONCE(w->dead, true);
	w->in_use = false;
	mutex_unlock(&g_waiters_lock);
}

/*
 * 在任务上下文里运行：此时 IRQ 已打开，可以合法获取 FPSIMD 上下文。
 * kernel_neon_begin() 会把用户态 FP/SVE 状态保存到 thread_struct 并
 * 置 TIF_FOREIGN_FPSTATE；返回用户态时再加载我们改过的值。
 */
static void apply_fp_state(void)
{
	unsigned long flags;
	u8 idx[10];
	u64 val[10];
	int cnt, i;

	if (!current->mm)
		return;

	spin_lock_irqsave(&g_fp_lock, flags);
	if (!atomic_read(&g_fp_on) || g_fp_cnt <= 0) {
		spin_unlock_irqrestore(&g_fp_lock, flags);
		return;
	}
	cnt = g_fp_cnt;
	if (cnt > 10)
		cnt = 10;
	for (i = 0; i < cnt; i++) {
		idx[i] = g_fp_idx[i];
		val[i] = g_fp_val[i];
	}
	spin_unlock_irqrestore(&g_fp_lock, flags);

#ifdef CONFIG_KERNEL_MODE_NEON
	kernel_neon_begin();

	for (i = 0; i < cnt; i++) {
		__uint128_t *p;
		__uint128_t v;

		if (idx[i] >= 32)
			continue;

#ifdef CONFIG_ARM64_SVE
		if (test_thread_flag(TIF_SVE) && current->thread.sve_state) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 6, 0)
			unsigned int vq = sve_vq_from_vl(current->thread.sve_vl);
#else
			unsigned int vq = sve_vq_from_vl(thread_get_sve_vl(&current->thread));
#endif
			size_t off = SVE_SIG_ZREG_OFFSET(vq, idx[i]) -
				     SVE_SIG_REGS_OFFSET;

			p = (__uint128_t *)((char *)current->thread.sve_state + off);
		} else {
			p = &USER_FPSIMD.vregs[idx[i]];
		}
#else
		p = &USER_FPSIMD.vregs[idx[i]];
#endif
		v = *p;
		v &= ~((__uint128_t)0xffffffffffffffffULL);
		v |= (__uint128_t)val[i];
		*p = v;
	}

	kernel_neon_end();
#endif
}

static void bp_work_func(struct callback_head *work)
{
	struct bp_waiter *w = container_of(work, struct bp_waiter, work);

	if (!READ_ONCE(w->dead))
		apply_fp_state();

	atomic_set(&w->queued, 0);
}

/*
 * 目标内核没有导出 task_work_add()，但 task_struct->task_works 和
 * task_work_run() 都还在。这里按 5.10 task_work_add() 的做法直接
 * 把 callback_head 压入当前任务的链表，并置 TIF_NOTIFY_RESUME；
 * 返回用户态时由内核的 task_work_run() 统一执行。
 */
static int queue_resume_work(struct task_struct *task,
			     struct callback_head *work)
{
	struct callback_head *head;

	if (unlikely(task->flags & PF_EXITING))
		return -ESRCH;

	do {
		head = READ_ONCE(task->task_works);
		work->next = head;
	} while (cmpxchg(&task->task_works, head, work) != head);

	set_tsk_thread_flag(task, TIF_NOTIFY_RESUME);
	return 0;
}

/*
 * perf overflow 回调：异常上下文，只做排队，不碰 FP/SIMD。
 */
static void bp_handler(struct perf_event *bp, struct perf_sample_data *data,
		       struct pt_regs *regs)
{
	struct bp_waiter *w = bp->overflow_handler_context;

	(void)data;
	(void)regs;

	if (!w || READ_ONCE(w->dead))
		return;

	if (!atomic_read(&g_fp_on) || !READ_ONCE(g_fp_cnt))
		return;

	if (atomic_cmpxchg(&w->queued, 0, 1) != 0)
		return;

	if (queue_resume_work(current, &w->work))
		atomic_set(&w->queued, 0);
}

static int install_one(struct task_struct *task, uintptr_t addr, int type, int len)
{
	struct perf_event_attr attr;
	struct perf_event *ev;
	struct bp_waiter *w;

	if (g_ev_cnt >= MAX_BP_EVENTS)
		return -1;

	w = waiter_get();
	if (!w)
		return -1;

	hw_breakpoint_init(&attr);
	attr.bp_addr = addr;
	attr.bp_len = len;
	attr.bp_type = type;
	attr.disabled = 1;
	attr.exclude_kernel = 1;

	ev = register_user_hw_breakpoint(&attr, bp_handler, w, task);
	if (IS_ERR_OR_NULL(ev)) {
		waiter_put(w);
		return -1;
	}

	g_ev[g_ev_cnt] = ev;
	g_wait[g_ev_cnt] = w;
	g_ev_cnt++;
	return 0;
}

static void __hwbp_cleanup(void)
{
	unsigned long flags;
	int i;

	for (i = 0; i < g_ev_cnt; i++) {
		if (g_ev[i]) {
			perf_event_disable(g_ev[i]);
			unregister_hw_breakpoint(g_ev[i]);
			g_ev[i] = NULL;
		}
		if (g_wait[i]) {
			waiter_put(g_wait[i]);
			g_wait[i] = NULL;
		}
	}
	g_ev_cnt = 0;

	spin_lock_irqsave(&g_fp_lock, flags);
	g_fp_cnt = 0;
	atomic_set(&g_fp_on, 0);
	spin_unlock_irqrestore(&g_fp_lock, flags);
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

	tasks = kmalloc_array(MAX_BP_TASKS, sizeof(*tasks), GFP_KERNEL);
	if (!tasks)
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
	unsigned long flags;
	int i, n;

	if (!info)
		return false;

	mutex_lock(&g_hwbp_lock);
	if (g_ev_cnt == 0) {
		mutex_unlock(&g_hwbp_lock);
		return false;
	}

	if (info->is_write_fp_regs && info->fp_reg_count > 0) {
		u8 idx[10];
		u64 val[10];

		n = info->fp_reg_count > 10 ? 10 : info->fp_reg_count;
		for (i = 0; i < n; i++) {
			int reg = info->fp_reg_indices[i];

			if (reg < 0 || reg >= 32) {
				mutex_unlock(&g_hwbp_lock);
				return false;
			}
			idx[i] = (u8)reg;
			val[i] = info->fp_reg_values[i][0];
		}

		spin_lock_irqsave(&g_fp_lock, flags);
		for (i = 0; i < n; i++) {
			g_fp_idx[i] = idx[i];
			g_fp_val[i] = val[i];
		}
		g_fp_cnt = n;
		atomic_set(&g_fp_on, 1);
		spin_unlock_irqrestore(&g_fp_lock, flags);
	} else {
		spin_lock_irqsave(&g_fp_lock, flags);
		g_fp_cnt = 0;
		atomic_set(&g_fp_on, 0);
		spin_unlock_irqrestore(&g_fp_lock, flags);
	}

	for (i = 0; i < g_ev_cnt; i++)
		perf_event_enable(g_ev[i]);

	mutex_unlock(&g_hwbp_lock);
	return true;
}

bool hwbp_clear(void)
{
	unsigned long flags;

	mutex_lock(&g_hwbp_lock);
	spin_lock_irqsave(&g_fp_lock, flags);
	g_fp_cnt = 0;
	atomic_set(&g_fp_on, 0);
	spin_unlock_irqrestore(&g_fp_lock, flags);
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
	mutex_unlock(&g_hwbp_lock);
	return true;
}

void hwbp_cleanup(void)
{
	mutex_lock(&g_hwbp_lock);
	__hwbp_cleanup();
	mutex_unlock(&g_hwbp_lock);
}
