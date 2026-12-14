#include <assert.h>
#include <srgnvdec/mp4_demux.h>

int main(void)
{
	struct mp4_sample samples[] = {
		{ .pts_us = 0, .presentation_duration_us = 16667, .sync = true },
		{ .pts_us = 16667, .presentation_duration_us = 16666 },
		{ .pts_us = 33333, .presentation_duration_us = 16667 },
		{ .pts_us = 116667, .presentation_duration_us = 16667 },
		{ .pts_us = 66667, .presentation_duration_us = 16666 },
		{ .pts_us = 50000, .presentation_duration_us = 16667 },
	};
	struct mp4_demux m = { .samples = samples, .samples_count = 6 };
	assert(mp4_startup_ordered_prefix(&m) == 3);
	samples[5].pts_us = 16667;
	assert(mp4_startup_ordered_prefix(&m) == 1);
	samples[5].pts_us = 0;
	assert(mp4_startup_ordered_prefix(&m) == 0);
	samples[5].pts_us = -1;
	assert(mp4_startup_ordered_prefix(&m) == 0);
	m.samples_count = 3;
	assert(mp4_startup_ordered_prefix(&m) == 3);
	samples[2].sync = true;
	assert(mp4_startup_ordered_prefix(&m) == 2);
	samples[1].presentation_duration_us = 0;
	assert(mp4_startup_ordered_prefix(&m) == 1);
	samples[0].sync = false;
	assert(mp4_startup_ordered_prefix(&m) == 0);
	samples[0].sync = true;
	m.presentation_start_us = 20000;
	assert(mp4_startup_ordered_prefix(&m) == 0);
	m.samples_count = 0;
	assert(mp4_startup_ordered_prefix(&m) == 0);
}
