#ifndef S3_FETCH_H
#define S3_FETCH_H

#include <stdbool.h>
#include <stddef.h>

/*
 * S3 / HTTP 远程资源下载。
 *
 * 支持两种地址：
 *   s3://bucket/key          按 AWS SigV4 签名下载（需要 access/secret key）
 *   http(s)://host/path      直接 GET（适用于预签名 URL 或公网可读对象）
 *
 * 下载结果写到 /tmp 下的临时文件，调用方用完负责 unlink。
 */

typedef struct {
    const char *endpoint;      /* 自建 S3/MinIO 地址，如 http://127.0.0.1:9000；NULL 表示 AWS S3 */
    const char *region;        /* 区域，默认 us-east-1 */
    const char *access_key;    /* 访问密钥 ID */
    const char *secret_key;    /* 访问密钥 Secret */
    const char *session_token; /* 临时凭证 token，可为 NULL */
    bool insecure;             /* true 时跳过 HTTPS 证书校验 */
} S3Config;

/*
 * 下载远程资源到临时文件。
 *
 * 返回值：
 *   1  下载成功，out 中是临时文件绝对路径（调用方负责 unlink）
 *   0  url 不是远程地址（普通本地路径），调用方直接使用原路径
 *  -1  下载失败，err 中是错误原因
 */
int s3_fetch_to_temp(const S3Config *cfg, const char *url, const char *default_ext,
                     char *out, size_t out_size, char *err, size_t err_size);

#endif
