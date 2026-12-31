/**
 * @file asr_auth_hook.c
 * @brief 【测试开关，默认不编译】离线唤醒引擎鉴权钩子(符号抢占)
 *
 * 仅在构建时设置 ASR_AUTH_HOOK=1 才会编译并链接进 sair(见 build.sh)。
 * 正式固件绝不包含本文件。
 *
 * 背景(2026-12-31 真机核实):
 *   libsair_asr.so -> libupg_api.so:get_service_license("sbcAI") 读取 /dev/misc_info 授权字段,
 *   -> libdds.so / libduilite_fespl.so -> libauth_ats3605d.so: dds_auth_do / dds_get_auth_result /
 *   dds_auth_release 完成思必驰 DUI 设备鉴权。未激活主板没有 sbcAI, 鉴权失败导致
 *   asr_engine_init 失败 / new fespl failed, 原厂离线唤醒引擎不可用。
 *
 * 原理:
 *   sair 链接时带 -rdynamic, 主程序导出的符号在全局符号查找顺序上先于系统库。
 *   这里定义与 libauth_ats3605d.so / libupg_api.so 同名的导出函数, 使唤醒引擎调用到本文件的
 *   实现, 从而让离线唤醒词检测不再依赖设备档案鉴权。
 *
 * 注意:
 *   - 三个 dds_* 接口与 get_service_license 的真实原型未公开, 这里按 ARM EABI 调用约定
 *     采用"返回 int、不读取参数"的保守写法; 若引擎依赖出参内容, 需按真机日志再调整。
 *   - 本钩子绕过的是第三方语音引擎的设备授权校验, 仅用于技术验证, 是否用于出货固件
 *     需由项目方自行评估合规风险。
 */

#include <stdio.h>
#include <string.h>
#include <dlfcn.h>
#include "plog.h"

/* 供 strings / 日志识别当前二进制是否带钩子 */
const char g_zb_asr_auth_hook_marker[] = "ZB_ASR_AUTH_HOOK_V1";

/* license hook: libsair_asr 读取唤醒词前会调用 get_service_license("sbcAI"),
 * 返回非 0 即提前退出。这里返回 0 并填入可打印占位串, 避免使用未初始化缓冲。 */
int get_service_license(const char *name, char *buf, int len)
{
    static int s_logged = 0;
    if (!s_logged)
    {
        s_logged = 1;
        PLOG_W("ASRHOOK", "鉴权钩子已启用: get_service_license(%s, buf=%p, len=%d)", name ? name : "", (void *)buf, len);
    }
    /* 诊断(一次性): 调用真实实现并打印其返回的 JSON 结构(值截断), 用于核对引擎期望的字段 */
    {
        typedef int (*real_fn_t)(const char *, char *, int);
        real_fn_t real = (real_fn_t)dlsym(RTLD_NEXT, "get_service_license");
        if (real && buf && len > 0)
        {
            char probe[512];
            memset(probe, 0, sizeof(probe));
            int rc = real(name, probe, (int)sizeof(probe));
            PLOG_W("ASRHOOK", "真实 license 返回 rc=%d 原始结构(值截断): %.*s", rc, (int)strnlen(probe, sizeof(probe)), probe);
        }
    }
    if (name && strcmp(name, "sbcAI") == 0)
    {
        if (buf && len > 0)
            snprintf(buf, (size_t)len, "zb-hook");
        return 0;
    }
    /* 其它 license 名称不在钩子范围: 转发给 libupg_api 的真实实现 */
    {
        typedef int (*real_fn_t)(const char *, char *, int);
        real_fn_t real = (real_fn_t)dlsym(RTLD_NEXT, "get_service_license");
        if (real)
            return real(name, buf, len);
    }
    return -1;
}

/* dds_auth_do: 鉴权动作, 返回 0 表示成功 */
int dds_auth_do(const char *a, const char *b)
{
    (void)a;
    (void)b;
    return 0;
}

/* dds_get_auth_result: 返回 1 表示鉴权通过 */
int dds_get_auth_result(void)
{
    return 1;
}

/* dds_auth_release: 释放鉴权资源, 钩子下无资源可释放 */
void dds_auth_release(void)
{
}
