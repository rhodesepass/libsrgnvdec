#define _POSIX_C_SOURCE 200809L

#include "audio.h"
#include "srgnvdec/mp4_demux.h"

#include <errno.h>
#include <limits.h>
#include <neaacdec.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <tinyalsa/asoundlib.h>

struct srgn_audio {
	struct mp4_demux demux;
	NeAACDecHandle decoder;
	struct pcm *pcm;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	unsigned int rate, channels;
	unsigned int generation, acknowledged;
	int running, quit, state;
	atomic_uint volume;
	int64_t requested_us, clock_us;
	int64_t origin_us;
	uint64_t submitted_frames;
};

static int decoder_open(struct srgn_audio *a)
{
	unsigned long rate;
	unsigned char channels;
	NeAACDecConfigurationPtr config;

	if (a->decoder)
		NeAACDecClose(a->decoder);
	a->decoder = NeAACDecOpen();
	if (!a->decoder)
		return -ENOMEM;
	config = NeAACDecGetCurrentConfiguration(a->decoder);
	config->outputFormat = FAAD_FMT_16BIT;
	config->dontUpSampleImplicitSBR = 1;
	if (!NeAACDecSetConfiguration(a->decoder, config) ||
	    NeAACDecInit2(a->decoder, a->demux.extradata,
			 a->demux.extradata_size, &rate, &channels) != 0)
		return -ENOTSUP;
	if (channels < 1 || channels > 2 || !rate || rate > 96000)
		return -ENOTSUP;
	if (a->rate && (rate != a->rate || channels != a->channels))
		return -ENOTSUP;
	a->rate = (unsigned int)rate;
	a->channels = channels;
	return 0;
}

static int interrupted(struct srgn_audio *a, unsigned int generation)
{
	int stop;
	pthread_mutex_lock(&a->mutex);
	stop = a->quit || generation != a->generation;
	pthread_mutex_unlock(&a->mutex);
	return stop;
}

static void sleep_tick(struct srgn_audio *a, unsigned int generation)
{
	struct timespec until;
	clock_gettime(CLOCK_MONOTONIC, &until);
	until.tv_nsec += 5000000;
	if (until.tv_nsec >= 1000000000) {
		until.tv_sec++;
		until.tv_nsec -= 1000000000;
	}
	pthread_mutex_lock(&a->mutex);
	if (!a->quit && generation == a->generation)
		pthread_cond_timedwait(&a->cond, &a->mutex, &until);
	pthread_mutex_unlock(&a->mutex);
}

static int update_clock(struct srgn_audio *a, unsigned int generation,
			int draining)
{
	long delay;
	uint64_t played;
	int state;

	if (!a->submitted_frames)
		return 0;
	errno = 0;
	delay = pcm_get_delay(a->pcm);
	if (delay < 0) {
		if (errno && errno != EPIPE)
			return -errno;
		delay = 0;
	}
	played = a->submitted_frames;
	if ((uint64_t)delay < played)
		played -= (uint64_t)delay;
	else
		played = 0;
	state = draining && !delay ? SRGN_AUDIO_DONE : SRGN_AUDIO_ACTIVE;
	pthread_mutex_lock(&a->mutex);
	if (generation == a->generation) {
		a->clock_us = a->origin_us + (int64_t)(played * 1000000 / a->rate);
		a->state = state;
	}
	pthread_mutex_unlock(&a->mutex);
	return state;
}

void srgn_audio_set_volume(struct srgn_audio *a, unsigned int percent)
{
	atomic_store(&a->volume, percent > 100 ? 100 : percent);
}

static int write_frames(struct srgn_audio *a, unsigned int generation,
			const int16_t *samples, unsigned int frames)
{
	unsigned int stalled = 0;
	while (frames) {
		int rc, error, progressed;
		unsigned int count = frames > 512 ? 512 : frames;
		if (interrupted(a, generation))
			return -ECANCELED;
		const int16_t *output = samples;
		int16_t scaled[512 * 2];
		unsigned int volume = atomic_load(&a->volume);
		if (volume < 100) {
			for (unsigned int i = 0; i < count * a->channels; ++i)
				scaled[i] = (int32_t)samples[i] * (int)volume / 100;
			output = scaled;
		}
		errno = 0;
		rc = pcm_writei(a->pcm, output, count);
		error = errno;
		progressed = rc > 0;
		if (rc > 0) {
			if ((unsigned int)rc > count)
				return -EIO;
			a->submitted_frames += (unsigned int)rc;
			samples += rc * a->channels;
			frames -= (unsigned int)rc;
			stalled = 0;
		} else if (error == EPIPE || error == ESTRPIPE) {
			/* NORESTART keeps tinyalsa from hiding dropped PCM from the clock. */
			if (pcm_prepare(a->pcm))
				return -EIO;
		} else if (rc < 0 && error != EAGAIN && error != EINTR) {
			return -(error ? error : EIO);
		}
		rc = update_clock(a, generation, 0);
		if (rc < 0)
			return rc;
		if (++stalled > 1000)
			return -ETIMEDOUT;
		if (frames && !progressed)
			sleep_tick(a, generation);
	}
	return 0;
}

static int64_t frame_position(struct srgn_audio *a, int64_t pts_us)
{
	/* Round absolute positions once; per-packet ceil loses samples at 44.1 kHz. */
	__int128 scaled = ((__int128)pts_us - a->origin_us) * a->rate;
	scaled += scaled >= 0 ? 500000 : -500000;
	scaled /= 1000000;
	if (scaled > INT64_MAX)
		return INT64_MAX;
	if (scaled < INT64_MIN)
		return INT64_MIN;
	return (int64_t)scaled;
}

static int write_silence_until(struct srgn_audio *a, unsigned int generation,
			       int64_t end_us)
{
	int16_t silence[512 * 2] = {0};
	int64_t end_frame = frame_position(a, end_us);
	while (end_frame > 0 && (uint64_t)end_frame > a->submitted_frames) {
		uint64_t frames = (uint64_t)end_frame - a->submitted_frames;
		int rc;
		rc = write_frames(a, generation, silence, frames > 512 ? 512 :
				  (unsigned int)frames);
		if (rc)
			return rc;
	}
	return 0;
}

static int play(struct srgn_audio *a, unsigned int generation, int64_t start_us)
{
	unsigned int index = 0;
	int rc = decoder_open(a);
	if (rc)
		return rc;
	a->origin_us = start_us;
	a->submitted_frames = 0;
	if (pcm_prepare(a->pcm))
		return -EIO;
	while (index < a->demux.samples_count &&
	       a->demux.samples[index].pts_us < start_us)
		index++;
	/* AAC filter overlap and prediction need history after every discontinuity. */
	index = index > 16 ? index - 16 : 0;
	for (; index < a->demux.samples_count; index++) {
		const uint8_t *data;
		uint32_t size;
		NeAACDecFrameInfo info;
		const int16_t *samples;
		uint64_t frames, skip;
		int64_t pts = a->demux.samples[index].pts_us;
		int64_t first_frame, end_frame;
		__int128 overlap;
		if (interrupted(a, generation))
			return -ECANCELED;
		if (mp4_read_sample(&a->demux, index, &data, &size))
			return -EIO;
		memset(&info, 0, sizeof(info));
		samples = NeAACDecDecode(a->decoder, &info, (unsigned char *)data, size);
		if (info.error)
			return -EBADMSG;
		if (!info.samples)
			continue;
		if (!samples || info.channels != a->channels ||
		    info.samplerate != a->rate ||
		    (info.object_type != LC && info.object_type != HE_AAC) ||
		    info.samples % a->channels)
			return -ENOTSUP;
		frames = info.samples / a->channels;
		if (frames > UINT_MAX)
			return -EOVERFLOW;
		first_frame = frame_position(a, pts);
		if (first_frame <= -(int64_t)frames || pts >= a->demux.duration_us)
			continue;
		rc = write_silence_until(a, generation,
			pts < a->demux.presentation_start_us ?
			a->demux.presentation_start_us : pts);
		if (rc)
			return rc;
		overlap = (__int128)a->submitted_frames - first_frame;
		if (overlap >= frames)
			continue;
		skip = overlap > 0 ? (uint64_t)overlap : 0;
		frames -= skip;
		samples += skip * a->channels;
		end_frame = frame_position(a, a->demux.duration_us);
		if (end_frame <= 0 || a->submitted_frames >= (uint64_t)end_frame)
			continue;
		if (frames > (uint64_t)end_frame - a->submitted_frames)
			frames = (uint64_t)end_frame - a->submitted_frames;
		rc = write_frames(a, generation, samples, (unsigned int)frames);
		if (rc)
			return rc;
	}
	if (!a->submitted_frames)
		return SRGN_AUDIO_DONE;
	for (unsigned int ticks = 0; ticks < 1000; ticks++) {
		if (interrupted(a, generation))
			return -ECANCELED;
		rc = update_clock(a, generation, 1);
		if (rc < 0 || rc == SRGN_AUDIO_DONE)
			return rc;
		sleep_tick(a, generation);
	}
	return -ETIMEDOUT;
}

static void *audio_thread(void *arg)
{
	struct srgn_audio *a = arg;
	pthread_mutex_lock(&a->mutex);
	while (!a->quit) {
		unsigned int generation;
		int running, rc;
		int64_t start_us;
		while (!a->quit && a->generation == a->acknowledged)
			pthread_cond_wait(&a->cond, &a->mutex);
		if (a->quit)
			break;
		generation = a->generation;
		running = a->running;
		start_us = a->requested_us;
		pthread_mutex_unlock(&a->mutex);
		pcm_stop(a->pcm);
		pthread_mutex_lock(&a->mutex);
		a->acknowledged = generation;
		pthread_cond_broadcast(&a->cond);
		pthread_mutex_unlock(&a->mutex);
		rc = running ? play(a, generation, start_us) : 0;
		pthread_mutex_lock(&a->mutex);
		if (generation == a->generation && running && rc != -ECANCELED) {
			a->state = rc < 0 ? rc : SRGN_AUDIO_DONE;
			a->running = 0;
		}
	}
	pthread_mutex_unlock(&a->mutex);
	pcm_stop(a->pcm);
	return NULL;
}

struct srgn_audio *srgn_audio_open(const char *path, unsigned int card,
				 unsigned int device)
{
	struct srgn_audio *a = calloc(1, sizeof(*a));
	struct pcm_config config = {0};
	mp4AudioSpecificConfig asc;
	pthread_condattr_t attr;
	int rc;
	if (!a)
		return NULL;
	atomic_init(&a->volume, 100);
	a->demux.fd = -1;
	rc = mp4_open_audio(&a->demux, path);
	if (rc) {
		rc = rc == MP4_ERR_NO_TRACK ? -ENODATA :
		     rc == MP4_ERR_IO ? -EIO : -EINVAL;
		goto fail;
	}
	memset(&asc, 0, sizeof(asc));
	if (NeAACDecAudioSpecificConfig(a->demux.extradata,
				     a->demux.extradata_size, &asc) < 0 ||
	    (asc.objectTypeIndex != LC && asc.objectTypeIndex != HE_AAC)) {
		rc = -ENOTSUP;
		goto fail;
	}
	rc = decoder_open(a);
	if (rc)
		goto fail;
	config.channels = a->channels;
	config.rate = a->rate;
	config.period_size = 512;
	config.period_count = 4;
	config.format = PCM_FORMAT_S16_LE;
	config.start_threshold = 1;
	config.avail_min = 1;
	a->pcm = pcm_open(card, device, PCM_OUT | PCM_NONBLOCK | PCM_NORESTART,
			  &config);
	if (!a->pcm || !pcm_is_ready(a->pcm)) {
		rc = -ENODEV;
		goto fail;
	}
	rc = pthread_mutex_init(&a->mutex, NULL);
	if (rc) {
		rc = -rc;
		goto fail;
	}
	pthread_condattr_init(&attr);
	pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	rc = pthread_cond_init(&a->cond, &attr);
	pthread_condattr_destroy(&attr);
	if (rc) {
		pthread_mutex_destroy(&a->mutex);
		rc = -rc;
		goto fail;
	}
	rc = pthread_create(&a->thread, NULL, audio_thread, a);
	if (rc) {
		pthread_cond_destroy(&a->cond);
		pthread_mutex_destroy(&a->mutex);
		rc = -rc;
		goto fail;
	}
	return a;
fail:
	if (a->pcm)
		pcm_close(a->pcm);
	if (a->decoder)
		NeAACDecClose(a->decoder);
	mp4_close(&a->demux);
	free(a);
	errno = -rc;
	return NULL;
}

int srgn_audio_start(struct srgn_audio *a, int64_t media_us)
{
	if (!a || media_us < 0)
		return -EINVAL;
	pthread_mutex_lock(&a->mutex);
	a->requested_us = media_us;
	a->clock_us = media_us;
	a->state = SRGN_AUDIO_WAIT;
	a->running = 1;
	a->generation++;
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->mutex);
	return 0;
}

int srgn_audio_pause(struct srgn_audio *a)
{
	if (!a)
		return -EINVAL;
	pthread_mutex_lock(&a->mutex);
	a->running = 0;
	a->requested_us = a->clock_us;
	a->generation++;
	pthread_cond_broadcast(&a->cond);
	while (!a->quit && a->acknowledged != a->generation)
		pthread_cond_wait(&a->cond, &a->mutex);
	pthread_mutex_unlock(&a->mutex);
	return 0;
}

int srgn_audio_resume(struct srgn_audio *a)
{
	int64_t clock_us;
	if (!a)
		return -EINVAL;
	pthread_mutex_lock(&a->mutex);
	clock_us = a->clock_us;
	pthread_mutex_unlock(&a->mutex);
	return srgn_audio_start(a, clock_us);
}

int srgn_audio_clock(struct srgn_audio *a, int64_t *media_us)
{
	int state;
	if (!a || !media_us)
		return -EINVAL;
	pthread_mutex_lock(&a->mutex);
	state = a->state;
	*media_us = a->clock_us;
	pthread_mutex_unlock(&a->mutex);
	return state;
}

void srgn_audio_close(struct srgn_audio *a)
{
	if (!a)
		return;
	pthread_mutex_lock(&a->mutex);
	a->quit = 1;
	pthread_cond_broadcast(&a->cond);
	pthread_mutex_unlock(&a->mutex);
	pthread_join(a->thread, NULL);
	pthread_cond_destroy(&a->cond);
	pthread_mutex_destroy(&a->mutex);
	pcm_close(a->pcm);
	NeAACDecClose(a->decoder);
	mp4_close(&a->demux);
	free(a);
}
