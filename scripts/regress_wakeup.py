#!/usr/bin/env python3
"""离线唤醒链路真机回归分析器。

用法:
    python3 scripts/regress_wakeup.py [--adb SERIAL] [--http IP] [--allow-kws]

默认经 adb 读取 /var/upgrade/xiaozhi.log; 设备无 adb 时用 --http 192.168.31.125
经 xwebd 的 /api/logs?lines=500 拉取(只读, 不需要开 telnet)。
只分析最后一次 sair 启动之后的日志, 检查:
  1. wakeup_init 成功(或按预期降级到内置开源 KWS)
  2. 录音线程已启动且未中途退出
  3. 唤醒检测已启动
  4. 不存在以下回归特征:
       - "wakeup_start 失败"            (asr_engine_start 失败, 修复后应出现重试并最终成功)
       - "录音线程未运行"               (录音线程曾退出并被自愈拉起)
       - "feed 意外未激活"              (feed 状态异常)
       - "本机确认缺失 sbcAI"           (误降级到开源 KWS; 已激活机器不应出现)
       - applib_init 失败 / g_this_app_info 为空  (被重拉的 sair 未注册, 会在唤醒后被平台杀掉)
  5. 每次语音唤醒 "检测到唤醒" -> "广播 MSG_SAIR_AWAKE" 的延迟(基线约 15ms; 电台播放中在 5.1.4 起
     不再等待电台收尾, 应与空闲态同量级)
  6. 电台场景操作: 桌面打开电台出声后喊唤醒词, 再跑本脚本即可看到 "电台播放中唤醒" 一行

退出码: 0=全部通过, 1=存在失败项。
"""
import argparse
import re
import subprocess
import sys

ADB_DEFAULT = "adb"
TS = re.compile(r"^\[(\d+):(\d+):(\d+)\.(\d+)\]")


def adb(args, serial, shell_cmd):
    cmd = [args.adb] + (["-s", serial] if serial else []) + ["shell", shell_cmd]
    return subprocess.run(cmd, capture_output=True, text=True).stdout


def ts_ms(line):
    m = TS.match(line)
    if not m:
        return None
    h, mi, s, ms = (int(x) for x in m.groups())
    return ((h * 60 + mi) * 60 + s) * 1000 + ms


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--adb", default=ADB_DEFAULT)
    ap.add_argument("--serial", default=None)
    ap.add_argument("--allow-kws", action="store_true", help="允许出现开源 KWS 降级(未激活主板)")
    ap.add_argument("--http", default=None, help="经 xwebd HTTP API 读日志, 例如 192.168.31.125")
    a = ap.parse_args()

    if a.http:
        import json
        import urllib.request
        url = "http://%s:8080/api/logs?lines=500" % a.http
        with urllib.request.urlopen(url, timeout=15) as r:
            items = json.load(r)["logs"]
        lines = [("[%s] %s" % ({"ERROR": "E", "INFO": "I", "WARN": "W", "DEBUG": "D"}.get(i.get("level"), "I"), i.get("text", ""))) for i in items]
    else:
        log = adb(a, a.serial, "cat /var/upgrade/xiaozhi.log")
        lines = log.splitlines()
    if not lines:
        print("无法读取 /var/upgrade/xiaozhi.log")
        return 1

    # 只看最后一次进程启动: 以最后一条 "ASR引擎符号加载完成" 之前的最近一条 INIT/BOOT 行为界
    starts = [i for i, l in enumerate(lines) if "wakeup_init 返回值" in l]
    boot_visible = bool(starts)
    if boot_visible:
        first = starts[-1]
        while first > 0 and "ASR引擎符号加载完成" not in lines[first] and "force_open_kws" not in lines[first]:
            first -= 1
    else:
        # xwebd 日志窗口最多 500 行, 开机段可能已滚出: 退化为只分析现有窗口的运行期指标
        first = 0
    seg = lines[first:]
    print(f"分析最近一次启动: 第 {first + 1} 行起, 共 {len(seg)} 行" + ("" if boot_visible else " (开机段已滚出窗口, 启动项标记为未覆盖)") + "\n")

    fails = []

    def check(name, ok, detail=""):
        print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f"  -- {detail}" if detail else ""))
        if not ok:
            fails.append(name)

    text = "\n".join(seg)
    kws = "已自动切换内置纯C开源唤醒引擎" in text or "已启动内置纯C开源唤醒引擎" in text
    init_ok = "wakeup_init 返回值=0" in text
    if boot_visible:
        check("wakeup_init 成功", init_ok or kws)
        if kws:
            check("开源 KWS 降级 (仅未激活主板允许)", a.allow_kws,
                  "已激活主板出现降级 = 误降级回归" if not a.allow_kws else "")
        check("录音线程已启动", "录音器已启动" in text)
        check("唤醒检测已启动", "唤醒检测已启动" in text)
        check("sair 已完成平台注册", "applib_init 失败" not in text and "g_this_app_info 为空" not in text,
              "重拉后未注册 => 唤醒后会被杀(5.1.3 已修, 出现即为回归)")
    check("录音线程未中途退出", "录音线程未运行" not in text)
    check("无 wakeup_start 失败", "wakeup_start 失败" not in text)
    check("无 feed 意外未激活", "feed 意外未激活" not in text)

    # 唤醒 -> 广播延迟
    lat = []
    pending = None
    radio_on = False
    for l in seg:
        if "开始拉流" in l:
            radio_on = True
        if "[RADIO]" in l and ("stopped" in l or "停止" in l):
            radio_on = False
        if "检测到唤醒" in l and "[WAKEUP]" in l:
            pending = (ts_ms(l), radio_on)
        elif pending and "广播 MSG_SAIR_AWAKE" in l:
            t0, r = pending
            t1 = ts_ms(l)
            if t0 is not None and t1 is not None:
                lat.append((t1 - t0, r))
            pending = None
    if lat:
        idle = [d for d, r in lat if not r]
        radio = [d for d, r in lat if r]
        print()
        if idle:
            print(f"  空闲态唤醒 {len(idle)} 次, 延迟 {min(idle)}~{max(idle)} ms")
        if radio:
            print(f"  电台播放中唤醒 {len(radio)} 次, 延迟 {min(radio)}~{max(radio)} ms")
            check("电台播放中唤醒延迟 < 500ms", max(radio) < 500, f"最大 {max(radio)} ms")
        else:
            print("  (本次启动后没有电台播放中的唤醒记录, 电台场景未覆盖)")
        if idle:
            check("空闲态唤醒延迟 < 300ms", max(idle) < 300, f"最大 {max(idle)} ms")
    else:
        print("\n  本次启动后没有语音唤醒记录")

    print()
    print("结果: " + ("全部通过" if not fails else f"{len(fails)} 项失败 -> {fails}"))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
