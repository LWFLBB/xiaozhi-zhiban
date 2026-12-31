#!/bin/sh
# boot_watchdog.sh - 开机频率检测与自动回退（v2 - 不依赖时钟）
# 部署位置: /var/upgrade/boot_watchdog.sh
# 由 /var/upgrade/test.sh 调用 (rcS hook，manager启动sair之前执行)
#
# 两种循环重启场景：
#   场景1(快速): wrapper脚本崩溃/程序秒退，几秒内重启
#   场景2(慢速): 程序启动但未进入消息循环，看门狗50秒超时后重启
#
# 工作原理（不依赖系统时钟）：
#   1. 每次启动时，检查"存活标记"是否存在
#      - 存活标记在上次启动后由延迟任务创建（启动 ALIVE_SECONDS 秒且 sair 进程仍存活）
#      - 如果存活标记不存在，说明上次启动存活不到 ALIVE_SECONDS 秒或 sair 根本没跑起来 → 短命启动
#   2. 短命启动计数器累加
#   3. 计数器达到阈值(MAX_CRASHES 次连续短命) → 触发回退
#   4. 正常启动（存活超过 ALIVE_SECONDS 秒且 sair 在运行）→ 计数器清零
#
# 优势：完全不依赖 date/RTC/uptime 时钟，只依赖文件是否存在

CRASH_COUNT_FILE="/var/upgrade/.boot_crash_count"
ALIVE_MARKER="/var/upgrade/.boot_alive_marker"
BOOT_HAPPENED="/var/upgrade/.boot_happened"
GRACEFUL_MARKER="/var/upgrade/.graceful_reboot"
RECOVERY_LOG="/var/upgrade/.boot_recovery_log"
SAIR_WRAPPER="/var/upgrade/sair"
SAIR_BACKUP="/var/upgrade/sair_backup"
XWEBD_BIN="/var/upgrade/xwebd"
MARKER="/var/upgrade/.watchdog_triggered"
# 仅统计"连续多次启动后很快异常重启"的崩溃循环。
# 正常操作（工作台保存重启、无线刷机、出厂复位等）会在重启前写入 .graceful_reboot，
# 直接清零计数，避免用户连续快速重启 3 次就被误判为崩溃循环而误删整套固件。
MAX_CRASHES=5
ALIVE_SECONDS=120

log_msg() {
    echo "[BOOT_WATCHDOG] $1" > /dev/ttyprintk 2>/dev/null
}

# --- 第1步：判断上次启动是否短命 ---
# 三种情况：
#   A. ALIVE_MARKER存在 → 上次启动存活超过120秒 → 正常，计数器清零
#   B. ALIVE_MARKER不存在 + BOOT_HAPPENED存在 → 上次启动短命 → 计数器+1
#   C. ALIVE_MARKER不存在 + BOOT_HAPPENED不存在 → 首次启动 → 计数器不变

#   D. GRACEFUL_MARKER存在(软件重启/关机前写入) → 正常重启，计数器清零

if [ -f "$GRACEFUL_MARKER" ]; then
    rm -f "$GRACEFUL_MARKER" "$ALIVE_MARKER"
    count=0
    echo "$count" > "$CRASH_COUNT_FILE"
    log_msg "Graceful reboot marker found, crash counter reset to 0"
elif [ -f "$ALIVE_MARKER" ]; then
    rm -f "$ALIVE_MARKER"
    count=0
    echo "$count" > "$CRASH_COUNT_FILE"
    log_msg "Last boot was healthy, crash counter reset to 0"
elif [ -f "$BOOT_HAPPENED" ]; then
    if [ -f "$CRASH_COUNT_FILE" ]; then
        count=$(cat "$CRASH_COUNT_FILE" 2>/dev/null)
        case "$count" in
            *[!0-9]*) count=0 ;;
        esac
    else
        count=0
    fi
    count=$((count + 1))
    echo "$count" > "$CRASH_COUNT_FILE"
    log_msg "Last boot was short-lived, crash counter: $count"
else
    rm -f "$ALIVE_MARKER"
    count=0
    echo "$count" > "$CRASH_COUNT_FILE"
    log_msg "First boot detected, crash counter: 0"
fi

# 标记本次启动已发生并强制落盘（防 10 秒内复位丢计数）
touch "$BOOT_HAPPENED"
sync

# --- 第2步：判断是否触发回退（优先 OTA 自动回滚，无备份才回退原厂） ---
if [ "$count" -ge "$MAX_CRASHES" ]; then
    log_msg "EMERGENCY: $count consecutive short-lived boots (threshold: $MAX_CRASHES)"

    if [ -f /var/upgrade/.ota_pending ] && [ -d /mnt/udisk/.ota_bak ]; then
        ota_restored=0
        for f in launcher sair xwebd; do
            if [ -s "/mnt/udisk/.ota_bak/${f}.bak" ]; then
                cp "/mnt/udisk/.ota_bak/${f}.bak" "/var/upgrade/${f}.ota_tmp" && chmod 755 "/var/upgrade/${f}.ota_tmp" && mv "/var/upgrade/${f}.ota_tmp" "/var/upgrade/${f}" && ota_restored=$((ota_restored + 1))
            fi
        done
        if [ -s /mnt/udisk/.ota_bak/studio.html.bak ]; then
            cp /mnt/udisk/.ota_bak/studio.html.bak /mnt/udisk/www/studio.html.ota_tmp && chmod 644 /mnt/udisk/www/studio.html.ota_tmp && mv /mnt/udisk/www/studio.html.ota_tmp /mnt/udisk/www/studio.html && ota_restored=$((ota_restored + 1))
        fi
        if [ "$ota_restored" -gt 0 ]; then
            rm -f /var/upgrade/.ota_pending
            echo 0 > "$CRASH_COUNT_FILE"
            touch "$GRACEFUL_MARKER"
            echo "OTA_ROLLBACK: crash_count=$count, restored=$ota_restored" >> "$RECOVERY_LOG"
            sync
            log_msg "OTA auto-rollback restored $ota_restored files, rebooting"
            reboot 2>/dev/null || busybox reboot -f 2>/dev/null || true
            exit 0
        fi
    fi

    # 回退原厂前先将独立 nand0p3 唤醒配置恢复为「智伴智伴」，防止回退原厂后因旧自定义词失聪
    # 必须在删除 /var/upgrade/sair 之前执行（否则下面 rm 后此调用永远不会生效）
    if [ -x /var/upgrade/sair ] && strings /var/upgrade/sair 2>/dev/null | grep -q '__WAKE_RESET_OK__'; then
        /var/upgrade/sair --reset-wake >/dev/null 2>&1 || true
    fi

    if [ -f "$SAIR_WRAPPER" ]; then
        log_msg "Removing $SAIR_WRAPPER"
        rm -f "$SAIR_WRAPPER"
    fi

    if [ -f "$SAIR_BACKUP" ]; then
        log_msg "Removing $SAIR_BACKUP"
        rm -f "$SAIR_BACKUP"
    fi

    if [ -f "$XWEBD_BIN" ]; then
        log_msg "Removing $XWEBD_BIN"
        rm -f "$XWEBD_BIN"
    fi

    # 仅清除 /var/upgrade 下的第三方/定制覆盖副本，绝对不动原厂 /usr/bin/poweron
    rm -f /var/upgrade/sair /var/upgrade/launcher /var/upgrade/launcher_new /var/upgrade/poweron 2>/dev/null
    rm -f /var/upgrade/manager /var/upgrade/wifiNetd /var/upgrade/msg_server /var/upgrade/watchdog_guard.sh 2>/dev/null
    log_msg "Removed custom sair, Manager will fall back to /usr/bin/sair via PATH"

    rm -f /var/upgrade/xwebd_old /var/upgrade/xwebd_new 2>/dev/null
    rm -f /var/upgrade/sair_old /var/upgrade/sair_new 2>/dev/null
    rm -f /var/upgrade/xwebd_persist.conf /var/upgrade/wake_word.conf 2>/dev/null
    rm -f /var/upgrade/*.bin /var/upgrade/lib*.so 2>/dev/null
    rm -f /var/upgrade/sair_boot.log /var/upgrade/xiaozhi.log /var/upgrade/crash.log /var/upgrade/charge_log.csv* 2>/dev/null
    rm -rf /dev/shm/sair* /dev/shm/xwebd* 2>/dev/null

    printf '#!/bin/sh\nbusybox telnetd -p 23 -l /bin/sh\nif [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi\n/var/upgrade/boot_watchdog.sh\n' > /var/upgrade/test.sh
    chmod 755 /var/upgrade/test.sh
    log_msg "test.sh reset to safe minimal version"

    echo "triggered" > "$MARKER"

    uptime_str=$(cat /proc/uptime 2>/dev/null | awk '{print $1}')
    echo "RECOVERY: crash_count=$count, uptime=$uptime_str" >> "$RECOVERY_LOG"

    count=0
    echo "$count" > "$CRASH_COUNT_FILE"
    rm -f /var/upgrade/.boot_nosair_count 2>/dev/null
    sync

    log_msg "Recovery complete, will boot with original firmware"
fi

# --- 第3步：设置延迟存活标记 ---
# 在后台等待 ALIVE_SECONDS 秒后创建存活标记
# 如果设备在 ALIVE_SECONDS 内重启，标记不会被创建 → 下次启动检测到短命
# 快速重启场景：几秒内重启 → 标记不会创建 → 计数器+1
# 慢速重启场景：50秒后看门狗重启 → 50 < 120 → 标记不会创建 → 计数器+1
# 正常运行：超过 ALIVE_SECONDS 且 sair 进程存活 → 标记创建 → 下次启动时计数器清零
#
# 关键补充：只按开机时长判定会把「sair 秒退/文件损坏导致设备活着但静音」误判成健康启动，
# 于是看门狗永远不会触发回退。这里在写存活标记前必须确认 sair 进程真实存在：
#   存在 → 写 ALIVE_MARKER，清除 .boot_nosair_count
#   不存在 → 不写 ALIVE_MARKER，主动 reboot，让下次启动把本次计为短命启动，
#            连续 MAX_CRASHES 次后由第2步回退原厂（.boot_nosair_count 同步累计）。
sair_alive() {
    pidof sair >/dev/null 2>&1 && return 0
    ps w 2>/dev/null | grep -q '[s]air' && return 0
    ps 2>/dev/null | grep -q '[s]air' && return 0
    return 1
}

(
    sleep "$ALIVE_SECONDS"
    if sair_alive; then
        rm -f /var/upgrade/.boot_nosair_count /var/upgrade/.ota_pending 2>/dev/null
        touch "$ALIVE_MARKER"
        sync
        # 健康启动后常驻守护 /var/upgrade 下的 sair 与 launcher：意外退出时自动拉起
        # （不干扰关机/重启；两者各自单次开机最多 10 次）。
        # sair 是语音唤醒/面板/会话的唯一宿主，manager 不会重拉它：此前只守护 launcher，
        # sair 崩溃或被杀后设备直到手动重启都没有语音唤醒。
        # 启动环境与 manager 原生拉起方式一致（PATH 含 /var/upgrade、LD_LIBRARY_PATH、PWD=/）。
        sair_respawns=0
        launcher_respawns=0
        while :; do
            sleep 8
            [ -f "$GRACEFUL_MARKER" ] && break
            if [ -x /var/upgrade/sair ] && [ "$sair_respawns" -lt 10 ] && ! sair_alive; then
                sair_respawns=$((sair_respawns + 1))
                echo "sair respawn #$sair_respawns" >> /tmp/sair_respawn.log
                log_msg "sair exited unexpectedly, respawning (#$sair_respawns)"
                ( cd / && LD_LIBRARY_PATH=/var/upgrade: PATH=/var/upgrade:/sbin:/usr/sbin:/bin:/usr/bin exec /var/upgrade/sair </dev/null >/dev/null 2>&1 ) &
                sleep 5
            fi
            if [ -x /var/upgrade/launcher ] && [ "$launcher_respawns" -lt 10 ]; then
                if ! pidof launcher >/dev/null 2>&1 && ! ps 2>/dev/null | grep -q '[/]var/upgrade/launcher'; then
                    launcher_respawns=$((launcher_respawns + 1))
                    echo "respawn #$launcher_respawns" >> /tmp/launcher_respawn.log
                    log_msg "launcher exited unexpectedly, respawning (#$launcher_respawns)"
                    /var/upgrade/launcher -d </dev/null >/dev/null 2>&1
                    sleep 3
                fi
            fi
        done
    else
        log_msg "ALIVE_CHECK_FAILED: sair not running after ${ALIVE_SECONDS}s, boot is unhealthy"
        nosair=$(cat /var/upgrade/.boot_nosair_count 2>/dev/null)
        case "$nosair" in
            ''|*[!0-9]*) nosair=0 ;;
        esac
        nosair=$((nosair + 1))
        echo "$nosair" > /var/upgrade/.boot_nosair_count
        echo "NO_SAIR: time=${ALIVE_SECONDS}s, nosair_count=$nosair" >> "$RECOVERY_LOG"
        sync
        # 主动重启让第2步累计短命启动计数，达到 MAX_CRASHES 后回退原厂
        reboot 2>/dev/null || busybox reboot 2>/dev/null || true
    fi
) &
