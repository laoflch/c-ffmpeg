#ifndef HOT_SWITCH_H
#define HOT_SWITCH_H

/*
 * 热切换独立管线（一期）：任务内软重建 + Logo/音轨/字幕在线切换。
 *
 * 设计要点（与既有推流管线隔离）：
 *   - 每个热切换任务由一个独立监督线程管理，每次"代"（generation）都创建
 *     全新的 TaskHandleProcessInfo / 解码器 / 滤镜 / 输出上下文，通过既有
 *     push2rtsp_sub_logo_thread 在独立工作线程中运行；
 *   - 切换命令只记录在监督线程的队列里，由监督线程在安全边界取消旧代、
 *     回收并启动新代，不改动旧管线的共享状态；
 *   - 未声明 hot_switch 的普通任务仍然走 push_task_thread 的旧路径，行为不变。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "complex_filter.h"
#include "s3_fetch.h"

typedef struct HotSwitchTask HotSwitchTask;

typedef struct HotSwitchParams {
    const char *input;
    const char *rtsp;
    const char *subtitle;
    const char *logo;
    bool logo_visible;
    int video_index;
    int audio_index;
    int subtitle_index;
    const char *subtitle_charenc;
    bool cuda;
    bool fade;
    int width;
    int height;
    enum AVCodecID video_codec_id;
    uint64_t duration_frames;
    uint64_t interval_frames;
    uint64_t present_frames;
    const S3Config *s3;
} HotSwitchParams;

/* 提交给监督线程的切换请求；-2 / -1 为"不变"哨兵，字符串用 set_* 区分"未提供" */
typedef struct HotSwitchSubmit {
    int audio_index;          /* -2 不变, -1 关闭音频, >=0 选择音轨索引 */
    int subtitle_index;       /* -2 不变, -1 关闭内嵌字幕, >=0 选择内嵌字幕索引 */
    bool set_subtitle;
    const char *subtitle;     /* "" 关闭外挂字幕，否则为本地路径 / http(s) / s3:// */
    const char *subtitle_charenc; /* NULL 不变 */
    bool set_logo;
    const char *logo;         /* 新 logo 图片路径或远程地址 */
    int logo_visible;         /* -1 不变, 0 隐藏, 1 显示 */
} HotSwitchSubmit;

typedef struct HotSwitchSnapshot {
    bool running;
    bool switching;
    int64_t total_duration;
    int64_t pass_duration;
    float handled_rate;
    int audio_index;
    int subtitle_index;
    char subtitle[1024];
    char subtitle_charenc[32];
    char logo[1024];
    bool logo_visible;
    char probe_state[16];        /* probing / ready / failed */
    char last_switch_state[16];  /* "" / queued / applied / failed */
    char last_switch_cmd[16];    /* tracks / audio / subtitle / logo */
    char last_switch_message[256];
    long long last_switch_at;
} HotSwitchSnapshot;

typedef struct HotSwitchResult {
    int exit_code;
    int64_t total_duration;
    int64_t pass_duration;
    float handled_rate;
    char error[256];
} HotSwitchResult;

/* 创建并启动监督线程（内部先探测轨道，再启动第一代管线） */
HotSwitchTask *hot_switch_create(const HotSwitchParams *params, char *err, size_t err_size);

/* 请求取消整个任务（幂等） */
void hot_switch_request_cancel(HotSwitchTask *hs);

/* 提交切换命令。返回 0 已入队，-1 忙（有命令处理中），-2 任务已结束 */
int hot_switch_submit(HotSwitchTask *hs, const HotSwitchSubmit *req, char *err, size_t err_size);

/* 阻塞等待监督线程结束（由任务线程调用） */
void hot_switch_wait(HotSwitchTask *hs, HotSwitchResult *out);

/* 读取当前状态快照（不阻塞） */
void hot_switch_get_snapshot(HotSwitchTask *hs, HotSwitchSnapshot *out);

/* 返回探测到的轨道 JSON（形如 {"video":[...],"audio":[...],"subtitle":[...]}），
 * 调用方负责 free；尚未探测完成时返回 NULL。 */
char *hot_switch_get_tracks_json(HotSwitchTask *hs);

/* 释放全部资源（需先 join 监督线程） */
void hot_switch_destroy(HotSwitchTask *hs);

#endif