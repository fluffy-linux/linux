// SPDX-License-Identifier: GPL-2.0-only

#include <linux/types.h>
#include <linux/slab.h>
#include <linux/percpu.h>
#include <linux/local_lock.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/string.h>

#include "squashfs_fs.h"
#include "squashfs_fs_sb.h"
#include "decompressor.h"
#include "squashfs.h"

/*
 * This file implements decompressors shared by all mounts: one per CPU
 * for each compressor, block size and set of compressor options (what a
 * decompressor's init() is made from), each made the first time its CPU
 * decompresses for any mount of them.  A CPU's decompressor is used with
 * the CPU's local_lock held, as percpu decompressors are, so one task at
 * a time uses it.  A CPU that goes offline keeps its decompressor, unused
 * until it comes back; all go when the last mount of them goes.
 */

struct squashfs_cpu_stream {
	void		*stream;	/* none until the CPU first decompresses */
	local_lock_t	lock;
};

struct squashfs_stream {
	struct list_head	list;		/* in squashfs_streams */
	unsigned int		mounts;		/* under squashfs_streams_lock */
	const struct squashfs_decompressor *decompressor;
	unsigned int		block_size;
	void			*comp_opts;	/* as parsed, for init() */
	struct squashfs_cpu_stream __percpu *percpu;
	int			opts_disk_len;
	u8			opts_disk[];	/* as on disk, compared */
};

static LIST_HEAD(squashfs_streams);
static DEFINE_MUTEX(squashfs_streams_lock);

static bool same_stream(struct squashfs_stream *stream,
			struct squashfs_sb_info *msblk)
{
	return stream->decompressor == msblk->decompressor &&
		stream->block_size == msblk->block_size &&
		stream->opts_disk_len == msblk->comp_opts_disk_len &&
		memcmp(stream->opts_disk, msblk->comp_opts_disk,
		       stream->opts_disk_len) == 0;
}

static void free_stream(struct squashfs_stream *stream)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		void *s = per_cpu_ptr(stream->percpu, cpu)->stream;

		if (s)
			stream->decompressor->free(s);
	}
	free_percpu(stream->percpu);
	kfree(stream->comp_opts);
	kfree(stream);
}

static void *squashfs_decompressor_create(struct squashfs_sb_info *msblk,
						void *comp_opts)
{
	struct squashfs_stream *stream;
	int cpu;

	mutex_lock(&squashfs_streams_lock);
	list_for_each_entry(stream, &squashfs_streams, list) {
		if (same_stream(stream, msblk)) {
			stream->mounts++;
			mutex_unlock(&squashfs_streams_lock);
			kfree(comp_opts);
			return stream;
		}
	}

	stream = kzalloc_flex(*stream, opts_disk, msblk->comp_opts_disk_len);
	if (stream)
		stream->percpu = alloc_percpu(struct squashfs_cpu_stream);
	if (stream == NULL || stream->percpu == NULL) {
		mutex_unlock(&squashfs_streams_lock);
		kfree(stream);
		return ERR_PTR(-ENOMEM);
	}
	for_each_possible_cpu(cpu)
		local_lock_init(&per_cpu_ptr(stream->percpu, cpu)->lock);
	stream->mounts = 1;
	stream->decompressor = msblk->decompressor;
	stream->block_size = msblk->block_size;
	stream->comp_opts = comp_opts;
	stream->opts_disk_len = msblk->comp_opts_disk_len;
	memcpy(stream->opts_disk, msblk->comp_opts_disk, stream->opts_disk_len);
	list_add(&stream->list, &squashfs_streams);
	mutex_unlock(&squashfs_streams_lock);
	return stream;
}

static void squashfs_decompressor_destroy(struct squashfs_sb_info *msblk)
{
	struct squashfs_stream *stream = msblk->stream;

	if (stream == NULL)
		return;

	mutex_lock(&squashfs_streams_lock);
	if (--stream->mounts) {
		mutex_unlock(&squashfs_streams_lock);
		return;
	}
	list_del(&stream->list);
	mutex_unlock(&squashfs_streams_lock);
	free_stream(stream);
}

static int squashfs_decompress(struct squashfs_sb_info *msblk, struct bio *bio,
	int offset, int length, struct squashfs_page_actor *output)
{
	struct squashfs_stream *stream = msblk->stream;
	struct squashfs_cpu_stream *cpu;
	void *made = NULL;
	int res;

	local_lock(&stream->percpu->lock);
	cpu = this_cpu_ptr(stream->percpu);
	if (cpu->stream == NULL) {
		/*
		 * The CPU's first decompression: its decompressor is made
		 * unpinned, as init() may sleep, then installed on the CPU
		 * the task is on by then.  The lock makes the test and the
		 * install one step there; if a task got in first with a
		 * decompressor of its own, this one goes.  An allocation
		 * failure fails this read alone (-ENOMEM, which the caches
		 * don't keep): the next read tries again.
		 */
		local_unlock(&stream->percpu->lock);
		made = stream->decompressor->init(msblk, stream->comp_opts);
		if (IS_ERR(made))
			return PTR_ERR(made);
		local_lock(&stream->percpu->lock);
		cpu = this_cpu_ptr(stream->percpu);
		if (cpu->stream == NULL) {
			cpu->stream = made;
			made = NULL;
		}
	}

	res = msblk->decompressor->decompress(msblk, cpu->stream, bio,
					      offset, length, output);

	local_unlock(&stream->percpu->lock);

	if (made)
		stream->decompressor->free(made);

	if (res < 0)
		ERROR("%s decompression failed, data probably corrupt\n",
			msblk->decompressor->name);

	return res;
}

static int squashfs_max_decompressors(void)
{
	return num_possible_cpus();
}

const struct squashfs_decompressor_thread_ops squashfs_decompressor_shared = {
	.create = squashfs_decompressor_create,
	.destroy = squashfs_decompressor_destroy,
	.decompress = squashfs_decompress,
	.max_decompressors = squashfs_max_decompressors,
};
