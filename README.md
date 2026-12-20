# srgnvdec

基于 Allwinner cedrus 驱动（V4L2 stateless / request API）的视频解码库，支持
H.264 与 H.265，服务于 F1C200s 与 D1s 两个平台及其上层应用。

派生自 [v4l2-request-test](https://git.linuxtv.org/v4l2-request-test.git)
（Paul Kocialkowski, GPLv3）。

## 职责边界

高层 `stream.h` 输入普通 MP4 文件，低层接口输入 Access Unit；统一输出解码后帧的
dmabuf fd。DRM FB 导入、图层挂载和显示队列仍属于应用层职责。循环所需
的 sync sample 识别与 DPB 排空由库提供，何时回绕由应用决定；seek 的关键帧定位与
解码状态复位同样由库提供。`playback.h` 统一负责 PTS 定速、暂停和可选 AAC 音画同步，
应用负责控制操作及进度显示。

```
        ┌─ 应用（不在包内）────────────────────────┐
        │  FB 导入 · 层挂载 · 显示回收 · 循环播放     │
        └──────────────▲──────────────────────────┘
                       │ dmabuf fd + slot 生命周期
        ┌──────────────┴─── srgnvdec ──────────────────┐
        │ stream（MP4 会话、AU 投喂、DPB 出帧与借还）     │
        │                      ↓                         │
        │  mp4_demux → nalu →  h264_parser → h264_dpb   │
        │                  └→  hevc_parser → hevc_dpb   │
        │                          ↓  vdec_codec (vtable)│
        │              vdec_v4l2 (cedrus, request API)   │
        │                          ↓                     │
        │        vdec_pp (借帧模型 + 旋转/镜像编排)        │
        │                          ↓ (可选)              │
        │      rot_v4l2 (cedrus-rotate / sun8i-rotate)   │
        └───────────────────────────────────────────────┘
```

视频解码接口为同步阻塞模型，单帧在飞；音频启用时库内有一个解码/PCM 输出线程。

应用通常使用 `stream.h` 的高层接口：`srgnvdec_stream_open()` 完成 MP4
解封装、codec 识别与 SPS/VPS/PPS 解析并返回尺寸、参考帧需求和 AU 上限；调用方
按自身内存预算选定 capture 数后调用 `srgnvdec_stream_start()`。逐帧只需调用
`srgnvdec_stream_decode_sample()` 与 `srgnvdec_stream_next_output()`，NAL 切分、
slice 解析、DPB 和 V4L2 controls 均留在库内。应用在显示线程调用
`srgnvdec_playback_wait()` 定速；视频线程、循环投喂与显示回流仍由应用负责。

`mp4_demux.h`、codec parser/DPB 和 `vdec_v4l2.h` 继续作为低层接口保留，供
bring-up、fuzz 和需要自行喂 AU 的程序使用。FFmpeg 不属于本包依赖。

## 高层 stream 接口

启用 `SRGNVDEC_WITH_MP4` 后安装头文件 `<srgnvdec/stream.h>`。一次会话分成
probe 与 start 两段，类似先从 SPS/容器读出硬件参数，再按整机内存余量申请
buffer：

```
open(path) ──> 读取 info、安排内存预算 ──> start(config)
                                                │
                                                v
                                      attach_pp(identity 也调用)
                                                │
                                                v
                    decode_sample <──> next_output ──> frame_acquire
                          ▲                                   │
                          └─ reset(seek)          显示离屏后 release
                                                              │
                                                全部归还后 close
```

### 打开与 buffer 预算

`srgnvdec_stream_open()` 读取 MP4 样本表、配置记录及首幅图像的切片头。返回的
`info` 使用首幅图像实际引用的 SPS，指针由 stream 持有，`close()` 后失效。
首样本暂存在解封装缓冲区，播放时可直接使用。后续样本在每次提交给硬件前检查。

| 字段 | 含义与用法 |
|---|---|
| `coded_width/height` | 送给 cedrus 的 SPS 原始尺寸 |
| `display_width/height` | crop 后的可见尺寸，布局和旋转用这一组 |
| `max_ref_frames` | codec 参数集声明的最大参考帧数 |
| `reorder_depth` | DPB 可能押住的显示重排深度 |
| `capture_buffers` | 库给出的推荐 CAPTURE 数，通常直接作为 start 配置 |
| `capture_floor` | 当前码流所需 CAPTURE 槽位下限 |
| `sample_count` | MP4 视频 sample 数，下标范围为 `[0, sample_count)` |
| `max_au_size` | 本文件最大压缩 AU；`output_buffer_size` 必须不小于它 |
| `frame_duration_us` | 第一段 `stts` 推出的名义帧间隔，仅供缓冲/慢解码阈值参考 |
| `duration_us` | 编辑后视频轨道在 movie 时间轴上的终点 |

`srgnvdec_stream_start()` 才打开硬件并申请 V4L2 buffer：

- `capture_buffers` 应取 `[capture_floor, 32]`，默认用 `info.capture_buffers`。低于
  floor 时，`start` 返回 `SRGNVDEC_STREAM_LIMIT`。
- `output_buffers` 是 cedrus 的压缩 OUTPUT 队列深度，范围 `[1, 4]`；它不是显示
  帧池数量。
- `output_buffer_size >= info.max_au_size`，否则 start 直接失败。
- `video_path` 与 `media_path` 必须同时给出或同时为空；同时为空时自动寻找 cedrus
  video/media 设备。
- `slow_threshold_us` 仅控制慢解码日志，0 使用默认的 50 ms。
- `prefetch_nand_startup` 默认为 false。ePass D1s 主程序只对本进程首次成功启动的文件播放启用它。
  读完 sample 0 后，库按样本表预读最多 768 KiB 相邻数据，文件必须来自 UBIFS 或 ePass 的根 overlay。
  预读分块为 64 KiB，读完后线程退出，跳转或关闭流时取消并等待线程结束。

在 D1s 上，`srgnvdec_d1s_estimate_dma_bytes()` 按当前 Cedrus 驱动的 4 KiB 页估算
整组 NV12 图像、每幅图像的 MV 表、压缩 OUTPUT 池和解码工作区。H.264 的 MV 表
按宏块数及 direct_8x8_inference_flag 计算，HEVC 按 SPS 的实际 CTB 数计算。
最后一个缓冲区计数用于一次 G2D 翻转的输出池，直接显示时传 0。应用需为普通堆、
内核及同期运行的显示功能单独预留空间。

如果整机在 stream 之外还要预留显示、UI 或相机的内存，应用可下调
`capture_buffers`，但不得低于 `capture_floor`。启用真旋转时，显示占用转移到 PP
输出池；`srgnvdec_stream_attach_pp()` 的 `output_buffers` 是这张 PP 输出池的深度，
和 start 配置中的同名字段不是一回事。

最小初始化如下，省略错误路径中的 `close()`：

```c
struct srgnvdec_stream *stream = NULL;
const struct srgnvdec_stream_info *info;
struct srgnvdec_stream_config config = { 0 };
struct vdec_transform transform = { 0 };

if (srgnvdec_stream_open(&stream, path, &info) < 0)
	goto open_error;

config.capture_buffers = info->capture_buffers;
config.output_buffers = 2;
config.output_buffer_size = info->max_au_size;
if (srgnvdec_stream_start(stream, &config) < 0)
	goto start_error;

if (srgnvdec_stream_attach_pp(stream, &transform, 3) < 0)
	goto attach_error;
```

这里两个 buffer 数分别是 cedrus 压缩输入队列 2 格和真 PP 显示池 3 格。identity
直通时第三个参数不分配新 buffer，活动显示池就是 CAPTURE 池。

### 建立可显示帧池

start 后、首次借帧前必须调用一次 `srgnvdec_stream_attach_pp()`。不旋转时传
`{ .rot = 0, .hflip = false, .vflip = false }`；identity 是零成本直通，即使构建
时关闭 PP 也能成功。这样 DPB 的 `on_screen` 锁定和释放统一由
`frame_acquire/release` 完成，应用不直接操作 codec DPB。

attach 成功后再用以下接口导入 DRM FB：

```c
unsigned int count = srgnvdec_stream_output_count(stream);
struct vdec_out_geom geom;

srgnvdec_stream_output_geom(stream, &geom);
for (unsigned int i = 0; i < count; i++) {
	int dmabuf_fd = srgnvdec_stream_output_dmabuf(stream, i);
	/* 按 geom 与平台 modifier 建 FB；FB 下标与 vdec_frame.slot 相同。 */
}
```

`geom.rect_*` 是真正的可见窗口。旋转后 padding 可能落到左侧或上侧，DRM plane
的 source rect 必须使用它，不能固定从 `(0, 0)` 开始裁。

### 投喂、重排与借还

`decode_sample()` 的 sample 下标来自 MP4，不需要调用方自行读文件、切 NAL 或拼
AU。每成功处理一个 sample 后再递增下标；无 VCL 的 sample 返回 `SKIP`，也应递增。
推荐主循环骨架如下：

```c
int out = srgnvdec_stream_next_output(stream, false);

while (out < 0 && sample < info->sample_count) {
	int rc = srgnvdec_stream_decode_sample(stream, sample,
					       wait_capture, wait_arg);

	if (rc == SRGNVDEC_STREAM_AGAIN)
		break;
	if (rc == SRGNVDEC_STREAM_SOURCE_LOST)
		goto source_lost;
	if (rc < 0)
		goto decode_error;
	sample++;
	if (rc == SRGNVDEC_STREAM_OK)
		out = srgnvdec_stream_next_output(stream, false);
}

if (out >= 0) {
	struct vdec_frame *frame;

	for (;;) {
		frame = srgnvdec_stream_frame_acquire(stream, out);
		if (frame)
			break;
		if (errno != EAGAIN)
			goto display_error;
		wait_for_display_return();
		reclaim_displayed_frames();
	}

	/* frame->slot 对应预先导入的 FB。 */
	queue_for_display(frame);
}
```

`queue_for_display()` 不能立即 release；显示侧确认该帧离屏后，把 frame 送回解码
线程，再调用 `srgnvdec_stream_frame_release()`。

`wait_capture` 在 DPB 没有空闲 CAPTURE 槽时被调用。它通常回收显示线程已经退回的
帧；返回负值会让本次 decode 返回 `AGAIN`，sample 不得前进。库不会创建线程，也
不会替应用等待 vblank。

| 返回值 | 处理 |
|---|---|
| `OK` | sample 已解码，递增 sample 下标 |
| `SKIP` | sample 中没有 VCL，递增 sample 下标 |
| `AGAIN` | 暂无空闲槽，先回收显示帧，原 sample 重试 |
| `SOURCE_LOST` | MP4 sample 读取失败，例如文件被卸载；停止本会话 |
| `ERROR` | 容器、码流、硬件或调用次序错误；停止本会话 |

`next_output(false)` 只在满足重排深度时吐出 DPB slot；`next_output(true)` 强制
把仍押在 DPB 中的帧按显示顺序排空。返回小于 0 表示当前没有可输出帧，不是错误。

### GOP 边界与循环

循环播放不需要 reset，按下面的次序做，素材首帧应为 sync sample：

1. 用 `srgnvdec_stream_sample_is_sync()` 判断 sample。在投喂一个非首帧 sync
   sample 前，反复 `next_output(true)` 排空上一 GOP；只要仍有输出就先显示，
   sample 下标保持不变。
2. 到 EOS 后把 sample 下标设为 0，再反复 `next_output(true)` 排空最后一个 GOP。
3. 排空完成后从 sample 0 继续投喂。IDR/IRAP 会复位 POC，仍在屏上的旧帧由借帧
   锁保护，不会被新一轮覆盖。

如果在旧 GOP 未排空时先把 IDR/IRAP 喂进 DPB，POC 已经归零，旧帧可能排到新
IDR 后面，画面会在每个 GOP 边界短暂倒退。

### seek

`srgnvdec_stream_reset()` 丢掉全部解码状态：DPB 清空、参考链作废、POC 基准归零，
保留 `avcC`/`hvcC` 带来的参数集和已申请的 V4L2 buffer。复位后投喂的第一个 sample
必须是 sync sample，参考链从它重建。

sample 游标不在库内（`decode_sample()` 是显式传下标的），落点由调用方算：

```c
unsigned int target = srgnvdec_stream_sample_at_ms(stream, target_ms);
unsigned int sample = srgnvdec_stream_sync_sample_at_or_before(stream, target);

srgnvdec_stream_reset(stream);
/* 从 sample 起继续原来的主循环；显示时间基准 = sample_ms(sample) */
```

因此实际落点是目标时间之前最近的关键帧，不是精确帧。四个换算接口
（`sample_at_ms` / `sample_ms` / `duration_ms` / `sync_sample_at_or_before`）都建立
在恒定帧率假设上，理由见"容器范围"。

两点需要注意：

- `next_output()` 已经返回、但尚未 `frame_acquire()` 的槽位号在复位后失效，必须先
  丢掉。已经 `frame_acquire()` 的帧不受影响 —— 它们的槽位在复位后继续占位，画面
  因此在 seek 期间定格而不黑屏，显示侧照常 `frame_release()`。
- 复位后 DPB 是空的，`next_output()` 返回 -1，不需要额外排空。

库不碰 V4L2 队列：cedrus 是无状态解码器，没有要冲掉的内部状态，而 STREAMOFF 会
连带清掉 CAPTURE buffer 上的时间戳 —— 那正是驱动反查参考帧的依据。同理，DPB 的
时间戳计数器跨复位续着走，不归零。

seek 时应用先暂停 playback、排空自己的帧队列、等显示端回流，再 reset stream 和
`srgnvdec_playback_reset(playback, target_us)`，从 sync sample 解码并丢弃目标之前的帧，
最后恢复 playback。`sample_at_ms()` 按 PTS 查询展示帧，再回溯 sync sample。
自行喂 AU 的低层调用方用
`h264_dpb_reset()` / `hevc_dpb_reset()` 加 `h264_parser_reset_poc()` /
`hevc_parser_reset_poc()` 拼出同样的效果，区别是 DPB 的 `keep_on_screen` 位图要
自己维护（高层 stream 从借帧回调里自动记账）。

### 所有权与线程

- `frame_acquire()` 成功后，frame 与对应 dmabuf 由应用借用；显示确认离屏后才能
  `frame_release()`，不能在提交 atomic commit 后立刻释放。
- PP 输出池耗尽时 `frame_acquire()` 返回 `NULL` 且 `errno = EAGAIN`；回收旧显示帧
  后应重试同一个 DPB slot。其他 errno 按硬件或调用错误处理。
- 一个 stream 的 decode、DPB 出帧和 frame 借还应放在同一解码线程；显示线程只把
  已离屏的 frame 指针送回解码线程。若跨线程直接调用 stream API，调用方必须自行
  串行化。
- close 前应先停显示、归还全部 frame 并移除由这些 dmabuf 建立的 FB。

### 容器范围

内置 demuxer 面向普通、sample table 完整的 MP4 文件，只取第一个可用视频 track。
打开时逐块核对样本的起止位置，要求整个媒体块落在同一个 `mdat` 数据区内。
每条轨道给媒体区间目录、样本索引、PTS 排序临时空间和采样缓冲的峰值预算为
4 MiB。Linux 能读到 `MemAvailable` 时还会为系统保留预计 4 MiB，取更小的预算。
超限返回 `MP4_ERR_LIMIT`，视频会话将其映射为 `SRGNVDEC_STREAM_LIMIT`。
完整解析 `stts`、`ctts` v0/v1，支持单个正常速率的 `elst` 加可选前导空 edit，
不支持的复杂 edit 明确报错。`mp4_open_audio()` 读取首个音轨的 AAC-LC/ASC。
逐 sample 保留 DTS/PTS，`duration_us` 是解码时长，`presentation_duration_us`
按下一展示 PTS 和轨道终点计算；`vdec_frame.duration_us` 使用后者，编辑范围外为 0。
渐进式 MP4 可以在打开轨道前用 `mp4_set_sample_guard` 注册进程级回调，音视频线程在每次 pread 前调用它。回调返回非零时按源读取失败处理。在所有解码线程结束后清除回调。调用方负责保证索引完整、下载和缓存回收。普通文件超过 2 MiB 且未注册 `mp4_set_sample_guard` 时，顺序读取保留最近 1 MiB 热窗口并按 512 KiB 步长、256 KiB 对齐边界对更早区间执行 `POSIX_FADV_DONTNEED`，避免长视频页缓存挤占小内存设备的匿名堆或截断内核预读大 folio，同时为同文件交错音轨与循环回绕收尾留出共享缓存余量。目前不负责 fragmented MP4、网络协议、字幕或转码。非 MP4 或外部
实时 AU 来源应直接组合低层 `nalu`、parser/DPB 与 `vdec_v4l2` 接口。FFmpeg 后端
继续留在应用侧。

## 库内定速与 AAC 播放

`SRGNVDEC_WITH_AAC` 默认 OFF，关闭时不编译音频模块、不查找或链接 FAAD2/tinyalsa；
PTS 定速仍可使用。D1s 的 Buildroot `BR2_PACKAGE_SRGNVDEC_AAC=y` 选择 FAAD2 和
tinyalsa；F1C/prestable 构建保持关闭，显式开启会在 CMake 配置时报错。

FAAD2 2.11.2 上游声明 GPL-2.0-or-later，可用于本项目 GPL-3.0-or-later 构建。
上游与许可见 <https://github.com/knik0/faad2>；tinyalsa 使用 BSD-3-Clause。
音频支持 MP4 AAC-LC 及以 LC 为核心并由 FAAD2 识别的 SBR 扩展，单/双声道、S16_LE，采样率沿用解码输出；不包含重采样或
声道混音。声卡不支持该格式、音轨不支持或音频运行失败时记录诊断并退回无声时钟。
模拟通路/mixer 音量由板级配置负责，库不擅自修改全局 mixer。

```c
struct srgnvdec_playback *playback;
struct srgnvdec_playback_config config = { .audio = true, .card = 0, .device = 0 };
if (srgnvdec_playback_open(&playback, path, &config) < 0)
    return -1;
/* 每次获得展示帧后，使用帧携带的 PTS；非零返回仍需按所有权规则归还帧。 */
int action = srgnvdec_playback_wait(playback, frame->pts_us,
                                  frame->duration_us, cancelled, context);
if (action == 0)
    display(frame);
/* 正常 EOS 调 finish；取消时直接退出等待线程再 close。 */
srgnvdec_playback_finish(playback, cancelled, context);
srgnvdec_playback_close(playback);
```

- 首次 `wait` 才启动时间轴/音频；无声时使用 `CLOCK_MONOTONIC`，不逐帧累加舍入后的帧间隔。
- 有声时按已提交 PCM 帧数减 `pcm_get_delay()` 计算真实播放位置，视频跟随该位置。
  音轨先结束则在最终音频位置接续单调时钟。
- 等待每 5ms 检查取消；迟到帧返回 1 让调用方丢弃展示，保留必要视频参考解码。
  连续迟到时，无声播放在距上次交帧满当前帧时长后放行；以音频为主时钟时沿用 250ms 间隔。
  两种情况均按原 PTS 时间轴追赶。
- PTS 不再递增视为循环，等待视频末帧和完整音轨结束后重启时间轴；单帧循环也适用。
  要重新定位应显式调用 `reset`，不能用隐式循环替代 seek。
- 暂停丢弃声卡队列，恢复从冻结位置预滚 AAC 解码并裁剪 PCM；负 PTS priming、
  前导空 edit 和尾部 padding 都按整数采样位置处理，避免逐包微秒舍入造成掉样。
- 同一 playback 只允许一个 `wait` 调用线程。`pause/reset/position` 可由控制线程调用；
  `close` 必须等显示等待线程退出。帧归还仍遵守 stream 的单解码线程约束。

`srgnvdec_play` 默认启用已编入的音频；`--no-audio` 关闭，`--audio-card N` /
`--audio-device N` 选择 PCM 设备。`-f N` 显式强制帧率，并关闭音频。
0.3.0 扩展了公开帧/容器结构，动态库 SONAME 升到 1；调用方必须重新编译。

宿主机验证：

```sh
cmake -S . -B build-test -DSRGNVDEC_BUILD_TESTS=ON -DSRGNVDEC_WITH_AAC=OFF
cmake --build build-test
ctest --test-dir build-test --output-on-failure
# 需要宿主 FAAD2/tinyalsa 开发包与 ffmpeg；实际解码，PCM 设备由测试模拟。
sh tests/test_audio.sh
```

时间戳测试用 ffprobe 独立对比 CFR/VFR、B 帧、signed ctts、延迟音轨和编辑范围。
音频测试验证 44.1/48kHz、精确输出采样数、短写、EAGAIN、xrun、seek、暂停及排空。
这些宿主验证不代表 D1s 实际 DAC 出声或显示同步已经通过。

## codec 分层

`vdec_v4l2.c` 与具体 codec 解耦：它接收一块不透明的控制集内存和一张
CID/偏移/长度描述表，据此填充 `v4l2_ext_control`。新增 codec 即实现一个
`struct vdec_codec`：

```c
struct vdec_codec {
    unsigned int coded_pixfmt;      /* S264 / S265 */
    size_t ctrls_size;
    const struct vdec_ctrl_desc  *(*frame_table)(unsigned int *n);
    const struct vdec_ctrl_value *(*setup_table)(unsigned int *n);
    void (*set_slice_size)(void *ctrls, unsigned int size);
};
```

`vdec_open()` 时绑定，`vdec_decode()` 接收 `void *ctrls`。

H.264 与 H.265 的参考帧管理机制相互独立：

| | H.264 | H.265 |
|---|---|---|
| 参考管理 | 滑窗 + MMCO（增量演化） | RPS（每帧完整给出参考集合） |
| NAL 头 | 1 字节 | 2 字节 |
| uapi | 两代（5.4 pre-stable / stable） | 仅 stable |
| slice 偏移字段 | `header_bit_size` | `data_byte_offset` |

## 当前契约与限制

高层会话 API 使用 `srgnvdec_stream_*` 前缀。低层 C API 与 drm_app_neo 中的原始
实现保持一致（`vdec_open` / `vdec_decode` / `h264_dpb_*` 等符号未改名）。

已知限制（两个 codec 均适用）：

- MP4 每个视频样本须含一幅完整图像。当前实现每幅图像支持一个切片，首个样本
  或 seek 后的起播点须可独立解码。码流内更改几何或 DPB 预算需要新会话。
- H.264 支持逐行 8-bit 4:2:0 Baseline、Main 和 High 的 I/P/B 切片。
  HEVC 支持 8-bit 4:2:0 基础语法，允许 WPP 或 tile。自定义 HEVC scaling list、
  左侧或顶部裁切、多层扩展及多切片超出当前播放路径的能力。
- `SRGNVDEC_STREAM_UNSUPPORTED` 表示素材特性超出支持范围，
  `SRGNVDEC_STREAM_LIMIT` 表示资源超过预算。长度前缀、参数集或切片头损坏会返回
  解析错误。宏块和 CTU 的熵编码数据由硬件解码，驱动通过 V4L2 报告的错误会终止播放。
- 显示走借帧模型：高层调用 `srgnvdec_stream_attach_pp()` 声明一次变换(identity
  也要，零成本)，之后用 `srgnvdec_stream_frame_acquire(dpb_slot)` 借可显示帧、
  离屏后用 `srgnvdec_stream_frame_release()` 归还。低层对应接口为
  `vdec_pp_attach()` 与 `vdec_frame_acquire/release()`。
  释放**时机**归调用方(显示侧回流决定),库内不等待、不内置押帧深度。
- CAPTURE 像素格式为编译期配置（`VDEC_CAP_PIXFMT`），FB 的 DRM modifier 必须
  与之匹配。
- seek 为关键帧粒度：`srgnvdec_stream_reset()` 之后投喂的第一个 sample 必须是
  sync sample，落点因此是目标时间之前最近的关键帧。

以上未完成项列入后续演进计划。

## 后处理（旋转/镜像）

变换语义:**先顺时针旋转 rot∈{0,90,180,270},再在输出坐标系镜像**;
`hflip&&vflip` 归一化为 rot+180。两个硬件后端由 `rot_v4l2` 统一,
`vdec_pp_attach` 按后端能力自动编排:

| | cedrus-rotate（F1C, VE SDROT） | sun8i-rotate（D1/T113, G2D） |
|---|---|---|
| 格式 | ST12 两端 | NV12 linear 两端 |
| 组合能力 | 单镜像仅配 0/180(镜像+90/270 是未验证的硬件 op6/7,驱动拒) | 任意组合单趟 |
| 单镜像+90/270 | **库内拆两趟**:pass1 纯旋转(1 格池) → pass2 纯镜像 | 单趟 |
| 输入行距 | 须满足 ALIGN(可见宽,32)==解码 bpl,否则 attach 报错 | 对齐比解码细(16 vs 32),库自动按解码 bpl 整行喂,内容落点经 `rect` 回报 |

要点:

- `struct vdec_frame` 的 `rect_*` 是有效内容窗口——对齐 padding 参与变换后可能
  落在任意一边,显示侧必须按 rect 裁窗(SetPlane 的 src 坐标)。
- rot 会话的 ctrl 状态 per-fd 跨会话保持,open 时先清镜像位再设实值。
- CAPTURE 权威几何在 S_CTRL 之后用 G_FMT 读(sun8i 的 S_CTRL(ROTATE) 会重算
  capture 格式),同时满足其"角度先于 REQBUFS"的约束。
- 环境变量 `SRGNVDEC_ROT_FORCE_2PASS=1` 在单趟后端上强制两趟,用于编排逻辑的
  等价性测试(F1C 两趟路径可借 D1s 硬件验证)。
- 内核侧前置修复:上游 sun8i-rotate 的 CAPTURE 队列 `min_queued_buffers = 2`,
  单 buffer 同步用法下 vb2 永不开流、device_run 永不调度、DQBUF 永等——已在
  0016 补丁里改为 1(一次任务只消费一个输出 buffer,没有硬件理由要 2)。
- 两趟代价:每帧 2 次旋转任务(与解码共用 VE/G2D),外加 1 格全尺寸中间 buffer。

## 平台配置

| | F1C200s + 5.4.99 | D1s + 7.x |
|---|---|---|
| `SRGNVDEC_UAPI` | `prestable`（包内自带头副本） | `stable`（内核头提供） |
| CAPTURE 格式 | `SUNXI_TILED_NV12` (ST12) | `NV12` |
| DRM modifier | `ALLWINNER_TILED` | `LINEAR` |
| `SRGNVDEC_WITH_PP` | `ON`（cedrus-rotate / VE SDROT） | `ON`（sun8i-rotate / G2D） |

两个平台各自只有一条零拷贝路径：F1C 上 cedrus 仅输出 MB32 tiled 且显示侧仅接受
tiled；D1s 上 cedrus 可输出多种格式，但 DE2 mixer 不支持 `ALLWINNER_TILED`，
只能走 LINEAR NV12。因此 CAPTURE 格式应由调用方按显示侧需求声明；仅凭解码侧
ENUM_FMT 选择会导致 AddFB2 失败或花屏。

uapi 版本为编译期配置：两代 stateless H.264 的控制结构体布局不同，无法在运行期
切换。选项按 uapi 命名而非按板型命名。

## 构建配置机制

包内不生成 config.h，构建分支仅通过两种方式表达：

1. 源文件选择（`h264_ctrls_54.c` vs `h264_ctrls_stable.c`、mp4、pp）。
2. `target_compile_definitions(... PUBLIC ...)`：宏定义随导出 target 写入
   `srgnvdecTargets.cmake`，`find_package` 的调用方自动继承；pkg-config 路径由
   `srgnvdec.pc` 的 Cflags 携带相同的 `-D`。

导出四个宏：`SRGNVDEC_UAPI_PRESTABLE`、`SRGNVDEC_HAVE_MP4`、
`SRGNVDEC_HAVE_H265`、`SRGNVDEC_HAVE_PP`。版本号通过 `srgnvdec_version()` 函数
获取。

配置一致性由三层机制保证：

- 头文件中的 uapi 分支无默认值，宏缺失时直接 `#error`，防止未定义宏在 `#if`
  中被静默当作 0。
- 库导出 `srgnvdec_abi_ok()` 供运行期核对，覆盖"宏已定义但与库编译时不一致"
  的情况。
- 库与工具均以 `-Wundef` 编译，捕获宏名拼写错误。

接入方若自行定义过 `EPASS_PLATFORM_F1C` 等平台宏，应删除并改用包提供的宏。

## 构建

```bash
cmake -S . -B build-d1s -DSRGNVDEC_UAPI=stable \
  -DSRGNVDEC_WITH_H265=ON -DSRGNVDEC_WITH_PP=ON
cmake -S . -B build-f1c -DSRGNVDEC_UAPI=prestable \
  -DSRGNVDEC_WITH_PP=ON
cmake --build build-d1s -j
cmake --build build-f1c -j
```

| 选项 | 默认 | 说明 |
|---|---|---|
| `SRGNVDEC_UAPI` | `stable` | `prestable`(5.4) / `stable`(5.11+) |
| `SRGNVDEC_WITH_MP4` | `ON` | 编入 ISO-BMFF 解封装 |
| `SRGNVDEC_WITH_H265` | `OFF` | 编入 H.265/HEVC（要求 `UAPI=stable`） |
| `SRGNVDEC_WITH_PP` | `OFF` | 编入旋转/镜像后处理 |
| `SRGNVDEC_BUILD_TOOLS` | `ON` | 编 `srgnvdec_play`（需 libdrm；缺失时仅编宿主机模式） |
| `SRGNVDEC_BUILD_FUZZ` | `OFF` | 编 libFuzzer target（需 clang） |

外部项目引用：

```cmake
find_package(srgnvdec REQUIRED)
target_link_libraries(yourapp PRIVATE srgnvdec::srgnvdec)
```

不使用 CMake 时：

```bash
cc $(pkg-config --cflags srgnvdec) foo.c $(pkg-config --libs srgnvdec)
```

## srgnvdec_play

参考播放器：按 MP4 内的帧率解码上屏，支持循环，Ctrl-C 干净退出。H.264 与
H.265 按容器内 codec 自动分流。

```bash
srgnvdec_play file.mp4                # 播一遍
srgnvdec_play --loop  file.mp4        # 无限循环
srgnvdec_play --loop=3 file.mp4       # 播 3 遍
srgnvdec_play -H file.mp4             # 仅宿主机仿真，不碰硬件

  -l, --loop[=N]   循环 N 遍；不带值 = 无限（默认 1 遍）
  -f, --fps N      覆盖 MP4 内的帧率
  -n, --frames N   总共解 N 帧后停止（跨轮累计）
  -p, --plane N    DRM plane 序号（默认 0 = video 层）
  -H, --host       仅宿主机仿真：解析头 + DPB 重排验证
  -v, --verbose    上屏前先跑仿真，打印每帧 frame_num/poc/显示序
  -w N / -s N      dump 原始 NV12 到 /tmp/vdec_frame_%u.raw
```

`-H`/`-v` 打印每帧的 `frame_num/poc/slice_type` 与显示序，可与 `ffprobe` 的
pts 表对照验证重排。

循环播放不重置 DPB：素材以 IDR 开头，上一轮排空后仅剩 `on_screen` 锁定的槽位，
下一轮 IDR 分配空闲槽时自然避开，保证回绕瞬间屏上帧不被覆写；POC/frame_num 由
IDR 复位。

## H.265 实现要点

cedrus HEVC 路径的若干非显而易见的约束，实现与移植时需注意：

1. OUTPUT 宽高必须为 SPS 原值，不做 32 对齐。驱动将 `src_fmt` 宽高直接写入
   `DEC_PIC_SIZE`，硬件据此判断图像边界的隐式 CTB 划分；对齐后会导致边缘 CTB
   语法解释错位、CABAC 失步。H.264 路径的几何来自 SPS MB 数，不适用此规则。
2. DPB 时间戳必须为 1000 的倍数。引擎按 ns 拆解 `timeval`，`tv_usec` 仅有 µs
   粒度；非整倍数会导致内核 `vb2_find_buffer` 反查参考帧失败且驱动静默跳过。
3. uapi 的 `chroma_offset_lX` 为 7.4.7.3 的重建值而非语法元素，需按
   `Clip3(-128,127, delta − ((128×ChromaWeight) >> ChromaLog2WeightDenom) + 128)`
   重建；luma offset 为直接编码，无此步骤。
4. `ENTRY_POINT_OFFSETS` 为动态数组控制，不能经 request 提交（`elems` 不更新，
   与 `slice_params.num_entry_point_offsets` 对账失败返回 `-ERANGE`），需改用
   `S_EXT_CTRLS`。
5. `column_width_minus1`/`row_height_minus1` 为派生值而非语法元素。tiles 关闭时
   也需按 6.5.1 填充（整幅图一个 tile）：仅开 WPP 时驱动同样经 `write_tiles`
   用它们计算 `TILE_END_CTB`。

entry point offsets 按含 EPB 的原始字节域原样透传（硬件自行去 EPB，与 ffmpeg
软解的处理方式不同）。

## Fuzz

见 [fuzz/README.md](fuzz/README.md)。解析器仅处理字节流、与硬件无关，可在
宿主机运行。

```bash
CC=clang cmake -S . -B build-fuzz -DSRGNVDEC_BUILD_FUZZ=ON -DSRGNVDEC_BUILD_TOOLS=OFF
cmake --build build-fuzz -j
VDEC_FUZZ_BIN_DIR=$PWD/build-fuzz/fuzz ./fuzz/run.sh h264 600
```

## buildroot

`package/srgnvdec/`，开发期通过 `local.mk` 的 `SRGNVDEC_OVERRIDE_SRCDIR`
直接使用本地源码树。

## 后续演进

按优先级：

1. **`VDEC_BUF_IMPORT` + `vdec_probe()`** — 调用方传入常驻 dmabuf 池，包内仅
   QBUF/DQBUF，消除反复 REQBUFS 造成的 CMA 碎片；`probe` 读 SPS 确定池深。
2. ~~借还模型~~ — 已完成（`vdec_frame_acquire/release` + `vdec_dpb_ops` 回调表,
   显示语义移出调用方;统一 PP 管线一并落地,见下方"后处理"一节）。
3. ~~MP4 demux/AU 高层会话~~ — 已完成（`srgnvdec_stream_*`，FFmpeg 后端仍在
   应用侧）。
4. **运行时格式协商** — ENUM_FMT 探测 + 调用方声明 `want_fourcc`，取消格式的
   编译期分流。
5. ~~codec ops 抽象~~ — 已完成。
6. ~~H.265~~ — 已完成（parser + DPB + ctrls，D1s 硬解全片验证，含 WPP）。
7. **多 slice 组帧** — 支持多 slice/tile 码流。
8. **scaling_list_data** — 解析并填充 `scaling_matrix`，取消 flat 矩阵限制。
9. ~~逐 sample 时间戳~~ — 已完成（stts/ctts/elst、展示时长及库内 PTS 定速）。

## 头文件依赖约束

`h264_ctrls.h` 仅前向声明 `struct vdec_h264_ctrls`、不包含 `vdec.h`；
`vdec_v4l2.h` 同样自带 `#error` 守卫而非包含 `vdec.h`。这是刻意设计：
`vdec_v4l2.c` 需要同时包含 `<linux/videodev2.h>`，而系统头中的 stateless
结构体与 5.4 自带副本同名不同布局，不能进入同一编译单元。修改这两个头的
include 关系前需确认此约束仍成立。
