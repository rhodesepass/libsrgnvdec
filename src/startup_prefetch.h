#ifndef SRGNVDEC_STARTUP_PREFETCH_H
#define SRGNVDEC_STARTUP_PREFETCH_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

struct mp4_demux;

struct startup_prefetch {
	bool armed;
	bool joinable;
	pthread_t thread;
	atomic_bool stop_or_done;
	int fd;
	uint64_t start;
	uint64_t end;
};

void startup_prefetch_after_read(struct startup_prefetch *job, const struct mp4_demux *m,
				 unsigned int index);
void startup_prefetch_stop(struct startup_prefetch *job);

#endif
