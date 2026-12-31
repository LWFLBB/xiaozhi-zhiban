/**
 * @file platform_power.c
 * @brief 平台电源/音效封装实现（白名单隔离层，见 platform_power.h）
 */
#include "platform_power.h"
#include <stdint.h>
#include "plog.h"
#include "reverse/applib_api.h" /* broadcast_msg */

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netdb.h>
#include <arpa/inet.h>

#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

/* ---- libmsg_server_api: sound_tts_play(id) ------------------------------- */

typedef int (*snd_tts_fn_t)(int id);

static snd_tts_fn_t load_sound_tts_play(void)
{
    static snd_tts_fn_t fn;
    static int resolved;

    if (!resolved)
    {
        resolved = 1;
        void *h = dlopen("libmsg_server_api.so", RTLD_NOW | RTLD_LAZY);
        if (h)
        {
            fn = (snd_tts_fn_t)dlsym(h, "sound_tts_play");
        }
        if (!fn)
            PLOG_W("PW", "sound_tts_play 不可用: %s", h ? dlerror() : "dlopen failed");
    }
    return fn;
}

void platform_tts_play(int id)
{
    if (id < 0)
        return;

    snd_tts_fn_t fn = load_sound_tts_play();
    if (fn)
    {
        /* 返回值语义未逆向确认, 但必须记录: 占位音是触限回退的最后
         * 一道提示, 静默失败只能靠听感发现(2026-10-09 23:42 事故) */
        int ret = fn(id);
        PLOG_I("PW", "tts_play(%d) -> %d", id, ret);
    }
}

/* ---- libmusic_player_api: 本地音频文件播放 (原生 music_player 服务) ----
 * ABI 依据 M2 §5.1/§11.5 + alarm_play.so 调用序列印证:
 *   mp_open() 无参返回 handle (内部 start_service("music_player")+RPC 1000)
 *   mp_set_file(handle, url) / mp_play / mp_stop / mp_close(handle)
 *   mp_get_cur_time / mp_get_total_time 返回值即秒
 * 红线: 只经库函数调用, 绝不发裸 RPC(1001 close 裸发曾致服务死亡→整机重启) */

typedef void *(*mp_open_fn)(void);
typedef int (*mp_handle_fn)(void *);
typedef int (*mp_set_file_fn)(void *, const char *);
typedef int (*mp_time_fn)(void *);
typedef int (*mp_seek_fn)(void *, int);

/* 提示音播放中标志: 起播成功置位, 播完线程清零, use_limit 据此
 * 在播放期+播后冷却窗内静默拦截唤醒(提示音人声被 ASR 误判自我触发) */
static volatile int g_media_playing = 0;

int platform_media_is_playing(void)
{
    return g_media_playing;
}

/* music_player 符号缓存: 进程内首次播放时解析一次, 后续复用 */
static void *s_mp_lib;
static mp_open_fn s_f_open;
static mp_set_file_fn s_f_set;
static mp_handle_fn s_f_play, s_f_stop, s_f_close;
static mp_handle_fn s_f_pause, s_f_resume;
static mp_time_fn s_f_cur, s_f_total;
static mp_seek_fn s_f_seek;

static int mp_api_resolve(void)
{
    if (s_f_open)
        return 0;
    s_mp_lib = dlopen("libmusic_player_api.so", RTLD_NOW);
    if (!s_mp_lib)
    {
        PLOG_W("PW", "libmusic_player_api 加载失败: %s", dlerror());
        return -1;
    }
    s_f_open = (mp_open_fn)dlsym(s_mp_lib, "mp_open");
    s_f_set = (mp_set_file_fn)dlsym(s_mp_lib, "mp_set_file");
    s_f_play = (mp_handle_fn)dlsym(s_mp_lib, "mp_play");
    s_f_stop = (mp_handle_fn)dlsym(s_mp_lib, "mp_stop");
    s_f_close = (mp_handle_fn)dlsym(s_mp_lib, "mp_close");
    s_f_pause = (mp_handle_fn)dlsym(s_mp_lib, "mp_pause");
    s_f_resume = (mp_handle_fn)dlsym(s_mp_lib, "mp_resume");
    s_f_cur = (mp_time_fn)dlsym(s_mp_lib, "mp_get_cur_time");
    s_f_total = (mp_time_fn)dlsym(s_mp_lib, "mp_get_total_time");
    s_f_seek = (mp_seek_fn)dlsym(s_mp_lib, "mp_seek");
    /* mp_get_total_time 已不用: 该值对 16kHz 单声道 mp3 偏短(4.0s 报 3.5s),
     * 详见 media_play_thread 停滞检测注释 */
    if (!s_f_open || !s_f_set || !s_f_play || !s_f_stop || !s_f_close)
    {
        PLOG_W("PW", "music_player API 符号缺失");
        s_f_open = NULL;
        return -1;
    }
    return 0;
}

typedef struct
{
    void *mp;    /* music_player handle */
    char *path;  /* 仅播完日志用 */
} mp_play_ctx_t;

static void *media_play_thread(void *arg)
{
    mp_play_ctx_t *ctx = (mp_play_ctx_t *)arg;
    /* 轮询播完(纯停滞检测, 30s 超时兜底):
     * 不用 cur>=total 判定——music_player 对 16kHz 单声道 mp3 报的
     * total 偏短(实测 4.0s 文件报 ~3.5s), 到 total 即 stop 会截掉
     * 末尾 ~0.5s, 末字戛然而止(2026-08-31 实测事故). 改等播放位置
     * 真正停滞(播完引擎归位): cur 连续 3 轮(1.5s)不变视为播完.
     * 启动期(cur 尚为 0)不许停滞退出, 防未播先停 */
    int prev_cur = -1;
    int stagnant = 0;
    for (int i = 0; i < 60; i++)
    {
        usleep(500 * 1000);
        if (!s_f_cur)
            continue;
        int cur = s_f_cur(ctx->mp);
        stagnant = (cur == prev_cur) ? stagnant + 1 : 0;
        prev_cur = cur;
        if (stagnant >= 3 && (cur > 0 || i >= 6))
            break;
    }
    s_f_stop(ctx->mp);
    s_f_close(ctx->mp); /* 内含 stop_service, music_player 进程随之退出 */
    g_media_playing = 0;
    PLOG_I("PW", "提示音播完: %s", ctx->path);
    free(ctx->path);
    free(ctx);
    return NULL;
}

int platform_media_play_file(const char *path)
{
    if (!path || access(path, R_OK) != 0)
        return -1;
    if (mp_api_resolve() != 0)
        return -1;

    /* 同步起播: 返回 0 = 确已出声。此前整个流程跑在 detached 线程里,
     * dlopen/mp_open/set_file/play 任一失败都只在线程内打 WARN 就退出,
     * 调用方照样拿到 0 且不再回退占位音——应播提示音的场合全静默
     * (2026-10-09 事故形态)。可失败步骤必须放调用线程 */
    void *mp = s_f_open();
    if (!mp)
    {
        PLOG_W("PW", "mp_open 失败: %s", path);
        return -1;
    }
    /* music_player URL 校验要求 file:// 前缀(M2 §5.3: check_url 家族) */
    char url[1100];
    snprintf(url, sizeof(url), "file://%s", path);
    /* 返回值语义(反汇编 0xa70): set_file 成功返回 strlen(url)(>0), 失败 -1;
     * play/stop 失败返回负数 */
    if (s_f_set(mp, url) < 0 || s_f_play(mp) < 0)
    {
        PLOG_W("PW", "mp_set_file/mp_play 失败: %s", path);
        s_f_close(mp);
        return -1;
    }
    PLOG_I("PW", "播放提示音: %s", path);
    g_media_playing = 1;

    mp_play_ctx_t *ctx = (mp_play_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx)
        goto fail_stop;
    ctx->mp = mp;
    ctx->path = strdup(path);
    if (!ctx->path)
    {
        free(ctx);
        goto fail_stop;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 32 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, media_play_thread, ctx) != 0)
    {
        pthread_attr_destroy(&attr);
        free(ctx->path);
        free(ctx);
        goto fail_stop;
    }
    pthread_attr_destroy(&attr);
    return 0;

fail_stop:
    s_f_stop(mp);
    s_f_close(mp);
    g_media_playing = 0;
    return -1;
}

/* ---- 设备端原生音乐点播 (原生 HTTP/HTTPS 多源聚合 + libmusic_player_api) ---- */
static volatile int g_music_playing = 0;
static volatile int g_music_stop_req = 0;
static volatile uint32_t g_music_gen = 0;
static pthread_mutex_t g_mp_mutex = PTHREAD_MUTEX_INITIALIZER;

static volatile int g_local_paused = 0;
static volatile int g_local_play_mode = 0; /* 0=order, 1=single, 2=random */
static volatile int g_local_pause_req = 0;
static volatile int g_local_resume_req = 0;
static volatile int g_local_cur_ms = 0;
static volatile int g_local_total_ms = 0;
static char g_local_cur_path[384] = {0};

static void local_music_write_status(int playing)
{
    char esc[768];
    size_t j = 0;
    for (size_t i = 0; g_local_cur_path[i] && j + 2 < sizeof(esc); i++) {
        char c = g_local_cur_path[i];
        if (c == '"' || c == '\\') esc[j++] = '\\';
        esc[j++] = c;
    }
    esc[j] = '\0';

    FILE *f = fopen("/tmp/local_music_status.json.tmp", "w");
    if (!f) return;
    fprintf(f, "{\"playing\":%s,\"paused\":%s,\"mode\":%d,\"cur_ms\":%d,\"total_ms\":%d,\"path\":\"%s\"}\n",
            playing ? "true" : "false",
            g_local_paused ? "true" : "false",
            (int)g_local_play_mode,
            (int)g_local_cur_ms,
            (int)g_local_total_ms,
            esc);
    fclose(f);
    rename("/tmp/local_music_status.json.tmp", "/tmp/local_music_status.json");
}

int platform_music_is_playing(void)
{
    return g_music_playing;
}

void platform_music_stop(void)
{
    g_music_stop_req = 1;
    g_local_paused = 0;
    g_local_pause_req = 0;
    g_local_resume_req = 0;
    g_local_cur_ms = 0;
    g_music_gen++;
    local_music_write_status(0);
}

void platform_music_set_mode(int mode)
{
    if (mode < 0 || mode > 2) mode = 0;
    g_local_play_mode = mode;
    local_music_write_status(g_music_playing);
}

static void *alarm_ring_thread(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    g_music_playing = 1;
    FILE *af = fopen("/tmp/alarm_active", "w");
    if (af) { fputs("1", af); fclose(af); }

    char custom_ring[160] = {0};
    FILE *rf = fopen("/tmp/alarm_ring_file", "r");
    if (rf) {
        if (fgets(custom_ring, sizeof(custom_ring), rf)) {
            char *nl = strpbrk(custom_ring, "\r\n");
            if (nl) *nl = '\0';
        }
        fclose(rf);
        unlink("/tmp/alarm_ring_file");
    }
    if (!custom_ring[0]) {
        FILE *cf = fopen("/var/upgrade/alarm_ring.conf", "r");
        if (cf) {
            if (fgets(custom_ring, sizeof(custom_ring), cf)) {
                char *nl = strpbrk(custom_ring, "\r\n");
                if (nl) *nl = '\0';
            }
            fclose(cf);
        }
    }
    const char *ring_path = (custom_ring[0] && access(custom_ring, R_OK) == 0)
                                ? custom_ring
                                : ((access("/mnt/udisk/alarm_ring.mp3", R_OK) == 0)
                                       ? "/mnt/udisk/alarm_ring.mp3"
                                       : ((access("/var/upgrade/alarm_ring.mp3", R_OK) == 0)
                                              ? "/var/upgrade/alarm_ring.mp3"
                                              : "/usr/local/resource/swf/alarm/alarm_tts.mp3"));
    if (mp_api_resolve() == 0 && access(ring_path, R_OK) == 0)
    {
        pthread_mutex_lock(&g_mp_mutex);
        if (!g_music_stop_req && gen == g_music_gen)
        {
            char furl[192];
            snprintf(furl, sizeof(furl), "file://%s", ring_path);
            void *mp = s_f_open();
            if (mp)
            {
                if (s_f_set(mp, furl) >= 0 && s_f_play(mp) >= 0)
                {
                    PLOG_I("ALARM", "闹钟完整播放: %s", ring_path);
                    int prev_cur = -1, stagnant = 0;
                    /* 完整播放整首歌（最长支持 6 分钟 = 1440 * 250ms），可随时手动打断 */
                    for (int i = 0; i < 1440 && !g_music_stop_req && gen == g_music_gen; i++)
                    {
                        usleep(250 * 1000);
                        if (g_music_stop_req || gen != g_music_gen)
                            break;
                        if (!s_f_cur)
                            continue;
                        int cur = s_f_cur(mp);
                        stagnant = (cur == prev_cur) ? stagnant + 1 : 0;
                        prev_cur = cur;
                        if (stagnant >= 8 && (cur > 0 || i >= 20))
                            break;
                    }
                    s_f_stop(mp);
                }
                s_f_close(mp);
            }
        }
        pthread_mutex_unlock(&g_mp_mutex);
    }
    if (gen == g_music_gen)
    {
        unlink("/tmp/alarm_active");
        g_music_playing = 0;
    }
    PLOG_I("ALARM", "闹钟播放结束并自动关闭");
    return NULL;
}

int platform_alarm_start(void)
{
    platform_music_stop();
    platform_radio_stop();
    g_music_stop_req = 0;
    uint32_t gen = ++g_music_gen;
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 48 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, alarm_ring_thread, (void *)(uintptr_t)gen) != 0)
    {
        pthread_attr_destroy(&attr);
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

void platform_alarm_stop(void)
{
    platform_music_stop();
    platform_radio_stop();
}

static void url_encode_utf8(const char *src, char *dst, size_t dst_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 4 < dst_sz; i++)
    {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
        {
            dst[j++] = (char)c;
        }
        else
        {
            dst[j++] = '%';
            dst[j++] = hex[(c >> 4) & 0xF];
            dst[j++] = hex[c & 0xF];
        }
    }
    dst[j] = '\0';
}

/* ---- 轻量级原生 HTTP/HTTPS (mbedTLS) 客户端，支持 301/302 重定向与 chunked ---- */
typedef struct
{
    int is_https;
    int sock;
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
} mhttp_conn_t;

static int mhttp_parse_url(const char *url, int *is_https, char *host, size_t host_sz,
                           char *port, size_t port_sz, char *path, size_t path_sz)
{
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0)
    {
        *is_https = 1;
        p += 8;
        snprintf(port, port_sz, "443");
    }
    else if (strncmp(p, "http://", 7) == 0)
    {
        *is_https = 0;
        p += 7;
        snprintf(port, port_sz, "80");
    }
    else
    {
        return -1;
    }

    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    const char *colon = NULL;
    for (const char *c = p; c < host_end; c++)
    {
        if (*c == ':')
        {
            colon = c;
            break;
        }
    }
    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(host_end - p);
    if (hlen == 0 || hlen >= host_sz)
        return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    if (colon)
    {
        size_t plen = (size_t)(host_end - (colon + 1));
        if (plen == 0 || plen >= port_sz)
            return -1;
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    }

    if (slash)
        snprintf(path, path_sz, "%s", slash);
    else
        snprintf(path, path_sz, "/");
    return 0;
}

static int mhttp_connect(mhttp_conn_t *c, int is_https, const char *host, const char *port, int timeout_sec)
{
    memset(c, 0, sizeof(*c));
    c->is_https = is_https;
    c->sock = -1;

    struct addrinfo hints, *res = NULL, *rp = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res)
        return -1;

    int fd = -1;
    for (rp = res; rp; rp = rp->ai_next)
    {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0)
            continue;
        struct timeval tv;
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0)
        return -1;

    c->sock = fd;
    if (!is_https)
        return 0;

    mbedtls_net_init(&c->net);
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_entropy_init(&c->entropy);
    mbedtls_ctr_drbg_init(&c->ctr_drbg);

    c->net.fd = fd;
    const char *pers = "zb_music";
    if (mbedtls_ctr_drbg_seed(&c->ctr_drbg, mbedtls_entropy_func, &c->entropy,
                              (const unsigned char *)pers, strlen(pers)) != 0 ||
        mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT) != 0)
    {
        goto tls_fail;
    }
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->ctr_drbg);
    if (mbedtls_ssl_setup(&c->ssl, &c->conf) != 0)
        goto tls_fail;
    mbedtls_ssl_set_hostname(&c->ssl, host);
    mbedtls_ssl_set_bio(&c->ssl, &c->net, mbedtls_net_send, mbedtls_net_recv, NULL);

    int ret;
    while ((ret = mbedtls_ssl_handshake(&c->ssl)) != 0)
    {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
            goto tls_fail;
    }
    return 0;

tls_fail:
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    mbedtls_ctr_drbg_free(&c->ctr_drbg);
    mbedtls_entropy_free(&c->entropy);
    close(fd);
    c->sock = -1;
    return -1;
}

static void mhttp_close(mhttp_conn_t *c)
{
    if (!c)
        return;
    if (c->is_https)
    {
        if (c->sock >= 0)
            mbedtls_ssl_close_notify(&c->ssl);
        mbedtls_ssl_free(&c->ssl);
        mbedtls_ssl_config_free(&c->conf);
        mbedtls_ctr_drbg_free(&c->ctr_drbg);
        mbedtls_entropy_free(&c->entropy);
    }
    if (c->sock >= 0)
    {
        close(c->sock);
        c->sock = -1;
    }
}

static int mhttp_write_all(mhttp_conn_t *c, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        int n;
        if (c->is_https)
            n = mbedtls_ssl_write(&c->ssl, (const unsigned char *)buf + sent, len - sent);
        else
            n = (int)send(c->sock, buf + sent, len - sent, 0);
        if (n <= 0)
        {
            if (c->is_https && (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE))
                continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int mhttp_read_some(mhttp_conn_t *c, char *buf, size_t len)
{
    for (;;)
    {
        int n;
        if (c->is_https)
            n = mbedtls_ssl_read(&c->ssl, (unsigned char *)buf, len);
        else
            n = (int)recv(c->sock, buf, len, 0);
        if (c->is_https && (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE))
            continue;
        if (c->is_https && n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            return 0;
        return n;
    }
}

static char *find_crlf(char *buf, size_t len)
{
    for (size_t i = 0; i + 1 < len; i++)
    {
        if (buf[i] == '\r' && buf[i + 1] == '\n')
            return buf + i;
    }
    return NULL;
}

static int ci_starts_with(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

typedef struct
{
    int (*write_fn)(void *ud, const char *data, size_t len);
    void *ud;
    int check_abort;
    uint32_t gen;
    size_t total_written;
    const char *user_agent;
    size_t max_bytes;
} mhttp_sink_t;

static int mhttp_fetch_internal(const char *start_url, mhttp_sink_t *sink, int timeout_sec)
{
    char cur_url[1024];
    snprintf(cur_url, sizeof(cur_url), "%s", start_url);

    for (int hop = 0; hop < 5; hop++)
    {
        int is_https = 0;
        char host[192], port[16], path[768];
        if (mhttp_parse_url(cur_url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path)) != 0)
            return -1;

        mhttp_conn_t *conn = (mhttp_conn_t *)calloc(1, sizeof(mhttp_conn_t));
        if (!conn)
            return -1;
        if (mhttp_connect(conn, is_https, host, port, timeout_sec) != 0)
        {
            free(conn);
            return -1;
        }

        const char *ua = (sink->user_agent && sink->user_agent[0])
                             ? sink->user_agent
                             : "Mozilla/5.0 (Linux; Android 10) AppleWebKit/537.36";
        char req[1280];
        int rlen = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: %s\r\n"
                            "Accept: */*\r\n"
                            "Connection: close\r\n\r\n",
                            path, host, ua);
        if (rlen <= 0 || mhttp_write_all(conn, req, (size_t)rlen) != 0)
        {
            mhttp_close(conn);
            free(conn);
            return -1;
        }

        /* 读取响应头 */
        char hdr[4096];
        size_t hlen = 0;
        char *hdr_end = NULL;
        while (hlen + 1 < sizeof(hdr))
        {
            int n = mhttp_read_some(conn, hdr + hlen, sizeof(hdr) - 1 - hlen);
            if (n <= 0)
                break;
            hlen += (size_t)n;
            hdr[hlen] = '\0';
            hdr_end = strstr(hdr, "\r\n\r\n");
            if (hdr_end)
                break;
        }
        if (!hdr_end)
        {
            mhttp_close(conn);
            free(conn);
            return -1;
        }

        int status = 0;
        const char *sp = strchr(hdr, ' ');
        if (sp)
            status = atoi(sp + 1);

        int is_chunked = 0;
        long long content_length = -1;
        char location[1024] = {0};
        const char *line = hdr;
        while (line < hdr_end)
        {
            const char *eol = strstr(line, "\r\n");
            if (!eol || eol > hdr_end)
                eol = hdr_end;
            if (ci_starts_with(line, "Transfer-Encoding:"))
            {
                const char *v = line + 18;
                while (v < eol && (*v == ' ' || *v == '\t'))
                    v++;
                if (ci_starts_with(v, "chunked"))
                    is_chunked = 1;
            }
            else if (ci_starts_with(line, "Content-Length:"))
            {
                const char *v = line + 15;
                while (v < eol && (*v == ' ' || *v == '\t'))
                    v++;
                if (v < eol && isdigit((unsigned char)*v))
                    content_length = strtoll(v, NULL, 10);
            }
            else if (ci_starts_with(line, "Location:"))
            {
                const char *v = line + 9;
                while (v < eol && (*v == ' ' || *v == '\t'))
                    v++;
                size_t l = (size_t)(eol - v);
                if (l > 0 && l < sizeof(location))
                {
                    memcpy(location, v, l);
                    location[l] = '\0';
                }
            }
            line = eol + 2;
        }

        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && location[0])
        {
            mhttp_close(conn);
            free(conn);
            if (strncmp(location, "http://", 7) == 0 || strncmp(location, "https://", 8) == 0)
                snprintf(cur_url, sizeof(cur_url), "%s", location);
            else if (location[0] == '/')
                snprintf(cur_url, sizeof(cur_url), "%s://%s%s", is_https ? "https" : "http", host, location);
            else
                return -1;
            continue;
        }

        if (status < 200 || status >= 300)
        {
            mhttp_close(conn);
            free(conn);
            return -1;
        }

        /* 读取正文（支持普通流与 chunked） */
        char *body_start = hdr_end + 4;
        size_t rem_len = hlen - (size_t)(body_start - hdr);
        char *io_buf = (char *)malloc(16384);
        if (!io_buf)
        {
            mhttp_close(conn);
            free(conn);
            return -1;
        }

        int chunk_complete = 0;
        if (!is_chunked)
        {
            if (rem_len > 0)
            {
                if (sink->write_fn(sink->ud, body_start, rem_len) != 0)
                {
                    free(io_buf);
                    mhttp_close(conn);
                    free(conn);
                    return -1;
                }
                sink->total_written += rem_len;
            }
            for (;;)
            {
                if (sink->check_abort && (g_music_stop_req || sink->gen != g_music_gen))
                {
                    free(io_buf);
                    mhttp_close(conn);
                    free(conn);
                    return -1;
                }
                int n = mhttp_read_some(conn, io_buf, 16384);
                if (n <= 0)
                    break;
                if (sink->write_fn(sink->ud, io_buf, (size_t)n) != 0)
                {
                    /* 输出端失败(缓冲区满/写盘失败): 不能当成功截断交付 */
                    free(io_buf);
                    mhttp_close(conn);
                    free(conn);
                    return -1;
                }
                sink->total_written += (size_t)n;
                if (sink->max_bytes > 0 && sink->total_written >= sink->max_bytes)
                    break;
            }
        }
        else
        {
            free(io_buf);
            io_buf = NULL;
            /* 轻量 chunked 解码器 */
            size_t cbuf_cap = 8192;
            char *cbuf = (char *)malloc(cbuf_cap);
            size_t cbuf_len = 0;
            if (!cbuf)
            {
                mhttp_close(conn);
                free(conn);
                return -1;
            }
            if (rem_len > 0)
            {
                if (rem_len > cbuf_cap)
                    rem_len = cbuf_cap;
                memcpy(cbuf, body_start, rem_len);
                cbuf_len = rem_len;
            }
            int done = 0;
            while (!done)
            {
                if (sink->check_abort && (g_music_stop_req || sink->gen != g_music_gen))
                {
                    free(cbuf);
                    mhttp_close(conn);
                    free(conn);
                    return -1;
                }
                /* 寻找 chunk size 行 */
                char *crlf = NULL;
                while (!(crlf = find_crlf(cbuf, cbuf_len)))
                {
                    if (cbuf_len >= cbuf_cap)
                    {
                        done = 1;
                        break;
                    }
                    int n = mhttp_read_some(conn, cbuf + cbuf_len, cbuf_cap - cbuf_len);
                    if (n <= 0)
                    {
                        done = 1;
                        break;
                    }
                    cbuf_len += (size_t)n;
                }
                if (done || !crlf)
                    break;
                *crlf = '\0';
                unsigned long chunk_sz = strtoul(cbuf, NULL, 16);
                size_t head_used = (size_t)((crlf + 2) - cbuf);
                memmove(cbuf, crlf + 2, cbuf_len - head_used);
                cbuf_len -= head_used;
                if (chunk_sz == 0)
                {
                    chunk_complete = 1;
                    break;
                }

                size_t need = (size_t)chunk_sz;
                while (need > 0)
                {
                    if (cbuf_len == 0)
                    {
                        int n = mhttp_read_some(conn, cbuf, cbuf_cap);
                        if (n <= 0)
                        {
                            done = 1;
                            break;
                        }
                        cbuf_len = (size_t)n;
                    }
                    size_t take = cbuf_len < need ? cbuf_len : need;
                    if (sink->write_fn(sink->ud, cbuf, take) != 0)
                    {
                        done = 1;
                        break;
                    }
                    sink->total_written += take;
                    if (sink->max_bytes > 0 && sink->total_written >= sink->max_bytes)
                    {
                        done = 1;
                        break;
                    }
                    memmove(cbuf, cbuf + take, cbuf_len - take);
                    cbuf_len -= take;
                    need -= take;
                }
                /* 跳过 chunk 末尾 \r\n */
                while (!done && cbuf_len < 2)
                {
                    int n = mhttp_read_some(conn, cbuf + cbuf_len, cbuf_cap - cbuf_len);
                    if (n <= 0)
                    {
                        done = 1;
                        break;
                    }
                    cbuf_len += (size_t)n;
                }
                if (!done && cbuf_len >= 2)
                {
                    memmove(cbuf, cbuf + 2, cbuf_len - 2);
                    cbuf_len -= 2;
                }
            }
            free(cbuf);
        }

        free(io_buf);
        mhttp_close(conn);
        free(conn);
        /* 完整性校验: 断流/超时/写失败都不能把半截文件当成功交付 */
        if (!is_chunked && content_length >= 0 && sink->total_written != (size_t)content_length)
            return -1;
        if (is_chunked && !chunk_complete)
            return -1;
        return sink->total_written > 0 ? 0 : -1;
    }
    return -1;
}

/* 轻量大小探测: HEAD 读 Content-Length (无则回退 GET Range: bytes=0-0 读 Content-Range),
 * 只取响应头不落盘。返回文件字节数; 无法获知时 -1 (调用方按不拦截处理) */
static long long music_http_probe_size(const char *start_url, int timeout_sec)
{
    char cur_url[1024];
    snprintf(cur_url, sizeof(cur_url), "%s", start_url);

    for (int attempt = 0; attempt < 2; attempt++)
    {
        char probe_url[1024];
        snprintf(probe_url, sizeof(probe_url), "%s", cur_url);
        int use_range = (attempt == 1);
        int resolved = 0;
        for (int hop = 0; hop < 5 && !resolved; hop++)
        {
            int is_https = 0;
            char host[192], port[16], path[768];
            if (mhttp_parse_url(probe_url, &is_https, host, sizeof(host), port, sizeof(port), path, sizeof(path)) != 0)
                break;
            mhttp_conn_t *conn = (mhttp_conn_t *)calloc(1, sizeof(mhttp_conn_t));
            if (!conn)
                break;
            if (mhttp_connect(conn, is_https, host, port, timeout_sec) != 0)
            {
                free(conn);
                break;
            }
            char req[1400];
            int rlen;
            if (use_range)
                rlen = snprintf(req, sizeof(req),
                                "GET %s HTTP/1.1\r\n"
                                "Host: %s\r\n"
                                "User-Agent: Mozilla/5.0 (Linux; Android 10) AppleWebKit/537.36\r\n"
                                "Accept: */*\r\n"
                                "Range: bytes=0-0\r\n"
                                "Connection: close\r\n\r\n",
                                path, host);
            else
                rlen = snprintf(req, sizeof(req),
                                "HEAD %s HTTP/1.1\r\n"
                                "Host: %s\r\n"
                                "User-Agent: Mozilla/5.0 (Linux; Android 10) AppleWebKit/537.36\r\n"
                                "Accept: */*\r\n"
                                "Connection: close\r\n\r\n",
                                path, host);
            if (rlen <= 0 || rlen >= (int)sizeof(req) || mhttp_write_all(conn, req, (size_t)rlen) != 0)
            {
                mhttp_close(conn);
                free(conn);
                break;
            }
            char hdr[4096];
            size_t hlen = 0;
            char *hdr_end = NULL;
            while (hlen + 1 < sizeof(hdr))
            {
                int n = mhttp_read_some(conn, hdr + hlen, sizeof(hdr) - 1 - hlen);
                if (n <= 0)
                    break;
                hlen += (size_t)n;
                hdr[hlen] = '\0';
                hdr_end = strstr(hdr, "\r\n\r\n");
                if (hdr_end)
                    break;
            }
            if (!hdr_end)
            {
                mhttp_close(conn);
                free(conn);
                break;
            }
            int status = 0;
            const char *sp = strchr(hdr, ' ');
            if (sp)
                status = atoi(sp + 1);

            long long content_length = -1;
            long long range_total = -1;
            char location[1024] = {0};
            const char *line = hdr;
            while (line < hdr_end)
            {
                const char *eol = strstr(line, "\r\n");
                if (!eol || eol > hdr_end)
                    eol = hdr_end;
                if (ci_starts_with(line, "Content-Length:"))
                {
                    const char *v = line + 15;
                    while (v < eol && (*v == ' ' || *v == '\t'))
                        v++;
                    if (v < eol && isdigit((unsigned char)*v))
                        content_length = strtoll(v, NULL, 10);
                }
                else if (ci_starts_with(line, "Content-Range:"))
                {
                    const char *slash = memchr(line, '/', (size_t)(eol - line));
                    if (slash && slash + 1 < eol && isdigit((unsigned char)slash[1]))
                        range_total = strtoll(slash + 1, NULL, 10);
                }
                else if (ci_starts_with(line, "Location:"))
                {
                    const char *v = line + 9;
                    while (v < eol && (*v == ' ' || *v == '\t'))
                        v++;
                    size_t l = (size_t)(eol - v);
                    if (l > 0 && l < sizeof(location))
                    {
                        memcpy(location, v, l);
                        location[l] = '\0';
                    }
                }
                line = eol + 2;
            }
            mhttp_close(conn);
            free(conn);

            if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && location[0])
            {
                if (strncmp(location, "http://", 7) == 0 || strncmp(location, "https://", 8) == 0)
                    snprintf(probe_url, sizeof(probe_url), "%s", location);
                else if (location[0] == '/')
                    snprintf(probe_url, sizeof(probe_url), "%s://%s%s", is_https ? "https" : "http", host, location);
                else
                    break;
                continue;
            }
            resolved = 1;
            if (use_range && range_total > 0)
                return range_total;
            if (status == 200 && content_length > 0)
                return content_length;
            if (status == 206 && range_total > 0)
                return range_total;
            break;
        }
    }
    return -1;
}

/* 片段判定: 实际字节数明显小于标注时长对应的最低码率(64kbps=8KB/s)即判为试听片段 */
static int music_size_looks_like_clip(long long bytes, int dur_sec)
{
    if (bytes <= 0)
        return 0; /* 未知大小时不拦截 */
    if (dur_sec >= 30)
    {
        long long min_bytes = (long long)dur_sec * 8LL * 1024LL;
        return bytes < min_bytes ? 1 : 0;
    }
    return bytes < 250LL * 1024LL ? 1 : 0;
}

/* URL 校验: 返回 0 = 时长与体积相符(或无法判定), -1 = 明确是片段/无效 */
static int music_url_ok(const char *url, int dur_sec, const char *tag)
{
    long long bytes = music_http_probe_size(url, 8);
    if (bytes <= 0)
        return 0;
    if (music_size_looks_like_clip(bytes, dur_sec))
    {
        PLOG_W("MUSIC", "[%s] 判定为试听片段, 跳过: %lldKB / 标注%ds", tag, bytes / 1024, dur_sec);
        return -1;
    }
    return 0;
}

typedef struct
{
    char *buf;
    size_t cap;
    size_t len;
} buf_sink_ud_t;

static int buf_sink_write(void *ud, const char *data, size_t len)
{
    buf_sink_ud_t *b = (buf_sink_ud_t *)ud;
    if (b->len + 1 >= b->cap)
        return -1;
    size_t avail = b->cap - 1 - b->len;
    size_t copy = len < avail ? len : avail;
    memcpy(b->buf + b->len, data, copy);
    b->len += copy;
    b->buf[b->len] = '\0';
    return 0;
}

static int file_sink_write(void *ud, const char *data, size_t len)
{
    FILE *fp = (FILE *)ud;
    return fwrite(data, 1, len, fp) == len ? 0 : -1;
}

static int music_http_get_buf(const char *url, char *out, size_t out_sz, int timeout_sec)
{
    if (!out || out_sz < 2)
        return -1;
    out[0] = '\0';
    buf_sink_ud_t ud = {out, out_sz, 0};
    mhttp_sink_t sink = {buf_sink_write, &ud, 0, 0, 0};
    int rc = mhttp_fetch_internal(url, &sink, timeout_sec);
    return (rc == 0 && ud.len > 0) ? 0 : -1;
}

static int music_http_download_file(const char *url, const char *filepath, uint32_t gen, size_t *out_bytes)
{
    FILE *fp = fopen(filepath, "wb");
    if (!fp)
        return -1;
    setvbuf(fp, NULL, _IOFBF, 65536);
    mhttp_sink_t sink = {file_sink_write, fp, 1, gen, 0};
    int rc = mhttp_fetch_internal(url, &sink, 15);
    fclose(fp);
    if (out_bytes)
        *out_bytes = sink.total_written;
    /* 过滤空文件或 HTML 错误页（有效音频至少 > 16KB） */
    if (rc != 0 || sink.total_written < 16384)
    {
        unlink(filepath);
        return -1;
    }
    return 0;
}

static int extract_single_quoted(const char *start, const char *end, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "'%s':'", key);
    const char *p = strstr(start, pat);
    if (!p || (end && p >= end))
        return -1;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '\'' && (!end || p < end) && i + 1 < out_sz)
    {
        if (*p == '\\' && p[1])
            p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

static int extract_json_str_range(const char *start, const char *end, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(start, pat);
    if (!p || (end && p >= end))
        return -1;
    p += strlen(pat);
    while (*p && (!end || p < end) && (*p == ' ' || *p == ':' || *p == '\t' || *p == '['))
        p++;
    if (*p != '"')
        return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && (!end || p < end) && i + 1 < out_sz)
    {
        if (*p == '\\' && p[1])
        {
            p++;
            out[i++] = *p++;
        }
        else
        {
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

static int extract_json_num_range(const char *start, const char *end, const char *key, char *out, size_t out_sz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(start, pat);
    if (!p || (end && p >= end))
        return -1;
    p += strlen(pat);
    while (*p && (!end || p < end) && (*p == ' ' || *p == ':' || *p == '\t' || *p == '"'))
        p++;
    size_t i = 0;
    while (*p && isdigit((unsigned char)*p) && (!end || p < end) && i + 1 < out_sz)
        out[i++] = *p++;
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

static int extract_json_url(const char *buf, char *out, size_t out_sz)
{
    if (extract_json_str_range(buf, NULL, "url", out, out_sz) == 0 &&
        (strncmp(out, "http://", 7) == 0 || strncmp(out, "https://", 8) == 0))
    {
        return 0;
    }
    return -1;
}

typedef struct
{
    uint32_t gen;
    char url[1024];
    char title[128];
} music_task_ctx_t;

static void *music_play_thread(void *arg)
{
    music_task_ctx_t *ctx = (music_task_ctx_t *)arg;
    g_music_playing = 1;

    /* 1. 原生 HTTP/HTTPS 下载 MP3 到 /mnt/udisk/zb_music_<gen>.mp3 (按代次隔离防切歌误删!) */
    char song_path[64];
    snprintf(song_path, sizeof(song_path), "/mnt/udisk/zb_music_%u.mp3", ctx->gen);
    size_t dl_bytes = 0;
    PLOG_I("MUSIC", "开始下载歌曲: %s", ctx->title);
    int rc = music_http_download_file(ctx->url, song_path, ctx->gen, &dl_bytes);
    if (rc != 0 || access(song_path, R_OK) != 0 || g_music_stop_req || ctx->gen != g_music_gen)
    {
        PLOG_W("MUSIC", "歌曲下载失败或已取消 (rc=%d, bytes=%u)", rc, (unsigned)dl_bytes);
        unlink(song_path);
        if (ctx->gen == g_music_gen)
            g_music_playing = 0;
        free(ctx);
        return NULL;
    }
    PLOG_I("MUSIC", "歌曲下载完成: %s (%u KB)", ctx->title, (unsigned)(dl_bytes / 1024));

    /* 2. 等小智回复语音 (Speaking) 播完，最多等 12 秒 */
    for (int w = 0; w < 48 && !g_music_stop_req && ctx->gen == g_music_gen; w++)
    {
        FILE *sf = fopen("/tmp/sair_status.json", "r");
        int still_speaking = 0;
        if (sf)
        {
            char sb[256] = {0};
            size_t n = fread(sb, 1, sizeof(sb) - 1, sf);
            sb[n] = '\0';
            fclose(sf);
            if (strstr(sb, "\"Speaking\""))
                still_speaking = 1;
        }
        if (!still_speaking && w >= 2)
            break;
        usleep(250 * 1000);
    }

    if (g_music_stop_req || ctx->gen != g_music_gen)
    {
        unlink(song_path);
        if (ctx->gen == g_music_gen)
            g_music_playing = 0;
        free(ctx);
        return NULL;
    }

    /* 3. 先通知 sair 结束当前会话，并等到状态彻底回到 Idle 再多等 2 秒，
     *    彻底避开 sair Cleaning 阶段与 music_player 的 audio_service 死锁 */
    FILE *cf = fopen("/tmp/sair_cmd.json", "w");
    if (cf)
    {
        fputs("{\"cmd\":\"abort\"}", cf);
        fclose(cf);
    }
    for (int w = 0; w < 24 && !g_music_stop_req && ctx->gen == g_music_gen; w++)
    {
        usleep(250 * 1000);
        FILE *sf = fopen("/tmp/sair_status.json", "r");
        if (sf)
        {
            char sb[256] = {0};
            size_t n = fread(sb, 1, sizeof(sb) - 1, sf);
            sb[n] = '\0';
            fclose(sf);
            if (strstr(sb, "\"Idle\""))
                break;
        }
    }
    /* 等 Cleaning 走完（1秒足够，加速起播） */
    for (int w = 0; w < 4 && !g_music_stop_req && ctx->gen == g_music_gen; w++)
        usleep(250 * 1000);

    if (g_music_stop_req || ctx->gen != g_music_gen)
    {
        unlink(song_path);
        if (ctx->gen == g_music_gen)
            g_music_playing = 0;
        free(ctx);
        return NULL;
    }

    /* 4. 通过原生 libmusic_player_api 完整播放（串行持锁避免旧线程 close 杀掉新服务） */
    if (mp_api_resolve() == 0)
    {
        pthread_mutex_lock(&g_mp_mutex);
        if (!g_music_stop_req && ctx->gen == g_music_gen)
        {
            void *mp = s_f_open();
            if (mp)
            {
                char furl[128];
                snprintf(furl, sizeof(furl), "file://%s", song_path);
                if (s_f_set(mp, furl) >= 0 && s_f_play(mp) >= 0)
                {
                    PLOG_I("MUSIC", "正式起播: %s", ctx->title);
                    int prev_cur = -1;
                    int stagnant = 0;
                    /* 最长支持 10 分钟 (2400 * 250ms) */
                    for (int i = 0; i < 2400 && !g_music_stop_req && ctx->gen == g_music_gen; i++)
                    {
                        usleep(250 * 1000);
                        if (g_music_stop_req || ctx->gen != g_music_gen)
                            break;
                        if (!s_f_cur)
                            continue;
                        int cur = s_f_cur(mp);
                        stagnant = (cur == prev_cur) ? stagnant + 1 : 0;
                        prev_cur = cur;
                        if (stagnant >= 8 && (cur > 0 || i >= 20))
                            break;
                    }
                    s_f_stop(mp);
                }
                else
                {
                    PLOG_W("MUSIC", "mp_set_file/mp_play 失败");
                }
                s_f_close(mp);
            }
            else
            {
                PLOG_W("MUSIC", "mp_open 失败");
            }
        }
        pthread_mutex_unlock(&g_mp_mutex);
    }

    PLOG_I("MUSIC", "播放结束: %s", ctx->title);
    unlink(song_path);
    if (ctx->gen == g_music_gen)
        g_music_playing = 0;
    free(ctx);
    return NULL;
}

/* 匹配归一化: 去 HTML 实体/空白, ASCII 小写, 保留中文 UTF-8 字节 */
static void music_match_norm(const char *src, char *dst, size_t dst_sz)
{
    size_t o = 0;
    if (!dst || dst_sz == 0)
        return;
    if (src)
    {
        for (const char *p = src; *p && o + 1 < dst_sz;)
        {
            if (*p == '&')
            {
                if (strncmp(p, "&nbsp;", 6) == 0) { p += 6; continue; }
                if (strncmp(p, "&apos;", 6) == 0) { p += 6; continue; }
                if (strncmp(p, "&amp;", 5) == 0) { p += 5; continue; }
                if (strncmp(p, "&quot;", 6) == 0) { p += 6; continue; }
            }
            if ((unsigned char)*p <= ' ') { p++; continue; }
            unsigned char c = (unsigned char)*p;
            dst[o++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
            p++;
        }
    }
    dst[o] = '\0';
}

static void music_html_unescape_inplace(char *s)
{
    if (!s)
        return;
    char *r = s, *w = s;
    while (*r)
    {
        if (strncmp(r, "&nbsp;", 6) == 0) { *w++ = ' '; r += 6; continue; }
        if (strncmp(r, "&apos;", 6) == 0) { *w++ = '\''; r += 6; continue; }
        if (strncmp(r, "&amp;", 5) == 0) { *w++ = '&'; r += 5; continue; }
        if (strncmp(r, "&quot;", 6) == 0) { *w++ = '"'; r += 6; continue; }
        *w++ = *r++;
    }
    *w = '\0';
}

static int music_contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0])
        return 0;
    char h[256], n[64];
    music_match_norm(hay, h, sizeof(h));
    music_match_norm(needle, n, sizeof(n));
    return n[0] && strstr(h, n) != NULL;
}

/* 用户点名要的变体关键词(如"伴奏/钢琴版/现场"), 点名时放行 */
static int music_query_wants_variant(const char *title)
{
    static const char *kw[] = {"伴奏", "纯音乐", "翻唱", "dj", "live", "现场", "版",
                               "remix", "串烧", "联唱", "cover", "钢琴", "吉他", "古筝", "清唱", "铃声"};
    if (!title)
        return 0;
    for (size_t i = 0; i < sizeof(kw) / sizeof(kw[0]); i++)
    {
        if (music_contains_ci(title, kw[i]))
            return 1;
    }
    return 0;
}

/* 版本变体/伴奏/串烧/翻唱类结果不是点歌目标(除非用户点名) */
static int music_name_is_variant_junk(const char *name, const char *query)
{
    static const char *junk[] = {
        "伴奏", "纯音乐", "翻唱", "版", "dj", "remix", "串烧", "联唱", "合集",
        "mashup", "medley", "钢琴", "吉他", "古筝", "二胡", "琵琶", "八音盒",
        "清唱", "戏腔", "电音", "女声", "男声", "变调", "升调", "降调",
        "加速", "减速", "慢速", "片段", "试听", "cover", "live", "现场",
        "铃声", "剪辑", "混剪"
    };
    if (!name)
        return 0;
    if (strchr(name, '+') && !(query && strchr(query, '+')))
        return 1;
    for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
    {
        if (music_contains_ci(name, junk[i]) && !(query && music_contains_ci(query, junk[i])))
            return 1;
    }
    return 0;
}

/* 歌名需命中: 候选名包含请求歌名(忽略 HTML 实体/空白/大小写) */
static int music_title_matches(const char *name, const char *want)
{
    char n[192], w[128];
    if (!want || !want[0])
        return 1;
    music_match_norm(name, n, sizeof(n));
    music_match_norm(want, w, sizeof(w));
    if (!w[0])
        return 1;
    if (!n[0])
        return 0;
    return strstr(n, w) != NULL;
}

/* 歌手需命中(仅用户指定歌手时校验; 兼容 "周杰伦\\u0026xx" 这类复合字段) */
static int music_artist_matches(const char *artist, const char *want)
{
    char a[128], w[64];
    if (!want || !want[0])
        return 1;
    music_match_norm(want, w, sizeof(w));
    if (!w[0])
        return 1;
    music_match_norm(artist, a, sizeof(a));
    if (!a[0])
        return 0;
    return strstr(a, w) != NULL;
}

/* 统一候选校验: 0=接受, 1=拒绝 */
static int music_candidate_reject(const char *name, const char *artist,
                                  const char *want_title, const char *want_singer,
                                  int dur_sec, const char *tag)
{
    if (music_name_is_variant_junk(name, want_title))
    {
        PLOG_I("MUSIC", "[%s] 跳过变体/伴奏: %s", tag, name ? name : "");
        return 1;
    }
    if (!music_title_matches(name, want_title))
    {
        PLOG_I("MUSIC", "[%s] 跳过歌名不符: %s (要 %s)", tag, name ? name : "", want_title);
        return 1;
    }
    if (want_singer && want_singer[0] && !music_artist_matches(artist, want_singer))
    {
        PLOG_I("MUSIC", "[%s] 跳过歌手不符: %s - %s (要 %s)", tag,
               name ? name : "", artist ? artist : "", want_singer);
        return 1;
    }
    if (dur_sec > 0 && dur_sec < 45)
    {
        PLOG_I("MUSIC", "[%s] 跳过超短曲目: %s (%ds)", tag, name ? name : "", dur_sec);
        return 1;
    }
    return 0;
}

/* 泛指词不是具体歌手, 不作为严格匹配条件 */
static int music_singer_is_generic(const char *singer)
{
    static const char *gen[] = {"儿歌", "儿童歌曲", "儿歌多多", "歌曲", "音乐", "宝宝", "未知", "群星", "合集"};
    if (!singer || !singer[0])
        return 1;
    for (size_t i = 0; i < sizeof(gen) / sizeof(gen[0]); i++)
    {
        if (strcmp(singer, gen[i]) == 0)
            return 1;
    }
    return 0;
}

/* 独家版权歌手: 免费公开源(酷我/网易云/GD)只有改名上传、伴奏、翻唱或片段,
 * 无完整正版原唱; 只认 QQ 非试听完整音源, 拿不到就明确报版权受限 */
static int music_singer_is_exclusive(const char *singer)
{
    static const char *artists[] = {"周杰伦"};
    if (!singer || !singer[0])
        return 0;
    for (size_t i = 0; i < sizeof(artists) / sizeof(artists[0]); i++)
    {
        if (strstr(singer, artists[i]))
            return 1;
    }
    return 0;
}

static void music_trim_inplace(char *s)
{
    if (!s)
        return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
    for (int round = 0; round < 3; round++)
    {
        if (strncmp(s, "的", strlen("的")) == 0)
            memmove(s, s + strlen("的"), strlen(s + strlen("的")) + 1);
        if (s[0] == '-' || s[0] == ' ' || s[0] == '\t')
            memmove(s, s + 1, strlen(s + 1) + 1);
        n = strlen(s);
        if (n >= strlen("的") && strcmp(s + n - strlen("的"), "的") == 0)
            s[n - strlen("的")] = '\0';
        while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '-' || s[n - 1] == '\t'))
            s[--n] = '\0';
    }
}

static void music_remove_substr(char *s, const char *sub)
{
    size_t sl = sub ? strlen(sub) : 0;
    if (!sl)
        return;
    char *p;
    while ((p = strstr(s, sub)) != NULL)
        memmove(p, p + sl, strlen(p + sl) + 1);
}

/* 从请求中拆出歌名/歌手: 支持 singer 参数, 也兼容 "周杰伦的晴天" / "周杰伦 晴天" */
static void music_split_request(const char *query, const char *singer_in,
                                char *title, size_t title_sz,
                                char *singer, size_t singer_sz)
{
    if (!title || title_sz == 0 || !singer || singer_sz == 0)
        return;
    title[0] = '\0';
    singer[0] = '\0';
    if (query)
    {
        snprintf(title, title_sz, "%s", query);
        music_trim_inplace(title);
    }
    if (singer_in && singer_in[0])
    {
        snprintf(singer, singer_sz, "%s", singer_in);
        music_trim_inplace(singer);
    }
    if (music_singer_is_generic(singer))
        singer[0] = '\0';
    if (!singer[0] && strstr(title, "周杰伦"))
        snprintf(singer, singer_sz, "周杰伦");
    if (singer[0])
    {
        music_remove_substr(title, singer);
        music_trim_inplace(title);
    }
    if (!title[0] && query)
        snprintf(title, title_sz, "%s", query);
}

/* "4分16秒" -> 256 */
static int parse_cn_interval(const char *s)
{
    if (!s || !isdigit((unsigned char)*s))
        return 0;
    const char *p = strstr(s, "分");
    if (p)
    {
        int min = atoi(s);
        int sec = atoi(p + strlen("分"));
        return min * 60 + sec;
    }
    return atoi(s);
}

static int resolve_via_gdstudio(const char *encoded, const char *want_title, const char *want_singer,
                                char *found_url, size_t url_sz,
                                char *found_title, size_t title_sz)
{
    char *sbuf = (char *)malloc(24576);
    char *ubuf = (char *)malloc(2048);
    if (!sbuf || !ubuf)
    {
        free(sbuf);
        free(ubuf);
        return -1;
    }
    char api_url[640];
    snprintf(api_url, sizeof(api_url),
             "https://music-api.gdstudio.xyz/api.php?types=search&source=netease&name=%s&count=5&pages=1",
             encoded);
    int ok = -1;
    if (music_http_get_buf(api_url, sbuf, 24576, 8) == 0)
    {
        const char *cursor = sbuf;
        for (int tries = 0; tries < 5; tries++)
        {
            const char *obj = strchr(cursor, '{');
            if (!obj)
                break;
            const char *end = strchr(obj, '}');
            if (!end)
                break;
            cursor = end + 1;

            char id[32] = {0}, name[96] = {0}, artist[64] = {0}, dur_s[24] = {0};
            if (extract_json_num_range(obj, end, "id", id, sizeof(id)) != 0)
                continue;
            extract_json_str_range(obj, end, "name", name, sizeof(name));
            extract_json_str_range(obj, end, "artist", artist, sizeof(artist));
            music_html_unescape_inplace(name);
            music_html_unescape_inplace(artist);
            int dur_sec = 0;
            if (extract_json_num_range(obj, end, "duration", dur_s, sizeof(dur_s)) == 0)
            {
                int v = atoi(dur_s);
                dur_sec = v > 10000 ? v / 1000 : v; /* 该接口时长常见为毫秒 */
            }
            if (music_candidate_reject(name, artist, want_title, want_singer, dur_sec, "GD音乐台"))
                continue;

            snprintf(api_url, sizeof(api_url),
                     "https://music-api.gdstudio.xyz/api.php?types=url&source=netease&id=%s&br=128",
                     id);
            if (music_http_get_buf(api_url, ubuf, 2048, 8) == 0)
            {
                char raw[1024] = {0};
                if (extract_json_url(ubuf, raw, sizeof(raw)) == 0)
                {
                    if (music_url_ok(raw, dur_sec, "GD音乐台") != 0)
                        continue;
                    snprintf(found_url, url_sz, "%s", raw);
                    if (artist[0])
                        snprintf(found_title, title_sz, "%s - %s", name[0] ? name : want_title, artist);
                    else
                        snprintf(found_title, title_sz, "%s", name[0] ? name : want_title);
                    PLOG_I("MUSIC", "[GD音乐台] 命中: %s (id=%s)", found_title, id);
                    ok = 0;
                    break;
                }
            }
        }
    }
    free(sbuf);
    free(ubuf);
    return ok;
}

static int resolve_via_kuwo(const char *encoded, const char *want_title, const char *want_singer,
                            char *found_url, size_t url_sz,
                            char *found_title, size_t title_sz)
{
    char *sbuf = (char *)malloc(32768);
    char *ubuf = (char *)malloc(2048);
    if (!sbuf || !ubuf)
    {
        free(sbuf);
        free(ubuf);
        return -1;
    }
    char api_url[640];
    snprintf(api_url, sizeof(api_url),
             "http://search.kuwo.cn/r.s?all=%s&ft=music&itemset=web_2013&client=kt&pn=0&rn=5&rformat=json&encoding=utf8",
             encoded);
    int ok = -1;
    if (music_http_get_buf(api_url, sbuf, 32768, 7) == 0)
    {
        const char *cursor = strstr(sbuf, "'abslist':[");
        if (!cursor)
            cursor = sbuf;
        for (int tries = 0; tries < 5; tries++)
        {
            const char *rid_p = strstr(cursor, "'MUSICRID':'");
            if (!rid_p)
                break;
            const char *item_start = rid_p;
            while (item_start > sbuf && *item_start != '{')
                item_start--;
            const char *item_end = strchr(rid_p, '}');
            if (!item_end)
                item_end = sbuf + strlen(sbuf);

            char rid[64] = {0}, name[96] = {0}, artist[64] = {0}, dur_s[16] = {0};
            extract_single_quoted(item_start, item_end, "MUSICRID", rid, sizeof(rid));
            extract_single_quoted(item_start, item_end, "NAME", name, sizeof(name));
            extract_single_quoted(item_start, item_end, "ARTIST", artist, sizeof(artist));
            extract_single_quoted(item_start, item_end, "DURATION", dur_s, sizeof(dur_s));
            music_html_unescape_inplace(name);
            music_html_unescape_inplace(artist);
            cursor = item_end;

            if (!rid[0])
                continue;
            int dur_sec = atoi(dur_s);
            if (music_candidate_reject(name, artist, want_title, want_singer, dur_sec, "酷我"))
                continue;

            /* 优先 convert_url（直接返回完整 http/https MP3 地址），失败再试 convert_url3;
             * convert_url 已给出片段则换下一首, 不必再重复探测 v3(同版本同链接) */
            int clip_rejected = 0;
            snprintf(api_url, sizeof(api_url),
                     "http://antiserver.kuwo.cn/anti.s?type=convert_url&rid=%s&format=mp3&response=url",
                     rid);
            if (music_http_get_buf(api_url, ubuf, 2048, 6) == 0)
            {
                char *nl = strpbrk(ubuf, "\r\n");
                if (nl)
                    *nl = '\0';
                if ((strncmp(ubuf, "http://", 7) == 0 || strncmp(ubuf, "https://", 8) == 0) &&
                    strstr(ubuf, ".mp3"))
                {
                    if (music_url_ok(ubuf, dur_sec, "酷我") == 0)
                    {
                        snprintf(found_url, url_sz, "%s", ubuf);
                        if (artist[0])
                            snprintf(found_title, title_sz, "%s - %s", name[0] ? name : want_title, artist);
                        else
                            snprintf(found_title, title_sz, "%s", name[0] ? name : want_title);
                        PLOG_I("MUSIC", "[酷我] 命中: %s (%s)", found_title, rid);
                        ok = 0;
                        break;
                    }
                    clip_rejected = 1;
                }
            }
            if (clip_rejected)
                continue;

            snprintf(api_url, sizeof(api_url),
                     "http://antiserver.kuwo.cn/anti.s?type=convert_url3&rid=%s&format=mp3&response=url",
                     rid);
            if (music_http_get_buf(api_url, ubuf, 2048, 6) == 0)
            {
                char raw[1024] = {0};
                if (extract_json_url(ubuf, raw, sizeof(raw)) == 0 && strstr(raw, ".mp3"))
                {
                    if (music_url_ok(raw, dur_sec, "酷我v3") != 0)
                        continue;
                    snprintf(found_url, url_sz, "%s", raw);
                    if (artist[0])
                        snprintf(found_title, title_sz, "%s - %s", name[0] ? name : want_title, artist);
                    else
                        snprintf(found_title, title_sz, "%s", name[0] ? name : want_title);
                    PLOG_I("MUSIC", "[酷我v3] 命中: %s (%s)", found_title, rid);
                    ok = 0;
                    break;
                }
            }
        }
    }
    free(sbuf);
    free(ubuf);
    return ok;
}

static int resolve_via_qijieya_meting(const char *encoded, const char *want_title, const char *want_singer,
                                      char *found_url, size_t url_sz,
                                      char *found_title, size_t title_sz)
{
    char *sbuf = (char *)malloc(24576);
    if (!sbuf)
        return -1;
    char api_url[640];
    snprintf(api_url, sizeof(api_url),
             "http://music.163.com/api/search/get/web?s=%s&type=1&limit=3",
             encoded);
    int ok = -1;
    if (music_http_get_buf(api_url, sbuf, 24576, 5) == 0)
    {
        const char *songs = strstr(sbuf, "\"songs\":[");
        const char *scan = songs;
        for (int tries = 0; scan && tries < 3; tries++)
        {
            /* 每首歌对象结构: ..., "duration":xxx, "artists":[{..."name":xxx}], ..., "mvid":xxx, "name":xxx, ..., "id":xxx */
            const char *mvid_p = strstr(scan, "\"mvid\"");
            if (!mvid_p)
                break;
            const char *name_p = strstr(mvid_p, "\"name\"");
            const char *id_p = name_p ? strstr(name_p, "\"id\"") : NULL;
            if (!name_p || !id_p)
                break;

            char id[32] = {0}, name[96] = {0}, artist[64] = {0}, dur_s[16] = {0};
            extract_json_str_range(name_p, id_p, "name", name, sizeof(name));
            extract_json_num_range(id_p, NULL, "id", id, sizeof(id));
            const char *dur_p = strstr(scan, "\"duration\"");
            int dur_sec = 0;
            if (dur_p && dur_p < mvid_p && extract_json_num_range(dur_p, mvid_p, "duration", dur_s, sizeof(dur_s)) == 0)
                dur_sec = atoi(dur_s) / 1000;
            const char *art_seg = NULL;
            for (const char *p = scan; (p = strstr(p, "\"artists\":[")) != NULL && p < mvid_p; p += 10)
                art_seg = p;
            if (art_seg)
            {
                const char *fb = strchr(art_seg, '{');
                if (fb && fb < mvid_p)
                    extract_json_str_range(fb, mvid_p, "name", artist, sizeof(artist));
            }
            music_html_unescape_inplace(name);
            music_html_unescape_inplace(artist);
            scan = id_p + 4;

            if (!id[0] || !name[0])
                continue;
            if (music_candidate_reject(name, artist, want_title, want_singer, dur_sec, "祈杰Meting"))
                continue;

            snprintf(api_url, sizeof(api_url),
                     "https://api.qijieya.cn/meting/?type=url&id=%s", id);
            if (music_url_ok(api_url, dur_sec, "祈杰Meting") == 0)
            {
                snprintf(found_url, url_sz, "%s", api_url);
                if (artist[0])
                    snprintf(found_title, title_sz, "%s - %s", name, artist);
                else
                    snprintf(found_title, title_sz, "%s", name);
                PLOG_I("MUSIC", "[祈杰Meting] 命中: %s (id=%s)", found_title, id);
                ok = 0;
                break;
            }
        }
    }
    free(sbuf);
    return ok;
}

static int resolve_via_vkeys_qq(const char *encoded, const char *want_title, const char *want_singer,
                                char *found_url, size_t url_sz,
                                char *found_title, size_t title_sz)
{
    char *ubuf = (char *)malloc(4096);
    if (!ubuf)
        return -1;
    char api_url[640];
    snprintf(api_url, sizeof(api_url),
             "https://api.vkeys.cn/v2/music/tencent?word=%s&choose=1&quality=4",
             encoded);
    int ok = -1;
    if (music_http_get_buf(api_url, ubuf, 4096, 5) == 0)
    {
        char raw[1024] = {0}, name[96] = {0}, singer[64] = {0};
        char quality[32] = {0}, interval[32] = {0};
        extract_json_str_range(ubuf, NULL, "quality", quality, sizeof(quality));
        extract_json_str_range(ubuf, NULL, "interval", interval, sizeof(interval));
        extract_json_str_range(ubuf, NULL, "song", name, sizeof(name));
        extract_json_str_range(ubuf, NULL, "singer", singer, sizeof(singer));
        music_html_unescape_inplace(name);
        music_html_unescape_inplace(singer);
        int dur_sec = parse_cn_interval(interval);
        if (strstr(quality, "试听"))
        {
            PLOG_I("MUSIC", "[落月QQ] 仅返回试听音质, 跳过: %s - %s", name, singer);
        }
        else if (music_candidate_reject(name, singer, want_title, want_singer, dur_sec, "落月QQ"))
        {
            /* 日志已在校验内记录 */
        }
        else if (extract_json_url(ubuf, raw, sizeof(raw)) == 0)
        {
            if (music_url_ok(raw, dur_sec, "落月QQ") == 0)
            {
                snprintf(found_url, url_sz, "%s", raw);
                if (singer[0])
                    snprintf(found_title, title_sz, "%s - %s", name[0] ? name : want_title, singer);
                else
                    snprintf(found_title, title_sz, "%s", name[0] ? name : want_title);
                PLOG_I("MUSIC", "[落月QQ兜底] 命中: %s", found_title);
                ok = 0;
            }
        }
    }
    free(ubuf);
    return ok;
}

/* 返回值: 0 成功起播; -2 未找到匹配歌曲; -3 版权受限(无完整正版原唱); -1 内部错误 */
int platform_music_play_song(const char *query, const char *singer_in, char *out_title, size_t out_title_sz)
{
    if (!query || !query[0])
        return -1;
    if (mp_api_resolve() != 0)
        return -1;

    char want_title[128] = {0};
    char want_singer[64] = {0};
    music_split_request(query, singer_in, want_title, sizeof(want_title), want_singer, sizeof(want_singer));

    /* 停掉上一首 */
    platform_music_stop();
    platform_radio_stop();

    char search_term[256];
    if (want_singer[0])
        snprintf(search_term, sizeof(search_term), "%s %s", want_singer, want_title);
    else
        snprintf(search_term, sizeof(search_term), "%s", want_title);
    char encoded[1024];
    url_encode_utf8(search_term, encoded, sizeof(encoded));

    char found_url[1024] = {0};
    char found_title[128] = {0};
    int exclusive = want_singer[0] && music_singer_is_exclusive(want_singer) &&
                    !music_query_wants_variant(want_title);

    if (exclusive)
    {
        /* 独家版权歌手: 酷我/网易云只有改名上传、伴奏、翻唱与片段, 只认 QQ 非试听完整音源 */
        PLOG_I("MUSIC", "独家版权歌手 '%s', 跳过酷我/网易云, 仅检查 QQ 完整音源", want_singer);
        if (resolve_via_vkeys_qq(encoded, want_title, want_singer, found_url, sizeof(found_url),
                                 found_title, sizeof(found_title)) != 0)
        {
            PLOG_W("MUSIC", "版权受限: '%s' - '%s' 免费源无完整原唱", want_title, want_singer);
            if (out_title && out_title_sz > 0)
                snprintf(out_title, out_title_sz, "%s - %s", want_title, want_singer);
            return -3;
        }
    }
    else
    {
        /* 国内四源顺序: 1. 酷我 -> 2. 祈杰Meting(网易云) -> 3. GD音乐台(网易云) -> 4. 落月QQ */
        if (resolve_via_kuwo(encoded, want_title, want_singer, found_url, sizeof(found_url), found_title, sizeof(found_title)) != 0 &&
            resolve_via_qijieya_meting(encoded, want_title, want_singer, found_url, sizeof(found_url), found_title, sizeof(found_title)) != 0 &&
            resolve_via_gdstudio(encoded, want_title, want_singer, found_url, sizeof(found_url), found_title, sizeof(found_title)) != 0 &&
            resolve_via_vkeys_qq(encoded, want_title, want_singer, found_url, sizeof(found_url), found_title, sizeof(found_title)) != 0)
        {
            PLOG_W("MUSIC", "四源均未找到匹配歌曲: '%s' - '%s'", want_title, want_singer);
            if (out_title && out_title_sz > 0)
                snprintf(out_title, out_title_sz, "%s", want_title);
            return -2;
        }
    }

    if (out_title && out_title_sz > 0)
        snprintf(out_title, out_title_sz, "%s", found_title);

    music_task_ctx_t *ctx = (music_task_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx)
        return -1;
    g_music_stop_req = 0;
    ctx->gen = ++g_music_gen;
    snprintf(ctx->url, sizeof(ctx->url), "%s", found_url);
    snprintf(ctx->title, sizeof(ctx->title), "%s", found_title);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 96 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, music_play_thread, ctx) != 0)
    {
        pthread_attr_destroy(&attr);
        free(ctx);
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

#include <dirent.h>
static int is_audio_file_name(const char *name)
{
    if (!name || name[0] == '.') return 0;
    if (strcmp(name, "brush_remind.mp3") == 0 || strcmp(name, "alarm_ring.mp3") == 0) return 0;
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    return (strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".wav") == 0 ||
            strcasecmp(dot, ".aac") == 0 || strcasecmp(dot, ".m4a") == 0 ||
            strcasecmp(dot, ".flac") == 0);
}

static int find_next_audio_in_dir(const char *cur_path, char *next_path, size_t next_sz)
{
    const char *sl = strrchr(cur_path, '/');
    if (!sl || sl == cur_path) return -1;
    char dir[256];
    size_t dlen = (size_t)(sl - cur_path);
    if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
    memcpy(dir, cur_path, dlen);
    dir[dlen] = '\0';
    const char *cur_base = sl + 1;

    DIR *d = opendir(dir);
    if (!d) return -1;
    char first_name[160] = {0};
    char best_next[160] = {0};
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!is_audio_file_name(ent->d_name)) continue;
        if (!first_name[0] || strcmp(ent->d_name, first_name) < 0)
            snprintf(first_name, sizeof(first_name), "%s", ent->d_name);
        if (strcmp(ent->d_name, cur_base) > 0 &&
            (!best_next[0] || strcmp(ent->d_name, best_next) < 0))
            snprintf(best_next, sizeof(best_next), "%s", ent->d_name);
    }
    closedir(d);
    const char *pick = best_next[0] ? best_next : first_name;
    if (!pick[0]) return -1;
    snprintf(next_path, next_sz, "%s/%s", dir, pick);
    return 0;
}

static int find_prev_audio_in_dir(const char *cur_path, char *prev_path, size_t prev_sz)
{
    const char *sl = strrchr(cur_path, '/');
    if (!sl || sl == cur_path) return -1;
    char dir[256];
    size_t dlen = (size_t)(sl - cur_path);
    if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
    memcpy(dir, cur_path, dlen);
    dir[dlen] = '\0';
    const char *cur_base = sl + 1;

    DIR *d = opendir(dir);
    if (!d) return -1;
    char last_name[160] = {0};
    char best_prev[160] = {0};
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!is_audio_file_name(ent->d_name)) continue;
        if (!last_name[0] || strcmp(ent->d_name, last_name) > 0)
            snprintf(last_name, sizeof(last_name), "%s", ent->d_name);
        if (strcmp(ent->d_name, cur_base) < 0 &&
            (!best_prev[0] || strcmp(ent->d_name, best_prev) > 0))
            snprintf(best_prev, sizeof(best_prev), "%s", ent->d_name);
    }
    closedir(d);
    const char *pick = best_prev[0] ? best_prev : last_name;
    if (!pick[0]) return -1;
    snprintf(prev_path, prev_sz, "%s/%s", dir, pick);
    return 0;
}

typedef struct {
    uint32_t gen;
    int start_ms;
    char path[384];
} local_music_ctx_t;

static int find_random_audio_in_dir(const char *cur_path, char *out_path, size_t out_sz)
{
    const char *sl = strrchr(cur_path, '/');
    if (!sl || sl == cur_path) return -1;
    char dir[256];
    size_t dlen = (size_t)(sl - cur_path);
    if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
    memcpy(dir, cur_path, dlen);
    dir[dlen] = '\0';
    const char *cur_base = sl + 1;

    DIR *d = opendir(dir);
    if (!d) return -1;
    unsigned int seed = (unsigned int)getpid();
    struct timeval tv;
    gettimeofday(&tv, NULL);
    seed ^= (unsigned int)tv.tv_sec ^ (unsigned int)tv.tv_usec;
    seed = seed * 1103515245u + 12345u;
    /* 蓄水池抽样：全目录均匀随机，不再受固定 64 首上限限制 */
    char pick[256] = {0};
    int cnt = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!is_audio_file_name(ent->d_name)) continue;
        if (strcmp(ent->d_name, cur_base) == 0) continue;
        cnt++;
        seed = seed * 1103515245u + 12345u;
        if (cnt == 1 || ((seed >> 16) % (unsigned int)cnt) == 0)
            snprintf(pick, sizeof(pick), "%s", ent->d_name);
    }
    closedir(d);
    if (cnt == 0) {
        /* 目录中除当前曲目外没有其它音频：沿用原行为续播自身 */
        snprintf(out_path, out_sz, "%s", cur_path);
        return 0;
    }
    snprintf(out_path, out_sz, "%s/%s", dir, pick);
    return 0;
}

static void *local_music_thread(void *arg)
{
    local_music_ctx_t *ctx = (local_music_ctx_t *)arg;
    char cur_path[384];
    snprintf(cur_path, sizeof(cur_path), "%s", ctx->path);
    uint32_t gen = ctx->gen;
    int start_ms = ctx->start_ms;
    free(ctx);

    for (int track = 0; track < 100 && !g_music_stop_req && gen == g_music_gen; track++) {
        if (access(cur_path, R_OK) != 0) break;
        if (mp_api_resolve() != 0) break;
        int stopped_for_pause = 0;
        pthread_mutex_lock(&g_mp_mutex);
        if (!g_music_stop_req && gen == g_music_gen) {
            void *mp = s_f_open();
            if (mp) {
                char furl[420];
                snprintf(furl, sizeof(furl), "file://%s", cur_path);
                if (s_f_set(mp, furl) >= 0 && s_f_play(mp) >= 0) {
                    snprintf(g_local_cur_path, sizeof(g_local_cur_path), "%s", cur_path);
                    g_local_paused = 0;
                    g_local_pause_req = 0;
                    g_local_resume_req = 0;
                    g_local_cur_ms = 0;
                    g_local_total_ms = 0;
                    if (start_ms > 0 && s_f_seek) {
                        usleep(250 * 1000);
                        s_f_seek(mp, start_ms);
                        g_local_cur_ms = start_ms;
                        PLOG_I("MUSIC", "续播定位: %s @ %dms", cur_path, start_ms);
                    }
                    start_ms = 0;
                    if (s_f_total) {
                        int tot = s_f_total(mp);
                        if (tot > 0) g_local_total_ms = (tot < 1200) ? tot * 1000 : tot;
                    }
                    local_music_write_status(1);
                    PLOG_I("MUSIC", "本地起播: %s (total_ms=%d)", cur_path, (int)g_local_total_ms);

                    struct timeval tv_prev;
                    gettimeofday(&tv_prev, NULL);
                    int prev_cur = -1, stagnant = 0;
                    int tick = 0;
                    int is_short_sfx = (strstr(cur_path, "/games_sfx/") != NULL);
                    int poll_us = is_short_sfx ? (50 * 1000) : (250 * 1000);
                    int max_loops = is_short_sfx ? 50 : 7200;
                    for (int i = 0; i < max_loops && !g_music_stop_req && gen == g_music_gen; i++) {
                        usleep(poll_us);
                        if (g_music_stop_req || gen != g_music_gen) break;

                        struct timeval tv_now;
                        gettimeofday(&tv_now, NULL);
                        long dt_ms = (tv_now.tv_sec - tv_prev.tv_sec) * 1000L +
                                     (tv_now.tv_usec - tv_prev.tv_usec) / 1000L;
                        tv_prev = tv_now;

                        if (g_local_pause_req && !g_local_paused) {
                            g_local_pause_req = 0;
                            if (s_f_pause && s_f_resume) {
                                s_f_pause(mp);
                                g_local_paused = 1;
                                local_music_write_status(1);
                            } else {
                                g_local_paused = 1;
                                stopped_for_pause = 1;
                                local_music_write_status(0);
                                break;
                            }
                        }
                        if (g_local_resume_req && g_local_paused) {
                            g_local_resume_req = 0;
                            if (s_f_resume) s_f_resume(mp);
                            g_local_paused = 0;
                            stagnant = 0;
                            local_music_write_status(1);
                        }

                        if (g_local_paused) {
                            if (++tick % 4 == 0) local_music_write_status(1);
                            continue;
                        }

                        if (dt_ms > 0 && dt_ms < 2000) {
                            g_local_cur_ms += (int)dt_ms;
                        }
                        if (s_f_total && g_local_total_ms <= 0) {
                            int tot = s_f_total(mp);
                            if (tot > 0) g_local_total_ms = (tot < 1200) ? tot * 1000 : tot;
                        }
                        if (!is_short_sfx && ++tick % 2 == 0) {
                            local_music_write_status(1);
                        }

                        if (is_short_sfx && g_local_total_ms > 0 && g_local_cur_ms >= g_local_total_ms + 120)
                            break;

                        if (!s_f_cur) continue;
                        int cur = s_f_cur(mp);
                        stagnant = (cur == prev_cur) ? stagnant + 1 : 0;
                        prev_cur = cur;
                        if (is_short_sfx) {
                            if (stagnant >= 6 && (cur > 0 || i >= 16)) break;
                        } else {
                            if (stagnant >= 8 && (cur > 0 || i >= 20)) break;
                        }
                    }
                    s_f_stop(mp);
                }
                s_f_close(mp);
            }
        }
        pthread_mutex_unlock(&g_mp_mutex);

        if (stopped_for_pause || g_local_paused) {
            if (gen == g_music_gen) {
                g_music_playing = 0;
                g_local_paused = 0;
                local_music_write_status(0);
            }
            return NULL;
        }
        if (g_music_stop_req || gen != g_music_gen) break;
        /* 在线故事临时文件与短音效仅单次播放，禁止扫描目录把下一首音效连播 */
        if (strstr(cur_path, "/mnt/udisk/zb_story.") != NULL ||
            strstr(cur_path, "/games_sfx/") != NULL ||
            strstr(cur_path, "woodfish") != NULL) break;

        if (g_local_play_mode == 1) {
            continue; /* 单曲循环 */
        }
        char next_path[384];
        int rc = (g_local_play_mode == 2)
                 ? find_random_audio_in_dir(cur_path, next_path, sizeof(next_path))
                 : find_next_audio_in_dir(cur_path, next_path, sizeof(next_path));
        if (rc != 0 || (g_local_play_mode == 0 && strcmp(next_path, cur_path) == 0)) {
            break;
        }
        snprintf(cur_path, sizeof(cur_path), "%s", next_path);
    }

    if (gen == g_music_gen) {
        g_music_playing = 0;
        g_local_paused = 0;
        local_music_write_status(0);
    }
    return NULL;
}

int platform_music_play_local_from(const char *path, int start_ms)
{
    if (!path || !path[0]) return -1;
    if (strncmp(path, "/mnt/card/", 10) != 0 &&
        strncmp(path, "/mnt/external/", 14) != 0 &&
        strncmp(path, "/mnt/udisk/", 11) != 0)
        return -1;
    if (strstr(path, "..") != NULL || access(path, R_OK) != 0)
        return -1;
    if (mp_api_resolve() != 0) return -1;

    platform_music_stop();
    platform_radio_stop();
    local_music_ctx_t *ctx = (local_music_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx) return -1;
    g_music_stop_req = 0;
    g_music_playing = 1;
    ctx->gen = ++g_music_gen;
    ctx->start_ms = (start_ms > 0) ? start_ms : 0;
    snprintf(ctx->path, sizeof(ctx->path), "%s", path);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, local_music_thread, ctx) != 0) {
        pthread_attr_destroy(&attr);
        free(ctx);
        g_music_playing = 0;
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

int platform_music_play_local(const char *path)
{
    return platform_music_play_local_from(path, 0);
}

int platform_music_pause(void)
{
    if (!g_music_playing || g_local_paused) return 0;
    g_local_pause_req = 1;
    return 0;
}

int platform_music_resume(void)
{
    if (g_music_playing && g_local_paused) {
        g_local_resume_req = 1;
        return 0;
    }
    if (!g_music_playing && g_local_cur_path[0]) {
        g_local_paused = 0;
        return platform_music_play_local(g_local_cur_path);
    }
    return -1;
}

int platform_music_play_local_auto(const char *keyword, char *out_name, size_t out_sz)
{
    static const char *DIRS[3] = {"/mnt/card", "/mnt/external", "/mnt/udisk/music"};
    char first_match[384] = {0};
    char first_name[128] = {0};

    for (int di = 0; di < 3; di++) {
        DIR *d = opendir(DIRS[di]);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char full[384];
            snprintf(full, sizeof(full), "%s/%s", DIRS[di], ent->d_name);
            struct stat st;
            if (stat(full, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                DIR *sd = opendir(full);
                if (sd) {
                    struct dirent *se;
                    while ((se = readdir(sd)) != NULL) {
                        if (!is_audio_file_name(se->d_name)) continue;
                        char subfull[384];
                        snprintf(subfull, sizeof(subfull), "%s/%s", full, se->d_name);
                        if (!first_match[0]) {
                            snprintf(first_match, sizeof(first_match), "%s", subfull);
                            snprintf(first_name, sizeof(first_name), "%s", se->d_name);
                        }
                        if (keyword && keyword[0] && strstr(se->d_name, keyword) != NULL) {
                            if (out_name && out_sz) snprintf(out_name, out_sz, "%s", se->d_name);
                            closedir(sd);
                            closedir(d);
                            return platform_music_play_local(subfull);
                        }
                    }
                    closedir(sd);
                }
            } else if (is_audio_file_name(ent->d_name)) {
                if (!first_match[0]) {
                    snprintf(first_match, sizeof(first_match), "%s", full);
                    snprintf(first_name, sizeof(first_name), "%s", ent->d_name);
                }
                if (keyword && keyword[0] && strstr(ent->d_name, keyword) != NULL) {
                    if (out_name && out_sz) snprintf(out_name, out_sz, "%s", ent->d_name);
                    closedir(d);
                    return platform_music_play_local(full);
                }
            }
        }
        closedir(d);
    }

    if (!first_match[0]) return -1;
    if (out_name && out_sz) snprintf(out_name, out_sz, "%s", first_name);
    return platform_music_play_local(first_match);
}

int platform_music_play_local_next(char *out_name, size_t out_sz)
{
    if (!g_local_cur_path[0]) {
        return platform_music_play_local_auto("", out_name, out_sz);
    }
    char next_path[384];
    int rc = (g_local_play_mode == 2)
             ? find_random_audio_in_dir(g_local_cur_path, next_path, sizeof(next_path))
             : find_next_audio_in_dir(g_local_cur_path, next_path, sizeof(next_path));
    if (rc != 0) {
        return platform_music_play_local_auto("", out_name, out_sz);
    }
    const char *sl = strrchr(next_path, '/');
    if (out_name && out_sz) snprintf(out_name, out_sz, "%s", sl ? (sl + 1) : next_path);
    return platform_music_play_local(next_path);
}

int platform_music_play_local_prev(char *out_name, size_t out_sz)
{
    if (!g_local_cur_path[0]) {
        return platform_music_play_local_auto("", out_name, out_sz);
    }
    char prev_path[384];
    if (find_prev_audio_in_dir(g_local_cur_path, prev_path, sizeof(prev_path)) != 0) {
        return platform_music_play_local_auto("", out_name, out_sz);
    }
    const char *sl = strrchr(prev_path, '/');
    if (out_name && out_sz) snprintf(out_name, out_sz, "%s", sl ? (sl + 1) : prev_path);
    return platform_music_play_local(prev_path);
}


/* ---- 网络电台流（smart_player live:// 通道） ----
 * libsmart_player_api.so ABI（反汇编确认，无 handle，函数内部走 send_service_cmd）:
 *   splayer_open() -> int (start_service("smart_player"))
 *   splayer_set_mode(mode) -> int  (枚举: 1=mnavi 2=sair 3=mqtt 4=bt 5=aimusic 6=linein
 *                                   7=cloudmusic 8=olmedia；2(sair) 走内置 sp_controler 直接播 URL，
 *                                   1(mnavi) 需要台单，单传 set_file 不会出声)
 *   splayer_set_file(url) -> int   (r0=url，长度含'\0'<=1024)
 *   splayer_play() / splayer_stop() / splayer_close() -> int
 *   splayer_set_volume(vol) -> int
 * smart_player 原生 URL 校验支持 live://http:// 与 live://https:// 直播流。
 */
typedef int (*sp_void_fn)(void);
typedef int (*sp_str_fn)(const char *);
typedef int (*sp_int_fn)(int);
typedef int (*sp_buf_fn)(void *);

static void *s_sp_lib = NULL;
static sp_str_fn s_sp_set_file = NULL;
static sp_void_fn s_sp_open = NULL, s_sp_play = NULL, s_sp_stop = NULL, s_sp_close = NULL;
static sp_int_fn s_sp_vol = NULL;
static sp_int_fn s_sp_mode = NULL;
static sp_buf_fn s_sp_get_status = NULL;

static volatile int g_radio_playing = 0;
static volatile int g_radio_stop_req = 0;
static volatile uint32_t g_radio_gen = 0;
static volatile uint32_t g_radio_seq = 0;
static pthread_mutex_t g_radio_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_radio_url[512] = {0};
static char g_radio_name[96] = {0};

static int radio_api_resolve(void)
{
    if (s_sp_set_file)
        return 0;
    s_sp_lib = dlopen("libsmart_player_api.so", RTLD_NOW | RTLD_GLOBAL);
    if (!s_sp_lib)
    {
        PLOG_W("RADIO", "libsmart_player_api.so 加载失败: %s", dlerror());
        return -1;
    }
    s_sp_open = (sp_void_fn)dlsym(s_sp_lib, "splayer_open");
    s_sp_set_file = (sp_str_fn)dlsym(s_sp_lib, "splayer_set_file");
    s_sp_play = (sp_void_fn)dlsym(s_sp_lib, "splayer_play");
    s_sp_stop = (sp_void_fn)dlsym(s_sp_lib, "splayer_stop");
    s_sp_close = (sp_void_fn)dlsym(s_sp_lib, "splayer_close");
    s_sp_vol = (sp_int_fn)dlsym(s_sp_lib, "splayer_set_volume");
    s_sp_mode = (sp_int_fn)dlsym(s_sp_lib, "splayer_set_mode");
    s_sp_get_status = (sp_buf_fn)dlsym(s_sp_lib, "splayer_get_status");
    if (!s_sp_open || !s_sp_set_file || !s_sp_play || !s_sp_stop || !s_sp_close)
    {
        PLOG_W("RADIO", "smart_player API 符号缺失");
        s_sp_set_file = NULL;
        return -1;
    }
    return 0;
}

static void radio_json_escape(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < dst_sz; i++)
    {
        char c = src[i];
        if (c == '"' || c == '\\')
        {
            if (j + 3 >= dst_sz) break;
            dst[j++] = '\\';
        }
        if (c == '\n' || c == '\r') c = ' ';
        dst[j++] = c;
    }
    dst[j] = '\0';
}

static void radio_write_status(const char *state, int playing, uint32_t seq)
{
    char esc[1024];
    radio_json_escape(g_radio_url, esc, sizeof(esc));
    FILE *f = fopen("/tmp/radio_status.json.tmp", "w");
    if (!f) return;
    fprintf(f, "{\"playing\":%s,\"state\":\"%s\",\"url\":\"%s\",\"seq\":%u}\n",
            playing ? "true" : "false", state ? state : "stopped", esc,
            (unsigned int)seq);
    fclose(f);
    rename("/tmp/radio_status.json.tmp", "/tmp/radio_status.json");
}

/* 异步停止的收尾线程: 等拉流线程释放 g_radio_mutex 后再登记 seq。
 * 仅当发起停止时的代数未被更新的播发覆盖时才写, 防止迟到的收尾把新电台的 seq/status 写坏。 */
typedef struct {
    uint32_t seq;
    uint32_t gen;
} radio_stop_req_t;

static void *radio_stop_waiter(void *arg)
{
    radio_stop_req_t req = *(radio_stop_req_t *)arg;
    free(arg);
    pthread_mutex_lock(&g_radio_mutex);
    if (g_radio_gen == req.gen)
        g_radio_seq = req.seq;
    int still_current = (g_radio_gen == req.gen);
    pthread_mutex_unlock(&g_radio_mutex);
    if (still_current)
        radio_write_status("stopped", 0, req.seq);
    return NULL;
}

/* wait_sync=1: 阻塞等拉流线程收尾(抢占播放/工作台 stop 语义, 保证旧线程的 splayer_stop/close
 *               不会误杀随后新起的播放);
 * wait_sync=0: 只登记停止请求并立即返回。2026-12-31 真机: 电台起播期间 smart_player 的单次
 *               IPC 可阻塞约 3s, 唤醒/退出路径同步等待会把响应拖慢 3s(修复前甚至卡住录音线程)。
 *               拉流线程一旦从 IPC 返回即检测到请求并 stop/close, 收尾转后台线程登记。 */
static void radio_do_stop(uint32_t seq, int wait_sync)
{
    g_radio_stop_req = 1;
    g_radio_playing = 0;
    uint32_t gen = ++g_radio_gen;

    if (pthread_mutex_trylock(&g_radio_mutex) == 0)
    {
        g_radio_seq = seq;
        pthread_mutex_unlock(&g_radio_mutex);
        radio_write_status("stopped", 0, seq);
        return;
    }
    if (wait_sync)
    {
        /* 串行等待正在收尾的拉流线程退出（thread 全程持有 g_radio_mutex），
         * 避免旧线程稍后 splayer_stop/close 误杀新起的电台 */
        pthread_mutex_lock(&g_radio_mutex);
        g_radio_seq = seq;
        pthread_mutex_unlock(&g_radio_mutex);
        radio_write_status("stopped", 0, seq);
        return;
    }

    radio_stop_req_t *req = (radio_stop_req_t *)malloc(sizeof(*req));
    pthread_t tid;
    pthread_attr_t attr;
    int spawned = 0;
    if (req)
    {
        req->seq = seq;
        req->gen = gen;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 32 * 1024);
        spawned = (pthread_create(&tid, &attr, radio_stop_waiter, req) == 0);
        pthread_attr_destroy(&attr);
        if (!spawned)
            free(req);
    }
    if (spawned)
    {
        PLOG_I("RADIO", "电台停止请求已登记(拉流线程仍在收尾), 本次唤醒不等待");
        radio_write_status("stopped", 0, seq);
    }
    else
    {
        pthread_mutex_lock(&g_radio_mutex);
        g_radio_seq = seq;
        pthread_mutex_unlock(&g_radio_mutex);
        radio_write_status("stopped", 0, seq);
    }
}

void platform_radio_stop(void)
{
    radio_do_stop(0, 1);
}

void platform_radio_stop_async(void)
{
    radio_do_stop(0, 0);
}

void platform_radio_stop_with_seq(unsigned int seq)
{
    radio_do_stop((uint32_t)seq, 1);
}

int platform_radio_is_playing(void)
{
    return g_radio_playing;
}

static int radio_should_abort(uint32_t gen)
{
    return g_radio_stop_req || gen != g_radio_gen;
}

/* 可被停止请求打断的睡眠（thread 持锁期间也能在 50ms 内响应停止） */
static void radio_sleep(uint32_t gen, int ms)
{
    int waited = 0;
    while (waited < ms)
    {
        if (radio_should_abort(gen)) break;
        usleep(50 * 1000);
        waited += 50;
    }
}

/* ---- 本地 HLS 播放列表代理 ----
 * 原厂 music_player 支持 m3u8，但解析协议相对切片地址(//ls-hw-ot.qtfm.cn/...)
 * 时会拼成 http://ls.qingting.fm//ls-hw... 导致 404；同时 lhttp.qingting.fm
 * 的 mp3 直播流在当前网络只有 3~11KB/s 会频繁断流，而 HLS 切片走 qtfm.cn
 * CDN 速度正常。这里在 127.0.0.1 起一个极简代理：向 ls.qingting.fm 拉取
 * 播放列表，把 // 开头改成 http:// 绝对地址后返回给 music_player；切片仍由
 * 播放器直连 CDN 下载。 */
#define RADIO_PROXY_PORT 19731

static int g_radio_proxy_fd = -1;
static volatile int g_radio_proxy_started = 0;

static int radio_tcp_connect(const char *host, int port, int timeout_ms)
{
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res)
        return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next)
    {
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) continue;
        int flags = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS)
        {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(s, &wfds);
            struct timeval tv;
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            rc = select(s + 1, NULL, &wfds, NULL, &tv);
            if (rc > 0)
            {
                int soerr = 0;
                socklen_t sl = sizeof(soerr);
                getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                if (soerr == 0)
                {
                    fcntl(s, F_SETFL, flags);
                    struct timeval tio;
                    tio.tv_sec = timeout_ms / 1000;
                    tio.tv_usec = (timeout_ms % 1000) * 1000;
                    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tio, sizeof(tio));
                    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tio, sizeof(tio));
                    fd = s;
                    break;
                }
            }
            close(s);
        }
        else if (rc == 0)
        {
            fcntl(s, F_SETFL, flags);
            struct timeval tio;
            tio.tv_sec = timeout_ms / 1000;
            tio.tv_usec = (timeout_ms % 1000) * 1000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tio, sizeof(tio));
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tio, sizeof(tio));
            fd = s;
            break;
        }
        else
        {
            close(s);
        }
    }
    freeaddrinfo(res);
    return fd;
}

static int radio_proxy_fetch_playlist(const char *path, char *out, size_t out_sz)
{
    int fd = radio_tcp_connect("ls.qingting.fm", 80, 4000);
    if (fd < 0) return -1;
    char req[256];
    int rl = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.0\r\nHost: ls.qingting.fm\r\n"
                      "User-Agent: okhttp/3.12\r\nConnection: close\r\n\r\n",
                      path);
    if (rl <= 0 || (size_t)rl >= sizeof(req) || send(fd, req, rl, 0) != rl)
    {
        close(fd);
        return -1;
    }
    char raw[8192];
    size_t total = 0;
    while (total < sizeof(raw) - 1)
    {
        ssize_t n = recv(fd, raw + total, sizeof(raw) - 1 - total, 0);
        if (n > 0) { total += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
    raw[total] = '\0';
    if (total < 16 || strncmp(raw, "HTTP/1.", 7) != 0) return -1;
    char *sp = strchr(raw, ' ');
    if (!sp || atoi(sp + 1) != 200) return -1;
    char *hdr_end = strstr(raw, "\r\n\r\n");
    if (!hdr_end) return -1;
    const char *body = hdr_end + 4;
    const char *p = body;
    const char *end = raw + total;
    size_t j = 0;
    while (p < end)
    {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t len = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (len > 0 && p[len - 1] == '\r') len--;
        size_t rem = out_sz - 1 - j;
        int w;
        if (len >= 2 && p[0] == '/' && p[1] == '/')
            w = snprintf(out + j, rem, "http:%.*s\n", (int)len, p);
        else if (len >= 1 && p[0] == '/')
            w = snprintf(out + j, rem, "http://ls.qingting.fm%.*s\n", (int)len, p);
        else
            w = snprintf(out + j, rem, "%.*s\n", (int)len, p);
        if (w < 0) break;
        if ((size_t)w >= rem) { j = out_sz - 1; break; }
        j += (size_t)w;
        if (!nl) break;
        p = nl + 1;
    }
    out[j] = '\0';
    return j > 0 ? 0 : -1;
}

static void radio_proxy_handle_client(int cfd)
{
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    char rbuf[512];
    ssize_t n = recv(cfd, rbuf, sizeof(rbuf) - 1, 0);
    if (n <= 0) { close(cfd); return; }
    rbuf[n] = '\0';
    char method[8] = {0};
    char path[128] = {0};
    if (sscanf(rbuf, "%7s %127s", method, path) != 2 || strcmp(method, "GET") != 0)
    {
        close(cfd);
        return;
    }
    int valid = (strncmp(path, "/live/", 6) == 0 && strlen(path) <= 96 &&
                 strstr(path, "..") == NULL);
    for (const char *q = path; valid && *q; q++)
    {
        if (!isalnum((unsigned char)*q) && *q != '/' && *q != '.' &&
            *q != '_' && *q != '-')
            valid = 0;
    }
    if (!valid)
    {
        const char *resp = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(cfd, resp, strlen(resp), 0);
        close(cfd);
        return;
    }
    char *body = (char *)malloc(4096);
    if (!body)
    {
        close(cfd);
        return;
    }
    if (radio_proxy_fetch_playlist(path, body, 4096) != 0)
    {
        const char *resp = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(cfd, resp, strlen(resp), 0);
    }
    else
    {
        size_t blen = strlen(body);
        char hdr[256];
        int hl = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\n"
                          "Content-Length: %u\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                          (unsigned int)blen);
        if (hl > 0 && send(cfd, hdr, (size_t)hl, 0) == hl)
            send(cfd, body, blen, 0);
    }
    free(body);
    close(cfd);
}

static void *radio_proxy_client_thread(void *arg)
{
    int cfd = (int)(intptr_t)arg;
    radio_proxy_handle_client(cfd);
    return NULL;
}

static void *radio_proxy_accept_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        int cfd = accept(g_radio_proxy_fd, NULL, NULL);
        if (cfd < 0)
        {
            if (errno == EINTR) continue;
            usleep(100 * 1000);
            continue;
        }
        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 48 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&tid, &attr, radio_proxy_client_thread, (void *)(intptr_t)cfd) != 0)
            close(cfd);
        pthread_attr_destroy(&attr);
    }
    return NULL;
}

static int radio_proxy_start(void)
{
    if (g_radio_proxy_started) return 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RADIO_PROXY_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 8) < 0)
    {
        PLOG_W("RADIO", "HLS 本地代理监听失败: %s", strerror(errno));
        close(fd);
        return -1;
    }
    g_radio_proxy_fd = fd;
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 32 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, radio_proxy_accept_thread, NULL) != 0)
    {
        pthread_attr_destroy(&attr);
        close(fd);
        g_radio_proxy_fd = -1;
        return -1;
    }
    pthread_attr_destroy(&attr);
    g_radio_proxy_started = 1;
    PLOG_I("RADIO", "HLS 本地代理已启动 127.0.0.1:%d", RADIO_PROXY_PORT);
    return 0;
}

static void radio_build_stream_url(const char *url, char *out, size_t out_sz)
{
    const char *prefix = "http://ls.qingting.fm/live/";
    size_t plen = strlen(prefix);
    if (strncmp(url, prefix, plen) == 0)
        snprintf(out, out_sz, "http://127.0.0.1:%d/live/%s", RADIO_PROXY_PORT, url + plen);
    else
        snprintf(out, out_sz, "%s", url);
}

/* 电台拉流主线程：全程持 g_radio_mutex 串行化所有 smart_player 调用。
 * 起播前最多重试 2 次，15s 未真正 playing 视为失败；起播后持续查询
 * smart_player 状态（0=switching 1=file setted 2=playing 3=paused
 * 4=buffering 5=stoped 6=error），断流后自动重开播放器续流。 */
static void *radio_stream_thread(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    char url[512];
    char live_url[560];
    pthread_mutex_lock(&g_radio_mutex);
    if (gen != g_radio_gen || g_radio_stop_req)
    {
        pthread_mutex_unlock(&g_radio_mutex);
        return NULL;
    }
    snprintf(url, sizeof(url), "%s", g_radio_url);
    uint32_t seq = g_radio_seq;
    char stream_url[560];
    radio_build_stream_url(url, stream_url, sizeof(stream_url));
    snprintf(live_url, sizeof(live_url), "live://%s", stream_url);
    if (radio_api_resolve() != 0)
    {
        g_radio_playing = 0;
        pthread_mutex_unlock(&g_radio_mutex);
        radio_write_status("error", 0, seq);
        return NULL;
    }
    PLOG_I("RADIO", "开始拉流: %s (seq=%u)", live_url, (unsigned int)seq);

    int fails = 0;
    int session = 0;
    int ever_played = 0;

    while (!radio_should_abort(gen))
    {
        session++;
        int rc = s_sp_open();
        if (rc < 0)
        {
            PLOG_W("RADIO", "splayer_open 失败 rc=%d", rc);
            goto session_retry;
        }
        /* 关键：smart_player 必须先切到 mode 2(sair)。不切模式时 set_file/play
         * 返回成功但不出声；mode 1(mnavi) 需要台单，单 URL 电台必须走 sair 模式 */
        if (s_sp_mode)
        {
            int mrc = s_sp_mode(2);
            if (session == 1)
                PLOG_I("RADIO", "splayer_set_mode(2) rc=%d", mrc);
            radio_sleep(gen, 80);
            if (radio_should_abort(gen)) goto session_cleanup;
        }
        rc = s_sp_set_file(live_url);
        if (rc < 0)
        {
            PLOG_W("RADIO", "splayer_set_file 失败 rc=%d url=%s", rc, live_url);
            goto session_retry;
        }
        rc = s_sp_play();
        if (rc < 0)
        {
            PLOG_W("RADIO", "splayer_play 失败 rc=%d", rc);
            goto session_retry;
        }

        int seen_playing = 0;
        int last_code = -1;
        int last_c2 = -1;
        int ticks = 0;
        while (!radio_should_abort(gen))
        {
            int code = -1;
            int c2 = -1;
            if (s_sp_get_status)
            {
                uint32_t raw[28];
                memset(raw, 0, sizeof(raw));
                int grc = s_sp_get_status(raw);
                if (grc >= 0)
                {
                    code = (int)raw[1];
                    c2 = (int)raw[2];
                    if (code != last_code || c2 != last_c2 || ticks < 2)
                    {
                        PLOG_I("RADIO", "status rc=%d code=%d c2=%d raw=%u,%u,%u,%u",
                               grc, code, c2, (unsigned)raw[0], (unsigned)raw[1],
                               (unsigned)raw[2], (unsigned)raw[3]);
                        last_code = code;
                        last_c2 = c2;
                    }
                }
            }

            if (!seen_playing)
            {
                if (code == 2)
                {
                    seen_playing = 1;
                    ever_played = 1;
                    fails = 0;
                    g_radio_playing = 1;
                    radio_write_status("playing", 1, seq);
                    PLOG_I("RADIO", "电台起播: %s (seq=%u, %dms)", live_url,
                           (unsigned int)seq, ticks * 300);
                }
                else if (code == 5 || code == 6)
                {
                    PLOG_W("RADIO", "起播前状态异常 code=%d，重试", code);
                    break;
                }
                else if (!s_sp_get_status)
                {
                    /* 旧版本无 get_status 时退回乐观起播 */
                    seen_playing = 1;
                    ever_played = 1;
                    fails = 0;
                    g_radio_playing = 1;
                    radio_write_status("playing", 1, seq);
                }
            }
            else
            {
                if (code == 5 || code == 6)
                {
                    PLOG_W("RADIO", "播放中断 code=%d，准备重连", code);
                    break;
                }
            }
            ticks++;
            if (!seen_playing && ticks * 300 >= 15000)
            {
                PLOG_W("RADIO", "起播超时 15s，重试");
                break;
            }
            radio_sleep(gen, 300);
        }

        if (radio_should_abort(gen)) goto session_cleanup;

        /* 会话异常结束：先报连接中，再停掉当前播放器重开 */
        g_radio_playing = 0;
        radio_write_status("buffering", 0, seq);
        s_sp_stop();
        s_sp_close();
        if (!seen_playing)
            fails++;
        PLOG_W("RADIO", "会话结束 session=%d seen_playing=%d fails=%d", session,
               seen_playing, fails);
        if (fails >= (ever_played ? 4 : 2))
            goto final_error;
        radio_sleep(gen, 1000);
        continue;

session_retry:
        s_sp_stop();
        s_sp_close();
        fails++;
        PLOG_W("RADIO", "起播失败 fails=%d", fails);
        if (fails >= (ever_played ? 4 : 2))
            goto final_error;
        radio_sleep(gen, 1200);
        continue;

session_cleanup:
        s_sp_stop();
        s_sp_close();
        break;
    }

    g_radio_playing = 0;
    pthread_mutex_unlock(&g_radio_mutex);
    PLOG_I("RADIO", "电台停止: %s", url);
    return NULL;

final_error:
    g_radio_playing = 0;
    PLOG_W("RADIO", "电台起播失败，上报 error: %s", live_url);
    pthread_mutex_unlock(&g_radio_mutex);
    radio_write_status("error", 0, seq);
    return NULL;
}

int platform_radio_play(const char *url, unsigned int seq)
{
    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0))
        return -1;
    /* 抢占：停掉本地/在线音乐与上一路电台 */
    platform_music_stop();
    platform_radio_stop();
    if (radio_api_resolve() != 0)
    {
        radio_write_status("error", 0, (uint32_t)seq);
        return -1;
    }
    if (strncmp(url, "http://ls.qingting.fm/live/", strlen("http://ls.qingting.fm/live/")) == 0 && radio_proxy_start() != 0)
    {
        radio_write_status("error", 0, (uint32_t)seq);
        return -1;
    }
    pthread_mutex_lock(&g_radio_mutex);
    snprintf(g_radio_url, sizeof(g_radio_url), "%s", url);
    g_radio_stop_req = 0;
    g_radio_seq = (uint32_t)seq;
    uint32_t gen = ++g_radio_gen;
    pthread_mutex_unlock(&g_radio_mutex);
    radio_write_status("buffering", 0, (uint32_t)seq);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 48 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, radio_stream_thread, (void *)(uintptr_t)gen) != 0)
    {
        pthread_attr_destroy(&attr);
        radio_write_status("error", 0, (uint32_t)seq);
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

/* ---- 优雅关机 ---- */

/**
 * 关机兜底线程：给原生动画链 12s 时窗(关机动画 + manager 杀应用)。
 * 正常关机会经由 manager 杀死本进程，该线程根本活不到执行 system()；
 * 一旦活着执行到说明优雅链路失效，硬关兜底。时窗不宜过短，否则会
 * 在动画播放中途 poweroff -f 打断动画(实测教训)。
 */
static void *shutdown_fallback_thread(void *arg)
{
    (void)arg;
    sleep(12);
    PLOG_W("PW", "优雅关机 12s 未生效, fallback poweroff -f");
    system("poweroff -f");
    return NULL;
}

/* 广播 MSG_SHORTCUT_POWER(63) 子码 200 —— 定时关机到期消息
 * (libsystime __systime_broadcast_msg2(63,200) 同款, P3 §5).
 * launcher 收到后: 先弹"定时关机"提示 msgbox(libcommonui
 * msgbox_proc_sys 0x1aeb8: msg63/子码200 → msgbox(40,5,7), 弹窗为
 * 定时关机链固有 UI, 无法从 sair 侧消除), 随后进关机场景播
 * shut_down.swf 动画, manager 杀应用后断电.
 * 已试路线对比(2026-08-30 实机):
 *   systime_set_timed_shutdown_time(1): 同样弹窗+动画(殊途同归 63,200)
 *   send_async_msg("launcher",[113]): 无弹窗但无动画(直接关)
 * 用户决策: 接受弹窗换取原生动画, 观感代价记录在案. */
int platform_power_shutdown_elegant(void)
{
    char msg[8];
    memset(msg, 0, sizeof(msg));
    *(int *)msg = 63;        /* MSG_SHORTCUT_POWER */
    *(int *)(msg + 4) = 200; /* 子码: 定时关机到期 */
    int ret = broadcast_msg(msg);
    PLOG_I("PW", "已广播 MSG_SHORTCUT_POWER(63,200), 弹窗+动画+关机 (ret=%d)", ret);

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 24 * 1024);
    if (pthread_create(&tid, &attr, shutdown_fallback_thread, NULL) != 0)
        PLOG_W("PW", "fallback 线程创建失败");
    pthread_attr_destroy(&attr);
    return 0;
}

void platform_power_reboot(void)
{
    /* 原生无重启动画链（03 §8.3 仅关机有）；system("reboot") 即等价路径 */
    system("reboot");
}

/* ==================== 在线儿童故事 RSS 拉取与音频播放 ==================== */
typedef struct {
    char url[768];
    int start_ms;
    unsigned int seq;
} story_task_ctx_t;

static volatile unsigned int g_story_fetch_seq = 0;

static void story_write_status(const char *path, unsigned int seq, const char *state)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"seq\":%u,\"state\":\"%s\"}\n", seq, state);
    fclose(f);
    rename(tmp, path);
}

static void *story_fetch_thread(void *arg)
{
    story_task_ctx_t *ctx = (story_task_ctx_t *)arg;
    if (!ctx) return NULL;

    FILE *fp = fopen("/tmp/story_feed.xml.tmp", "wb");
    if (!fp) {
        if (ctx->seq == g_story_fetch_seq)
            story_write_status("/tmp/story_feed_status.json", ctx->seq, "error");
        free(ctx);
        return NULL;
    }
    setvbuf(fp, NULL, _IOFBF, 32768);
    mhttp_sink_t sink = {file_sink_write, fp, 0, 0, 0, "AppleCoreMedia/1.0", 32768};
    int rc = mhttp_fetch_internal(ctx->url, &sink, 12);
    fclose(fp);

    if (ctx->seq != g_story_fetch_seq) {
        unlink("/tmp/story_feed.xml.tmp");
        free(ctx);
        return NULL;
    }

    if (sink.total_written >= 256 && (rc == 0 || sink.total_written >= 32768)) {
        int rrc = rename("/tmp/story_feed.xml.tmp", "/tmp/story_feed.xml");
        story_write_status("/tmp/story_feed_status.json", ctx->seq, rrc == 0 ? "ok" : "error");
        PLOG_I("STORY", "RSS 拉取成功: %zu bytes rename=%d (seq=%u)", sink.total_written, rrc, ctx->seq);
    } else {
        unlink("/tmp/story_feed.xml.tmp");
        story_write_status("/tmp/story_feed_status.json", ctx->seq, "error");
        PLOG_W("STORY", "RSS 拉取失败 rc=%d bytes=%zu", rc, sink.total_written);
    }
    free(ctx);
    return NULL;
}

int platform_story_fetch_rss(const char *url, unsigned int seq)
{
    if (!url || !url[0]) return -1;
    g_story_fetch_seq = seq;
    story_write_status("/tmp/story_feed_status.json", seq, "fetching");

    story_task_ctx_t *ctx = (story_task_ctx_t *)calloc(1, sizeof(story_task_ctx_t));
    if (!ctx) return -1;
    snprintf(ctx->url, sizeof(ctx->url), "%s", url);
    ctx->seq = seq;

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 48 * 1024);
    if (pthread_create(&tid, &attr, story_fetch_thread, ctx) != 0) {
        pthread_attr_destroy(&attr);
        free(ctx);
        story_write_status("/tmp/story_feed_status.json", seq, "error");
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}

static void *story_play_thread(void *arg)
{
    story_task_ctx_t *ctx = (story_task_ctx_t *)arg;
    if (!ctx) return NULL;
    uint32_t my_gen = g_music_gen;

    const char *ext = ".mp3";
    if (strstr(ctx->url, ".m4a") || strstr(ctx->url, ".aac")) ext = ".m4a";
    char story_path[64];
    snprintf(story_path, sizeof(story_path), "/mnt/udisk/zb_story%s", ext);

    FILE *fp = fopen(story_path, "wb");
    if (!fp) {
        story_write_status("/tmp/story_dl_status.json", ctx->seq, "error");
        free(ctx);
        return NULL;
    }
    setvbuf(fp, NULL, _IOFBF, 65536);
    mhttp_sink_t sink = {file_sink_write, fp, 1, my_gen, 0, "AppleCoreMedia/1.0", 0};
    int rc = mhttp_fetch_internal(ctx->url, &sink, 45);
    fclose(fp);

    if (g_music_stop_req || my_gen != g_music_gen) {
        unlink(story_path);
        free(ctx);
        return NULL;
    }
    if (rc != 0 || sink.total_written < 16384) {
        unlink(story_path);
        story_write_status("/tmp/story_dl_status.json", ctx->seq, "error");
        PLOG_W("STORY", "音频下载失败 rc=%d bytes=%zu", rc, sink.total_written);
        free(ctx);
        return NULL;
    }

    story_write_status("/tmp/story_dl_status.json", ctx->seq, "ok");
    PLOG_I("STORY", "音频下载完成: %s (%zu bytes, start=%d)", story_path, sink.total_written, ctx->start_ms);
    platform_music_play_local_from(story_path, ctx->start_ms);
    free(ctx);
    return NULL;
}

int platform_story_play_url(const char *url, int start_ms, unsigned int seq)
{
    if (!url || !url[0]) return -1;
    platform_music_stop();
    platform_radio_stop();
    g_music_stop_req = 0;
    g_music_gen++;
    story_write_status("/tmp/story_dl_status.json", seq, "downloading");

    story_task_ctx_t *ctx = (story_task_ctx_t *)calloc(1, sizeof(story_task_ctx_t));
    if (!ctx) return -1;
    /* 荔枝音频源支持明文 HTTP，优先降级走 HTTP 省去老芯片 TLS 握手耗时与弱网握手超时 */
    if (strncmp(url, "https://cdn.lizhi.fm/", 21) == 0) {
        snprintf(ctx->url, sizeof(ctx->url), "http://%s", url + 8);
    } else {
        snprintf(ctx->url, sizeof(ctx->url), "%s", url);
    }
    ctx->start_ms = start_ms > 0 ? start_ms : 0;
    ctx->seq = seq;

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 48 * 1024);
    if (pthread_create(&tid, &attr, story_play_thread, ctx) != 0) {
        pthread_attr_destroy(&attr);
        free(ctx);
        story_write_status("/tmp/story_dl_status.json", seq, "error");
        return -1;
    }
    pthread_attr_destroy(&attr);
    return 0;
}
