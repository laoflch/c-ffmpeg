/*
 * fingerprint：媒体指纹与唯一标识。
 *
 * 三层指纹，全部流式读取，不落地中转：
 *   L1  文件级   size + 首 4MB + 尾 4MB 的 sha256      —— 判定"同一个拷贝"
 *   L2  码流级  视频流/音频流逐包 sha256（不解码）      —— 判定"同一路码流"，抗改名/换容器
 *   L3  画面级  20 个时间点抽样解码，dHash + aHash      —— 判定"同一部片子"，抗压制/转码
 *
 * 索引以 JSON Lines 落盘，进程启动时全量加载到内存，查询在内存完成。
 */
#ifndef AVLAOFLCH_FINGERPRINT_H
#define AVLAOFLCH_FINGERPRINT_H

#include <stdbool.h>
#include <stdint.h>

#define FP_MAX_SAMPLES   20      /* L3 抽样点数 */
#define FP_HASH_HEX      65      /* sha256 hex + NUL */
#define FP_PATH_MAX      1024
#define FP_ERR_MAX       256
#define FP_QUICK_CHUNK   (4 * 1024 * 1024)
#define FP_VISUAL_HAMMING    12   /* 单点 dHash/aHash 汉明距离阈值 */
#define FP_VISUAL_RATIO_PCT  70   /* 相似采样点占比达到该值判为同片 */

/* 指纹层级 */
enum {
    FP_LEVEL_QUICK = 1,   /* L1 */
    FP_LEVEL_STREAM = 2,  /* L1 + L2 */
    FP_LEVEL_VISUAL = 3,  /* L1 + L2 + L3 */
};

typedef struct {
    char path[FP_PATH_MAX];
    int64_t size;
    int64_t mtime;

    /* L1 */
    char quick_hash[FP_HASH_HEX];

    /* L2 */
    char video_hash[FP_HASH_HEX];
    char audio_hash[FP_HASH_HEX];
    char unique_key[FP_HASH_HEX];      /* sha256(video_hash|audio_hash) */
    char vcodec[24];
    char acodec[24];
    int width;
    int height;
    double fps;
    int64_t duration_ms;
    int64_t packets_v;
    int64_t packets_a;
    int video_stream_index;
    int audio_stream_index;
    int stream_sampled;                /* L2 是否为分段采样（1）而非全量逐包（0） */

    /* L3 */
    int phash_n;
    uint64_t dhash[FP_MAX_SAMPLES];
    uint64_t ahash[FP_MAX_SAMPLES];

    /* 元信息 */
    int level;                 /* 实际完成的最高层级 */
    int64_t elapsed_ms;
    char error[FP_ERR_MAX];
} FpRecord;

typedef void (*FpProgressCb)(int64_t processed, int64_t total, void *ud);

/* 计算单条指纹。level 取 FP_LEVEL_*。cancel 可为 NULL。
 * 返回 0 成功（out->error 为空），-1 失败（out->error 有原因）。 */
int fp_compute(const char *input, int level, FpRecord *out,
               volatile bool *cancel, FpProgressCb cb, void *ud);

/* L2 采样参数：每个采样段时长（毫秒，0 表示全量逐包）与段数。
 * 输入多为 http 源时，全量逐包等于把整片传输一遍，默认改为分段采样。 */
void fp_set_stream_sample(int64_t sample_ms, int segs);

/* 记录序列化为单行 JSON（不含换行） */
void fp_record_to_json(const FpRecord *r, char **out);

/* ---------------- 索引 ---------------- */

int  fp_index_init(const char *index_path);
void fp_index_free(void);
int  fp_index_append(const FpRecord *r);          /* 覆盖同路径旧记录并落盘 */
int  fp_index_count(void);
const FpRecord *fp_index_get(int i);
int  fp_index_find_by_path(const char *path);      /* 返回下标，-1 未命中 */
void fp_index_lock(void);
void fp_index_unlock(void);

/* 相似度工具 */
int fp_hamming64(uint64_t a, uint64_t b);
int fp_visual_match(const FpRecord *a, const FpRecord *b);  /* 1 同片, 0 不同 */

#endif /* AVLAOFLCH_FINGERPRINT_H */
