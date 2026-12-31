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
#include "kws_engine.h"
#include "kws_model_data.h"
#include "xiaozhi_config.h"
#include "reverse/sair_asr_api.h"
#include "reverse/applib_api.h"
#include "plog.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>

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
/* 本地命令词（def_config.bin 原厂长度为 270 字节，留足 320 字节避免截断） */
static char g_local_command_word[320] = {0};
/* 本地命令词检测阈值（def_config.bin 原厂长度为 75 字节） */
static char g_local_command_thresh[96] = {0};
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
 * @brief wakeup.bin (wakeup.cfg.r / comm.pinyin.0.02.list) 内置的全部 407 个合法汉语拼音音节（升序）
 *
 * 思必驰离线声学模型仅支持以下音节；注意 j/q/x 拼 ü 写作 jv/qv/xv，l/n 拼 üe 写作 lue/nue。
 * 一旦把不在此表中的音节（如英文、拼写错误或未转换的 ju/qu/xu）写入 MAIN_WAKE_WORD，
 * duilite_fespl_new 会报 cannot find pinyin 并返回 NULL，导致离线唤醒彻底失效。
 */
static const char *const k_duilite_syllables[] = {
    "a","ai","an","ang","ao",
    "ba","bai","ban","bang","bao","bei","ben","beng","bi","bian","biao","bie","bin","bing","bo","bu",
    "ca","cai","can","cang","cao","ce","cen","ceng","cha","chai","chan","chang","chao","che","chen","cheng","chi","chong","chou","chu","chuai","chuan","chuang","chui","chun","chuo","ci","cong","cou","cu","cuan","cui","cun","cuo",
    "da","dai","dan","dang","dao","de","dei","den","deng","di","dia","dian","diao","die","ding","diu","dong","dou","du","duan","dui","dun","duo",
    "e","ei","en","er",
    "fa","fan","fang","fei","fen","feng","fo","fou","fu",
    "ga","gai","gan","gang","gao","ge","gei","gen","geng","gong","gou","gu","gua","guai","guan","guang","gui","gun","guo",
    "ha","hai","han","hang","hao","he","hei","hen","heng","hng","hong","hou","hu","hua","huai","huan","huang","hui","hun","huo",
    "ji","jia","jian","jiang","jiao","jie","jin","jing","jiong","jiu","juan","jue","jun","jv",
    "ka","kai","kan","kang","kao","ke","ken","keng","kong","kou","ku","kua","kuai","kuan","kuang","kui","kun","kuo",
    "la","lai","lan","lang","lao","le","lei","leng","li","lia","lian","liang","liao","lie","lin","ling","liu","lo","long","lou","lu","luan","lue","lun","luo","lv",
    "ma","mai","man","mang","mao","me","mei","men","meng","mi","mian","miao","mie","min","ming","miu","mo","mou","mu",
    "na","nai","nan","nang","nao","ne","nei","nen","neng","ng","ni","nian","niang","niao","nie","nin","ning","niu","nong","nou","nu","nuan","nue","nuo","nv",
    "o","ou",
    "pa","pai","pan","pang","pao","pei","pen","peng","pi","pian","piao","pie","pin","ping","po","pou","pu",
    "qi","qia","qian","qiang","qiao","qie","qin","qing","qiong","qiu","quan","que","qun","qv",
    "ran","rang","rao","re","ren","reng","ri","rong","rou","ru","ruan","rui","run","ruo",
    "sa","sai","san","sang","sao","se","sen","seng","sha","shai","shan","shang","shao","she","shei","shen","sheng","shi","shou","shu","shua","shuai","shuan","shuang","shui","shun","shuo","si","song","sou","su","suan","sui","sun","suo",
    "ta","tai","tan","tang","tao","te","tei","teng","ti","tian","tiao","tie","ting","tong","tou","tu","tuan","tui","tun","tuo",
    "wa","wai","wan","wang","wei","wen","weng","wo","wu",
    "xi","xia","xian","xiang","xiao","xie","xin","xing","xiong","xiu","xuan","xue","xun","xv",
    "ya","yan","yang","yao","ye","yi","yin","ying","yo","yong","you","yu","yuan","yue","yun",
    "za","zai","zan","zang","zao","ze","zei","zen","zeng","zha","zhai","zhan","zhang","zhao","zhe","zhei","zhen","zheng","zhi","zhong","zhou","zhu","zhua","zhuai","zhuan","zhuang","zhui","zhun","zhuo","zi","zong","zou","zu","zuan","zui","zun","zuo"
};

static int is_duilite_syllable(const char *syl)
{
    if (!syl || !syl[0])
        return 0;
    int lo = 0;
    int hi = (int)(sizeof(k_duilite_syllables) / sizeof(k_duilite_syllables[0])) - 1;
    while (lo <= hi)
    {
        int mid = (lo + hi) / 2;
        int cmp = strcmp(syl, k_duilite_syllables[mid]);
        if (cmp == 0)
            return 1;
        if (cmp < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return 0;
}

static const char *remap_duilite_syllable(const char *syl)
{
    if (strcmp(syl, "ju") == 0)   return "jv";
    if (strcmp(syl, "qu") == 0)   return "qv";
    if (strcmp(syl, "xu") == 0)   return "xv";
    if (strcmp(syl, "lyu") == 0)  return "lv";
    if (strcmp(syl, "nyu") == 0)  return "nv";
    if (strcmp(syl, "lve") == 0 || strcmp(syl, "lyue") == 0) return "lue";
    if (strcmp(syl, "nve") == 0 || strcmp(syl, "nyue") == 0) return "nue";
    if (strcmp(syl, "jvan") == 0) return "juan";
    if (strcmp(syl, "jve") == 0)  return "jue";
    if (strcmp(syl, "jvn") == 0)  return "jun";
    if (strcmp(syl, "qvan") == 0) return "quan";
    if (strcmp(syl, "qve") == 0)  return "que";
    if (strcmp(syl, "qvn") == 0)  return "qun";
    if (strcmp(syl, "xvan") == 0) return "xuan";
    if (strcmp(syl, "xve") == 0)  return "xue";
    if (strcmp(syl, "xvn") == 0)  return "xun";
    if (strcmp(syl, "yv") == 0)   return "yu";
    if (strcmp(syl, "yvan") == 0) return "yuan";
    if (strcmp(syl, "yve") == 0)  return "yue";
    if (strcmp(syl, "yvn") == 0)  return "yun";
    return syl;
}

/**
 * @brief 去除首尾空白/逗号、转小写，并将 ju/qu/xu/lyu/lve 等习惯拼写规整为思必驰词典编码
 */
static void normalize_wake_pinyin(char *s)
{
    if (!s || !s[0])
        return;
    char tmp[64];
    size_t len = strlen(s);
    size_t start = 0;
    while (start < len && (s[start] == ' ' || s[start] == '\t' || s[start] == ','))
        start++;
    while (len > start && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == ','))
        len--;
    size_t out = 0;
    int prev_space = 0;
    for (size_t i = start; i < len && out < sizeof(tmp) - 1; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        if (c == ' ' || c == '\t')
        {
            if (prev_space) continue;
            tmp[out++] = ' ';
            prev_space = 1;
        }
        else
        {
            tmp[out++] = (char)c;
            prev_space = 0;
        }
    }
    tmp[out] = '\0';

    /* 若为无逗号的单个唤醒词，逐音节自动映射 ju->jv, qu->qv, xu->xv 等（目标长度均 <= 原长度） */
    if (strchr(tmp, ',') == NULL)
    {
        char rebuilt[64] = {0};
        size_t rlen = 0;
        char *saveptr = NULL;
        char *tok = strtok_r(tmp, " ", &saveptr);
        while (tok)
        {
            const char *mapped = remap_duilite_syllable(tok);
            size_t mlen = strlen(mapped);
            if (rlen + (rlen ? 1 : 0) + mlen >= sizeof(rebuilt))
                break;
            if (rlen > 0)
                rebuilt[rlen++] = ' ';
            memcpy(rebuilt + rlen, mapped, mlen);
            rlen += mlen;
            rebuilt[rlen] = '\0';
            tok = strtok_r(NULL, " ", &saveptr);
        }
        snprintf(s, 64, "%s", rebuilt);
    }
    else
    {
        snprintf(s, 64, "%s", tmp);
    }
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
 * @brief 严格校验单个唤醒词：禁止逗号（防 words/thresh/major 个数失配报错），
 *        要求 2~6 个音节且每个音节都在 wakeup.bin 407 音节声学词典中
 */
static int is_valid_single_wake_word(const char *s)
{
    if (!s || !s[0])
        return 0;
    size_t len = strlen(s);
    if (len >= 64 || strchr(s, ',') != NULL)
        return 0;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || c == ' '))
            return 0;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", s);
    int syl_cnt = 0;
    char *saveptr = NULL;
    char *tok = strtok_r(buf, " ", &saveptr);
    while (tok)
    {
        if (!is_duilite_syllable(tok))
            return 0;
        syl_cnt++;
        tok = strtok_r(NULL, " ", &saveptr);
    }
    return (syl_cnt >= 2 && syl_cnt <= 6);
}

/**
 * @brief 根据唤醒词声学特征推荐默认阈值
 *
 * 自定义词关闭了二次校验(DCHECK=0)，过低阈值(0.13~0.14)会导致环境人声/电视声频繁误唤醒。
 * 结合音节数与 filler.list 竞争惩罚给出平衡值：
 *  - 原厂「zhi ban zhi ban」(开启二次校验): 0.28
 *  - 2~3 音节短词(误触风险高): 0.22
 *  - 含高竞争惩罚音节(xiao/bai/chang/hong)的 4+ 音节词: 0.18
 *  - 其他 4+ 音节词: 0.20
 */
static const char *recommended_wake_thresh(const char *pinyin)
{
    if (!pinyin || strcmp(pinyin, "zhi ban zhi ban") == 0)
        return "0.28";
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", pinyin);
    int syl_cnt = 0;
    int has_high_filler = 0;
    char *saveptr = NULL;
    char *tok = strtok_r(buf, " ", &saveptr);
    while (tok)
    {
        syl_cnt++;
        if (strcmp(tok, "xiao") == 0 || strcmp(tok, "bai") == 0 ||
            strcmp(tok, "chang") == 0 || strcmp(tok, "hong") == 0)
        {
            has_high_filler = 1;
        }
        tok = strtok_r(NULL, " ", &saveptr);
    }
    if (syl_cnt <= 3)
        return "0.22";
    if (has_high_filler)
        return "0.18";
    return "0.20";
}

/**
 * @brief 检查命令词列表是否为合法纯 ASCII 小写拼音词条（允许逗号分隔多个本地命令词）
 */
static int is_valid_wake_pinyin_list(const char *s, size_t max_len)
{
    if (!s || !s[0])
        return 0;
    size_t len = strlen(s);
    if (len >= max_len)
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

static int is_valid_thresh_str_list(const char *s, size_t max_len)
{
    if (!s || !s[0])
        return 0;
    size_t len = strlen(s);
    if (len >= max_len)
        return 0;
    int has_digit = 0;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)s[i];
        if (c >= '0' && c <= '9')
            has_digit = 1;
        else if (c != '.' && c != ',')
            return 0;
    }
    return has_digit;
}

/**
 * @brief 纯整数解析单个阈值字符串（千分位，如 "0.14" -> 140），完全不依赖 libc 浮点 ABI
 */
static int parse_thresh_milli(const char *s)
{
    if (!s || !s[0])
        return -1;
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s < '0' || *s > '9')
        return -1;
    int whole = 0;
    while (*s >= '0' && *s <= '9')
    {
        whole = whole * 10 + (*s - '0');
        if (whole > 10)
            return 10000;
        s++;
    }
    int frac = 0;
    int scale = 100;
    if (*s == '.')
    {
        s++;
        while (*s >= '0' && *s <= '9')
        {
            if (scale >= 1)
            {
                frac += (*s - '0') * scale;
                scale /= 10;
            }
            s++;
        }
    }
    while (*s == ' ' || *s == '\t')
        s++;
    if (*s != '\0')
        return -1;
    return whole * 1000 + frac;
}

/**
 * @brief 按唤醒词类型校正阈值（纯整数比较，避免软/硬浮点 ABI 风险）
 *
 * 规则：
 *  - 阈值缺失或无法解析：回退推荐值
 *  - 任意词 < 0.06：抬到 0.08，避免满屋误唤醒
 *  - 任意词 > 0.35：限幅回推荐值，避免彻底喊不醒
 *  - 0.06 ~ 0.35 之间尊重用户手动配置（不再强压自定义词 > 0.22 回低阈值，方便防误触）
 *
 * @param word    生效的唤醒词（用于判断是否原厂词及声学特征）
 * @param in      输入阈值字符串（可为空/非法）
 * @param out     输出缓冲区，始终写入最终采用的阈值字符串
 * @param out_sz  输出缓冲区大小
 * @return 1=已修正，0=输入值合法且无需修改
 */
static int normalize_wake_thresh(const char *word, const char *in, char *out, size_t out_sz)
{
    const char *rec = recommended_wake_thresh(word);
    int tv = parse_thresh_milli(in);

    if (!in || !in[0] || tv < 0)
    {
        snprintf(out, out_sz, "%s", rec);
        return 1;
    }
    if (tv < 60)
    {
        snprintf(out, out_sz, "0.08");
        return (strcmp(in, "0.08") != 0);
    }
    if (tv > 350)
    {
        snprintf(out, out_sz, "%s", rec);
        return (strcmp(in, rec) != 0);
    }
    snprintf(out, out_sz, "%s", in);
    return 0;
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
 * @brief 隔离 /var/upgrade 下的同名第三方残留模型文件
 *
 * libsair_asr.so 对相对文件名会优先尝试 /var/upgrade/<name>，再回退
 * /usr/local/resource/duilite/<name>。若第三方固件在 /var/upgrade 残留旧版/损坏的
 * wakeup.bin 等文件，会始终遮蔽原厂模型导致 new fespl failed、彻底无法唤醒。
 * 只要原厂目录存在同名文件且 /var/upgrade 也有残留，就重命名为 .stale。
 */
static void quarantine_upgrade_shadow(const char *name)
{
    char stock[384];
    char up[384];
    char dst[420];
    if (!name || !name[0])
        return;
    snprintf(stock, sizeof(stock), "/usr/local/resource/duilite/%s", name);
    snprintf(up, sizeof(up), "/var/upgrade/%s", name);
    if (access(stock, R_OK) == 0 && access(up, F_OK) == 0)
    {
        snprintf(dst, sizeof(dst), "/var/upgrade/%s.stale", name);
        if (rename(up, dst) == 0)
            PLOG_W("WAKEUP", "发现 /var/upgrade/%s 残留(会遮蔽原厂唤醒资源), 已重命名为 .stale", name);
        else
            PLOG_W("WAKEUP", "隔离 /var/upgrade/%s 失败: %s", name, strerror(errno));
    }
}

/**
 * @brief 读取并校验资源路径，持久化配置只保存「纯文件名」
 *
 * 铁律：libsair_asr.so 会自行拼接 /usr/local/resource/duilite/<配置值>，
 * 若把绝对路径写进 config（如 /usr/local/resource/duilite/wakeup.bin），
 * 会被拼成 /usr/local/resource/duilite//usr/local/resource/duilite/wakeup.bin，
 * 导致 new fespl failed 并且唤醒彻底失效。因此这里只写纯文件名，内存中才保存绝对路径。
 */
static void load_or_heal_res_path(const char *cfg_key, char *path, int path_size,
                                  const char *fallback_abs, int *need_sync)
{
    char raw[256] = {0};
    char name[256] = {0};
    char abs_path[512] = {0};
    const char *slash = strrchr(fallback_abs, '/');
    const char *fallback_name = slash ? slash + 1 : fallback_abs;

    int ret = get_config(cfg_key, raw, sizeof(raw));
    if (ret >= 0 && raw[0] != '\0' && is_printable_ascii(raw))
    {
        /* 绝对路径或含目录的脏值一律取 basename 规整为纯文件名 */
        const char *base = strrchr(raw, '/');
        snprintf(name, sizeof(name), "%s", base ? base + 1 : raw);
    }

    /* 只接受原厂资源目录中真实存在的文件名，绝不加载 /var/upgrade 下任意第三方模型 */
    if (name[0] != '\0')
    {
        snprintf(abs_path, sizeof(abs_path), "/usr/local/resource/duilite/%s", name);
        if (access(abs_path, R_OK) != 0)
            name[0] = '\0';
    }

    if (name[0] == '\0')
    {
        snprintf(name, sizeof(name), "%s", fallback_name);
        snprintf(abs_path, sizeof(abs_path), "%s", fallback_abs);
        PLOG_W("WAKEUP", "持久化资源配置 %s 缺失或无效([%s]), 已回退为原厂 [%s]", cfg_key, raw, name);
        if (set_config(cfg_key, name, (int)strlen(name) + 1) >= 0)
            *need_sync = 1;
    }
    else if (ret < 0 || strcmp(raw, name) != 0)
    {
        PLOG_W("WAKEUP", "持久化资源配置 %s 已规整为原厂文件名: [%s] -> [%s]", cfg_key, raw, name);
        if (set_config(cfg_key, name, (int)strlen(name) + 1) >= 0)
            *need_sync = 1;
    }
    snprintf(path, (size_t)path_size, "%s", abs_path);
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

    /* 读取产品ID，缺失、为空或被第三方固件写脏（非纯数字）时自愈写回 config.bin，
     * 注意 libsair_asr.so 内部直接调 get_config("DUI_AI_PRODUCT_ID")，必须落盘不能只改内存变量 */
    ret = get_config("DUI_AI_PRODUCT_ID", g_product_id, sizeof(g_product_id));
    if (ret < 0 || g_product_id[0] == '\0' || !is_digits_ascii(g_product_id))
    {
        PLOG_W("WAKEUP", "持久化 DUI_AI_PRODUCT_ID 缺失或非法(ret=%d val=[%s]), 自愈重置为 278577032",
               ret, g_product_id);
        set_config("DUI_AI_PRODUCT_ID", "278577032", 10);
        need_sync = 1;
        snprintf(g_product_id, sizeof(g_product_id), "278577032");
    }

    /* 读取设备ID */
    ret = get_config("DUI_AI_DEVICE_ID", g_device_id, sizeof(g_device_id));
    if (ret < 0 || !is_printable_ascii(g_device_id))
        g_device_id[0] = '\0';

    /* 读取主唤醒词，严防中文/非词典音节/逗号多词传入 libduilite_fespl.so 导致初始化失败或崩溃 */
    char raw_persisted_main[64] = {0};
    ret = get_config("MAIN_WAKE_WORD", g_main_wake_word, sizeof(g_main_wake_word));
    if (ret >= 0 && g_main_wake_word[0] != '\0')
    {
        snprintf(raw_persisted_main, sizeof(raw_persisted_main), "%s", g_main_wake_word);
        normalize_wake_pinyin(g_main_wake_word);
    }
    if (ret >= 0 && g_main_wake_word[0] != '\0' && !is_valid_single_wake_word(g_main_wake_word))
    {
        PLOG_W("WAKEUP", "检测到持久化 MAIN_WAKE_WORD 非法或不在离线词典([%s]), 自动自愈重置为 zhi ban zhi ban",
               raw_persisted_main);
        snprintf(g_main_wake_word, sizeof(g_main_wake_word), "zhi ban zhi ban");
        snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "0.28");
        set_config("MAIN_WAKE_WORD", g_main_wake_word, (int)strlen(g_main_wake_word) + 1);
        set_config("MAIN_WAKE_THRESH", g_main_wake_thresh, (int)strlen(g_main_wake_thresh) + 1);
        const char *def_dchk = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
        set_config("DCHECK_CONFIG", def_dchk, (int)strlen(def_dchk) + 1);
        need_sync = 1;
    }
    else if (ret >= 0 && g_main_wake_word[0] != '\0' && strcmp(raw_persisted_main, g_main_wake_word) != 0)
    {
        PLOG_I("WAKEUP", "持久化 MAIN_WAKE_WORD 自动纠偏: [%s] -> [%s]", raw_persisted_main, g_main_wake_word);
        set_config("MAIN_WAKE_WORD", g_main_wake_word, (int)strlen(g_main_wake_word) + 1);
        need_sync = 1;
    }
    else if (ret < 0 || g_main_wake_word[0] == '\0')
    {
        snprintf(g_main_wake_word, sizeof(g_main_wake_word), "zhi ban zhi ban");
        set_config("MAIN_WAKE_WORD", g_main_wake_word, (int)strlen(g_main_wake_word) + 1);
        need_sync = 1;
    }

    /* 读取主唤醒词阈值，缺失/非法/含逗号时自愈回退推荐默认值；可用但过高/过低时自动校正 */
    ret = get_config("MAIN_WAKE_THRESH", g_main_wake_thresh, sizeof(g_main_wake_thresh));
    int th_commas = count_char_in_str(g_main_wake_thresh, ',');
    if (ret < 0 || th_commas > 0 || parse_thresh_milli(g_main_wake_thresh) < 0)
    {
        const char *safe_th = recommended_wake_thresh(g_main_wake_word);
        PLOG_W("WAKEUP", "持久化 MAIN_WAKE_THRESH 缺失或非法([%s]), 重置为 %s",
               g_main_wake_thresh, safe_th);
        set_config("MAIN_WAKE_THRESH", safe_th, (int)strlen(safe_th) + 1);
        need_sync = 1;
        snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "%s", safe_th);
    }
    else
    {
        char fixed_th[16] = {0};
        if (normalize_wake_thresh(g_main_wake_word, g_main_wake_thresh, fixed_th, sizeof(fixed_th)))
        {
            PLOG_W("WAKEUP", "持久化 MAIN_WAKE_THRESH=[%s] 不适合唤醒词[%s], 自动校正为 %s",
                   g_main_wake_thresh, g_main_wake_word, fixed_th);
            set_config("MAIN_WAKE_THRESH", fixed_th, (int)strlen(fixed_th) + 1);
            need_sync = 1;
            snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "%s", fixed_th);
        }
    }

    /* 校验并规整 MAJOR_CONFIG 与 DCHECK_CONFIG，确保与 1 主词 + 15 命令词长度严格对齐 */
    {
        const char *std_major = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
        char maj_buf[64] = {0};
        int mret = get_config("MAJOR_CONFIG", maj_buf, sizeof(maj_buf));
        if (mret < 0 || strcmp(maj_buf, std_major) != 0)
        {
            PLOG_W("WAKEUP", "持久化 MAJOR_CONFIG 异常([%s]), 自愈重置为 %s", maj_buf, std_major);
            set_config("MAJOR_CONFIG", std_major, (int)strlen(std_major) + 1);
            need_sync = 1;
        }

        char dchk_buf[64] = {0};
        int dret = get_config("DCHECK_CONFIG", dchk_buf, sizeof(dchk_buf));
        int dchk_ok = (dret >= 0 && count_char_in_str(dchk_buf, ',') == 15);
        if (dchk_ok)
        {
            for (size_t i = 0; dchk_buf[i]; i++)
            {
                char dc = dchk_buf[i];
                if (dc != '0' && dc != '1' && dc != ',') { dchk_ok = 0; break; }
            }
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

    /* 读取并校验可选的自定义唤醒词和本地命令词配置
     * 铁律: libsair_asr.so 只判断 get_config("CUSTOM_WAKE_WORD") != -1，不判空串!
     *       一旦把 CUSTOM_WAKE_WORD 写成 ""，会拼出尾部空词条触发 libduilite_fespl.so 0x1573dc 空指针崩溃!
     *       因此严禁向 CUSTOM_WAKE_WORD/CUSTOM_WAKE_THRESH 写入 ""，若键已存在且非法或为空则镜像为主唤醒词。 */
    int custom_key_exists = (get_config("CUSTOM_WAKE_WORD", g_custom_wake_word, sizeof(g_custom_wake_word)) != -1);
    if (custom_key_exists)
    {
        char raw_cw[64] = {0};
        snprintf(raw_cw, sizeof(raw_cw), "%s", g_custom_wake_word);
        normalize_wake_pinyin(g_custom_wake_word);
        if (g_custom_wake_word[0] == '\0' || !is_valid_single_wake_word(g_custom_wake_word))
        {
            PLOG_W("WAKEUP", "持久化 CUSTOM_WAKE_WORD 为空或非法([%s]), 自愈镜像为主唤醒词([%s])",
                   raw_cw, g_main_wake_word);
            snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "%s", g_main_wake_word);
            set_config("CUSTOM_WAKE_WORD", g_custom_wake_word, (int)strlen(g_custom_wake_word) + 1);
            need_sync = 1;
        }
        else if (strcmp(raw_cw, g_custom_wake_word) != 0)
        {
            set_config("CUSTOM_WAKE_WORD", g_custom_wake_word, (int)strlen(g_custom_wake_word) + 1);
            need_sync = 1;
        }
    }
    int cthresh_key_exists = (get_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh, sizeof(g_custom_wake_thresh)) != -1);
    if (custom_key_exists || cthresh_key_exists)
    {
        if (g_custom_wake_thresh[0] == '\0' || count_char_in_str(g_custom_wake_thresh, ',') > 0 ||
            parse_thresh_milli(g_custom_wake_thresh) < 0)
        {
            const char *safe_cth = g_main_wake_thresh[0] ? g_main_wake_thresh : recommended_wake_thresh(g_main_wake_word);
            snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", safe_cth);
            set_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh, (int)strlen(g_custom_wake_thresh) + 1);
            need_sync = 1;
        }
        else
        {
            char fixed_cth[16] = {0};
            const char *cw_for_th = g_custom_wake_word[0] ? g_custom_wake_word : g_main_wake_word;
            if (normalize_wake_thresh(cw_for_th, g_custom_wake_thresh, fixed_cth, sizeof(fixed_cth)))
            {
                PLOG_W("WAKEUP", "持久化 CUSTOM_WAKE_THRESH=[%s] 自动校正为 %s", g_custom_wake_thresh, fixed_cth);
                snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", fixed_cth);
                set_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh, (int)strlen(g_custom_wake_thresh) + 1);
                need_sync = 1;
            }
        }
    }
    if (get_config("LOCAL_COMMAND_WORD", g_local_command_word, sizeof(g_local_command_word)) < 0 ||
        !is_valid_wake_pinyin_list(g_local_command_word, sizeof(g_local_command_word)) ||
        count_char_in_str(g_local_command_word, ',') != 14)
    {
        const char *def_cmd = "sheng yin da yi dian,sheng yin xiao yi dian,shang yi shou,xia yi shou,ji xv bo fang,zan ting bo fang,xun huan bo fang,dan qv xun huan,sui ji bo fang,bang wo shou cang,qv xiao shou cang,sheng yin tiao dao zui da,sheng yin tiao dao zui xiao,bo fang ge qv,ting zhi bo fang";
        PLOG_W("WAKEUP", "持久化 LOCAL_COMMAND_WORD 缺失或异常, 自愈恢复原厂 15 条命令词");
        snprintf(g_local_command_word, sizeof(g_local_command_word), "%s", def_cmd);
        set_config("LOCAL_COMMAND_WORD", def_cmd, (int)strlen(def_cmd) + 1);
        need_sync = 1;
    }
    if (get_config("LOCAL_COMMAND_THRESH", g_local_command_thresh, sizeof(g_local_command_thresh)) < 0 ||
        !is_valid_thresh_str_list(g_local_command_thresh, sizeof(g_local_command_thresh)) ||
        count_char_in_str(g_local_command_thresh, ',') != 14)
    {
        const char *def_cmd_th = "0.26,0.20,0.44,0.44,0.34,0.38,0.36,0.22,0.30,0.28,0.24,0.32,0.34,0.36,0.26";
        PLOG_W("WAKEUP", "持久化 LOCAL_COMMAND_THRESH 缺失或异常, 自愈恢复原厂阈值");
        snprintf(g_local_command_thresh, sizeof(g_local_command_thresh), "%s", def_cmd_th);
        set_config("LOCAL_COMMAND_THRESH", def_cmd_th, (int)strlen(def_cmd_th) + 1);
        need_sync = 1;
    }

    /* 支持从 /var/upgrade/wake_word.conf 覆盖唤醒词与阈值（严格校验离线词典音节 + 自动纠偏 ju/qu/xu） */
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
                char raw_in[64];
                snprintf(raw_in, sizeof(raw_in), "%s", w_main);
                normalize_wake_pinyin(w_main);
                if (!is_valid_single_wake_word(w_main))
                {
                    PLOG_W("WAKEUP", "wake_word.conf 中 main=[%s](规整后=[%s]) 含离线词典不支持的音节或格式错误, 自愈回退原厂词",
                           raw_in, w_main);
                    snprintf(g_main_wake_word, sizeof(g_main_wake_word), "zhi ban zhi ban");
                    snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "0.28");
                    const char *stock_d = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
                    set_config("MAIN_WAKE_WORD", g_main_wake_word, (int)strlen(g_main_wake_word) + 1);
                    set_config("MAIN_WAKE_THRESH", g_main_wake_thresh, (int)strlen(g_main_wake_thresh) + 1);
                    set_config("DCHECK_CONFIG", stock_d, (int)strlen(stock_d) + 1);
                    need_sync = 1;
                }
                else
                {
                    if (strcmp(raw_in, w_main) != 0)
                        PLOG_I("WAKEUP", "wake_word.conf 唤醒词自动规整纠偏: [%s] -> [%s]", raw_in, w_main);
                    snprintf(g_main_wake_word, sizeof(g_main_wake_word), "%s", w_main);
                    int is_stock = (strcmp(g_main_wake_word, "zhi ban zhi ban") == 0);
                    /* 阈值只取 conf 里显式写的合法单值；未写/非法时按音节声学特征智能推荐默认阈值。
                     * 高于自定义词上限(0.22)的值会被自动降回推荐灵敏度，避免"必须靠近大声喊才醒"。 */
                    int wth_ok = (w_thresh[0] && count_char_in_str(w_thresh, ',') == 0 &&
                                  parse_thresh_milli(w_thresh) >= 0);
                    char fixed_th[16] = {0};
                    const char *mth = recommended_wake_thresh(g_main_wake_word);
                    if (wth_ok)
                    {
                        if (normalize_wake_thresh(g_main_wake_word, w_thresh, fixed_th, sizeof(fixed_th)))
                        {
                            PLOG_W("WAKEUP", "wake_word.conf 阈值 %s 不适合唤醒词[%s], 自动校正为 %s",
                                   w_thresh, g_main_wake_word, fixed_th);
                        }
                        mth = fixed_th;
                    }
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
            int custom_valid = 0;
            if (w_custom[0])
            {
                normalize_wake_pinyin(w_custom);
                if (!is_valid_single_wake_word(w_custom))
                {
                    PLOG_W("WAKEUP", "wake_word.conf 中 custom=[%s] 非法或不在离线词典, 已拒绝应用", w_custom);
                }
                else
                {
                    custom_valid = 1;
                    snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "%s", w_custom);
                    char fixed_cth[16] = {0};
                    if (w_cthresh[0] && count_char_in_str(w_cthresh, ',') == 0 &&
                        parse_thresh_milli(w_cthresh) >= 0)
                    {
                        if (normalize_wake_thresh(g_custom_wake_word, w_cthresh, fixed_cth, sizeof(fixed_cth)))
                            PLOG_W("WAKEUP", "wake_word.conf 中 custom_thresh=%s 已自动校正为 %s",
                                   w_cthresh, fixed_cth);
                        snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", fixed_cth);
                    }
                    else
                        snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s",
                                 recommended_wake_thresh(g_custom_wake_word));
                    int rc_cw = set_config("CUSTOM_WAKE_WORD", g_custom_wake_word,
                                           (int)strlen(g_custom_wake_word) + 1);
                    int rc_ct = set_config("CUSTOM_WAKE_THRESH", g_custom_wake_thresh,
                                           (int)strlen(g_custom_wake_thresh) + 1);
                    if (rc_cw < 0 || rc_ct < 0)
                        PLOG_W("WAKEUP", "set_config 写入副唤醒词异常: word=%d thresh=%d", rc_cw, rc_ct);
                    need_sync = 1;
                }
            }
            if (!custom_valid && (custom_key_exists || cthresh_key_exists))
            {
                /* libsair_asr.so 只要检测到 CUSTOM_WAKE_WORD 键存在(!=-1)就会传给 DUILite，
                 * 写 "" 会导致 SIGSEGV；未配置 custom= 或 custom= 非法被拒时都必须把持久化
                 * CUSTOM_WAKE_WORD/THRESH 强制镜像为当前主唤醒词，防残留旧词/脏词条导致
                 * 重启后 ASR 初始化失败或唤醒词与界面显示不一致。 */
                PLOG_I("WAKEUP", "wake_word.conf 未配置有效 custom=, 将已存在的 CUSTOM_WAKE_WORD 同步为主唤醒词([%s])",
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
        else
        {
            /* 没有 wake_word.conf = 用户期望原厂唤醒词。
             * 唤醒词/阈值/DCHECK 持久化在独立 config 分区(nand0p3)，清空 /var/upgrade、
             * 救砖/复位脚本、重新刷机都动不到它；显式将主/副唤醒词与 DCHECK 全量校准回原厂。 */
            const char *stock_w = "zhi ban zhi ban";
            const char *stock_t = "0.28";
            const char *stock_d = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
            char cur_d[64] = {0};
            int dret2 = get_config("DCHECK_CONFIG", cur_d, sizeof(cur_d));
            int custom_mismatch = ((custom_key_exists && strcmp(g_custom_wake_word, stock_w) != 0) ||
                                   (cthresh_key_exists && strcmp(g_custom_wake_thresh, stock_t) != 0));
            if (strcmp(g_main_wake_word, stock_w) != 0 ||
                strcmp(g_main_wake_thresh, stock_t) != 0 ||
                dret2 < 0 || strcmp(cur_d, stock_d) != 0 ||
                custom_mismatch)
            {
                PLOG_W("WAKEUP", "无 wake_word.conf 但持久化唤醒配置非原厂(main=[%s] thresh=[%s] dcheck=[%s]), 校准回原厂",
                       g_main_wake_word, g_main_wake_thresh, cur_d);
                snprintf(g_main_wake_word, sizeof(g_main_wake_word), "%s", stock_w);
                snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "%s", stock_t);
                set_config("MAIN_WAKE_WORD", stock_w, (int)strlen(stock_w) + 1);
                set_config("MAIN_WAKE_THRESH", stock_t, (int)strlen(stock_t) + 1);
                set_config("DCHECK_CONFIG", stock_d, (int)strlen(stock_d) + 1);
                if (custom_key_exists || cthresh_key_exists)
                {
                    snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "%s", stock_w);
                    snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "%s", stock_t);
                    set_config("CUSTOM_WAKE_WORD", stock_w, (int)strlen(stock_w) + 1);
                    set_config("CUSTOM_WAKE_THRESH", stock_t, (int)strlen(stock_t) + 1);
                }
                need_sync = 1;
            }
            PLOG_I("WAKEUP", "唤醒配置(原厂): main=[%s] thresh=[%s]", g_main_wake_word, g_main_wake_thresh);
        }
    }

    /* 先隔离 /var/upgrade 下会遮蔽原厂模型的第三方残留同名文件，再校验配置 */
    quarantine_upgrade_shadow("wakeup.bin");
    quarantine_upgrade_shadow("vad_bnn.bin");
    quarantine_upgrade_shadow("AEC_ch3-2-ch2_1ref_common_20181226_v0.9.4.bin");
    quarantine_upgrade_shadow("UDA_asr_ch2_2_ch2_40mm_20181226_v1.1.0.8_wkppost1_asrpost0_v2.bin");
    quarantine_upgrade_shadow("wakeup_in_malls.bin");
    /* 读取并校验唤醒模型 / VAD / AEC / UDA / 商城模式资源路径（路径失效时自愈回退原生路径） */
    load_or_heal_res_path("DUILITE_WAKEUP_RES", g_wakeup_res_path, sizeof(g_wakeup_res_path),
                          "/usr/local/resource/duilite/wakeup.bin", &need_sync);
    load_or_heal_res_path("DUILITE_VAD_RES", g_vad_res_path, sizeof(g_vad_res_path),
                          "/usr/local/resource/duilite/vad_bnn.bin", &need_sync);
    load_or_heal_res_path("DUILITE_AEC_RES", g_aec_res_path, sizeof(g_aec_res_path),
                          "/usr/local/resource/duilite/AEC_ch3-2-ch2_1ref_common_20181226_v0.9.4.bin", &need_sync);
    load_or_heal_res_path("DUILITE_UDA_RES", g_uda_res_path, sizeof(g_uda_res_path),
                          "/usr/local/resource/duilite/UDA_asr_ch2_2_ch2_40mm_20181226_v1.1.0.8_wkppost1_asrpost0_v2.bin", &need_sync);
    {
        char malls_th[16] = {0};
        if (get_config("MAIN_WAKE_THRESH_IN_MALLS", malls_th, sizeof(malls_th)) < 0 ||
            !is_valid_thresh_str(malls_th))
        {
            set_config("MAIN_WAKE_THRESH_IN_MALLS", "0.32", 5);
            need_sync = 1;
        }
        char malls_res[256] = {0};
        load_or_heal_res_path("DUILITE_WAKEUP_IN_MALLS_RES", malls_res, sizeof(malls_res),
                              "/usr/local/resource/duilite/wakeup_in_malls.bin", &need_sync);
    }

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
    if (!mod || mod->paused || !mod->started)
        return;
    if (!mod->use_open_kws && (!mod->asr_handle || !mod->f_asr_feed_data))
        return;
    if (mod->use_open_kws && !mod->open_kws)
        return;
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
        {
            if (mod->use_open_kws)
            {
                float prob = 0.0f;
                int hit_cls = kws_engine_feed_3ch((kws_engine_t *)mod->open_kws, aligned, frames, &prob);
                if (hit_cls > 0)
                {
                    const char *kw_name = (hit_cls == 1) ? "智伴智伴" : "你好小智";
                    PLOG_I("WAKEUP", "开源KWS检测到唤醒[%s]! prob=%.3f", kw_name, prob);
                    if (mod->on_wakeup)
                        mod->on_wakeup(0, mod->wakeup_user_data);
                }
            }
            else
            {
                mod->f_asr_feed_data(mod->asr_handle, aligned,
                                     frames * 3 * sizeof(int16_t)); /* 字节数(9fb80 反汇编定论: len 累加进写pos) */
            }
        }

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
/* 记录最近一次 call_asr_init_with_diag 捕获到的诊断是否命中授权/profile 错误：
 * -1=未捕获(未知), 0=已捕获但非授权错误(例如唤醒词/资源异常), 1=明确命中授权/profile 错误 */
static int g_asr_last_auth_fail = -1;
/* 授权/profile 预存在但初始化失败且原因未知(diag=-1)的连续次数, 成功后清零, >=3 才清理缓存 */
static int g_profile_unknown_fail_streak = 0;
/* read_flag("sbcAI") 明确返回失败的连续次数(排除 EBUSY/EAGAIN 等瞬时忙), 用于开源 KWS 防误降级 */
static int g_sbc_missing_streak = 0;

/* 捕获 libsair_asr.so 在 asr_engine_init 期间输出到 stdout/stderr 的诊断日志，
 * 仅在单线程冷启动阶段启用 dup2，后台多线程补跑时传 capture_stdio=0 严防 stdio 竞态 */
static void *call_asr_init_with_diag(wakeup_module_t *mod, asr_config_t *cfg,
                                     const char *stage, int capture_stdio)
{
    g_asr_last_auth_fail = -1;
    const char *cap_path = "/tmp/asr_init_diag.log";
    int saved_out = -1;
    int saved_err = -1;
    int redirected = 0;
    if (capture_stdio)
    {
        saved_out = dup(STDOUT_FILENO);
        saved_err = dup(STDERR_FILENO);
        if (saved_out >= 0 && saved_err >= 0)
        {
            int cap_fd = open(cap_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
            if (cap_fd >= 0)
            {
                fflush(stdout);
                fflush(stderr);
                dup2(cap_fd, STDOUT_FILENO);
                dup2(cap_fd, STDERR_FILENO);
                close(cap_fd);
                redirected = 1;
            }
        }
    }

    void *handle = mod->f_asr_init(cfg);

    if (redirected)
    {
        fflush(stdout);
        fflush(stderr);
        dup2(saved_out, STDOUT_FILENO);
        dup2(saved_err, STDERR_FILENO);
    }
    if (saved_out >= 0) close(saved_out);
    if (saved_err >= 0) close(saved_err);

    if (!handle)
    {
        struct stat sp_st;
        if (stat("/tmp/saveprofile.txt", &sp_st) == 0)
            PLOG_E("WAKEUP", "[%s] /tmp/saveprofile.txt 存在, size=%ld", stage, (long)sp_st.st_size);
        else
            PLOG_E("WAKEUP", "[%s] /tmp/saveprofile.txt 不存在 (errno=%d)", stage, errno);

        if (redirected)
        {
            FILE *cf = fopen(cap_path, "r");
            if (cf)
            {
                char line[256];
                int logged = 0;
                int saw_auth_err = 0;
                while (fgets(line, sizeof(line), cf))
                {
                    char *nl = strpbrk(line, "\r\n");
                    if (nl) *nl = '\0';
                    if (line[0] == '\0') continue;
                    if (strstr(line, "device profile") || strstr(line, "deviceProfile") ||
                        strstr(line, "check auth error") || strstr(line, "saveprofile"))
                        saw_auth_err = 1;
                    if (logged < 24)
                        PLOG_E("WAKEUP", "[%s] libsair_asr: %s", stage, line);
                    logged++;
                }
                if (logged > 0)
                    g_asr_last_auth_fail = saw_auth_err;
                else
                    PLOG_E("WAKEUP", "[%s] libsair_asr 无 stdout/stderr 输出", stage);
                fclose(cf);
            }
        }
    }
    if (redirected)
        unlink(cap_path);
    return handle;
}

#define WAKEUP_PROFILE_TMP   "/tmp/saveprofile.txt"
#define WAKEUP_PROFILE_CACHE "/var/upgrade/.saveprofile.cache"
/* 有效本机授权为 256 B 可打印 ASCII 加密串；残缺桩文件（如 54 B）或含二进制脏字节的文件
 * 一律视为无效并清理，严防脏缓存固化。 */
#define WAKEUP_PROFILE_MIN   128

static int is_valid_profile_buf(const char *buf, size_t n)
{
    if (!buf || n < WAKEUP_PROFILE_MIN || n > 4096)
        return 0;
    size_t printable = 0;
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)buf[i];
        if (c >= 0x21 && c <= 0x7e)
        {
            printable++;
        }
        else if (c != ' ' && c != '\r' && c != '\n' && c != '\t')
        {
            return 0;
        }
    }
    return (printable >= WAKEUP_PROFILE_MIN) ? 1 : 0;
}

/* 预检 /tmp/saveprofile.txt 并从持久化缓存离线恢复：
 * 1) 若 /tmp/saveprofile.txt 已存在但长度/内容非法，立即清除防触发 dds 解密失败；
 * 2) 若不存在，校验 /var/upgrade/.saveprofile.cache，合法则原子恢复到 /tmp/saveprofile.txt，
 *    非法则顺手清理坏缓存。 */
static void wakeup_restore_profile_cache(void)
{
    struct stat tst;
    if (stat(WAKEUP_PROFILE_TMP, &tst) == 0)
    {
        int valid_tmp = 0;
        if (tst.st_size >= WAKEUP_PROFILE_MIN && tst.st_size <= 4096)
        {
            FILE *tf = fopen(WAKEUP_PROFILE_TMP, "rb");
            if (tf)
            {
                char tbuf[4096];
                size_t tn = fread(tbuf, 1, sizeof(tbuf), tf);
                fclose(tf);
                if (is_valid_profile_buf(tbuf, tn) && access(WAKEUP_PROFILE_TMP, R_OK | W_OK) == 0)
                    valid_tmp = 1;
            }
        }
        if (valid_tmp)
            return;
        PLOG_W("WAKEUP", "发现无效 %s (size=%ld), 已清理重建", WAKEUP_PROFILE_TMP, (long)tst.st_size);
        unlink(WAKEUP_PROFILE_TMP);
    }

    struct stat st;
    if (stat(WAKEUP_PROFILE_CACHE, &st) != 0)
        return;
    if (st.st_size < WAKEUP_PROFILE_MIN || st.st_size > 4096)
    {
        PLOG_W("WAKEUP", "清理残缺授权缓存 %s (size=%ld)", WAKEUP_PROFILE_CACHE, (long)st.st_size);
        unlink(WAKEUP_PROFILE_CACHE);
        return;
    }
    FILE *src = fopen(WAKEUP_PROFILE_CACHE, "rb");
    if (!src)
        return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf), src);
    fclose(src);
    if (!is_valid_profile_buf(buf, n))
    {
        PLOG_W("WAKEUP", "清理内容损坏的授权缓存 %s (%zu B)", WAKEUP_PROFILE_CACHE, n);
        unlink(WAKEUP_PROFILE_CACHE);
        return;
    }
    const char *tmp_out = "/tmp/saveprofile.txt.tmp";
    FILE *dst = fopen(tmp_out, "wb");
    if (!dst)
        return;
    size_t wn = fwrite(buf, 1, n, dst);
    fclose(dst);
    if (wn == n && chmod(tmp_out, 0666) == 0 && rename(tmp_out, WAKEUP_PROFILE_TMP) == 0)
    {
        PLOG_I("WAKEUP", "已从本机持久化缓存恢复 %s (%zu B)", WAKEUP_PROFILE_TMP, n);
    }
    else
    {
        unlink(tmp_out);
    }
}

/* 唤醒引擎成功初始化后，将本机 /tmp/saveprofile.txt 持久化备份到 /var/upgrade/.saveprofile.cache */
static void wakeup_save_profile_cache(void)
{
    struct stat st;
    if (stat(WAKEUP_PROFILE_TMP, &st) != 0 || st.st_size < WAKEUP_PROFILE_MIN || st.st_size > 4096)
        return;
    FILE *src = fopen(WAKEUP_PROFILE_TMP, "rb");
    if (!src)
        return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf), src);
    fclose(src);
    if (!is_valid_profile_buf(buf, n))
        return;

    /* 内容未变则跳过写入，减少闪存擦写 */
    struct stat cst;
    if (stat(WAKEUP_PROFILE_CACHE, &cst) == 0 && (size_t)cst.st_size == n)
    {
        FILE *oldf = fopen(WAKEUP_PROFILE_CACHE, "rb");
        if (oldf)
        {
            char oldbuf[4096];
            size_t on = fread(oldbuf, 1, sizeof(oldbuf), oldf);
            fclose(oldf);
            if (on == n && memcmp(buf, oldbuf, n) == 0)
                return;
        }
    }

    char tmp_cache[128];
    snprintf(tmp_cache, sizeof(tmp_cache), "%s.tmp", WAKEUP_PROFILE_CACHE);
    FILE *dst = fopen(tmp_cache, "wb");
    if (!dst)
        return;
    size_t wn = fwrite(buf, 1, n, dst);
    fflush(dst);
    fsync(fileno(dst));
    fclose(dst);
    if (wn == n && rename(tmp_cache, WAKEUP_PROFILE_CACHE) == 0)
    {
        PLOG_I("WAKEUP", "已持久化备份本机离线唤醒授权到 %s (%zu B)", WAKEUP_PROFILE_CACHE, n);
    }
    else
    {
        unlink(tmp_cache);
    }
}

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

    /* 调试/实测开关：若存在 /tmp/force_open_kws 则直接启用纯C开源唤醒引擎（不加载思必驰库） */
    if (access("/tmp/force_open_kws", F_OK) == 0)
    {
        kws_engine_t *kws = kws_engine_create("/mnt/udisk/kws_nihaoxiaozhi.bin");
        if (!kws)
            kws = kws_engine_create_from_mem(g_kws_nihaoxiaozhi_bin, g_kws_nihaoxiaozhi_len);
        if (kws)
        {
            mod->open_kws = kws;
            mod->use_open_kws = 1;
            mod->initialized = 1;
            mod->asr_init_done = 1;
            g_wakeup_mod = mod;
            if (disp)
                audio_dispatcher_register(disp, wakeup_audio_callback, mod);
            PLOG_I("WAKEUP", "检测到 /tmp/force_open_kws, 已启动内置纯C开源唤醒引擎 [智伴智伴 / 你好小智]");
            return 0;
        }
    }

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

    static int s_init_call_seq = 0;
    int capture_stdio = (++s_init_call_seq == 1) ? 1 : 0;

    /* 初始化期间临时屏蔽无 SA_RESTART 的 SIGUSR1：
     * launcher/xwebd 会在开机阶段向 sair 发送 SIGUSR1 同步音量/息屏配置，
     * 若打断 libsair_asr / libconfigpart 内部未处理 EINTR 的 open/ioctl/flock，会导致授权读取假失败。 */
    sigset_t usr1_mask, old_sigmask;
    sigemptyset(&usr1_mask);
    sigaddset(&usr1_mask, SIGUSR1);
    int sigmask_blocked = (pthread_sigmask(SIG_BLOCK, &usr1_mask, &old_sigmask) == 0);

    /* 优先校验或恢复本机离线授权缓存 */
    wakeup_restore_profile_cache();
#ifdef ASR_AUTH_HOOK
    /* 鉴权钩子构建(ASR_AUTH_HOOK=1): libsair_asr 只要发现 /tmp/saveprofile.txt 存在就跳过
     * get_service_license 分支, 直接 duilite_library_load(鉴权由 asr_auth_hook.c 的 dds_* 钩子放行)。
     * 本机没有缓存时写入占位 profile(256 个可打印字符, 与原厂格式等长), 让引擎按已授权路径初始化。 */
    if (access(WAKEUP_PROFILE_TMP, F_OK) != 0)
    {
        char placeholder[257];
        for (int i = 0; i < 256; i++)
            placeholder[i] = (char)('A' + (i * 7) % 26);
        placeholder[256] = '\0';
        FILE *pf = fopen(WAKEUP_PROFILE_TMP, "wb");
        if (pf)
        {
            fwrite(placeholder, 1, 256, pf);
            fclose(pf);
            chmod(WAKEUP_PROFILE_TMP, 0666);
            PLOG_W("WAKEUP", "鉴权钩子: 已写入占位 %s 供引擎走已授权路径", WAKEUP_PROFILE_TMP);
        }
    }
#endif
    int had_preexisting_profile = (access(WAKEUP_PROFILE_TMP, F_OK) == 0);

    int used_stock_fallback = 0;
    mod->asr_handle = call_asr_init_with_diag(mod, &asr_cfg, "首次", capture_stdio);
    if (!mod->asr_handle && had_preexisting_profile && access(WAKEUP_PROFILE_TMP, F_OK) == 0)
    {
        /* 仅当诊断明确命中授权/profile 错误(==1)才立即清理缓存重签。
         * 后台补跑时 capture_stdio=0, g_asr_last_auth_fail 恒为 -1(未知), 此前用 "!= 0"
         * 判定会把非授权失败(如 misc_info 瞬时忙)也当成授权损坏, 误删本机有效授权缓存,
         * 并进而削弱下方的开源 KWS 防误降级门槛。未知原因改为连续 3 次失败后才清理。 */
        int clear_profile;
        if (g_asr_last_auth_fail == 1)
        {
            clear_profile = 1;
            g_profile_unknown_fail_streak = 0;
        }
        else if (g_asr_last_auth_fail < 0)
        {
            g_profile_unknown_fail_streak++;
            clear_profile = (g_profile_unknown_fail_streak >= 3);
        }
        else
        {
            clear_profile = 0;
            g_profile_unknown_fail_streak = 0;
        }
        if (clear_profile)
        {
            /* 若缓存恢复的 /tmp/saveprofile.txt 损坏或跨机不匹配导致 dds 认证不过，
             * 立即清除旧缓存并让 libsair_asr.so 从 /dev/misc_info 重新签发（保留用户唤醒词） */
            PLOG_W("WAKEUP", "初始化连续失败且存在旧 saveprofile(auth_diag=%d, streak=%d), 清理缓存后从硬件重新签发重试...",
                   g_asr_last_auth_fail, g_profile_unknown_fail_streak);
            g_profile_unknown_fail_streak = 0;
            unlink(WAKEUP_PROFILE_TMP);
            unlink(WAKEUP_PROFILE_CACHE);
            mod->asr_handle = call_asr_init_with_diag(mod, &asr_cfg, "重签", capture_stdio);
        }
    }
    /* 若 /tmp/saveprofile.txt 仍未生成，说明 libsair_asr 在读取唤醒词之前就因 get_service_license("sbcAI")
     * 返回非 0 提前退出（如冷启动瞬间 /dev/misc_info 短暂忙）。原地做 2 次短暂退避重试，绝不误删用户唤醒词。 */
    for (int hw_try = 1; !mod->asr_handle && access(WAKEUP_PROFILE_TMP, F_OK) != 0 && hw_try <= 2; hw_try++)
    {
        usleep(150000);
        char stage_tag[32];
        snprintf(stage_tag, sizeof(stage_tag), "硬件重试%d", hw_try);
        mod->asr_handle = call_asr_init_with_diag(mod, &asr_cfg, stage_tag, 0);
    }
    if (!mod->asr_handle && access(WAKEUP_PROFILE_TMP, F_OK) != 0)
    {
        typedef int (*read_flag_fn)(const char *, char *, int);
        read_flag_fn fn_rf = (read_flag_fn)dlsym(RTLD_DEFAULT, "read_flag");
        int rf_ret = -99, rf_err = 0;
        if (fn_rf)
        {
            char probe_buf[512] = {0};
            errno = 0;
            rf_ret = fn_rf("sbcAI", probe_buf, (int)sizeof(probe_buf));
            rf_err = errno;
        }
        PLOG_W("WAKEUP", "本机授权文件尚未就绪(misc_info sbcAI ret=%d errno=%d), 保留唤醒配置等待后台自愈补跑",
               rf_ret, rf_err);
        /* sbcAI 缺失连续计数: 仅当符号存在、返回失败、且 errno 不是瞬时忙类错误(EBUSY/EAGAIN/EINTR)时累加,
         * 其余情况(探测成功 / 符号缺失 / 设备忙)一律清零 */
        if (fn_rf && rf_ret < 0 && rf_err != EBUSY && rf_err != EAGAIN && rf_err != EINTR)
            g_sbc_missing_streak++;
        else
            g_sbc_missing_streak = 0;
        if (sigmask_blocked)
            pthread_sigmask(SIG_SETMASK, &old_sigmask, NULL);
        dlclose(mod->asr_lib);
        mod->asr_lib = NULL;

        /* 严格防误降级保护(三重条件同时满足才切内置开源唤醒引擎):
         *  1) 开机 3 秒后的后台补跑(s_init_call_seq >= 3, 即至少两次补跑之后, 距开机 >= 6s)
         *  2) read_flag 连续 2 次明确确认 /dev/misc_info 缺失 sbcAI(且 errno 非瞬时忙)
         *  3) 本机从未有过有效 .saveprofile.cache
         * 彻底杜绝正常已激活主板因冷启动 misc_info 连续瞬时忙或符号缺失被误降级
         * (误降级后不再回头加载 libsair_asr, 用户自定义唤醒词将永久失效)。 */
        if (fn_rf && g_sbc_missing_streak >= 2 && s_init_call_seq >= 3 &&
            access(WAKEUP_PROFILE_CACHE, F_OK) != 0)
        {
            kws_engine_t *kws = kws_engine_create("/mnt/udisk/kws_nihaoxiaozhi.bin");
            if (!kws)
                kws = kws_engine_create_from_mem(g_kws_nihaoxiaozhi_bin, g_kws_nihaoxiaozhi_len);
            if (kws)
            {
                mod->open_kws = kws;
                mod->use_open_kws = 1;
                mod->initialized = 1;
                mod->asr_init_done = 1;
                g_wakeup_mod = mod;
                if (disp)
                {
                    audio_dispatcher_register(disp, wakeup_audio_callback, mod);
                    PLOG_I("WAKEUP", "已注册音频分发器回调(开源KWS)");
                }
                PLOG_I("WAKEUP", "本机确认缺失 sbcAI 授权, 已自动切换内置纯C开源唤醒引擎 [智伴智伴 / 你好小智]!");
                return 0;
            }
        }
        return -1;
    }

    /* 仅当 /tmp/saveprofile.txt 已生成但引擎仍初始化失败时，才判定为唤醒词或资源配置异常并回退原厂 */
    if (!mod->asr_handle)
    {
        PLOG_W("WAKEUP", "asr_engine_init 首次失败(授权已就绪, main=[%s] thresh=[%s]), 自动回退原厂唤醒配置并重试...",
               g_main_wake_word, g_main_wake_thresh);
        wakeup_reset_to_stock();
        snprintf(g_main_wake_word, sizeof(g_main_wake_word), "zhi ban zhi ban");
        snprintf(g_main_wake_thresh, sizeof(g_main_wake_thresh), "0.28");
        memset(asr_cfg.main_wake_word, 0, sizeof(asr_cfg.main_wake_word));
        memset(asr_cfg.main_wake_thresh, 0, sizeof(asr_cfg.main_wake_thresh));
        strncpy(asr_cfg.main_wake_word, g_main_wake_word, sizeof(asr_cfg.main_wake_word) - 1);
        strncpy(asr_cfg.main_wake_thresh, g_main_wake_thresh, sizeof(asr_cfg.main_wake_thresh) - 1);
        if (g_custom_wake_word[0])
        {
            snprintf(g_custom_wake_word, sizeof(g_custom_wake_word), "zhi ban zhi ban");
            snprintf(g_custom_wake_thresh, sizeof(g_custom_wake_thresh), "0.28");
            memset(asr_cfg.custom_wake_word, 0, sizeof(asr_cfg.custom_wake_word));
            memset(asr_cfg.custom_wake_thresh, 0, sizeof(asr_cfg.custom_wake_thresh));
            strncpy(asr_cfg.custom_wake_word, g_custom_wake_word, sizeof(asr_cfg.custom_wake_word) - 1);
            strncpy(asr_cfg.custom_wake_thresh, g_custom_wake_thresh, sizeof(asr_cfg.custom_wake_thresh) - 1);
        }
        /* 同步内存中的资源路径为原厂绝对路径（防止残留 /var/upgrade 资源继续被使用） */
        snprintf(g_wakeup_res_path, sizeof(g_wakeup_res_path), "%s", "/usr/local/resource/duilite/wakeup.bin");
        snprintf(g_vad_res_path, sizeof(g_vad_res_path), "%s", "/usr/local/resource/duilite/vad_bnn.bin");
        snprintf(g_aec_res_path, sizeof(g_aec_res_path), "%s", "/usr/local/resource/duilite/AEC_ch3-2-ch2_1ref_common_20181226_v0.9.4.bin");
        snprintf(g_uda_res_path, sizeof(g_uda_res_path), "%s", "/usr/local/resource/duilite/UDA_asr_ch2_2_ch2_40mm_20181226_v1.1.0.8_wkppost1_asrpost0_v2.bin");
        memset(asr_cfg.wakeup_res_path, 0, sizeof(asr_cfg.wakeup_res_path));
        memset(asr_cfg.vad_res_path, 0, sizeof(asr_cfg.vad_res_path));
        memset(asr_cfg.aec_res_path, 0, sizeof(asr_cfg.aec_res_path));
        memset(asr_cfg.uda_res_path, 0, sizeof(asr_cfg.uda_res_path));
        strncpy(asr_cfg.wakeup_res_path, g_wakeup_res_path, sizeof(asr_cfg.wakeup_res_path) - 1);
        strncpy(asr_cfg.vad_res_path, g_vad_res_path, sizeof(asr_cfg.vad_res_path) - 1);
        strncpy(asr_cfg.aec_res_path, g_aec_res_path, sizeof(asr_cfg.aec_res_path) - 1);
        strncpy(asr_cfg.uda_res_path, g_uda_res_path, sizeof(asr_cfg.uda_res_path) - 1);
        used_stock_fallback = 1;
        mod->asr_handle = call_asr_init_with_diag(mod, &asr_cfg, "重试", capture_stdio);
    }
    if (sigmask_blocked)
        pthread_sigmask(SIG_SETMASK, &old_sigmask, NULL);

    if (!mod->asr_handle)
    {
        PLOG_E("WAKEUP", "asr_engine_init重试仍失败");
        dlclose(mod->asr_lib);
        mod->asr_lib = NULL;
        return -1;
    }

    g_profile_unknown_fail_streak = 0;
    g_sbc_missing_streak = 0;
    wakeup_save_profile_cache();
    if (used_stock_fallback)
    {
        /* 回退原厂词后必须移除失效的 wake_word.conf：否则每次开机都会重复读取同一份
         * 导致引擎初始化失败的配置，界面还显示自定义唤醒提示，用户喊自定义词永远没反应。 */
        if (access("/var/upgrade/wake_word.conf", F_OK) == 0)
        {
            if (unlink("/var/upgrade/wake_word.conf") == 0)
                PLOG_W("WAKEUP", "已移除导致ASR初始化失败的 /var/upgrade/wake_word.conf, 后续重启以原厂唤醒词[zhi ban zhi ban]为准");
            else
                PLOG_W("WAKEUP", "移除 /var/upgrade/wake_word.conf 失败: %s", strerror(errno));
        }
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

    if (mod->use_open_kws)
    {
        kws_engine_reset((kws_engine_t *)mod->open_kws);
        mod->started = 1;
        mod->paused = 0;
        PLOG_I("WAKEUP", "唤醒检测已启动 (内置纯C开源KWS: 智伴智伴 / 你好小智)");
        return 0;
    }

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
    if (mod->open_kws)
    {
        kws_engine_destroy((kws_engine_t *)mod->open_kws);
        mod->open_kws = NULL;
    }
    mod->use_open_kws = 0;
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
        if (mod->use_open_kws && mod->open_kws)
            kws_engine_reset((kws_engine_t *)mod->open_kws);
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

/**
 * @brief 将独立 config 分区 (nand0p3 / libapconfig) 中所有唤醒与思必驰资源配置恢复为原厂默认值并落盘
 *
 * 供 `sair --reset-wake`（救砖回原厂 / 翻新机复位 / 一键刷机清理模式）及 `asr_engine_init` 兜底自救调用。
 */
int wakeup_reset_to_stock(void)
{
    const char *stock_w = "zhi ban zhi ban";
    const char *stock_t = "0.28";
    const char *stock_m = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
    const char *stock_d = "1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0";
    const char *def_cmd = "sheng yin da yi dian,sheng yin xiao yi dian,shang yi shou,xia yi shou,ji xv bo fang,zan ting bo fang,xun huan bo fang,dan qv xun huan,sui ji bo fang,bang wo shou cang,qv xiao shou cang,sheng yin tiao dao zui da,sheng yin tiao dao zui xiao,bo fang ge qv,ting zhi bo fang";
    const char *def_cmd_th = "0.26,0.20,0.44,0.44,0.34,0.38,0.36,0.22,0.30,0.28,0.24,0.32,0.34,0.36,0.26";

    /* 必须写纯文件名：libsair_asr 会自动拼接 /usr/local/resource/duilite/ 前缀 */
    const char *stock_wakeup = "wakeup.bin";
    const char *stock_vad = "vad_bnn.bin";
    const char *stock_aec = "AEC_ch3-2-ch2_1ref_common_20181226_v0.9.4.bin";
    const char *stock_uda = "UDA_asr_ch2_2_ch2_40mm_20181226_v1.1.0.8_wkppost1_asrpost0_v2.bin";
    const char *stock_malls = "wakeup_in_malls.bin";

    set_config("DUI_AI_PRODUCT_ID", "278577032", 10);
    set_config("MAIN_WAKE_WORD", stock_w, (int)strlen(stock_w) + 1);
    set_config("MAIN_WAKE_THRESH", stock_t, (int)strlen(stock_t) + 1);
    set_config("MAJOR_CONFIG", stock_m, (int)strlen(stock_m) + 1);
    set_config("DCHECK_CONFIG", stock_d, (int)strlen(stock_d) + 1);
    set_config("LOCAL_COMMAND_WORD", def_cmd, (int)strlen(def_cmd) + 1);
    set_config("LOCAL_COMMAND_THRESH", def_cmd_th, (int)strlen(def_cmd_th) + 1);
    set_config("DUILITE_WAKEUP_RES", stock_wakeup, (int)strlen(stock_wakeup) + 1);
    set_config("DUILITE_VAD_RES", stock_vad, (int)strlen(stock_vad) + 1);
    set_config("DUILITE_AEC_RES", stock_aec, (int)strlen(stock_aec) + 1);
    set_config("DUILITE_UDA_RES", stock_uda, (int)strlen(stock_uda) + 1);
    set_config("MAIN_WAKE_THRESH_IN_MALLS", "0.32", 5);
    set_config("DUILITE_WAKEUP_IN_MALLS_RES", stock_malls, (int)strlen(stock_malls) + 1);

    char tmp_cw[64] = {0};
    char tmp_ct[16] = {0};
    if (get_config("CUSTOM_WAKE_WORD", tmp_cw, sizeof(tmp_cw)) != -1 ||
        get_config("CUSTOM_WAKE_THRESH", tmp_ct, sizeof(tmp_ct)) != -1)
    {
        /* 严禁写空串 ""，否则 libsair_asr.so 拼出空词条触发 fespl SIGSEGV */
        set_config("CUSTOM_WAKE_WORD", stock_w, (int)strlen(stock_w) + 1);
        set_config("CUSTOM_WAKE_THRESH", stock_t, (int)strlen(stock_t) + 1);
    }

    int rc = 0;
    if (set_config("MAIN_WAKE_WORD", stock_w, (int)strlen(stock_w) + 1) < 0)
        rc = -1;
    if (set_config("MAIN_WAKE_THRESH", stock_t, (int)strlen(stock_t) + 1) < 0)
        rc = -1;
    if (set_config("DCHECK_CONFIG", stock_d, (int)strlen(stock_d) + 1) < 0)
        rc = -1;
    sync_config();
    PLOG_I("WAKEUP", "已将独立 config 分区唤醒配置全量恢复原厂 (rc=%d)", rc);
    return rc;
}

int wakeup_run_kws_selftest(int n_wavs, char **wav_paths)
{
    kws_engine_t *eng = kws_engine_create("/mnt/udisk/kws_nihaoxiaozhi.bin");
    if (!eng)
        eng = kws_engine_create_from_mem(g_kws_nihaoxiaozhi_bin, g_kws_nihaoxiaozhi_len);
    if (!eng)
    {
        fprintf(stderr, "Failed to initialize built-in KWS engine\n");
        return 1;
    }

    int hits = 0, total = 0;
    double total_audio_ms = 0.0, total_cpu_ms = 0.0;
    const int pad_n = 9600;
    int16_t *zeros = (int16_t *)calloc((size_t)pad_n, sizeof(int16_t));

    for (int i = 0; i < n_wavs; i++)
    {
        FILE *fp = fopen(wav_paths[i], "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long fsz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (fsz <= 44) { fclose(fp); continue; }
        uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
        if (!buf) { fclose(fp); continue; }
        if ((long)fread(buf, 1, (size_t)fsz, fp) != fsz) { free(buf); fclose(fp); continue; }
        fclose(fp);

        int16_t *pcm = NULL;
        int n = 0;
        long off = 12;
        while (off + 8 <= fsz)
        {
            uint32_t csz = (uint32_t)buf[off + 4] | ((uint32_t)buf[off + 5] << 8) |
                           ((uint32_t)buf[off + 6] << 16) | ((uint32_t)buf[off + 7] << 24);
            if (memcmp(buf + off, "data", 4) == 0)
            {
                off += 8;
                if ((long)csz > fsz - off) csz = (uint32_t)(fsz - off);
                n = (int)(csz / 2);
                pcm = (int16_t *)(buf + off);
                break;
            }
            off += 8 + (long)csz;
        }
        if (!pcm || n <= 0) { free(buf); continue; }

        kws_engine_reset(eng);
        struct timespec ts0, ts1;
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        float p_max = 0.0f, p = 0.0f;
        int trig = 0;
        if (zeros && kws_engine_feed_mono(eng, zeros, pad_n, &p)) trig = 1;
        if (p > p_max) p_max = p;
        for (int pos = 0; pos < n; pos += 512)
        {
            int chunk = (n - pos > 512) ? 512 : (n - pos);
            if (kws_engine_feed_mono(eng, pcm + pos, chunk, &p)) trig = 1;
            if (p > p_max) p_max = p;
        }
        if (zeros && kws_engine_feed_mono(eng, zeros, pad_n, &p)) trig = 1;
        if (p > p_max) p_max = p;
        clock_gettime(CLOCK_MONOTONIC, &ts1);

        double dt = (double)(ts1.tv_sec - ts0.tv_sec) * 1000.0 + (double)(ts1.tv_nsec - ts0.tv_nsec) / 1e6;
        total++;
        if (trig) hits++;
        total_audio_ms += (double)(n + 2 * pad_n) / 16.0;
        total_cpu_ms += dt;
        printf("%s | trig=%d | max_p=%.4f | %.1fms\n", wav_paths[i], trig, p_max, dt);
        free(buf);
    }

    printf("SUMMARY: hits=%d/%d (%.1f%%) | audio=%.1fs | cpu=%.1fms | RTF=%.4f (%.2f%% of 1 core)\n",
           hits, total, total ? (100.0 * hits / total) : 0.0,
           total_audio_ms / 1000.0, total_cpu_ms,
           total_audio_ms > 0 ? (total_cpu_ms / total_audio_ms) : 0.0,
           total_audio_ms > 0 ? (100.0 * total_cpu_ms / total_audio_ms) : 0.0);
    free(zeros);
    kws_engine_destroy(eng);
    return 0;
}
