/**
 * @file mcp_handler.c
 * @brief MCP（Model Context Protocol）处理器实现
 *
 * 实现MCP协议的设备端处理，包括：
 * - 动态加载设备控制库（libmsg_server_api.so）
 * - MCP工具调用处理（获取设备状态、设置音量/亮度、重启/关机等）
 * - IoT指令处理
 * - JSON-RPC协议响应
 * - 系统信息读取（/proc文件系统）
 *
 * 注意：MCP协议中的 "xiaozhi-assistant" 是服务名标识，保留不改
 */

#include "mcp_handler.h"
#include "plog.h"
#include "xiaozhi_config.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <linux/input.h>
#include "platform_power.h"
#include "use_limit.h"
#include "display_ctrl.h"
#include "study_module.h"
#include "reverse/applib_api.h"   /* get_config/set_config/sync_config (libapconfig) */

/* 动态加载符号的宏，加载失败时输出警告日志 */
#define LOAD_SYM(h, name, type)                     \
    do                                              \
    {                                               \
        mcp->name = (type)dlsym(h, #name);          \
        if (!mcp->name)                             \
            PLOG_W("MCP", "符号未找到: %s", #name); \
    } while (0)

/**
 * @brief 初始化MCP处理器
 * @param mcp MCP处理器实例指针
 * @return 0成功，-1失败
 *
 * 动态加载libmsg_server_api.so库并解析所需的函数符号
 */
int mcp_handler_init(mcp_handler_t *mcp)
{
    if (!mcp)
        return -1;
    memset(mcp, 0, sizeof(*mcp));

    /* 动态加载设备控制库 */
    mcp->lib_handle = dlopen("libmsg_server_api.so", RTLD_NOW);
    if (!mcp->lib_handle)
    {
        PLOG_E("MCP", "加载 libmsg_server_api.so 失败: %s", dlerror());
        return -1;
    }

    /* 加载音频控制函数 */
    LOAD_SYM(mcp->lib_handle, sound_set_sys_volume, int (*)(int));
    LOAD_SYM(mcp->lib_handle, sound_get_sys_volume, int (*)(void));
    LOAD_SYM(mcp->lib_handle, sound_set_sys_mute, int (*)(int));
    LOAD_SYM(mcp->lib_handle, sound_is_sys_mute, int (*)(void));

    LOAD_SYM(mcp->lib_handle, power_get_charge_status, int (*)(int *));
    LOAD_SYM(mcp->lib_handle, power_get_battery_cap, int (*)(void));
    LOAD_SYM(mcp->lib_handle, power_get_battery_voltage, int (*)(void));

    /* 加载TTS播放函数 */
    LOAD_SYM(mcp->lib_handle, sound_tts_play, void (*)(int));

    PLOG_I("MCP", "初始化完成，已加载 libmsg_server_api.so");
    return 0;
}

/**
 * @brief 销毁MCP处理器，释放资源
 * @param mcp MCP处理器实例指针
 */
void mcp_handler_destroy(mcp_handler_t *mcp)
{
    if (!mcp)
        return;
    if (mcp->lib_handle)
    {
        dlclose(mcp->lib_handle);
        mcp->lib_handle = NULL;
    }
    PLOG_I("MCP", "已销毁");
}

/**
 * @brief 设置JSON消息发送回调
 * @param mcp MCP处理器实例指针
 * @param send_cb 发送回调函数
 * @param user_data 传递给回调的用户数据
 */
void mcp_handler_set_send_cb(mcp_handler_t *mcp, mcp_send_json_cb_t send_cb, void *user_data)
{
    if (!mcp)
        return;
    mcp->send_json = send_cb;
    mcp->user_data = user_data;
}

/**
 * @brief 从JSON数据中查找指定键的字符串值
 * @param json JSON数据指针
 * @param len JSON数据长度
 * @param key 要查找的键名
 * @param out 输出缓冲区
 * @param out_size 输出缓冲区大小
 * @return 找到返回输出缓冲区指针，未找到返回NULL
 */
static const char *find_string(const char *json, size_t len, const char *key, char *out, int out_size)
{
    char search_key[128];
    snprintf(search_key, sizeof(search_key), "\"%s\"", key);

    const char *p = (const char *)memmem(json, len, search_key, strlen(search_key));
    if (!p)
        return NULL;

    p += strlen(search_key);
    while (p < json + len && (*p == ' ' || *p == ':' || *p == '\t'))
        p++;
    if (p >= json + len || *p != '"')
        return NULL;
    p++;

    /* 提取字符串值，处理转义字符 */
    int i = 0;
    while (p < json + len && *p != '"' && i < out_size - 1)
    {
        if (*p == '\\' && p + 1 < json + len)
        {
            p++;
            switch (*p)
            {
            case 'n':
                out[i++] = '\n';
                break;
            case 'r':
                out[i++] = '\r';
                break;
            case 't':
                out[i++] = '\t';
                break;
            case '"':
                out[i++] = '"';
                break;
            case '\\':
                out[i++] = '\\';
                break;
            default:
                out[i++] = *p;
                break;
            }
        }
        else
        {
            out[i++] = *p;
        }
        p++;
    }
    out[i] = '\0';
    return out;
}

/**
 * @brief 从JSON数据中查找指定键的整数值
 * @param json JSON数据指针
 * @param len JSON数据长度
 * @param key 要查找的键名
 * @param default_val 默认值
 * @return 找到的整数值，未找到返回默认值
 */
static int find_int(const char *json, size_t len, const char *key, int default_val)
{
    char search_key[128];
    snprintf(search_key, sizeof(search_key), "\"%s\"", key);
    const char *p = (const char *)memmem(json, len, search_key, strlen(search_key));
    if (!p)
        return default_val;
    p += strlen(search_key);
    while (p < json + len && (*p == ' ' || *p == ':' || *p == '\t'))
        p++;
    return atoi(p);
}

/**
 * @brief 将文本安全转义为 JSON 字符串内容（防止双引号/换行破坏 JSON）
 */
static size_t mcp_json_escape(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0)
        return 0;
    if (!src)
    {
        dst[0] = '\0';
        return 0;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < dst_sz; i++)
    {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\')
        {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        }
        else if (c == '\n')
        {
            dst[j++] = '\\';
            dst[j++] = 'n';
        }
        else if (c == '\r')
        {
            dst[j++] = '\\';
            dst[j++] = 'r';
        }
        else if (c == '\t')
        {
            dst[j++] = '\\';
            dst[j++] = 't';
        }
        else if (c < 0x20)
        {
            dst[j++] = ' ';
        }
        else
        {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
    return j;
}

/**
 * @brief 发送MCP成功响应
 * @param mcp MCP处理器实例指针
 * @param id 请求ID
 * @param text 响应文本内容
 */
static void send_mcp_response(mcp_handler_t *mcp, int64_t id, const char *text)
{
    if (!mcp->send_json)
        return;

    char escaped[1536];
    mcp_json_escape(text, escaped, sizeof(escaped));

    char json[2048];
    int n = snprintf(json, sizeof(json),
                     "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"%s\"}]}}}",
                     (long long)id, escaped);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(json))
        n = (int)sizeof(json) - 1;

    mcp->send_json(json, n, mcp->user_data);
}

/**
 * @brief 发送MCP错误响应
 * @param mcp MCP处理器实例指针
 * @param id 请求ID
 * @param code 错误码
 * @param message 错误消息
 */
static void send_mcp_error(mcp_handler_t *mcp, int64_t id, int code, const char *message)
{
    if (!mcp->send_json)
        return;

    char escaped[768];
    mcp_json_escape(message, escaped, sizeof(escaped));

    char json[1024];
    int n = snprintf(json, sizeof(json),
                     "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,\"error\":{\"code\":%d,\"message\":\"%s\"}}}",
                     (long long)id, code, escaped);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(json))
        n = (int)sizeof(json) - 1;

    mcp->send_json(json, n, mcp->user_data);
}

/**
 * @brief 从/proc文件中读取指定键的整数值
 * @param path /proc文件路径
 * @param key 要查找的键名
 * @return 找到的整数值，未找到返回-1
 */
static int read_proc_int(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    int val = -1;
    while (fgets(line, sizeof(line), f))
    {
        if (strstr(line, key) == line)
        {
            char *p = line + strlen(key);
            while (*p == ' ' || *p == ':')
                p++;
            val = atoi(p);
            break;
        }
    }
    fclose(f);
    return val;
}

static int inject_key_event(int key_code)
{
    int fd = open("/dev/input/event2", O_WRONLY | O_NONBLOCK);
    if (fd < 0)
    {
        PLOG_W("MCP", "inject_key: 打开/dev/input/event2失败: %m");
        return -1;
    }
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_KEY;
    ev.code = key_code;
    ev.value = 1;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_KEY;
    ev.code = key_code;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    memset(&ev, 0, sizeof(ev));
    gettimeofday(&ev.time, NULL);
    ev.type = EV_SYN;
    ev.code = SYN_REPORT;
    ev.value = 0;
    write(fd, &ev, sizeof(ev));
    close(fd);
    return 0;
}

static int inject_key_repeat(int key_code, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (inject_key_event(key_code) < 0)
            return -1;
        if (i < count - 1)
            usleep(80000);
    }
    PLOG_I("MCP", "inject_key_repeat: code=%d count=%d", key_code, count);
    return 0;
}

static int exec_tool(mcp_handler_t *mcp, const char *name, const char *args_json, size_t args_len, char *result, int result_size)
{
    /* 获取设备状态：音量、亮度、充电状态、电池、CPU负载、内存 */
    if (strcmp(name, "self.get_device_status") == 0)
    {
        int vol = 0, charge_st = 0, battery = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        int mem_total = read_proc_int("/proc/meminfo", "MemTotal");
        int mem_free = read_proc_int("/proc/meminfo", "MemFree");
        int cached = read_proc_int("/proc/meminfo", "Cached");

        char loadbuf[64] = "";
        FILE *lf = fopen("/proc/loadavg", "r");
        if (lf)
        {
            fgets(loadbuf, sizeof(loadbuf), lf);
            fclose(lf);
        }
        char *sp = strchr(loadbuf, ' ');
        if (sp)
            *sp = '\0';

        int mem_used_kb = (mem_total > 0 && mem_free >= 0) ? (mem_total - mem_free - (cached > 0 ? cached : 0)) : 0;
        int vol_pct = (vol >= 0 && vol <= 40) ? vol * 100 / 40 : 0;

        snprintf(result, result_size,
                 "volume=%d%% charging=%s battery=%d%% cpu_load=%s mem_used=%dKB mem_free=%dKB mem_total=%dKB",
                 vol_pct, charge_st ? "yes" : "no", battery,
                 loadbuf[0] ? loadbuf : "N/A",
                 mem_used_kb, mem_free >= 0 ? mem_free : 0, mem_total >= 0 ? mem_total : 0);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_up") == 0)
    {
        int vol = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        int steps = (vol < 40) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLUP, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol < 40)
        {
            mcp->sound_set_sys_volume(vol + 2);
            PLOG_I("MCP", "volume_up: 按键注入失败, 后备sound_set %d->%d", vol, vol + 2);
        }
        else
        {
            PLOG_I("MCP", "volume_up: 按键注入%d步 (vol=%d)", steps, vol);
        }
        snprintf(result, result_size, "volume up (%d->%d)", vol, vol < 40 ? vol + 2 : vol);
        return 0;
    }

    if (strcmp(name, "self.audio_speaker.volume_down") == 0)
    {
        int vol = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        int steps = (vol > 0) ? 2 : 0;
        int ret = -1;
        if (steps > 0)
            ret = inject_key_repeat(INJECT_KEY_VOLDOWN, steps);
        if (ret < 0 && mcp->sound_set_sys_volume && vol > 0)
        {
            mcp->sound_set_sys_volume(vol - 2);
            PLOG_I("MCP", "volume_down: 按键注入失败, 后备sound_set %d->%d", vol, vol - 2);
        }
        else
        {
            PLOG_I("MCP", "volume_down: 按键注入%d步 (vol=%d)", steps, vol);
        }
        snprintf(result, result_size, "volume down (%d->%d)", vol, vol > 0 ? vol - 2 : vol);
        return 0;
    }

    if (strcmp(name, "self.reboot") == 0)
    {
        snprintf(result, result_size, "rebooting");
        PLOG_I("MCP", "收到重启请求");
        platform_power_reboot();
        return 0;
    }

    /* 关机 */
    if (strcmp(name, "self.poweroff") == 0)
    {
        /* Q4/R-03: 走原生 MSG_SHORTCUT_POWER 动画关机链(P3/M1 §8), 弃 system("poweroff")
         * 注: 不播任何预置语音——原生关机动画链零播报(launcher 反汇编实证),
         * 旧代码误调 sound_tts_play(10), 而 id=10 实为低电提醒语音
         * "小主人我快没电了"(Package.dat/tts_10.mp3, 5.8s), 关机时会
         * 误播低电提醒(2026-08-30 实机实测) */
        snprintf(result, result_size, "powering off");
        PLOG_I("MCP", "收到关机请求");
        platform_power_shutdown_elegant();
        return 0;
    }

    /* 每日使用时长状态（§四, 只读; 配置键真库接口为 get_config(C1 §5)） */
    if (strcmp(name, "self.limit_info") == 0)
    {
        long spent = use_limit_spent_sec();
        int locked = use_limit_is_locked();
        int enable = use_limit_get_enable();
        int minutes = use_limit_get_minutes();
        long delay = use_limit_delay_until();

        if (!enable)
        {
            snprintf(result, result_size,
                     "今日已使用%d分钟。每日使用时长限制当前未开启。",
                     (int)(spent / 60));
        }
        else if (locked)
        {
            snprintf(result, result_size,
                     "今日使用时长已用完，已使用%d分钟，上限%d分钟，现在是锁定状态。",
                     (int)(spent / 60), minutes);
        }
        else if (minutes > 0)
        {
            long remain = (long)minutes * 60 - spent;
            if (remain < 0)
                remain = 0; /* 延迟窗口内: 已超限但豁免中 */
            snprintf(result, result_size,
                     "今日已使用%d分钟，上限%d分钟，还剩%d分钟%s。",
                     (int)(spent / 60), minutes, (int)(remain / 60),
                     delay > 0 ? "（临时延长中）" : "");
        }
        else
        {
            snprintf(result, result_size,
                     "今日已使用%d分钟。每日使用时长限制未设置上限。",
                     (int)(spent / 60));
        }
        /* 时段限制状态附加 */
        if (use_limit_out_of_span())
        {
            int nlen = strlen(result);
            snprintf(result + nlen, result_size - nlen, "现在不在允许使用的时段哦。");
        }
        PLOG_I("MCP", "limit_info: enable=%d min=%d spent=%lds locked=%d",
               enable, minutes, spent, locked);
        return 0;
    }

    /* 每日时长临时延迟: "再延长10分钟" (名字后缀带分钟数, 同 screen_off_set 模式)
     * 家长开关 USE_LIMIT_DELAY_TOOL 控制, 默认关闭(防孩子语音绕过限制) */
    if (strncmp(name, "self.limit_delay ", 18) == 0)
    {
        if (!use_limit_delay_tool_enabled())
        {
            snprintf(result, result_size,
                     "延长使用时间的功能没有开启，请让爸爸妈妈在设置里打开哦");
            PLOG_I("MCP", "limit_delay 被拒: 语音延迟工具未开启");
            return 0;
        }
        int mins = atoi(name + 18);
        if (mins <= 0 || mins > 720)
        {
            snprintf(result, result_size, "延长时间须为1到720分钟");
            return 0;
        }
        long until = use_limit_request_delay(mins);
        (void)until;
        snprintf(result, result_size,
                 "好的，已延长使用时间%d分钟", mins);
        PLOG_I("MCP", "limit_delay %d分钟, 到期epoch=%ld", mins, until);
        return 0;
    }

    /* 主动息屏: 立即灭屏, 交流不受影响(§八③延伸, 2026-08-30) */
    if (strcmp(name, "self.screen_off_now") == 0)
    {
        int r = display_ctrl_manual_off();
        snprintf(result, result_size,
                 r == 0 ? "好的，屏幕已关闭，随时可以聊天" : "屏幕当前已是关闭状态");
        PLOG_I("MCP", "screen_off_now: ret=%d", r);
        return 0;
    }

    /* 主动亮屏: 手动息屏后语音唤醒屏幕(2026-08-30) */
    if (strcmp(name, "self.screen_on_now") == 0)
    {
        int r = display_ctrl_manual_on();
        snprintf(result, result_size,
                 r == 0 ? "好的，屏幕已打开" : "屏幕现在就是亮着的");
        PLOG_I("MCP", "screen_on_now: ret=%d", r);
        return 0;
    }

    /* 会话域息屏秒数设置（§八③, 形如 "self.screen_off_set 30"） */
    if (strncmp(name, "self.screen_off_set ", 20) == 0)
    {
        extern void display_ctrl_reload_config(void);
        int sec = atoi(name + 20);
        if (sec < 0) sec = 0;
        char _v[16];
        snprintf(_v, sizeof(_v), "%d", sec);
        set_config("SCREEN_OFF_IDLE_SEC", _v, strlen(_v));
        sync_config();
        display_ctrl_reload_config();
        snprintf(result, result_size, "screen-off idle seconds = %d%s",
                 sec, sec > 0 ? "" : " (disabled)");
        PLOG_I("MCP", "screen_off_set(%d)", sec);
        return 0;
    }

    /* 获取系统信息 */
    if (strcmp(name, "self.get_system_info") == 0)
    {
        int vol = 0, charge_st = 0, battery = 0;
        if (mcp->sound_get_sys_volume)
            vol = mcp->sound_get_sys_volume();
        if (mcp->power_get_charge_status)
            mcp->power_get_charge_status(&charge_st);
        if (mcp->power_get_battery_cap)
            battery = mcp->power_get_battery_cap();

        snprintf(result, result_size,
                 "xiaozhi-assistant P5 | vol=%d/40 chg=%d bat=%d%%",
                 vol, charge_st, battery);
        return 0;
    }

    /* 清理垃圾文件和缓存 */
    if (strcmp(name, "self.clean_junk") == 0)
    {
        int freed_kb = 0;

        /* 清理/tmp目录下的日志和临时文件 */
        DIR *d = opendir("/tmp");
        if (d)
        {
            struct dirent *ent;
            char path[320];
            while ((ent = readdir(d)) != NULL)
            {
                if (ent->d_name[0] == '.')
                    continue;
                if (strstr(ent->d_name, "log.") || strstr(ent->d_name, ".log") ||
                    strstr(ent->d_name, ".tmp") || strstr(ent->d_name, ".bak") ||
                    strstr(ent->d_name, "core."))
                {
                    snprintf(path, sizeof(path), "/tmp/%s", ent->d_name);
                    struct stat st;
                    if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    {
                        freed_kb += (int)(st.st_size / 1024);
                        unlink(path);
                        PLOG_I("MCP", "已清理 %s (%lld 字节)", path, (long long)st.st_size);
                    }
                }
            }
            closedir(d);
        }

        /* 释放系统页面缓存 */
        int mem_free_before = read_proc_int("/proc/meminfo", "MemFree");

        system("echo 3 > /proc/sys/vm/drop_caches 2>/dev/null");

        int mem_free_after = read_proc_int("/proc/meminfo", "MemFree");
        int reclaimed = (mem_free_after >= 0 && mem_free_before >= 0) ? (mem_free_after - mem_free_before) : 0;

        snprintf(result, result_size,
                 "cleaned %dKB from tmp files, cache dropped, mem reclaimed ~%dKB",
                 freed_kb, reclaimed > 0 ? reclaimed : 0);
        return 0;
    }

    /* 设备端免费点歌 (多音源 + 原生 music_player) */
    if (strcmp(name, "self.music.play_song") == 0)
    {
        char song[128] = {0};
        char singer[64] = {0};
        find_string(args_json, args_len, "song", song, sizeof(song));
        if (song[0] == '\0')
            find_string(args_json, args_len, "query", song, sizeof(song));
        find_string(args_json, args_len, "singer", singer, sizeof(singer));
        if (singer[0] == '\0')
            find_string(args_json, args_len, "artist", singer, sizeof(singer));
        if (song[0] == '\0')
        {
            snprintf(result, result_size, "NOT_FOUND: missing song name. Tell the user you didn't catch which song they want.");
            return 0;
        }
        char title[128] = {0};
        extern int platform_music_play_song(const char *query, const char *singer, char *out_title, size_t out_title_sz);
        int rc = platform_music_play_song(song, singer, title, sizeof(title));
        if (rc == 0)
        {
            snprintf(result, result_size,
                     "Playing '%s' on device speaker now. Reply in one short cheerful sentence and stop talking so the song plays.",
                     title);
            return 0;
        }
        if (rc == -3)
        {
            snprintf(result, result_size,
                     "NOT_FOUND(COPYRIGHT): '%s' has no full licensed version available on free music sources. "
                     "Reply in one short honest Chinese sentence: this song cannot be played because of copyright restrictions, and it is NOT playing. Never pretend it is playing or play a cover instead.",
                     title[0] ? title : song);
            return 0;
        }
        if (rc == -2)
        {
            snprintf(result, result_size,
                     "NOT_FOUND: no matching song found for '%s'. "
                     "Reply in one short honest Chinese sentence that you couldn't find this song, and it is NOT playing. Never pretend it is playing.",
                     title[0] ? title : song);
            return 0;
        }
        snprintf(result, result_size,
                 "NOT_FOUND: failed to play '%s'. Reply in one short honest Chinese sentence that it could not be played.",
                 song);
        return 0;
    }

    if (strcmp(name, "self.music.stop") == 0)
    {
        platform_music_stop();
        snprintf(result, result_size, "music stopped");
        return 0;
    }

    /* 小学必学汉字学习 + 本地精准账本 (self.study.hanzi) */
    if (strcmp(name, "self.study.hanzi") == 0)
    {
        char action[32] = {0};
        char ch[32] = {0};
        char pinyin[64] = {0};
        char words[128] = {0};
        char hint[192] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        find_string(args_json, args_len, "char", ch, sizeof(ch));
        find_string(args_json, args_len, "pinyin", pinyin, sizeof(pinyin));
        find_string(args_json, args_len, "words", words, sizeof(words));
        find_string(args_json, args_len, "hint", hint, sizeof(hint));
        int quiz = (int)find_int(args_json, args_len, "quiz", 0);
        return study_hanzi_exec(action, ch, pinyin, words, hint, quiz, result, result_size);
    }

    /* 20 以内数学启蒙 & 凑十法十格阵可视化 (self.study.math) */
    if (strcmp(name, "self.study.math") == 0)
    {
        char action[32] = {0};
        char op[8] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        find_string(args_json, args_len, "op", op, sizeof(op));
        int a = (int)find_int(args_json, args_len, "a", -1);
        int b = (int)find_int(args_json, args_len, "b", -1);
        int hint = (int)find_int(args_json, args_len, "hint", 0);
        return study_math_exec(action, a, b, op, hint, result, result_size);
    }

    /* 小学必背古诗可视化跟背 & 接龙翻牌 (self.study.poem) */
    if (strcmp(name, "self.study.poem") == 0)
    {
        char action[32] = {0};
        char title[64] = {0};
        char author[64] = {0};
        char lines[320] = {0};
        char meaning[192] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        find_string(args_json, args_len, "title", title, sizeof(title));
        find_string(args_json, args_len, "author", author, sizeof(author));
        find_string(args_json, args_len, "lines", lines, sizeof(lines));
        find_string(args_json, args_len, "meaning", meaning, sizeof(meaning));
        int hl = (int)find_int(args_json, args_len, "highlight", 1);
        int rev = (int)find_int(args_json, args_len, "reveal", -1);
        return study_poem_exec(action, title, author, lines, meaning, hl, rev, result, result_size);
    }

    /* 小学英语课标分级单词卡 (self.study.english) */
    if (strcmp(name, "self.study.english") == 0)
    {
        char action[32] = {0};
        char word[48] = {0};
        char level[16] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        find_string(args_json, args_len, "word", word, sizeof(word));
        find_string(args_json, args_len, "level", level, sizeof(level));
        int quiz = (int)find_int(args_json, args_len, "quiz", 0);
        return study_english_exec(action, word, level, quiz, result, result_size);
    }

    /* TF卡/本地音乐播放 (self.local_music) */
    if (strcmp(name, "self.local_music") == 0)
    {
        char action[16] = {0};
        char keyword[128] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        find_string(args_json, args_len, "keyword", keyword, sizeof(keyword));
        if (strcmp(action, "stop") == 0) {
            extern void platform_music_stop(void);
            platform_music_stop();
            snprintf(result, result_size, "已停止本地音乐播放。");
            return 0;
        }
        if (strcmp(action, "prev") == 0) {
            char picked[128] = {0};
            extern int platform_music_play_local_prev(char *out_name, size_t out_sz);
            if (platform_music_play_local_prev(picked, sizeof(picked)) == 0) {
                snprintf(result, result_size, "已切换到上一首本地音乐：%s。", picked);
                return 0;
            }
            snprintf(result, result_size, "未在TF卡或机身music目录找到音频文件。");
            return 0;
        }
        if (strcmp(action, "next") == 0) {
            char picked[128] = {0};
            extern int platform_music_play_local_next(char *out_name, size_t out_sz);
            if (platform_music_play_local_next(picked, sizeof(picked)) == 0) {
                snprintf(result, result_size, "已切换到下一首本地音乐：%s。", picked);
                return 0;
            }
            snprintf(result, result_size, "未在TF卡或机身music目录找到音频文件。");
            return 0;
        }
        char picked[128] = {0};
        extern int platform_music_play_local_auto(const char *kw, char *out_name, size_t out_sz);
        if (platform_music_play_local_auto(keyword, picked, sizeof(picked)) == 0) {
            snprintf(result, result_size, "正在播放本地音乐：%s（播完自动顺播下一首）。", picked);
            return 0;
        }
        snprintf(result, result_size, "未在TF卡或机身music目录找到音频文件，请先插入拷有MP3的TF卡。");
        return 0;
    }

    /* 番茄钟 / 倒计时 / 正计时双向语音联动 (/tmp/timer_cmd.json & /tmp/timer_state.json) */
    if (strcmp(name, "self.timer.control") == 0)
    {
        char action[24] = {0};
        char mode[24] = {0};
        char label[48] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        find_string(args_json, args_len, "mode", mode, sizeof(mode));
        find_string(args_json, args_len, "label", label, sizeof(label));
        int minutes = find_int(args_json, args_len, "minutes", -1);
        int seconds = find_int(args_json, args_len, "seconds", -1);
        if (!action[0]) snprintf(action, sizeof(action), "status");
        for (char *p = label; *p; p++)
            if (*p == '"' || *p == '\\' || *p == '\r' || *p == '\n') *p = ' ';

        if (strcmp(action, "status") == 0)
        {
            FILE *sf = fopen("/tmp/timer_state.json", "r");
            if (!sf)
            {
                snprintf(result, result_size, "当前没有运行中的番茄钟或计时器");
                return 0;
            }
            char sbuf[512] = {0};
            size_t sn = fread(sbuf, 1, sizeof(sbuf) - 1, sf);
            fclose(sf);
            char sm[24] = {0}, ss[24] = {0}, sl[48] = {0};
            find_string(sbuf, sn, "mode", sm, sizeof(sm));
            find_string(sbuf, sn, "state", ss, sizeof(ss));
            find_string(sbuf, sn, "label", sl, sizeof(sl));
            int rem = find_int(sbuf, sn, "remaining_sec", 0);
            int ela = find_int(sbuf, sn, "elapsed_sec", 0);
            int brk = find_int(sbuf, sn, "is_break", 0);
            int pomos = find_int(sbuf, sn, "today_pomos", 0);
            const char *mname = (strcmp(sm, "pomodoro") == 0) ? (brk ? "护眼休息" : "番茄专注") :
                                (strcmp(sm, "countdown") == 0) ? "倒计时" : "正计时";
            if (strcmp(ss, "idle") == 0)
            {
                snprintf(result, result_size, "当前没有运行中的计时器，今日已完成 %d 个番茄专注", pomos);
            }
            else if (strcmp(sm, "stopwatch") == 0)
            {
                snprintf(result, result_size, "%s(%s)：已计时 %d 分 %d 秒",
                         mname, strcmp(ss, "paused") == 0 ? "已暂停" : "进行中", ela / 60, ela % 60);
            }
            else
            {
                snprintf(result, result_size, "%s%s%s(%s)：剩余 %d 分 %d 秒，今日已完成 %d 个番茄",
                         mname, sl[0] ? "·" : "", sl,
                         strcmp(ss, "paused") == 0 ? "已暂停" : (strcmp(ss, "finished") == 0 ? "已完成" : "进行中"),
                         rem / 60, rem % 60, pomos);
            }
            return 0;
        }

        if (strcmp(action, "start") == 0 && !mode[0])
        {
            snprintf(mode, sizeof(mode), (minutes > 0 || seconds > 0) ? "countdown" : "pomodoro");
        }
        FILE *cf = fopen("/tmp/timer_cmd.json.tmp", "w");
        if (!cf)
        {
            snprintf(result, result_size, "failed to write timer command");
            return 0;
        }
        fprintf(cf, "{\"action\":\"%s\",\"mode\":\"%s\",\"minutes\":%d,\"seconds\":%d,\"label\":\"%s\"}\n",
                action, mode, minutes, seconds, label);
        fflush(cf);
        fclose(cf);
        rename("/tmp/timer_cmd.json.tmp", "/tmp/timer_cmd.json");

        if (strcmp(action, "start") == 0)
        {
            if (strcmp(mode, "pomodoro") == 0)
                snprintf(result, result_size, "已在屏幕上开启 %d 分钟番茄专注，结束后会自动提醒并奖励金星",
                         (minutes >= 1 && minutes <= 90) ? minutes : 25);
            else if (strcmp(mode, "stopwatch") == 0)
                snprintf(result, result_size, "已在屏幕上开始正计时");
            else
            {
                int tot = (minutes > 0 ? minutes * 60 : 0) + (seconds > 0 ? seconds : 0);
                if (tot < 10) tot = 300;
                snprintf(result, result_size, "已在屏幕上开启 %d 分 %d 秒倒计时%s%s，到点会自动语音提醒",
                         tot / 60, tot % 60, label[0] ? "：" : "", label);
            }
        }
        else if (strcmp(action, "pause") == 0)
            snprintf(result, result_size, "已暂停当前计时器");
        else if (strcmp(action, "resume") == 0)
            snprintf(result, result_size, "已继续当前计时器");
        else if (strcmp(action, "break") == 0)
            snprintf(result, result_size, "已开启 %d 分钟护眼休息倒计时", (minutes >= 1 && minutes <= 30) ? minutes : 5);
        else
            snprintf(result, result_size, "已停止并重置计时器");
        return 0;
    }

    /* 设备端本地闹钟 (/var/upgrade/alarms.conf: HH:MM|repeat|label) */
    if (strcmp(name, "self.alarm.set") == 0)
    {
        int hour = find_int(args_json, args_len, "hour", -1);
        int minute = find_int(args_json, args_len, "minute", -1);
        int delay_min = find_int(args_json, args_len, "delay_minutes", -1);
        char repeat[16] = {0};
        char label[64] = {0};
        find_string(args_json, args_len, "repeat", repeat, sizeof(repeat));
        find_string(args_json, args_len, "label", label, sizeof(label));
        if (strcmp(repeat, "daily") != 0 && strcmp(repeat, "workday") != 0)
            snprintf(repeat, sizeof(repeat), "once");
        if (!label[0])
            snprintf(label, sizeof(label), "闹钟");
        /* 清理 label 中的分隔符和换行 */
        for (char *p = label; *p; p++)
            if (*p == '|' || *p == '\r' || *p == '\n') *p = ' ';

        if (delay_min > 0 && delay_min <= 1440)
        {
            time_t target = time(NULL) + (time_t)delay_min * 60;
            struct tm tm_t;
            FILE *tf = fopen("/tmp/bj_time_offset", "r");
            if (tf)
            {
                long off = 0;
                if (fscanf(tf, "%ld", &off) == 1)
                {
                    time_t bj = target + off;
                    gmtime_r(&bj, &tm_t);
                }
                else
                {
                    localtime_r(&target, &tm_t);
                }
                fclose(tf);
            }
            else
            {
                localtime_r(&target, &tm_t);
            }
            hour = tm_t.tm_hour;
            minute = tm_t.tm_min;
            snprintf(repeat, sizeof(repeat), "once");
        }
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
        {
            snprintf(result, result_size, "invalid alarm time");
            return -1;
        }

        char lines[10][128];
        int count = 0;
        char new_key[16];
        snprintf(new_key, sizeof(new_key), "%02d:%02d|", hour, minute);

        FILE *rf = fopen("/var/upgrade/alarms.conf", "r");
        if (rf)
        {
            char lbuf[128];
            while (fgets(lbuf, sizeof(lbuf), rf) && count < 8)
            {
                char *nl = strpbrk(lbuf, "\r\n");
                if (nl) *nl = '\0';
                if (strlen(lbuf) < 6) continue;
                /* 同时间去重覆盖 */
                if (strncmp(lbuf, new_key, 6) == 0) continue;
                snprintf(lines[count++], sizeof(lines[0]), "%s", lbuf);
            }
            fclose(rf);
        }
        if (count >= 8) count = 7;
        snprintf(lines[count++], sizeof(lines[0]), "%02d:%02d|%s|%s", hour, minute, repeat, label);

        FILE *wf = fopen("/var/upgrade/alarms.conf.tmp", "w");
        if (!wf)
        {
            snprintf(result, result_size, "failed to save alarm");
            return -1;
        }
        for (int i = 0; i < count; i++)
            fprintf(wf, "%s\n", lines[i]);
        fclose(wf);
        rename("/var/upgrade/alarms.conf.tmp", "/var/upgrade/alarms.conf");

        snprintf(result, result_size, "Alarm set for %02d:%02d (%s) - %s", hour, minute, repeat, label);
        return 0;
    }

    if (strcmp(name, "self.alarm.manage") == 0)
    {
        char action[16] = {0};
        find_string(args_json, args_len, "action", action, sizeof(action));
        if (strcmp(action, "clear") == 0)
        {
            unlink("/var/upgrade/alarms.conf");
            snprintf(result, result_size, "All alarms cleared");
            return 0;
        }
        if (strcmp(action, "cancel") == 0)
        {
            int hour = find_int(args_json, args_len, "hour", -1);
            int minute = find_int(args_json, args_len, "minute", -1);
            char lines[10][128];
            int count = 0, removed = 0;
            char key[16] = {0};
            if (hour >= 0 && minute >= 0)
                snprintf(key, sizeof(key), "%02d:%02d|", hour, minute);

            FILE *rf = fopen("/var/upgrade/alarms.conf", "r");
            if (rf)
            {
                char lbuf[128];
                while (fgets(lbuf, sizeof(lbuf), rf) && count < 8)
                {
                    char *nl = strpbrk(lbuf, "\r\n");
                    if (nl) *nl = '\0';
                    if (strlen(lbuf) < 6) continue;
                    if (key[0] && strncmp(lbuf, key, 6) == 0)
                    {
                        removed++;
                        continue;
                    }
                    snprintf(lines[count++], sizeof(lines[0]), "%s", lbuf);
                }
                fclose(rf);
            }
            if (!key[0] && count > 0)
            {
                count--;
                removed = 1;
            }
            if (count == 0)
            {
                unlink("/var/upgrade/alarms.conf");
            }
            else
            {
                FILE *wf = fopen("/var/upgrade/alarms.conf.tmp", "w");
                if (wf)
                {
                    for (int i = 0; i < count; i++)
                        fprintf(wf, "%s\n", lines[i]);
                    fclose(wf);
                    rename("/var/upgrade/alarms.conf.tmp", "/var/upgrade/alarms.conf");
                }
            }
            snprintf(result, result_size, removed ? "Alarm cancelled" : "No matching alarm found");
            return 0;
        }
        /* 默认 list */
        FILE *rf = fopen("/var/upgrade/alarms.conf", "r");
        if (!rf)
        {
            snprintf(result, result_size, "No alarms set");
            return 0;
        }
        char out[240] = "Alarms: ";
        char lbuf[128];
        int cnt = 0;
        while (fgets(lbuf, sizeof(lbuf), rf))
        {
            char *nl = strpbrk(lbuf, "\r\n");
            if (nl) *nl = '\0';
            if (strlen(lbuf) < 6) continue;
            if (cnt > 0 && strlen(out) + 2 < sizeof(out)) strcat(out, "; ");
            strncat(out, lbuf, sizeof(out) - strlen(out) - 1);
            cnt++;
        }
        fclose(rf);
        snprintf(result, result_size, "%s", cnt > 0 ? out : "No alarms set");
        return 0;
    }

    /* 列出所有可用的MCP工具 */
    if (strcmp(name, "self.get_mcp_tools") == 0)
    {
        snprintf(result, result_size,
                 "Available MCP tools: "
                 "1.self.get_device_status - Get device status (volume%%,battery,CPU,memory); "
                 "2.self.audio_speaker.volume_up - Increase volume by one step (shows native volume bar); "
                 "3.self.audio_speaker.volume_down - Decrease volume by one step (shows native volume bar); "
                 "4.self.get_system_info - Get system info; "
                 "5.self.clean_junk - Clean temp files and drop caches; "
                 "6.self.get_mcp_tools - List all MCP tools; "
                 "7.self.reboot - Restart device, ONLY for explicit 重启/重新启动 requests (user only); "
                 "8.self.poweroff - Power off / shut down, for 关机/关闭/不玩了 requests, native shutdown animation (user only); "
                 "9.self.limit_info - Ask today's usage time (今日已用/上限/剩余); "
                 "10.self.limit_delay N - Extend usage time N minutes when daily limit reached (再延长N分钟); "
                 "11.self.screen_off_set N - Set screen-off idle seconds (0=off); "
                 "12.self.screen_off_now - Turn off screen immediately, voice chat continues; "
                 "13.self.screen_on_now - Turn screen back on. 亮屏/打开屏幕");
        return 0;
    }

    snprintf(result, result_size, "unknown tool: %s", name);
    return -1;
}

/**
 * @brief 处理MCP/IoT消息
 * @param mcp MCP处理器实例指针
 * @param json JSON消息字符串
 * @param len JSON消息长度
 *
 * 支持的消息类型：
 * - mcp: MCP协议消息（tools/call、tools/list、initialize等）
 * - iot: IoT设备控制消息（批量执行设备命令）
 */
void mcp_handler_process_message(mcp_handler_t *mcp, const char *json, size_t len)
{
    if (!mcp || !json || len == 0)
        return;

    char type_str[64] = {0};
    find_string(json, len, "type", type_str, sizeof(type_str));

    if (strcmp(type_str, "mcp") == 0)
    {
        /* 解析MCP消息的payload部分 */
        const char *payload_start = (const char *)memmem(json, len, "\"payload\"", 9);
        if (!payload_start)
        {
            PLOG_W("MCP", "MCP消息缺少payload");
            return;
        }
        const char *p = payload_start + 9;
        while (p < json + len && (*p == ' ' || *p == ':' || *p == '\t'))
            p++;
        if (p >= json + len || *p != '{')
            return;

        size_t payload_len = len - (p - json);
        char method[128] = {0};
        find_string(p, payload_len, "method", method, sizeof(method));

        int64_t id = find_int(p, payload_len, "id", -1);

        if (strcmp(method, "tools/call") == 0)
        {
            /* 处理工具调用请求 */
            const char *params_start = (const char *)memmem(p, payload_len, "\"params\"", 8);
            if (!params_start)
            {
                send_mcp_error(mcp, id, -32602, "missing params");
                return;
            }
            const char *pp = params_start + 8;
            while (pp < p + payload_len && (*pp == ' ' || *pp == ':' || *pp == '\t'))
                pp++;
            if (pp >= p + payload_len || *pp != '{')
                return;

            /* 解析工具名称和参数 */
            size_t params_len = payload_len - (pp - p);
            char tool_name[128] = {0};
            find_string(pp, params_len, "name", tool_name, sizeof(tool_name));

            /* 解析arguments对象 */
            const char *args_start = NULL;
            size_t args_len = 0;
            const char *a = (const char *)memmem(pp, params_len, "\"arguments\"", 11);
            if (a)
            {
                a += 11;
                while (a < pp + params_len && (*a == ' ' || *a == ':' || *a == '\t'))
                    a++;
                if (a < pp + params_len && *a == '{')
                {
                    args_start = a;
                    /* 通过括号深度匹配找到arguments对象的结束位置 */
                    const char *end = a;
                    int depth = 1;
                    while (end < pp + params_len && depth > 0)
                    {
                        if (*end == '{')
                            depth++;
                        else if (*end == '}')
                            depth--;
                        end++;
                    }
                    args_len = end - a;
                }
            }

            if (tool_name[0] == '\0')
            {
                send_mcp_error(mcp, id, -32602, "missing tool name");
                return;
            }

            /* 执行工具并返回结果 */
            char result[512];
            int ret = exec_tool(mcp, tool_name,
                                args_start ? args_start : json,
                                args_start ? args_len : len,
                                result, sizeof(result));

            PLOG_I("MCP", "工具=%s ID=%lld 结果=%s", tool_name, (long long)id, result);

            if (ret == 0)
            {
                send_mcp_response(mcp, id, result);
            }
            else
            {
                send_mcp_error(mcp, id, -32603, result);
            }
        }
        else if (strcmp(method, "tools/list") == 0)
        {
            /* 返回可用工具列表 */
            PLOG_I("MCP", "tools/list 请求, ID=%lld", (long long)id);
            if (mcp->send_json)
            {
                /* 11 个工具的长描述实测逼近 5K(2026-08-30 事故: 5120 截断
                 * 产生非法 JSON, 云端解析失败即断连 → "唤醒后秒退"),
                 * 扩到 8192 并加截断熔断日志 */
                char json[10240];
                int n = snprintf(json, sizeof(json),
                                 "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,"
                                 "\"result\":{\"tools\":["
                                 "{\"name\":\"self.music.play_song\",\"description\":\"Play a song or children's song directly on device speaker. ALWAYS call this when user wants to listen to music/songs/儿歌 (放歌/听歌/想听/放儿歌/播放音乐/唱首歌). If the user names a singer/artist, put only the song title in 'song' and the artist in 'singer' (e.g. 周杰伦的稻香 -> song=稻香, singer=周杰伦); do not pass generic words like 儿歌 as singer. If the result says NOT_FOUND, honestly tell the user you couldn't find/play it; never pretend it is playing.\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"song\":{\"type\":\"string\",\"description\":\"Song title only, e.g. 小星星, 两只老虎\"},\"singer\":{\"type\":\"string\",\"description\":\"Optional singer/artist name if the user mentioned one; omit otherwise\"}},\"required\":[\"song\"]}},"
                                 "{\"name\":\"self.music.stop\",\"description\":\"Stop currently playing music. 停止播放音乐/别唱了/暂停\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.study.hanzi\",\"description\":\"Primary school Hanzi learning card & local progress ledger on screen. 学汉字/认字/考汉字/识字卡/查学习进度/学完了/记住了/继续学/还要学\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"next (pick next/review char and show on screen; MUST call when user says 继续/要继续), show (display specific char), master (mark char mastered +1 star), review (add to review list), status (check ledger & daily todos), close (return to clock)\"},\"char\":{\"type\":\"string\",\"description\":\"Single Chinese character, e.g. 火\"},\"pinyin\":{\"type\":\"string\",\"description\":\"Optional pinyin with tone\"},\"words\":{\"type\":\"string\",\"description\":\"Optional example words\"},\"hint\":{\"type\":\"string\",\"description\":\"Optional fun memory hint\"},\"quiz\":{\"type\":\"integer\",\"description\":\"1=hide pinyin for quiz, 0=normal\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.study.math\",\"description\":\"Arithmetic (+, -, *, /) learning card respecting parent-configured number range. ALWAYS use action=next for a new problem or when user says 继续! 玩数学游戏/出数学题/加减乘除/凑十法/下一题/答对了/继续学\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"next (pick fresh problem in parent range, RECOMMENDED; MUST call when user says 继续/要继续), show (specific numbers), hint (show visual hint), correct (celebrate +1 star and ask for next), close (return to clock)\"},\"a\":{\"type\":\"integer\",\"description\":\"Optional first number 0-999\"},\"b\":{\"type\":\"integer\",\"description\":\"Optional second number 0-999\"},\"op\":{\"type\":\"string\",\"description\":\"Optional +, -, *, /\"},\"hint\":{\"type\":\"integer\",\"description\":\"1=show hint, 0=normal\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.study.poem\",\"description\":\"Visual classical Chinese poem card for kids to read along or play fill-in-the-blank recitation (背古诗/学古诗/古诗接龙/下一首诗/背会了/继续学).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"next (pick next poem; MUST call when user says 继续/要继续), show (display poem with line highlight), quiz (hide upcoming lines for recitation), master (celebrate +1 star), close (return to clock)\"},\"title\":{\"type\":\"string\",\"description\":\"Poem title e.g. 静夜思, 咏鹅, 春晓\"},\"author\":{\"type\":\"string\",\"description\":\"Optional author\"},\"lines\":{\"type\":\"string\",\"description\":\"Optional 4 lines separated by |\"},\"highlight\":{\"type\":\"integer\",\"description\":\"Line 1-4 to highlight\"},\"reveal\":{\"type\":\"integer\",\"description\":\"In quiz mode, how many lines 0-4 are revealed\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.study.english\",\"description\":\"Graded primary school English word card with phonics split, IPA and example sentence (学英语/背单词/英语单词/考英语/下一个单词/记住了/继续学/切换英语级别).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"next (next word in active level; MUST call when user says 继续/要继续), show (specific word), quiz (hide Chinese & blank word), master (celebrate +1 star), level (set active level all/L1/L2/L3/custom), status (word bank count), close (return to clock)\"},\"word\":{\"type\":\"string\",\"description\":\"Optional English word e.g. apple\"},\"level\":{\"type\":\"string\",\"description\":\"Optional level all, L1 (grade 1-2), L2 (grade 3-4), L3 (grade 5-6), custom\"},\"quiz\":{\"type\":\"integer\",\"description\":\"1=quiz mode, 0=study mode\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.timer.control\",\"description\":\"Control on-screen Pomodoro focus clock, countdown timer, and stopwatch. 开番茄钟/专注学习/倒计时几分钟/开始计时/秒表/暂停计时/停止倒计时/还剩多久/休息5分钟\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"start, pause, resume, stop, break (eye-rest break), or status (check remaining time)\"},\"mode\":{\"type\":\"string\",\"description\":\"pomodoro, countdown, or stopwatch\"},\"minutes\":{\"type\":\"integer\",\"description\":\"Duration in minutes (e.g. 25 for pomodoro, 5 for countdown)\"},\"seconds\":{\"type\":\"integer\",\"description\":\"Optional extra seconds for countdown\"},\"label\":{\"type\":\"string\",\"description\":\"Optional short label, e.g. 写作业, 泡面, 练字\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.alarm.set\",\"description\":\"Set a clock alarm at a specific time (HH:MM). 定闹钟/设闹钟/明天早上7点叫我 (for Pomodoro/countdown/stopwatch use self.timer.control)\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"hour\":{\"type\":\"integer\",\"description\":\"Hour 0-23\"},\"minute\":{\"type\":\"integer\",\"description\":\"Minute 0-59\"},\"delay_minutes\":{\"type\":\"integer\",\"description\":\"Optional minutes from now\"},\"repeat\":{\"type\":\"string\",\"description\":\"once, daily, or workday\"},\"label\":{\"type\":\"string\",\"description\":\"Short label, e.g. 起床, 刷牙\"}}}},"
                                 "{\"name\":\"self.alarm.manage\",\"description\":\"List, cancel, or clear local alarms. 查闹钟/取消闹钟/删除所有闹钟\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"list, cancel, or clear\"},\"hour\":{\"type\":\"integer\"},\"minute\":{\"type\":\"integer\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.audio_speaker.volume_up\",\"description\":\"Increase volume. 大点声/调大音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.audio_speaker.volume_down\",\"description\":\"Decrease volume. 小点声/调小音量\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.get_device_status\",\"description\":\"Get volume, battery, CPU, memory. 查电量/状态\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_off_now\",\"description\":\"Turn off screen, voice continues. 关屏幕/息屏\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.screen_on_now\",\"description\":\"Turn screen on. 亮屏/打开屏幕\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.limit_info\",\"description\":\"Today's usage time. 今天用了多久\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
                                 "{\"name\":\"self.reboot\",\"description\":\"Restart device (ONLY for 重启).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}},"
                                 "{\"name\":\"self.local_music\",\"description\":\"Play/next/prev/stop MP3/audio files from TF card (/mnt/card) or local storage. 播放TF卡音乐/放本地歌/下一首/上一首本地音乐/停止本地音乐\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"description\":\"play, next, prev, or stop\"},\"keyword\":{\"type\":\"string\",\"description\":\"Optional filename keyword\"}},\"required\":[\"action\"]}},"
                                 "{\"name\":\"self.poweroff\",\"description\":\"Shut down device (关机/不玩了).\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}},\"annotations\":{\"audience\":[\"user\"]}}"
                                 "]}}}",
                                 (long long)id);
                PLOG_I("MCP", "tools/list 已发送 %d 字节 (10 tools)", n);
                if (n >= (int)sizeof(json) - 1)
                    PLOG_E("MCP", "tools/list 响应被截断(%d>=%d), JSON 非法!", n, (int)sizeof(json));
                mcp->send_json(json, n, mcp->user_data);
            }
        }
        else if (strcmp(method, "initialize") == 0)
        {
            /* MCP协议初始化响应 */
            PLOG_I("MCP", "初始化: 协议版本=2024-11-05");
            if (mcp->send_json)
            {
                char json[512];
                int n = snprintf(json, sizeof(json),
                                 "{\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":%lld,"
                                 "\"result\":{\"protocolVersion\":\"2024-11-05\","
                                 "\"capabilities\":{\"tools\":{}},"
                                 "\"serverInfo\":{\"name\":\"xiaozhi-assistant\",\"version\":\"P5\"}}}}",
                                 (long long)id);
                mcp->send_json(json, n, mcp->user_data);
            }
        }
        else if (strcmp(method, "notifications/initialized") == 0)
        {
            /* 服务器初始化完成通知 */
            PLOG_I("MCP", "服务器初始化完成通知");
        }
        else
        {
            PLOG_W("MCP", "未知方法: %s", method);
        }
    }
    else if (strcmp(type_str, "iot") == 0)
    {
        /* 处理IoT设备控制消息 */
        PLOG_I("MCP", "IoT消息: %.*s", (int)(len > 200 ? 200 : len), json);

        /* 解析commands数组 */
        const char *cmd_start = (const char *)memmem(json, len, "\"commands\"", 10);
        if (!cmd_start)
            return;
        const char *c = cmd_start + 10;
        while (c < json + len && (*c == ' ' || *c == ':' || *c == '\t'))
            c++;
        if (c >= json + len || *c != '[')
            return;

        /* 找到数组结束位置 */
        const char *arr_end = c;
        int depth = 1;
        while (arr_end < json + len && depth > 0)
        {
            if (*arr_end == '[')
                depth++;
            else if (*arr_end == ']')
                depth--;
            arr_end++;
        }

        /* 逐个解析并执行命令 */
        const char *item = c + 1;
        while (item < arr_end - 1)
        {
            while (item < arr_end - 1 && (*item == ' ' || *item == ',' || *item == '\n' || *item == '\t'))
                item++;
            if (item >= arr_end - 1 || *item != '{')
                break;

            /* 通过括号深度匹配找到命令对象的结束位置 */
            const char *item_end = item;
            int item_depth = 1;
            while (item_end < arr_end - 1 && item_depth > 0)
            {
                if (*item_end == '{')
                    item_depth++;
                else if (*item_end == '}')
                    item_depth--;
                item_end++;
            }
            size_t item_len = item_end - item;

            /* 提取命令名称并执行 */
            char cmd_name[128] = {0};
            find_string(item, item_len, "name", cmd_name, sizeof(cmd_name));

            if (cmd_name[0])
            {
                char result[256];
                exec_tool(mcp, cmd_name, item, item_len, result, sizeof(result));
            }
            item = item_end;
        }
    }
}
