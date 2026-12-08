#define _POSIX_C_SOURCE 200809L
#include "audio.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <tinyalsa/asoundlib.h>

/* Real FAAD decoding, with a deterministic bounded sound-card queue. */
struct pcm {
	unsigned int rate, channels;
	int64_t last_us;
	double queued;
};

static pthread_mutex_t stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t written, nonzero, initial_zero;
static unsigned int calls;
static int peak;
static unsigned int output_rate;
static int stall;
static int device_fail, write_fail;
static double drain_speed = 1;

static int64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = {.tv_sec = ms / 1000,
		.tv_nsec = (long)(ms % 1000) * 1000000};
	nanosleep(&ts, NULL);
}

struct pcm *pcm_open(unsigned int card, unsigned int device, unsigned int flags,
		     const struct pcm_config *config)
{
	struct pcm *p = calloc(1, sizeof(*p));
	(void)card;
	(void)device;
	assert(flags & PCM_NONBLOCK);
	assert(flags & PCM_NORESTART);
	assert(config->format == PCM_FORMAT_S16_LE);
	assert(config->start_threshold == 1);
	p->rate = config->rate;
	output_rate = p->rate;
	p->channels = config->channels;
	p->last_us = now_us();
	return p;
}

int pcm_close(struct pcm *p) { free(p); return 0; }
int pcm_is_ready(const struct pcm *p) { return p != NULL && !device_fail; }
int pcm_prepare(struct pcm *p) { p->last_us = now_us(); return 0; }
int pcm_stop(struct pcm *p) { p->queued = 0; return 0; }

long pcm_get_delay(struct pcm *p)
{
	int64_t current = now_us();
	double speed;
	pthread_mutex_lock(&stats_mutex);
	speed = drain_speed;
	pthread_mutex_unlock(&stats_mutex);
	p->queued -= (current - p->last_us) * (double)p->rate * speed / 1000000;
	if (p->queued < 0)
		p->queued = 0;
	p->last_us = current;
	return (long)(p->queued + 0.999);
}

int pcm_writei(struct pcm *p, const void *data, unsigned int count)
{
	const int16_t *samples = data;
	int fail;
	pcm_get_delay(p);
	pthread_mutex_lock(&stats_mutex);
	if (write_fail) {
		pthread_mutex_unlock(&stats_mutex);
		errno = EIO;
		return -1;
	}
	fail = stall;
	calls++;
	if (fail || calls % 7 == 0 || p->queued > 1800) {
		pthread_mutex_unlock(&stats_mutex);
		errno = EAGAIN;
		return -1;
	}
	if (calls == 3) {
		p->queued = 0;
		pthread_mutex_unlock(&stats_mutex);
		errno = EPIPE;
		return -1;
	}
	if (count > 256)
		count = 256;
	for (unsigned int i = 0; i < count * p->channels; i++) {
		int amplitude = abs((int)samples[i]);
		if (amplitude > peak) peak = amplitude;
		if (samples[i])
			nonzero++;
		else if (!nonzero)
			initial_zero++;
	}
	written += count;
	pthread_mutex_unlock(&stats_mutex);
	p->queued += count;
	return (int)count;
}

#ifndef SRGN_PCM_TEST_BACKEND_ONLY
static int wait_state(struct srgn_audio *a, int expected, int64_t *pts)
{
	int state = 0;
	for (unsigned int i = 0; i < 600; i++) {
		state = srgn_audio_clock(a, pts);
		assert(state >= 0);
		if (state == expected)
			return state;
		sleep_ms(5);
	}
	fprintf(stderr, "wanted %d, got %d at %lld\n", expected, state,
		(long long)*pts);
	abort();
}

int main(int argc, char **argv)
{
	struct srgn_audio *a;
	int64_t pts, paused, before;
	assert(argc >= 2);
	a = srgn_audio_open(argv[1], 0, 0);
	assert(a);
	sleep_ms(30);
	assert(srgn_audio_clock(a, &pts) == SRGN_AUDIO_WAIT);
	assert(!written);
	assert(!srgn_audio_start(a, 0));
	wait_state(a, SRGN_AUDIO_ACTIVE, &pts);
	sleep_ms(60);
	assert(!srgn_audio_pause(a));
	assert(srgn_audio_clock(a, &paused) == SRGN_AUDIO_ACTIVE);
	sleep_ms(40);
	assert(srgn_audio_clock(a, &pts) == SRGN_AUDIO_ACTIVE && pts == paused);
	assert(!srgn_audio_resume(a));
	wait_state(a, SRGN_AUDIO_DONE, &pts);
	assert(pts >= 990000 && pts <= 1025000);
	assert(nonzero > 1000);
	if (argc > 2)
		assert(initial_zero >= strtoull(argv[2], NULL, 10));
	printf("decode/pause/resume/drain: pts=%lld frames=%llu nonzero=%llu leading_zero=%llu\n",
		(long long)pts, (unsigned long long)written,
		(unsigned long long)nonzero, (unsigned long long)initial_zero);
	assert(!srgn_audio_start(a, 500000));
	wait_state(a, SRGN_AUDIO_ACTIVE, &pts);
	assert(pts >= 500000 && pts < 550000);
	wait_state(a, SRGN_AUDIO_DONE, &pts);
	assert(pts >= 990000 && pts <= 1025000);
	pthread_mutex_lock(&stats_mutex);
	written = 0;
	calls = 100;
	pthread_mutex_unlock(&stats_mutex);
	assert(!srgn_audio_start(a, 0));
	wait_state(a, SRGN_AUDIO_DONE, &pts);
	assert(written == output_rate);
	printf("absolute sample timeline: %llu frames at %u Hz\n",
		(unsigned long long)written, output_rate);
	int reference_peak = peak;
	for (int gain = 50; gain >= 0; gain -= 50) {
		srgn_audio_set_volume(a, (unsigned int)gain);
		pthread_mutex_lock(&stats_mutex);
		peak = 0;
		written = 0;
		pthread_mutex_unlock(&stats_mutex);
		assert(!srgn_audio_start(a, 0));
		wait_state(a, SRGN_AUDIO_DONE, &pts);
		assert(written == output_rate);
		assert(abs(peak - reference_peak * gain / 100) <= 1);
	}
	puts("50% gain and mute preserve PCM duration: PASS");
	pthread_mutex_lock(&stats_mutex);
	stall = 1;
	pthread_mutex_unlock(&stats_mutex);
	assert(!srgn_audio_start(a, 0));
	sleep_ms(20);
	before = now_us();
	srgn_audio_close(a);
	assert(now_us() - before < 100000);
	puts("seek/short writes/EAGAIN/xrun/close while stalled: PASS");
	return 0;
}
#endif
