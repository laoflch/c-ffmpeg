#define _GNU_SOURCE

#include "s3_fetch.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>

#include <libavutil/log.h>

#define S3_MAX_BODY (128 * 1024 * 1024)
#define S3_TIMEOUT_MS 30000

typedef struct {
    bool tls;
    char host[256];
    int port;
    char host_header[300];
    char path[4096]; /* 请求行目标，已做 URI 编码 */
} http_target;

static SSL_CTX *g_ssl_ctx;
static pthread_once_t g_ssl_once = PTHREAD_ONCE_INIT;

static void s3_set_err(char *err, size_t err_size, const char *fmt, ...)
{
    va_list ap;

    if (!err || err_size == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, err_size, fmt, ap);
    va_end(ap);
}

/* ---------------- 加解密 / 编码工具 ---------------- */

static void sha256_hex(const void *data, size_t len, char out[65])
{
    unsigned char md[32];

    SHA256((const unsigned char *)data, len, md);
    for (int i = 0; i < 32; i++)
        snprintf(out + i * 2, 3, "%02x", md[i]);
    out[64] = '\0';
}

static void hmac_sha256(const void *key, size_t key_len,
                        const void *data, size_t data_len, unsigned char out[32])
{
    unsigned int out_len = 32;

    HMAC(EVP_sha256(), key, (int)key_len, (const unsigned char *)data, data_len, out, &out_len);
}

/* RFC3986 百分号编码，keep_slash 为真时保留 '/'（用于对象 key） */
static void uri_encode(const char *src, size_t n, char *dst, size_t dst_size, bool keep_slash)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;

    for (size_t i = 0; i < n && o + 4 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
            (keep_slash && c == '/')) {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0f];
        }
    }
    dst[o] = '\0';
}

/* ---------------- 网络 ---------------- */

static int tcp_connect(const char *host, int port, char *err, size_t err_size)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL, *p;
    char port_str[16];
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port_str, sizeof(port_str), "%d", port);

    int rc = getaddrinfo(host, port_str, &hints, &res);
    if (rc != 0) {
        s3_set_err(err, err_size, "解析 %s 失败: %s", host, gai_strerror(rc));
        return -1;
    }

    for (p = res; p; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
        if (fd < 0)
            continue;

        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) {
            fcntl(fd, F_SETFL, flags);
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT };
            if (poll(&pfd, 1, S3_TIMEOUT_MS) > 0) {
                int so_error = 0;
                socklen_t len = sizeof(so_error);
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len);
                if (so_error == 0) {
                    fcntl(fd, F_SETFL, flags);
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        s3_set_err(err, err_size, "连接 %s:%d 失败", host, port);
        return -1;
    }

    struct timeval tv = { S3_TIMEOUT_MS / 1000, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

/* 依次尝试常见 CA 位置：容器里的 OpenSSL 默认目录可能不存在 */
static void load_ca_bundle(SSL_CTX *ctx)
{
    static const char *files[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/ssl/cert.pem",
        "/etc/pki/tls/certs/ca-bundle.crt",
        NULL
    };
    static const char *dirs[] = {
        "/etc/ssl/certs",
        "/usr/lib/ssl/certs",
        NULL
    };

    for (int i = 0; files[i]; i++) {
        if (access(files[i], R_OK) == 0 &&
            SSL_CTX_load_verify_locations(ctx, files[i], NULL) == 1)
            return;
    }
    for (int i = 0; dirs[i]; i++) {
        if (access(dirs[i], R_OK) == 0 &&
            SSL_CTX_load_verify_locations(ctx, NULL, dirs[i]) == 1)
            return;
    }
    SSL_CTX_set_default_verify_paths(ctx);
}

static void ssl_ctx_init(void)
{
    g_ssl_ctx = SSL_CTX_new(TLS_client_method());
    if (g_ssl_ctx) {
        load_ca_bundle(g_ssl_ctx);
        SSL_CTX_set_min_proto_version(g_ssl_ctx, TLS1_2_VERSION);
    }
}

static int ssl_write_all(SSL *ssl, const char *buf, size_t len)
{
    size_t sent = 0;

    while (sent < len) {
        int n = SSL_write(ssl, buf + sent, (int)(len - sent));
        if (n <= 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* 读满直到对端关闭，返回 malloc 出来的缓冲区（调用方 free） */
static int read_all(SSL *ssl, int fd, char **out, size_t *out_len,
                    char *err, size_t err_size)
{
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);

    if (!buf) {
        s3_set_err(err, err_size, "内存不足");
        return -1;
    }

    for (;;) {
        if (len + 16384 + 1 > cap) {
            if (cap >= S3_MAX_BODY) {
                free(buf);
                s3_set_err(err, err_size, "响应超过 %d 字节上限", S3_MAX_BODY);
                return -1;
            }
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp) {
                free(buf);
                s3_set_err(err, err_size, "内存不足");
                return -1;
            }
            buf = tmp;
        }

        int n;
        if (ssl)
            n = SSL_read(ssl, buf + len, (int)(cap - len - 1));
        else
            n = (int)recv(fd, buf + len, cap - len - 1, 0);

        if (n > 0) {
            len += (size_t)n;
            continue;
        }
        if (ssl && SSL_get_error(ssl, n) == SSL_ERROR_WANT_READ)
            continue;
        break;
    }

    buf[len] = '\0';
    *out = buf;
    *out_len = len;
    return 0;
}

/* 发请求并读完整响应；成功返回 0，body 在 out 中 */
static int http_exchange(const http_target *t, const char *req, size_t req_len,
                         bool insecure, char **out, size_t *out_len,
                         char *err, size_t err_size)
{
    int fd = tcp_connect(t->host, t->port, err, err_size);
    if (fd < 0)
        return -1;

    SSL *ssl = NULL;
    if (t->tls) {
        pthread_once(&g_ssl_once, ssl_ctx_init);
        if (!g_ssl_ctx) {
            close(fd);
            s3_set_err(err, err_size, "初始化 TLS 失败");
            return -1;
        }
        ssl = SSL_new(g_ssl_ctx);
        if (!ssl) {
            close(fd);
            s3_set_err(err, err_size, "创建 TLS 连接失败");
            return -1;
        }
        SSL_set_fd(ssl, fd);
        SSL_set_tlsext_host_name(ssl, t->host);
        SSL_set_verify(ssl, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, NULL);
        if (SSL_connect(ssl) != 1 || (!insecure && SSL_get_verify_result(ssl) != X509_V_OK)) {
            s3_set_err(err, err_size, "TLS 握手失败: %s",
                       ERR_error_string(ERR_get_error(), NULL));
            SSL_free(ssl);
            close(fd);
            return -1;
        }
    }

    int rc = 0;
    if (ssl) {
        rc = ssl_write_all(ssl, req, req_len);
    } else {
        size_t sent = 0;
        while (sent < req_len) {
            ssize_t n = send(fd, req + sent, req_len - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                rc = -1;
                break;
            }
            sent += (size_t)n;
        }
    }

    if (rc == 0)
        rc = read_all(ssl, fd, out, out_len, err, err_size);
    else
        s3_set_err(err, err_size, "发送请求失败");

    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    close(fd);
    return rc;
}

/* ---------------- 响应解析 ---------------- */

static int decode_chunked(char *src, size_t len)
{
    size_t in = 0, out = 0;

    while (in < len) {
        char *end = NULL;
        long chunk = strtol(src + in, &end, 16);
        if (!end || end == src + in || chunk < 0)
            break;
        while (*end == '\r' || *end == '\n')
            end++;
        in = (size_t)(end - src);
        if (chunk == 0)
            break;
        if (in + (size_t)chunk > len)
            chunk = (long)(len - in);
        memmove(src + out, src + in, (size_t)chunk);
        out += (size_t)chunk;
        in += (size_t)chunk;
        while (in < len && (src[in] == '\r' || src[in] == '\n'))
            in++;
    }
    return (int)out;
}

static bool header_has_value(const char *headers, const char *name, const char *value)
{
    size_t name_len = strlen(name);
    const char *p = headers;

    while ((p = strcasestr(p, name)) != NULL) {
        p += name_len;
        if (*p != ':')
            continue;
        p++;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!strncasecmp(p, value, strlen(value)))
            return true;
    }
    return false;
}

static int parse_response(char *resp, size_t len, char **body, size_t *body_len,
                          char *err, size_t err_size)
{
    char *head_end = strstr(resp, "\r\n\r\n");
    if (!head_end) {
        s3_set_err(err, err_size, "响应格式异常（缺少响应头结束符）");
        return -1;
    }
    *head_end = '\0';

    int status = 0;
    if (sscanf(resp, "HTTP/%*d.%*d %d", &status) != 1) {
        s3_set_err(err, err_size, "无法解析响应状态行");
        return -1;
    }
    if (status != 200) {
        s3_set_err(err, err_size, "S3 返回 HTTP %d（%s）", status, resp);
        return -1;
    }

    char *data = head_end + 4;
    size_t data_len = len - (size_t)(data - resp);

    if (header_has_value(resp, "Transfer-Encoding", "chunked"))
        data_len = (size_t)decode_chunked(data, data_len);

    *body = data;
    *body_len = data_len;
    return 0;
}

/* ---------------- URL 解析与签名 ---------------- */

static int parse_endpoint(const char *url, http_target *t, char *err, size_t err_size)
{
    const char *p = strstr(url, "://");
    const char *host, *path;
    size_t host_len;

    if (!p) {
        s3_set_err(err, err_size, "地址缺少协议前缀: %s", url);
        return -1;
    }
    t->tls = !strncasecmp(url, "https://", 8);
    if (!t->tls && strncasecmp(url, "http://", 7)) {
        s3_set_err(err, err_size, "只支持 http/https 地址: %s", url);
        return -1;
    }

    host = p + 3;
    path = strchr(host, '/');
    if (!path)
        path = "/";
    host_len = (size_t)(path - host);

    const char *colon = memchr(host, ':', host_len);
    size_t name_len = colon ? (size_t)(colon - host) : host_len;
    if (name_len == 0 || name_len >= sizeof(t->host)) {
        s3_set_err(err, err_size, "非法主机名: %s", url);
        return -1;
    }
    memcpy(t->host, host, name_len);
    t->host[name_len] = '\0';

    if (colon) {
        t->port = atoi(colon + 1);
    } else {
        t->port = t->tls ? 443 : 80;
    }
    if (t->port <= 0 || t->port > 65535) {
        s3_set_err(err, err_size, "非法端口: %s", url);
        return -1;
    }

    if ((t->tls && t->port == 443) || (!t->tls && t->port == 80))
        snprintf(t->host_header, sizeof(t->host_header), "%s", t->host);
    else
        snprintf(t->host_header, sizeof(t->host_header), "%s:%d", t->host, t->port);

    snprintf(t->path, sizeof(t->path), "%s", path);
    return 0;
}

/* 计算 SigV4 的 Authorization 头，同时把签名用的时间戳写到 amz_date，返回 0 成功 */
static int build_sigv4(const S3Config *cfg, const http_target *t, bool has_token,
                       char *amz_date, size_t amz_size,
                       char *auth, size_t auth_size, char *err, size_t err_size)
{
    static const char empty_hash[] =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    char date[16];
    time_t now = time(NULL);
    struct tm tm_utc;

    if (!cfg->access_key || !cfg->secret_key) {
        s3_set_err(err, err_size, "缺少 S3 凭证（--s3-access-key/--s3-secret-key）");
        return -1;
    }
    gmtime_r(&now, &tm_utc);
    strftime(amz_date, amz_size, "%Y%m%dT%H%M%SZ", &tm_utc);
    strftime(date, sizeof(date), "%Y%m%d", &tm_utc);

    const char *signed_headers = has_token
        ? "host;x-amz-content-sha256;x-amz-date;x-amz-security-token"
        : "host;x-amz-content-sha256;x-amz-date";

    char canonical[8192];
    int n = snprintf(canonical, sizeof(canonical),
                     "GET\n%s\n\n"
                     "host:%s\n"
                     "x-amz-content-sha256:%s\n"
                     "x-amz-date:%s\n"
                     "%s%s%s"
                     "\n%s\n%s",
                     t->path, t->host_header, empty_hash, amz_date,
                     has_token ? "x-amz-security-token:" : "",
                     has_token ? cfg->session_token : "",
                     has_token ? "\n" : "",
                     signed_headers, empty_hash);
    if (n < 0 || (size_t)n >= sizeof(canonical)) {
        s3_set_err(err, err_size, "签名请求过长");
        return -1;
    }

    char canonical_hash[65];
    sha256_hex(canonical, (size_t)n, canonical_hash);

    char scope[256], sts[512];
    snprintf(scope, sizeof(scope), "%s/%s/s3/aws4_request", date, cfg->region);
    n = snprintf(sts, sizeof(sts), "AWS4-HMAC-SHA256\n%s\n%s\n%s",
                 amz_date, scope, canonical_hash);
    if (n < 0 || (size_t)n >= sizeof(sts)) {
        s3_set_err(err, err_size, "待签字符串过长");
        return -1;
    }

    char key_seed[512];
    snprintf(key_seed, sizeof(key_seed), "AWS4%s", cfg->secret_key);
    unsigned char k1[32], k2[32], k3[32], k4[32], sig[32];
    hmac_sha256(key_seed, strlen(key_seed), date, strlen(date), k1);
    hmac_sha256(k1, 32, cfg->region, strlen(cfg->region), k2);
    hmac_sha256(k2, 32, "s3", 2, k3);
    hmac_sha256(k3, 32, "aws4_request", 12, k4);
    hmac_sha256(k4, 32, sts, (size_t)n, sig);

    char sig_hex[65];
    for (int i = 0; i < 32; i++)
        snprintf(sig_hex + i * 2, 3, "%02x", sig[i]);
    sig_hex[64] = '\0';

    snprintf(auth, auth_size,
             "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
             cfg->access_key, scope, signed_headers, sig_hex);
    return 0;
}

/* ---------------- 临时文件 ---------------- */

static void guess_ext(const char *src, const char *default_ext,
                      char *ext, size_t ext_size)
{
    const char *slash = strrchr(src, '/');
    const char *dot = strrchr(src, '.');

    snprintf(ext, ext_size, "%s", default_ext);
    if (!dot || (slash && dot < slash))
        return;

    size_t len = strlen(dot + 1);
    if (len == 0 || len > 6)
        return;
    for (size_t i = 0; i < len; i++) {
        if (!isalnum((unsigned char)dot[1 + i]))
            return;
    }
    snprintf(ext, ext_size, ".%s", dot + 1);
}

static int write_temp_file(const char *source, const char *default_ext,
                           const char *data, size_t len,
                           char *out, size_t out_size, char *err, size_t err_size)
{
    static unsigned int seq;
    char ext[16];

    guess_ext(source, default_ext, ext, sizeof(ext));

    for (int attempt = 0; attempt < 20; attempt++) {
        unsigned int id = __sync_add_and_fetch(&seq, 1);
        snprintf(out, out_size, "/tmp/ps_s3_%d_%u%s", (int)getpid(), id, ext);

        int fd = open(out, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            s3_set_err(err, err_size, "创建临时文件失败: %s", strerror(errno));
            return -1;
        }

        size_t written = 0;
        while (written < len) {
            ssize_t n = write(fd, data + written, len - written);
            if (n <= 0) {
                s3_set_err(err, err_size, "写入临时文件失败: %s", strerror(errno));
                close(fd);
                unlink(out);
                return -1;
            }
            written += (size_t)n;
        }
        close(fd);
        return 0;
    }

    s3_set_err(err, err_size, "无法创建临时文件");
    return -1;
}

/* ---------------- 对外接口 ---------------- */

static bool is_remote(const char *url)
{
    return !strncmp(url, "s3://", 5) ||
           !strncmp(url, "http://", 7) ||
           !strncmp(url, "https://", 8);
}

int s3_fetch_to_temp(const S3Config *cfg, const char *url, const char *default_ext,
                     char *out, size_t out_size, char *err, size_t err_size)
{
    http_target t;
    char *resp = NULL;
    size_t resp_len = 0;
    char req[8192];
    int rc;

    if (!url || !*url || !is_remote(url))
        return 0;

    memset(&t, 0, sizeof(t));

    if (!strncmp(url, "s3://", 5)) {
        const char *bucket = url + 5;
        const char *key = strchr(bucket, '/');
        size_t bucket_len = key ? (size_t)(key - bucket) : strlen(bucket);

        if (bucket_len == 0 || bucket_len > 128) {
            s3_set_err(err, err_size, "非法的 s3 地址: %s", url);
            return -1;
        }
        if (!key || key[1] == '\0') {
            s3_set_err(err, err_size, "s3 地址缺少对象 key: %s", url);
            return -1;
        }
        key++;

        if (!cfg || !cfg->access_key || !cfg->secret_key) {
            s3_set_err(err, err_size, "使用 s3:// 地址需要配置 S3 凭证");
            return -1;
        }
        if (!cfg->region || !*cfg->region) {
            s3_set_err(err, err_size, "使用 s3:// 地址需要配置 S3 区域");
            return -1;
        }

        char enc_bucket[512], enc_key[4096];
        uri_encode(bucket, bucket_len, enc_bucket, sizeof(enc_bucket), true);
        uri_encode(key, strlen(key), enc_key, sizeof(enc_key), true);

        if (cfg->endpoint && *cfg->endpoint) {
            /* MinIO 等自建服务：path-style，/bucket/key */
            if (parse_endpoint(cfg->endpoint, &t, err, err_size) < 0)
                return -1;
            snprintf(t.path, sizeof(t.path), "/%s/%s", enc_bucket, enc_key);
        } else {
            /* AWS：virtual-host style，bucket.s3.region.amazonaws.com */
            t.tls = true;
            if (!strcmp(cfg->region, "us-east-1"))
                snprintf(t.host, sizeof(t.host), "%s.s3.amazonaws.com", enc_bucket);
            else
                snprintf(t.host, sizeof(t.host), "%s.s3.%s.amazonaws.com",
                         enc_bucket, cfg->region);
            snprintf(t.host_header, sizeof(t.host_header), "%s", t.host);
            t.port = 443;
            snprintf(t.path, sizeof(t.path), "/%s", enc_key);
        }

        char auth[1024], amz_date[32];
        bool has_token = cfg->session_token && *cfg->session_token;
        if (build_sigv4(cfg, &t, has_token, amz_date, sizeof(amz_date),
                        auth, sizeof(auth), err, err_size) < 0)
            return -1;

        int n = snprintf(req, sizeof(req),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s\r\n"
                         "User-Agent: c-ffmpeg-s3/1.0\r\n"
                         "Accept: */*\r\n"
                         "Connection: close\r\n"
                         "x-amz-content-sha256: e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\r\n"
                         "x-amz-date: %s\r\n"
                         "%s%s%s"
                         "Authorization: %s\r\n"
                         "\r\n",
                         t.path, t.host_header, amz_date,
                         has_token ? "x-amz-security-token: " : "",
                         has_token ? cfg->session_token : "",
                         has_token ? "\r\n" : "",
                         auth);
        if (n < 0 || (size_t)n >= sizeof(req)) {
            s3_set_err(err, err_size, "请求头过长");
            return -1;
        }
    } else {
        if (parse_endpoint(url, &t, err, err_size) < 0)
            return -1;

        int n = snprintf(req, sizeof(req),
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s\r\n"
                         "User-Agent: c-ffmpeg-s3/1.0\r\n"
                         "Accept: */*\r\n"
                         "Connection: close\r\n"
                         "\r\n",
                         t.path, t.host_header);
        if (n < 0 || (size_t)n >= sizeof(req)) {
            s3_set_err(err, err_size, "请求头过长");
            return -1;
        }
    }

    rc = http_exchange(&t, req, strlen(req), cfg ? cfg->insecure : false,
                       &resp, &resp_len, err, err_size);
    if (rc < 0)
        return -1;

    char *body = NULL;
    size_t body_len = 0;
    rc = parse_response(resp, resp_len, &body, &body_len, err, err_size);
    if (rc == 0 && body_len == 0) {
        s3_set_err(err, err_size, "下载内容为空: %s", url);
        rc = -1;
    }
    if (rc == 0)
        rc = write_temp_file(url, default_ext, body, body_len, out, out_size, err, err_size);

    free(resp);
    if (rc < 0)
        return -1;

    av_log(NULL, AV_LOG_INFO, "已下载 %s -> %s（%zu 字节）", url, out, body_len);
    return 1;
}
