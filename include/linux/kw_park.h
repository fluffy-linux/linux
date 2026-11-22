/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Park points (CONFIG_KW_PARK).
 *
 * arch/wasm cannot save a sleeping task's stack: each kernel task runs on
 * its own stack in the host engine, outside guest memory. To make the whole
 * machine state live in memory (for a snapshot, or to move a task), it
 * parks every task at a point where nothing on its stack is needed again,
 * and later resumes it on a fresh stack. User tasks park at the user-mode
 * boundary. A kernel thread parks at a kw_park_point() in its main loop,
 * placed where it holds no locks and has nothing on its stack linked into
 * shared structures (no wait queue entry, no on-stack timer), and resumes
 * by calling fn(arg), which re-enters that loop without redoing one-time
 * setup.
 *
 * Kernel threads without a park point keep a snapshot from completing.
 */
#ifndef _LINUX_KW_PARK_H
#define _LINUX_KW_PARK_H

#include <linux/compiler.h>
#include <linux/types.h>

struct notifier_block;

#ifdef CONFIG_KW_PARK
extern int kw_park_kthreads;
extern int kw_park_users;

void kw_park_kthread(int (*fn)(void *), void *arg);

/*
 * Called after a snapshot was restored into a new host instance, before
 * any other task resumes: for drivers whose host side did not survive
 * (connections the new host knows nothing about). Runs in kwparkd while
 * every other task is still parked, so a callback must not wait for
 * another task (no flush_work(), no completion).
 */
int kw_park_register_restore_notifier(struct notifier_block *nb);

/*
 * True while kernel threads are asked to park. Wait conditions that a
 * plain wake_up_process() does not end (wait_event*()) add it, so that the
 * thread gets back to its park point.
 */
static inline bool kw_park_pending(void)
{
	return unlikely(READ_ONCE(kw_park_kthreads));
}

/*
 * True while user tasks are asked to park at their user-mode boundary. A
 * user task that sleeps on its way there, never reaching it (the cgroup
 * freezer's trap in get_signal()), leaves that sleep while this is set.
 */
static inline bool kw_park_users_pending(void)
{
	return unlikely(READ_ONCE(kw_park_users));
}

/*
 * Park here if asked to. A parked thread resumes on a fresh stack in
 * fn(arg), whose return value is its exit code as for a kthread function,
 * and never returns from this call. On SMP the park may be called off
 * while the thread is still on this stack (the cycle ended, or it was
 * resumed before it switched out): then this returns and the caller goes
 * on as if nothing had been pending, so the point must be one where that
 * is right.
 */
static inline void kw_park_point(int (*fn)(void *), void *arg)
{
	if (kw_park_pending())
		kw_park_kthread(fn, arg);
}
#else
static inline bool kw_park_pending(void)
{
	return false;
}

static inline bool kw_park_users_pending(void)
{
	return false;
}

static inline void kw_park_point(int (*fn)(void *), void *arg)
{
}

static inline int kw_park_register_restore_notifier(struct notifier_block *nb)
{
	return 0;
}
#endif

#endif /* _LINUX_KW_PARK_H */
