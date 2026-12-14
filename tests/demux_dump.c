#include "mp4_demux.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	struct mp4_demux m;
	if (argc != 3)
		return 2;
	int ret = !strcmp(argv[1], "audio") ? mp4_open_audio(&m, argv[2]) : mp4_open(&m, argv[2]);
	if (ret)
		return ret == MP4_ERR_LIMIT ? 3 : 1;
	for (unsigned int i = 0; i < m.samples_count; i++) {
		const struct mp4_sample *s = &m.samples[i];
		printf("%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 "\n",
		       s->dts_us, s->pts_us, s->duration_us,
		       s->presentation_duration_us, m.duration_us, m.presentation_start_us);
	}
	mp4_close(&m);
	return 0;
}
