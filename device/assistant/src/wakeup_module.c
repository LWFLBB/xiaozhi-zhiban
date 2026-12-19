/**
 * @file wakeup_module.c
 * @brief 唤醒词检测模块
 *
 * 本模块负责语音唤醒词的检测与处理，主要功能包括：
 * - 加载ASR（自动语音识别）引擎动态库并初始化
 * - 配置唤醒词、命令词及其阈值
 * - 管理AEC（回声消除）、VAD（语音活动检测）、UDA等资源
 * - 通过音频分发器接收音频数据并送入ASR引擎
 * - 检测到唤醒词时触发回调通知上层
 */

#include "wakeup_module.h"
#include "xiaozhi_config.h"
#include "reverse/sair_asr_api.h"
#include "reverse/applib_api.h"
#include "plog.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

/* 产品ID，用于DUI平台识别 */
static char g_product_id[64] = {0};
/* 设备ID */
static char g_device_id[64] = {0};
/* 主唤醒词（拼音形式） */
static char g_main_wake_word[64] = {0};
/* 主唤醒词检测阈值 */
static char g_main_wake_thresh[16] = {0};
/* 自定义唤醒词 */
static char g_custom_wake_word[64] = {0};
/* 自定义唤醒词检测阈值 */
static char g_custom_wake_thresh[16] = {0};
/* 本地命令词 */
static char g_local_command_word[64] = {0};
/* 本地命令词检测阈值 */
static char g_local_command_thresh[16] = {0};
/* 唤醒模型资源路径 */
static char g_wakeup_res_path[256] = {0};
/* VAD（语音活动检测）资源路径 */
static char g_vad_res_path[256] = {0};
/* AEC（回声消除）资源路径 */
static char g_aec_res_path[256] = {0};
/* UDA（通用数据采集）资源路径 */
static char g_uda_res_path[256] = {0};
/* 主配置文件路径 */
static char g_major_config[256] = {0};
/* 双重检测配置文件路径 */
static char g_dcheck_config[256] = {0};
/* 商城模式标志 */
static int g_malls_mode = 0;

/* 全局唤醒模块实例指针，供ASR回调使用（volatile防止编译器优化） */
static volatile wakeup_module_t *g_wakeup_mod = NULL;

/**
 * @brief 检查字符串是否为纯数字 ASCII（用于 DUI_AI_PRODUCT_ID 等字段防污染）
 */
static int is_digits_ascii(const char *s)
{
    if (!s || !s[0])
        return 0;
    for (size_t i = 0; s[i]; i++)
    {
        if (s[i] < '0' || s[i] > '9')
            return 0;
    }
    return 1;
}

/**
 * @brief 去除字符串首尾空格/逗号并将 ASCII 大写转为小写（规整唤醒词）
 */
static void normalize_wake_pinyin(char *s)
{
    if (!s || !s[0])
        return;
    size_t len = strlen(s);
    size_t start = 0;
    while (start < len && (s[start] == ' ' || s[start] == '\t' || s[start] == ','))
        start++;
    while (len > start && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == ','))
        len--;
    size_t out = 0;
    int prev_space = 0;
    for (size_t i = start; i < len; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        if (c == ' ' || c == '\t')
        {
            if (prev_space) continue;
            s[out++] = ' ';
            prev_space = 1;
        }
        else
        {
            s[out++] = (char)c;
            prev_space = 0;
        }
    }
    s[out] = '\0';
}

static int count_char_in_str(const char *s, char target)
{
    int cnt = 0;
    if (!s) return 0;
    for (const char *p = s; *p; p++)
        if (*p == target) cnt++;
    return cnt;
}

/**
 * @brief 检查唤醒词是否为合法纯 ASCII 小写拼音词条（禁止中文 UTF-8/特殊字符传入 DUILite）
 */
static int is_valid_wake_pinyin(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t len = strlen(s);
    if (len >= 64)
        return 0;
    int has_alpha = 0;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
        {
            has_alpha = 1;
        }
        else if (c != ' ' && c != ',')
        {
            return 0;
        }
    }
    return has_alpha;
}

/**
 * @brief 检查唤醒阈值字符串是否为合法纯 ASCII 格式
 */
static int is_valid_thresh_str(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t len = strlen(s);
    if (len >= 16)
        return 0;
    int has_digit = 0;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= '0' && c <= '9')
            has_digit = 1;
        else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   c == '.' || c == ',' || c == ':' || c == '_' || c == '-'))
            return 0;
    }
    return has_digit;
}

/**
 * @brief 检查字符串是否为纯可打印 ASCII（无控制符或 UTF-8 多字节）
 */
static int is_printable_ascii(const char *s)
{
    if (!s || !s[0])
        return 0;
    for (size_t i = 0; s[i]; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7E)
            return 0;
    }
    return 1;
}

/**
 * @brief 解析资源文件路径
 *
 * 如果路径不是绝对路径，依次在升级目录和默认资源目录中查找，
 * 将路径转换为实际可访问的绝对路径。
 *
 * @param path      资源路径缓冲区（输入/输出）
 * @param path_size 缓冲区大小
 * @return 0=成功，-1=资源文件未找到
 */
static int resolve_resource_path(char *path, int path_size)
{
    char temp[512];

    /* 已经是绝对路径，直接返回 */
    if (path[0] == '/')
    {
        return 0;
    }

    /* 优先从升级目录查找 */
    snprintf(temp, sizeof(temp), "/var/upgrade/%s", path);
    if (access(temp, R_OK) == 0)
    {
        strncpy(path, temp, path_size - 1);
        path[path_size - 1] = '\0';
        return 0;
    }

    /* 其次从默认资源目录查找 */
    snprintf(temp, sizeof(temp), "/usr/local/resource/duilite/%s", path);
    if (access(temp, R_OK) == 0)
    {
        strncpy(path, temp, path_size - 1);
        path[path_size - 1] = '\0';
        return 0;
    }

    PLOG_W("WAKEUP", "资源文件未找到: %s", path);
    return -1;
}

/**
 * @brief 读取并校验资源路径，若指向不存在文件或含非法字符则回退默认路径并修复持久化配置
 */
static void load_or_heal_res_path(const char *cfg_key, char *path, int path_size,
                                  const char *fallback_abs, int *need_sync)
{
    int had_dirty = 0;
    path[0] = '\0';
    int ret = get_config(cfg_key, path, path_size);
    if (ret >= 0 && path[0] != '\0')
    {
        if (!is_printable_ascii(path))
        {
            had_dirty = 1;
            path[0] = '\0';
        }
        else
        {
            resolve_resource_path(path, path_size);
            if (access(path, R_OK) != 0)
            {
                had_dirty = 1;
                path[0] = '\0';
            }
        }
    }
    if (path[0] == '\0')
    {
        snprintf(path, (size_t)path_size, "%s", fallback_abs);
        if (had_dirty)
        {
            PLOG_W("WAKEUP", "持久化资源配置 %s 无效, 已自愈回退为 %s", cfg_key, fallback_abs);
            set_config(cfg_key, fallback_abs, (int)strlen(fallback_abs) + 1);
            *need_sync = 1;
        }
    }
}

/**
 * @brief 加载唤醒模块配置
 *
 * 从系统配置中读取产品ID、唤醒词、阈值、资源路径等参数，
 * 若配置缺失或被其他固件写脏则自动自愈回退默认安全值，并验证关键资源文件是否存在。
 *
 * @return 0=成功，-1=关键资源缺失
 */
static int load_config(void)
{
    int ret;
    int need_sync = 0;

    /* 读取产品ID，缺失或被第三方固件写脏（非纯数字）时自愈回退默认值 */
    ret = get_config("DUI_AI_PRODUCT_ID", g_product_id, sizeof(g_product_id));
    if (ret < 0 || g_product_id[0] == '\0' || !is_digits_ascii(g_product_id))
    {
        if (ret >= 0 && g_product_id[0] != '\0')
        {
            PLOG_W("WAKEUP", "持久化 DUI_AI_PRODUCT_ID 非法([%s]), 自愈重置为 278577032", g_product_id);
            set_config("DUI_AI_PRODUCT_ID", "278577032", 10);
            need_sync = 1;
        }
        snprintf(g_product_id, sizeof(g_product_id), "278577032");
    }

    /* 读取设备ID */
    ret = get_config("DUI_AI_DEVICE_ID", g_device_id, sizeof(g_device_id));
    if (ret < 0 || !is_printable_ascii(g_device_id))
        g_device_id[0] = '\0';

    /* 读取主唤醒词，严防中文/脏值/异常格式传入 libduilite_fespl.so 引发空指针崩溃 */
    ret = get_config("MAIN_WAKE_WORD", g_main_wake_word, sizeof(g_main_wake_word));
    if (ret >= 0 && g_main_wake_word[0] != '\0')
        normalize_wake_pinyin(g_main_wake_word);
    if (ret >= 0 && g_main_wake_word[0] != '\0' && !is_valid_wake_pinyin(g_main_wake_word))
    {
        PLOG_W("WAKEUP", "检测到持久化 MAIN_WAKE_WORD 非法([%s]), 自动自愈重置为 zhi ban zhi ban",
               g_main_wake_word);
        snprintf(g_main_wake_word, sizeof(g_main_wake_word), "zhi ban zhi ban");
        snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "0.28");
        set_config("MAIN_WAKE_WORD", g_main_wake_word, (int)strlen(g_main_wake_word) + 1);
        set_config("MAIN_WAKE_THRESH", g_main_wake_thresh, (int)strlen(g_main_wake_thresh) + 1);
        const char *def_dchk = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
        set_config("DCHECK_CONFIG", def_dchk, (int)strlen(def_dchk) + 1);
        need_sync = 1;
    }
    else if (ret < 0 || g_main_wake_word[0] == '\0')
    {
        snprintf(g_main_wake_word, sizeof(g_main_wake_word), "zhi ban zhi ban");
    }

    /* 读取主唤醒词阈值，缺失/非法/与唤醒词个数不匹配时自愈回退合理默认值（原厂词0.28，自定义词0.15） */
    ret = get_config("MAIN_WAKE_THRESH", g_main_wake_thresh, sizeof(g_main_wake_thresh));
    int ww_commas = count_char_in_str(g_main_wake_word, ',');
    int th_commas = count_char_in_str(g_main_wake_thresh, ',');
    if (ret < 0 || !is_valid_thresh_str(g_main_wake_thresh) || (ww_commas == 0 && th_commas > 0))
    {
        const char *safe_th = (strcmp(g_main_wake_word, "zhi ban zhi ban") == 0) ? "0.28" : "0.15";
        if (ret >= 0 && g_main_wake_thresh[0] != '\0')
        {
            PLOG_W("WAKEUP", "持久化 MAIN_WAKE_THRESH 非法或不匹配([%s] vs [%s]), 重置为 %s",
                   g_main_wake_thresh, g_main_wake_word, safe_th);
            set_config("MAIN_WAKE_THRESH", safe_th, (int)strlen(safe_th) + 1);
            need_sync = 1;
        }
        snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "%s", safe_th);
    }

    /* 校验并规整 DCHECK_CONFIG，防第三方固件写入非法字符 */
    {
        char dchk_buf[64] = {0};
        int dret = get_config("DCHECK_CONFIG", dchk_buf, sizeof(dchk_buf));
        if (dret >= 0 && dchk_buf[0] != '\0')
        {
            int dchk_ok = 1;
            for (size_t i = 0; dchk_buf[i]; i++)
            {
                char dc = dchk_buf[i];
                if (dc != '0' && dc != '1' && dc != ',') { dchk_ok = 0; break; }
            }
            if (!dchk_ok)
            {
                const char *safe_dchk = (strcmp(g_main_wake_word, "zhi ban zhi ban") == 0)
                                            ? "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0"
                                            : "0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
                PLOG_W("WAKEUP", "持久化 DCHECK_CONFIG 非法([%s]), 自愈重置为 %s", dchk_buf, safe_dchk);
                set_config("DCHECK_CONFIG", safe_dchk, (int)strlen(safe_dchk) + 1);
                need_sync = 1;
            }
        }
    }

    /* 读取并校验可选的自定义唤醒词和本地命令词配置
     * 铁律: libsair_asr.so 只判断 get_config("CUSTOM_WAKE_WORD") != -1，不判空串!
     *       一旦把 CUSTOM_WAKE_WORD 写成 ""，会拼出尾部空词条触发 libduilite_fespl.so 0x1573dc 空指针崩溃!
     *       因此严禁向 CUSTOM_WAKE_WORD/CUSTOM_WAKE_THRESH 写入 ""，若键已存在且非法或为空则镜像为主唤醒词。 */
    int custom_key_exists = (get_config("CUSTOM_WAKE_WORD", g_custom_wake_word, sizeof(g_custom_wake_word)) != -1);
    if (custom_key_exists)
    {
        normalize_wake_pinyin(g_custom_wake_word);
        if (g_custom_wake_word[0] == '\0' || !is_valid_wake_pinyin(g_custom_wake_word))
        {
            PLOG_W("WAKEUP", "持久化 CUSTOM_WAKE_WORD 为空或非法([%s]), 自愈镜像为主唤醒词([%s])",
                   g_custom_wake_word, g_main_wake_word);
            snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "%s", g_main_wake_word);
            set_config("CUSTOM_WAKE_WORD", g_custom_wake_word, (int)strlen(g_custom_wake_word) + 1);
            need_sync = 1;
        }
    }
    int cthresh_key_exists = (get_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh, sizeof(g_custom_wake_thresh)) != -1);
    if (custom_key_exists || cthresh_key_exists)
    {
        if (g_custom_wake_thresh[0] == '\0' || !is_valid_thresh_str(g_custom_wake_thresh))
        {
            const char *safe_cth = g_main_wake_thresh[0] ? g_main_wake_thresh : "0.15";
            snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", safe_cth);
            set_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh, (int)strlen(g_custom_wake_thresh) + 1);
            need_sync = 1;
        }
    }
    if (get_config("LOCAL_COMMAND_WORD", g_local_command_word, sizeof(g_local_command_word)) >= 0 &&
        g_local_command_word[0] != '\0' && !is_valid_wake_pinyin(g_local_command_word))
    {
        PLOG_W("WAKEUP", "持久化 LOCAL_COMMAND_WORD 非法([%s]), 忽略脏值", g_local_command_word);
        g_local_command_word[0] = '\0';
    }
    if (get_config("LOCAL_COMMAND_THRESH", g_local_command_thresh, sizeof(g_local_command_thresh)) >= 0 &&
        g_local_command_thresh[0] != '\0' && !is_valid_thresh_str(g_local_command_thresh))
    {
        g_local_command_thresh[0] = '\0';
    }

    /* 支持从 /var/upgrade/wake_word.conf 覆盖唤醒词与阈值（严格校验纯拼音，拒绝中文污染） */
    {
        FILE *wf = fopen("/var/upgrade/wake_word.conf", "r");
        if (wf)
        {
            char w_main[64] = {0}, w_thresh[16] = {0};
            char w_custom[64] = {0}, w_cthresh[16] = {0};
            char line[128];
            while (fgets(line, sizeof(line), wf))
            {
                char *nl = strpbrk(line, "\r\n");
                if (nl) *nl = '\0';
                if (strncmp(line, "main=", 5) == 0 && line[5])
                    snprintf(w_main, sizeof(w_main), "%s", line + 5);
                else if (strncmp(line, "thresh=", 7) == 0 && line[7])
                    snprintf(w_thresh, sizeof(w_thresh), "%s", line + 7);
                else if (strncmp(line, "custom=", 7) == 0 && line[7])
                    snprintf(w_custom, sizeof(w_custom), "%s", line + 7);
                else if (strncmp(line, "custom_thresh=", 14) == 0 && line[14])
                    snprintf(w_cthresh, sizeof(w_cthresh), "%s", line + 14);
            }
            fclose(wf);

            if (w_main[0])
            {
                normalize_wake_pinyin(w_main);
                if (!is_valid_wake_pinyin(w_main))
                {
                    PLOG_W("WAKEUP", "wake_word.conf 中 main=[%s] 非纯拼音, 已拒绝应用", w_main);
                }
                else
                {
                    snprintf(g_main_wake_word, sizeof(g_main_wake_word), "%s", w_main);
                    int is_stock = (strcmp(g_main_wake_word, "zhi ban zhi ban") == 0);
                    const char *mth = (w_thresh[0] && is_valid_thresh_str(w_thresh))
                                          ? w_thresh
                                          : (is_stock ? "0.28"
                                                      : ((g_main_wake_thresh[0] &&
                                                          strcmp(g_main_wake_thresh, "0.5") != 0)
                                                             ? g_main_wake_thresh
                                                             : "0.15"));
                    snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "%s", mth);
                    const char *dchk = is_stock ? "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0"
                                                : "0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
                    int rc_w = set_config("MAIN_WAKE_WORD", g_main_wake_word,
                                          (int)strlen(g_main_wake_word) + 1);
                    int rc_t = set_config("MAIN_WAKE_THRESH", g_main_wake_thresh,
                                          (int)strlen(g_main_wake_thresh) + 1);
                    int rc_d = set_config("DCHECK_CONFIG", dchk, (int)strlen(dchk) + 1);
                    if (rc_w < 0 || rc_t < 0 || rc_d < 0)
                    {
                        PLOG_W("WAKEUP", "set_config 写入主唤醒配置异常: word=%d thresh=%d dcheck=%d (main=[%s])",
                               rc_w, rc_t, rc_d, g_main_wake_word);
                    }
                    else
                    {
                        PLOG_I("WAKEUP", "已写入主唤醒配置: main=[%s] thresh=[%s] dcheck=[%s]",
                               g_main_wake_word, g_main_wake_thresh, dchk);
                    }
                    need_sync = 1;
                }
            }
            if (w_custom[0])
            {
                normalize_wake_pinyin(w_custom);
                if (!is_valid_wake_pinyin(w_custom))
                {
                    PLOG_W("WAKEUP", "wake_word.conf 中 custom=[%s] 非纯拼音, 已拒绝应用", w_custom);
                }
                else
                {
                    snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "%s", w_custom);
                    if (w_cthresh[0] && is_valid_thresh_str(w_cthresh))
                        snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", w_cthresh);
                    const char *cth = g_custom_wake_thresh[0] ? g_custom_wake_thresh : "0.15";
                    snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", cth);
                    int rc_cw = set_config("CUSTOM_WAKE_WORD", g_custom_wake_word,
                                           (int)strlen(g_custom_wake_word) + 1);
                    int rc_ct = set_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh,
                                           (int)strlen(g_custom_wake_thresh) + 1);
                    if (rc_cw < 0 || rc_ct < 0)
                        PLOG_W("WAKEUP", "set_config 写入副唤醒词异常: word=%d thresh=%d", rc_cw, rc_ct);
                    need_sync = 1;
                }
            }
            else if (custom_key_exists || cthresh_key_exists)
            {
                /* libsair_asr.so 只要检测到 CUSTOM_WAKE_WORD 键存在(!=-1)就会传给 DUILite，
                 * 写 "" 会导致 SIGSEGV；改为同步镜像当前主唤醒词，避免残留旧词或空词条崩溃。 */
                PLOG_I("WAKEUP", "wake_word.conf 未配置 custom=, 将已存在的 CUSTOM_WAKE_WORD 同步为主唤醒词([%s])",
                       g_main_wake_word);
                snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "%s", g_main_wake_word);
                snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", g_main_wake_thresh);
                set_config("CUSTOM_WAKE_WORD", g_custom_wake_word, (int)strlen(g_custom_wake_word) + 1);
                set_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh, (int)strlen(g_custom_wake_thresh) + 1);
                need_sync = 1;
            }
            PLOG_I("WAKEUP", "已加载 /var/upgrade/wake_word.conf: main=[%s] thresh=[%s] custom=[%s] cthresh=[%s]",
                   g_main_wake_word, g_main_wake_thresh, g_custom_wake_word, g_custom_wake_thresh);
        }
    }

    /* 读取并校验唤醒模型 / VAD / AEC / UDA 资源路径（路径失效时自愈回退原生路径） */
    load_or_heal_res_path("DUILITE_WAKEUP_RES", g_wakeup_res_path, sizeof(g_wakeup_res_path),
                          "/usr/local/resource/duilite/wakeup.bin", &need_sync);
    load_or_heal_res_path("DUILITE_VAD_RES", g_vad_res_path, sizeof(g_vad_res_path),
                          "/usr/local/resource/duilite/vad_aihome_v0.9b.bin", &need_sync);
    load_or_heal_res_path("DUILITE_AEC_RES", g_aec_res_path, sizeof(g_aec_res_path),
                          "/usr/local/resource/duilite/AEC_ch3-2-ch2_1ref_common_20181226_v0.9.4.bin", &need_sync);
    load_or_heal_res_path("DUILITE_UDA_RES", g_uda_res_path, sizeof(g_uda_res_path),
                          "/usr/local/resource/duilite/UDA_asr_ch2_2_ch2_40mm_20181226_v1.1.0.8_wkppost1_asrpost0_v2.bin", &need_sync);

    if (need_sync)
    {
        sync_config();
        PLOG_I("WAKEUP", "已同步持久化唤醒配置到 config.bin");
    }

    /* 检查唤醒模型文件是否存在，这是关键资源 */
    if (access(g_wakeup_res_path, F_OK) != 0)
    {
        PLOG_E("WAKEUP", "唤醒模型文件未找到: %s", g_wakeup_res_path);
        return -1;
    }

    PLOG_I("WAKEUP", "产品ID: %s", g_product_id);
    PLOG_I("WAKEUP", "唤醒模型: %s", g_wakeup_res_path);
    PLOG_I("WAKEUP", "VAD资源: %s", g_vad_res_path);
    PLOG_I("WAKEUP", "AEC资源: %s", g_aec_res_path);
    PLOG_I("WAKEUP", "UDA资源: %s", g_uda_res_path);
    return 0;
}

/**
 * @brief ASR引擎事件回调函数
 *
 * 处理ASR引擎的各类事件通知，包括初始化完成、唤醒检测、
 * VAD状态变化等，其中唤醒事件会触发上层回调。
 *
 * @param event_type 事件类型（ASR_EVENT_INIT_DONE等）
 * @param result     事件结果值
 */
static void asr_callback(int event_type, int result)
{
    volatile wakeup_module_t *mod = g_wakeup_mod;
    if (!mod || !mod->initialized)
        return;

    switch (event_type)
    {
    case ASR_EVENT_INIT_DONE:
        PLOG_I("ASR", "初始化完成: result=%d", result);
        mod->asr_init_done = 1;
        break;
    case ASR_EVENT_WAKEUP:
        PLOG_I("ASR", "检测到唤醒! type=%d", result);
        if (mod->on_wakeup)
        {
            mod->on_wakeup(result, mod->wakeup_user_data);
        }
        break;
    case ASR_EVENT_DIFF_WORD:
        PLOG_D("ASR", "差异化唤醒词: result=%d", result);
        break;
    case ASR_EVENT_VAD_CHANGE:
        PLOG_D("ASR", "VAD状态变化: result=%d", result);
        break;
    case ASR_EVENT_VAD_END:
        PLOG_D("ASR", "VAD结束");
        break;
    case ASR_EVENT_VAD_TIMEOUT:
        PLOG_D("ASR", "VAD超时");
        break;
    default:
        PLOG_D("ASR", "未知事件: type=%d result=%d", event_type, result);
        break;
    }
}

/**
 * @brief 唤醒模块音频数据回调
 *
 * 由音频分发器调用，将音频数据送入ASR引擎进行唤醒词检测。
 * 当模块暂停、未启动或ASR句柄无效时跳过处理。
 *
 * @param data      音频数据（16位PCM）
 * @param len       采样点数
 * @param user_data 用户数据（wakeup_module_t指针）
 */
static void wakeup_audio_callback(const int16_t *data, int len, void *user_data)
{
    wakeup_module_t *mod = (wakeup_module_t *)user_data;
    if (!mod || mod->paused || !mod->started || !mod->asr_handle)
        return;
    if (mod->f_asr_feed_data)
    {
        /* 整帧对齐防护(X14 成果转化): fespl 按 wavChan(3)×2B=6B 切帧,
         * 非整帧尾字节使交织通道索引错位(0xC603C 崩溃同机理).
         * 残帧(最多2个int16)跨批缓存, 拼接后只喂整帧. */
        static int16_t s_residual[2];
        static int s_residual_n = 0;
        int16_t aligned[3072 + 8]; /* 32ms 批上限(1024样本×3ch) + 残帧余量 */
        int total = s_residual_n;

        if (total > (int)(sizeof(aligned) / sizeof(aligned[0]) - len))
        {
            /* 防御: 残帧异常累积, 丢弃重置 */
            s_residual_n = 0;
            total = 0;
        }
        memcpy(aligned, s_residual, total * sizeof(int16_t));
        memcpy(aligned + total, data, len * sizeof(int16_t));
        total += len;

        int frames = total / 3; /* 1 样本 = 3ch 交织 */
        if (frames > 0)
            mod->f_asr_feed_data(mod->asr_handle, aligned,
                                 frames * 3 * sizeof(int16_t)); /* 字节数(9fb80 反汇编定论: len 累加进写pos) */

        s_residual_n = total - frames * 3;
        if (s_residual_n > 0)
            memcpy(s_residual, aligned + frames * 3, s_residual_n * sizeof(int16_t));
    }
}

/**
 * @brief 初始化唤醒模块
 *
 * 完成配置加载、动态库加载、ASR引擎初始化和音频回调注册。
 * 依次加载libalooper.so、libstream_source.so、libsair_asr.so，
 * 解析ASR引擎函数符号，设置参数并初始化引擎。
 *
 * @param mod       唤醒模块实例
 * @param disp      音频分发器实例（可为NULL）
 * @param on_wakeup 唤醒回调函数
 * @param user_data 回调用户数据
 * @return 0=成功，-1=失败
 */
int wakeup_init(wakeup_module_t *mod, audio_dispatcher_t *disp,
                void (*on_wakeup)(int wakeup_type, void *user_data),
                void *user_data)
{
    if (!mod)
        return -1;
    memset(mod, 0, sizeof(wakeup_module_t));

    mod->dispatcher = disp;
    mod->on_wakeup = on_wakeup;
    mod->wakeup_user_data = user_data;

    /* 加载配置，资源缺失时仅警告不中断 */
    if (load_config() < 0)
    {
        PLOG_W("WAKEUP", "加载配置失败, 部分资源可能缺失");
    }

    /* 加载libalooper.so依赖库（非致命） */
    void *alooper_lib = dlopen("libalooper.so", RTLD_NOW | RTLD_GLOBAL);
    if (!alooper_lib)
    {
        PLOG_W("WAKEUP", "dlopen libalooper.so失败: %s (非致命)", dlerror());
    }

    /* 加载libstream_source.so依赖库（非致命） */
    void *stream_lib = dlopen("libstream_source.so", RTLD_NOW | RTLD_GLOBAL);
    if (!stream_lib)
    {
        PLOG_W("WAKEUP", "dlopen libstream_source.so失败: %s (非致命)", dlerror());
    }

    /* 预加载libdds.so（libsair_asr.so的运行时依赖） */
    void *dds_lib = dlopen("libdds.so", RTLD_NOW | RTLD_GLOBAL);
    if (!dds_lib)
    {
        PLOG_W("WAKEUP", "dlopen libdds.so失败: %s", dlerror());
    }

    /* 加载ASR引擎核心动态库（致命错误） */
    mod->asr_lib = dlopen("libsair_asr.so", RTLD_NOW | RTLD_GLOBAL);
    if (!mod->asr_lib)
    {
        PLOG_E("WAKEUP", "dlopen libsair_asr.so失败: %s", dlerror());
        return -1;
    }

    /* 解析ASR引擎函数符号 */
    mod->f_asr_set_params = (asr_set_params_t)dlsym(mod->asr_lib, "asr_engine_set_params");
    mod->f_asr_init = (asr_init_t)dlsym(mod->asr_lib, "asr_engine_init");
    mod->f_asr_finalize = (asr_finalize_t)dlsym(mod->asr_lib, "asr_engine_finalize");
    mod->f_asr_start = (asr_start_t)dlsym(mod->asr_lib, "asr_engine_start");
    mod->f_asr_stop = (asr_stop_t)dlsym(mod->asr_lib, "asr_engine_stop");
    mod->f_asr_feed_data = (asr_feed_data_t)dlsym(mod->asr_lib, "asr_engine_feed_data");

    /* 检查所有必要符号是否解析成功 */
    if (!mod->f_asr_set_params || !mod->f_asr_init || !mod->f_asr_start ||
        !mod->f_asr_feed_data || !mod->f_asr_stop || !mod->f_asr_finalize)
    {
        PLOG_E("WAKEUP", "ASR引擎函数符号解析失败");
        dlclose(mod->asr_lib);
        mod->asr_lib = NULL;
        return -1;
    }

    PLOG_I("WAKEUP", "ASR引擎符号加载完成");

    /* 设置ASR引擎参数：通道数4，注册回调 */
    if (mod->f_asr_set_params(0, 4, (void *)asr_callback) != 0)
    {
        PLOG_E("WAKEUP", "asr_engine_set_params失败");
        dlclose(mod->asr_lib);
        mod->asr_lib = NULL;
        return -1;
    }
    PLOG_I("WAKEUP", "ASR回调注册完成");

    /* 构建ASR配置并初始化引擎 */
    asr_config_t asr_cfg;
    memset(&asr_cfg, 0, sizeof(asr_cfg));
    asr_cfg.sample_rate = 16000;
    asr_cfg.channels = 3;
    strncpy(asr_cfg.product_id, g_product_id, sizeof(asr_cfg.product_id) - 1);
    strncpy(asr_cfg.device_id, g_device_id, sizeof(asr_cfg.device_id) - 1);
    strncpy(asr_cfg.main_wake_word, g_main_wake_word, sizeof(asr_cfg.main_wake_word) - 1);
    strncpy(asr_cfg.main_wake_thresh, g_main_wake_thresh, sizeof(asr_cfg.main_wake_thresh) - 1);
    /* 可选：自定义唤醒词 */
    if (g_custom_wake_word[0])
    {
        strncpy(asr_cfg.custom_wake_word, g_custom_wake_word, sizeof(asr_cfg.custom_wake_word) - 1);
        strncpy(asr_cfg.custom_wake_thresh, g_custom_wake_thresh, sizeof(asr_cfg.custom_wake_thresh) - 1);
    }
    /* 可选：本地命令词 */
    if (g_local_command_word[0])
    {
        strncpy(asr_cfg.local_command_word, g_local_command_word, sizeof(asr_cfg.local_command_word) - 1);
        strncpy(asr_cfg.local_command_thresh, g_local_command_thresh, sizeof(asr_cfg.local_command_thresh) - 1);
    }
    strncpy(asr_cfg.aec_res_path, g_aec_res_path, sizeof(asr_cfg.aec_res_path) - 1);
    strncpy(asr_cfg.wakeup_res_path, g_wakeup_res_path, sizeof(asr_cfg.wakeup_res_path) - 1);
    strncpy(asr_cfg.uda_res_path, g_uda_res_path, sizeof(asr_cfg.uda_res_path) - 1);
    strncpy(asr_cfg.vad_res_path, g_vad_res_path, sizeof(asr_cfg.vad_res_path) - 1);
    strncpy(asr_cfg.major_config, g_major_config, sizeof(asr_cfg.major_config) - 1);
    strncpy(asr_cfg.dcheck_config, g_dcheck_config, sizeof(asr_cfg.dcheck_config) - 1);
    asr_cfg.malls_mode = g_malls_mode;

    mod->asr_handle = mod->f_asr_init(&asr_cfg);
    if (!mod->asr_handle)
    {
        PLOG_E("WAKEUP", "asr_engine_init失败");
        dlclose(mod->asr_lib);
        mod->asr_lib = NULL;
        return -1;
    }
    PLOG_I("WAKEUP", "asr_engine_init成功, handle=%p", mod->asr_handle);

    mod->initialized = 1;
    g_wakeup_mod = mod;

    /* 注册音频分发器回调，接收音频数据 */
    if (disp)
    {
        audio_dispatcher_register(disp, wakeup_audio_callback, mod);
        PLOG_I("WAKEUP", "已注册音频分发器回调");
    }

    return 0;
}

/**
 * @brief 启动唤醒词检测
 *
 * 等待ASR引擎初始化完成（最多5秒），然后启动ASR引擎开始检测。
 * 若ASR初始化超时，仍尝试启动。
 *
 * @param mod 唤醒模块实例
 * @return 0=成功，-1=失败
 */
int wakeup_start(wakeup_module_t *mod)
{
    if (!mod || !mod->initialized)
        return -1;
    if (mod->started)
        return 0;

    if (!mod->asr_init_done)
    {
        PLOG_I("WAKEUP", "ASR未认证初始化完成, 直接启动 (DUI认证不影响唤醒词功能)");
    }

    /* 启动ASR引擎 */
    if (mod->asr_handle && mod->f_asr_start)
    {
        int ret = mod->f_asr_start(mod->asr_handle);
        if (ret != 0)
        {
            PLOG_E("WAKEUP", "asr_engine_start失败: %d", ret);
            return -1;
        }
    }

    mod->started = 1;
    mod->paused = 0;
    PLOG_I("WAKEUP", "唤醒检测已启动");
    return 0;
}

/**
 * @brief 停止唤醒词检测
 *
 * 停止ASR引擎，暂停音频数据输入。
 *
 * @param mod 唤醒模块实例
 */
void wakeup_stop(wakeup_module_t *mod)
{
    if (!mod || !mod->started)
        return;
    if (mod->asr_handle && mod->f_asr_stop)
    {
        mod->f_asr_stop(mod->asr_handle);
    }
    mod->started = 0;
    mod->paused = 0;
    PLOG_I("WAKEUP", "唤醒检测已停止");
}

/**
 * @brief 关闭唤醒模块
 *
 * 停止检测并释放ASR引擎资源，但保留动态库句柄。
 *
 * @param mod 唤醒模块实例
 */
void wakeup_close(wakeup_module_t *mod)
{
    if (!mod)
        return;
    if (mod->started)
    {
        wakeup_stop(mod);
    }
    if (mod->asr_handle && mod->f_asr_finalize)
    {
        mod->f_asr_finalize(mod->asr_handle);
    }
    mod->asr_handle = NULL;
    mod->initialized = 0;
    PLOG_I("WAKEUP", "唤醒模块已关闭");
}

/**
 * @brief 暂停音频数据输入
 *
 * 暂停后音频回调将跳过数据送入ASR引擎，但引擎仍在运行。
 *
 * @param mod 唤醒模块实例
 */
void wakeup_pause_feed(wakeup_module_t *mod)
{
    if (!mod)
        return;
    if (!mod->paused)
    {
        mod->paused = 1;
        PLOG_I("WAKEUP", "音频输入已暂停");
    }
}

/**
 * @brief 恢复音频数据输入
 *
 * @param mod 唤醒模块实例
 */
void wakeup_resume_feed(wakeup_module_t *mod)
{
    if (!mod)
        return;
    if (mod->paused)
    {
        mod->paused = 0;
        PLOG_I("WAKEUP", "音频输入已恢复");
    }
}

/**
 * @brief 检查音频数据输入是否活跃
 *
 * @param mod 唤醒模块实例
 * @return 1=活跃（已启动且未暂停），0=不活跃
 */
int wakeup_is_feed_active(wakeup_module_t *mod)
{
    if (!mod)
        return 0;
    return mod->started && !mod->paused;
}

/**
 * @brief 销毁唤醒模块
 *
 * 注销音频回调、关闭ASR引擎、卸载动态库，彻底释放所有资源。
 *
 * @param mod 唤醒模块实例
 */
void wakeup_destroy(wakeup_module_t *mod)
{
    if (!mod)
        return;
    /* 先置空全局指针，防止ASR回调访问正在销毁的模块 */
    g_wakeup_mod = NULL;
    mod->initialized = 0;
    /* 注销音频分发器回调 */
    if (mod->dispatcher)
    {
        audio_dispatcher_unregister(mod->dispatcher, wakeup_audio_callback);
    }
    wakeup_close(mod);
    /* 卸载ASR引擎动态库 */
    if (mod->asr_lib)
    {
        dlclose(mod->asr_lib);
        mod->asr_lib = NULL;
    }
}
