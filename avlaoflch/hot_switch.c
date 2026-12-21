/*
 * 热切换独立管线（一期：任务内软重建）。
 *
 * 每个热切换任务 = 一个监督线程 + 若干"代"独立推流管线：
 *   - 每一代都通过既有 push2rtsp_sub_logo_thread 在专属工作线程中运行，
 *     拥有独立的 TaskHandleProcessInfo、解码器、滤镜图与 RTSP 输出连接；
 *   - 切换命令由 HTTP 线程入队，监督线程完成资源准备（下载/校验），
 *     然后取消旧代、join、回收旧代全部资源，再以新参数启动新一代，
 *     并通过 control->resume_seek_ms 从旧代进度位置续播；
 *   - 与普通任务之间没有共享可变状态，普通任务仍走原 push_task_thread 路径。
 */
#include "hot_switch.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>

#include "push_stream_thread.h"

/* 2x2 全透明 RGBA PNG：logo_visible=false 时替代真实 logo 叠加（视觉不可见） */
static const unsigned char k_hidden_logo_png[] = {
    137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 2,
    0, 0, 0, 2, 8, 6, 0, 0, 0, 114, 182, 13, 36, 0, 0, 0, 11, 73, 68, 65, 84,
    120, 156, 99, 96, 64, 7, 0, 0, 18, 0, 1, 119, 241, 250, 0, 0, 0, 0, 0, 73,
    69, 78, 68, 174, 66, 96, 130
};

typedef struct HsGenArg {
    HotSwitchTask *hs;
    TaskHandleProcessInfo *info;
    AVFrame *logo_frame;
    char input[2048];
    char rtsp[1024];
    int video_index;
    int audio_index;
    int subtitle_index;
    char subtitle_path[1024];
    char subtitle_charenc[32];
    bool cuda;
    bool fade;
    int width;
    int height;
    enum AVCodecID video_codec_id;
    uint64_t duration_frames;
    uint64_t interval_frames;
    uint64_t present_frames;
} HsGenArg;

typedef struct HsPrepared {
    int audio_index;
    int subtitle_index;
    char subtitle_req[1024];
    char subtitle_eff[1024];
    char subtitle_charenc[32];
    char logo_req[1024];
    char logo_eff[1024];
    bool logo_visible;
    char new_sub_tmp[256];
    char new_logo_tmp[256];
    char cmd_name[16];
} HsPrepared;

struct HotSwitchTask {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t sup_tid;
    bool sup_started;
    bool finished;
    int exit_code;
    bool cancel_req;

    /* 创建时固定的参数 */
    char input[2048];
    char rtsp[1024];
    int video_index;
    bool cuda;
    bool fade;
    int width;
    int height;
    enum AVCodecID video_codec_id;
    uint64_t duration_frames;
    uint64_t interval_frames;
    uint64_t present_frames;
    const S3Config *s3;

    /* 运行期可切换参数（监督线程是唯一写者，旧代 join 后才更新） */
    int audio_index;
    int subtitle_index;
    char subtitle_req[1024];
    char subtitle_eff[1024];
    char subtitle_charenc[32];
    char logo_req[1024];
    char logo_eff[1024];
    bool logo_visible;
    char hidden_logo_path[256];
    char sub_tmp[256];
    char logo_tmp[256];

    /* 待处理命令 */
    bool pending;
    HotSwitchSubmit pending_req;

    /* 当前代 */
    pthread_t gen_tid;
    bool gen_active;
    bool gen_done;
    int gen_ret;
    TaskHandleProcessInfo *gen_info;

    /* 进度快照 */
    int64_t total_duration;
    int64_t pass_duration;
    float handled_rate;
    bool switching;

    /* 最近一次切换结果 */
    char last_state[16];
    char last_cmd[16];
    char last_msg[256];
    long long last_at;

    /* 轨道探测 */
    char probe_state[16];
    char *tracks_json;
    bool probe_ok;
    int audio_ids[64];
    int n_audio_ids;
    int subtitle_ids[64];
    int n_subtitle_ids;

    char error[256];
};

static void hs_copy(char *dst, size_t dst_size, const char *src)
{
    snprintf(dst, dst_size, "%s", src ? src : "");
}

static void hs_free_info(TaskHandleProcessInfo *info)
{
    if (!info)
        return;
    if (info->encodec_para)
        av_free(info->encodec_para);
    if (info->push_rtsp_para)
        av_free(info->push_rtsp_para);
    task_handle_process_info_free(info);
}

static void hs_record_switch(HotSwitchTask *hs, const char *state,
                             const char *cmd, const char *msg)
{
    pthread_mutex_lock(&hs->lock);
    hs_copy(hs->last_state, sizeof(hs->last_state), state);
    hs_copy(hs->last_cmd, sizeof(hs->last_cmd), cmd);
    hs_copy(hs->last_msg, sizeof(hs->last_msg), msg);
    hs->last_at = (long long)time(NULL);
    hs->switching = strcmp(state, "queued") == 0 || strcmp(state, "applying") == 0;
    pthread_mutex_unlock(&hs->lock);
}

/* ---------------- 简易动态字符串（拼探测 JSON） ---------------- */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} hs_sb;

static void hs_sb_init(hs_sb *sb)
{
    sb->cap = 1024;
    sb->len = 0;
    sb->buf = malloc(sb->cap);
    if (sb->buf)
        sb->buf[0] = '\0';
}

static void hs_sb_printf(hs_sb *sb, const char *fmt, ...)
{
    if (!sb->buf)
        return;
    for (;;) {
        va_list ap;
        size_t avail = sb->cap - sb->len;
        va_start(ap, fmt);
        int n = vsnprintf(sb->buf + sb->len, avail, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;
        if ((size_t)n < avail) {
            sb->len += (size_t)n;
            return;
        }
        size_t ncap = sb->cap * 2 + (size_t)n + 64;
        char *nb = realloc(sb->buf, ncap);
        if (!nb)
            return;
        sb->buf = nb;
        sb->cap = ncap;
    }
}

static void hs_sb_json_str(hs_sb *sb, const char *s)
{
    if (!s) {
        hs_sb_printf(sb, "\"\"");
        return;
    }
    hs_sb_printf(sb, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\')
            hs_sb_printf(sb, "\\%c", *p);
        else if (*p == '\n')
            hs_sb_printf(sb, "\\n");
        else if (*p == '\r')
            hs_sb_printf(sb, "\\r");
        else if (*p == '\t')
            hs_sb_printf(sb, "\\t");
        else if (*p < 0x20)
            hs_sb_printf(sb, "\\u%04x", *p);
        else
            hs_sb_printf(sb, "%c", *p);
    }
    hs_sb_printf(sb, "\"");
}

static const char *hs_meta(const AVStream *st, const char *key)
{
    const AVDictionaryEntry *e = av_dict_get(st->metadata, key, NULL, 0);
    return (e && e->value) ? e->value : "";
}

/* ---------------- 轨道探测 ---------------- */

static void hs_probe_tracks(HotSwitchTask *hs)
{
    AVFormatContext *fmt = NULL;
    AVDictionary *opts = NULL;
    int ret;

    if (!strncmp(hs->input, "rtsp", 4))
        av_dict_set(&opts, "rtsp_transport", "tcp", 0);
    av_dict_set(&opts, "timeout", "15000000", 0);

    ret = avformat_open_input(&fmt, hs->input, NULL, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        av_log(NULL, AV_LOG_WARNING, "hot_switch: probe open input failed: %d\n", ret);
        pthread_mutex_lock(&hs->lock);
        hs_copy(hs->probe_state, sizeof(hs->probe_state), "failed");
        pthread_cond_broadcast(&hs->cond);
        pthread_mutex_unlock(&hs->lock);
        return;
    }
    ret = avformat_find_stream_info(fmt, NULL);
    if (ret < 0) {
        av_log(NULL, AV_LOG_WARNING, "hot_switch: probe find_stream_info failed: %d\n", ret);
        avformat_close_input(&fmt);
        pthread_mutex_lock(&hs->lock);
        hs_copy(hs->probe_state, sizeof(hs->probe_state), "failed");
        pthread_cond_broadcast(&hs->cond);
        pthread_mutex_unlock(&hs->lock);
        return;
    }

    hs_sb sb;
    hs_sb_init(&sb);
    int n_audio = 0, n_sub = 0, n_video = 0;
    int audio_ids[64], sub_ids[64];
    int n_audio_ids = 0, n_sub_ids = 0;

    hs_sb_printf(&sb, "{\"video\":[");
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream *st = fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
            continue;
        if (n_video++)
            hs_sb_printf(&sb, ",");
        hs_sb_printf(&sb, "{\"index\":%u,\"codec\":", i);
        hs_sb_json_str(&sb, avcodec_get_name(st->codecpar->codec_id));
        hs_sb_printf(&sb, ",\"width\":%d,\"height\":%d,\"language\":",
                     st->codecpar->width, st->codecpar->height);
        hs_sb_json_str(&sb, hs_meta(st, "language"));
        hs_sb_printf(&sb, ",\"title\":");
        hs_sb_json_str(&sb, hs_meta(st, "title"));
        hs_sb_printf(&sb, "}");
    }
    hs_sb_printf(&sb, "],\"audio\":[");
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream *st = fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        if (n_audio++)
            hs_sb_printf(&sb, ",");
        if (n_audio_ids < 64)
            audio_ids[n_audio_ids++] = (int)i;
        hs_sb_printf(&sb, "{\"index\":%u,\"codec\":", i);
        hs_sb_json_str(&sb, avcodec_get_name(st->codecpar->codec_id));
        hs_sb_printf(&sb, ",\"channels\":%d,\"sample_rate\":%d,\"language\":",
                     st->codecpar->ch_layout.nb_channels,
                     st->codecpar->sample_rate);
        hs_sb_json_str(&sb, hs_meta(st, "language"));
        hs_sb_printf(&sb, ",\"title\":");
        hs_sb_json_str(&sb, hs_meta(st, "title"));
        hs_sb_printf(&sb, "}");
    }
    hs_sb_printf(&sb, "],\"subtitle\":[");
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream *st = fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            continue;
        if (n_sub++)
            hs_sb_printf(&sb, ",");
        if (n_sub_ids < 64)
            sub_ids[n_sub_ids++] = (int)i;
        hs_sb_printf(&sb, "{\"index\":%u,\"codec\":", i);
        hs_sb_json_str(&sb, avcodec_get_name(st->codecpar->codec_id));
        hs_sb_printf(&sb, ",\"language\":");
        hs_sb_json_str(&sb, hs_meta(st, "language"));
        hs_sb_printf(&sb, ",\"title\":");
        hs_sb_json_str(&sb, hs_meta(st, "title"));
        hs_sb_printf(&sb, "}");
    }
    hs_sb_printf(&sb, "]}");

    avformat_close_input(&fmt);

    pthread_mutex_lock(&hs->lock);
    free(hs->tracks_json);
    hs->tracks_json = sb.buf;
    hs->probe_ok = true;
    memcpy(hs->audio_ids, audio_ids, sizeof(int) * (size_t)n_audio_ids);
    hs->n_audio_ids = n_audio_ids;
    memcpy(hs->subtitle_ids, sub_ids, sizeof(int) * (size_t)n_sub_ids);
    hs->n_subtitle_ids = n_sub_ids;
    hs_copy(hs->probe_state, sizeof(hs->probe_state), "ready");
    pthread_cond_broadcast(&hs->cond);
    pthread_mutex_unlock(&hs->lock);
}

static bool hs_list_contains(const int *ids, int n, int v)
{
    for (int i = 0; i < n; i++)
        if (ids[i] == v)
            return true;
    return false;
}

/* ---------------- 代管线 ---------------- */

static void *hs_gen_thread(void *arg)
{
    HsGenArg *ga = arg;
    HotSwitchTask *hs = ga->hs;
    AVFrame *lf = ga->logo_frame;

    int rc = push2rtsp_sub_logo_thread(ga->input, ga->video_index, ga->audio_index,
                                       ga->subtitle_index, ga->subtitle_path, &lf,
                                       ga->rtsp, ga->cuda, ga->fade,
                                       ga->duration_frames, ga->interval_frames,
                                       ga->present_frames, ga->info);
    if (lf)
        av_frame_free(&lf);

    pthread_mutex_lock(&hs->lock);
    hs->gen_ret = rc;
    hs->gen_done = true;
    pthread_cond_broadcast(&hs->cond);
    pthread_mutex_unlock(&hs->lock);

    av_free(ga);
    return NULL;
}

static int hs_launch_generation(HotSwitchTask *hs, int64_t resume_ms,
                                char *err, size_t err_size)
{
    TaskHandleProcessInfo *info = task_handle_process_info_alloc();
    if (!info) {
        snprintf(err, err_size, "task info alloc failed");
        return -1;
    }
    info->video_codec_id = hs->video_codec_id;
    info->width = hs->width;
    info->height = hs->height;
    info->control->subtitle_time_offset = 0;
    info->control->task_cancel = false;
    info->control->resume_seek_ms = resume_ms;
    info->encodec_para->v_gop_size = 120;
    info->encodec_para->v_max_b_frames = 5;
    info->encodec_para->aq_min = 60;
    info->encodec_para->aq_max = 60;

    const char *logo_use = hs->logo_visible ? hs->logo_eff : hs->hidden_logo_path;
    AVRational tb = {0}, fr = {0};
    AVFrame *lf = get_frame_from_jpeg_or_png_file2(logo_use, &tb, &fr);
    if (!lf) {
        hs_free_info(info);
        snprintf(err, err_size, "无法加载 Logo: %s", logo_use);
        return -1;
    }

    HsGenArg *ga = av_mallocz(sizeof(*ga));
    if (!ga) {
        av_frame_free(&lf);
        hs_free_info(info);
        snprintf(err, err_size, "out of memory");
        return -1;
    }
    ga->hs = hs;
    ga->info = info;
    ga->logo_frame = lf;
    hs_copy(ga->input, sizeof(ga->input), hs->input);
    hs_copy(ga->rtsp, sizeof(ga->rtsp), hs->rtsp);
    ga->video_index = hs->video_index;
    ga->audio_index = hs->audio_index;
    ga->subtitle_index = hs->subtitle_index;
    hs_copy(ga->subtitle_path, sizeof(ga->subtitle_path), hs->subtitle_eff);
    hs_copy(ga->subtitle_charenc, sizeof(ga->subtitle_charenc), hs->subtitle_charenc);
    ga->cuda = hs->cuda;
    ga->fade = hs->fade;
    ga->width = hs->width;
    ga->height = hs->height;
    ga->video_codec_id = hs->video_codec_id;
    ga->duration_frames = hs->duration_frames;
    ga->interval_frames = hs->interval_frames;
    ga->present_frames = hs->present_frames;
    info->control->subtitle_charenc = ga->subtitle_charenc;

    pthread_mutex_lock(&hs->lock);
    hs->gen_info = info;
    hs->gen_done = false;
    hs->gen_ret = -1;
    hs->gen_active = true;
    pthread_mutex_unlock(&hs->lock);

    int rc = pthread_create(&hs->gen_tid, NULL, hs_gen_thread, ga);
    if (rc != 0) {
        pthread_mutex_lock(&hs->lock);
        hs->gen_active = false;
        hs->gen_info = NULL;
        pthread_mutex_unlock(&hs->lock);
        av_frame_free(&lf);
        hs_free_info(info);
        av_free(ga);
        snprintf(err, err_size, "could not create pipeline thread: %d", rc);
        return -1;
    }
    av_log(NULL, AV_LOG_INFO, "hot_switch: generation started (audio=%d sub_idx=%d sub='%s' logo_visible=%d resume=%" PRId64 "ms)\n",
           ga->audio_index, ga->subtitle_index, ga->subtitle_path, hs->logo_visible, resume_ms);
    return 0;
}

/* ---------------- 切换命令准备 ---------------- */

static int hs_prepare_initial(HotSwitchTask *hs, char *err, size_t err_size)
{
    if (hs->subtitle_req[0]) {
        char tmp[256] = {0}, ferr[256] = {0};
        int rc = s3_fetch_to_temp(hs->s3, hs->subtitle_req, ".ass",
                                  tmp, sizeof(tmp), ferr, sizeof(ferr));
        if (rc < 0) {
            snprintf(err, err_size, "字幕获取失败: %s", ferr[0] ? ferr : "unknown");
            return -1;
        }
        if (rc == 1) {
            hs_copy(hs->subtitle_eff, sizeof(hs->subtitle_eff), tmp);
            hs_copy(hs->sub_tmp, sizeof(hs->sub_tmp), tmp);
        }
        struct stat st;
        if (stat(hs->subtitle_eff, &st) != 0 || st.st_size <= 0) {
            snprintf(err, err_size, "字幕文件不可读或为空: %s", hs->subtitle_eff);
            return -1;
        }
    }
    if (hs->logo_req[0]) {
        char tmp[256] = {0}, ferr[256] = {0};
        int rc = s3_fetch_to_temp(hs->s3, hs->logo_req, ".png",
                                  tmp, sizeof(tmp), ferr, sizeof(ferr));
        if (rc < 0) {
            snprintf(err, err_size, "Logo 获取失败: %s", ferr[0] ? ferr : "unknown");
            return -1;
        }
        if (rc == 1) {
            hs_copy(hs->logo_eff, sizeof(hs->logo_eff), tmp);
            hs_copy(hs->logo_tmp, sizeof(hs->logo_tmp), tmp);
        }
        if (access(hs->logo_eff, R_OK) != 0) {
            snprintf(err, err_size, "Logo 文件不可读: %s", hs->logo_eff);
            return -1;
        }
    }
    return 0;
}

static int hs_prepare_cmd(HotSwitchTask *hs, const HotSwitchSubmit *cmd,
                          HsPrepared *prep, char *err, size_t err_size)
{
    memset(prep, 0, sizeof(*prep));
    prep->audio_index = hs->audio_index;
    prep->subtitle_index = hs->subtitle_index;
    hs_copy(prep->subtitle_req, sizeof(prep->subtitle_req), hs->subtitle_req);
    hs_copy(prep->subtitle_eff, sizeof(prep->subtitle_eff), hs->subtitle_eff);
    hs_copy(prep->subtitle_charenc, sizeof(prep->subtitle_charenc), hs->subtitle_charenc);
    hs_copy(prep->logo_req, sizeof(prep->logo_req), hs->logo_req);
    hs_copy(prep->logo_eff, sizeof(prep->logo_eff), hs->logo_eff);
    prep->logo_visible = hs->logo_visible;

    snprintf(prep->cmd_name, sizeof(prep->cmd_name), "%s", "tracks");
    bool multi = (cmd->audio_index != -2) + (cmd->set_subtitle || cmd->subtitle_index != -2);

    if (cmd->audio_index != -2) {
        if (cmd->audio_index < -1) {
            snprintf(err, err_size, "invalid audio_index: %d", cmd->audio_index);
            return -1;
        }
        if (cmd->audio_index >= 0 && hs->probe_ok &&
            !hs_list_contains(hs->audio_ids, hs->n_audio_ids, cmd->audio_index)) {
            snprintf(err, err_size, "audio stream index %d not found", cmd->audio_index);
            return -1;
        }
        prep->audio_index = cmd->audio_index;
    }

    if (cmd->set_subtitle && cmd->subtitle_index != -2) {
        snprintf(err, err_size, "subtitle and subtitle_index are mutually exclusive");
        return -1;
    }

    if (cmd->set_subtitle) {
        if (!cmd->subtitle || cmd->subtitle[0] == '\0') {
            /* 关闭外挂字幕 */
            prep->subtitle_req[0] = '\0';
            prep->subtitle_eff[0] = '\0';
            prep->subtitle_index = -1;
        } else {
            char tmp[256] = {0};
            char ferr[256] = {0};
            int frc = s3_fetch_to_temp(hs->s3, cmd->subtitle, ".ass",
                                       tmp, sizeof(tmp), ferr, sizeof(ferr));
            if (frc < 0) {
                snprintf(err, err_size, "字幕获取失败: %s", ferr[0] ? ferr : "unknown");
                return -1;
            }
            const char *eff = (frc == 1) ? tmp : cmd->subtitle;
            struct stat st;
            if (stat(eff, &st) != 0 || st.st_size <= 0) {
                snprintf(err, err_size, "字幕文件不可读或为空: %s", eff);
                if (frc == 1)
                    unlink(tmp);
                return -1;
            }
            hs_copy(prep->subtitle_req, sizeof(prep->subtitle_req), cmd->subtitle);
            hs_copy(prep->subtitle_eff, sizeof(prep->subtitle_eff), eff);
            if (frc == 1)
                hs_copy(prep->new_sub_tmp, sizeof(prep->new_sub_tmp), tmp);
            prep->subtitle_index = -1;
        }
        snprintf(prep->cmd_name, sizeof(prep->cmd_name), "%s", "subtitle");
    } else if (cmd->subtitle_index != -2) {
        if (cmd->subtitle_index < -1) {
            snprintf(err, err_size, "invalid subtitle_index: %d", cmd->subtitle_index);
            return -1;
        }
        if (cmd->subtitle_index >= 0 && hs->probe_ok &&
            !hs_list_contains(hs->subtitle_ids, hs->n_subtitle_ids, cmd->subtitle_index)) {
            snprintf(err, err_size, "subtitle stream index %d not found", cmd->subtitle_index);
            return -1;
        }
        prep->subtitle_index = cmd->subtitle_index;
        if (cmd->subtitle_index >= 0) {
            /* 切内嵌字幕时自动关闭外挂字幕 */
            prep->subtitle_req[0] = '\0';
            prep->subtitle_eff[0] = '\0';
        }
        snprintf(prep->cmd_name, sizeof(prep->cmd_name), "%s", "subtitle");
    }

    if (cmd->subtitle_charenc && cmd->subtitle_charenc[0]) {
        if (strlen(cmd->subtitle_charenc) >= sizeof(prep->subtitle_charenc)) {
            snprintf(err, err_size, "subtitle_charenc too long");
            return -1;
        }
        hs_copy(prep->subtitle_charenc, sizeof(prep->subtitle_charenc), cmd->subtitle_charenc);
    }

    if (cmd->set_logo) {
        if (!cmd->logo || cmd->logo[0] == '\0') {
            snprintf(err, err_size, "logo path is empty");
            return -1;
        }
        char tmp[256] = {0};
        char ferr[256] = {0};
        int frc = s3_fetch_to_temp(hs->s3, cmd->logo, ".png",
                                   tmp, sizeof(tmp), ferr, sizeof(ferr));
        if (frc < 0) {
            snprintf(err, err_size, "Logo 获取失败: %s", ferr[0] ? ferr : "unknown");
            return -1;
        }
        const char *eff = (frc == 1) ? tmp : cmd->logo;
        AVRational tb = {0}, fr = {0};
        AVFrame *test = get_frame_from_jpeg_or_png_file2(eff, &tb, &fr);
        if (!test) {
            if (frc == 1)
                unlink(tmp);
            snprintf(err, err_size, "无法加载 Logo: %s", eff);
            return -1;
        }
        av_frame_free(&test);
        hs_copy(prep->logo_req, sizeof(prep->logo_req), cmd->logo);
        hs_copy(prep->logo_eff, sizeof(prep->logo_eff), eff);
        if (frc == 1)
            hs_copy(prep->new_logo_tmp, sizeof(prep->new_logo_tmp), tmp);
        if (cmd->logo_visible < 0)
            prep->logo_visible = true; /* 换了新图默认显示 */
        snprintf(prep->cmd_name, sizeof(prep->cmd_name), "%s", "logo");
    }

    if (cmd->logo_visible == 0 || cmd->logo_visible == 1) {
        if (cmd->logo_visible == 0)
            prep->logo_visible = false;
        else
            prep->logo_visible = true;
        if (!cmd->set_logo && !(cmd->audio_index != -2) && cmd->subtitle_index == -2 && !cmd->set_subtitle)
            snprintf(prep->cmd_name, sizeof(prep->cmd_name), "%s", "logo");
    }

    (void)multi;
    return 0;
}

static void hs_free_submit(HotSwitchSubmit *req)
{
    free((char *)req->subtitle);
    free((char *)req->subtitle_charenc);
    free((char *)req->logo);
    memset(req, 0, sizeof(*req));
}

/* ---------------- 监督线程 ---------------- */

static void hs_finish(HotSwitchTask *hs, int exit_code, const char *err)
{
    pthread_mutex_lock(&hs->lock);
    hs->finished = true;
    hs->exit_code = exit_code;
    if (err && err[0])
        hs_copy(hs->error, sizeof(hs->error), err);
    pthread_cond_broadcast(&hs->cond);
    pthread_mutex_unlock(&hs->lock);
}

static void *hs_supervisor(void *arg)
{
    HotSwitchTask *hs = arg;
    int64_t resume_ms = 0;
    int exit_code = 0;
    char final_err[256] = {0};
    int reconnect_retries = 0;

    char init_err[256] = {0};
    if (hs_prepare_initial(hs, init_err, sizeof(init_err)) < 0) {
        av_log(NULL, AV_LOG_ERROR, "hot_switch: initial resource prepare failed: %s\n", init_err);
        snprintf(final_err, sizeof(final_err), "%s", init_err);
        exit_code = AVERROR_EXTERNAL;
        goto done;
    }

    hs_probe_tracks(hs);

    for (;;) {
        if (hs_launch_generation(hs, resume_ms, final_err, sizeof(final_err)) < 0) {
            exit_code = AVERROR_EXTERNAL;
            break;
        }

        bool restart = false;
        for (;;) {
            HotSwitchSubmit cmd;
            bool has_cmd = false;
            bool canceled = false;
            bool gdone = false;

            pthread_mutex_lock(&hs->lock);
            while (!hs->gen_done && !hs->cancel_req && !hs->pending) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 100 * 1000 * 1000;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec++;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&hs->cond, &hs->lock, &ts);
                if (hs->gen_info) {
                    if (hs->gen_info->total_duration > 0)
                        hs->total_duration = hs->gen_info->total_duration;
                    if (hs->gen_info->pass_duration > hs->pass_duration)
                        hs->pass_duration = hs->gen_info->pass_duration;
                    if (hs->gen_info->handled_rate > hs->handled_rate)
                        hs->handled_rate = hs->gen_info->handled_rate;
                }
            }
            if (hs->gen_info) {
                if (hs->gen_info->total_duration > 0)
                    hs->total_duration = hs->gen_info->total_duration;
                if (hs->gen_info->pass_duration > hs->pass_duration)
                    hs->pass_duration = hs->gen_info->pass_duration;
                if (hs->gen_info->handled_rate > hs->handled_rate)
                    hs->handled_rate = hs->gen_info->handled_rate;
            }
            canceled = hs->cancel_req;
            gdone = hs->gen_done;
            if (hs->pending) {
                cmd = hs->pending_req;
                hs->pending = false;
                memset(&hs->pending_req, 0, sizeof(hs->pending_req));
                has_cmd = true;
            }
            pthread_mutex_unlock(&hs->lock);

            if (has_cmd) {
                HsPrepared prep;
                char perr[256] = {0};
                if (hs_prepare_cmd(hs, &cmd, &prep, perr, sizeof(perr)) < 0) {
                    if (prep.new_sub_tmp[0])
                        unlink(prep.new_sub_tmp);
                    if (prep.new_logo_tmp[0])
                        unlink(prep.new_logo_tmp);
                    const char *cname = cmd.audio_index != -2 ? "audio" :
                                        (cmd.set_subtitle || cmd.subtitle_index != -2) ? "subtitle" : "logo";
                    av_log(NULL, AV_LOG_WARNING, "hot_switch: command rejected: %s\n", perr);
                    hs_record_switch(hs, "failed", cname, perr);
                    hs_free_submit(&cmd);
                    continue; /* 旧代仍在运行 */
                }

                /* 准备成功：纯音轨切换优先尝试“音频原地切换”。
                 * 保持当前视频/滤镜/编码器和 RTSP 输出会话不变，只替换音频解码链，
                 * 避免整代软重建带来的 RTSP TEARDOWN/ANNOUNCE 空窗；不兼容或失败时
                 * 再走下面的整代重建路径。 */
                bool audio_only = prep.audio_index != hs->audio_index &&
                                  prep.audio_index >= 0 && hs->audio_index >= 0 &&
                                  prep.subtitle_index == hs->subtitle_index &&
                                  strcmp(prep.subtitle_eff, hs->subtitle_eff) == 0 &&
                                  !prep.new_sub_tmp[0] &&
                                  strcmp(prep.logo_eff, hs->logo_eff) == 0 &&
                                  !prep.new_logo_tmp[0] &&
                                  prep.logo_visible == hs->logo_visible;
                if (audio_only && hs->gen_info && !hs->gen_done) {
                    TaskHandleProcessControl *ctl = hs->gen_info->control;
                    __atomic_store_n(&ctl->audio_switch_index, prep.audio_index, __ATOMIC_RELAXED);
                    __atomic_store_n(&ctl->audio_switch_ret, -1, __ATOMIC_RELAXED);
                    __atomic_store_n(&ctl->audio_switch_done, 0, __ATOMIC_RELEASE);
                    __atomic_store_n(&ctl->audio_switch_req, 1, __ATOMIC_RELEASE);
                    av_log(NULL, AV_LOG_INFO, "hot_switch: trying in-place audio switch -> %d\n",
                           prep.audio_index);
                    bool done = false;
                    for (int wait_ms = 0; wait_ms < 5000; wait_ms += 5) {
                        if (__atomic_load_n(&ctl->audio_switch_done, __ATOMIC_ACQUIRE)) {
                            done = true;
                            break;
                        }
                        bool gd, cc;
                        pthread_mutex_lock(&hs->lock);
                        gd = hs->gen_done;
                        cc = hs->cancel_req;
                        pthread_mutex_unlock(&hs->lock);
                        if (gd || cc)
                            break;
                        usleep(5000);
                    }
                    int swret = __atomic_load_n(&ctl->audio_switch_ret, __ATOMIC_ACQUIRE);
                    if (done && swret == 0) {
                        hs->audio_index = prep.audio_index;
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "applied(in-place): audio=%d subtitle_index=%d subtitle='%s' logo_visible=%d",
                                 hs->audio_index, hs->subtitle_index, hs->subtitle_req,
                                 hs->logo_visible ? 1 : 0);
                        hs_record_switch(hs, "applied", prep.cmd_name, msg);
                        av_log(NULL, AV_LOG_INFO, "hot_switch: %s\n", msg);
                        hs_free_submit(&cmd);
                        continue; /* 当前代继续推流，不重启管线 */
                    }
                    if (!done)
                        __atomic_store_n(&ctl->audio_switch_req, 0, __ATOMIC_RELEASE);
                    av_log(NULL, AV_LOG_WARNING,
                           "hot_switch: in-place audio switch unavailable/failed (done=%d ret=%d), rebuild generation\n",
                           done ? 1 : 0, swret);
                }

                /* 准备成功：纯字幕切换优先尝试“字幕原地切换”。
                 * 保持视频解码/编码器和 RTSP 输出会话不变，避免 lalserver 旧订阅连接
                 * 被新发布会话换源后出现 RTP 序列号/时间轴/POC 跳变（HEVC 解码报错）。 */
                bool sub_only = (prep.subtitle_index != hs->subtitle_index ||
                                 strcmp(prep.subtitle_eff, hs->subtitle_eff) != 0 ||
                                 strcmp(prep.subtitle_charenc, hs->subtitle_charenc) != 0 ||
                                 prep.new_sub_tmp[0] != '\0') &&
                                prep.audio_index == hs->audio_index &&
                                strcmp(prep.logo_eff, hs->logo_eff) == 0 &&
                                !prep.new_logo_tmp[0] &&
                                prep.logo_visible == hs->logo_visible;
                if (sub_only && hs->gen_info && !hs->gen_done &&
                    strlen(prep.subtitle_eff) < 512 &&
                    strlen(prep.subtitle_charenc) < 64) {
                    TaskHandleProcessControl *ctl = hs->gen_info->control;
                    snprintf(ctl->sub_switch_path, sizeof(ctl->sub_switch_path), "%s", prep.subtitle_eff);
                    snprintf(ctl->sub_switch_charenc, sizeof(ctl->sub_switch_charenc), "%s", prep.subtitle_charenc);
                    __atomic_store_n(&ctl->sub_switch_index, prep.subtitle_index, __ATOMIC_RELAXED);
                    __atomic_store_n(&ctl->sub_switch_ret, -1, __ATOMIC_RELAXED);
                    __atomic_store_n(&ctl->sub_switch_done, 0, __ATOMIC_RELEASE);
                    __atomic_store_n(&ctl->sub_switch_req, 1, __ATOMIC_RELEASE);
                    av_log(NULL, AV_LOG_INFO,
                           "hot_switch: trying in-place subtitle switch -> %d ('%s')\n",
                           prep.subtitle_index, prep.subtitle_eff);
                    bool done = false;
                    for (int wait_ms = 0; wait_ms < 5000; wait_ms += 5) {
                        if (__atomic_load_n(&ctl->sub_switch_done, __ATOMIC_ACQUIRE)) {
                            done = true;
                            break;
                        }
                        bool gd, cc;
                        pthread_mutex_lock(&hs->lock);
                        gd = hs->gen_done;
                        cc = hs->cancel_req;
                        pthread_mutex_unlock(&hs->lock);
                        if (gd || cc)
                            break;
                        usleep(5000);
                    }
                    int swret = __atomic_load_n(&ctl->sub_switch_ret, __ATOMIC_ACQUIRE);
                    if (done && swret == 0) {
                        if (prep.new_sub_tmp[0]) {
                            if (hs->sub_tmp[0])
                                unlink(hs->sub_tmp);
                            hs_copy(hs->sub_tmp, sizeof(hs->sub_tmp), prep.new_sub_tmp);
                        } else if (strcmp(prep.subtitle_eff, hs->subtitle_eff) != 0) {
                            if (hs->sub_tmp[0])
                                unlink(hs->sub_tmp);
                            hs->sub_tmp[0] = '\0';
                        }
                        hs->subtitle_index = prep.subtitle_index;
                        hs_copy(hs->subtitle_req, sizeof(hs->subtitle_req), prep.subtitle_req);
                        hs_copy(hs->subtitle_eff, sizeof(hs->subtitle_eff), prep.subtitle_eff);
                        hs_copy(hs->subtitle_charenc, sizeof(hs->subtitle_charenc), prep.subtitle_charenc);
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "applied(in-place): audio=%d subtitle_index=%d subtitle='%s' logo_visible=%d",
                                 hs->audio_index, hs->subtitle_index, hs->subtitle_req,
                                 hs->logo_visible ? 1 : 0);
                        hs_record_switch(hs, "applied", prep.cmd_name, msg);
                        av_log(NULL, AV_LOG_INFO, "hot_switch: %s\n", msg);
                        hs_free_submit(&cmd);
                        continue;
                    }
                    if (!done)
                        __atomic_store_n(&ctl->sub_switch_req, 0, __ATOMIC_RELEASE);
                    av_log(NULL, AV_LOG_WARNING,
                           "hot_switch: in-place subtitle switch unavailable/failed (done=%d ret=%d), rebuild generation\n",
                           done ? 1 : 0, swret);
                }

                /* 准备成功：纯 Logo 切换（换图或显示/隐藏）优先尝试“Logo 原地切换”。
                 * 视频线程仅重建滤镜图，编码器与 RTSP 发布会话保持不变。 */
                bool logo_only = (strcmp(prep.logo_eff, hs->logo_eff) != 0 ||
                                  prep.new_logo_tmp[0] != '\0' ||
                                  prep.logo_visible != hs->logo_visible) &&
                                 prep.audio_index == hs->audio_index &&
                                 prep.subtitle_index == hs->subtitle_index &&
                                 strcmp(prep.subtitle_eff, hs->subtitle_eff) == 0 &&
                                 !prep.new_sub_tmp[0];
                const char *logo_use = prep.logo_visible ? prep.logo_eff : hs->hidden_logo_path;
                if (logo_only && hs->gen_info && !hs->gen_done &&
                    strlen(logo_use) > 0 && strlen(logo_use) < 1024) {
                    TaskHandleProcessControl *ctl = hs->gen_info->control;
                    snprintf(ctl->logo_switch_path, sizeof(ctl->logo_switch_path), "%s", logo_use);
                    __atomic_store_n(&ctl->logo_switch_ret, -1, __ATOMIC_RELAXED);
                    __atomic_store_n(&ctl->logo_switch_done, 0, __ATOMIC_RELEASE);
                    __atomic_store_n(&ctl->logo_switch_req, 1, __ATOMIC_RELEASE);
                    av_log(NULL, AV_LOG_INFO,
                           "hot_switch: trying in-place logo switch visible=%d path='%s'\n",
                           prep.logo_visible ? 1 : 0, logo_use);
                    bool done = false;
                    for (int wait_ms = 0; wait_ms < 5000; wait_ms += 5) {
                        if (__atomic_load_n(&ctl->logo_switch_done, __ATOMIC_ACQUIRE)) {
                            done = true;
                            break;
                        }
                        bool gd, cc;
                        pthread_mutex_lock(&hs->lock);
                        gd = hs->gen_done;
                        cc = hs->cancel_req;
                        pthread_mutex_unlock(&hs->lock);
                        if (gd || cc)
                            break;
                        usleep(5000);
                    }
                    int swret = __atomic_load_n(&ctl->logo_switch_ret, __ATOMIC_ACQUIRE);
                    if (done && swret == 0) {
                        if (prep.new_logo_tmp[0]) {
                            if (hs->logo_tmp[0])
                                unlink(hs->logo_tmp);
                            hs_copy(hs->logo_tmp, sizeof(hs->logo_tmp), prep.new_logo_tmp);
                        } else if (strcmp(prep.logo_eff, hs->logo_eff) != 0) {
                            if (hs->logo_tmp[0])
                                unlink(hs->logo_tmp);
                            hs->logo_tmp[0] = '\0';
                        }
                        hs_copy(hs->logo_req, sizeof(hs->logo_req), prep.logo_req);
                        hs_copy(hs->logo_eff, sizeof(hs->logo_eff), prep.logo_eff);
                        hs->logo_visible = prep.logo_visible;
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "applied(in-place): audio=%d subtitle_index=%d subtitle='%s' logo_visible=%d",
                                 hs->audio_index, hs->subtitle_index, hs->subtitle_req,
                                 hs->logo_visible ? 1 : 0);
                        hs_record_switch(hs, "applied", prep.cmd_name, msg);
                        av_log(NULL, AV_LOG_INFO, "hot_switch: %s\n", msg);
                        hs_free_submit(&cmd);
                        continue;
                    }
                    if (!done)
                        __atomic_store_n(&ctl->logo_switch_req, 0, __ATOMIC_RELEASE);
                    av_log(NULL, AV_LOG_WARNING,
                           "hot_switch: in-place logo switch unavailable/failed (done=%d ret=%d), rebuild generation\n",
                           done ? 1 : 0, swret);
                }

                /* 准备成功：停止旧代并回收 */
                TaskHandleProcessInfo *old_info = hs->gen_info;
                if (old_info)
                    old_info->control->task_cancel = true;
                pthread_join(hs->gen_tid, NULL);

                pthread_mutex_lock(&hs->lock);
                if (old_info) {
                    if (old_info->total_duration > 0)
                        hs->total_duration = old_info->total_duration;
                    if (old_info->pass_duration > hs->pass_duration)
                        hs->pass_duration = old_info->pass_duration;
                    if (old_info->handled_rate > hs->handled_rate)
                        hs->handled_rate = old_info->handled_rate;
                }
                hs->gen_info = NULL;
                hs->gen_active = false;
                pthread_mutex_unlock(&hs->lock);
                hs_free_info(old_info);

                /* 切换参数与临时文件 */
                bool sub_changed = strcmp(prep.subtitle_eff, hs->subtitle_eff) != 0 ||
                                   prep.new_sub_tmp[0];
                if (sub_changed) {
                    if (hs->sub_tmp[0])
                        unlink(hs->sub_tmp);
                    hs_copy(hs->sub_tmp, sizeof(hs->sub_tmp), prep.new_sub_tmp);
                }
                bool logo_changed = strcmp(prep.logo_eff, hs->logo_eff) != 0 ||
                                    prep.new_logo_tmp[0];
                if (logo_changed) {
                    if (hs->logo_tmp[0])
                        unlink(hs->logo_tmp);
                    hs_copy(hs->logo_tmp, sizeof(hs->logo_tmp), prep.new_logo_tmp);
                }

                hs->audio_index = prep.audio_index;
                hs->subtitle_index = prep.subtitle_index;
                hs_copy(hs->subtitle_req, sizeof(hs->subtitle_req), prep.subtitle_req);
                hs_copy(hs->subtitle_eff, sizeof(hs->subtitle_eff), prep.subtitle_eff);
                hs_copy(hs->subtitle_charenc, sizeof(hs->subtitle_charenc), prep.subtitle_charenc);
                hs_copy(hs->logo_req, sizeof(hs->logo_req), prep.logo_req);
                hs_copy(hs->logo_eff, sizeof(hs->logo_eff), prep.logo_eff);
                hs->logo_visible = prep.logo_visible;

                resume_ms = hs->pass_duration / 1000;
                reconnect_retries = 0;
                char msg[256];
                snprintf(msg, sizeof(msg), "applied: audio=%d subtitle_index=%d subtitle='%s' logo_visible=%d",
                         hs->audio_index, hs->subtitle_index, hs->subtitle_req,
                         hs->logo_visible ? 1 : 0);
                hs_record_switch(hs, "applied", prep.cmd_name, msg);
                av_log(NULL, AV_LOG_INFO, "hot_switch: %s\n", msg);
                hs_free_submit(&cmd);
                restart = true;
                break;
            }

            if (canceled) {
                TaskHandleProcessInfo *old_info = hs->gen_info;
                if (old_info && !gdone)
                    old_info->control->task_cancel = true;
                pthread_join(hs->gen_tid, NULL);
                pthread_mutex_lock(&hs->lock);
                if (old_info) {
                    if (old_info->total_duration > 0)
                        hs->total_duration = old_info->total_duration;
                    if (old_info->pass_duration > hs->pass_duration)
                        hs->pass_duration = old_info->pass_duration;
                    if (old_info->handled_rate > hs->handled_rate)
                        hs->handled_rate = old_info->handled_rate;
                }
                hs->gen_info = NULL;
                hs->gen_active = false;
                pthread_mutex_unlock(&hs->lock);
                hs_free_info(old_info);
                exit_code = 0;
                goto done;
            }

            if (gdone) {
                pthread_join(hs->gen_tid, NULL);
                TaskHandleProcessInfo *old_info = hs->gen_info;
                int rc = hs->gen_ret;
                bool got_progress = old_info && old_info->handled_rate > 0.0f;
                int64_t total = old_info ? old_info->total_duration : 0;
                pthread_mutex_lock(&hs->lock);
                if (old_info) {
                    if (old_info->total_duration > 0)
                        hs->total_duration = old_info->total_duration;
                    if (old_info->pass_duration > hs->pass_duration)
                        hs->pass_duration = old_info->pass_duration;
                    if (old_info->handled_rate > hs->handled_rate)
                        hs->handled_rate = old_info->handled_rate;
                }
                hs->gen_info = NULL;
                hs->gen_active = false;
                pthread_mutex_unlock(&hs->lock);
                hs_free_info(old_info);

                /* 管线开流失败（例如切换后 RTSP 重连被拒）时短暂重试 */
                if (rc == 0 && !got_progress && total > 0 && reconnect_retries < 5 &&
                    !hs->cancel_req) {
                    reconnect_retries++;
                    av_log(NULL, AV_LOG_WARNING, "hot_switch: generation ended without progress, retry %d\n",
                           reconnect_retries);
                    usleep(500 * 1000);
                    restart = true;
                    break;
                }
                if (rc == 0 && !got_progress && total > 0) {
                    snprintf(final_err, sizeof(final_err), "推流管线未输出即退出（重连 %d 次失败）",
                             reconnect_retries);
                    exit_code = AVERROR_EXTERNAL;
                } else {
                    exit_code = rc;
                }
                goto done;
            }
            /* 其它唤醒：继续等待 */
        }
        if (restart)
            continue;
    }

done:
    if (hs->sub_tmp[0])
        unlink(hs->sub_tmp);
    if (hs->logo_tmp[0])
        unlink(hs->logo_tmp);
    hs_finish(hs, exit_code, final_err);
    return NULL;
}

/* ---------------- 对外接口 ---------------- */

HotSwitchTask *hot_switch_create(const HotSwitchParams *params, char *err, size_t err_size)
{
    static int seq;
    HotSwitchTask *hs = calloc(1, sizeof(*hs));
    if (!hs) {
        if (err)
            snprintf(err, err_size, "out of memory");
        return NULL;
    }
    pthread_mutex_init(&hs->lock, NULL);
    pthread_cond_init(&hs->cond, NULL);
    hs_copy(hs->input, sizeof(hs->input), params->input);
    hs_copy(hs->rtsp, sizeof(hs->rtsp), params->rtsp);
    hs->video_index = params->video_index;
    hs->audio_index = params->audio_index;
    hs->subtitle_index = params->subtitle_index;
    hs_copy(hs->subtitle_req, sizeof(hs->subtitle_req), params->subtitle);
    hs_copy(hs->subtitle_eff, sizeof(hs->subtitle_eff), params->subtitle);
    hs_copy(hs->subtitle_charenc, sizeof(hs->subtitle_charenc),
            params->subtitle_charenc && params->subtitle_charenc[0] ? params->subtitle_charenc : "UTF-8");
    hs_copy(hs->logo_req, sizeof(hs->logo_req), params->logo);
    hs_copy(hs->logo_eff, sizeof(hs->logo_eff), params->logo);
    hs->logo_visible = params->logo_visible;
    hs->cuda = params->cuda;
    hs->fade = params->fade;
    hs->width = params->width;
    hs->height = params->height;
    hs->video_codec_id = params->video_codec_id;
    hs->duration_frames = params->duration_frames;
    hs->interval_frames = params->interval_frames;
    hs->present_frames = params->present_frames;
    hs->s3 = params->s3;
    hs_copy(hs->probe_state, sizeof(hs->probe_state), "probing");

    /* 透明隐藏 Logo 临时文件 */
    seq++;
    snprintf(hs->hidden_logo_path, sizeof(hs->hidden_logo_path),
             "/tmp/ps_hs_hidden_%d_%d.png", (int)getpid(), seq);
    int fd = open(hs->hidden_logo_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0 ||
        write(fd, k_hidden_logo_png, sizeof(k_hidden_logo_png)) != (ssize_t)sizeof(k_hidden_logo_png)) {
        if (fd >= 0)
            close(fd);
        if (err)
            snprintf(err, err_size, "无法创建隐藏 Logo 临时文件: %s", strerror(errno));
        if (fd >= 0)
            unlink(hs->hidden_logo_path);
        pthread_mutex_destroy(&hs->lock);
        pthread_cond_destroy(&hs->cond);
        free(hs);
        return NULL;
    }
    close(fd);

    int rc = pthread_create(&hs->sup_tid, NULL, hs_supervisor, hs);
    if (rc != 0) {
        if (err)
            snprintf(err, err_size, "could not create hot-switch supervisor: %d", rc);
        unlink(hs->hidden_logo_path);
        pthread_mutex_destroy(&hs->lock);
        pthread_cond_destroy(&hs->cond);
        free(hs);
        return NULL;
    }
    hs->sup_started = true;
    av_log(NULL, AV_LOG_INFO, "hot_switch: task created (input=%s rtsp=%s cuda=%d)\n",
           hs->input, hs->rtsp, hs->cuda ? 1 : 0);
    return hs;
}

void hot_switch_request_cancel(HotSwitchTask *hs)
{
    if (!hs)
        return;
    pthread_mutex_lock(&hs->lock);
    hs->cancel_req = true;
    pthread_cond_broadcast(&hs->cond);
    pthread_mutex_unlock(&hs->lock);
}

int hot_switch_submit(HotSwitchTask *hs, const HotSwitchSubmit *req, char *err, size_t err_size)
{
    if (!hs || !req)
        return -1;
    pthread_mutex_lock(&hs->lock);
    if (hs->finished) {
        pthread_mutex_unlock(&hs->lock);
        if (err)
            snprintf(err, err_size, "task already finished");
        return -2;
    }
    if (hs->pending || hs->switching || hs->cancel_req) {
        bool canceling = hs->cancel_req;
        pthread_mutex_unlock(&hs->lock);
        if (err)
            snprintf(err, err_size, canceling ? "task is canceling" : "switch already in progress");
        return -1;
    }
    hs->pending_req = *req;
    hs->pending_req.subtitle = req->set_subtitle && req->subtitle ? strdup(req->subtitle) : NULL;
    hs->pending_req.subtitle_charenc = req->subtitle_charenc ? strdup(req->subtitle_charenc) : NULL;
    hs->pending_req.logo = req->set_logo && req->logo ? strdup(req->logo) : NULL;
    hs->pending = true;
    hs->switching = true;
    hs_copy(hs->last_state, sizeof(hs->last_state), "queued");
    hs_copy(hs->last_cmd, sizeof(hs->last_cmd),
            req->set_logo && req->audio_index == -2 && req->subtitle_index == -2 && !req->set_subtitle
                ? "logo"
                : (req->audio_index != -2 && !req->set_subtitle && req->subtitle_index == -2 ? "audio" :
                   (!req->set_logo && (req->set_subtitle || req->subtitle_index != -2) ? "subtitle" : "tracks")));
    hs_copy(hs->last_msg, sizeof(hs->last_msg), "switching");
    hs->last_at = (long long)time(NULL);
    pthread_cond_broadcast(&hs->cond);
    pthread_mutex_unlock(&hs->lock);
    return 0;
}

void hot_switch_wait(HotSwitchTask *hs, HotSwitchResult *out)
{
    if (!hs)
        return;
    if (hs->sup_started)
        pthread_join(hs->sup_tid, NULL);
    hs->sup_started = false;
    if (out) {
        memset(out, 0, sizeof(*out));
        pthread_mutex_lock(&hs->lock);
        out->exit_code = hs->exit_code;
        out->total_duration = hs->total_duration;
        out->pass_duration = hs->pass_duration;
        out->handled_rate = hs->handled_rate;
        hs_copy(out->error, sizeof(out->error), hs->error);
        pthread_mutex_unlock(&hs->lock);
    }
}

void hot_switch_get_snapshot(HotSwitchTask *hs, HotSwitchSnapshot *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!hs)
        return;
    pthread_mutex_lock(&hs->lock);
    out->running = !hs->finished;
    out->switching = hs->switching;
    out->total_duration = hs->total_duration;
    out->pass_duration = hs->pass_duration;
    out->handled_rate = hs->handled_rate;
    out->audio_index = hs->audio_index;
    out->subtitle_index = hs->subtitle_index;
    hs_copy(out->subtitle, sizeof(out->subtitle), hs->subtitle_req);
    hs_copy(out->subtitle_charenc, sizeof(out->subtitle_charenc), hs->subtitle_charenc);
    hs_copy(out->logo, sizeof(out->logo), hs->logo_req);
    out->logo_visible = hs->logo_visible;
    hs_copy(out->probe_state, sizeof(out->probe_state), hs->probe_state);
    hs_copy(out->last_switch_state, sizeof(out->last_switch_state), hs->last_state);
    hs_copy(out->last_switch_cmd, sizeof(out->last_switch_cmd), hs->last_cmd);
    hs_copy(out->last_switch_message, sizeof(out->last_switch_message), hs->last_msg);
    out->last_switch_at = hs->last_at;
    pthread_mutex_unlock(&hs->lock);
}

char *hot_switch_get_tracks_json(HotSwitchTask *hs)
{
    if (!hs)
        return NULL;
    pthread_mutex_lock(&hs->lock);
    char *copy = hs->tracks_json ? strdup(hs->tracks_json) : NULL;
    pthread_mutex_unlock(&hs->lock);
    return copy;
}

void hot_switch_destroy(HotSwitchTask *hs)
{
    if (!hs)
        return;
    if (hs->sup_started)
        pthread_join(hs->sup_tid, NULL);
    if (hs->hidden_logo_path[0])
        unlink(hs->hidden_logo_path);
    free(hs->tracks_json);
    pthread_mutex_destroy(&hs->lock);
    pthread_cond_destroy(&hs->cond);
    free(hs);
}