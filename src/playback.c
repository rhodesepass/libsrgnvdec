#define _POSIX_C_SOURCE 200809L
#include "playback.h"
#include "playback_clock.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#if SRGNVDEC_HAVE_AAC
#include "audio.h"
#endif

struct srgnvdec_playback {
	pthread_mutex_t lock;
	struct playback_clock clock;
	bool started;
	bool last_valid;
	int64_t last_pts;
	int64_t last_end;
	int64_t last_shown_mono;
	int64_t start_mono;
	unsigned int generation;
#if SRGNVDEC_HAVE_AAC
	struct srgn_audio *audio;
	bool audio_done;
#endif
};

static int64_t mono_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleep_tick(int64_t remaining_us)
{
	if (remaining_us <= 0 || remaining_us > 5000)
		remaining_us = 5000;
	struct timespec ts = { .tv_nsec = remaining_us * 1000 };
	nanosleep(&ts, NULL);
}

#if SRGNVDEC_HAVE_AAC
static void audio_fallback(struct srgnvdec_playback *p, int error)
{
	fprintf(stderr, "srgnvdec: audio error %d, continuing without audio\n", error);
	srgn_audio_close(p->audio);
	p->audio = NULL;
}
#endif

static void start_locked(struct srgnvdec_playback *p, int64_t now)
{
	p->started = true;
	p->start_mono = now;
	playback_clock_anchor(&p->clock, p->clock.media, now);
#if SRGNVDEC_HAVE_AAC
	p->audio_done = false;
	if (p->audio) {
		int rc = srgn_audio_start(p->audio, p->clock.media);
		if (rc < 0)
			audio_fallback(p, rc);
		else if (p->clock.paused)
			srgn_audio_pause(p->audio);
	}
#endif
}

static int64_t position_locked(struct srgnvdec_playback *p, int64_t now,
			      bool *ready)
{
	*ready = true;
	if (!p->started || p->clock.paused)
		return p->clock.media;
#if SRGNVDEC_HAVE_AAC
	if (p->audio && !p->audio_done) {
		int64_t audio_pts = p->clock.media;
		int state = srgn_audio_clock(p->audio, &audio_pts);
		if (state == SRGN_AUDIO_ACTIVE || state == SRGN_AUDIO_DONE) {
			playback_clock_anchor(&p->clock, audio_pts, now);
			p->audio_done = state == SRGN_AUDIO_DONE;
			return audio_pts;
		}
		if (state == SRGN_AUDIO_WAIT && now - p->start_mono < 1000000) {
			*ready = false;
			return p->clock.media;
		}
		/* 等待设备期间媒体时钟没有前进，回退也从冻结点继续。 */
		if (state == SRGN_AUDIO_WAIT)
			playback_clock_anchor(&p->clock, p->clock.media, now);
		audio_fallback(p, state < 0 ? state : -ETIMEDOUT);
	}
#endif
	return playback_clock_position(&p->clock, now);
}

int srgnvdec_playback_open(struct srgnvdec_playback **out, const char *path,
			 const struct srgnvdec_playback_config *config)
{
	struct srgnvdec_playback *p;
	int rc;
	if (!out || !path) {
		errno = EINVAL;
		return -1;
	}
	*out = NULL;
	p = calloc(1, sizeof(*p));
	if (!p)
		return -1;
	rc = pthread_mutex_init(&p->lock, NULL);
	if (rc) {
		free(p);
		errno = rc;
		return -1;
	}
#if SRGNVDEC_HAVE_AAC
	if (!config || config->audio) {
		p->audio = srgn_audio_open(path, config ? config->card : 0,
					 config ? config->device : 0);
		if (!p->audio && errno != ENODATA && errno != ENOENT)
			fprintf(stderr, "srgnvdec: audio unavailable (%d), video only\n", errno);
	}
#else
	(void)config;
#endif
	*out = p;
	return 0;
}

void srgnvdec_playback_close(struct srgnvdec_playback *p)
{
	if (!p)
		return;
#if SRGNVDEC_HAVE_AAC
	srgn_audio_close(p->audio);
#endif
	pthread_mutex_destroy(&p->lock);
	free(p);
}

void srgnvdec_playback_reset(struct srgnvdec_playback *p, int64_t media_us)
{
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
#if SRGNVDEC_HAVE_AAC
	if (p->audio)
		srgn_audio_pause(p->audio);
#endif
	playback_clock_anchor(&p->clock, media_us < 0 ? 0 : media_us, mono_us());
	p->started = false;
	p->last_valid = false;
	p->last_shown_mono = 0;
	p->generation++;
	pthread_mutex_unlock(&p->lock);
}

void srgnvdec_playback_pause(struct srgnvdec_playback *p, bool paused)
{
	bool ready;
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	if (p->clock.paused != paused) {
		int64_t now = mono_us();
		int64_t pos = position_locked(p, now, &ready);
#if SRGNVDEC_HAVE_AAC
		if (p->audio && p->started && !p->audio_done) {
			int rc = paused ? srgn_audio_pause(p->audio) :
					  srgn_audio_resume(p->audio);
			if (rc < 0)
				audio_fallback(p, rc);
			else if (paused)
				srgn_audio_clock(p->audio, &pos);
		}
#endif
		playback_clock_anchor(&p->clock, pos, mono_us());
		p->clock.paused = paused;
		p->start_mono = mono_us();
	}
	pthread_mutex_unlock(&p->lock);
}

int64_t srgnvdec_playback_position(struct srgnvdec_playback *p)
{
	int64_t pos;
	bool ready;
	if (!p)
		return 0;
	pthread_mutex_lock(&p->lock);
	pos = position_locked(p, mono_us(), &ready);
	pthread_mutex_unlock(&p->lock);
	return pos;
}

void srgnvdec_playback_set_volume(struct srgnvdec_playback *p, unsigned int percent)
{
#if SRGNVDEC_HAVE_AAC
	if (!p) return;
	pthread_mutex_lock(&p->lock);
	if (p->audio) srgn_audio_set_volume(p->audio, percent);
	pthread_mutex_unlock(&p->lock);
#else
	(void)p;
	(void)percent;
#endif
}

bool srgnvdec_playback_has_audio(struct srgnvdec_playback *p)
{
	bool audio = false;
	if (!p)
		return false;
	pthread_mutex_lock(&p->lock);
#if SRGNVDEC_HAVE_AAC
	audio = p->audio != NULL;
#endif
	pthread_mutex_unlock(&p->lock);
	return audio;
}

int srgnvdec_playback_finish(struct srgnvdec_playback *p,
			   int (*cancel)(void *), void *arg)
{
	if (!p)
		return 0;
	for (;;) {
		bool ready, done;
		int64_t pos, remaining;
		if (cancel && cancel(arg)) {
			errno = ECANCELED;
			return -1;
		}
		pthread_mutex_lock(&p->lock);
		pos = position_locked(p, mono_us(), &ready);
		done = !p->started || (ready && !p->clock.paused && pos >= p->last_end);
#if SRGNVDEC_HAVE_AAC
		if (p->started && p->audio && !p->audio_done)
			done = false;
#endif
		remaining = p->last_end - pos;
		pthread_mutex_unlock(&p->lock);
		if (done)
			return 0;
		sleep_tick(remaining);
	}
}

int srgnvdec_playback_wait(struct srgnvdec_playback *p,
			 int64_t pts_us, int64_t duration_us,
			 int (*cancel)(void *), void *arg)
{
	unsigned int generation;
	bool loop;
	if (!p || duration_us < 0 || pts_us > INT64_MAX - duration_us) {
		errno = EINVAL;
		return -1;
	}
	if (!duration_us)
		return 1;
	pthread_mutex_lock(&p->lock);
	generation = p->generation;
	loop = p->last_valid && pts_us <= p->last_pts;
	pthread_mutex_unlock(&p->lock);
	for (;;) {
		int64_t now, pos, remaining;
		bool ready, audio_ended = true;
		if (cancel && cancel(arg)) {
			errno = ECANCELED;
			return -1;
		}
		pthread_mutex_lock(&p->lock);
		if (generation != p->generation) {
			pthread_mutex_unlock(&p->lock);
			errno = ECANCELED;
			return -1;
		}
		now = mono_us();
		if (!p->started)
			start_locked(p, now);
		pos = position_locked(p, now, &ready);
#if SRGNVDEC_HAVE_AAC
		audio_ended = !p->audio || p->audio_done;
#endif
		if (ready && !p->clock.paused && loop && audio_ended && pos >= p->last_end) {
			playback_clock_anchor(&p->clock, 0, now);
			p->last_valid = false;
			p->last_shown_mono = 0;
			start_locked(p, now);
			loop = false;
			pos = position_locked(p, now, &ready);
		}
		if (ready && !p->clock.paused && !loop && pos >= pts_us) {
			/* 有声时优先赶上声卡；无声时按帧长交付，避免持续迟到
			 * 把 60 fps 视频限成每 250 ms 才显示一帧。 */
			int64_t show_interval = audio_ended ? duration_us : 250000;
			int64_t end = pts_us + duration_us;
			int drop = end <= 0 ||
				(pos >= end && p->last_shown_mono &&
				 now - p->last_shown_mono < show_interval);
			p->last_valid = true;
			p->last_pts = pts_us;
			p->last_end = end;
			if (!drop)
				p->last_shown_mono = now;
			pthread_mutex_unlock(&p->lock);
			return drop;
		}
		remaining = ready && !p->clock.paused ?
			(loop ? p->last_end : pts_us) - pos : 5000;
		pthread_mutex_unlock(&p->lock);
		sleep_tick(remaining);
	}
}
