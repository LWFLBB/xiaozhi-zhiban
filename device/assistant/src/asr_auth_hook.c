/**
 * @file asr_auth_hook.c
 * @brief 离线唤醒引擎鉴权钩子(符号抢占)
 *
 * 仅在构建时设置 ASR_AUTH_HOOK=1 才会编译并链接进 sair(见 build.sh)。
 *
 * 背景(2026-12-31 真机核实):
 *   libsair_asr.so -> libupg_api.so:get_service_license("sbcAI") 取得授权 JSON,
 *   -> libdds.so / libduilite_fespl.so -> libauth_ats3605d.so: dds_auth_do / dds_get_auth_result /
 *   dds_auth_release 完成思必驰 DUI 设备鉴权, 成功后写 /tmp/saveprofile.txt。
 *   未激活主板没有 sbcAI, 鉴权失败导致 asr_engine_init 失败, 原厂离线唤醒引擎不可用。
 *
 * 原理:
 *   sair 链接时带 -rdynamic, 主程序导出的符号在全局符号查找顺序上先于系统库。
 *   这里定义与 libauth_ats3605d.so / libupg_api.so 同名的导出函数, 使唤醒引擎调用到本文件的
 *   实现, 让离线唤醒词检测不再依赖设备档案鉴权。
 *
 * 真机实测的调用约定:
 *   libsair_asr 以 get_service_license("sbcAI", NULL, 0) 调用 —— 引擎不传入参缓冲,
 *   真实实现返回字符串指针(由调用方持有)。因此本钩子返回 static JSON 指针, 忽略入参。
 *
 * 注意:
 *   - 三个 dds_* 接口真实原型未公开, 按 ARM EABI 采用"返回 int、不读取参数"的保守写法。
 *   - 本钩子绕过的是第三方语音引擎的设备授权校验。
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>
#include "plog.h"

/* 供 strings / 日志识别当前二进制是否带钩子 */
const char g_zb_asr_auth_hook_marker[] = "ZB_ASR_AUTH_HOOK_V3";

/* 钩子提供给唤醒引擎的授权信息。引擎从中取 productId / deviceid 等字段拼鉴权配置,
 * 鉴权本身已被下方 dds_* 钩子放行, 因此这里只需是结构合法的 JSON。 */
static const char *hook_license_json(void)
{
    static char s_json[512];
    static int s_built = 0;
    if (!s_built)
    {
        char product_id[32] = "278577032";
        char dev_id[128] = "";
        /* 与引擎读取 config.bin 的口径保持一致 */
        {
            typedef int (*get_cfg_fn)(const char *, char *, int);
            get_cfg_fn get_config = (get_cfg_fn)dlsym(RTLD_DEFAULT, "get_config");
            if (get_config)
            {
                char tmp[64] = {0};
                if (get_config("DUI_AI_PRODUCT_ID", tmp, (int)sizeof(tmp)) > 0 && tmp[0])
                    snprintf(product_id, sizeof(product_id), "%s", tmp);
                memset(tmp, 0, sizeof(tmp));
                if (get_config("DUI_AI_DEVICE_ID", tmp, (int)sizeof(tmp)) > 0 && tmp[0])
                    snprintf(dev_id, sizeof(dev_id), "%s", tmp);
            }
        }
        if (!dev_id[0])
            snprintf(dev_id, sizeof(dev_id), "zb%08lx", (unsigned long)(uintptr_t)&s_json & 0xffffffffUL);
        snprintf(s_json, sizeof(s_json),
                 "{\"productId\":\"%s\",\"deviceid\":\"%s\",\"customerDeviceId\":\"%s\","
                 "\"savedProfile\":\"zb\",\"loginTime\":0,\"devInfo\":\"\"}",
                 product_id, dev_id, dev_id);
        s_built = 1;
    }
    return s_json;
}

/* 仅打印 JSON 的键名(不打印值), 用于诊断 */
static void log_json_keys(const char *tag, const char *json)
{
    char keys[256] = {0};
    size_t out = 0;
    const char *p = json;
    while (p && *p && out + 4 < sizeof(keys))
    {
        const char *q = strchr(p, '"');
        if (!q)
            break;
        const char *e = strchr(q + 1, '"');
        if (!e)
            break;
        size_t n = (size_t)(e - q - 1);
        const char *after = e + 1;
        while (*after == ' ' || *after == '\t')
            after++;
        if (*after == ':' && n < 48)
        {
            if (out)
                keys[out++] = ',';
            memcpy(keys + out, q + 1, n);
            out += n;
        }
        p = e + 1;
    }
    PLOG_W("ASRHOOK", "%s len=%d keys=[%s]", tag, json ? (int)strlen(json) : -1, keys);
}

/* license hook: 引擎在读取唤醒词前调用 get_service_license("sbcAI")。
 * 实测调用为 (name, NULL, 0), 返回字符串指针; 非 sbcAI 名称转发给 libupg_api 的真实实现。 */
const char *get_service_license(const char *name, char *buf, int len)
{
    (void)buf;
    (void)len;
    static int s_logged = 0;
    if (!s_logged)
    {
        s_logged = 1;
        PLOG_W("ASRHOOK", "鉴权钩子已启用: get_service_license(%s, buf=%p, len=%d)",
               name ? name : "", (void *)buf, len);
        /* 诊断(一次性): 用真实签名调用原实现, 只打印键名核对结构 */
        {
            typedef const char *(*real_fn_t)(const char *);
            real_fn_t real = (real_fn_t)dlsym(RTLD_NEXT, "get_service_license");
            if (real)
            {
                const char *orig = real(name);
                log_json_keys("真实 license 结构:", orig);
            }
        }
        log_json_keys("钩子 license 结构:", hook_license_json());
    }
    if (name && strcmp(name, "sbcAI") == 0)
        return hook_license_json();
    {
        typedef const char *(*real_fn_t)(const char *);
        real_fn_t real = (real_fn_t)dlsym(RTLD_NEXT, "get_service_license");
        if (real)
            return real(name);
    }
    return NULL;
}

/* dds_auth_do: 鉴权动作, 返回 0 表示成功 */
int dds_auth_do(const char *a, const char *b)
{
    (void)a;
    (void)b;
    return 0;
}

/* dds_get_auth_result: 返回鉴权结果。
 * libdds / libauth 内有 assert(auth_result != ((void *)0)) 形式的判空, 说明调用方把返回值当
 * 指针使用; 真机实测返回整数 1 时 asr_engine_init 在取到 license 后静默失败且不写
 * /tmp/saveprofile.txt。因此返回指向静态可打印串(256 字符, 与原厂 profile 等长)的指针,
 * ARM EABI 下指针与整数同为 r0 返回, 对按整数判真的调用方同样成立。 */
char *dds_get_auth_result(void)
{
    static char s_result[257];
    static int s_built = 0;
    if (!s_built)
    {
        for (int i = 0; i < 256; i++)
            s_result[i] = (char)('A' + (i * 7) % 26);
        s_result[256] = '\0';
        s_built = 1;
    }
    return s_result;
}

/* dds_auth_release: 释放鉴权资源, 钩子下无资源可释放 */
void dds_auth_release(void)
{
}
