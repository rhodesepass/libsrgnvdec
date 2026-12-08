#ifndef SRGNVDEC_AUDIO_H
#define SRGNVDEC_AUDIO_H

#include <stdint.h>

struct srgn_audio;

enum srgn_audio_state {
	SRGN_AUDIO_WAIT = 0,
	SRGN_AUDIO_ACTIVE = 1,
	SRGN_AUDIO_DONE = 2,
};

struct srgn_audio *srgn_audio_open(const char *path, unsigned int card,
				 unsigned int device);
int srgn_audio_start(struct srgn_audio *a, int64_t media_us);
int srgn_audio_pause(struct srgn_audio *a);
int srgn_audio_resume(struct srgn_audio *a);
/* Returns srgn_audio_state or a negative errno. DONE retains the final PTS. */
int srgn_audio_clock(struct srgn_audio *a, int64_t *media_us);
void srgn_audio_set_volume(struct srgn_audio *a, unsigned int percent);
void srgn_audio_close(struct srgn_audio *a);

#endif
