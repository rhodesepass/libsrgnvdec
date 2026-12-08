#ifndef SRGNVDEC_PLAYBACK_H
#define SRGNVDEC_PLAYBACK_H

#include <stdbool.h>
#include <stdint.h>

struct srgnvdec_playback;

struct srgnvdec_playback_config {
	bool audio;
	unsigned int card;
	unsigned int device;
};

/* open 不启动播放；音轨缺失、不支持或声卡故障会报告并回退到无声时钟。
 * wait 只能由一个显示线程调用；reset/pause 可由控制线程调用。
 * close 必须在 wait 线程退出后调用。NULL config 默认启用编入的音频。 */
int srgnvdec_playback_open(struct srgnvdec_playback **out, const char *path,
			 const struct srgnvdec_playback_config *config);
void srgnvdec_playback_close(struct srgnvdec_playback *playback);

/* PTS/duration 使用 movie 时间轴的微秒，duration=0 表示 edit 范围外帧。
 * 返回 0=显示，1=丢弃显示但仍归还帧，
 * -1=错误/取消；cancel 非零时中止，最长每 5ms 检查一次（不含声卡控制）。
 * 连续输入 PTS 不再递增代表循环：等前一帧结束后重置音频及时间轴。
 * seek 必须显式 reset，不能拿倒退检测代替 decoder/队列的清理。 */
int srgnvdec_playback_wait(struct srgnvdec_playback *playback,
			 int64_t pts_us, int64_t duration_us,
			 int (*cancel)(void *), void *arg);
/* 正常 EOS 时等待最后视频帧和音频尾部；stop 直接 close，不调用 finish。 */
int srgnvdec_playback_finish(struct srgnvdec_playback *playback,
			   int (*cancel)(void *), void *arg);
void srgnvdec_playback_reset(struct srgnvdec_playback *playback, int64_t media_us);
void srgnvdec_playback_pause(struct srgnvdec_playback *playback, bool paused);
int64_t srgnvdec_playback_position(struct srgnvdec_playback *playback);
void srgnvdec_playback_set_volume(struct srgnvdec_playback *playback, unsigned int percent);
bool srgnvdec_playback_has_audio(struct srgnvdec_playback *playback);

#endif
