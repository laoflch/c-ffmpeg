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
 *   GET    /api/v1/tasks/{id}/tracks   查询热切换任务轨道探测与当前音轨/字幕/Logo
 *   POST   /api/v1/tasks/{id}/tracks   热切换音轨/字幕
 *   PUT/POST /api/v1/tasks/{id}/logo   热切换 Logo（替换/隐藏/恢复）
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
 *   hot_switch       是否启用任务内热切换（独立监督线程/代管线），默认 false；
 *                    仅 hot_switch:true 的任务开放 /tracks 与 /logo 端点
 *
 * 普通任务的进度字段来自管线每处理一个视频包时写入的 pass_duration / total_duration；
 * 热切换任务（hot_switch:true）由 hot_switch.c 的监督线程采样快照，HTTP 线程只做只读采样，
 * 不阻塞推流线程。
 */
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "complex_filter.h"
#include "fingerprint.h"
#include "hot_switch.h"
#include "mongoose.h"
#include "push_stream_thread.h"
#include "s3_fetch.h"
#include "version.h"

#define DEFAULT_LOGO_PATH "/opt/c-ffmpeg/share/laoflch-mc-log.png"
#define DEFAULT_LOGO_PATH_HOST "/workspace/ffmpeg/FFmpeg/doc/examples/laoflch-mc-log.png"

/* 默认 Logo：优先用镜像内自带的 /opt/c-ffmpeg/share，宿主开发环境回退到源码树里的原图 */
static const char *default_logo_path(void)
{
    if (access(DEFAULT_LOGO_PATH, R_OK) == 0)
        return DEFAULT_LOGO_PATH;
    return DEFAULT_LOGO_PATH_HOST;
}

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
    char *file_name;         /* 原始媒体文件名（前端传入，用于关联豆瓣字幕目录） */
    char *rtsp;
    char *logo;
    int video_index;
    int audio_index;
    int subtitle_index;
    bool cuda;
    char codec[8];
    int width;              /* 输出宽（0 = 跟随源） */
    int height;             /* 输出高 */
    char res[12];           /* 输出像素标签：source / 1080p / 2160p */          /* 最终输出编码：h264 / hevc（auto 已解析后的结果） */
    bool fade;
    uint64_t duration_frames;
    uint64_t interval_frames;
    uint64_t present_frames;

    /* 热切换独立管线：hot_switch=true 的任务走 HotSwitchTask 监督线程，
     * 普通任务仍走原来的 push2rtsp_sub_logo_thread 路径，两者互不共享状态。 */
    bool hot_switch;
    HotSwitchTask *hs;
    bool logo_visible;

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

/* 指纹索引：默认只驻留内存，不落盘、不依赖任何挂载目录 */
static char g_index_path[FP_PATH_MAX] = ":memory:";

/* 无状态模式（默认）：算完即通过 API 返回，不写入索引，也不提供库级查询。
 * 只有显式给了 --index <真实路径> 才恢复原来的"累积索引 + 去重查询"行为。 */
static bool g_stateless = true;

/* 去重时忽略的最小文件字节数：蓝光原盘 BDMV/STREAM 下有大量
 * 几百 KB ~ 1MB 的相同填充小 m2ts，按字节判重会被误报成重复片源。 */
static int64_t g_dup_min_size = 16LL * 1024 * 1024;

static void ensure_parent_dir(const char *path)
{
    char tmp[FP_PATH_MAX];
    char *p;

    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

/* ---------------- 指纹与媒体库去重 ---------------- */

#define MAX_FP_JOBS  32
#define MAX_FP_SCANS 4

typedef struct fp_job {
    struct fp_job *next;
    int id;
    char *input;
    int level;
    int state;              /* 复用 TASK_* */
    FpRecord rec;
    time_t started_at;
    time_t finished_at;
    volatile bool cancel;
    pthread_t tid;
} fp_job;

typedef struct fp_scan {
    struct fp_scan *next;
    int id;
    char *dir;
    int level;
    bool force;
    int state;
    int total;
    int done;
    int failed;
    int skipped;
    char current[FP_PATH_MAX];
    int64_t file_processed_ms;
    int64_t file_total_ms;
    time_t started_at;
    time_t finished_at;
    volatile bool cancel;
    char error[FP_ERR_MAX];
    pthread_t tid;
} fp_scan;

static fp_job *g_fp_jobs = NULL;
static int g_fp_job_count = 0;
static int g_fp_next_id = 1;
static fp_scan *g_fp_scans = NULL;
static int g_fp_scan_count = 0;
static int g_fp_next_scan_id = 1;

static fp_job *find_fp_job_locked(int id)
{
    fp_job *j;

    for (j = g_fp_jobs; j; j = j->next)
        if (j->id == id)
            return j;
    return NULL;
}

static fp_scan *find_fp_scan_locked(int id)
{
    fp_scan *s;

    for (s = g_fp_scans; s; s = s->next)
        if (s->id == id)
            return s;
    return NULL;
}

static bool has_running_scan_locked(void)
{
    fp_scan *s;

    for (s = g_fp_scans; s; s = s->next)
        if (s->state == TASK_RUNNING)
            return true;
    return false;
}

static void *fp_job_thread(void *arg)
{
    fp_job *j = arg;
    int rc;

    av_log(NULL, AV_LOG_INFO, "fingerprint job %d start: input=%s level=%d\n",
           j->id, j->input, j->level);

    rc = fp_compute(j->input, j->level, &j->rec, &j->cancel, NULL, NULL);
    if (rc == 0 && !g_stateless) {
        fp_index_append(&j->rec);
    } else if (rc != 0 && !j->rec.error[0]) {
        snprintf(j->rec.error, sizeof(j->rec.error), "fingerprint failed");
    }

    pthread_mutex_lock(&g_lock);
    j->finished_at = time(NULL);
    if (j->state == TASK_CANCELING)
        j->state = TASK_CANCELED;
    else
        j->state = (rc == 0) ? TASK_FINISHED : TASK_FAILED;
    pthread_mutex_unlock(&g_lock);

    av_log(NULL, AV_LOG_INFO, "fingerprint job %d end: rc=%d elapsed=%lldms state=%s\n",
           j->id, rc, (long long)j->rec.elapsed_ms,
           rc == 0 ? "finished" : "failed");
    return NULL;
}

/* ---------------- 目录遍历 ---------------- */

static bool media_ext_ok(const char *name)
{
    static const char *const exts[] = {
        ".mkv", ".mp4", ".m2ts", ".mts", ".ts", ".m4v", ".avi", ".mov",
        ".wmv", ".flv", ".webm", ".rmvb", ".rm", ".mpg", ".mpeg", ".vob",
        ".3gp", ".ogv", ".divx", ".f4v",
    };
    const char *dot = strrchr(name, '.');
    size_t i;

    if (!dot)
        return false;
    for (i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
        if (!strcasecmp(dot, exts[i]))
            return true;
    return false;
}

static void files_push(char ***arr, int *n, int *cap, const char *path)
{
    char *dup;

    if (*n == *cap) {
        int ncap = *cap ? *cap * 2 : 256;
        char **grown = realloc(*arr, (size_t)ncap * sizeof(char *));
        if (!grown)
            return;
        *arr = grown;
        *cap = ncap;
    }
    dup = strdup(path);
    if (dup)
        (*arr)[(*n)++] = dup;
}

static void collect_files(const char *dir, char ***arr, int *n, int *cap,
                          volatile bool *cancel)
{
    DIR *d;
    struct dirent *ent;

    if (cancel && *cancel)
        return;

    d = opendir(dir);
    if (!d)
        return;

    while ((ent = readdir(d)) != NULL) {
        char path[FP_PATH_MAX];
        struct stat st;

        if (cancel && *cancel)
            break;
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (ent->d_name[0] == '.')
            continue;                     /* 跳过隐藏目录与 .Trash */
        if (snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path))
            continue;
        if (lstat(path, &st) != 0)
            continue;

        if (S_ISDIR(st.st_mode)) {
            if (!strcmp(ent->d_name, "@eaDir") || !strcmp(ent->d_name, "#recycle"))
                continue;
            collect_files(path, arr, n, cap, cancel);
        } else if (S_ISREG(st.st_mode) && media_ext_ok(ent->d_name)) {
            files_push(arr, n, cap, path);
        }
    }
    closedir(d);
}

static void fp_scan_progress(int64_t processed, int64_t total, void *ud)
{
    fp_scan *s = ud;

    s->file_processed_ms = processed;
    s->file_total_ms = total;
}

static void *fp_scan_thread(void *arg)
{
    fp_scan *s = arg;
    char **files = NULL;
    int nfiles = 0, cap = 0;
    int i;

    av_log(NULL, AV_LOG_INFO, "library scan %d start: dir=%s level=%d force=%d\n",
           s->id, s->dir, s->level, s->force);

    collect_files(s->dir, &files, &nfiles, &cap, &s->cancel);

    pthread_mutex_lock(&g_lock);
    s->total = nfiles;
    pthread_mutex_unlock(&g_lock);

    if (nfiles == 0) {
        pthread_mutex_lock(&g_lock);
        if (!s->error[0])
            snprintf(s->error, sizeof(s->error), "no media files found");
        pthread_mutex_unlock(&g_lock);
    }

    for (i = 0; i < nfiles && !s->cancel; i++) {
        FpRecord rec;
        int rc;

        pthread_mutex_lock(&g_lock);
        snprintf(s->current, sizeof(s->current), "%s", files[i]);
        s->file_processed_ms = 0;
        s->file_total_ms = 0;
        if (!s->force && fp_index_find_by_path(files[i]) >= 0) {
            s->skipped++;
            s->done++;
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        pthread_mutex_unlock(&g_lock);

        rc = fp_compute(files[i], s->level, &rec, &s->cancel,
                        fp_scan_progress, s);
        if (rc == 0) {
            fp_index_append(&rec);
            pthread_mutex_lock(&g_lock);
            s->done++;
            pthread_mutex_unlock(&g_lock);
        } else {
            pthread_mutex_lock(&g_lock);
            s->failed++;
            s->done++;
            pthread_mutex_unlock(&g_lock);
            av_log(NULL, AV_LOG_WARNING, "scan %d: %s 失败: %s\n",
                   s->id, files[i], rec.error[0] ? rec.error : "unknown");
        }
    }

    for (i = 0; i < nfiles; i++)
        free(files[i]);
    free(files);

    pthread_mutex_lock(&g_lock);
    s->finished_at = time(NULL);
    s->file_processed_ms = 0;
    s->file_total_ms = 0;
    if (s->cancel)
        s->state = TASK_CANCELED;
    else
        s->state = TASK_FINISHED;
    pthread_mutex_unlock(&g_lock);

    av_log(NULL, AV_LOG_INFO, "library scan %d end: total=%d done=%d failed=%d skipped=%d\n",
           s->id, s->total, s->done, s->failed, s->skipped);
    return NULL;
}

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
    free(t->file_name);
    free(t->rtsp);
    free(t->logo);
    if (t->info)
        task_handle_process_info_free(t->info);
    if (t->hs) {
        hot_switch_request_cancel(t->hs);
        hot_switch_wait(t->hs, NULL);
        hot_switch_destroy(t->hs);
    }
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

    av_log(NULL, AV_LOG_INFO, "task %d start: input=%s rtsp=%s cuda=%d hot_switch=%d\n",
           t->id, t->input, t->rtsp, t->cuda, t->hot_switch ? 1 : 0);

    /* 热切换任务：由 HotSwitchTask 独立监督线程管理各代管线，不经过下方旧路径 */
    if (t->hot_switch) {
        HotSwitchResult res;
        hot_switch_wait(t->hs, &res);
        ret = res.exit_code;
        if (ret != 0 && res.error[0])
            snprintf(task_err, sizeof(task_err), "%s", res.error);

        pthread_mutex_lock(&g_lock);
        t->final_total_duration = res.total_duration;
        t->final_pass_duration = res.pass_duration;
        t->final_rate = res.handled_rate;
        t->exit_code = ret;
        t->finished_at = time(NULL);
        if (t->state == TASK_CANCELING)
            t->state = TASK_CANCELED;
        else
            t->state = (ret == 0) ? TASK_FINISHED : TASK_FAILED;
        if (ret != 0) {
            if (task_err[0])
                snprintf(t->error, sizeof(t->error), "%s", task_err);
            else if (t->error[0] == '\0')
                snprintf(t->error, sizeof(t->error), "hot-switch pipeline failed (ret=%d)", ret);
        }
        state = t->state;
        pthread_mutex_unlock(&g_lock);
        av_log(NULL, AV_LOG_INFO, "task %d end: ret=%d state=%s (hot_switch)\n",
               t->id, ret, state_name(state));
        return NULL;
    }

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

/* 实际编码器名：CUDA 走 NVENC，CPU 走 x264/x265；与 push_stream_thread.c 的选择保持一致 */
static const char *task_encoder_name(bool cuda, const char *codec)
{
    bool hevc = codec && strcmp(codec, "hevc") == 0;
    if (cuda)
        return hevc ? "hevc_nvenc" : "h264_nvenc";
    return hevc ? "libx265" : "libx264";
}

/* 在持锁状态下渲染单个任务 */
static void render_task(str_buf *sb, const push_task *t, bool detail)
{
    TaskHandleProcessInfo *info = t->info;
    HotSwitchSnapshot hss;
    bool has_hss = false;
    bool finished = (t->state == TASK_FINISHED || t->state == TASK_FAILED || t->state == TASK_CANCELED);

    if (t->hot_switch && t->hs) {
        hot_switch_get_snapshot(t->hs, &hss);
        has_hss = true;
    }
    int64_t total;
    int64_t pos;
    if (has_hss) {
        total = (t->state == TASK_RUNNING || t->state == TASK_CANCELING)
                    ? hss.total_duration : t->final_total_duration;
        pos = (t->state == TASK_RUNNING || t->state == TASK_CANCELING)
                  ? hss.pass_duration : t->final_pass_duration;
    } else {
        total = info ? info->total_duration : t->final_total_duration;
        pos = info ? info->pass_duration : t->final_pass_duration;
    }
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
    sb_printf(sb, ",\"codec\":\"%s\"", t->codec[0] ? t->codec : (t->cuda ? "hevc" : "h264"));
    sb_printf(sb, ",\"encoder\":\"%s\"", task_encoder_name(t->cuda, t->codec));
    sb_printf(sb, ",\"resolution\":\"%s\"", t->res[0] ? t->res : "source");
    if (t->width > 0)
        sb_printf(sb, ",\"width\":%d,\"height\":%d", t->width, t->height);
    sb_printf(sb, ",\"rtsp\":");
    sb_json_str(sb, t->rtsp);
    sb_printf(sb, ",\"started_at\":%lld", (long long)t->started_at);
    sb_printf(sb, ",\"finished_at\":%lld", (long long)t->finished_at);
    if (t->hot_switch)
        sb_printf(sb, ",\"hot_switch\":true,\"switching\":%s", (has_hss && hss.switching) ? "true" : "false");
    if (finished)
        sb_printf(sb, ",\"exit_code\":%d", t->exit_code);
    if (detail) {
        sb_printf(sb, ",\"input\":");
        sb_json_str(sb, t->input);
        sb_printf(sb, ",\"file_name\":");
        sb_json_str(sb, t->file_name ? t->file_name : "");
        sb_printf(sb, ",\"subtitle\":");
        sb_json_str(sb, has_hss ? hss.subtitle : t->subtitle);
        sb_printf(sb, ",\"logo\":");
        sb_json_str(sb, has_hss ? hss.logo : t->logo);
        sb_printf(sb, ",\"video_index\":%d,\"audio_index\":%d,\"subtitle_index\":%d",
                  t->video_index,
                  has_hss ? hss.audio_index : t->audio_index,
                  has_hss ? hss.subtitle_index : t->subtitle_index);
        if (has_hss) {
            sb_printf(sb, ",\"logo_visible\":%s", hss.logo_visible ? "true" : "false");
            sb_printf(sb, ",\"subtitle_charenc\":");
            sb_json_str(sb, hss.subtitle_charenc);
            sb_printf(sb, ",\"tracks_probe\":");
            sb_json_str(sb, hss.probe_state);
            if (hss.last_switch_state[0] != '\0') {
                sb_printf(sb, ",\"last_switch\":{\"state\":");
                sb_json_str(sb, hss.last_switch_state);
                sb_printf(sb, ",\"command\":");
                sb_json_str(sb, hss.last_switch_cmd);
                sb_printf(sb, ",\"message\":");
                sb_json_str(sb, hss.last_switch_message);
                sb_printf(sb, ",\"at\":%lld}", hss.last_switch_at);
            }
        }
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

/* ---------------- 指纹 / 媒体库接口 ---------------- */

static void render_fp_job(str_buf *sb, fp_job *j, bool detail)
{
    sb_printf(sb, "{\"id\":%d,\"state\":\"%s\",\"level\":%d",
              j->id, state_name(j->state), j->level);
    sb_printf(sb, ",\"started_at\":%lld,\"finished_at\":%lld",
              (long long)j->started_at, (long long)j->finished_at);
    if (detail || j->state == TASK_FINISHED || j->state == TASK_FAILED) {
        char *rec = NULL;
        fp_record_to_json(&j->rec, &rec);
        if (rec) {
            sb_printf(sb, ",\"fingerprint\":%s", rec);
            free(rec);
        }
        if (j->rec.error[0]) {
            sb_printf(sb, ",\"error\":");
            sb_json_str(sb, j->rec.error);
        }
    }
    if (detail) {
        sb_printf(sb, ",\"input\":");
        sb_json_str(sb, j->input);
    }
    sb_printf(sb, "}");
}

static void render_fp_scan(str_buf *sb, fp_scan *s, bool detail)
{
    sb_printf(sb, "{\"id\":%d,\"state\":\"%s\",\"level\":%d,\"force\":%s",
              s->id, state_name(s->state), s->level, s->force ? "true" : "false");
    sb_printf(sb, ",\"total\":%d,\"done\":%d,\"failed\":%d,\"skipped\":%d",
              s->total, s->done, s->failed, s->skipped);
    if (s->file_total_ms > 0)
        sb_printf(sb, ",\"file_progress\":%.3f",
                  (double)s->file_processed_ms / (double)s->file_total_ms);
    sb_printf(sb, ",\"started_at\":%lld,\"finished_at\":%lld",
              (long long)s->started_at, (long long)s->finished_at);
    if (detail) {
        sb_printf(sb, ",\"dir\":");
        sb_json_str(sb, s->dir);
    }
    sb_printf(sb, ",\"current\":");
    sb_json_str(sb, s->current);
    if (s->error[0]) {
        sb_printf(sb, ",\"error\":");
        sb_json_str(sb, s->error);
    }
    sb_printf(sb, "}");
}

static void handle_fp_create(struct mg_connection *c, struct mg_http_message *hm)
{
    char *input = mg_json_get_str(hm->body, "$.input");
    fp_job *j = NULL;
    str_buf sb;
    int level;
    int rc;

    if (!input || !*input) {
        reply_error(c, 400, "input is required");
        goto out;
    }
    {
        const char *input_err = validate_input(input);
        if (input_err) {
            reply_error(c, 400, input_err);
            goto out;
        }
    }
    level = (int)mg_json_get_long(hm->body, "$.level", FP_LEVEL_VISUAL);
    if (level < FP_LEVEL_QUICK || level > FP_LEVEL_VISUAL)
        level = FP_LEVEL_VISUAL;

    j = calloc(1, sizeof(*j));
    if (!j) {
        reply_error(c, 500, "out of memory");
        goto out;
    }
    j->input = strdup(input);
    j->level = level;
    if (!j->input) {
        free(j);
        reply_error(c, 500, "out of memory");
        goto out;
    }

    pthread_mutex_lock(&g_lock);
    if (g_fp_job_count >= MAX_FP_JOBS) {
        pthread_mutex_unlock(&g_lock);
        free(j->input);
        free(j);
        reply_error(c, 507, "too many fingerprint jobs");
        goto out;
    }
    j->id = g_fp_next_id++;
    j->state = TASK_RUNNING;
    j->started_at = time(NULL);
    j->next = g_fp_jobs;
    g_fp_jobs = j;
    g_fp_job_count++;
    rc = pthread_create(&j->tid, NULL, fp_job_thread, j);
    if (rc != 0) {
        g_fp_jobs = j->next;
        g_fp_job_count--;
        pthread_mutex_unlock(&g_lock);
        free(j->input);
        free(j);
        reply_error(c, 500, "could not create job thread");
        goto out;
    }
    pthread_detach(j->tid);
    pthread_mutex_unlock(&g_lock);

    sb_init(&sb, 128);
    sb_printf(&sb, "{\"id\":%d,\"state\":\"running\",\"level\":%d}", j->id, level);
    reply_json(c, 202, &sb);
    j = NULL;

out:
    free(input);
}

/* 无状态模式下的统一回应：不保存任何指纹，库级查询没有意义 */
static void reply_stateless(struct mg_connection *c)
{
    reply_error(c, 410,
                "stateless service: fingerprints are returned per request and "
                "not stored; keep unique_key / dhash / ahash on the caller side "
                "to compare");
}

/* 从任务表摘除并释放一条指纹任务（线程已 detach，完成态可直接回收） */
static void drop_fp_job_locked(int id)
{
    fp_job *cur = g_fp_jobs, *prev = NULL;

    while (cur) {
        if (cur->id == id) {
            if (prev)
                prev->next = cur->next;
            else
                g_fp_jobs = cur->next;
            g_fp_job_count--;
            free(cur->input);
            free(cur);
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

/* ---------------- 无状态批量比对 ---------------- */

#define MAX_CMP_JOBS    4
#define MAX_CMP_INPUTS  32

typedef struct cmp_job {
    struct cmp_job *next;
    int id;
    int level;
    int state;
    int total, done, failed;
    char **inputs;
    FpRecord *recs;
    time_t started_at, finished_at;
    volatile bool cancel;
    pthread_t tid;
} cmp_job;

static cmp_job *g_cmp_jobs = NULL;
static int g_cmp_job_count = 0;
static int g_cmp_next_id = 1;

static cmp_job *find_cmp_job_locked(int id)
{
    cmp_job *j;

    for (j = g_cmp_jobs; j; j = j->next)
        if (j->id == id)
            return j;
    return NULL;
}

static void drop_cmp_job_locked(int id)
{
    cmp_job *cur = g_cmp_jobs, *prev = NULL;
    int i;

    while (cur) {
        if (cur->id == id) {
            if (prev)
                prev->next = cur->next;
            else
                g_cmp_jobs = cur->next;
            g_cmp_job_count--;
            for (i = 0; i < cur->total; i++)
                free(cur->inputs[i]);
            free(cur->inputs);
            free(cur->recs);
            free(cur);
            return;
        }
        prev = cur;
        cur = cur->next;
    }
}

static void *cmp_job_thread(void *arg)
{
    cmp_job *j = arg;
    int i;

    av_log(NULL, AV_LOG_INFO, "compare job %d start: %d inputs level=%d\n",
           j->id, j->total, j->level);

    for (i = 0; i < j->total; i++) {
        int rc;

        if (j->cancel)
            break;
        rc = fp_compute(j->inputs[i], j->level, &j->recs[i], &j->cancel,
                        NULL, NULL);
        pthread_mutex_lock(&g_lock);
        j->done++;
        if (rc != 0)
            j->failed++;
        pthread_mutex_unlock(&g_lock);
    }

    pthread_mutex_lock(&g_lock);
    j->finished_at = time(NULL);
    j->state = j->cancel ? TASK_CANCELED : TASK_FINISHED;
    pthread_mutex_unlock(&g_lock);

    av_log(NULL, AV_LOG_INFO, "compare job %d end: done=%d failed=%d\n",
           j->id, j->done, j->failed);
    return NULL;
}

static void handle_fp_list(struct mg_connection *c)
{
    str_buf sb;
    fp_job *j;
    bool first = true;

    sb_init(&sb, 1024);
    pthread_mutex_lock(&g_lock);
    sb_printf(&sb, "{\"count\":%d,\"jobs\":[", g_fp_job_count);
    for (j = g_fp_jobs; j; j = j->next) {
        if (!first)
            sb_printf(&sb, ",");
        render_fp_job(&sb, j, false);
        first = false;
    }
    sb_printf(&sb, "]}");
    pthread_mutex_unlock(&g_lock);
    reply_json(c, 200, &sb);
}

static void handle_fp_get(struct mg_connection *c, int id)
{
    str_buf sb;
    fp_job *j;
    bool found = false, done = false;

    sb_init(&sb, 1024);
    pthread_mutex_lock(&g_lock);
    j = find_fp_job_locked(id);
    if (j) {
        render_fp_job(&sb, j, true);
        found = true;
        done = (j->state != TASK_RUNNING && j->state != TASK_CANCELING);
        /* 无状态：结果取出后立即释放，服务端不再保留任何指纹 */
        if (done && g_stateless)
            drop_fp_job_locked(id);
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        reply_json(c, 200, &sb);
    } else {
        free(sb.buf);
        reply_error(c, 404, "fingerprint job not found");
    }
}

static void handle_fp_cancel(struct mg_connection *c, int id)
{
    str_buf sb;
    fp_job *j;
    bool found = false;

    sb_init(&sb, 128);
    pthread_mutex_lock(&g_lock);
    j = find_fp_job_locked(id);
    if (j) {
        if (j->state == TASK_RUNNING) {
            j->state = TASK_CANCELING;
            j->cancel = true;
        }
        sb_printf(&sb, "{\"id\":%d,\"state\":\"%s\"}", id, state_name(j->state));
        found = true;
    }
    pthread_mutex_unlock(&g_lock);

    if (found)
        reply_json(c, 202, &sb);
    else {
        free(sb.buf);
        reply_error(c, 404, "fingerprint job not found");
    }
}

/* 解析 {"key":["a","b",...]} 形式的字符串数组。
 * mongoose 自带的 JSON path 不支持数组下标，这里自己扫一遍。 */
static int parse_string_array(const char *body, const char *key,
                              char **items, int max)
{
    const char *p;
    int n = 0;

    if (!body || !key)
        return 0;
    p = strstr(body, key);
    if (!p)
        return 0;
    p = strchr(p, '[');
    if (!p)
        return 0;
    p++;

    while (*p && *p != ']' && n < max) {
        char *dst;
        size_t len = 0;

        if (*p != '"') {
            p++;
            continue;
        }
        p++;
        dst = malloc(strlen(p) + 1);
        if (!dst)
            break;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) {
                p++;
                switch (*p) {
                case 'n': dst[len++] = '\n'; break;
                case 'r': dst[len++] = '\r'; break;
                case 't': dst[len++] = '\t'; break;
                default:  dst[len++] = *p;   break;   /* \" \\ \/ */
                }
            } else {
                dst[len++] = *p;
            }
            p++;
        }
        dst[len] = '\0';
        items[n++] = dst;
        if (*p == '"')
            p++;
    }
    return n;
}

static void handle_cmp_create(struct mg_connection *c, struct mg_http_message *hm)
{
    cmp_job *j = NULL;
    str_buf sb;
    char *body = NULL;
    int level = (int)mg_json_get_long(hm->body, "$.level", FP_LEVEL_VISUAL);
    int n = 0, i, rc;

    if (level < FP_LEVEL_QUICK || level > FP_LEVEL_VISUAL)
        level = FP_LEVEL_VISUAL;

    j = calloc(1, sizeof(*j));
    if (!j) {
        reply_error(c, 500, "out of memory");
        return;
    }
    j->inputs = calloc(MAX_CMP_INPUTS, sizeof(char *));
    j->recs = calloc(MAX_CMP_INPUTS, sizeof(FpRecord));
    if (!j->inputs || !j->recs) {
        reply_error(c, 500, "out of memory");
        goto fail;
    }

    body = malloc(hm->body.len + 1);
    if (!body) {
        reply_error(c, 500, "out of memory");
        goto fail;
    }
    memcpy(body, hm->body.buf, hm->body.len);
    body[hm->body.len] = '\0';

    n = parse_string_array(body, "\"inputs\"", j->inputs, MAX_CMP_INPUTS);
    j->total = n;
    j->level = level;
    if (n == 0) {
        reply_error(c, 400, "inputs is required");
        goto fail;
    }
    for (i = 0; i < n; i++) {
        if (!*j->inputs[i] || validate_input(j->inputs[i])) {
            reply_error(c, 400, "invalid input in inputs[]");
            goto fail;
        }
    }

    pthread_mutex_lock(&g_lock);
    if (g_cmp_job_count >= MAX_CMP_JOBS) {
        pthread_mutex_unlock(&g_lock);
        reply_error(c, 507, "too many compare jobs");
        goto fail;
    }
    j->id = g_cmp_next_id++;
    j->state = TASK_RUNNING;
    j->started_at = time(NULL);
    j->next = g_cmp_jobs;
    g_cmp_jobs = j;
    g_cmp_job_count++;
    rc = pthread_create(&j->tid, NULL, cmp_job_thread, j);
    if (rc != 0) {
        g_cmp_jobs = j->next;
        g_cmp_job_count--;
        pthread_mutex_unlock(&g_lock);
        reply_error(c, 500, "could not create compare thread");
        goto fail;
    }
    pthread_detach(j->tid);
    pthread_mutex_unlock(&g_lock);

    sb_init(&sb, 128);
    sb_printf(&sb, "{\"id\":%d,\"state\":\"running\",\"total\":%d,\"level\":%d}",
              j->id, j->total, j->level);
    reply_json(c, 202, &sb);
    free(body);
    return;

fail:
    free(body);
    if (j) {
        for (i = 0; i < j->total; i++)
            free(j->inputs[i]);
        free(j->inputs);
        free(j->recs);
        free(j);
    }
}

static void handle_cmp_get(struct mg_connection *c, int id)
{
    str_buf sb;
    cmp_job *j;
    bool found = false, done = false;
    int i;

    sb_init(&sb, 4096);
    pthread_mutex_lock(&g_lock);
    j = find_cmp_job_locked(id);
    if (j) {
        found = true;
        done = (j->state != TASK_RUNNING && j->state != TASK_CANCELING);
        sb_printf(&sb,
                  "{\"id\":%d,\"state\":\"%s\",\"total\":%d,\"done\":%d,"
                  "\"failed\":%d,\"items\":[",
                  j->id, state_name(j->state), j->total, j->done, j->failed);
        for (i = 0; i < j->total; i++) {
            char *line = NULL;

            fp_record_to_json(&j->recs[i], &line);
            if (!line)
                continue;
            if (i)
                sb_printf(&sb, ",");
            sb_printf(&sb, "%s", line);
            free(line);
        }
        sb_printf(&sb, "]}");
        /* 无状态：取走即释放 */
        if (done)
            drop_cmp_job_locked(id);
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        reply_json(c, 200, &sb);
    } else {
        free(sb.buf);
        reply_error(c, 404, "compare job not found");
    }
}

static void handle_cmp_cancel(struct mg_connection *c, int id)
{
    str_buf sb;
    cmp_job *j;
    bool found = false;

    sb_init(&sb, 64);
    pthread_mutex_lock(&g_lock);
    j = find_cmp_job_locked(id);
    if (j) {
        if (j->state == TASK_RUNNING) {
            j->state = TASK_CANCELING;
            j->cancel = true;
        }
        sb_printf(&sb, "{\"id\":%d,\"state\":\"%s\"}", id, state_name(j->state));
        found = true;
    }
    pthread_mutex_unlock(&g_lock);

    if (found)
        reply_json(c, 202, &sb);
    else {
        free(sb.buf);
        reply_error(c, 404, "compare job not found");
    }
}

static void handle_scan_create(struct mg_connection *c, struct mg_http_message *hm)
{
    char *dir = mg_json_get_str(hm->body, "$.dir");
    fp_scan *s = NULL;
    struct stat st;
    str_buf sb;
    int level;
    int rc;

    if (!dir || !*dir) {
        reply_error(c, 400, "dir is required");
        goto out;
    }
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        reply_error(c, 400, "dir is not a readable directory");
        goto out;
    }
    level = (int)mg_json_get_long(hm->body, "$.level", FP_LEVEL_VISUAL);
    if (level < FP_LEVEL_QUICK || level > FP_LEVEL_VISUAL)
        level = FP_LEVEL_VISUAL;

    s = calloc(1, sizeof(*s));
    if (!s) {
        reply_error(c, 500, "out of memory");
        goto out;
    }
    s->dir = strdup(dir);
    if (!s->dir) {
        free(s);
        reply_error(c, 500, "out of memory");
        goto out;
    }
    s->level = level;
    mg_json_get_bool(hm->body, "$.force", &s->force);

    pthread_mutex_lock(&g_lock);
    if (g_fp_scan_count >= MAX_FP_SCANS || has_running_scan_locked()) {
        pthread_mutex_unlock(&g_lock);
        free(s->dir);
        free(s);
        reply_error(c, 409, "another library scan is already running");
        goto out;
    }
    s->id = g_fp_next_scan_id++;
    s->state = TASK_RUNNING;
    s->started_at = time(NULL);
    s->next = g_fp_scans;
    g_fp_scans = s;
    g_fp_scan_count++;
    rc = pthread_create(&s->tid, NULL, fp_scan_thread, s);
    if (rc != 0) {
        g_fp_scans = s->next;
        g_fp_scan_count--;
        pthread_mutex_unlock(&g_lock);
        free(s->dir);
        free(s);
        reply_error(c, 500, "could not create scan thread");
        goto out;
    }
    pthread_detach(s->tid);
    pthread_mutex_unlock(&g_lock);

    sb_init(&sb, 128);
    sb_printf(&sb, "{\"id\":%d,\"state\":\"running\",\"level\":%d}", s->id, level);
    reply_json(c, 202, &sb);
    s = NULL;

out:
    free(dir);
}

static void handle_scan_list(struct mg_connection *c)
{
    str_buf sb;
    fp_scan *s;
    bool first = true;

    sb_init(&sb, 1024);
    pthread_mutex_lock(&g_lock);
    sb_printf(&sb, "{\"count\":%d,\"scans\":[", g_fp_scan_count);
    for (s = g_fp_scans; s; s = s->next) {
        if (!first)
            sb_printf(&sb, ",");
        render_fp_scan(&sb, s, false);
        first = false;
    }
    sb_printf(&sb, "]}");
    pthread_mutex_unlock(&g_lock);
    reply_json(c, 200, &sb);
}

static void handle_scan_get(struct mg_connection *c, int id)
{
    str_buf sb;
    fp_scan *s;
    bool found = false;

    sb_init(&sb, 1024);
    pthread_mutex_lock(&g_lock);
    s = find_fp_scan_locked(id);
    if (s) {
        render_fp_scan(&sb, s, true);
        found = true;
    }
    pthread_mutex_unlock(&g_lock);

    if (found) {
        reply_json(c, 200, &sb);
    } else {
        free(sb.buf);
        reply_error(c, 404, "scan not found");
    }
}

static void handle_scan_cancel(struct mg_connection *c, int id)
{
    str_buf sb;
    fp_scan *s;
    bool found = false;

    sb_init(&sb, 128);
    pthread_mutex_lock(&g_lock);
    s = find_fp_scan_locked(id);
    if (s) {
        s->cancel = true;
        if (s->state == TASK_RUNNING)
            s->state = TASK_CANCELING;
        sb_printf(&sb, "{\"id\":%d,\"state\":\"%s\"}", id, state_name(s->state));
        found = true;
    }
    pthread_mutex_unlock(&g_lock);

    if (found)
        reply_json(c, 202, &sb);
    else {
        free(sb.buf);
        reply_error(c, 404, "scan not found");
    }
}

/* ---- 库内检索：条目、统计、重复组、单点查询 ---- */

static void render_item(str_buf *sb, const FpRecord *r)
{
    sb_printf(sb, "{\"path\":");
    sb_json_str(sb, r->path);
    sb_printf(sb, ",\"size\":%lld,\"level\":%d", (long long)r->size, r->level);
    sb_printf(sb, ",\"unique_key\":");
    sb_json_str(sb, r->unique_key);
    sb_printf(sb, ",\"quick_hash\":");
    sb_json_str(sb, r->quick_hash);
    sb_printf(sb, ",\"duration_ms\":%lld", (long long)r->duration_ms);
    sb_printf(sb, ",\"vcodec\":");
    sb_json_str(sb, r->vcodec);
    sb_printf(sb, ",\"acodec\":");
    sb_json_str(sb, r->acodec);
    sb_printf(sb, ",\"width\":%d,\"height\":%d,\"fps\":%.3f",
              r->width, r->height, r->fps);
    sb_printf(sb, ",\"phash_n\":%d,\"elapsed_ms\":%lld",
              r->phash_n, (long long)r->elapsed_ms);
    if (r->error[0]) {
        sb_printf(sb, ",\"error\":");
        sb_json_str(sb, r->error);
    }
    sb_printf(sb, "}");
}

static void handle_items(struct mg_connection *c, struct mg_http_message *hm)
{
    char offbuf[32] = "0", limbuf[32] = "50";
    int offset, limit, i, n, emitted = 0;
    str_buf sb;

    mg_http_get_var(&hm->query, "offset", offbuf, sizeof(offbuf));
    mg_http_get_var(&hm->query, "limit", limbuf, sizeof(limbuf));
    offset = atoi(offbuf);
    limit = atoi(limbuf);
    if (offset < 0)
        offset = 0;
    if (limit <= 0 || limit > 500)
        limit = 50;

    sb_init(&sb, 4096);
    fp_index_lock();
    n = fp_index_count();
    sb_printf(&sb, "{\"total\":%d,\"offset\":%d,\"limit\":%d,\"items\":[",
              n, offset, limit);
    for (i = offset; i < n && emitted < limit; i++, emitted++) {
        const FpRecord *r = fp_index_get(i);
        if (emitted)
            sb_printf(&sb, ",");
        render_item(&sb, r);
    }
    sb_printf(&sb, "]}");
    fp_index_unlock();
    reply_json(c, 200, &sb);
}

static int fp_uf_find(int *parent, int x)
{
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

static void fp_uf_union(int *parent, int a, int b)
{
    a = fp_uf_find(parent, a);
    b = fp_uf_find(parent, b);
    if (a != b)
        parent[b] = a;
}

typedef enum { GRP_QUICK = 0, GRP_STREAM = 1, GRP_VISUAL = 2 } grp_kind;

/* 输出某一类重复组，返回组数 */
static int emit_duplicate_groups(str_buf *sb, grp_kind kind, int n, bool *printed)
{
    int *parent = malloc((size_t)n * sizeof(int));
    int groups = 0, i, j;
    bool first_group = true;

    if (!parent || n <= 0) {
        free(parent);
        sb_printf(sb, "[]");
        return 0;
    }
    for (i = 0; i < n; i++)
        parent[i] = i;

    for (i = 0; i < n; i++) {
        const FpRecord *a = fp_index_get(i);
        if (printed[i] || a->size < g_dup_min_size)
            continue;
        for (j = i + 1; j < n; j++) {
            const FpRecord *b = fp_index_get(j);
            if (printed[j] || b->size < g_dup_min_size)
                continue;
            if (kind == GRP_QUICK && a->quick_hash[0] &&
                !strcmp(a->quick_hash, b->quick_hash))
                fp_uf_union(parent, i, j);
            else if (kind == GRP_STREAM && a->unique_key[0] &&
                     !strcmp(a->unique_key, b->unique_key))
                fp_uf_union(parent, i, j);
            else if (kind == GRP_VISUAL && fp_visual_match(a, b))
                fp_uf_union(parent, i, j);
        }
    }

    sb_printf(sb, "[");
    for (i = 0; i < n; i++) {
        int count = 0;
        if (printed[i] || fp_uf_find(parent, i) != i)
            continue;
        for (j = i; j < n; j++)
            if (!printed[j] && fp_uf_find(parent, j) == i)
                count++;
        if (count < 2)
            continue;

        if (!first_group)
            sb_printf(sb, ",");
        first_group = false;
        groups++;

        sb_printf(sb, "{\"count\":%d,\"files\":[", count);
        {
            bool first_file = true;
            for (j = i; j < n; j++) {
                const FpRecord *r;
                if (printed[j] || fp_uf_find(parent, j) != i)
                    continue;
                r = fp_index_get(j);
                if (!first_file)
                    sb_printf(sb, ",");
                first_file = false;
                sb_printf(sb, "{\"path\":");
                sb_json_str(sb, r->path);
                sb_printf(sb, ",\"size\":%lld,\"level\":%d}",
                          (long long)r->size, r->level);
                printed[j] = true;
            }
        }
        sb_printf(sb, "]}");
    }
    sb_printf(sb, "]");

    free(parent);
    return groups;
}

static void handle_duplicates(struct mg_connection *c)
{
    str_buf sb;
    int n;
    bool *printed;
    int gq, gs, gv;

    sb_init(&sb, 4096);
    fp_index_lock();
    n = fp_index_count();

    sb_printf(&sb, "{\"items\":%d,\"quick_groups\":", n);
    printed = calloc((size_t)(n > 0 ? n : 1), sizeof(bool));
    gq = emit_duplicate_groups(&sb, GRP_QUICK, n, printed);
    free(printed);

    sb_printf(&sb, ",\"stream_groups\":");
    printed = calloc((size_t)(n > 0 ? n : 1), sizeof(bool));
    gs = emit_duplicate_groups(&sb, GRP_STREAM, n, printed);
    free(printed);

    sb_printf(&sb, ",\"visual_groups\":");
    printed = calloc((size_t)(n > 0 ? n : 1), sizeof(bool));
    gv = emit_duplicate_groups(&sb, GRP_VISUAL, n, printed);
    free(printed);

    sb_printf(&sb, ",\"summary\":{\"quick\":%d,\"stream\":%d,\"visual\":%d}}",
              gq, gs, gv);
    fp_index_unlock();
    reply_json(c, 200, &sb);
}

static void handle_stats(struct mg_connection *c)
{
    str_buf sb;
    int i, n, l1 = 0, l2 = 0, l3 = 0;
    int64_t total_size = 0;
    int dup_quick = 0, dup_stream = 0;

    sb_init(&sb, 512);
    fp_index_lock();
    n = fp_index_count();
    for (i = 0; i < n; i++) {
        const FpRecord *r = fp_index_get(i);
        total_size += r->size;
        if (r->level >= FP_LEVEL_VISUAL)
            l3++;
        else if (r->level >= FP_LEVEL_STREAM)
            l2++;
        else if (r->level >= FP_LEVEL_QUICK)
            l1++;
    }
    /* 冗余副本数 = 每个重复组内除首份之外的条目数（组内每份额外计 1 次），
     * 比按重复对计数更贴近"删掉这些能省多少"的语义。 */
    for (i = 0; i < n; i++) {
        const FpRecord *a = fp_index_get(i);
        bool seen_q = false, seen_s = false;
        int j;

        if (a->size < g_dup_min_size)
            continue;
        for (j = 0; j < i && !(seen_q && seen_s); j++) {
            const FpRecord *b = fp_index_get(j);

            if (b->size < g_dup_min_size)
                continue;
            if (!seen_q && a->quick_hash[0] &&
                !strcmp(a->quick_hash, b->quick_hash)) {
                dup_quick++;
                seen_q = true;
            }
            if (!seen_s && a->unique_key[0] &&
                !strcmp(a->unique_key, b->unique_key)) {
                dup_stream++;
                seen_s = true;
            }
        }
    }
    sb_printf(&sb,
              "{\"items\":%d,\"by_level\":{\"1\":%d,\"2\":%d,\"3\":%d},"
              "\"total_size\":%" PRId64 ",\"redundant_copies\":{\"quick\":%d,\"stream\":%d}}",
              n, l1, l2, l3, total_size, dup_quick, dup_stream);
    fp_index_unlock();
    reply_json(c, 200, &sb);
}

static void handle_lookup(struct mg_connection *c, struct mg_http_message *hm)
{
    char path[FP_PATH_MAX] = {0};
    str_buf sb;
    int idx, i, n;
    bool found = false;

    mg_http_get_var(&hm->query, "path", path, sizeof(path));
    if (!path[0]) {
        reply_error(c, 400, "path is required");
        return;
    }

    sb_init(&sb, 2048);
    fp_index_lock();
    n = fp_index_count();
    idx = fp_index_find_by_path(path);
    if (idx >= 0) {
        const FpRecord *r = fp_index_get(idx);
        sb_printf(&sb, "{\"found\":true,\"item\":");
        render_item(&sb, r);
        sb_printf(&sb, ",\"copies\":[");
        {
            bool first = true;
            for (i = 0; i < n; i++) {
                const FpRecord *o = fp_index_get(i);
                if (i == idx)
                    continue;
                if ((r->quick_hash[0] && !strcmp(r->quick_hash, o->quick_hash)) ||
                    (r->unique_key[0] && !strcmp(r->unique_key, o->unique_key)) ||
                    fp_visual_match(r, o)) {
                    if (!first)
                        sb_printf(&sb, ",");
                    first = false;
                    sb_printf(&sb, "{\"path\":");
                    sb_json_str(&sb, o->path);
                    sb_printf(&sb, ",\"size\":%lld,\"level\":%d}",
                              (long long)o->size, o->level);
                }
            }
        }
        sb_printf(&sb, "]}");
        found = true;
    }
    fp_index_unlock();

    if (found)
        reply_json(c, 200, &sb);
    else {
        free(sb.buf);
        reply_error(c, 404, "path not in fingerprint index");
    }
}

static void handle_create(struct mg_connection *c, struct mg_http_message *hm)
{
    char *input = mg_json_get_str(hm->body, "$.input");
    char *rtsp = mg_json_get_str(hm->body, "$.rtsp");
    char *subtitle = mg_json_get_str(hm->body, "$.subtitle");
    char *file_name = mg_json_get_str(hm->body, "$.file_name");
    char *logo = mg_json_get_str(hm->body, "$.logo");
    char *codec_param = mg_json_get_str(hm->body, "$.codec");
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
        logo = strdup(default_logo_path());
    }

    t = calloc(1, sizeof(*t));
    if (!t) {
        reply_error(c, 500, "out of memory");
        goto out;
    }
    t->input = strdup(input);
    t->subtitle = strdup(subtitle ? subtitle : "");
    t->file_name = strdup(file_name ? file_name : "");
    t->rtsp = strdup(rtsp);
    t->logo = strdup(logo ? logo : default_logo_path());
    t->video_index = (int)mg_json_get_long(hm->body, "$.video_index", 0);
    t->audio_index = (int)mg_json_get_long(hm->body, "$.audio_index", 0);
    t->subtitle_index = (int)mg_json_get_long(hm->body, "$.subtitle_index", -1);
    mg_json_get_bool(hm->body, "$.cuda", &t->cuda);
    t->fade = true;
    mg_json_get_bool(hm->body, "$.fade", &t->fade);
    t->duration_frames = (uint64_t)mg_json_get_long(hm->body, "$.duration_frames", 480);
    t->interval_frames = (uint64_t)mg_json_get_long(hm->body, "$.interval_frames", 480 * 6);
    t->present_frames = (uint64_t)mg_json_get_long(hm->body, "$.present_frames", 480 * 3);

    /* 输出像素：1080p / 2160p 时把编码尺寸固定为标准分辨率，
     * 滤镜链里做等比缩放 + 黑边补齐，不拉伸变形；不传则跟随源分辨率。 */
    {
        int w = 0, h = 0;
        const char *res = NULL;
        char *res_param = mg_json_get_str(hm->body, "$.resolution");
        if (res_param)
            res = res_param;
        if (res && *res) {
            if (!strcasecmp(res, "1080") || !strcasecmp(res, "1080p") || !strcasecmp(res, "fhd")) {
                w = 1920; h = 1080;
            } else if (!strcasecmp(res, "2160") || !strcasecmp(res, "2160p") || !strcasecmp(res, "4k") ||
                       !strcasecmp(res, "uhd")) {
                w = 3840; h = 2160;
            } else if (!strcasecmp(res, "source") || !strcasecmp(res, "auto") || !strcasecmp(res, "0")) {
                w = 0; h = 0;
            }
            /* 其它非法值按跟随源处理，不报错，避免打断既有调用方 */
        }
        t->width = w;
        t->height = h;
        snprintf(t->res, sizeof(t->res), "%s",
                 w == 1920 ? "1080p" : (w == 3840 ? "2160p" : "source"));
        free(res_param);
    }

    /* 输出编码：codec 显式指定 h264/hevc 时听调用方，缺省/auto 按硬件自动
     * （CUDA 默认 HEVC，CPU 默认 H.264）；rtmp(FLV) 容器不支持 HEVC，强制回落 H.264。 */
    enum AVCodecID vcodec_id = t->cuda ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    if (codec_param && *codec_param) {
        if (!strcasecmp(codec_param, "h264") || !strcasecmp(codec_param, "avc"))
            vcodec_id = AV_CODEC_ID_H264;
        else if (!strcasecmp(codec_param, "hevc") || !strcasecmp(codec_param, "h265") ||
                 !strcasecmp(codec_param, "h.265"))
            vcodec_id = AV_CODEC_ID_HEVC;
        /* 其它值（含 auto）保持按硬件自动的结果 */
    }
    if (!strncmp(t->rtsp, "rtmp", 4))
        vcodec_id = AV_CODEC_ID_H264;
    snprintf(t->codec, sizeof(t->codec), "%s",
             vcodec_id == AV_CODEC_ID_HEVC ? "hevc" : "h264");

    t->hot_switch = false;
    mg_json_get_bool(hm->body, "$.hot_switch", &t->hot_switch);
    t->logo_visible = true;

    if (!t->input || !t->subtitle || !t->rtsp || !t->logo) {
        free_task(t);
        reply_error(c, 500, "out of memory");
        t = NULL;
        goto out;
    }

    if (t->hot_switch) {
        HotSwitchParams hp;
        char hs_err[128] = {0};
        memset(&hp, 0, sizeof(hp));
        hp.input = t->input;
        hp.rtsp = t->rtsp;
        hp.subtitle = t->subtitle;
        hp.logo = t->logo;
        hp.logo_visible = true;
        hp.video_index = t->video_index;
        hp.audio_index = t->audio_index;
        hp.subtitle_index = t->subtitle_index;
        hp.subtitle_charenc = "UTF-8";
        hp.cuda = t->cuda;
        hp.fade = t->fade;
        hp.width = t->width;
        hp.height = t->height;
        hp.video_codec_id = vcodec_id;
        hp.duration_frames = t->duration_frames;
        hp.interval_frames = t->interval_frames;
        hp.present_frames = t->present_frames;
        hp.s3 = &g_s3;
        t->hs = hot_switch_create(&hp, hs_err, sizeof(hs_err));
        if (!t->hs) {
            free_task(t);
            t = NULL;
            reply_error(c, 500, hs_err[0] ? hs_err : "could not create hot-switch pipeline");
            goto out;
        }
    } else {
        t->info = task_handle_process_info_alloc();
        if (!t->info) {
            free_task(t);
            reply_error(c, 500, "out of memory");
            t = NULL;
            goto out;
        }
        t->info->video_codec_id = vcodec_id;
        t->info->width = t->width;
        t->info->height = t->height;
        t->info->control->subtitle_time_offset = 0;
        t->info->control->subtitle_charenc = (char *)"UTF-8";
        t->info->encodec_para->v_gop_size = 120;
        t->info->encodec_para->v_max_b_frames = 5;
        t->info->encodec_para->aq_min = 60;
        t->info->encodec_para->aq_max = 60;
    }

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
    sb_printf(&sb, "{\"id\":%d,\"state\":\"running\",\"cuda\":%s,\"codec\":\"%s\",\"encoder\":\"%s\",\"resolution\":\"%s\"}",
              t->id, t->cuda ? "true" : "false", t->codec,
              task_encoder_name(t->cuda, t->codec), t->res);
    reply_json(c, 201, &sb);
    t = NULL;

out:
    free(input);
    free(rtsp);
    free(subtitle);
    free(file_name);
    free(logo);
    free(codec_param);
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
        if (t->hot_switch && t->hs)
            hot_switch_request_cancel(t->hs);
        else if (t->info)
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

/* ---------------- 热切换（仅 hot_switch:true 任务） ---------------- */

static bool check_hot_switch_task(struct mg_connection *c, int id,
                                  HotSwitchTask **hs_out, int *state_out)
{
    push_task *t;
    bool found = false;
    bool hot = false;
    HotSwitchTask *hs = NULL;
    int state = 0;

    pthread_mutex_lock(&g_lock);
    t = find_task_locked(id);
    if (t) {
        found = true;
        hot = t->hot_switch && t->hs != NULL;
        hs = t->hs;
        state = t->state;
    }
    pthread_mutex_unlock(&g_lock);

    if (!found) {
        reply_error(c, 404, "task not found");
        return false;
    }
    if (!hot) {
        reply_error(c, 409, "task is not hot-switchable (create with hot_switch:true)");
        return false;
    }
    if (hs_out)
        *hs_out = hs;
    if (state_out)
        *state_out = state;
    return true;
}

static void handle_tracks_get(struct mg_connection *c, int id)
{
    HotSwitchTask *hs = NULL;
    int state = 0;
    HotSwitchSnapshot snap;
    str_buf sb;
    char *streams;

    if (!check_hot_switch_task(c, id, &hs, &state))
        return;

    hot_switch_get_snapshot(hs, &snap);
    streams = hot_switch_get_tracks_json(hs);

    sb_init(&sb, 1024);
    sb_printf(&sb, "{\"id\":%d,\"hot_switch\":true,\"state\":\"%s\",\"probe_state\":",
              id, state_name(state));
    sb_json_str(&sb, snap.probe_state);
    sb_printf(&sb, ",\"current\":{\"audio_index\":%d,\"subtitle_index\":%d,\"subtitle\":",
              snap.audio_index, snap.subtitle_index);
    sb_json_str(&sb, snap.subtitle);
    sb_printf(&sb, ",\"subtitle_charenc\":");
    sb_json_str(&sb, snap.subtitle_charenc);
    sb_printf(&sb, ",\"logo\":");
    sb_json_str(&sb, snap.logo);
    sb_printf(&sb, ",\"logo_visible\":%s}", snap.logo_visible ? "true" : "false");
    sb_printf(&sb, ",\"streams\":%s}", streams ? streams : "null");
    free(streams);
    reply_json(c, 200, &sb);
}

static void handle_tracks_set(struct mg_connection *c, struct mg_http_message *hm, int id)
{
    HotSwitchTask *hs = NULL;
    int state = 0;
    bool has_audio = mg_json_get(hm->body, "$.audio_index", NULL) >= 0;
    bool has_sub_idx = mg_json_get(hm->body, "$.subtitle_index", NULL) >= 0;
    bool has_sub = mg_json_get(hm->body, "$.subtitle", NULL) >= 0;
    long audio_val = mg_json_get_long(hm->body, "$.audio_index", -2);
    long sub_idx_val = mg_json_get_long(hm->body, "$.subtitle_index", -2);
    char *sub_path = has_sub ? mg_json_get_str(hm->body, "$.subtitle") : NULL;
    char *charenc = mg_json_get_str(hm->body, "$.subtitle_charenc");
    HotSwitchSubmit req;
    char err[128] = {0};
    int rc;
    str_buf sb;

    if (!has_audio && !has_sub_idx && !has_sub) {
        reply_error(c, 400, "audio_index, subtitle_index or subtitle is required");
        goto out;
    }
    if (has_sub && has_sub_idx) {
        reply_error(c, 400, "subtitle and subtitle_index are mutually exclusive");
        goto out;
    }
    if (has_audio && audio_val < -1) {
        reply_error(c, 400, "audio_index must be >= -1");
        goto out;
    }
    if (has_sub_idx && sub_idx_val < -1) {
        reply_error(c, 400, "subtitle_index must be >= -1");
        goto out;
    }
    if (has_sub && (!sub_path || (sub_path[0] && strlen(sub_path) > 1000))) {
        reply_error(c, 400, "invalid subtitle path");
        goto out;
    }

    if (!check_hot_switch_task(c, id, &hs, &state))
        goto out;
    if (state != TASK_RUNNING) {
        reply_error(c, 409, "task is not running");
        goto out;
    }

    memset(&req, 0, sizeof(req));
    req.audio_index = has_audio ? (int)audio_val : -2;
    req.subtitle_index = has_sub_idx ? (int)sub_idx_val : -2;
    req.set_subtitle = has_sub;
    req.subtitle = has_sub ? sub_path : NULL;
    req.subtitle_charenc = (charenc && charenc[0]) ? charenc : NULL;
    req.set_logo = false;
    req.logo = NULL;
    req.logo_visible = -1;

    rc = hot_switch_submit(hs, &req, err, sizeof(err));
    if (rc == 0) {
        sb_init(&sb, 128);
        sb_printf(&sb, "{\"id\":%d,\"accepted\":true,\"state\":\"switching\"}", id);
        reply_json(c, 202, &sb);
    } else {
        reply_error(c, 409, err[0] ? err : "switch rejected");
    }

out:
    free(sub_path);
    free(charenc);
}

static void handle_logo_set(struct mg_connection *c, struct mg_http_message *hm, int id)
{
    HotSwitchTask *hs = NULL;
    int state = 0;
    bool has_logo = mg_json_get(hm->body, "$.logo", NULL) >= 0;
    bool has_visible = mg_json_get(hm->body, "$.visible", NULL) >= 0;
    char *logo = has_logo ? mg_json_get_str(hm->body, "$.logo") : NULL;
    bool visible = true;
    HotSwitchSubmit req;
    char err[128] = {0};
    int rc;
    str_buf sb;

    if (!has_logo && !has_visible) {
        reply_error(c, 400, "logo or visible is required");
        goto out;
    }
    if (has_visible)
        mg_json_get_bool(hm->body, "$.visible", &visible);
    if (has_logo) {
        if (!logo)
            logo = strdup("");
        if (logo[0] == '\0') {
            free(logo);
            logo = strdup(default_logo_path());
        }
    }

    if (!check_hot_switch_task(c, id, &hs, &state))
        goto out;
    if (state != TASK_RUNNING) {
        reply_error(c, 409, "task is not running");
        goto out;
    }

    memset(&req, 0, sizeof(req));
    req.audio_index = -2;
    req.subtitle_index = -2;
    req.set_subtitle = false;
    req.subtitle_charenc = NULL;
    req.set_logo = has_logo;
    req.logo = has_logo ? logo : NULL;
    req.logo_visible = has_visible ? (visible ? 1 : 0) : -1;

    rc = hot_switch_submit(hs, &req, err, sizeof(err));
    if (rc == 0) {
        sb_init(&sb, 128);
        sb_printf(&sb, "{\"id\":%d,\"accepted\":true,\"state\":\"switching\"}", id);
        reply_json(c, 202, &sb);
    } else {
        reply_error(c, 409, err[0] ? err : "switch rejected");
    }

out:
    free(logo);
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

    /* 批量比对必须排在 /api/v1/fingerprints/# 之前 */
    if (mg_match(hm->uri, mg_str("/api/v1/fingerprints/compare/#"), caps)) {
        int cid = parse_id(caps[0]);

        if (mg_match(hm->method, mg_str("GET"), NULL))
            handle_cmp_get(c, cid);
        else if (mg_match(hm->method, mg_str("DELETE"), NULL) ||
                 mg_match(hm->method, mg_str("POST"), NULL))
            handle_cmp_cancel(c, cid);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/fingerprints/compare"), NULL)) {
        if (mg_match(hm->method, mg_str("POST"), NULL))
            handle_cmp_create(c, hm);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/fingerprints/#/cancel"), caps)) {
        if (!mg_match(hm->method, mg_str("POST"), NULL)) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_fp_cancel(c, parse_id(caps[0]));
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/fingerprints/#"), caps)) {
        int id = parse_id(caps[0]);
        if (mg_match(hm->method, mg_str("GET"), NULL))
            handle_fp_get(c, id);
        else if (mg_match(hm->method, mg_str("DELETE"), NULL) ||
                 mg_match(hm->method, mg_str("POST"), NULL))
            handle_fp_cancel(c, id);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/fingerprints"), NULL)) {
        if (mg_match(hm->method, mg_str("POST"), NULL))
            handle_fp_create(c, hm);
        else if (mg_match(hm->method, mg_str("GET"), NULL))
            handle_fp_list(c);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    /* 无状态模式：library/* 依赖累积索引，直接说明不支持 */
    if (g_stateless && hm->uri.len >= 15 &&
        !strncmp(hm->uri.buf, "/api/v1/library", 15)) {
        reply_stateless(c);
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/scan/#/cancel"), caps)) {
        if (!mg_match(hm->method, mg_str("POST"), NULL)) {
            reply_error(c, 405, "method not allowed");
            return;
        }
        handle_scan_cancel(c, parse_id(caps[0]));
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/scan/#"), caps)) {
        int id = parse_id(caps[0]);
        if (mg_match(hm->method, mg_str("GET"), NULL))
            handle_scan_get(c, id);
        else if (mg_match(hm->method, mg_str("DELETE"), NULL) ||
                 mg_match(hm->method, mg_str("POST"), NULL))
            handle_scan_cancel(c, id);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/scan"), NULL)) {
        if (mg_match(hm->method, mg_str("POST"), NULL))
            handle_scan_create(c, hm);
        else if (mg_match(hm->method, mg_str("GET"), NULL))
            handle_scan_list(c);
        else
            reply_error(c, 405, "method not allowed");
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/items"), NULL)) {
        if (mg_match(hm->method, mg_str("GET"), NULL)) {
            handle_items(c, hm);
        } else {
            reply_error(c, 405, "method not allowed");
        }
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/duplicates"), NULL)) {
        if (mg_match(hm->method, mg_str("GET"), NULL)) {
            handle_duplicates(c);
        } else {
            reply_error(c, 405, "method not allowed");
        }
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/stats"), NULL)) {
        if (mg_match(hm->method, mg_str("GET"), NULL)) {
            handle_stats(c);
        } else {
            reply_error(c, 405, "method not allowed");
        }
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/library/lookup"), NULL)) {
        if (mg_match(hm->method, mg_str("GET"), NULL)) {
            handle_lookup(c, hm);
        } else {
            reply_error(c, 405, "method not allowed");
        }
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/tasks/#/tracks"), caps)) {
        int id = parse_id(caps[0]);
        if (mg_match(hm->method, mg_str("GET"), NULL)) {
            handle_tracks_get(c, id);
        } else if (mg_match(hm->method, mg_str("POST"), NULL)) {
            handle_tracks_set(c, hm, id);
        } else {
            reply_error(c, 405, "method not allowed");
        }
        return;
    }

    if (mg_match(hm->uri, mg_str("/api/v1/tasks/#/logo"), caps)) {
        int id = parse_id(caps[0]);
        if (mg_match(hm->method, mg_str("PUT"), NULL) ||
            mg_match(hm->method, mg_str("POST"), NULL)) {
            handle_logo_set(c, hm, id);
        } else {
            reply_error(c, 405, "method not allowed");
        }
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
            "  DELETE /api/v1/tasks/{id}          取消任务\n"
            "  GET    /api/v1/tasks/{id}/tracks   热切换任务：查询轨道与当前状态\n"
            "  POST   /api/v1/tasks/{id}/tracks   热切换任务：切换音轨/字幕\n"
            "  PUT    /api/v1/tasks/{id}/logo     热切换任务：替换/隐藏/恢复 Logo\n"
            "\n"
            "指纹与媒体库:\n"
            "  POST   /api/v1/fingerprints        单文件指纹(JSON: input 必填, level 1~3)\n"
            "  GET    /api/v1/fingerprints/{id}   取结果；取完即释放，服务端不留任何指纹\n"
            "  POST   /api/v1/fingerprints/compare  批量比对(JSON: inputs 数组, level)\n"
            "  GET    /api/v1/fingerprints/compare/{id}  取批量结果；取完即释放\n"
            "\n"
            "  library/* 仅在启动时给 --index <文件> 才可用；默认无状态模式一律 410\n"
            "\n"
            "  --index PATH               指纹索引文件；默认 :memory: 无状态，只按需计算返回\n"
            "  --dup-min-size MB          去重忽略小于该体积的文件，默认 %d MB\n"
            "  --l2-sample-ms MS          L2 每段采样时长（3 段），0 为全量逐包，默认 15000\n",
            prog, AVLAOFLCH_VERSION, DEFAULT_PORT,
            (int)(g_dup_min_size / (1024 * 1024)));
}

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT;
    struct mg_mgr mgr;
    char url[64];
    int64_t l2_sample_ms = 15000;   /* L2 每段采样时长，0 表示全量逐包 */

    /* 输入统一是 http(s) 视频源，指纹与推流都依赖网络协议栈 */
    avformat_network_init();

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
        } else if (!strcmp(argv[i], "--index") && i + 1 < argc) {
            snprintf(g_index_path, sizeof(g_index_path), "%s", argv[++i]);
            /* 显式给索引文件时才恢复累积索引与去重查询 */
            g_stateless = !strcmp(g_index_path, ":memory:");
        } else if (!strcmp(argv[i], "--dup-min-size") && i + 1 < argc) {
            g_dup_min_size = (int64_t)atoll(argv[++i]) * 1024 * 1024;
        } else if (!strcmp(argv[i], "--l2-sample-ms") && i + 1 < argc) {
            l2_sample_ms = atoll(argv[++i]);
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_usage(AV_LOG_INFO, argv[0]);
            return 0;
        } else {
            print_usage(AV_LOG_ERROR, argv[0]);
            return 1;
        }
    }
    fp_set_stream_sample(l2_sample_ms, 3);

    if (port <= 0 || port > 65535) {
        av_log(NULL, AV_LOG_ERROR, "invalid port: %d\n", port);
        return 1;
    }

    av_log_set_level(AV_LOG_INFO);
    mg_log_set_fn(mongoose_log_to_avlog, NULL);
    g_started_at = time(NULL);

    if (!g_stateless && strcmp(g_index_path, ":memory:") != 0) {
        ensure_parent_dir(g_index_path);
        if (fp_index_init(g_index_path) < 0) {
            av_log(NULL, AV_LOG_WARNING, "指纹索引不可写，改为无状态模式\n");
            g_stateless = true;
            fp_index_init(":memory:");
        }
    } else {
        fp_index_init(":memory:");
    }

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
