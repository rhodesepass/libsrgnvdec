#define _POSIX_C_SOURCE 200809L
#include <srgnvdec/playback.h>
#include "playback_clock.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

static int64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleep_us(long us)
{
	struct timespec ts = { .tv_sec = us / 1000000,
		.tv_nsec = (us % 1000000) * 1000 };
	nanosleep(&ts, NULL);
}

static int cancel(void *arg)
{
	return now_us() >= *(int64_t *)arg;
}

struct waiter {
	struct srgnvdec_playback *p;
	int result;
};

static void *wait_thread(void *arg)
{
	struct waiter *w = arg;
	w->result = srgnvdec_playback_wait(w->p, 500000, 20000, NULL, NULL);
	return NULL;
}

int main(void)
{
	struct playback_clock c = {0};
	struct srgnvdec_playback *p;
	struct srgnvdec_playback_config config = { .audio = false };
	int64_t before, pos, deadline;
	pthread_t thread;
	struct waiter waiter;

	playback_clock_anchor(&c, 123, 1000000);
	assert(playback_clock_position(&c, 1500000) == 500123);
	playback_clock_pause(&c, true, 1500000);
	assert(playback_clock_position(&c, 9000000) == 500123);
	playback_clock_pause(&c, false, 9000000);
	assert(playback_clock_position(&c, 9500000) == 1000123);
	/* 30000/1001 fps 的整段时间来自 PTS，不能逐帧截断后累加。 */
	playback_clock_anchor(&c, 0, 0);
	for (int64_t i = 0; i < 100000; i++) {
		int64_t pts = i * 1001000000 / 30000;
		assert(playback_clock_position(&c, pts) == pts);
	}

	assert(srgnvdec_playback_open(&p, "unused-no-audio.mp4", &config) == 0);
	assert(!srgnvdec_playback_has_audio(p));
	assert(srgnvdec_playback_wait(p, 0, 20000, NULL, NULL) == 0);
	before = now_us();
	assert(srgnvdec_playback_wait(p, 90000, 20000, NULL, NULL) >= 0);
	assert(now_us() - before >= 80000);
	assert(srgnvdec_playback_wait(p, 10000, 30000, NULL, NULL) >= 0);
	assert(srgnvdec_playback_position(p) < 100000);
	before = now_us();
	assert(srgnvdec_playback_finish(p, NULL, NULL) == 0);
	assert(now_us() - before >= 15000);

	srgnvdec_playback_pause(p, true);
	pos = srgnvdec_playback_position(p);
	sleep_us(30000);
	assert(srgnvdec_playback_position(p) == pos);
	srgnvdec_playback_pause(p, false);
	sleep_us(10000);
	assert(srgnvdec_playback_position(p) >= pos + 9000);

	/* 用 seek 制造固定积压。即使连续取到的帧都已过期，无声画面也应
	 * 按素材帧长取得展示机会；刚交帧时则可连续丢帧追赶原时间轴。 */
	srgnvdec_playback_reset(p, 1000000);
	assert(srgnvdec_playback_wait(p, 0, 16667, NULL, NULL) == 0);
	assert(srgnvdec_playback_wait(p, 16667, 16667, NULL, NULL) == 1);
	assert(srgnvdec_playback_wait(p, 33334, 0, NULL, NULL) == 1);
	for (int i = 2; i < 6; i++) {
		sleep_us(24000);
		assert(srgnvdec_playback_wait(p, i * 16667, 16667, NULL, NULL) == 0);
	}
	assert(srgnvdec_playback_position(p) >= 1090000);
	deadline = now_us() + 20000;
	before = now_us();
	assert(srgnvdec_playback_wait(p, 10000000, 10000, cancel, &deadline) == -1);
	assert(errno == ECANCELED && now_us() - before < 200000);

	srgnvdec_playback_reset(p, 0);
	waiter = (struct waiter){ .p = p };
	assert(pthread_create(&thread, NULL, wait_thread, &waiter) == 0);
	sleep_us(30000);
	srgnvdec_playback_reset(p, 100000);
	assert(pthread_join(thread, NULL) == 0);
	assert(waiter.result == -1);
	assert(srgnvdec_playback_position(p) == 100000);

	/* 单帧文件的循环也必须保留一帧时长。 */
	srgnvdec_playback_reset(p, 0);
	assert(srgnvdec_playback_wait(p, 0, 30000, NULL, NULL) == 0);
	before = now_us();
	assert(srgnvdec_playback_wait(p, 0, 30000, NULL, NULL) == 0);
	assert(now_us() - before >= 25000);
	srgnvdec_playback_close(p);
	puts("playback: PTS pacing, pause/resume, loop, finish, drop, cancel, reset OK");
	return 0;
}
