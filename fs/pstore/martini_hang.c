// SPDX-License-Identifier: GPL-2.0
/*
 * MARTINI_RAWDUMP_HANG_V2
 *
 * Separate translation unit so fs/pstore/platform.c DWARF/KMI stays 100% untouched.
 * Captures all hang modes directly into rawdump (/dev/block/sda11, 20MB x 6 slots):
 *   - hang-hungtask   (from kernel/hung_task.c, 20s timeout)
 *   - hang-softlockup (from kernel/watchdog.c)
 *   - hang-rcustall   (from kernel/rcu/tree_stall.h)
 *   - hang-oops       (via register_die_notifier)
 *   - hang-pwrkey     (Power key held >= 3.0s before 8-10s PMIC force-reset)
 */
#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kdebug.h>
#include <linux/kmsg_dump.h>
#include <linux/moduleparam.h>
#include <linux/nmi.h>
#include <linux/printk.h>
#include <linux/sched/debug.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

extern int martini_rawdump_capture_kmsg(u32 reason, const char *name, bool sync_flush);

static unsigned int martini_rawdump_pwrkey_ms = 3000;
module_param(martini_rawdump_pwrkey_ms, uint, 0600);
MODULE_PARM_DESC(martini_rawdump_pwrkey_ms,
		 "Power key hold duration in ms to trigger emergency hang rawdump (0=off)");

static struct workqueue_struct *martini_hang_wq;
static DEFINE_SPINLOCK(martini_hang_pending_lock);
static char martini_hang_pending_tag[32];
static bool martini_hang_pending_tasks;
static atomic_t martini_hang_queued = ATOMIC_INIT(0);
static atomic64_t martini_hang_last_jiffies = ATOMIC64_INIT(0);
static atomic64_t martini_pwrkey_last_jiffies = ATOMIC64_INIT(0);

static void martini_rawdump_do_hang_dump(const char *tag, bool dump_tasks)
{
	pr_emerg("=== MARTINI_RAWDUMP_HANG_BEGIN tag=%s cpu=%d ===\n",
		 tag, raw_smp_processor_id());
	trigger_all_cpu_backtrace();
	if (dump_tasks) {
		show_state();
		show_all_workqueues();
	}
	pr_emerg("=== MARTINI_RAWDUMP_HANG_END tag=%s ===\n", tag);
	martini_rawdump_capture_kmsg(KMSG_DUMP_EMERG, tag, true);
}

static void martini_rawdump_hang_work_fn(struct work_struct *work)
{
	unsigned long flags;
	char tag[32];
	bool dump_tasks;

	spin_lock_irqsave(&martini_hang_pending_lock, flags);
	strscpy(tag, martini_hang_pending_tag, sizeof(tag));
	dump_tasks = martini_hang_pending_tasks;
	atomic_set(&martini_hang_queued, 0);
	spin_unlock_irqrestore(&martini_hang_pending_lock, flags);

	if (!tag[0])
		strscpy(tag, "hang-unknown", sizeof(tag));
	martini_rawdump_do_hang_dump(tag, dump_tasks);
}
static DECLARE_WORK(martini_rawdump_hang_work, martini_rawdump_hang_work_fn);

void martini_rawdump_report_hang(const char *tag, bool dump_tasks, bool sync_now);
void martini_rawdump_report_hang(const char *tag, bool dump_tasks, bool sync_now)
{
	unsigned long now = jiffies;
	bool is_pwrkey = tag && !strcmp(tag, "hang-pwrkey");
	atomic64_t *last_ptr = is_pwrkey ? &martini_pwrkey_last_jiffies :
					   &martini_hang_last_jiffies;
	unsigned long cooldown = is_pwrkey ? (5 * HZ) : (15 * HZ);
	s64 prev = atomic64_read(last_ptr);

	if (prev && time_before(now, (unsigned long)prev + cooldown))
		return;
	if (atomic64_cmpxchg(last_ptr, prev, (s64)now) != prev)
		return;

	if (sync_now && !in_atomic() && !irqs_disabled()) {
		martini_rawdump_do_hang_dump(tag ?: "hang-sync", dump_tasks);
		return;
	}

	if (atomic_cmpxchg(&martini_hang_queued, 0, 1) == 0) {
		unsigned long flags;

		spin_lock_irqsave(&martini_hang_pending_lock, flags);
		strscpy(martini_hang_pending_tag, tag ?: "hang-async",
			sizeof(martini_hang_pending_tag));
		martini_hang_pending_tasks = dump_tasks;
		spin_unlock_irqrestore(&martini_hang_pending_lock, flags);

		if (martini_hang_wq)
			queue_work(martini_hang_wq, &martini_rawdump_hang_work);
		else
			schedule_work(&martini_rawdump_hang_work);
	}
}

static int martini_rawdump_die_notify(struct notifier_block *nb,
				      unsigned long val, void *data)
{
	if (val == DIE_OOPS)
		martini_rawdump_report_hang("hang-oops", false, false);
	return NOTIFY_DONE;
}

static struct notifier_block martini_rawdump_die_nb = {
	.notifier_call = martini_rawdump_die_notify,
	.priority = INT_MAX,
};

static void martini_pwrkey_timer_fn(struct timer_list *t)
{
	pr_emerg("MARTINI_RAWDUMP: power key held >= %ums, capturing all stacks to rawdump\n",
		 martini_rawdump_pwrkey_ms);
	martini_rawdump_report_hang("hang-pwrkey", true, false);
}
static DEFINE_TIMER(martini_pwrkey_timer, martini_pwrkey_timer_fn);

static void martini_pwrkey_event(struct input_handle *handle,
				 unsigned int type, unsigned int code, int value)
{
	if (type != EV_KEY || code != KEY_POWER)
		return;
	if (!martini_rawdump_pwrkey_ms)
		return;
	if (value)
		mod_timer(&martini_pwrkey_timer,
			  jiffies + msecs_to_jiffies(martini_rawdump_pwrkey_ms));
	else
		timer_delete(&martini_pwrkey_timer);
}

static int martini_pwrkey_connect(struct input_handler *handler,
				  struct input_dev *dev,
				  const struct input_device_id *id)
{
	struct input_handle *handle;
	int err;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "martini_rawdump_pwrkey";

	err = input_register_handle(handle);
	if (err)
		goto err_free;

	err = input_open_device(handle);
	if (err)
		goto err_unreg;

	return 0;

err_unreg:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return err;
}

static void martini_pwrkey_disconnect(struct input_handle *handle)
{
	timer_delete(&martini_pwrkey_timer);
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id martini_pwrkey_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { [BIT_WORD(EV_KEY)] = BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_POWER)] = BIT_MASK(KEY_POWER) },
	},
	{ },
};

static struct input_handler martini_pwrkey_handler = {
	.event = martini_pwrkey_event,
	.connect = martini_pwrkey_connect,
	.disconnect = martini_pwrkey_disconnect,
	.name = "martini_rawdump_pwrkey",
	.id_table = martini_pwrkey_ids,
};

static int __init martini_rawdump_hang_init(void)
{
	int err;

	martini_hang_wq = alloc_workqueue("martini_rawdump_hang",
					  WQ_UNBOUND | WQ_HIGHPRI | WQ_MEM_RECLAIM, 1);
	register_die_notifier(&martini_rawdump_die_nb);
	err = input_register_handler(&martini_pwrkey_handler);
	if (err)
		pr_warn("MARTINI_RAWDUMP: pwrkey handler register failed rc=%d\n", err);
	return 0;
}
late_initcall(martini_rawdump_hang_init);
