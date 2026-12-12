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
static mp_time_fn s_f_cur;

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
    s_f_cur = (mp_time_fn)dlsym(s_mp_lib, "mp_get_cur_time");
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

/* ---- 设备端原生音乐点播 (酷我公开接口 + libmusic_player_api) ---- */
static volatile int g_music_playing = 0;
static volatile int g_music_stop_req = 0;
static volatile uint32_t g_music_gen = 0;

int platform_music_is_playing(void)
{
    return g_music_playing;
}

void platform_music_stop(void)
{
    g_music_stop_req = 1;
    g_music_gen++;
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

static int extract_json_url(const char *buf, char *out, size_t out_sz)
{
    const char *p = strstr(buf, "\"url\"");
    if (!p)
        return -1;
    p += 5;
    while (*p == ' ' || *p == ':' || *p == '\t')
        p++;
    if (*p != '"')
        return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz)
    {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 8 ? 0 : -1;
}

typedef struct
{
    uint32_t gen;
    char url[512];
    char title[128];
} music_task_ctx_t;

static void *music_play_thread(void *arg)
{
    music_task_ctx_t *ctx = (music_task_ctx_t *)arg;
    g_music_playing = 1;

    /* 1. 下载 MP3 到 /mnt/udisk/zb_music.mp3 (NAND闪存, 不占56MB内存!) */
    const char *song_path = "/mnt/udisk/zb_music.mp3";
    char cmd[700];
    snprintf(cmd, sizeof(cmd),
             "wget -q -T 15 -O %s '%s' >/dev/null 2>&1", song_path, ctx->url);
    PLOG_I("MUSIC", "开始下载歌曲: %s", ctx->title);
    int rc = system(cmd);
    if (rc != 0 || access(song_path, R_OK) != 0 || g_music_stop_req || ctx->gen != g_music_gen)
    {
        PLOG_W("MUSIC", "歌曲下载失败或已取消 (rc=%d)", rc);
        unlink(song_path);
        if (ctx->gen == g_music_gen)
            g_music_playing = 0;
        free(ctx);
        return NULL;
    }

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
        if (!still_speaking && w >= 6)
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
    /* 等 Cleaning 和唤醒冷却彻底走完 */
    for (int w = 0; w < 8 && !g_music_stop_req && ctx->gen == g_music_gen; w++)
        usleep(250 * 1000);

    if (g_music_stop_req || ctx->gen != g_music_gen)
    {
        unlink(song_path);
        if (ctx->gen == g_music_gen)
            g_music_playing = 0;
        free(ctx);
        return NULL;
    }

    /* 4. 通过原生 libmusic_player_api 完整播放 */
    if (mp_api_resolve() == 0)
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

    PLOG_I("MUSIC", "播放结束: %s", ctx->title);
    unlink(song_path);
    if (ctx->gen == g_music_gen)
        g_music_playing = 0;
    free(ctx);
    return NULL;
}

int platform_music_play_song(const char *query, char *out_title, size_t out_title_sz)
{
    if (!query || !query[0])
        return -1;
    if (mp_api_resolve() != 0)
        return -1;

    /* 停掉上一首 */
    platform_music_stop();

    char encoded[384];
    url_encode_utf8(query, encoded, sizeof(encoded));

    char cmd[768];
    snprintf(cmd, sizeof(cmd),
             "wget -q -T 6 -O /tmp/kw_search.txt "
             "'http://search.kuwo.cn/r.s?all=%s&ft=music&itemset=web_2013&client=kt&pn=0&rn=5&rformat=json&encoding=utf8' "
             ">/dev/null 2>&1",
             encoded);
    if (system(cmd) != 0)
    {
        PLOG_W("MUSIC", "酷我搜索失败: %s", query);
        return -1;
    }

    FILE *f = fopen("/tmp/kw_search.txt", "rb");
    if (!f)
        return -1;
    char *sbuf = (char *)malloc(32768);
    if (!sbuf)
    {
        fclose(f);
        return -1;
    }
    size_t n = fread(sbuf, 1, 32767, f);
    sbuf[n] = '\0';
    fclose(f);

    /* 依次尝试前 5 首候选，找到第一个可解析出 MP3 直链的 */
    const char *cursor = strstr(sbuf, "'abslist':[");
    if (!cursor)
        cursor = sbuf;

    char found_url[512] = {0};
    char found_title[128] = {0};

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
            item_end = sbuf + n;

        char rid[64] = {0}, name[96] = {0}, artist[64] = {0};
        extract_single_quoted(item_start, item_end, "MUSICRID", rid, sizeof(rid));
        extract_single_quoted(item_start, item_end, "NAME", name, sizeof(name));
        extract_single_quoted(item_start, item_end, "ARTIST", artist, sizeof(artist));
        cursor = item_end;

        if (!rid[0])
            continue;

        snprintf(cmd, sizeof(cmd),
                 "wget -q -T 5 -O /tmp/kw_url.txt "
                 "'http://antiserver.kuwo.cn/anti.s?type=convert_url3&rid=%s&format=mp3&response=url' "
                 ">/dev/null 2>&1",
                 rid);
        if (system(cmd) != 0)
            continue;

        FILE *uf = fopen("/tmp/kw_url.txt", "rb");
        if (!uf)
            continue;
        char ubuf[1024] = {0};
        size_t un = fread(ubuf, 1, sizeof(ubuf) - 1, uf);
        ubuf[un] = '\0';
        fclose(uf);

        char raw_url[512] = {0};
        if (extract_json_url(ubuf, raw_url, sizeof(raw_url)) == 0 && strstr(raw_url, ".mp3"))
        {
            if (strncmp(raw_url, "https://", 8) == 0)
                snprintf(found_url, sizeof(found_url), "http://%s", raw_url + 8);
            else
                snprintf(found_url, sizeof(found_url), "%s", raw_url);

            if (artist[0])
                snprintf(found_title, sizeof(found_title), "%s - %s", name[0] ? name : query, artist);
            else
                snprintf(found_title, sizeof(found_title), "%s", name[0] ? name : query);
            break;
        }
    }
    free(sbuf);
    unlink("/tmp/kw_search.txt");
    unlink("/tmp/kw_url.txt");

    if (!found_url[0])
    {
        PLOG_W("MUSIC", "未解析到可用MP3直链: %s", query);
        return -1;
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
    pthread_attr_setstacksize(&attr, 64 * 1024);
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
