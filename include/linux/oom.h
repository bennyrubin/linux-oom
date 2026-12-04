/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __INCLUDE_LINUX_OOM_H
#define __INCLUDE_LINUX_OOM_H


#include <linux/sched/signal.h>
#include <linux/types.h>
#include <linux/nodemask.h>
#include <uapi/linux/oom.h>
#include <linux/mm.h> /* VM_FAULT* */

struct zonelist;
struct notifier_block;
struct mem_cgroup;
struct task_struct;
struct mmu_gather;

enum oom_constraint {
	CONSTRAINT_NONE,
	CONSTRAINT_CPUSET,
	CONSTRAINT_MEMORY_POLICY,
	CONSTRAINT_MEMCG,
};

/*
 * Details of the page allocation that triggered the oom killer that are used to
 * determine what should be killed.
 */
struct oom_control {
	/* Used to determine cpuset */
	struct zonelist *zonelist;

	/* Used to determine mempolicy */
	nodemask_t *nodemask;

	/* Memory cgroup in which oom is invoked, or NULL for global oom */
	struct mem_cgroup *memcg;

	/* Used to determine cpuset and node locality requirement */
	const gfp_t gfp_mask;

	/*
	 * order == -1 means the oom kill is required by sysrq, otherwise only
	 * for display purposes.
	 */
	const int order;

	/* Used by oom implementation, do not set */
	unsigned long totalpages;
	struct task_struct *chosen;
	struct task_struct *boosted;
	struct mm_struct *inflight_mm;
	long chosen_points;
	bool defer_victim_boost;
	bool track_inflight;

	/* Used to print the constraint info. */
	enum oom_constraint constraint;

#ifdef CONFIG_BPF_SYSCALL
	/* Used by the bpf oom implementation to mark the forward progress */
	bool bpf_memory_freed;

	/* Handler name */
	const char *bpf_handler_name;
#endif
};

extern struct mutex oom_lock;
extern struct mutex oom_adj_mutex;
extern void oom_boost_deferred_victim(struct oom_control *oc);

/*
 * SCHED_FIFO priority for the OOM victim teardown boost (mark_oom_victim /
 * exit_mmap). 99 = legacy behavior (max priority + no voluntary yields in the
 * zap/free loops); 1-98 = capped boost that keeps yield points so a
 * higher-priority RT band (e.g. an LC serving chain) always preempts it;
 * 0 = no boost at all.
 */
extern int sysctl_oom_teardown_boost_prio;
/*
 * When 1, an expedited teardown drops its RT boost mid-teardown as soon as
 * free memory recovers past the zone watermarks plus ~1.5% of RAM headroom —
 * the boost exists to unblock allocators, not to finish the teardown fast.
 */
extern int sysctl_oom_teardown_boost_decay;
extern void oom_teardown_maybe_decay(struct mmu_gather *tlb);

static inline void set_current_oom_origin(void)
{
	current->signal->oom_flag_origin = true;
}

static inline void clear_current_oom_origin(void)
{
	current->signal->oom_flag_origin = false;
}

static inline bool oom_task_origin(const struct task_struct *p)
{
	return p->signal->oom_flag_origin;
}

static inline bool tsk_is_oom_victim(struct task_struct * tsk)
{
	return tsk->signal->oom_mm;
}

/*
 * vm.lc_victim_bail (default 1): a task whose thread group has been chosen
 * as an OOM victim stops doing reclaim work on its own behalf. Its memory
 * comes back through exit_mmap(), and every direct-reclaim round or
 * oom_lock backoff it performs first only delays that -- measured
 * 2026-10-22 as a 2 s stall of every allocator on the node while a victim's
 * fault thread finished a CPU-starved reclaim round and then looped on
 * oom_lock misses that counted as progress (docs/serverless-lc-experiment.md).
 * tsk->signal->oom_mm is per thread group, so this covers every thread of
 * the victim, not only the task the killer picked.
 */
extern int sysctl_lc_victim_bail;
static inline bool oom_victim_should_bail(void)
{
	return READ_ONCE(sysctl_lc_victim_bail) && tsk_is_oom_victim(current);
}

/*
 * Checks whether a page fault on the given mm is still reliable.
 * This is no longer true if the oom reaper started to reap the
 * address space which is reflected by MMF_UNSTABLE flag set in
 * the mm. At that moment any !shared mapping would lose the content
 * and could cause a memory corruption (zero pages instead of the
 * original content).
 *
 * User should call this before establishing a page table entry for
 * a !shared mapping and under the proper page table lock.
 *
 * Return 0 when the PF is safe VM_FAULT_SIGBUS otherwise.
 */
static inline vm_fault_t check_stable_address_space(struct mm_struct *mm)
{
	if (unlikely(test_bit(MMF_UNSTABLE, &mm->flags)))
		return VM_FAULT_SIGBUS;
	return 0;
}

long oom_badness(struct task_struct *p,
		unsigned long totalpages);

extern bool out_of_memory(struct oom_control *oc);

extern void exit_oom_victim(void);
extern void lc_oom_reap_wait(struct mm_struct *mm);

extern int register_oom_notifier(struct notifier_block *nb);
extern int unregister_oom_notifier(struct notifier_block *nb);

extern bool oom_killer_disable(signed long timeout);
extern void oom_killer_enable(void);

extern struct task_struct *find_lock_task_mm(struct task_struct *p);

#endif /* _INCLUDE_LINUX_OOM_H */
