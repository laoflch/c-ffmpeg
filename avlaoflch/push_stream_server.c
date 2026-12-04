/*
 * PushStreamServer：把推流任务封装成 REST 服务的可执行程序（基于 Mongoose）。
 *
 * 用法:
 *   PushStreamServer [-p port]
 *
 * 接口:
 *   GET    /api/v1/health              服务健康检查
 *   POST   /api/v1/tasks               创建推流任务（每个任务独立线程）
 *   GET    /api/v1/tasks               查询全部任务概要
 *   GET    /api/v1/tasks/{id}          查询单个任务详情（含推流进度）
 *   POST   /api/v1/tasks/{id}/cancel   取消任务
 *   DELETE /api/v1/tasks/{id}          取消任务
 *
 * 创建任务的 JSON 字段（input/rtsp 必填）:
 *   input            输入媒体来源：本地路径，或 http(s)/rtsp/rtmp/udp 等流式地址
 *                    （一律流式读、流式推；s3:// 与其他需要本地中转的协议不支持）
 *   rtsp             推流地址
 *   subtitle         外挂字幕路径，可省略
 *   logo             Logo 图片路径，省略时使用内置默认 logo
 *   video_index      视频流索引，默认 0
 *   audio_index      音频流索引，默认 0
 *   subtitle_index   内嵌字幕流索引，默认 -1（不读内嵌字幕）
 *   cuda             是否启用 CUDA 硬解硬编，默认 false
 *   fade             Logo 是否周期淡入淡出，默认 true
 *   duration_frames / interval_frames / present_frames  Logo 淡入淡出参数
 *
 * 进度字段来自管线每处理一个视频包时写入的 pass_duration / total_duration，
 * HTTP 线程只做只读采样，不阻塞推流线程。
 */
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "complex_filter.h"
#include "mongoose.h"
#include "push_stream_thread.h"
#include "s3_fetch.h"
#include "version.h"

#define DEFAULT_LOGO_PATH "/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png"
#define DEFAULT_PORT 8099
#define MAX_TASKS 64

enum task_state {
    TASK_RUNNING = 0,
    TASK_CANCELING,
    TASK_FINISHED,
    TASK_FAILED,
    TASK_CANCELED
};

typedef struct push_task {
    struct push_task *next;
    int id;

    char *input;
    char *subtitle;
    char *rtsp;
    char *logo;
    int video_index;
    int audio_index;
    int subtitle_index;
    bool cuda;
    bool fade;
    uint64_t duration_frames;
    uint64_t interval_frames;
    uint64_t present_frames;

    /* 运行期由管线写入，任务结束后缓存最终值并释放 */
    TaskHandleProcessInfo *info;
    int64_t final_total_duration;
    int64_t final_pass_duration;
    double final_rate;

    int state;
    int exit_code;
    time_t started_at;
    time_t finished_at;
    char error[256];

    pthread_t tid;
} push_task;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static push_task *g_tasks = NULL;
static int g_task_count = 0;
static int g_next_id = 1;
static time_t g_started_at;

/* S3 配置：来自命令行，任务线程只读 */
static S3Config g_s3 = {
    .region = "us-east-1",
};

/* ---------------- 字符串缓冲，用于拼 JSON ---------------- */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} str_buf;

static void sb_init(str_buf *sb, size_t cap)
{
    sb->buf = malloc(cap);
    sb->len = 0;
    sb->cap = sb->buf ? cap : 0;
    if (sb->buf)
        sb->buf[0] = '\0';
}

static void sb_printf(str_buf *sb, const char *fmt, ...)
{
    va_list ap;
    int need;
    size_t avail;

    if (!sb->buf)
        return;

    for (;;) {
        avail = sb->cap - sb->len;
        va_start(ap, fmt);
        need = vsnprintf(sb->buf + sb->len, avail, fmt, ap);
        va_end(ap);
        if (need < 0)
            return;
        if ((size_t)need < avail) {
            sb->len += (size_t)need;
            return;
        }
        size_t new_cap = sb->cap * 2 + (size_t)need;
        char *grown = realloc(sb->buf, new_cap);
        if (!grown)
            return;
        sb->buf = grown;
        sb->cap = new_cap;
    }
}

static void sb_json_str(str_buf *sb, const char *s)
{
    const unsigned char *p;

    sb_printf(sb, "\"");
    for (p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"':  sb_printf(sb, "\\\""); break;
        case '\\': sb_printf(sb, "\\\\"); break;
        case '\n': sb_printf(sb, "\\n");  break;
        case '\r': sb_printf(sb, "\\r");  break;
        case '\t': sb_printf(sb, "\\t");  break;
        default:
            if (*p < 0x20)
                sb_printf(sb, "\\u%04x", *p);
            else
                sb_printf(sb, "%c", *p);
        }
    }
    sb_printf(sb, "\"");
}

static const char *state_name(int state)
{
    switch (state) {
    case TASK_RUNNING:    return "running";
    case TASK_CANCELING:  return "canceling";
    case TASK_FINISHED:   return "finished";
    case TASK_FAILED:     return "failed";
    case TASK_CANCELED:   return "canceled";
    default:              return "unknown";
    }
}

/* ---------------- 输入来源判定 -------------
 *
 * 只接受两类 input：本地文件路径，或 libavformat 能直接流式读取的协议地址。
 * 服务端一律流式读、流式推，绝不做"下载到本地临时文件再推流"的中转，
 * 因此 s3:// 以及 file/concat/subfile/pipe/crypto 这类本地或拼装协议被显式排除。
 */

static bool input_is_stream_url(const char *s)
{
    static const char *const schemes[] = {
        "http://",  "https://",
        "rtsp://",  "rtsps://",
        "rtmp://",  "rtmps://", "rtmpt://", "rtmpts://",
        "udp://",   "rtp://",   "srtp://",
        "hls://",   "tcp://",   "tls://",
        "mmsh://",  "mmst://",  "ftp://",
    };
    size_t i;

    if (!s || !*s)
        return false;
    for (i = 0; i < sizeof(schemes) / sizeof(schemes[0]); i++)
        if (!strncmp(s, schemes[i], strlen(schemes[i])))
            return true;
    return false;
}

/* 返回 NULL 表示放行；否则返回 400 的错误文案 */
static const char *validate_input(const char *input)
{
    if (input_is_stream_url(input))
        return NULL;                       /* 流式源：交给 libavformat，无本地校验 */

    if (!strncmp(input, "s3://", 5))
        return "s3:// 输入不支持：本服务只做流式读流式推，不下载到本地中转，"
               "请换成 http(s) 预签名地址";

    if (strstr(input, "://"))
        return "不支持的输入协议：仅接受 http/https/rtsp/rtmp/udp/rtp/mmsh/ftp 等流式地址，"
               "或本地文件路径";

    if (access(input, R_OK) != 0)
        return "input file is not readable";

    return NULL;
}

/* ---------------- mongoose 日志转接 av_log ---------------- */

static char g_mg_log[1024];
static size_t g_mg_log_len;

static void mongoose_log_to_avlog(char ch, void *param)
{
    (void)param;
    if (ch == '\n') {
        g_mg_log[g_mg_log_len] = '\0';
        if (g_mg_log_len > 0)
            av_log(NULL, AV_LOG_INFO, "mongoose: %s\n", g_mg_log);
        g_mg_log_len = 0;
    } else if (g_mg_log_len + 1 < sizeof(g_mg_log)) {
        g_mg_log[g_mg_log_len++] = ch;
    }
}

/* ---------------- 任务管理 ---------------- */

static push_task *find_task_locked(int id)
{
    push_task *t;

    for (t = g_tasks; t; t = t->next)
        if (t->id == id)
            return t;
    return NULL;
}

static void free_task(push_task *t)
{
    if (!t)
        return;
    free(t->input);
    free(t->subtitle);
    free(t->rtsp);
    free(t->logo);
    if (t->info)
        task_handle_process_info_free(t->info);
    free(t);
}

static void *push_task_thread(void *arg)
{
    push_task *t = arg;
    AVFrame *logo_frame = NULL;
    AVRational logo_tb = {0};
    AVRational logo_fr = {0};
    char sub_local[256] = {0}, logo_local[256] = {0};
    char task_err[256] = {0};
    const char *sub_path = t->subtitle;
    const char *logo_path = t->logo;
    int ret = 0;
    int state;

    av_log(NULL, AV_LOG_INFO, "task %d start: input=%s rtsp=%s cuda=%d\n",
           t->id, t->input, t->rtsp, t->cuda);

    /* subtitle/logo 支持 s3://bucket/key 与 http(s) 直链，先落到本地临时文件 */
    int fetch_rc = s3_fetch_to_temp(&g_s3, t->subtitle, ".ass",
                                    sub_local, sizeof(sub_local),
                                    task_err, sizeof(task_err));
    if (fetch_rc >= 0)
        fetch_rc = s3_fetch_to_temp(&g_s3, t->logo, ".png",
                                    logo_local, sizeof(logo_local),
                                    task_err, sizeof(task_err));

    if (fetch_rc < 0) {
        ret = AVERROR_EXTERNAL;
    } else {
        if (sub_local[0])
            sub_path = sub_local;
        if (logo_local[0])
            logo_path = logo_local;

        logo_frame = get_frame_from_jpeg_or_png_file2(logo_path, &logo_tb, &logo_fr);
        if (!logo_frame) {
            ret = AVERROR_INVALIDDATA;
            snprintf(task_err, sizeof(task_err), "无法加载 Logo: %s", logo_path);
        } else {
            ret = push2rtsp_sub_logo_thread(t->input, t->video_index, t->audio_index,
                                            t->subtitle_index, sub_path, &logo_frame,
                                            t->rtsp, t->cuda, t->fade,
                                            t->duration_frames, t->interval_frames,
                                            t->present_frames, t->info);
            if (logo_frame)
                av_frame_free(&logo_frame);
        }
    }

    /* 管线已退出，远程资源的临时文件不再需要 */
    if (sub_local[0])
        unlink(sub_local);
    if (logo_local[0])
        unlink(logo_local);

    pthread_mutex_lock(&g_lock);
    if (t->info) {
        t->final_total_duration = t->info->total_duration;
        t->final_pass_duration = t->info->pass_duration;
        t->final_rate = t->info->handled_rate;
        task_handle_process_info_free(t->info);
        t->info = NULL;
    }
    t->exit_code = ret;
    t->finished_at = time(NULL);
    if (t->state == TASK_CANCELING)
        t->state = TASK_CANCELED;
    else
        t->state = (ret == 0) ? TASK_FINISHED : TASK_FAILED;
    if (ret != 0) {
        if (task_err[0]) {
            snprintf(t->error, sizeof(t->error), "%s", task_err);
        } else if (t->error[0] == '\0') {
            char err_buf[128] = {0};
            av_strerror(ret, err_buf, sizeof(err_buf));
            snprintf(t->error, sizeof(t->error), "push pipeline failed: %s (ret=%d)",
                     err_buf[0] ? err_buf : "unknown", ret);
        }
    }
    state = t->state;
    pthread_mutex_unlock(&g_lock);

    av_log(NULL, AV_LOG_INFO, "task %d end: ret=%d state=%s\n", t->id, ret, state_name(state));
    return NULL;
}

/* 在持锁状态下渲染单个任务 */
static void render_task(str_buf *sb, const push_task *t, bool detail)
{
    TaskHandleProcessInfo *info = t->info;
    int64_t total = info ? info->total_duration : t->final_total_duration;
    int64_t pos = info ? info->pass_duration : t->final_pass_duration;
    time_t end = t->finished_at ? t->finished_at : time(NULL);
    double progress = 0.0;
    int64_t elapsed_ms = (t->started_at > 0) ? (int64_t)(end - t->started_at) * 1000 : 0;

    if (total > 0 && pos > 0) {
        progress = (double)pos * 100.0 / (double)total;
        if (progress > 100.0)
            progress = 100.0;
    }

    sb_printf(sb, "{\"id\":%d,\"state\":\"%s\"", t->id, state_name(t->state));
    sb_printf(sb, ",\"progress\":%.2f", progress);
    sb_printf(sb, ",\"position_ms\":%" PRId64, pos / 1000);
    /* total<=0 表示时长未知（直播流或无法探测）：时长报 -1，进度只能看墙钟 elapsed_ms */
    sb_printf(sb, ",\"total_duration_ms\":%" PRId64, total > 0 ? total / 1000 : -1);
    sb_printf(sb, ",\"live\":%s", total > 0 ? "false" : "true");
    sb_printf(sb, ",\"elapsed_ms\":%" PRId64, elapsed_ms);
    sb_printf(sb, ",\"cuda\":%s", t->cuda ? "true" : "false");
    sb_printf(sb, ",\"rtsp\":");
    sb_json_str(sb, t->rtsp);
    sb_printf(sb, ",\"started_at\":%lld", (long long)t->started_at);
    sb_printf(sb, ",\"finished_at\":%lld", (long long)t->finished_at);
    if (t->state == TASK_FINISHED || t->state == TASK_FAILED || t->state == TASK_CANCELED)
        sb_printf(sb, ",\"exit_code\":%d", t->exit_code);
    if (detail) {
        sb_printf(sb, ",\"input\":");
        sb_json_str(sb, t->input);
        sb_printf(sb, ",\"subtitle\":");
        sb_json_str(sb, t->subtitle);
        sb_printf(sb, ",\"logo\":");
        sb_json_str(sb, t->logo);
        sb_printf(sb, ",\"video_index\":%d,\"audio_index\":%d,\"subtitle_index\":%d",
                  t->video_index, t->audio_index, t->subtitle_index);
    }
    if (t->error[0] != '\0') {
        sb_printf(sb, ",\"error\":");
        sb_json_str(sb, t->error);
    }
    sb_printf(sb, "}");
}

/* ---------------- HTTP 处理 ---------------- */

static void reply_json(struct mg_connection *c, int code, str_buf *sb)
{
    mg_http_reply(c, code, "Content-Type: application/json\r\n", "%s",
                  (sb->buf && sb->len > 0) ? sb->buf : "{}");
    free(sb->buf);
    sb->buf = NULL;
}

static void reply_error(struct mg_connection *c, int code, const char *msg)
{
    str_buf sb;
    sb_init(&sb, 256);
    sb_printf(&sb, "{\"error\":");
    sb_json_str(&sb, msg);
    sb_printf(&sb, "}");
    reply_json(c, code, &sb);
}

static void handle_create(struct mg_connection *c, struct mg_http_message *hm)
{
    char *input = mg_json_get_str(hm->body, "$.input");
    char *rtsp = mg_json_get_str(hm->body, "$.rtsp");
    char *subtitle = mg_json_get_str(hm->body, "$.subtitle");
    char *logo = mg_json_get_str(hm->body, "$.logo");
    push_task *t = NULL;
    str_buf sb;
    int rc;

    if (!input || !*input || !rtsp || !*rtsp) {
        reply_error(c, 400, "input and rtsp are required");
        goto out;
    }
    {
        const char *input_err = validate_input(input);
        if (input_err) {
            reply_error(c, 400, input_err);
            goto out;
        }
    }
    if (!logo || *logo == '\0') {
        free(logo);
        logo = strdup(DEFAULT_LOGO_PATH);
    }

    t = calloc(1, sizeof(*t));
    if (!t) {
        reply_error(c, 500, "out of memory");
        goto out;
    }
    t->input = strdup(input);
    t->subtitle = strdup(subtitle ? subtitle : "");
    t->rtsp = strdup(rtsp);
    t->logo = strdup(logo ? logo : DEFAULT_LOGO_PATH);
    t->video_index = (int)mg_json_get_long(hm->body, "$.video_index", 0);
    t->audio_index = (int)mg_json_get_long(hm->body, "$.audio_index", 0);
    t->subtitle_index = (int)mg_json_get_long(hm->body, "$.subtitle_index", -1);
    mg_json_get_bool(hm->body, "$.cuda", &t->cuda);
    t->fade = true;
    mg_json_get_bool(hm->body, "$.fade", &t->fade);
    t->duration_frames = (uint64_t)mg_json_get_long(hm->body, "$.duration_frames", 480);
    t->interval_frames = (uint64_t)mg_json_get_long(hm->body, "$.interval_frames", 480 * 6);
    t->present_frames = (uint64_t)mg_json_get_long(hm->body, "$.present_frames", 480 * 3);

    t->info = task_handle_process_info_alloc();
    if (!t->info || !t->input || !t->subtitle || !t->rtsp || !t->logo) {
        free_task(t);
        reply_error(c, 500, "out of memory");
        t = NULL;
        goto out;
    }
    t->info->video_codec_id = t->cuda ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    t->info->control->subtitle_time_offset = 0;
    t->info->control->subtitle_charenc = (char *)"UTF-8";
    t->info->encodec_para->v_gop_size = 120;
    t->info->encodec_para->v_max_b_frames = 5;
    t->info->encodec_para->aq_min = 60;
    t->info->encodec_para->aq_max = 60;

    pthread_mutex_lock(&g_lock);
    if (g_task_count >= MAX_TASKS) {
        pthread_mutex_unlock(&g_lock);
        free_task(t);
        t = NULL;
        reply_error(c, 507, "too many tasks");
        goto out;
    }
    t->id = g_next_id++;
    t->state = TASK_RUNNING;
    t->started_at = time(NULL);
    t->next = g_tasks;
    g_tasks = t;
    g_task_count++;
    rc = pthread_create(&t->tid, NULL, push_task_thread, t);
    if (rc != 0) {
        g_tasks = t->next;
        g_task_count--;
        pthread_mutex_unlock(&g_lock);
        free_task(t);
        t = NULL;
        reply_error(c, 500, "could not create task thread");
        goto out;
    }
    pthread_detach(t->tid);
    pthread_mutex_unlock(&g_lock);

    sb_init(&sb, 128);
    sb_printf(&sb, "{\"id\":%d,\"state\":\"running\"}", t->id);
    reply_json(c, 201, &sb);
    t = NULL;

out:
    free(input);
    free(rtsp);
    free(subtitle);
    free(logo);
}

static void handle_list(struct mg_connection *c)
{
    str_buf sb;
    push_task *t;
    bool first = true;

    sb_init(&sb, 1024);
    pthread_mutex_lock(&g_lock);
    sb_printf(&sb, "{\"count\":%d,\"tasks\":[", g_task_count);
    for (t = g_tasks; t; t = t->next) {
        if (!first)
            sb_printf(&sb, ",");
        render_task(&sb, t, false);
        first = false;
    }
    sb_printf(&sb, "]}");
    pthread_mutex_unlock(&g_lock);
    reply_json(c, 200, &sb);
}

static void handle_get(struct mg_connection *c, int id)
{
    str_buf sb;
    push_task *t;
    bool found = false;

    sb_init(&sb, 1024);
    pthread_mutex_lock(&g_lock);
    t = find_task_locked(id);
    if (t) {
        render_task(&sb, t, true);
        found = true;
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        reply_json(c, 200, &sb);
    } else {
        free(sb.buf);
        reply_error(c, 404, "task not found");
    }
}

static void handle_cancel(struct mg_connection *c, int id)
{
    str_buf sb;
    push_task *t;
    int code;

    sb_init(&sb, 128);
    pthread_mutex_lock(&g_lock);
    t = find_task_locked(id);
    if (!t) {
        code = 404;
    } else if (t->state == TASK_RUNNING) {
        t->state = TASK_CANCELING;
        if (t->info)
            t->info->control->task_cancel = true;
        code = 202;
    } else if (t->state == TASK_CANCELING) {
        code = 202;
    } else {
        code = 409;
    }

    if (code == 404) {
        pthread_mutex_unlock(&g_lock);
        free(sb.buf);
        reply_error(c, 404, "task not found");
        return;
    }
    if (code == 409) {
        const char *state = state_name(t->state);
        pthread_mutex_unlock(&g_lock);
        sb_printf(&sb, "{\"id\":%d,\"error\":\"task already %s\"}", id, state);
        reply_json(c, 409, &sb);
        return;
    }
    sb_printf(&sb, "{\"id\":%d,\"state\":\"canceling\"}", id);
    pthread_mutex_unlock(&g_lock);
    reply_json(c, code, &sb);
}

static int parse_id(struct mg_str cap)
{
    char buf[16];
    size_t n = cap.len < sizeof(buf) - 1 ? cap.len : sizeof(buf) - 1;

    memcpy(buf, cap.buf, n);
    buf[n] = '\0';
    return atoi(buf);
}

static void http_fn(struct mg_connection *c, int ev, void *ev_data)
{
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;
    struct mg_str caps[2];

    if (ev != MG_EV_HTTP_MSG)
        return;

    if (mg_match(hm->uri, mg_str("/api/v1/health"), NULL)) {
        if (!mg_match(hm->method, mg_str("GET"), NULL)) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        str_buf sb;
        sb_init(&sb, 128);
        pthread_mutex_lock(&g_lock);
        sb_printf(&sb, "{\"status\":\"ok\",\"version\":\"%s\",\"tasks\":%d,\"uptime_seconds\":%lld}",
                  AVLAOFLCH_VERSION, g_task_count,
                  (long long)(time(NULL) - g_started_at));
        pthread_mutex_unlock(&g_lock);
        reply_json(c, 200, &sb);
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/tasks/#/cancel"), caps)) {
        if (!mg_match(hm->method, mg_str("POST"), NULL)) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_cancel(c, parse_id(caps[0]));
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/tasks/#"), caps)) {
        int id = parse_id(caps[0]);
        if (mg_match(hm->method, mg_str("GET"), NULL)) {
            handle_get(c, id);
        } else if (mg_match(hm->method, mg_str("DELETE"), NULL) ||
                   mg_match(hm->method, mg_str("POST"), NULL)) {
            handle_cancel(c, id);
        } else {
            reply_error(c, 405, "method not allowed");
        }
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/tasks"), NULL)) {
        if (mg_match(hm->method, mg_str("POST"), NULL))
            handle_create(c, hm);
        else if (mg_match(hm->method, mg_str("GET"), NULL))
            handle_list(c);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    reply_error(c, 404, "not found");
}

static void print_usage(int level, const char *prog)
{
    av_log(NULL, level,
            "usage: %s [-p port]\n"
            "\n"
            "PushStreamServer V%s\n"
            "REST 推流服务（Mongoose），每个任务在独立线程中执行推流。\n"
            "\n"
            "选项:\n"
            "  -p port                   监听端口，默认 %d\n"
            "  -h, --help                显示本帮助并退出\n"
            "\n"
            "输入来源:\n"
            "  input 可以是本地文件路径，也可以是 http(s)/rtsp/rtmp/udp/rtp/mmsh/ftp 等\n"
            "  流式地址；一律流式读、流式推，不下载到本地中转。s3:// 不支持，\n"
            "  请换成 http(s) 预签名地址。\n"
            "\n"
            "S3 选项（subtitle/logo 支持 s3://bucket/key 与 http(s) 直链）:\n"
            "  --s3-endpoint URL         自建 S3/MinIO 地址，如 http://127.0.0.1:9000；不填走 AWS S3\n"
            "  --s3-region REGION        S3 区域，默认 us-east-1\n"
            "  --s3-access-key KEY       S3 Access Key\n"
            "  --s3-secret-key SECRET    S3 Secret Key\n"
            "  --s3-session-token TOKEN  临时凭证 token（可选）\n"
            "  --s3-insecure             跳过 HTTPS 证书校验（自签名 MinIO）\n"
            "\n"
            "接口:\n"
            "  GET    /api/v1/health              健康检查\n"
            "  POST   /api/v1/tasks               创建任务(JSON: input/rtsp 必填)\n"
            "  GET    /api/v1/tasks               任务列表\n"
            "  GET    /api/v1/tasks/{id}          任务详情与推流进度\n"
            "  POST   /api/v1/tasks/{id}/cancel   取消任务\n"
            "  DELETE /api/v1/tasks/{id}          取消任务\n",
            prog, AVLAOFLCH_VERSION, DEFAULT_PORT);
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;
    struct mg_mgr mgr;
    char url[64];

    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--s3-endpoint") && i + 1 < argc) {
            g_s3.endpoint = argv[++i];
        } else if (!strcmp(argv[i], "--s3-region") && i + 1 < argc) {
            g_s3.region = argv[++i];
        } else if (!strcmp(argv[i], "--s3-access-key") && i + 1 < argc) {
            g_s3.access_key = argv[++i];
        } else if (!strcmp(argv[i], "--s3-secret-key") && i + 1 < argc) {
            g_s3.secret_key = argv[++i];
        } else if (!strcmp(argv[i], "--s3-session-token") && i + 1 < argc) {
            g_s3.session_token = argv[++i];
        } else if (!strcmp(argv[i], "--s3-insecure")) {
            g_s3.insecure = true;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_usage(AV_LOG_INFO, argv[0]);
            return 0;
        } else {
            print_usage(AV_LOG_ERROR, argv[0]);
            return 1;
        }
    }
    if (port <= 0 || port > 65535) {
        av_log(NULL, AV_LOG_ERROR, "invalid port: %d\n", port);
        return 1;
    }

    av_log_set_level(AV_LOG_INFO);
    mg_log_set_fn(mongoose_log_to_avlog, NULL);
    g_started_at = time(NULL);

    snprintf(url, sizeof(url), "http://0.0.0.0:%d", port);
    mg_mgr_init(&mgr);
    if (mg_http_listen(&mgr, url, http_fn, NULL) == NULL) {
        av_log(NULL, AV_LOG_ERROR, "could not listen on %s\n", url);
        mg_mgr_free(&mgr);
        return 1;
    }
    av_log(NULL, AV_LOG_INFO, "PushStreamServer listening on %s\n", url);
    if (g_s3.access_key)
        av_log(NULL, AV_LOG_INFO, "S3 已配置: endpoint=%s region=%s\n",
               g_s3.endpoint ? g_s3.endpoint : "aws", g_s3.region);

    for (;;)
        mg_mgr_poll(&mgr, 200);

    return 0;
}
