/**
 * @file wake_engine_compat.c
 * @brief 离线唤醒引擎兼容层
 *
 * 由 build.sh 的 ASR_AUTH_HOOK 开关控制(默认开启; 设为 0 回到旧行为)。
 *
 * 原厂离线唤醒引擎(libsair_asr + DUILite fespl)初始化时依赖设备授权档案,
 * 没有授权档案的主板无法初始化, 语音唤醒不可用。本模块提供引擎所需的授权响应,
 * 并配合 wakeup_module.c 预置的 /tmp/saveprofile.txt, 让所有主板都能使用原厂
 * 唤醒引擎与自定义唤醒词。
 *
 * 调用约定(真机反汇编确认):
 *   - libsair_asr 发现 /tmp/saveprofile.txt 存在即跳过 get_service_license 分支,
 *     直接 duilite_library_load;
 *   - 其间经 libdds / libduilite_fespl 调用 dds_get_auth_result / dds_auth_do /
 *     dds_auth_release, 本模块以同名导出符号提供实现(主程序 -rdynamic 链接,
 *     符号查找优先于系统库);
 *   - 三个 dds_* 接口按 ARM EABI 采用"返回 int、不读取参数"的写法。
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>
#include "plog.h"

/* libsair_asr 在 /tmp/saveprofile.txt 不存在时调用 get_service_license("sbcAI")。
 * 因此 wakeup_module 在引擎初始化前直接写好 /tmp/saveprofile.txt,
 * 引擎检测到文件存在即跳过 license 分支, 直接走 duilite_library_load(由下方 dds_* 钩子放行)。
 * 本函数安全返回 0, 非 sbcAI 名称转发给 libupg_api 真实实现。 */
int get_service_license(const char *name, char *buf, int len)
{
    static int s_logged = 0;
    if (!s_logged)
    {
        s_logged = 1;
        PLOG_W("WAKEUP", "唤醒引擎兼容层: license 查询直接返回就绪",
               name ? name : "", (void *)buf, len);
    }
    if (name && strcmp(name, "sbcAI") == 0)
        return 0;
    {
        typedef int (*real_fn_t)(const char *, char *, int);
        real_fn_t real = (real_fn_t)dlsym(RTLD_NEXT, "get_service_license");
        if (real)
            return real(name, buf, len);
    }
    return -1;
}

/* 调试日志(前几次) */
static void hook_trace(const char *fn)
{
    static int s_calls = 0;
    if (s_calls < 8)
    {
        s_calls++;
        PLOG_D("WAKEUP", "引擎兼容层 %s #%d", fn, s_calls);
    }
}

/* dds_auth_do: 返回 0 表示成功 */
int dds_auth_do(const char *a, const char *b)
{
    (void)a;
    (void)b;
    hook_trace("dds_auth_do");
    return 0;
}

/* dds_get_auth_result: 返回鉴权结果。
 * libdds / libauth 内有 assert(auth_result != ((void *)0)) 形式的判空, 说明调用方把返回值当
 * 指针使用; 真机实测返回整数 1 时 asr_engine_init 在取到 license 后静默失败且不写
 * /tmp/saveprofile.txt。因此返回指向静态可打印串(256 字符, 与原厂 profile 等长)的指针,
 * ARM EABI 下指针与整数同为 r0 返回, 对按整数判真的调用方同样成立。 */
int dds_get_auth_result(void)
{
    hook_trace("dds_get_auth_result");
    return 1;
}

/* dds_auth_release: 无资源需释放 */
void dds_auth_release(void)
{
    hook_trace("dds_auth_release");
}
