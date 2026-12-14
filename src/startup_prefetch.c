#define _GNU_SOURCE
#include "startup_prefetch.h"
#include "mp4_demux.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

/* From fs/ubifs/ubifs.h; the kernel does not export this in linux/magic.h. */
#define UBIFS_MAGIC 0x24051905
enum { READ_BLOCK = 64 * 1024, MAX_SPAN = 768 * 1024 };

static bool on_root_mount(int fd)
{
#ifdef STATX_MNT_ID
	struct statx file, root;
	/* An overlay file can report its layer's st_dev, unlike the root directory. */
	return !statx(fd, "", AT_EMPTY_PATH, STATX_MNT_ID, &file) &&
	       (file.stx_mask & STATX_MNT_ID) &&
	       !statx(AT_FDCWD, "/", 0, STATX_MNT_ID, &root) &&
	       (root.stx_mask & STATX_MNT_ID) && file.stx_mnt_id == root.stx_mnt_id;
#else
	(void)fd;
	return false;
#endif
}

static bool nand_file(int fd, uint64_t *length)
{
	struct statfs fs;
	struct stat file;
	if (fstatfs(fd, &fs) || fstat(fd, &file) || !S_ISREG(file.st_mode) || file.st_size <= 0)
		return false;
	/* ePass mounts its NAND upper/lower together at /. */
	if (fs.f_type != UBIFS_MAGIC && (fs.f_type != OVERLAYFS_SUPER_MAGIC || !on_root_mount(fd)))
		return false;
	*length = file.st_size;
	return true;
}

static bool startup_range(struct startup_prefetch *job, const struct mp4_demux *m, uint64_t length)
{
	if (m->samples_count < 2)
		return false;
	const struct mp4_sample *first = &m->samples[0];
	if (first->offset > length || first->size > length - first->offset)
		return false;
	uint64_t previous = first->offset + first->size;
	uint64_t start = m->samples[1].offset;
	if (start < previous || start >= length || start - previous > READ_BLOCK)
		return false;
	uint64_t limit = length - start > MAX_SPAN ? start + MAX_SPAN : length;
	uint64_t end = start;
	for (unsigned int i = 1; i < m->samples_count && end < limit; i++) {
		const struct mp4_sample *sample = &m->samples[i];
		if (!sample->size || sample->offset < end || sample->offset >= limit ||
		    sample->offset - end > READ_BLOCK)
			break;
		end = sample->size >= limit - sample->offset ? limit : sample->offset + sample->size;
	}
	job->start = start;
	job->end = end;
	return end > start;
}

static void *read_ahead(void *arg)
{
	struct startup_prefetch *job = arg;
	void *scratch = malloc(READ_BLOCK);
	uint64_t offset = job->start;
	while (scratch && offset < job->end &&
	       !atomic_load_explicit(&job->stop_or_done, memory_order_relaxed)) {
		size_t size = job->end - offset;
		if (size > READ_BLOCK)
			size = READ_BLOCK;
		ssize_t n = pread(job->fd, scratch, size, (off_t)offset);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		offset += (size_t)n;
	}
	free(scratch);
	atomic_store_explicit(&job->stop_or_done, true, memory_order_relaxed);
	return NULL;
}

void startup_prefetch_stop(struct startup_prefetch *job)
{
	job->armed = false;
	if (job->joinable) {
		atomic_store_explicit(&job->stop_or_done, true, memory_order_relaxed);
		pthread_join(job->thread, NULL);
		job->joinable = false;
	}
}

void startup_prefetch_after_read(struct startup_prefetch *job, const struct mp4_demux *m,
				 unsigned int index)
{
	if (job->joinable && atomic_load_explicit(&job->stop_or_done, memory_order_relaxed))
		startup_prefetch_stop(job);
	if (!job->armed)
		return;
	job->armed = false;
	uint64_t length;
	if (index || !nand_file(m->fd, &length) || !startup_range(job, m, length))
		return;
	/* The demux owns this fd; reset/close join the reader before changing it. */
	job->fd = m->fd;
	atomic_init(&job->stop_or_done, false);
	job->joinable = pthread_create(&job->thread, NULL, read_ahead, job) == 0;
}
