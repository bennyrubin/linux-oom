// SPDX-License-Identifier: GPL-2.0
/*
 * Reap helpers: the lc_oom thread's reap of an LC reserve OOM victim
 * (lc_oom_reap_victim_mm()) is split into chunks that helper threads on
 * other CPUs join while the LC free list is low.
 *
 * /sys/kernel/mm/lc_reserve/reap_helper_cpus (cpulist, default empty): one
 * kernel thread per CPU, lc_reap_helper/<cpu>, bound to it, SCHED_FIFO at
 * lc_oom's priority, PF_MEMALLOC as lc_oom (its gather's batch pages come
 * from below the watermarks). vm.lc_reap_helpers (0 to 7, default 0): the
 * most helpers one reap adds. vm.lc_reap_helper_threshold_kbytes (default
 * 4096): the LC free list level (lc_reserve_free_level()) below which lc_oom
 * adds a helper.
 *
 * With both set, the reap walks the victim's reapable VMAs (the oom_reaper's
 * rule: not hugetlb, not PFN maps, not shared file mappings) in chunks taken
 * off a shared cursor (lc_reap_claim()): from the cursor (or the next
 * reapable VMA's start) to the next LC_REAP_CHUNK boundary, so chunk ends are
 * PMD aligned: no two threads share a page table and no chunk splits a huge
 * PMD. lc_oom zaps its chunks into its own gather (slow start, no yields,
 * as before); at each of its gather flushes and chunk ends (lc_reap_tick())
 * it reads the LC free list and wakes one more helper if the level is below
 * the threshold and no higher than at its previous tick (the list is not
 * recovering; during its slow start: below half the threshold and lower
 * than at the previous tick), but only once the one
 * woken before took its first chunk, and then only on a pair of ticks after
 * it took it. Or (2 MiB LC faults: after a kill free memory is scattered
 * 4 KiB pages, the LC's order-9 allocations fail and fall back to 4 KiB, and
 * the level never looks short) it wakes one if LC order>0 allocations failed
 * since its previous tick (lc_high_order_alloc_fails) and
 * vm.lc_reap_helper_settle_ms (default 20) have passed since the reap began
 * (first helper) or since the last helper took its first chunk. A helper zaps its
 * chunks into a ranged gather of its own (full-size batches) under a
 * non-blocking notifier range per chunk piece, as lc_oom (a range whose
 * notifier would block is left to exit_mmap()). While lc_oom's gather is
 * pending a helper's tlb_finish_mmu() sees a nested flush and flushes the
 * whole mm (mmu_gather.c), not only its own ranges.
 * Helpers take no mm lock: lc_oom holds mmap_lock for writing until every
 * helper is done, so no VMA is added, removed or changed and no PGD, P4D or
 * PUD level table is freed (those are freed only under the write lock);
 * helpers walk the maple tree under RCU only. The victim's threads can
 * still fault under per-VMA locks, and lower level tables can still change
 * (PT_RECLAIM, khugepaged's retract for file VMAs); zap_pte_range() and
 * zap_pmd_range() handle those as for any concurrent unmap, and a page
 * faulted in meanwhile is freed by exit_mmap(). Helpers free through their CPU's per-CPU
 * lists (not lc_oom's buddy bypass) and drain them, the LRU and mlock batches
 * at the end. When lc_oom's claim finds the cursor exhausted, no helper can
 * join any more; lc_oom frees its own gathered pages, waits until every
 * helper that joined is done, then finishes its gather and unlocks.
 *
 * A helper is bound to its CPU (it runs elsewhere only if that CPU went
 * offline since the thread was created: such a helper is not woken, but a
 * CPU that goes offline between that check and the wake leaves one helper
 * running unbound for that reap). lc_oom waits for its helpers holding the
 * victim's mmap_lock: keep RT tasks above lc_oom's priority off the helper
 * CPUs, or such a task stalls the reap's end (and the victim's exit_mmap()).
 */
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/mmu_notifier.h>
#include <linux/oom.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <linux/swap.h>
#include <linux/sysctl.h>
#include <linux/sysfs.h>
#include <linux/wait_bit.h>
#include <asm/tlb.h>

#include "internal.h"

/* Address space per chunk; a multiple of PMD_SIZE. */
#define LC_REAP_CHUNK		SZ_32M
#define LC_REAP_HELPERS_MAX	7

static_assert(LC_REAP_CHUNK % PMD_SIZE == 0);

static int sysctl_lc_reap_helpers;
static int sysctl_lc_reap_helper_threshold_kbytes = 4096;
static int sysctl_lc_reap_helper_settle_ms = 20;
static int lc_reap_helpers_max = LC_REAP_HELPERS_MAX;

struct lc_reap_helper {
	struct task_struct *task;	/* NULL: no thread on this CPU */
	bool kick;			/* woken for the reap of generation gen */
	unsigned long gen;
	unsigned int index;		/* its order among this reap's wakes */
};
static DEFINE_PER_CPU(struct lc_reap_helper, lc_reap_helper_slot);

/*
 * Held by the reap from lc_reap_begin() to the end of lc_reap_chunks() (a
 * trylock: a reap that does not get it runs without helpers) and by writers
 * of reap_helper_cpus: the slots' tasks and lc_reap_cpus do not change
 * during a reap.
 */
static DEFINE_MUTEX(lc_reap_mutex);
/* CPUs that have a helper thread. */
static struct cpumask lc_reap_cpus;
static unsigned int lc_reap_nr_cpus;

/* The reap in progress; only the lc_oom thread reaps, one at a time. */
static struct lc_reap {
	spinlock_t lock;		/* cursor, joined, wake_pending writes */
	unsigned long gen;		/* bumped per reap; stale wakes skip */
	struct mm_struct *mm;
	unsigned long cursor;		/* next address; ULONG_MAX: none left */
	unsigned int batch_max;		/* helpers' gather batch limit */
	atomic_t active;		/* helpers inside the reap */
	unsigned int joined;		/* helpers that took a chunk */
	/* Written by lc_oom only: */
	unsigned int woken, max_helpers;
	bool wake_pending;		/* the last woken helper has no chunk yet */
	bool prev_valid;		/* prev_level read since the last wake */
	long prev_level;		/* the level at the previous judged tick */
	long prev_fails;		/* lc_high_order_alloc_fails at the last tick */
	u64 settle_ns;
	u64 start_ns;			/* reap start (ktime_get_ns()) */
	u64 last_join_ns;		/* written by the helper that joins */
	int next_cpu;			/* last CPU looked at for a wake */
	long threshold_pages;
	struct zone *zone;
	gfp_t gfp_mask;
	enum zone_type highest_zoneidx;
} lc_reap_state = {
	.lock = __SPIN_LOCK_UNLOCKED(lc_reap_state.lock),
};

static bool lc_reap_vma_ok(struct vm_area_struct *vma)
{
	if (vma->vm_flags & (VM_HUGETLB | VM_PFNMAP))
		return false;
	return vma_is_anonymous(vma) || !(vma->vm_flags & VM_SHARED);
}

/*
 * The first address in [addr, end) whose PUD entry is populated, or @end: an
 * empty PGD, P4D or PUD entry has nothing to unmap, so a sparse VMA costs one
 * claim per populated GiB, not one per 32 MiB (unmap_page_range() skips the
 * same entries in the per-VMA reap). Only PGD, P4D and PUD entries are read,
 * and those tables are freed only under mmap_lock for writing, which lc_oom
 * holds; an entry populated meanwhile by a victim thread's fault is either
 * zapped by the claim that covers it or freed by exit_mmap().
 */
static unsigned long lc_reap_skip_empty(struct mm_struct *mm,
					unsigned long addr, unsigned long end)
{
	while (addr < end) {
		pgd_t *pgd = pgd_offset(mm, addr);
		p4d_t *p4d;
		pud_t *pud;

		if (pgd_none(pgdp_get(pgd))) {
			addr = pgd_addr_end(addr, end);
			continue;
		}
		p4d = p4d_offset(pgd, addr);
		if (p4d_none(p4dp_get(p4d))) {
			addr = p4d_addr_end(addr, end);
			continue;
		}
		pud = pud_offset(p4d, addr);
		if (pud_none(pudp_get(pud))) {
			addr = pud_addr_end(addr, end);
			continue;
		}
		break;
	}
	return addr;
}

/*
 * The next chunk: [*start, *end). Under st->lock; each chunk goes to exactly
 * one thread. False: no reapable VMA with a populated PUD at or above the
 * cursor (and none will be handed out again in this reap).
 */
static bool lc_reap_claim_locked(struct lc_reap *st, unsigned long *start,
				 unsigned long *end)
{
	struct vm_area_struct *vma;

	if (st->cursor == ULONG_MAX)
		return false;
	rcu_read_lock();
	{
		VMA_ITERATOR(vmi, st->mm, st->cursor);

		while ((vma = vma_find(&vmi, ULONG_MAX))) {
			if (!lc_reap_vma_ok(vma))
				continue;
			*start = max(st->cursor, vma->vm_start);
			/*
			 * No anon_vma and no file: no page of its own (at most
			 * zero-page entries), so the rest of it in one claim,
			 * to an aligned end as every chunk.
			 */
			if (!vma->anon_vma && !vma->vm_file) {
				*end = ALIGN(vma->vm_end, LC_REAP_CHUNK);
				break;
			}
			*start = lc_reap_skip_empty(st->mm, *start, vma->vm_end);
			if (*start < vma->vm_end) {
				*end = ALIGN_DOWN(*start, LC_REAP_CHUNK) +
				       LC_REAP_CHUNK;
				break;
			}
		}
		WRITE_ONCE(st->cursor, vma ? *end : ULONG_MAX);
	}
	rcu_read_unlock();
	return vma != NULL;
}

static bool lc_reap_claim(struct lc_reap *st, unsigned long *start,
			  unsigned long *end)
{
	bool claimed;

	spin_lock(&st->lock);
	claimed = lc_reap_claim_locked(st, start, end);
	spin_unlock(&st->lock);
	return claimed;
}

/*
 * Unmap every reapable VMA's part of [start, end), each part bracketed by a
 * notifier range as the per-VMA reap does. The VMAs cannot change (lc_oom
 * holds mmap_lock for writing); the tree is walked under RCU, as a helper
 * holds no mmap_lock.
 */
static void lc_reap_zap_chunk(struct mmu_gather *tlb, struct mm_struct *mm,
			      unsigned long start, unsigned long end)
{
	unsigned long addr = start;

	while (addr < end) {
		struct mmu_notifier_range range;
		struct vm_area_struct *vma;

		rcu_read_lock();
		{
			VMA_ITERATOR(vmi, mm, addr);

			vma = vma_find(&vmi, end);
		}
		rcu_read_unlock();
		if (!vma)
			break;
		if (lc_reap_vma_ok(vma)) {
			mmu_notifier_range_init(&range, MMU_NOTIFY_UNMAP, 0, mm,
						max(addr, vma->vm_start),
						min(end, vma->vm_end));
			/* A notifier that would block: left to exit_mmap(). */
			if (!mmu_notifier_invalidate_range_start_nonblock(&range)) {
				unmap_page_range(tlb, vma, range.start, range.end, NULL);
				mmu_notifier_invalidate_range_end(&range);
			}
		}
		addr = vma->vm_end;
	}
}

/* Wake the next helper (lc_oom only); @level: the LC free list, in pages. */
static void lc_reap_wake_next(struct lc_reap *st, long level, long prev,
			      const char *reason, long fallbacks)
{
	unsigned int self = raw_smp_processor_id();
	struct lc_reap_helper *slot = NULL;
	int cpu = st->next_cpu;

	while ((cpu = cpumask_next(cpu, &lc_reap_cpus)) < nr_cpu_ids) {
		struct lc_reap_helper *candidate =
			per_cpu_ptr(&lc_reap_helper_slot, cpu);

		/*
		 * Never lc_oom's own CPU: at its priority it would wait for
		 * lc_oom. Never a helper whose CPU went offline since it was
		 * created: the scheduler widened its affinity for good.
		 */
		if (cpu != self && candidate->task && cpu_online(cpu) &&
		    candidate->task->nr_cpus_allowed == 1) {
			slot = candidate;
			break;
		}
	}
	st->next_cpu = cpu;
	if (!slot) {
		st->max_helpers = st->woken;	/* no CPU left: no more wakes */
		return;
	}
	WRITE_ONCE(slot->gen, st->gen);
	WRITE_ONCE(slot->index, st->woken);
	WRITE_ONCE(st->wake_pending, true);
	/* The next wake needs a tick pair after this helper joined. */
	st->prev_valid = false;
	st->woken++;
	oom_alloc_trace_if(true, "event=lc_reap_helper_wake helper=%u cpu=%d list_kb=%ld prev_kb=%ld reason=%s fallbacks=%ld\n",
			   slot->index, cpu, level << (PAGE_SHIFT - 10),
			   prev << (PAGE_SHIFT - 10), reason, fallbacks);
	/* Fully ordered: the helper that sees the kick sees gen and index. */
	xchg(&slot->kick, true);
	wake_up_process(slot->task);
}

/*
 * lc_oom, at each of its gather flushes and chunk ends in a reap begun by
 * lc_reap_begin(), @tlb its gather: add a helper if chunks are left, the
 * helper woken before has taken its first chunk, and either rule holds.
 *
 * Level: the LC free list is below the threshold and not recovering. Once
 * the slow start is over (the batch limit has reached its maximum) that
 * judges a full-speed freer: a wake needs two ticks, the second no higher
 * than the first, both after the last woken helper joined. During the slow
 * start the kill has just come at the reserve band's edge and the first
 * ticks read low whatever the demand, so the rule is stricter: the level
 * under half the threshold and lower than at the previous tick. (Until
 * 2026-12-01 slow-start ticks were not judged at all; an LC allocating above
 * one freer's rate then emptied the list in the 3 ms before a helper came.)
 *
 * Fallback: LC order>0 allocations failed since the previous tick, and the
 * settle time has passed since the reap began (first helper) or since the
 * last woken helper took its first chunk; ticks before that only record the
 * count. (The failures right after a kill, one per LC thread, stop by
 * themselves when the LC is slow; they go on when it outruns the freers.)
 */
void lc_reap_tick(struct mmu_gather *tlb)
{
	struct lc_reap *st = &lc_reap_state;
	bool had_prev = st->prev_valid, level_wake = false;
	long prev = st->prev_level, level = 0, fails, fallbacks;
	u64 settled_from;

	if (st->woken >= st->max_helpers || smp_load_acquire(&st->wake_pending) ||
	    READ_ONCE(st->cursor) == ULONG_MAX)
		return;
	fails = atomic_long_read(&lc_high_order_alloc_fails);
	fallbacks = fails - st->prev_fails;
	st->prev_fails = fails;
	level = lc_reserve_free_level(st->zone, st->gfp_mask,
				      st->highest_zoneidx);
	st->prev_level = level;
	st->prev_valid = true;
	if (tlb->batch_limit >= tlb->batch_limit_max)
		level_wake = had_prev && level < st->threshold_pages &&
			     level <= prev;
	else
		/*
		 * Slow start: lc_oom's flushes are still small, so it frees
		 * well under its full rate, and a first tick reads low
		 * whatever the demand. Add a helper only on clear evidence
		 * that it is being outrun: the list more than half gone below
		 * the threshold and still falling since the previous tick.
		 */
		level_wake = had_prev && level < st->threshold_pages / 2 &&
			     level < prev;
	if (level_wake) {
		lc_reap_wake_next(st, level, prev, "level", fallbacks);
		return;
	}
	if (fallbacks <= 0)
		return;
	/* The last woken helper has joined (wake_pending is clear). */
	settled_from = st->woken ? READ_ONCE(st->last_join_ns) : st->start_ns;
	if (ktime_get_ns() - settled_from < st->settle_ns)
		return;
	lc_reap_wake_next(st, level, prev, "fallback", fallbacks);
}

/*
 * lc_oom, in lc_oom_reap_victim_mm() under mmap_write_lock with its fullmm
 * @tlb set up: false (no helpers allowed or configured, or the CPU list is
 * being written) and the reap runs as before; true and the caller runs
 * lc_reap_chunks().
 */
bool lc_reap_begin(struct mm_struct *mm, struct mmu_gather *tlb,
		   const struct lc_reap_args *args)
{
	struct lc_reap *st = &lc_reap_state;
	int max_helpers = READ_ONCE(sysctl_lc_reap_helpers);

	if (!max_helpers || !READ_ONCE(lc_reap_nr_cpus))
		return false;
	if (!mutex_trylock(&lc_reap_mutex))
		return false;
	if (!lc_reap_nr_cpus) {
		mutex_unlock(&lc_reap_mutex);
		return false;
	}
	spin_lock(&st->lock);
	st->gen++;
	st->mm = mm;
	st->cursor = 0;
	st->batch_max = tlb->batch_limit_max;
	atomic_set(&st->active, 0);
	st->joined = 0;
	st->woken = 0;
	st->max_helpers = min(max_helpers, LC_REAP_HELPERS_MAX);
	st->wake_pending = false;
	st->prev_valid = false;
	st->prev_fails = atomic_long_read(&lc_high_order_alloc_fails);
	st->settle_ns = (u64)READ_ONCE(sysctl_lc_reap_helper_settle_ms) *
			NSEC_PER_MSEC;
	st->start_ns = ktime_get_ns();
	st->next_cpu = -1;
	st->threshold_pages = READ_ONCE(sysctl_lc_reap_helper_threshold_kbytes) >>
			      (PAGE_SHIFT - 10);
	st->zone = args->zone;
	st->gfp_mask = args->gfp_mask;
	st->highest_zoneidx = args->highest_zoneidx;
	spin_unlock(&st->lock);
	return true;
}

/*
 * lc_oom's share of the reap and the wait for the helpers. Returns the
 * number of helpers that took a chunk. On return no helper touches @mm.
 */
unsigned int lc_reap_chunks(struct mmu_gather *tlb, struct mm_struct *mm)
{
	struct lc_reap *st = &lc_reap_state;
	unsigned long start, end;
	unsigned int joined;

	tlb->lc_reap_tick = 1;
	/* The claim that finds no chunk left closes the reap to new helpers. */
	while (lc_reap_claim(st, &start, &end)) {
		lc_reap_zap_chunk(tlb, mm, start, end);
		lc_reap_tick(tlb);
	}
	tlb->lc_reap_tick = 0;
	if (st->woken) {
		/* Free what lc_oom gathered before it waits. */
		tlb_flush_mmu(tlb);
		/* Pairs with the helpers' fully ordered decrement. */
		wait_var_event(&st->active, !atomic_read_acquire(&st->active));
	}
	joined = st->joined;
	mutex_unlock(&lc_reap_mutex);
	return joined;
}

/* A helper woken by lc_reap_wake_next(). */
static void lc_reap_helper_work(struct lc_reap_helper *slot)
{
	struct lc_reap *st = &lc_reap_state;
	unsigned long start, end, bytes;
	struct mm_struct *mm = NULL;
	struct mmu_gather tlb;
	unsigned int index;

	spin_lock(&st->lock);
	/*
	 * A stale wake (its reap is over) or no chunk left: nothing to do. A
	 * successful first claim and the count are under the lock lc_oom's
	 * last claim takes, so lc_oom then waits for this helper.
	 */
	if (READ_ONCE(slot->gen) == st->gen &&
	    lc_reap_claim_locked(st, &start, &end)) {
		index = READ_ONCE(slot->index);
		mm = st->mm;
		mmgrab(mm);
		atomic_inc(&st->active);
		st->joined++;
		WRITE_ONCE(st->last_join_ns, ktime_get_ns());
		/* Pairs with lc_reap_tick(): last_join_ns is seen with it. */
		smp_store_release(&st->wake_pending, false);
	}
	spin_unlock(&st->lock);
	if (!mm)
		return;

	oom_alloc_trace_if(true, "event=lc_reap_helper_start helper=%u\n", index);
	tlb_gather_mmu(&tlb, mm);
	tlb.batch_limit = st->batch_max;
	tlb.batch_limit_max = st->batch_max;
	do {
		lc_reap_zap_chunk(&tlb, mm, start, end);
	} while (lc_reap_claim(st, &start, &end));
	bytes = tlb.removed_bytes;
	tlb_finish_mmu(&tlb);
	/*
	 * The munlocks of its rmap removals wait in this CPU's mlock batch and
	 * its frees on this CPU's per-CPU lists: drain both, so nothing of the
	 * victim stays parked on this CPU.
	 */
	lru_add_drain();
	drain_local_pages(NULL);
	oom_alloc_trace_if(true, "event=lc_reap_helper_done helper=%u bytes=%lu\n",
			   index, bytes);
	mmdrop(mm);
	/* Fully ordered: lc_oom that sees 0 sees every unmap above. */
	if (atomic_dec_and_test(&st->active))
		wake_up_var(&st->active);
}

static int lc_reap_helper_fn(void *data)
{
	struct lc_reap_helper *slot = data;

	/* As lc_oom: its gather's batch pages come from below the watermarks. */
	current->flags |= PF_MEMALLOC;
	for (;;) {
		set_current_state(TASK_IDLE);
		/* Pairs with the xchg before the wake: no kick is missed. */
		if (xchg(&slot->kick, false)) {
			__set_current_state(TASK_RUNNING);
			lc_reap_helper_work(slot);
			continue;
		}
		if (kthread_should_stop())
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/* Under lc_reap_mutex and the CPU hotplug lock. */
static int lc_reap_helper_start(unsigned int cpu)
{
	struct lc_reap_helper *slot = per_cpu_ptr(&lc_reap_helper_slot, cpu);
	struct task_struct *task;

	task = kthread_create_on_cpu(lc_reap_helper_fn, slot, cpu,
				     "lc_reap_helper/%u");
	if (IS_ERR(task))
		return PTR_ERR(task);
	/* lc_oom's priority (sched_set_fifo()). */
	sched_set_fifo(task);
	slot->kick = false;
	slot->task = task;
	cpumask_set_cpu(cpu, &lc_reap_cpus);
	wake_up_process(task);
	return 0;
}

/* Under lc_reap_mutex: no reap is in progress, no wake can come. */
static void lc_reap_helper_stop(unsigned int cpu)
{
	struct lc_reap_helper *slot = per_cpu_ptr(&lc_reap_helper_slot, cpu);
	struct task_struct *task = slot->task;

	slot->task = NULL;
	cpumask_clear_cpu(cpu, &lc_reap_cpus);
	if (task)
		kthread_stop(task);
}

static ssize_t reap_helper_cpus_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%*pbl\n", cpumask_pr_args(&lc_reap_cpus));
}

static ssize_t reap_helper_cpus_store(struct kobject *kobj,
				      struct kobj_attribute *attr,
				      const char *buf, size_t count)
{
	cpumask_var_t new_cpus, changed;
	unsigned int cpu;
	int ret, err;

	if (!alloc_cpumask_var(&new_cpus, GFP_KERNEL))
		return -ENOMEM;
	if (!alloc_cpumask_var(&changed, GFP_KERNEL)) {
		free_cpumask_var(new_cpus);
		return -ENOMEM;
	}
	ret = cpulist_parse(buf, new_cpus);
	if (ret)
		goto out_free;

	cpus_read_lock();
	mutex_lock(&lc_reap_mutex);
	if (!cpumask_subset(new_cpus, cpu_online_mask)) {
		ret = -EINVAL;
		goto out_unlock;
	}
	cpumask_andnot(changed, &lc_reap_cpus, new_cpus);
	for_each_cpu(cpu, changed)
		lc_reap_helper_stop(cpu);
	cpumask_andnot(changed, new_cpus, &lc_reap_cpus);
	for_each_cpu(cpu, changed) {
		/* A failed start leaves that CPU without a helper; reported. */
		err = lc_reap_helper_start(cpu);
		if (err && !ret)
			ret = err;
	}
	WRITE_ONCE(lc_reap_nr_cpus, cpumask_weight(&lc_reap_cpus));
out_unlock:
	mutex_unlock(&lc_reap_mutex);
	cpus_read_unlock();
out_free:
	free_cpumask_var(changed);
	free_cpumask_var(new_cpus);
	return ret ? ret : count;
}

static struct kobj_attribute reap_helper_cpus_attr =
	__ATTR(reap_helper_cpus, 0644, reap_helper_cpus_show,
	       reap_helper_cpus_store);

static const struct ctl_table lc_reap_helpers_sysctl_table[] = {
	{
		.procname	= "lc_reap_helpers",
		.data		= &sysctl_lc_reap_helpers,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= &lc_reap_helpers_max,
	},
	{
		.procname	= "lc_reap_helper_threshold_kbytes",
		.data		= &sysctl_lc_reap_helper_threshold_kbytes,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
	},
	{
		.procname	= "lc_reap_helper_settle_ms",
		.data		= &sysctl_lc_reap_helper_settle_ms,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
	},
};

static int __init lc_reap_helpers_init(void)
{
	struct kobject *lc_reserve_kobj;

	register_sysctl_init("vm", lc_reap_helpers_sysctl_table);
	lc_reserve_kobj = kobject_create_and_add("lc_reserve", mm_kobj);
	if (!lc_reserve_kobj)
		return -ENOMEM;
	return sysfs_create_file(lc_reserve_kobj, &reap_helper_cpus_attr.attr);
}
subsys_initcall(lc_reap_helpers_init);
