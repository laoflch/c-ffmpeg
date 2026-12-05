/*
 * fingerprint.c：媒体指纹与唯一标识实现。
 *
 * 见 fingerprint.h 的分层说明。全部读取路径都是流式的：
 * 本地文件用 avio/stdio 顺序读，网络地址交给 libavformat，
 * 绝不下载到本地临时文件再做二次处理。
 */
#include "fingerprint.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hash.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---------------- 小工具 ---------------- */

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool is_canceled(volatile bool *cancel)
{
    return cancel && *cancel;
}

static void hex_encode(const uint8_t *src, int len, char *dst)
{
    static const char *d = "0123456789abcdef";
    int i;
    for (i = 0; i < len; i++) {
        dst[i * 2]     = d[src[i] >> 4];
        dst[i * 2 + 1] = d[src[i] & 0x0f];
    }
    dst[len * 2] = '\0';
}

static void sha256_hex(const uint8_t *data, size_t len, char out[FP_HASH_HEX])
{
    struct AVHashContext *h = NULL;

    if (av_hash_alloc(&h, "sha256") < 0) {
        out[0] = '\0';
        return;
    }
    av_hash_init(h);
    av_hash_update(h, data, len);
    uint8_t md[64];
    av_hash_final(h, md);
    hex_encode(md, av_hash_get_size(h), out);
    av_hash_freep(&h);
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} fsb;

static void fsb_init(fsb *sb, size_t cap)
{
    sb->buf = malloc(cap);
    sb->len = 0;
    sb->cap = sb->buf ? cap : 0;
    if (sb->buf)
        sb->buf[0] = '\0';
}

static void fsb_printf(fsb *sb, const char *fmt, ...)
{
    va_list ap;
    int need;

    if (!sb->buf)
        return;

    for (;;) {
        size_t avail = sb->cap - sb->len;
        va_start(ap, fmt);
        need = vsnprintf(sb->buf + sb->len, avail, fmt, ap);
        va_end(ap);
        if (need < 0)
            return;
        if ((size_t)need < avail) {
            sb->len += (size_t)need;
            return;
        }
        size_t ncap = sb->cap * 2 + (size_t)need;
        char *grown = realloc(sb->buf, ncap);
        if (!grown)
            return;
        sb->buf = grown;
        sb->cap = ncap;
    }
}

static void fsb_json_str(fsb *sb, const char *s)
{
    const unsigned char *p;

    fsb_printf(sb, "\"");
    for (p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"':  fsb_printf(sb, "\\\""); break;
        case '\\': fsb_printf(sb, "\\\\"); break;
        case '\n': fsb_printf(sb, "\\n");  break;
        case '\r': fsb_printf(sb, "\\r");  break;
        case '\t': fsb_printf(sb, "\\t");  break;
        default:
            if (*p < 0x20)
                fsb_printf(sb, "\\u%04x", *p);
            else
                fsb_printf(sb, "%c", *p);
        }
    }
    fsb_printf(sb, "\"");
}

/* ---------------- L1：文件级快速指纹 ---------------- */

/* 从 AVIO 尽量读满 want 字节，返回实际读到的字节数 */
static int avio_read_full(AVIOContext *pb, uint8_t *buf, int want)
{
    int total = 0;

    while (total < want) {
        int n = avio_read(pb, buf + total, want - total);
        if (n <= 0)
            break;
        total += n;
    }
    return total;
}

/* L1 只读头尾各 4MB：本地文件走普通 IO，http(s) 源走 Range 请求，
 * 不会把整片拉下来，符合只做流式读取的约束。 */
static int compute_quick(const char *path, int64_t *size_io,
                         char out[FP_HASH_HEX], char *err, size_t errsz)
{
    AVIOContext *pb = NULL;
    struct AVHashContext *h = NULL;
    uint8_t *buf = NULL;
    uint8_t md[64];
    char hdr[64];
    int64_t size = size_io ? *size_io : 0;
    int hdrlen, got, rc = -1;

    if (avio_open2(&pb, path, AVIO_FLAG_READ, NULL, NULL) < 0) {
        snprintf(err, errsz, "open failed");
        return -1;
    }
    if (size <= 0)
        size = avio_size(pb);
    if (size <= 0) {
        snprintf(err, errsz, "unknown size");
        goto done;
    }
    if (av_hash_alloc(&h, "sha256") < 0) {
        snprintf(err, errsz, "hash alloc failed");
        goto done;
    }
    buf = malloc(FP_QUICK_CHUNK);
    if (!buf) {
        snprintf(err, errsz, "out of memory");
        goto done;
    }

    av_hash_init(h);
    hdrlen = snprintf(hdr, sizeof(hdr), "%lld", (long long)size);
    av_hash_update(h, (const uint8_t *)hdr, (size_t)hdrlen);

    got = avio_read_full(pb, buf, (int)FP_QUICK_CHUNK);
    if (got > 0)
        av_hash_update(h, buf, (size_t)got);

    if (size > (int64_t)FP_QUICK_CHUNK * 2 &&
        avio_seek(pb, size - (int64_t)FP_QUICK_CHUNK, SEEK_SET) >= 0) {
        got = avio_read_full(pb, buf, (int)FP_QUICK_CHUNK);
        if (got > 0)
            av_hash_update(h, buf, (size_t)got);
    }

    av_hash_final(h, md);
    hex_encode(md, av_hash_get_size(h), out);
    if (size_io)
        *size_io = size;
    rc = 0;

done:
    av_hash_freep(&h);
    free(buf);
    if (pb)
        avio_closep(&pb);
    return rc;
}

/* ---------------- L2：码流级指纹 ---------------- */

static void fill_stream_meta(AVFormatContext *fmt, int vs, int as, FpRecord *r)
{
    r->video_stream_index = vs;
    r->audio_stream_index = as;

    /* http 源的 size 由 L2 打开容器后才能探到 */
    if (r->size <= 0 && fmt->pb) {
        int64_t sz = avio_size(fmt->pb);

        if (sz > 0)
            r->size = sz;
    }

    if (fmt->duration > 0)
        r->duration_ms = fmt->duration / (AV_TIME_BASE / 1000);

    if (vs >= 0) {
        AVStream *st = fmt->streams[vs];
        const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id);
        snprintf(r->vcodec, sizeof(r->vcodec), "%s", desc ? desc->name : "unknown");
        r->width = st->codecpar->width;
        r->height = st->codecpar->height;
        AVRational fr = av_guess_frame_rate(fmt, st, NULL);
        if (fr.num > 0 && fr.den > 0)
            r->fps = av_q2d(fr);
    }
    if (as >= 0) {
        AVStream *st = fmt->streams[as];
        const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id);
        snprintf(r->acodec, sizeof(r->acodec), "%s", desc ? desc->name : "unknown");
    }
}

/* L2 采样参数：默认 3 段 × 每段 15 秒。http 输入全量逐包等于整片传输，
 * 采样后单文件只需几十 MB 流量，且同片不同拷贝的落点仍一致。 */
static int64_t g_l2_sample_ms = 15000;
static int g_l2_sample_segs = 3;

void fp_set_stream_sample(int64_t sample_ms, int segs)
{
    g_l2_sample_ms = sample_ms;
    g_l2_sample_segs = segs > 0 ? segs : 3;
}

/* 分段采样版 L2：seek 到 0%/45%/90% 附近各读一段包做 sha256 */
static int compute_streams_sampled(AVFormatContext *fmt, int vs, int as,
                                   FpRecord *r, volatile bool *cancel,
                                   FpProgressCb cb, void *ud,
                                   char *err, size_t errsz)
{
    struct AVHashContext *hv = NULL, *ha = NULL;
    AVPacket *pkt = NULL;
    int segs = g_l2_sample_segs > 0 ? g_l2_sample_segs : 3;
    int64_t total_ms = r->duration_ms;
    int s, rc = -1;

    if (av_hash_alloc(&hv, "sha256") < 0) {
        snprintf(err, errsz, "hash alloc failed");
        return -1;
    }
    av_hash_init(hv);
    if (as >= 0) {
        if (av_hash_alloc(&ha, "sha256") < 0) {
            av_hash_freep(&hv);
            snprintf(err, errsz, "hash alloc failed");
            return -1;
        }
        av_hash_init(ha);
    }
    pkt = av_packet_alloc();
    if (!pkt) {
        av_hash_freep(&hv);
        av_hash_freep(&ha);
        snprintf(err, errsz, "out of memory");
        return -1;
    }

    r->stream_sampled = 1;

    for (s = 0; s < segs; s++) {
        int pct = segs == 1 ? 0 : (s * 90) / (segs - 1);
        int64_t start_ms = total_ms * pct / 100;
        int64_t stop_ms = start_ms + g_l2_sample_ms;
        int64_t target;

        if (is_canceled(cancel)) {
            snprintf(err, errsz, "canceled");
            goto done;
        }

        if (s > 0) {
            target = av_rescale_q(start_ms, (AVRational){1, 1000},
                                  AV_TIME_BASE_Q);
            if (av_seek_frame(fmt, -1, target, AVSEEK_FLAG_BACKWARD) < 0)
                continue;
        }

        while (av_read_frame(fmt, pkt) >= 0) {
            AVStream *st = fmt->streams[pkt->stream_index];
            int64_t pts_ms = -1;

            if (is_canceled(cancel)) {
                snprintf(err, errsz, "canceled");
                goto done;
            }
            if (pkt->pts != AV_NOPTS_VALUE)
                pts_ms = av_rescale_q(pkt->pts, st->time_base,
                                      (AVRational){1, 1000});

            /* 只收本段窗口内的包：seek 落点会落在本段之前的关键帧上，
             * 不裁剪会把上一段的包重复计入。 */
            if (pts_ms < 0 || (pts_ms >= start_ms && pts_ms <= stop_ms)) {
                if (pkt->stream_index == vs) {
                    av_hash_update(hv, pkt->data, (size_t)pkt->size);
                    r->packets_v++;
                } else if (ha && pkt->stream_index == as) {
                    av_hash_update(ha, pkt->data, (size_t)pkt->size);
                    r->packets_a++;
                }
            }
            av_packet_unref(pkt);
            if (pts_ms >= 0 && pts_ms > stop_ms)
                break;
        }

        if (cb)
            cb(stop_ms, total_ms, ud);
    }

    {
        uint8_t md[64];

        av_hash_final(hv, md);
        hex_encode(md, av_hash_get_size(hv), r->video_hash);
        if (ha) {
            av_hash_final(ha, md);
            hex_encode(md, av_hash_get_size(ha), r->audio_hash);
        } else {
            r->audio_hash[0] = '\0';
        }
        {
            char joined[FP_HASH_HEX * 2 + 8];
            int n = snprintf(joined, sizeof(joined), "v:%s|a:%s",
                             r->video_hash, r->audio_hash);

            sha256_hex((const uint8_t *)joined, (size_t)n, r->unique_key);
        }
    }

    if (r->packets_v == 0) {
        snprintf(err, errsz, "no video packets read in sampled segments");
        goto done;
    }
    rc = 0;

done:
    av_packet_free(&pkt);
    av_hash_freep(&hv);
    av_hash_freep(&ha);
    return rc;
}

static int compute_streams(AVFormatContext *fmt, int vs, int as, FpRecord *r,
                           volatile bool *cancel, FpProgressCb cb, void *ud,
                           char *err, size_t errsz)
{
    struct AVHashContext *hv = NULL, *ha = NULL;
    AVPacket *pkt;
    int64_t total_ms = r->duration_ms > 0 ? r->duration_ms : -1;
    int64_t last_cb = 0;

    if (vs < 0) {
        snprintf(err, errsz, "no video stream");
        return -1;
    }

    /* 有时长信息且开启了采样，就走分段采样 */
    if (g_l2_sample_ms > 0 && r->duration_ms > 0)
        return compute_streams_sampled(fmt, vs, as, r, cancel, cb, ud,
                                       err, errsz);

    if (av_hash_alloc(&hv, "sha256") < 0) {
        snprintf(err, errsz, "hash alloc failed");
        return -1;
    }
    av_hash_init(hv);
    if (as >= 0) {
        if (av_hash_alloc(&ha, "sha256") < 0) {
            av_hash_freep(&hv);
            snprintf(err, errsz, "hash alloc failed");
            return -1;
        }
        av_hash_init(ha);
    }

    pkt = av_packet_alloc();
    if (!pkt) {
        av_hash_freep(&hv);
        av_hash_freep(&ha);
        snprintf(err, errsz, "out of memory");
        return -1;
    }

    while (av_read_frame(fmt, pkt) >= 0) {
        if (is_canceled(cancel)) {
            av_packet_free(&pkt);
            av_hash_freep(&hv);
            av_hash_freep(&ha);
            snprintf(err, errsz, "canceled");
            return -1;
        }

        if (pkt->stream_index == vs) {
            av_hash_update(hv, pkt->data, (size_t)pkt->size);
            r->packets_v++;
        } else if (ha && pkt->stream_index == as) {
            av_hash_update(ha, pkt->data, (size_t)pkt->size);
            r->packets_a++;
        }

        if (cb) {
            int64_t pos = 0;
            if (pkt->pts != AV_NOPTS_VALUE) {
                AVStream *st = fmt->streams[pkt->stream_index];
                pos = av_rescale_q(pkt->pts, st->time_base, (AVRational){1, 1000});
            }
            if (pos - last_cb >= 1000 || pos < last_cb) {
                cb(pos, total_ms, ud);
                last_cb = pos;
            }
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);

    {
        uint8_t md[64];
        av_hash_final(hv, md);
        hex_encode(md, av_hash_get_size(hv), r->video_hash);
        av_hash_freep(&hv);

        if (ha) {
            av_hash_final(ha, md);
            hex_encode(md, av_hash_get_size(ha), r->audio_hash);
            av_hash_freep(&ha);
        } else {
            r->audio_hash[0] = '\0';
        }
    }

    /* unique_key = sha256("v:<video_hash>|a:<audio_hash>") */
    {
        char joined[FP_HASH_HEX * 2 + 8];
        int n = snprintf(joined, sizeof(joined), "v:%s|a:%s",
                         r->video_hash, r->audio_hash);
        sha256_hex((const uint8_t *)joined, (size_t)n, r->unique_key);
    }

    if (r->packets_v == 0) {
        snprintf(err, errsz, "no video packets read");
        return -1;
    }
    return 0;
}

/* ---------------- L3：画面抽样指纹 ---------------- */

/* 5 个 64bit 按位多数投票 */
static uint64_t vote_bits(const uint64_t *vals, int n)
{
    uint64_t out = 0;
    int bit, i;

    for (bit = 0; bit < 64; bit++) {
        int ones = 0;
        for (i = 0; i < n; i++)
            if (vals[i] & (1ULL << bit))
                ones++;
        if (ones * 2 > n)
            out |= 1ULL << bit;
    }
    return out;
}

/* 9x8 灰度 → 64bit 水平差分哈希 */
static uint64_t dhash_of(const uint8_t *g)
{
    uint64_t v = 0;
    int bit = 0, y, x;

    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            if (g[y * 9 + x] > g[y * 9 + x + 1])
                v |= 1ULL << bit;
            bit++;
        }
    }
    return v;
}

/* 8x8 灰度 → 均值二值哈希 */
static uint64_t ahash_of(const uint8_t *g)
{
    uint64_t v = 0;
    int sum = 0, i;
    int avg;

    for (i = 0; i < 64; i++)
        sum += g[i];
    avg = sum / 64;

    for (i = 0; i < 64; i++)
        if (g[i] > avg)
            v |= 1ULL << i;
    return v;
}

static int compute_visual(AVFormatContext *fmt, int vs, FpRecord *r,
                          volatile bool *cancel)
{
    AVStream *st;
    const AVCodec *codec;
    AVCodecContext *dec = NULL;
    struct SwsContext *sws_d = NULL, *sws_a = NULL;
    AVPacket *pkt = NULL;
    AVFrame *frm = NULL;
    int s;

    if (vs < 0)
        return -1;

    st = fmt->streams[vs];
    codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec)
        return -1;

    dec = avcodec_alloc_context3(codec);
    if (!dec)
        return -1;
    if (avcodec_parameters_to_context(dec, st->codecpar) < 0 ||
        avcodec_open2(dec, codec, NULL) < 0) {
        avcodec_free_context(&dec);
        return -1;
    }

    pkt = av_packet_alloc();
    frm = av_frame_alloc();
    if (!pkt || !frm) {
        av_packet_free(&pkt);
        av_frame_free(&frm);
        avcodec_free_context(&dec);
        return -1;
    }

    r->phash_n = 0;

    /* 采样点以 stream 时间基为基准；部分容器 stream duration 不可用时回退到容器时长 */
    for (s = 0; s < FP_MAX_SAMPLES; s++) {
        int pct = 5 + (90 * s) / (FP_MAX_SAMPLES - 1);
        int64_t dur = st->duration;
        int64_t ts;
        int got = 0;
        uint64_t dv[5], av[5];

        if (is_canceled(cancel))
            break;

        if (dur <= 0 && fmt->duration > 0) {
            dur = av_rescale_q(fmt->duration, (AVRational){1, AV_TIME_BASE},
                               st->time_base);
        }
        if (dur <= 0)
            continue;

        ts = dur * pct / 100;
        if (av_seek_frame(fmt, vs, ts, AVSEEK_FLAG_BACKWARD) < 0) {
            av_log(NULL, AV_LOG_DEBUG, "fingerprint: seek %d%% 失败\n", pct);
            continue;
        }
        avcodec_flush_buffers(dec);

        while (got < 5 && !is_canceled(cancel)) {
            int ret = av_read_frame(fmt, pkt);
            int sret;

            if (ret < 0)
                break;
            if (pkt->stream_index != vs) {
                av_packet_unref(pkt);
                continue;
            }
            sret = avcodec_send_packet(dec, pkt);
            av_packet_unref(pkt);
            if (sret < 0 && sret != AVERROR(EAGAIN))
                continue;

            while (got < 5) {
                uint8_t gd[9 * 8], ga[8 * 8];
                uint8_t *dst_d[4] = { gd, NULL, NULL, NULL };
                uint8_t *dst_a[4] = { ga, NULL, NULL, NULL };
                int stride_d[4] = { 9, 0, 0, 0 };
                int stride_a[4] = { 8, 0, 0, 0 };
                int rret = avcodec_receive_frame(dec, frm);

                if (rret == AVERROR(EAGAIN) || rret == AVERROR_EOF)
                    break;
                if (rret < 0)
                    break;

                sws_d = sws_getCachedContext(sws_d, frm->width, frm->height,
                                             (enum AVPixelFormat)frm->format,
                                             9, 8, AV_PIX_FMT_GRAY8,
                                             SWS_BILINEAR, NULL, NULL, NULL);
                sws_a = sws_getCachedContext(sws_a, frm->width, frm->height,
                                             (enum AVPixelFormat)frm->format,
                                             8, 8, AV_PIX_FMT_GRAY8,
                                             SWS_BILINEAR, NULL, NULL, NULL);
                if (!sws_d || !sws_a) {
                    av_frame_unref(frm);
                    got = 5;   /* 放弃该点 */
                    break;
                }
                sws_scale(sws_d, (const uint8_t *const *)frm->data,
                          frm->linesize, 0, frm->height, dst_d, stride_d);
                sws_scale(sws_a, (const uint8_t *const *)frm->data,
                          frm->linesize, 0, frm->height, dst_a, stride_a);

                dv[got] = dhash_of(gd);
                av[got] = ahash_of(ga);
                got++;
                av_frame_unref(frm);
            }
        }

        if (got > 0) {
            r->dhash[r->phash_n] = vote_bits(dv, got);
            r->ahash[r->phash_n] = vote_bits(av, got);
            r->phash_n++;
        }
        if (s == 0)
            av_log(NULL, AV_LOG_INFO,
                   "fingerprint: L3 首点 pct=%d%% dur=%" PRId64 " ts=%" PRId64 " got=%d\n",
                   pct, dur, ts, got);
    }

    av_packet_free(&pkt);
    av_frame_free(&frm);
    avcodec_free_context(&dec);
    if (sws_d)
        sws_freeContext(sws_d);
    if (sws_a)
        sws_freeContext(sws_a);
    return r->phash_n > 0 ? 0 : -1;
}

/* ---------------- 编排 ---------------- */

int fp_compute(const char *input, int level, FpRecord *out,
               volatile bool *cancel, FpProgressCb cb, void *ud)
{
    AVFormatContext *fmt = NULL;
    struct stat st;
    int64_t t0 = now_ms();
    int vs = -1, as = -1;
    int rc = 0;

    if (!input || !*input || !out)
        return -1;

    memset(out, 0, sizeof(*out));
    snprintf(out->path, FP_PATH_MAX, "%s", input);
    out->level = 0;

    if (stat(input, &st) == 0) {
        if (!S_ISREG(st.st_mode)) {
            snprintf(out->error, sizeof(out->error),
                     "not a regular file: %s", input);
            out->elapsed_ms = now_ms() - t0;
            return -1;
        }
        out->size = st.st_size;
        out->mtime = st.st_mtime;
    }

    if (level > FP_LEVEL_VISUAL)
        level = FP_LEVEL_VISUAL;
    if (level < FP_LEVEL_QUICK)
        level = FP_LEVEL_QUICK;

    /* L1：本地普通文件与 http(s) 源统一走 AVIO 读头尾。
     * stat 失败一般是 http(s) 源，size 交给 compute_quick 从 AVIO 探测。 */
    if (compute_quick(input, &out->size, out->quick_hash,
                      out->error, sizeof(out->error)) < 0) {
        if (level < FP_LEVEL_STREAM) {
            out->elapsed_ms = now_ms() - t0;
            return -1;
        }
        av_log(NULL, AV_LOG_WARNING,
               "fingerprint: L1 不可用（%s），继续 L2/L3: %s\n",
               out->error, input);
        out->error[0] = 0;
    } else {
        out->level = FP_LEVEL_QUICK;
    }

    if (level < FP_LEVEL_STREAM) {
        out->elapsed_ms = now_ms() - t0;
        return 0;
    }

    if (avformat_open_input(&fmt, input, NULL, NULL) < 0) {
        snprintf(out->error, sizeof(out->error), "cannot open input");
        out->elapsed_ms = now_ms() - t0;
        return -1;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        snprintf(out->error, sizeof(out->error), "cannot read stream info");
        avformat_close_input(&fmt);
        out->elapsed_ms = now_ms() - t0;
        return -1;
    }

    vs = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    as = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    fill_stream_meta(fmt, vs, as, out);

    if (compute_streams(fmt, vs, as, out, cancel, cb, ud,
                        out->error, sizeof(out->error)) < 0) {
        avformat_close_input(&fmt);
        out->elapsed_ms = now_ms() - t0;
        return -1;
    }
    out->level = FP_LEVEL_STREAM;

    if (level >= FP_LEVEL_VISUAL) {
        if (compute_visual(fmt, vs, out, cancel) == 0)
            out->level = FP_LEVEL_VISUAL;
        /* 画面抽样失败不视为整体失败：L2 仍然有效 */
    }

    avformat_close_input(&fmt);
    out->elapsed_ms = now_ms() - t0;
    return rc == 0 ? 0 : rc;
}

/* 相似度：20 点里至少 16 点同时通过 dHash 与 aHash */
int fp_hamming64(uint64_t a, uint64_t b)
{
    return __builtin_popcountll(a ^ b);
}

int fp_visual_match(const FpRecord *a, const FpRecord *b)
{
    int n, pass = 0, valid = 0;

    if (!a || !b || a->phash_n <= 0 || b->phash_n <= 0)
        return 0;

    n = a->phash_n < b->phash_n ? a->phash_n : b->phash_n;
    if (n < 8)
        return 0;

    for (int i = 0; i < n; i++) {
        int dv, av;

        /* 黑场/白场这类退化帧的哈希在所有片子里都相同，不算同片证据 */
        if (a->dhash[i] == 0 || a->dhash[i] == UINT64_MAX ||
            b->dhash[i] == 0 || b->dhash[i] == UINT64_MAX)
            continue;
        valid++;
        dv = fp_hamming64(a->dhash[i], b->dhash[i]);
        av = fp_hamming64(a->ahash[i], b->ahash[i]);
        /* 任一路哈希足够接近即认为该点画面一致：4K HDR 与 1080p SDR
         * 亮度分布差异大，aHash 会整体偏移，而 dHash（梯度方向）稳定。 */
        if (dv <= FP_VISUAL_HAMMING || av <= FP_VISUAL_HAMMING)
            pass++;
    }
    if (valid < 8)
        return 0;
    return pass * 100 >= valid * FP_VISUAL_RATIO_PCT;
}

/* ---------------- 序列化 ---------------- */

static void fsb_hashes(fsb *sb, const uint64_t *v, int n)
{
    int i;
    fsb_printf(sb, "[");
    for (i = 0; i < n; i++)
        fsb_printf(sb, "%s\"%016llx\"", i ? "," : "",
                   (unsigned long long)v[i]);
    fsb_printf(sb, "]");
}

void fp_record_to_json(const FpRecord *r, char **out)
{
    fsb sb;

    *out = NULL;
    fsb_init(&sb, 1024);
    if (!sb.buf)
        return;

    fsb_printf(&sb, "{\"path\":");
    fsb_json_str(&sb, r->path);
    fsb_printf(&sb, ",\"size\":%lld,\"mtime\":%lld",
               (long long)r->size, (long long)r->mtime);
    fsb_printf(&sb, ",\"quick_hash\":");
    fsb_json_str(&sb, r->quick_hash);
    fsb_printf(&sb, ",\"video_hash\":");
    fsb_json_str(&sb, r->video_hash);
    fsb_printf(&sb, ",\"audio_hash\":");
    fsb_json_str(&sb, r->audio_hash);
    fsb_printf(&sb, ",\"unique_key\":");
    fsb_json_str(&sb, r->unique_key);
    fsb_printf(&sb, ",\"vcodec\":");
    fsb_json_str(&sb, r->vcodec);
    fsb_printf(&sb, ",\"acodec\":");
    fsb_json_str(&sb, r->acodec);
    fsb_printf(&sb, ",\"width\":%d,\"height\":%d,\"fps\":%.3f",
               r->width, r->height, r->fps);
    fsb_printf(&sb, ",\"duration_ms\":%lld,\"packets_v\":%lld,\"packets_a\":%lld",
               (long long)r->duration_ms, (long long)r->packets_v,
               (long long)r->packets_a);
    fsb_printf(&sb, ",\"video_stream_index\":%d,\"audio_stream_index\":%d"
               ",\"stream_sampled\":%d",
               r->video_stream_index, r->audio_stream_index, r->stream_sampled);
    fsb_printf(&sb, ",\"phash_n\":%d,\"dhash\":", r->phash_n);
    fsb_hashes(&sb, r->dhash, r->phash_n < 0 ? 0 : r->phash_n);
    fsb_printf(&sb, ",\"ahash\":");
    fsb_hashes(&sb, r->ahash, r->phash_n < 0 ? 0 : r->phash_n);
    fsb_printf(&sb, ",\"level\":%d,\"elapsed_ms\":%lld", r->level,
               (long long)r->elapsed_ms);
    fsb_printf(&sb, ",\"error\":");
    fsb_json_str(&sb, r->error);
    fsb_printf(&sb, "}");

    *out = sb.buf;
}

/* ---------------- 极简 JSON 取值（只解析本模块自己写出的行） ---------------- */

static const char *line_find_key(const char *line, const char *key)
{
    char pat[64];
    const char *p;

    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(line, pat);
    if (!p)
        return NULL;
    p += strlen(pat);
    while (*p == ' ')
        p++;
    return p;
}

static void line_get_str(const char *line, const char *key, char *out, size_t n)
{
    const char *p = line_find_key(line, key);
    size_t i = 0;

    out[0] = '\0';
    if (!p || *p != '"')
        return;
    p++;
    while (*p && *p != '"' && i + 1 < n) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out[i++] = '\n'; break;
            case 'r': out[i++] = '\r'; break;
            case 't': out[i++] = '\t'; break;
            case '"': out[i++] = '"'; break;
            case '\\': out[i++] = '\\'; break;
            default: out[i++] = *p;
            }
            p++;
        } else {
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
}

static int64_t line_get_i64(const char *line, const char *key, int64_t def)
{
    const char *p = line_find_key(line, key);

    if (!p)
        return def;
    return strtoll(p, NULL, 10);
}

static double line_get_dbl(const char *line, const char *key, double def)
{
    const char *p = line_find_key(line, key);

    if (!p)
        return def;
    return strtod(p, NULL);
}

static int line_get_hex_array(const char *line, const char *key,
                              uint64_t *out, int max)
{
    const char *p = line_find_key(line, key);
    int n = 0;

    if (!p || *p != '[')
        return 0;
    p++;
    while (*p && *p != ']' && n < max) {
        char *end = NULL;
        unsigned long long v;
        while (*p == ' ' || *p == ',' || *p == '"')
            p++;
        if (*p == ']' || !*p)
            break;
        v = strtoull(p, &end, 16);
        if (end == p)
            break;
        out[n++] = v;
        p = end;
    }
    return n;
}

/* ---------------- 索引 ---------------- */

static FpRecord *g_recs;
static int g_rec_count;
static int g_rec_cap;
static char g_index_path[FP_PATH_MAX];
static pthread_mutex_t g_index_lock = PTHREAD_MUTEX_INITIALIZER;

void fp_index_lock(void)
{
    pthread_mutex_lock(&g_index_lock);
}

void fp_index_unlock(void)
{
    pthread_mutex_unlock(&g_index_lock);
}

int fp_index_count(void)
{
    return g_rec_count;
}

const FpRecord *fp_index_get(int i)
{
    if (i < 0 || i >= g_rec_count)
        return NULL;
    return &g_recs[i];
}

int fp_index_find_by_path(const char *path)
{
    int i;

    for (i = 0; i < g_rec_count; i++)
        if (!strcmp(g_recs[i].path, path))
            return i;
    return -1;
}

static int parse_line(const char *line, FpRecord *r)
{
    memset(r, 0, sizeof(*r));
    line_get_str(line, "path", r->path, sizeof(r->path));
    if (!r->path[0])
        return -1;
    r->size = line_get_i64(line, "size", 0);
    r->mtime = line_get_i64(line, "mtime", 0);
    line_get_str(line, "quick_hash", r->quick_hash, sizeof(r->quick_hash));
    line_get_str(line, "video_hash", r->video_hash, sizeof(r->video_hash));
    line_get_str(line, "audio_hash", r->audio_hash, sizeof(r->audio_hash));
    line_get_str(line, "unique_key", r->unique_key, sizeof(r->unique_key));
    line_get_str(line, "vcodec", r->vcodec, sizeof(r->vcodec));
    line_get_str(line, "acodec", r->acodec, sizeof(r->acodec));
    r->width = (int)line_get_i64(line, "width", 0);
    r->height = (int)line_get_i64(line, "height", 0);
    r->fps = line_get_dbl(line, "fps", 0);
    r->duration_ms = line_get_i64(line, "duration_ms", 0);
    r->packets_v = line_get_i64(line, "packets_v", 0);
    r->packets_a = line_get_i64(line, "packets_a", 0);
    r->video_stream_index = (int)line_get_i64(line, "video_stream_index", -1);
    r->audio_stream_index = (int)line_get_i64(line, "audio_stream_index", -1);
    r->stream_sampled = (int)line_get_i64(line, "stream_sampled", 0);
    r->phash_n = (int)line_get_i64(line, "phash_n", 0);
    if (r->phash_n < 0)
        r->phash_n = 0;
    if (r->phash_n > FP_MAX_SAMPLES)
        r->phash_n = FP_MAX_SAMPLES;
    line_get_hex_array(line, "dhash", r->dhash, FP_MAX_SAMPLES);
    line_get_hex_array(line, "ahash", r->ahash, FP_MAX_SAMPLES);
    r->level = (int)line_get_i64(line, "level", 0);
    r->elapsed_ms = line_get_i64(line, "elapsed_ms", 0);
    line_get_str(line, "error", r->error, sizeof(r->error));
    return 0;
}

static int rewrite_index_locked(void)
{
    char tmp[FP_PATH_MAX + 8];
    FILE *f;
    int i;

    if (!g_index_path[0])
        return 0;               /* 内存模式：只留在进程里，不落盘 */

    snprintf(tmp, sizeof(tmp), "%s.tmp", g_index_path);
    f = fopen(tmp, "w");
    if (!f) {
        av_log(NULL, AV_LOG_ERROR, "fingerprint: 无法写索引 %s: %s\n",
               tmp, strerror(errno));
        return -1;
    }
    for (i = 0; i < g_rec_count; i++) {
        char *line = NULL;
        fp_record_to_json(&g_recs[i], &line);
        if (line) {
            fprintf(f, "%s\n", line);
            free(line);
        }
    }
    fflush(f);
    fclose(f);
    if (rename(tmp, g_index_path) != 0) {
        av_log(NULL, AV_LOG_ERROR, "fingerprint: rename %s 失败: %s\n",
               g_index_path, strerror(errno));
        return -1;
    }
    return 0;
}

int fp_index_init(const char *index_path)
{
    FILE *f;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;

    if (!index_path || !*index_path)
        return -1;

    /* :memory: 表示索引只存在于进程内存，不创建、不写入任何文件 */
    if (!strcmp(index_path, ":memory:")) {
        g_index_path[0] = '\0';
        av_log(NULL, AV_LOG_INFO,
               "fingerprint: 索引仅驻留内存，不落盘（重启即清空）\n");
        return 0;
    }

    snprintf(g_index_path, sizeof(g_index_path), "%s", index_path);

    f = fopen(g_index_path, "r");
    if (!f) {
        /* 不存在就试建一次，确认目录可写；不可写返回 -1 交给调用方回退 */
        f = fopen(g_index_path, "a");
        if (!f) {
            av_log(NULL, AV_LOG_WARNING, "fingerprint: 索引 %s 不可写: %s\n",
                   g_index_path, strerror(errno));
            return -1;
        }
        fclose(f);
        av_log(NULL, AV_LOG_INFO, "fingerprint: 新建索引 %s\n", g_index_path);
        return 0;
    }

    while ((n = getline(&line, &cap, f)) > 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        if (n == 0)
            continue;
        if (g_rec_count == g_rec_cap) {
            int ncap = g_rec_cap ? g_rec_cap * 2 : 256;
            FpRecord *grown = realloc(g_recs, (size_t)ncap * sizeof(*g_recs));
            if (!grown)
                break;
            g_recs = grown;
            g_rec_cap = ncap;
        }
        if (parse_line(line, &g_recs[g_rec_count]) == 0)
            g_rec_count++;
    }
    free(line);
    fclose(f);

    av_log(NULL, AV_LOG_INFO, "fingerprint: 索引已加载 %d 条 (%s)\n",
           g_rec_count, g_index_path);
    return 0;
}

void fp_index_free(void)
{
    pthread_mutex_lock(&g_index_lock);
    free(g_recs);
    g_recs = NULL;
    g_rec_count = 0;
    g_rec_cap = 0;
    pthread_mutex_unlock(&g_index_lock);
}

int fp_index_append(const FpRecord *r)
{
    int idx, rc;

    if (!r || !g_index_path[0])
        return -1;

    pthread_mutex_lock(&g_index_lock);

    idx = fp_index_find_by_path(r->path);
    if (idx >= 0) {
        const FpRecord *old = &g_recs[idx];

        /* 已存在更高级别且文件未变的记录时保留旧的，避免 L1 全库扫描
         * 把之前算好的 L2/L3 结果（unique_key / phash）降级覆盖掉。 */
        if (old->level > r->level && old->size == r->size &&
            old->quick_hash[0] && strcmp(old->quick_hash, r->quick_hash) == 0) {
            pthread_mutex_unlock(&g_index_lock);
            return 0;
        }
        g_recs[idx] = *r;
    } else {
        if (g_rec_count == g_rec_cap) {
            int ncap = g_rec_cap ? g_rec_cap * 2 : 256;
            FpRecord *grown = realloc(g_recs, (size_t)ncap * sizeof(*g_recs));
            if (!grown) {
                pthread_mutex_unlock(&g_index_lock);
                return -1;
            }
            g_recs = grown;
            g_rec_cap = ncap;
        }
        g_recs[g_rec_count++] = *r;
    }

    rc = rewrite_index_locked();
    pthread_mutex_unlock(&g_index_lock);
    return rc;
}
