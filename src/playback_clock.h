#ifndef SRGNVDEC_PLAYBACK_CLOCK_H
#define SRGNVDEC_PLAYBACK_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

struct playback_clock {
	int64_t media;
	int64_t mono;
	bool paused;
};

static inline int64_t playback_clock_position(const struct playback_clock *c,
					     int64_t now)
{
	return c->media + (c->paused ? 0 : now - c->mono);
}

static inline void playback_clock_anchor(struct playback_clock *c,
					 int64_t media, int64_t now)
{
	c->media = media;
	c->mono = now;
}

static inline void playback_clock_pause(struct playback_clock *c, bool paused,
					int64_t now)
{
	playback_clock_anchor(c, playback_clock_position(c, now), now);
	c->paused = paused;
}

#endif
