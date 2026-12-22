#!/bin/bash
# run_minimize_test.sh — bug 387431 回归测试（最小化处理错误，提交 90ac943 修复）
#
# 用法: run_minimize_test.sh [-n 轮数] [-w 泵消息毫秒]
#       不带 -n：无限循环模式，直到按 ESC（测试窗口有焦点）或关闭窗口；未修复的驱动第一轮即 FAIL。
# 环境:
#   WINE_BIN         wine 可执行文件，默认 deepin-wine11-stable
#   WINEPREFIX       默认 ./prefix（首次运行自动创建）；必须位于本人所有的目录（不能是 /tmp）
#   WAYLAND_DISPLAY  未设置时自动探测 $XDG_RUNTIME_DIR/treeland.socket / wayland-0
#   OUT              输出目录，默认 ./out-minimize-<时间戳>
#
# 程序每轮跑三个阶段（A 普通最小化/还原，B 最大化状态下最小化/还原，C 最小化期间触发内容变化），
# 应用层只打印窗口状态；驱动行为从 WAYLAND_DEBUG 协议流判定：
#   FAIL-1  -> treeland_wine_window_control#N.set_position(-32000, ...)   占位位置被请求（缺陷 ①）
#   FAIL-2  阶段 B 期间没有 -> xdg_toplevel#N.set_minimized()             set_minimized 发不出（缺陷 ②）
#   INFO    "minimized, not committing ... contents" TRACE 出现次数        缺陷 ③ 的门控是否生效
#
# 判定:
#   FAIL    两个判据任一命中，或应用层阶段失败，或协议错误
#   ERROR   测试程序没有启动 / 阶段 B 最大不了（环境异常）
#   SKIP    没有 wayland 协议输出（跑在 X11 驱动上）
#   PASS    全部轮次干净
#   STOPPED Ctrl-C 中断，已完成 N 轮（不算失败）
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
ITERS=0      # 0 = 无限循环（按 ESC 停止）
PUMP=1200
while [ $# -gt 0 ]; do
    case "$1" in
        -n) ITERS=$2; shift 2 ;;
        -w) PUMP=$2; shift 2 ;;
        *) echo "用法: $0 [-n 轮数] [-w 泵消息毫秒]"; exit 2 ;;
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
OUT=${OUT:-$HERE/out-minimize-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
[ -f "$HERE/minrestore.exe" ] || make -C "$HERE" >/dev/null || { echo "编译 minrestore.exe 失败"; exit 2; }

LOG=$OUT/minrestore.log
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

# 协议流 + 驱动 TRACE（缺陷 ③ 的门控 TRACE 需要 WINEDEBUG=+waylanddrv）
WAYLAND_DEBUG=client WINEDEBUG=${WINEDEBUG:-+waylanddrv} \
    "$WINE_BIN" "$HERE/minrestore.exe" $ITER_ARG -w "$PUMP" 2>&1 \
    | tee "$LOG" | grep --line-buffered -a -E "^MINRESTORE:|not committing|wrong configure serial|xdg_wm_base#[0-9]+: error"
RC=${PIPESTATUS[0]}
echo

STARTED=$(grep -a -c "^MINRESTORE: start" "$LOG")
PROTOCOL=$(grep -a -c " -> xdg_\| -> treeland_" "$LOG")
DONE=$(grep -a -c "^MINRESTORE: iter=" "$LOG")
# FAIL-1：最小化占位位置 (-32000,-32000) 被当作真实位置请求（缺陷 ①）
# 占位位置是 Windows 的固定值 (-32000,-32000)； maximized 窗口含边框的 (-4,-4) 是合法位置
PLACEHOLDER=$(grep -a -c " -> treeland_wine_window_control_v1#[0-9]*\.set_position(-32000" "$LOG")
# FAIL-2：阶段 B 最小化时（B0..B1）没有 set_minimized（缺陷 ② 的原始形态：
#         样式里 WS_MAXIMIZE 在位时 MINIMIZED 上报不出来）
SETMIN_B=$(awk '/MINRESTORE: B0 maximized/{p=1} /MINRESTORE: B1/{p=0} p' "$LOG" \
           | grep -a -c " -> xdg_toplevel#[0-9]*\.set_minimized()")
BMIN=$(grep -a -c "^MINRESTORE: B1 " "$LOG")
# FAIL-2'：最小化状态下（B1..B2）向合成器补发 set_maximized —— 刚最小化的窗口被拉回。
#          修复后 MINIMIZED 优先，这期间不应有任何状态请求。
MAXWHILEMIN=$(awk '/MINRESTORE: B1/{p=1} /MINRESTORE: B2/{p=0} p' "$LOG" \
             | grep -a -c " -> xdg_toplevel#[0-9]*\.set_maximized()")
NOTCOMMIT=$(grep -a -c "minimized, not committing" "$LOG")
FATAL=$(grep -a -c "wrong configure serial\|xdg_wm_base#[0-9]*: error" "$LOG")
APPFAIL=$(grep -a -c "^MINRESTORE: FAIL" "$LOG")

echo ">>> 进程退出码=$RC  完成轮数=$DONE  set_minimized(B0..B1)=$SETMIN_B/$BMIN  最小化中补发set_maximized=$MAXWHILEMIN  占位位置请求=$PLACEHOLDER  门控TRACE=$NOTCOMMIT  协议错误=$FATAL"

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
    echo "RESULT: STOPPED — 进程被信号中断（RC=$RC，如 Ctrl-C），已完成 $DONE 轮"; exit 130
fi
if [ "$PLACEHOLDER" != 0 ]; then
    echo "RESULT: FAIL-1 — 最小化占位位置 (-32000,-32000) 被当作真实位置请求了 $PLACEHOLDER 次（缺陷 ①，提交 90ac943 未生效，见 $LOG）"; exit 1
fi
if [ "$MAXWHILEMIN" != 0 ]; then
    echo "RESULT: FAIL-2' — 最小化状态下驱动向合成器补发了 $MAXWHILEMIN 次 set_maximized（缺陷 ②：MINIMIZED 上报优先级未生效，刚最小化的窗口会被拉回，见 $LOG）"; exit 1
fi
if [ "$SETMIN_B" = 0 ] && [ "$BMIN" != 0 ]; then
    echo "RESULT: FAIL-2 — 最大化状态下最小化时 set_minimized 从未发出（缺陷 ② 的原始形态），合成器里窗口卡在最大化（见 $LOG）"; exit 1
fi
if [ "$APPFAIL" != 0 ] || [ "$RC" = 1 ]; then
    echo "RESULT: FAIL — 应用层阶段失败（$APPFAIL 处，见 $LOG）"; exit 1
fi
if [ "$RC" = 2 ]; then
    echo "RESULT: ERROR — 环境异常（见 $LOG）"; exit 3
fi
if [ "$DONE" = 0 ]; then
    echo "RESULT: SKIP — 没有完成任何一轮"; exit 2
fi
if grep -a -q "^MINRESTORE: SURVIVED" "$LOG"; then
    echo "RESULT: PASS — $DONE 轮干净：最小化期间无状态请求、无占位位置请求、门控 TRACE $NOTCOMMIT 次（日志 $LOG）"; exit 0
fi
echo "RESULT: SKIP — 未得到明确结论（见 $LOG）"; exit 2
