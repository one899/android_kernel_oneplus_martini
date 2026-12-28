// SPDX-License-Identifier: GPL-2.0-only
/*
 * Persistent Storage - platform driver interface parts.
 *
 * Copyright (C) 2007-2008 Google, Inc.
 * Copyright (C) 2010 Intel Corporation <tony.luck@intel.com>
 */

#define pr_fmt(fmt) "pstore: " fmt

#include <linux/atomic.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kmsg_dump.h>
#include <linux/console.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pstore.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/jiffies.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/reboot.h>
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/file.h>
#include <linux/timekeeping.h>
#include <linux/delay.h>
#include <linux/zlib.h>

#include "internal.h"

/*
 * We defer making "oops" entries appear in pstore - see
 * whether the system is actually still running well enough
 * to let someone see the entry
 */
static int pstore_update_ms = -1;
module_param_named(update_ms, pstore_update_ms, int, 0600);
MODULE_PARM_DESC(update_ms, "milliseconds before pstore updates its content "
		 "(default is -1, which means runtime updates are disabled; "
		 "enabling this option may not be safe; it may lead to further "
		 "corruption on Oopses)");

/* Names should be in the same order as the enum pstore_type_id */
static const char * const pstore_type_names[] = {
	"dmesg",
	"mce",
	"console",
	"ftrace",
	"rtas",
	"powerpc-ofw",
	"powerpc-common",
	"pmsg",
	"powerpc-opal",
};

static int pstore_new_entry;

static void pstore_timefunc(struct timer_list *);
static DEFINE_TIMER(pstore_timer, pstore_timefunc);

static void pstore_dowork(struct work_struct *);
static DECLARE_WORK(pstore_work, pstore_dowork);

/*
 * psinfo_lock protects "psinfo" during calls to
 * pstore_register(), pstore_unregister(), and
 * the filesystem mount/unmount routines.
 */
static DEFINE_MUTEX(psinfo_lock);
struct pstore_info *psinfo;

static char *backend;
module_param(backend, charp, 0444);
MODULE_PARM_DESC(backend, "specific backend to use");

/*
 * pstore no longer implements compression via the crypto API, and only
 * supports zlib deflate compression implemented using the zlib library
 * interface. This removes additional complexity which is hard to justify for a
 * diagnostic facility that has to operate in conditions where the system may
 * have become unstable. Zlib deflate is comparatively small in terms of code
 * size, and compresses ASCII text comparatively well. In terms of compression
 * speed, deflate is not the best performer but for recording the log output on
 * a kernel panic, this is not considered critical.
 *
 * The only remaining arguments supported by the compress= module parameter are
 * 'deflate' and 'none'. To retain compatibility with existing installations,
 * all other values are logged and replaced with 'deflate'.
 */
static char *compress = "deflate";
module_param(compress, charp, 0444);
MODULE_PARM_DESC(compress, "compression to use");

/* How much of the kernel log to snapshot */
unsigned int kmsg_bytes = CONFIG_PSTORE_DEFAULT_KMSG_BYTES;
module_param(kmsg_bytes, uint, 0444);
MODULE_PARM_DESC(kmsg_bytes, "amount of kernel log to snapshot (in bytes)");

static void *compress_workspace;

/*
 * Compression is only used for dmesg output, which consists of low-entropy
 * ASCII text, and so we can assume worst-case 60%.
 */
#define DMESG_COMP_PERCENT	60

static char *big_oops_buf;
static size_t max_compressed_size;

void pstore_set_kmsg_bytes(unsigned int bytes)
{
	WRITE_ONCE(kmsg_bytes, bytes);
}

/* Tag each group of saved records with a sequence number */
static int	oopscount;

const char *pstore_type_to_name(enum pstore_type_id type)
{
	BUILD_BUG_ON(ARRAY_SIZE(pstore_type_names) != PSTORE_TYPE_MAX);

	if (WARN_ON_ONCE(type >= PSTORE_TYPE_MAX))
		return "unknown";

	return pstore_type_names[type];
}
EXPORT_SYMBOL_GPL(pstore_type_to_name);

enum pstore_type_id pstore_name_to_type(const char *name)
{
	int i;

	for (i = 0; i < PSTORE_TYPE_MAX; i++) {
		if (!strcmp(pstore_type_names[i], name))
			return i;
	}

	return PSTORE_TYPE_MAX;
}
EXPORT_SYMBOL_GPL(pstore_name_to_type);

static void pstore_timer_kick(void)
{
	if (pstore_update_ms < 0)
		return;

	mod_timer(&pstore_timer, jiffies + msecs_to_jiffies(pstore_update_ms));
}

static bool pstore_cannot_block_path(enum kmsg_dump_reason reason)
{
	/*
	 * In case of NMI path, pstore shouldn't be blocked
	 * regardless of reason.
	 */
	if (in_nmi())
		return true;

	switch (reason) {
	/* In panic case, other cpus are stopped by smp_send_stop(). */
	case KMSG_DUMP_PANIC:
	/*
	 * Emergency restart shouldn't be blocked by spinning on
	 * pstore_info::buf_lock.
	 */
	case KMSG_DUMP_EMERG:
		return true;
	default:
		return false;
	}
}

static int pstore_compress(const void *in, void *out,
			   unsigned int inlen, unsigned int outlen)
{
	struct z_stream_s zstream = {
		.next_in	= in,
		.avail_in	= inlen,
		.next_out	= out,
		.avail_out	= outlen,
		.workspace	= compress_workspace,
	};
	int ret;

	if (!IS_ENABLED(CONFIG_PSTORE_COMPRESS))
		return -EINVAL;

	ret = zlib_deflateInit2(&zstream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
				-MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY);
	if (ret != Z_OK)
		return -EINVAL;

	ret = zlib_deflate(&zstream, Z_FINISH);
	if (ret != Z_STREAM_END)
		return -EINVAL;

	ret = zlib_deflateEnd(&zstream);
	if (ret != Z_OK)
		pr_warn_once("zlib_deflateEnd() failed: %d\n", ret);

	return zstream.total_out;
}

static void allocate_buf_for_compression(void)
{
	size_t compressed_size;
	char *buf;

	/* Skip if not built-in or compression disabled. */
	if (!IS_ENABLED(CONFIG_PSTORE_COMPRESS) || !compress ||
	    !strcmp(compress, "none")) {
		compress = NULL;
		return;
	}

	if (strcmp(compress, "deflate")) {
		pr_err("Unsupported compression '%s', falling back to deflate\n",
		       compress);
		compress = "deflate";
	}

	/*
	 * The compression buffer only needs to be as large as the maximum
	 * uncompressed record size, since any record that would be expanded by
	 * compression is just stored uncompressed.
	 */
	compressed_size = (psinfo->bufsize * 100) / DMESG_COMP_PERCENT;
	buf = kvzalloc(compressed_size, GFP_KERNEL);
	if (!buf) {
		pr_err("Failed %zu byte compression buffer allocation for: %s\n",
		       psinfo->bufsize, compress);
		return;
	}

	compress_workspace =
		vmalloc(zlib_deflate_workspacesize(MAX_WBITS, DEF_MEM_LEVEL));
	if (!compress_workspace) {
		pr_err("Failed to allocate zlib deflate workspace\n");
		kvfree(buf);
		return;
	}

	/* A non-NULL big_oops_buf indicates compression is available. */
	big_oops_buf = buf;
	max_compressed_size = compressed_size;

	pr_info("Using crash dump compression: %s\n", compress);
}

static void free_buf_for_compression(void)
{
	if (IS_ENABLED(CONFIG_PSTORE_COMPRESS) && compress_workspace) {
		vfree(compress_workspace);
		compress_workspace = NULL;
	}

	kvfree(big_oops_buf);
	big_oops_buf = NULL;
	max_compressed_size = 0;
}

void pstore_record_init(struct pstore_record *record,
			struct pstore_info *psinfo)
{
	memset(record, 0, sizeof(*record));

	record->psi = psinfo;

	/* Report zeroed timestamp if called before timekeeping has resumed. */
	record->time = ns_to_timespec64(ktime_get_real_fast_ns());
}

/*
 * callback from kmsg_dump. Save as much as we can (up to kmsg_bytes) from the
 * end of the buffer.
 */
static void pstore_dump(struct kmsg_dumper *dumper,
			struct kmsg_dump_detail *detail)
{
	struct kmsg_dump_iter iter;
	unsigned int	remaining = READ_ONCE(kmsg_bytes);
	unsigned long	total = 0;
	const char	*why;
	unsigned int	part = 1;
	unsigned long	flags = 0;
	int		saved_ret = 0;
	int		ret;

	why = kmsg_dump_reason_str(detail->reason);

	if (pstore_cannot_block_path(detail->reason)) {
		if (!raw_spin_trylock_irqsave(&psinfo->buf_lock, flags)) {
			pr_err("dump skipped in %s path because of concurrent dump\n",
					in_nmi() ? "NMI" : why);
			return;
		}
	} else {
		raw_spin_lock_irqsave(&psinfo->buf_lock, flags);
	}

	kmsg_dump_rewind(&iter);

	oopscount++;
	while (total < remaining) {
		char *dst;
		size_t dst_size;
		int header_size;
		int zipped_len = -1;
		size_t dump_size;
		struct pstore_record record;

		pstore_record_init(&record, psinfo);
		record.type = PSTORE_TYPE_DMESG;
		record.count = oopscount;
		record.reason = detail->reason;
		record.part = part;
		record.buf = psinfo->buf;

		dst = big_oops_buf ?: psinfo->buf;
		dst_size = max_compressed_size ?: psinfo->bufsize;

		/* Write dump header. */
		header_size = snprintf(dst, dst_size, "%s#%d Part%u\n", why,
				 oopscount, part);
		dst_size -= header_size;

		/* Write dump contents. */
		if (!kmsg_dump_get_buffer(&iter, true, dst + header_size,
					  dst_size, &dump_size))
			break;

		if (big_oops_buf) {
			zipped_len = pstore_compress(dst, psinfo->buf,
						header_size + dump_size,
						psinfo->bufsize);

			if (zipped_len > 0) {
				record.compressed = true;
				record.size = zipped_len;
			} else {
				/*
				 * Compression failed, so the buffer is most
				 * likely filled with binary data that does not
				 * compress as well as ASCII text. Copy as much
				 * of the uncompressed data as possible into
				 * the pstore record, and discard the rest.
				 */
				record.size = psinfo->bufsize;
				memcpy(psinfo->buf, dst, psinfo->bufsize);
			}
		} else {
			record.size = header_size + dump_size;
		}

		ret = psinfo->write(&record);
		if (ret == 0 && detail->reason == KMSG_DUMP_OOPS) {
			pstore_new_entry = 1;
			pstore_timer_kick();
		} else {
			/* Preserve only the first non-zero returned value. */
			if (!saved_ret)
				saved_ret = ret;
		}

		total += record.size;
		part++;
	}
	raw_spin_unlock_irqrestore(&psinfo->buf_lock, flags);

	if (saved_ret) {
		pr_err_once("backend (%s) writing error (%d)\n", psinfo->name,
			    saved_ret);
	}
}

static struct kmsg_dumper pstore_dumper = {
	.dump = pstore_dump,
};

/*
 * Register with kmsg_dump to save last part of console log on panic.
 */
static void pstore_register_kmsg(void)
{
	kmsg_dump_register(&pstore_dumper);
}

static void pstore_unregister_kmsg(void)
{
	kmsg_dump_unregister(&pstore_dumper);
}

#ifdef CONFIG_PSTORE_CONSOLE
static void pstore_console_write(struct console *con, const char *s, unsigned c)
{
	struct pstore_record record;

	if (!c)
		return;

	pstore_record_init(&record, psinfo);
	record.type = PSTORE_TYPE_CONSOLE;

	record.buf = (char *)s;
	record.size = c;
	psinfo->write(&record);
}

static struct console pstore_console = {
	.write	= pstore_console_write,
	.index	= -1,
};

static void pstore_register_console(void)
{
	/* Show which backend is going to get console writes. */
	strscpy(pstore_console.name, psinfo->name,
		sizeof(pstore_console.name));
	/*
	 * Always initialize flags here since prior unregister_console()
	 * calls may have changed settings (specifically CON_ENABLED).
	 */
	pstore_console.flags = CON_PRINTBUFFER | CON_ENABLED | CON_ANYTIME;
	register_console(&pstore_console);
}

static void pstore_unregister_console(void)
{
	unregister_console(&pstore_console);
}
#else
static void pstore_register_console(void) {}
static void pstore_unregister_console(void) {}
#endif

static int pstore_write_user_compat(struct pstore_record *record,
				    const char __user *buf)
{
	int ret = 0;

	if (record->buf)
		return -EINVAL;

	record->buf = vmemdup_user(buf, record->size);
	if (IS_ERR(record->buf)) {
		ret = PTR_ERR(record->buf);
		goto out;
	}

	ret = record->psi->write(record);

	kvfree(record->buf);
out:
	record->buf = NULL;

	return unlikely(ret < 0) ? ret : record->size;
}

/*
 * platform specific persistent storage driver registers with
 * us here. If pstore is already mounted, call the platform
 * read function right away to populate the file system. If not
 * then the pstore mount code will call us later to fill out
 * the file system.
 */
int pstore_register(struct pstore_info *psi)
{
	char *new_backend;

	if (backend && strcmp(backend, psi->name)) {
		pr_warn("backend '%s' already in use: ignoring '%s'\n",
			backend, psi->name);
		return -EBUSY;
	}

	/* Sanity check flags. */
	if (!psi->flags) {
		pr_warn("backend '%s' must support at least one frontend\n",
			psi->name);
		return -EINVAL;
	}

	/* Check for required functions. */
	if (!psi->read || !psi->write) {
		pr_warn("backend '%s' must implement read() and write()\n",
			psi->name);
		return -EINVAL;
	}

	new_backend = kstrdup(psi->name, GFP_KERNEL);
	if (!new_backend)
		return -ENOMEM;

	mutex_lock(&psinfo_lock);
	if (psinfo) {
		pr_warn("backend '%s' already loaded: ignoring '%s'\n",
			psinfo->name, psi->name);
		mutex_unlock(&psinfo_lock);
		kfree(new_backend);
		return -EBUSY;
	}

	if (!psi->write_user)
		psi->write_user = pstore_write_user_compat;
	psinfo = psi;
	mutex_init(&psinfo->read_mutex);
	raw_spin_lock_init(&psinfo->buf_lock);

	if (psi->flags & PSTORE_FLAGS_DMESG)
		allocate_buf_for_compression();

	pstore_get_records(0);

	if (psi->flags & PSTORE_FLAGS_DMESG) {
		pstore_dumper.max_reason = psinfo->max_reason;
		pstore_register_kmsg();
	}
	if (psi->flags & PSTORE_FLAGS_CONSOLE)
		pstore_register_console();
	if (psi->flags & PSTORE_FLAGS_FTRACE)
		pstore_register_ftrace();
	if (psi->flags & PSTORE_FLAGS_PMSG)
		pstore_register_pmsg();

	/* Start watching for new records, if desired. */
	pstore_timer_kick();

	/*
	 * Update the module parameter backend, so it is visible
	 * through /sys/module/pstore/parameters/backend
	 */
	backend = new_backend;

	pr_info("Registered %s as persistent store backend\n", psi->name);

	mutex_unlock(&psinfo_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(pstore_register);

void pstore_unregister(struct pstore_info *psi)
{
	/* It's okay to unregister nothing. */
	if (!psi)
		return;

	mutex_lock(&psinfo_lock);

	/* Only one backend can be registered at a time. */
	if (WARN_ON(psi != psinfo)) {
		mutex_unlock(&psinfo_lock);
		return;
	}

	/* Unregister all callbacks. */
	if (psi->flags & PSTORE_FLAGS_PMSG)
		pstore_unregister_pmsg();
	if (psi->flags & PSTORE_FLAGS_FTRACE)
		pstore_unregister_ftrace();
	if (psi->flags & PSTORE_FLAGS_CONSOLE)
		pstore_unregister_console();
	if (psi->flags & PSTORE_FLAGS_DMESG)
		pstore_unregister_kmsg();

	/* Stop timer and make sure all work has finished. */
	timer_delete_sync(&pstore_timer);
	flush_work(&pstore_work);

	/* Remove all backend records from filesystem tree. */
	pstore_put_backend_records(psi);

	free_buf_for_compression();

	psinfo = NULL;
	kfree(backend);
	backend = NULL;

	pr_info("Unregistered %s as persistent store backend\n", psi->name);
	mutex_unlock(&psinfo_lock);
}
EXPORT_SYMBOL_GPL(pstore_unregister);

static void decompress_record(struct pstore_record *record,
			      struct z_stream_s *zstream)
{
	int ret;
	int unzipped_len;
	char *unzipped, *workspace;
	size_t max_uncompressed_size;

	if (!IS_ENABLED(CONFIG_PSTORE_COMPRESS) || !record->compressed)
		return;

	/* Only PSTORE_TYPE_DMESG support compression. */
	if (record->type != PSTORE_TYPE_DMESG) {
		pr_warn("ignored compressed record type %d\n", record->type);
		return;
	}

	/* Missing compression buffer means compression was not initialized. */
	if (!zstream->workspace) {
		pr_warn("no decompression method initialized!\n");
		return;
	}

	ret = zlib_inflateReset(zstream);
	if (ret != Z_OK) {
		pr_err("zlib_inflateReset() failed, ret = %d!\n", ret);
		return;
	}

	/* Allocate enough space to hold max decompression and ECC. */
	max_uncompressed_size = 3 * psinfo->bufsize;
	workspace = kvzalloc(max_uncompressed_size + record->ecc_notice_size,
			     GFP_KERNEL);
	if (!workspace)
		return;

	zstream->next_in	= record->buf;
	zstream->avail_in	= record->size;
	zstream->next_out	= workspace;
	zstream->avail_out	= max_uncompressed_size;

	ret = zlib_inflate(zstream, Z_FINISH);
	if (ret != Z_STREAM_END) {
		pr_err_ratelimited("zlib_inflate() failed, ret = %d!\n", ret);
		kvfree(workspace);
		return;
	}

	unzipped_len = zstream->total_out;

	/* Append ECC notice to decompressed buffer. */
	memcpy(workspace + unzipped_len, record->buf + record->size,
	       record->ecc_notice_size);

	/* Copy decompressed contents into an minimum-sized allocation. */
	unzipped = kvmemdup(workspace, unzipped_len + record->ecc_notice_size,
			    GFP_KERNEL);
	kvfree(workspace);
	if (!unzipped)
		return;

	/* Swap out compressed contents with decompressed contents. */
	kvfree(record->buf);
	record->buf = unzipped;
	record->size = unzipped_len;
	record->compressed = false;
}

/*
 * Read all the records from one persistent store backend. Create
 * files in our filesystem.  Don't warn about -EEXIST errors
 * when we are re-scanning the backing store looking to add new
 * error records.
 */
/*
 * MARTINI_RAWDUMP_PLATFORM_V2
 *
 * 20 MB per slot (6 slots = 120 MB inside 128 MB rawdump /dev/block/sda11).
 * Includes kept identical to V1 so vmlinux.symvers / KMI stays 100% unchanged.
 * All-mode hang triggers live in fs/pstore/martini_hang.c.
 */
#include <linux/blkdev.h>
#include <linux/crc32.h>
#include <linux/file.h>
#include <linux/reboot.h>
#include <linux/timekeeping.h>
#include <linux/delay.h>

#define MARTINI_RAWDUMP_MAGIC "MRTNRD02"
#define MARTINI_RAWDUMP_VERSION 2
#define MARTINI_RAWDUMP_BASE 0x10000ULL
#define MARTINI_RAWDUMP_SLOT_SIZE (20ULL * 1024 * 1024)
#define MARTINI_RAWDUMP_SLOT_COUNT 6
#define MARTINI_RAWDUMP_PARTITION_SIZE (128ULL * 1024 * 1024)
#define MARTINI_RAWDUMP_HEADER_SIZE 144
#define MARTINI_RAWDUMP_MAX_PAYLOAD \
	(MARTINI_RAWDUMP_SLOT_SIZE - MARTINI_RAWDUMP_HEADER_SIZE)
#define MARTINI_RAWDUMP_SNAPSHOT_SIZE MARTINI_RAWDUMP_MAX_PAYLOAD
#define MARTINI_RAWDUMP_MAX_QUEUE 4
#define MARTINI_RAWDUMP_FLAG_COMPRESSED BIT(0)
#define MARTINI_RAWDUMP_FLAG_ECC_NOTICE BIT(1)

struct martini_rawdump_header {
	char magic[8];
	__le32 version;
	__le32 header_size;
	__le64 sequence;
	__le64 timestamp_seconds;
	__le64 pstore_id;
	__le32 pstore_type;
	__le32 pstore_reason;
	__le64 payload_size;
	__le64 payload_offset;
	__le32 payload_crc32;
	__le32 flags;
	char name[32];
	char reserved[40];
} __packed;

struct martini_rawdump_snapshot {
	struct list_head list;
	time64_t timestamp_seconds;
	u64 pstore_id;
	u32 pstore_type;
	u32 pstore_reason;
	u32 flags;
	u32 crc32;
	size_t size;
	char name[32];
	u8 data[];
};

static DEFINE_MUTEX(martini_rawdump_queue_lock);
static DEFINE_MUTEX(martini_rawdump_io_lock);
static LIST_HEAD(martini_rawdump_queue);
static unsigned int martini_rawdump_queue_count;
static unsigned int martini_rawdump_attempts;
static int martini_rawdump_holder;
static dev_t martini_rawdump_dev;
static bool martini_rawdump_no_retry;
static bool martini_rawdump_on_reboot = true;
module_param(martini_rawdump_on_reboot, bool, 0600);
MODULE_PARM_DESC(martini_rawdump_on_reboot,
		 "Export a tail kmsg snapshot to rawdump on clean reboot/poweroff");

static void martini_rawdump_export_work(struct work_struct *work);
static DECLARE_DELAYED_WORK(martini_rawdump_work, martini_rawdump_export_work);

static void martini_rawdump_free_snapshot(
		struct martini_rawdump_snapshot *snapshot)
{
	if (snapshot)
		kvfree(snapshot);
}

static bool martini_rawdump_queue_has_records(void)
{
	bool has_records;

	guard(mutex)(&martini_rawdump_queue_lock);
	has_records = !list_empty(&martini_rawdump_queue);
	return has_records;
}

static struct martini_rawdump_snapshot *martini_rawdump_pop_snapshot(void)
{
	struct martini_rawdump_snapshot *snapshot = NULL;

	scoped_guard(mutex, &martini_rawdump_queue_lock) {
		if (!list_empty(&martini_rawdump_queue)) {
			snapshot = list_first_entry(&martini_rawdump_queue,
						    struct martini_rawdump_snapshot, list);
			list_del_init(&snapshot->list);
			martini_rawdump_queue_count--;
		}
	}

	return snapshot;
}

static void martini_rawdump_requeue_snapshot(
		struct martini_rawdump_snapshot *snapshot)
{
	if (!snapshot)
		return;

	scoped_guard(mutex, &martini_rawdump_queue_lock) {
		list_add(&snapshot->list, &martini_rawdump_queue);
		martini_rawdump_queue_count++;
	}
}

static void martini_rawdump_enqueue_snapshot(
		struct martini_rawdump_snapshot *snapshot)
{
	scoped_guard(mutex, &martini_rawdump_queue_lock) {
		if (martini_rawdump_queue_count >= MARTINI_RAWDUMP_MAX_QUEUE) {
			struct martini_rawdump_snapshot *oldest;

			oldest = list_first_entry(&martini_rawdump_queue,
						  struct martini_rawdump_snapshot, list);
			list_del(&oldest->list);
			martini_rawdump_queue_count--;
			martini_rawdump_free_snapshot(oldest);
		}
		list_add_tail(&snapshot->list, &martini_rawdump_queue);
		martini_rawdump_queue_count++;
	}
}

/* Called by pstore_get_backend_records() while psi->read_mutex is held. */
static void martini_rawdump_queue_record(const struct pstore_record *record)
{
	struct martini_rawdump_snapshot *snapshot;
	size_t total_size, copy_size, offset;

	if (!record->buf ||
	    (record->type != PSTORE_TYPE_DMESG &&
	     record->type != PSTORE_TYPE_CONSOLE &&
	     record->type != PSTORE_TYPE_PMSG))
		return;
	if (record->size > SIZE_MAX - record->ecc_notice_size)
		return;
	total_size = record->size + record->ecc_notice_size;
	if (!total_size)
		return;

	copy_size = min_t(size_t, total_size, MARTINI_RAWDUMP_MAX_PAYLOAD);
	offset = total_size - copy_size;
	snapshot = kvzalloc(struct_size(snapshot, data, copy_size), GFP_KERNEL);
	if (!snapshot)
		return;
	INIT_LIST_HEAD(&snapshot->list);
	snapshot->timestamp_seconds = record->time.tv_sec;
	snapshot->pstore_id = record->id;
	snapshot->pstore_type = record->type;
	snapshot->pstore_reason = record->reason;
	snapshot->flags = (record->compressed ? MARTINI_RAWDUMP_FLAG_COMPRESSED : 0) |
		(record->ecc_notice_size ? MARTINI_RAWDUMP_FLAG_ECC_NOTICE : 0);
	snapshot->size = copy_size;
	strscpy(snapshot->name, record->psi && record->psi->name ?
		record->psi->name : "ramoops", sizeof(snapshot->name));
	memcpy(snapshot->data, (const u8 *)record->buf + offset, copy_size);
	snapshot->crc32 = crc32_le(~0U, snapshot->data, copy_size) ^ ~0U;
	pr_info("MARTINI_RAWDUMP: queued type=%u id=%llu reason=%u name=%s size=%zu crc=%#x\n",
		snapshot->pstore_type, snapshot->pstore_id,
		snapshot->pstore_reason, snapshot->name,
		snapshot->size, snapshot->crc32);

	martini_rawdump_enqueue_snapshot(snapshot);
	schedule_delayed_work(&martini_rawdump_work, 30 * HZ);
}

static struct file *martini_rawdump_open(void)
{
	struct file *file = ERR_PTR(-ENODEV);
	blk_mode_t mode = BLK_OPEN_READ | BLK_OPEN_WRITE |
		BLK_OPEN_RESTRICT_WRITES;

	if (martini_rawdump_dev)
		file = bdev_file_open_by_dev(martini_rawdump_dev, mode,
					     &martini_rawdump_holder, NULL);
	if (IS_ERR(file))
		file = bdev_file_open_by_path("/dev/block/by-name/rawdump", mode,
					      &martini_rawdump_holder, NULL);
	if (IS_ERR(file))
		file = bdev_file_open_by_path("/dev/block/sda11", mode,
					      &martini_rawdump_holder, NULL);
	if (IS_ERR(file))
		return file;

	if (bdev_nr_bytes(file_bdev(file)) != MARTINI_RAWDUMP_PARTITION_SIZE) {
		pr_err("MARTINI_RAWDUMP: unexpected partition size %lld\n",
		       bdev_nr_bytes(file_bdev(file)));
		fput(file);
		return ERR_PTR(-EINVAL);
	}
	if (!file_bdev(file)->bd_meta_info ||
	    strcmp((const char *)file_bdev(file)->bd_meta_info->volname, "rawdump")) {
		pr_err("MARTINI_RAWDUMP: unexpected partition label %s\n",
		       file_bdev(file)->bd_meta_info ?
		       (const char *)file_bdev(file)->bd_meta_info->volname :
		       "(none)");
		fput(file);
		return ERR_PTR(-EINVAL);
	}
	martini_rawdump_dev = file_bdev(file)->bd_dev;
	return file;
}

static bool martini_rawdump_header_valid(
		const struct martini_rawdump_header *header)
{
	u64 payload_size = le64_to_cpu(header->payload_size);
	u64 payload_offset = le64_to_cpu(header->payload_offset);

	if (memcmp(header->magic, MARTINI_RAWDUMP_MAGIC, 8))
		return false;
	if (le32_to_cpu(header->version) != MARTINI_RAWDUMP_VERSION ||
	    le32_to_cpu(header->header_size) != MARTINI_RAWDUMP_HEADER_SIZE)
		return false;
	if (payload_offset != MARTINI_RAWDUMP_HEADER_SIZE ||
	    payload_size > MARTINI_RAWDUMP_MAX_PAYLOAD ||
	    payload_offset + payload_size > MARTINI_RAWDUMP_SLOT_SIZE)
		return false;
	return true;
}

static int martini_rawdump_payload_crc(struct file *file, unsigned int slot,
				       const struct martini_rawdump_header *header)
{
	u8 *buffer;
	loff_t pos;
	u64 remaining;
	u32 crc = ~0U;
	int ret = 0;

	buffer = kmalloc(64 * 1024, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	pos = MARTINI_RAWDUMP_BASE + (u64)slot * MARTINI_RAWDUMP_SLOT_SIZE +
		le64_to_cpu(header->payload_offset);
	remaining = le64_to_cpu(header->payload_size);
	while (remaining) {
		size_t want = min_t(u64, remaining, 64 * 1024);
		ssize_t got = kernel_read(file, buffer, want, &pos);

		if (got != want) {
			ret = got < 0 ? (int)got : -EIO;
			goto out;
		}
		crc = crc32_le(crc, buffer, got);
		remaining -= got;
	}
	if ((crc ^ ~0U) != le32_to_cpu(header->payload_crc32))
		ret = -EBADMSG;
out:
	kfree(buffer);
	return ret;
}

static bool martini_rawdump_record_exists(struct file *file,
					  const struct martini_rawdump_snapshot *snapshot)
{
	struct martini_rawdump_header header;
	unsigned int slot;

	for (slot = 0; slot < MARTINI_RAWDUMP_SLOT_COUNT; slot++) {
		loff_t pos = MARTINI_RAWDUMP_BASE +
			(u64)slot * MARTINI_RAWDUMP_SLOT_SIZE;
		ssize_t got = kernel_read(file, &header, sizeof(header), &pos);

		if (got != sizeof(header) || !martini_rawdump_header_valid(&header))
			continue;
		if (le64_to_cpu(header.pstore_id) != snapshot->pstore_id ||
		    le32_to_cpu(header.pstore_type) != snapshot->pstore_type ||
		    le64_to_cpu(header.payload_size) != snapshot->size ||
		    le32_to_cpu(header.payload_crc32) != snapshot->crc32)
			continue;
		if (strncmp(header.name, snapshot->name, sizeof(header.name)))
			continue;
		if (martini_rawdump_payload_crc(file, slot, &header))
			continue;
		return true;
	}
	return false;
}

static u64 martini_rawdump_find_next_slot(struct file *file,
					  unsigned int *slot_out)
{
	struct martini_rawdump_header header;
	u64 highest = 0;
	unsigned int next = 0;
	unsigned int slot;
	bool found = false;

	for (slot = 0; slot < MARTINI_RAWDUMP_SLOT_COUNT; slot++) {
		loff_t pos = MARTINI_RAWDUMP_BASE +
			(u64)slot * MARTINI_RAWDUMP_SLOT_SIZE;
		ssize_t got = kernel_read(file, &header, sizeof(header), &pos);

		if (got != sizeof(header) || !martini_rawdump_header_valid(&header))
			continue;
		if (martini_rawdump_payload_crc(file, slot, &header))
			continue;
		if (!found || le64_to_cpu(header.sequence) >= highest) {
			highest = le64_to_cpu(header.sequence);
			next = (slot + 1) % MARTINI_RAWDUMP_SLOT_COUNT;
			found = true;
		}
	}
	*slot_out = next;
	return found ? highest + 1 : 1;
}

static int martini_rawdump_write_snapshot(struct file *file,
					  const struct martini_rawdump_snapshot *snapshot,
					  u64 sequence, unsigned int slot)
{
	struct martini_rawdump_header header;
	loff_t payload_pos, header_pos;
	ssize_t written;
	int ret;

	if (!snapshot->size || snapshot->size > MARTINI_RAWDUMP_MAX_PAYLOAD ||
	    slot >= MARTINI_RAWDUMP_SLOT_COUNT)
		return -EINVAL;

	payload_pos = MARTINI_RAWDUMP_BASE +
		(u64)slot * MARTINI_RAWDUMP_SLOT_SIZE + MARTINI_RAWDUMP_HEADER_SIZE;
	written = kernel_write(file, snapshot->data, snapshot->size, &payload_pos);
	if (written != snapshot->size)
		return written < 0 ? (int)written : -EIO;
	ret = vfs_fsync(file, 1);
	if (ret)
		return ret;

	memset(&header, 0, sizeof(header));
	memcpy(header.magic, MARTINI_RAWDUMP_MAGIC, 8);
	header.version = cpu_to_le32(MARTINI_RAWDUMP_VERSION);
	header.header_size = cpu_to_le32(MARTINI_RAWDUMP_HEADER_SIZE);
	header.sequence = cpu_to_le64(sequence);
	header.timestamp_seconds = cpu_to_le64(snapshot->timestamp_seconds ?: ktime_get_real_seconds());
	header.pstore_id = cpu_to_le64(snapshot->pstore_id);
	header.pstore_type = cpu_to_le32(snapshot->pstore_type);
	header.pstore_reason = cpu_to_le32(snapshot->pstore_reason);
	header.payload_size = cpu_to_le64(snapshot->size);
	header.payload_offset = cpu_to_le64(MARTINI_RAWDUMP_HEADER_SIZE);
	header.payload_crc32 = cpu_to_le32(snapshot->crc32);
	header.flags = cpu_to_le32(snapshot->flags);
	strscpy(header.name, snapshot->name, sizeof(header.name));

	/* Commit the header last. Partial payloads are ignored after reboot. */
	header_pos = MARTINI_RAWDUMP_BASE + (u64)slot * MARTINI_RAWDUMP_SLOT_SIZE;
	written = kernel_write(file, &header, sizeof(header), &header_pos);
	if (written != sizeof(header))
		return written < 0 ? (int)written : -EIO;
	return vfs_fsync(file, 1);
}

static int martini_rawdump_drain_queue(bool allow_retry)
{
	struct file *file;
	struct martini_rawdump_snapshot *snapshot;
	unsigned int slot;
	u64 sequence;
	int ret = 0;

	guard(mutex)(&martini_rawdump_io_lock);
	if (!martini_rawdump_queue_has_records())
		return 0;
	file = martini_rawdump_open();
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		pr_info("MARTINI_RAWDUMP: block open failed rc=%d\n", ret);
		if (allow_retry && ++martini_rawdump_attempts < 24)
			schedule_delayed_work(&martini_rawdump_work, 10 * HZ);
		return ret;
	}
	martini_rawdump_attempts = 0;
	sequence = martini_rawdump_find_next_slot(file, &slot);

	while ((snapshot = martini_rawdump_pop_snapshot())) {
		if (martini_rawdump_record_exists(file, snapshot)) {
			pr_info("MARTINI_RAWDUMP: duplicate id=%llu type=%u name=%s crc=%#x skipped\n",
				snapshot->pstore_id, snapshot->pstore_type,
				snapshot->name, snapshot->crc32);
			martini_rawdump_free_snapshot(snapshot);
			continue;
		}
		ret = martini_rawdump_write_snapshot(file, snapshot, sequence, slot);
		if (ret) {
			pr_err("MARTINI_RAWDUMP: write failed slot=%u rc=%d\n",
			       slot, ret);
			martini_rawdump_requeue_snapshot(snapshot);
			break;
		}
		pr_info("MARTINI_RAWDUMP: wrote seq=%llu slot=%u name=%s size=%zu crc=%#x\n",
			sequence, slot, snapshot->name, snapshot->size,
			snapshot->crc32);
		sequence++;
		slot = (slot + 1) % MARTINI_RAWDUMP_SLOT_COUNT;
		martini_rawdump_free_snapshot(snapshot);
	}
	fput(file);
	if (allow_retry && martini_rawdump_queue_has_records())
		schedule_delayed_work(&martini_rawdump_work, 10 * HZ);
	return ret;
}

static void martini_rawdump_export_work(struct work_struct *work)
{
	if (!martini_rawdump_dev && !martini_rawdump_queue_has_records()) {
		guard(mutex)(&martini_rawdump_io_lock);
		if (!martini_rawdump_dev) {
			struct file *file = martini_rawdump_open();

			if (!IS_ERR(file)) {
				pr_info("MARTINI_RAWDUMP: cached rawdump dev %u:%u (v2 20MB x 6)\n",
					MAJOR(martini_rawdump_dev),
					MINOR(martini_rawdump_dev));
				fput(file);
			} else if (!martini_rawdump_no_retry &&
				   ++martini_rawdump_attempts < 24) {
				schedule_delayed_work(&martini_rawdump_work, 10 * HZ);
			}
		}
		return;
	}
	martini_rawdump_drain_queue(!martini_rawdump_no_retry);
}

int martini_rawdump_capture_kmsg(u32 reason, const char *name, bool sync_flush);
int martini_rawdump_capture_kmsg(u32 reason, const char *name, bool sync_flush)
{
	struct martini_rawdump_snapshot *snapshot;
	struct kmsg_dump_iter iter;
	size_t len = 0;

	snapshot = kvzalloc(struct_size(snapshot, data, MARTINI_RAWDUMP_SNAPSHOT_SIZE),
			    GFP_KERNEL);
	if (!snapshot)
		return -ENOMEM;

	kmsg_dump_rewind(&iter);
	kmsg_dump_get_buffer(&iter, true, (char *)snapshot->data,
			     MARTINI_RAWDUMP_SNAPSHOT_SIZE, &len);
	if (!len) {
		martini_rawdump_free_snapshot(snapshot);
		return -ENODATA;
	}

	INIT_LIST_HEAD(&snapshot->list);
	snapshot->timestamp_seconds = ktime_get_real_seconds();
	snapshot->pstore_id = 0;
	snapshot->pstore_type = PSTORE_TYPE_DMESG;
	snapshot->pstore_reason = reason;
	snapshot->flags = 0;
	snapshot->size = len;
	strscpy(snapshot->name, name, sizeof(snapshot->name));
	snapshot->crc32 = crc32_le(~0U, snapshot->data, len) ^ ~0U;
	pr_info("MARTINI_RAWDUMP: queued type=%u id=%llu reason=%u name=%s size=%zu crc=%#x\n",
		snapshot->pstore_type, snapshot->pstore_id,
		snapshot->pstore_reason, snapshot->name,
		snapshot->size, snapshot->crc32);

	martini_rawdump_enqueue_snapshot(snapshot);
	if (sync_flush)
		return martini_rawdump_drain_queue(false);
	mod_delayed_work(system_wq, &martini_rawdump_work, 0);
	return 0;
}

static int martini_rawdump_snapshot_set(const char *val,
					const struct kernel_param *kp)
{
	char label[32] = "snapshot-kmsg-0";
	char clean[24];
	size_t i = 0;

	if (!val)
		return -EINVAL;
	while (*val == ' ' || *val == '\t' || *val == '\n' || *val == '\r')
		val++;
	if (!*val || (*val == '0' && (val[1] == '\0' || val[1] == '\n' || val[1] == '\r')))
		return 0;
	if (!(*val == '1' && (val[1] == '\0' || val[1] == '\n' || val[1] == '\r'))) {
		while (*val && i < sizeof(clean) - 1) {
			char c = *val++;

			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
				clean[i++] = c;
			else if (c == '\n' || c == '\r' || c == ' ')
				break;
		}
		clean[i] = '\0';
		if (i > 0)
			snprintf(label, sizeof(label), "snap-%s", clean);
	}
	return martini_rawdump_capture_kmsg(KMSG_DUMP_EMERG, label, true);
}

static int martini_rawdump_snapshot_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "ready-v2-20mb\n");
}

static const struct kernel_param_ops martini_rawdump_snapshot_ops = {
	.set = martini_rawdump_snapshot_set,
	.get = martini_rawdump_snapshot_get,
};
module_param_cb(martini_rawdump_snapshot, &martini_rawdump_snapshot_ops, NULL, 0600);
MODULE_PARM_DESC(martini_rawdump_snapshot,
		 "Write 1 or a tag to synchronously export live kmsg tail (up to 20MB) to rawdump");

static int martini_rawdump_reboot_notify(struct notifier_block *nb,
					 unsigned long action, void *data)
{
	if (!martini_rawdump_on_reboot)
		return NOTIFY_DONE;
	if (action != SYS_RESTART && action != SYS_POWER_OFF)
		return NOTIFY_DONE;
	martini_rawdump_no_retry = true;
	if (!martini_rawdump_capture_kmsg(KMSG_DUMP_SHUTDOWN,
					  action == SYS_POWER_OFF ?
					  "poweroff-kmsg-0" : "reboot-kmsg-0",
					  false))
		flush_delayed_work(&martini_rawdump_work);
	return NOTIFY_DONE;
}

static struct notifier_block martini_rawdump_reboot_nb = {
	.notifier_call = martini_rawdump_reboot_notify,
	.priority = 0,
};

static int __init martini_rawdump_init(void)
{
	schedule_delayed_work(&martini_rawdump_work, 20 * HZ);
	return register_reboot_notifier(&martini_rawdump_reboot_nb);
}
late_initcall(martini_rawdump_init);

/* MARTINI_RAWDUMP_PLATFORM_END */

void pstore_get_backend_records(struct pstore_info *psi,
				struct dentry *root, int quiet)
{
	int failed = 0;
	unsigned int stop_loop = 65536;
	struct z_stream_s zstream = {};

	if (!psi || !root)
		return;

	if (IS_ENABLED(CONFIG_PSTORE_COMPRESS) && compress) {
		zstream.workspace = kvmalloc(zlib_inflate_workspacesize(),
					     GFP_KERNEL);
		zlib_inflateInit2(&zstream, -DEF_WBITS);
	}

	mutex_lock(&psi->read_mutex);
	if (psi->open && psi->open(psi))
		goto out;

	/*
	 * Backend callback read() allocates record.buf. decompress_record()
	 * may reallocate record.buf. On success, pstore_mkfile() will keep
	 * the record.buf, so free it only on failure.
	 */
	for (; stop_loop; stop_loop--) {
		struct pstore_record *record;
		int rc;

		record = kzalloc(sizeof(*record), GFP_KERNEL);
		if (!record) {
			pr_err("out of memory creating record\n");
			break;
		}
		pstore_record_init(record, psi);

		record->size = psi->read(record);

		/* No more records left in backend? */
		if (record->size <= 0) {
			kfree(record);
			break;
		}

		decompress_record(record, &zstream);
		martini_rawdump_queue_record(record);
		rc = pstore_mkfile(root, record);
		if (rc) {
			/* pstore_mkfile() did not take record, so free it. */
			kvfree(record->buf);
			kfree(record->priv);
			kfree(record);
			if (rc != -EEXIST || !quiet)
				failed++;
		}
	}
	if (psi->close)
		psi->close(psi);
out:
	mutex_unlock(&psi->read_mutex);

	if (IS_ENABLED(CONFIG_PSTORE_COMPRESS) && compress) {
		if (zlib_inflateEnd(&zstream) != Z_OK)
			pr_warn("zlib_inflateEnd() failed\n");
		kvfree(zstream.workspace);
	}

	if (failed)
		pr_warn("failed to create %d record(s) from '%s'\n",
			failed, psi->name);
	if (!stop_loop)
		pr_err("looping? Too many records seen from '%s'\n",
			psi->name);
}

static void pstore_dowork(struct work_struct *work)
{
	pstore_get_records(1);
}

static void pstore_timefunc(struct timer_list *unused)
{
	if (pstore_new_entry) {
		pstore_new_entry = 0;
		schedule_work(&pstore_work);
	}

	pstore_timer_kick();
}

static int __init pstore_init(void)
{
	int ret;

	ret = pstore_init_fs();
	if (ret)
		free_buf_for_compression();

	return ret;
}
late_initcall(pstore_init);

static void __exit pstore_exit(void)
{
	pstore_exit_fs();
}
module_exit(pstore_exit)

MODULE_AUTHOR("Tony Luck <tony.luck@intel.com>");
MODULE_DESCRIPTION("Persistent Storage - platform driver interface");
MODULE_LICENSE("GPL");
