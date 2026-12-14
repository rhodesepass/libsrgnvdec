#define _GNU_SOURCE
#include "mp4_demux.h"
#include "startup_prefetch.h"

#include <assert.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

static struct startup_prefetch job;
static long fs_type;
static uint64_t root_mount = 52, file_mount = 52;
static atomic_bool entered;
static bool wait_for_stop;
static unsigned int calls;
static off_t first_offset, end_offset;
static size_t max_request;

int __wrap_fstatfs(int fd, struct statfs *st)
{
	(void)fd;
	st->f_type = fs_type;
	return 0;
}

#ifdef STATX_MNT_ID
int __wrap_statx(int fd, const char *path, int flags, unsigned int mask, struct statx *st)
{
	bool root = fd == AT_FDCWD;
	assert((root && !strcmp(path, "/") && !flags) || (!root && !*path && flags == AT_EMPTY_PATH));
	assert(mask == STATX_MNT_ID);
	st->stx_mask = STATX_MNT_ID;
	st->stx_dev_minor = root ? 42 : 43;
	st->stx_mnt_id = root ? root_mount : file_mount;
	return 0;
}
#endif

static void tick(void)
{
	struct timespec delay = { .tv_nsec = 1000000 };
	nanosleep(&delay, NULL);
}

ssize_t __real_pread(int, void *, size_t, off_t);
ssize_t __wrap_pread(int fd, void *dest, size_t count, off_t offset)
{
	if (calls++)
		assert(offset == end_offset);
	else
		first_offset = offset;
	if (count > max_request)
		max_request = count;
	atomic_store(&entered, true);
	while (wait_for_stop && !atomic_load(&job.stop_or_done))
		tick();
	ssize_t n = __real_pread(fd, dest, count, offset);
	if (n > 0)
		end_offset = offset + n;
	return n;
}

static void run(struct mp4_demux *m, unsigned int sample)
{
	calls = 0;
	max_request = 0;
	atomic_store(&entered, false);
	job.armed = true;
	startup_prefetch_after_read(&job, m, sample);
	assert(!job.armed);
	if (job.joinable) {
		for (unsigned int i = 0; i < 2000 && !atomic_load(&entered); i++)
			tick();
		assert(atomic_load(&entered));
		if (wait_for_stop) {
			startup_prefetch_stop(&job);
		} else {
			for (unsigned int i = 0; i < 2000 && !atomic_load(&job.stop_or_done); i++)
				tick();
			assert(atomic_load(&job.stop_or_done));
			startup_prefetch_after_read(&job, m, sample + 1);
		}
		assert(!job.joinable);
	}
}

int main(void)
{
	enum { BLOCK = 64 * 1024, SPAN = 768 * 1024, NAND = 0x24051905 };
	FILE *file = tmpfile();
	assert(file);
	struct mp4_sample samples[] = {
		{ .offset = 580, .size = 42000 },
		{ .offset = 42580, .size = 94000 },
		{ .offset = 137100, .size = 2 * SPAN },
	};
	struct mp4_demux m = { .fd = fileno(file), .samples = samples, .samples_count = 3 };
	assert(ftruncate(m.fd, 3 * SPAN) == 0);
	assert(lseek(m.fd, 17, SEEK_SET) == 17);
	fs_type = 0x4d44; /* FAT */
	run(&m, 0);
	assert(!calls);
	fs_type = OVERLAYFS_SUPER_MAGIC;
	run(&m, 0);
#ifdef STATX_MNT_ID
	assert(calls == 12);
	file_mount++;
	run(&m, 0);
#endif
	assert(!calls);
	fs_type = NAND;
	run(&m, 1);
	assert(!calls);
	run(&m, 0);
	assert(calls == 12 && max_request == BLOCK);
	assert(first_offset == 42580 && end_offset == 42580 + SPAN);
	unsigned int previous_calls = calls;
	startup_prefetch_after_read(&job, &m, 0);
	assert(!job.joinable && calls == previous_calls);
	assert(lseek(m.fd, 0, SEEK_CUR) == 17);

	samples[2].offset += SPAN;
	run(&m, 0);
	assert(end_offset == 42580 + 94000);
	samples[1].offset = 500;
	run(&m, 0);
	assert(!calls);
	samples[1].offset = 42580 + SPAN;
	run(&m, 0);
	assert(!calls);
	samples[1].offset = 42580;
	assert(ftruncate(m.fd, 42580 + BLOCK + 1) == 0);
	run(&m, 0);
	assert(calls == 2 && end_offset == 42580 + BLOCK + 1);
	wait_for_stop = true;
	run(&m, 0);
	assert(calls == 1 && end_offset == 42580 + BLOCK);
	fclose(file);
}
