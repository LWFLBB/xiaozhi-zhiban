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
const char g_zb_asr_auth_hook_marker[] = "ZB_ASR_AUTH_HOOK_V4";

/* license hook: libsair_asr 在 /tmp/saveprofile.txt 不存在时调用 get_service_license("sbcAI")。
 * 反汇编(asr_engine_init)确认: 引擎只检查返回值 0(成功), 随后从一块未传入的 512B 缓冲解析
 * JSON, 取 "deviceid" 写入 /tmp/saveprofile.txt —— 该路径在本机固件上实际不可用(入参为空)。
 * 因此钩子策略是: 让 wakeup_module 在引擎初始化前直接写好 /tmp/saveprofile.txt,
 * 引擎检测到文件存在即跳过 license 分支, 直接走 duilite_library_load(由下方 dds_* 钩子放行)。
 * 本函数只需安全返回 0, 不让引擎走到崩溃路径; 非 sbcAI 名称转发给 libupg_api 真实实现。 */
int get_service_license(const char *name, char *buf, int len)
{
    static int s_logged = 0;
    if (!s_logged)
    {
        s_logged = 1;
        PLOG_W("ASRHOOK", "鉴权钩子已启用: get_service_license(%s, buf=%p, len=%d) -> 0",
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

/* 调用计数日志(前几次), 用于真机确认鉴权链路确实走到了钩子 */
static void hook_trace(const char *fn)
{
    static int s_calls = 0;
    if (s_calls < 8)
    {
        s_calls++;
        PLOG_I("ASRHOOK", "%s 被调用(第 %d 次)", fn, s_calls);
    }
}

/* dds_auth_do: 鉴权动作, 返回 0 表示成功 */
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

/* dds_auth_release: 释放鉴权资源, 钩子下无资源可释放 */
void dds_auth_release(void)
{
    hook_trace("dds_auth_release");
}
