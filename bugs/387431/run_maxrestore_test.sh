#!/bin/bash
# run_maxrestore_test.sh — bug 387431 回归测试（在途最大化没有被取消）
#
# 用法: run_maxrestore_test.sh [-n 轮数] [-w 每阶段泵消息毫秒]
#       不带 -n：无限循环模式，重复复现步骤直到按 ESC（测试窗口有焦点）或关闭窗口；
#               未修复的驱动在第一轮就会判 FAIL 并退出。
# 环境:
#   WINE_BIN         wine 可执行文件，默认 deepin-wine11-stable
#   WINEPREFIX       默认 ./prefix（首次运行自动创建）；必须位于本人所有的目录（不能是 /tmp）
#   WAYLAND_DISPLAY  未设置时自动探测 $XDG_RUNTIME_DIR/treeland.socket / wayland-0
#   OUT              输出目录，默认 ./out-<时间戳>
#
# 每轮用一个新窗口跑三个阶段（见 maxrestore.c）：
#   A  SW_MAXIMIZE → 等待 → SW_RESTORE                基本功能 sanity
#   B  SW_MAXIMIZE 后不泵消息、立刻 SW_RESTORE          驱动处于 pending_state 阶段
#   C  SW_MAXIMIZE 后只等 configure 入队、再 SW_RESTORE  驱动处于 requested 阶段
# B/C 结束后窗口若仍为最大化（IsZoomed），说明过期的最大化 configure 被应用且没有被取消。
#
# 判定:
#   FAIL   B/C 任一窗口卡在最大化（程序退出码 1），或日志出现协议错误 / ack 违规
#   ERROR  阶段 A 失败（环境不支持经驱动最大化）或测试程序没有启动
#   SKIP   没有 wayland 协议输出（测试跑在了 X11 驱动上）
#   PASS   全部轮次 B/C 都正确还原，且协议检查无违规
#   STOPPED Ctrl-C 中断，已完成 N 轮且无违规（不算失败）
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ITERS=0      # 0 = 无限循环（按 ESC 停止）
PUMP=1500
while [ $# -gt 0 ]; do
    case "$1" in
        -n) ITERS=$2; shift 2 ;;
        -w) PUMP=$2; shift 2 ;;
        *) echo "用法: $0 [-n 轮数] [-w 每阶段泵消息毫秒]"; exit 2 ;;
    esac
done

WINE_BIN=${WINE_BIN:-deepin-wine11-stable}
export WINEPREFIX=${WINEPREFIX:-$HERE/prefix}
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
if [ -z "${WAYLAND_DISPLAY:-}" ]; then
    if [ -S "$XDG_RUNTIME_DIR/treeland.socket" ]; then
        export WAYLAND_DISPLAY=treeland.socket
    elif [ -S "$XDG_RUNTIME_DIR/wayland-0" ]; then
        export WAYLAND_DISPLAY=wayland-0
    elif [ -S /run/treeland/wayland-0 ]; then
        export WAYLAND_DISPLAY=/run/treeland/wayland-0
    fi
fi
OUT=${OUT:-$HERE/out-maxrestore-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
[ -f "$HERE/maxrestore.exe" ] || make -C "$HERE" >/dev/null || { echo "编译 maxrestore.exe 失败"; exit 2; }

LOG=$OUT/maxrestore.log
echo ">>> wine: $WINE_BIN ($("$WINE_BIN" --version 2>/dev/null | head -1))"
echo ">>> WINEPREFIX=$WINEPREFIX  WAYLAND_DISPLAY=$WAYLAND_DISPLAY"
echo ">>> 每阶段泵消息 ${PUMP}ms, 日志: $LOG"
if [ "$ITERS" -gt 0 ]; then
    ITER_ARG="-n $ITERS"
    echo ">>> 固定轮数: $ITERS"
else
    ITER_ARG=""
    echo ">>> 无限循环模式: 测试窗口有焦点时按 ESC 停止（或关闭窗口）"
fi
echo

# 完整日志（含 WAYLAND_DEBUG 协议流）写入 $LOG，终端只实时显示 MAXRESTORE 行和致命错误
WAYLAND_DEBUG=client WINEDEBUG=-all "$WINE_BIN" "$HERE/maxrestore.exe" $ITER_ARG -w "$PUMP" 2>&1 \
    | tee "$LOG" | grep --line-buffered -a -E "^MAXRESTORE:|wrong configure serial|xdg_wm_base#[0-9]+: error"
RC=${PIPESTATUS[0]}
echo

STARTED=$(grep -a -c "^MAXRESTORE: start" "$LOG")
PROTOCOL=$(grep -a -c " -> xdg_" "$LOG")
DONE=$(grep -a -c "^MAXRESTORE: iter=" "$LOG")
STUCK=$(grep -a -c "end zoomed=1" "$LOG")
FATAL=$(grep -a -c "wrong configure serial\|xdg_wm_base#[0-9]*: error" "$LOG")

echo ">>> 进程退出码=$RC  完成轮数=$DONE  卡在最大化的阶段=$STUCK  set/unset_maximized=$(grep -a -c ' -> xdg_toplevel#[0-9]*\.set_maximized' "$LOG")/$(grep -a -c ' -> xdg_toplevel#[0-9]*\.unset_maximized' "$LOG")  协议错误=$FATAL"

if [ "$STARTED" = 0 ]; then
    echo "RESULT: ERROR — 测试程序没有启动。wine 的报错："
    grep -aE "^wine:|^[0-9a-f]+:err:" "$LOG" | head -5 | sed 's/^/    /'
    echo "    提示: WINEPREFIX 必须位于本人所有的目录（不能用 /tmp）；完整日志：$LOG"; exit 3
fi
if [ "$PROTOCOL" = 0 ]; then
    echo "RESULT: SKIP — 没有 wayland 协议输出，测试没有跑在 winewayland.drv 上（检查 WAYLAND_DISPLAY/会话环境）"; exit 2
fi
if [ "$FATAL" != 0 ]; then
    echo "RESULT: FAIL — 协议错误（见 $LOG）"; exit 1
fi
if [ "$RC" -ge 128 ]; then
    echo "RESULT: STOPPED — 进程被信号中断（RC=$RC，如 Ctrl-C），已完成 $DONE 轮，卡住的阶段=$STUCK"; exit 130
fi
if [ "$STUCK" != 0 ] || [ "$RC" = 1 ]; then
    echo "RESULT: FAIL — 还原请求丢失：窗口被过期的最大化 configure 重新翻成最大化（$STUCK 个阶段卡住，见 $LOG）"; exit 1
fi
if [ "$RC" = 2 ]; then
    echo "RESULT: ERROR — 阶段 A 失败或环境异常（见 $LOG）"; exit 3
fi
if [ "$DONE" = 0 ]; then
    echo "RESULT: SKIP — 没有完成任何一轮"; exit 2
fi
if grep -a -q "^MAXRESTORE: SURVIVED" "$LOG" && [ "$STUCK" = 0 ]; then
    echo "RESULT: PASS — $DONE 轮 B/C 阶段均正确还原，协议无违规（日志 $LOG）"; exit 0
fi
echo "RESULT: SKIP — 未得到明确结论（见 $LOG）"; exit 2
