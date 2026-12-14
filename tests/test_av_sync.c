#define SRGN_PCM_TEST_BACKEND_ONLY
#include "audio_test.c"
#include "srgnvdec/playback.h"
#include <stdatomic.h>

struct waiter {
	struct srgnvdec_playback *playback;
	int64_t pts;
	atomic_int done;
	int result, error;
};

static void *wait_thread(void *arg)
{
	struct waiter *w = arg;
	w->result = srgnvdec_playback_wait(w->playback, w->pts, 40000, NULL, NULL);
	w->error = errno;
	atomic_store(&w->done, 1);
	return NULL;
}

static int deadline_cancel(void *arg)
{
	return now_us() >= *(int64_t *)arg;
}

static struct srgnvdec_playback *open_audio(const char *path)
{
	struct srgnvdec_playback *p = NULL;
	assert(!srgnvdec_playback_open(&p, path, NULL));
	assert(p && srgnvdec_playback_has_audio(p));
	return p;
}

static void fallback(const char *path)
{
	struct srgnvdec_playback *p = NULL;
	int64_t before;
	assert(!srgnvdec_playback_open(&p, path, NULL));
	assert(!srgnvdec_playback_has_audio(p));
	before = now_us();
	assert(!srgnvdec_playback_wait(p, 30000, 40000, NULL, NULL));
	assert(now_us() - before >= 25000);
	srgnvdec_playback_close(p);
}

int main(int argc, char **argv)
{
	struct srgnvdec_playback *p;
	struct waiter w;
	pthread_t thread;
	int64_t before, pos, deadline;
	assert(argc == 4);
	p = open_audio(argv[1]);
	sleep_ms(30);
	assert(!written && !srgnvdec_playback_position(p));
	pthread_mutex_lock(&stats_mutex);
	drain_speed = 0;
	calls = 100;
	pthread_mutex_unlock(&stats_mutex);
	assert(!srgnvdec_playback_wait(p, 0, 40000, NULL, NULL));
	w = (struct waiter){.playback = p, .pts = 100000};
	assert(!pthread_create(&thread, NULL, wait_thread, &w));
	sleep_ms(100);
	assert(!atomic_load(&w.done));
	assert(srgnvdec_playback_position(p) == 0);
	pthread_mutex_lock(&stats_mutex);
	assert(written > 1000);
	drain_speed = 1;
	pthread_mutex_unlock(&stats_mutex);
	pthread_join(thread, NULL);
	assert(w.result == 0);
	assert(srgnvdec_playback_position(p) >= 100000);
	sleep_ms(60);
	assert(srgnvdec_playback_wait(p, 110000, 10000, NULL, NULL) == 1);
	srgnvdec_playback_pause(p, true);
	pos = srgnvdec_playback_position(p);
	sleep_ms(50);
	assert(srgnvdec_playback_position(p) == pos);
	srgnvdec_playback_pause(p, false);
	assert(!srgnvdec_playback_wait(p, 180000, 40000, NULL, NULL));
	before = now_us();
	assert(!srgnvdec_playback_wait(p, 0, 40000, NULL, NULL));
	assert(now_us() - before >= 650000);
	assert(srgnvdec_playback_position(p) < 50000);
	before = now_us();
	assert(!srgnvdec_playback_finish(p, NULL, NULL));
	assert(now_us() - before >= 850000);
	assert(srgnvdec_playback_position(p) >= 990000);
	before = now_us();
	assert(!srgnvdec_playback_wait(p, 1100000, 40000, NULL, NULL));
	assert(now_us() - before >= 80000);
	puts("AV first wait / actual played clock / pause / long-audio loop / finish: PASS");

	srgnvdec_playback_reset(p, 500000);
	assert(srgnvdec_playback_position(p) == 500000);
	before = now_us();
	assert(!srgnvdec_playback_wait(p, 500000, 40000, NULL, NULL));
	assert(now_us() - before < 100000);
	srgnvdec_playback_pause(p, true);
	w = (struct waiter){.playback = p, .pts = 700000};
	assert(!pthread_create(&thread, NULL, wait_thread, &w));
	sleep_ms(30);
	assert(!atomic_load(&w.done));
	srgnvdec_playback_reset(p, 0);
	pthread_join(thread, NULL);
	assert(w.result == -1 && w.error == ECANCELED);
	deadline = now_us() + 30000;
	assert(srgnvdec_playback_wait(p, 0, 40000, deadline_cancel, &deadline) == -1);
	assert(errno == ECANCELED);
	srgnvdec_playback_pause(p, false);
	assert(!srgnvdec_playback_wait(p, 0, 40000, NULL, NULL));
	deadline = now_us() + 30000;
	assert(srgnvdec_playback_finish(p, deadline_cancel, &deadline) == -1);
	assert(errno == ECANCELED);
	srgnvdec_playback_close(p);
	puts("AV reset / concurrent wait cancellation / finish cancellation: PASS");

	fallback(argv[2]);
	fallback(argv[3]);
	device_fail = 1;
	fallback(argv[1]);
	device_fail = 0;
	p = open_audio(argv[1]);
	pthread_mutex_lock(&stats_mutex);
	write_fail = 1;
	pthread_mutex_unlock(&stats_mutex);
	assert(!srgnvdec_playback_wait(p, 30000, 40000, NULL, NULL));
	assert(!srgnvdec_playback_has_audio(p));
	srgnvdec_playback_close(p);
	pthread_mutex_lock(&stats_mutex);
	write_fail = 0;
	stall = 1;
	pthread_mutex_unlock(&stats_mutex);
	p = open_audio(argv[1]);
	before = now_us();
	assert(!srgnvdec_playback_wait(p, 30000, 40000, NULL, NULL));
	assert(!srgnvdec_playback_has_audio(p));
	assert(now_us() - before >= 1000000 && now_us() - before < 1600000);
	srgnvdec_playback_close(p);
	puts("AV no-track / unsupported track / open error / runtime PCM error fallback: PASS");
	return 0;
}
