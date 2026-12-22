#!/bin/bash
# run_ackconf_test.sh — bug 387431 回归测试（xdg_surface ack_configure 乱序）
#
# 用法: run_ackconf_test.sh [-n 迭代次数] [-w 等待初始configure毫秒] [-s 等待B毫秒]
#       不带 -n：无限循环模式，重复复现步骤直到按 ESC（需先点击测试窗口）或关闭窗口；
#               未修复的驱动会在某一轮被合成器终止，不会打印 SURVIVED。
# 环境:
#   WINE_BIN         wine 可执行文件，默认 deepin-wine11-stable
#   WINEPREFIX       默认 ./prefix（首次运行自动创建，与 wine 版本匹配）；
#                    要测 aDrive 容器需显式指定，且容器须由同一版本 wine 创建
#   WAYLAND_DISPLAY  未设置时自动探测 $XDG_RUNTIME_DIR/treeland.socket / wayland-0
#   OUT              输出目录，默认 ./out-<时间戳>
#
# 前置条件: 任务栏处于显示状态（工作区 < 屏幕）。此时走时序可控的路径，结果是确定的。
#           任务栏隐藏时窗口会被判成 FULLSCREEN，只能走非确定路径（见 README），除 FAIL 外
#           脚本一律报 SKIP。
# 判定:
#   FAIL  日志出现 "wrong configure serial"（进程被 treeland 终止），或协议检查发现
#         ack 了不在未确认列表中的 serial（即使合成器宽松也会判出来）
#   ERROR 测试程序没有启动（如 WINEPREFIX 位于非本人所有的目录），原样打印 wine 的报错
#   SKIP  没有 wayland 协议输出（测试跑在了 X11 驱动上）/ 没触发到目标路径 / 任务栏隐藏
#   PASS  进程存活、协议检查无违规、且确实走到了目标路径（越过的configure > 0）
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ITERS=0      # 0 = 无限循环（按 ESC 停止）
WAIT=300
SLEEP=80
while [ $# -gt 0 ]; do
    case "$1" in
        -n) ITERS=$2; shift 2 ;;
        -w) WAIT=$2; shift 2 ;;
        -s) SLEEP=$2; shift 2 ;;
        *) echo "用法: $0 [-n 迭代次数] [-w 等待初始configure毫秒] [-s 等待B毫秒]"; exit 2 ;;
    esac
done

WINE_BIN=${WINE_BIN:-deepin-wine11-stable}
# 默认用测试目录下的独立容器（首次运行由 wine 自动创建），保证容器与 wine 版本匹配；
# 要测 aDrive 容器时显式设置 WINEPREFIX（注意容器必须由同一版本的 wine 创建）。
export WINEPREFIX=${WINEPREFIX:-$HERE/prefix}
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
# 会话 socket：treeland 桌面会话一般是 $XDG_RUNTIME_DIR/treeland.socket
if [ -z "${WAYLAND_DISPLAY:-}" ]; then
    if [ -S "$XDG_RUNTIME_DIR/treeland.socket" ]; then
        export WAYLAND_DISPLAY=treeland.socket
    elif [ -S "$XDG_RUNTIME_DIR/wayland-0" ]; then
        export WAYLAND_DISPLAY=wayland-0
    elif [ -S /run/treeland/wayland-0 ]; then
        export WAYLAND_DISPLAY=/run/treeland/wayland-0
    fi
fi
OUT=${OUT:-$HERE/out-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
[ -f "$HERE/ackconf.exe" ] || make -C "$HERE" >/dev/null || { echo "编译 ackconf.exe 失败"; exit 2; }

LOG=$OUT/ackconf.log
echo ">>> wine: $WINE_BIN ($("$WINE_BIN" --version 2>/dev/null | head -1))"
echo ">>> WINEPREFIX=$WINEPREFIX  WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-<unset>}"
echo ">>> 等待初始configure ${WAIT}ms, 等待B ${SLEEP}ms, 日志: $LOG"
if [ "$ITERS" -gt 0 ]; then
    ITER_ARG="-n $ITERS"
    echo ">>> 固定轮数: $ITERS"
else
    ITER_ARG=""
    echo ">>> 无限循环模式: 请点击测试窗口后按 ESC 停止（或关闭窗口）"
fi
echo

# 完整日志（含 WAYLAND_DEBUG 协议流）写入 $LOG，终端只实时显示 ACKCONF 行和致命错误
WAYLAND_DEBUG=1 WINEDEBUG=${WINEDEBUG:-+waylanddrv} \
    "$WINE_BIN" "$HERE/ackconf.exe" $ITER_ARG -w "$WAIT" -s "$SLEEP" 2>&1 \
    | tee "$LOG" | grep --line-buffered -E "^ACKCONF:|wrong configure serial|xdg_wm_base#[0-9]+: error"
RC=${PIPESTATUS[0]}
echo

SURVIVED=$(grep -c "^ACKCONF: SURVIVED" "$LOG")
FATAL=$(grep -c "wrong configure serial" "$LOG")
STARTED=$(grep -c "^ACKCONF: start" "$LOG")
DONE=$(grep -c "step7 still alive" "$LOG")
ESCAPED=$(grep -c "ESC pressed" "$LOG")
# ACKCONF 行已在运行时实时显示，这里不再重复摘要
python3 "$HERE/check_ack_order.py" "$LOG" | tee "$OUT/check.txt"
CRC=${PIPESTATUS[0]}
SKIPPED=$(sed -n 's/.*越过的configure=\([0-9][0-9]*\).*/\1/p' "$OUT/check.txt" | head -1)
# 测试程序在工作区等于屏幕（任务栏隐藏）时会打印 WARN：此时窗口被判为 FULLSCREEN，只能走
# 非确定路径（取决于合成器是否把初始/全屏 configure 分开发），除 FAIL 外不作结论
NOWORK=$(grep -c "WARN: 工作区等于屏幕" "$LOG")

echo
echo ">>> 进程退出码=$RC  完成轮数=$DONE  SURVIVED=$SURVIVED  ESC停止=$ESCAPED  wrong-configure-serial=$FATAL  协议检查退出码=$CRC"
if [ "$FATAL" != 0 ] || [ "$CRC" = 1 ]; then
    echo "RESULT: FAIL — 驱动存在 ack_configure 乱序缺陷（见 $LOG）"; exit 1
fi
if [ "$STARTED" = 0 ]; then
    # 测试程序根本没跑起来（典型原因：WINEPREFIX 位于非本人所有的目录，如 /tmp，Wine 拒绝创建）
    echo "RESULT: ERROR — 测试程序没有启动。wine 的报错："
    grep -aE "^wine:|^[0-9a-f]+:err:|^[0-9a-f]+:fixme:.*(not found|failed)" "$LOG" | head -5 | sed 's/^/    /'
    echo "    提示: WINEPREFIX 必须位于本人所有的目录（不能用 /tmp），例如 $HOME/ackconf-prefix"
    echo "    或直接不设 WINEPREFIX（默认在示例目录下 ./prefix）；完整日志：$LOG"; exit 3
fi
if [ "$CRC" = 2 ]; then
    echo "RESULT: SKIP — 没有跑在 winewayland.drv 上，检查 WAYLAND_DISPLAY/会话环境"; exit 2
fi
if [ "$SURVIVED" = 0 ] && [ "$RC" -ge 128 ]; then
    # Ctrl-C 等信号中断（而不是被合成器终止）：不算失败，报告已完成的轮数
    echo "RESULT: STOPPED — 进程被信号中断（RC=$RC，如 Ctrl-C），已完成 $DONE 轮且无违规；日志在 $OUT"
    exit 130
fi
if [ "$SURVIVED" = 0 ]; then
    echo "RESULT: FAIL — 测试进程未存活（完成 $DONE 轮后进程消失，见 $LOG）"; exit 1
fi
if [ "${SKIPPED:-0}" = 0 ]; then
    echo "RESULT: SKIP — 没有触发到目标路径（越过的configure=0）。请确认任务栏处于显示状态"
    echo "               （工作区 < 屏幕），或调整 -w/-s 参数后重试；见 $LOG"; exit 2
fi
if [ "${NOWORK:-0}" != 0 ]; then
    echo "RESULT: SKIP — 任务栏隐藏（工作区等于屏幕），只走了非确定路径，PASS 不足以说明问题。"
    echo "               请把任务栏设为一直显示（工作区 < 屏幕）后重试；见 $LOG"; exit 2
fi
echo "RESULT: PASS — 目标路径已触发（越过的configure=$SKIPPED）且无违规；日志在 $OUT"
exit 0
