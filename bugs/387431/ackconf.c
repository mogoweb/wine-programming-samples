/*
 * ackconf.c — 回归测试程序（bug 387431）
 *
 * 复现 winewayland.drv 中 xdg_surface ack_configure 乱序。
 *
 * 缺陷：wayland_surface_reconfigure_xdg() 的"初始 configure 分支"（current.serial == 0 时直接
 * ack 最新的 requested）不会清理仍滞留在 processing 里的旧 configure；之后分支 1 一旦发现旧配置
 * 与窗口"兼容"就再次 ack 它。但该 serial 早已被上一次 ack 消费，treeland（wlroots
 * configure_list 语义）据此报 xdg_surface.invalid_serial，wine 的事件线程随即终止进程 ——
 * 即"窗口消失只剩托盘、托盘点不动"。
 *
 * 对应 wine-1142.log 的时序（A=初始 configure 21086，B=全屏 configure 21087）：
 *   A 进入 processing（processed 为 FALSE）→ B 到达 requested → 提交时初始分支 ack B，A 滞留
 *   → 之后 A 变得"兼容"，再次提交时分支 1 ack 已被消费的 A → 致命错误
 *
 * 触发条件只有两个：A 在 processing 里（未被 ack），B 在 requested 里，此时发生一次 flush。
 * 程序按窗口状态走两条路径之一：
 *
 *   路径 1（任务栏显示，工作区 < 屏幕）—— 时序完全可控：
 *     显示工作区大小的无边框窗口 → 等初始 configure A 入队后立刻分发（processing = A）
 *     → 分发经过 WM_WINDOWPOSCHANGING，钩子里置 WS_MAXIMIZE：PosChanged 后的 flush 因 A 与
 *       MAXIMIZED 不兼容而不会 ack A
 *     → 一次 pos-change 让驱动发 set_maximized；不泵消息地等 B 进入 requested
 *     → 提交：分支 1 不兼容，初始分支 ack B，A 滞留                        ← 缺陷
 *     → 清 WS_MAXIMIZE + pos-change：A 变得兼容，分支 1 ack 已被消费的 A  → 致命错误
 *
 *   路径 2（任务栏隐藏，窗口等于屏幕 → FULLSCREEN）—— 即 aDrive 日志的原样时序：
 *     ShowWindow 时驱动发 set_fullscreen；若 treeland 把初始 configure A 和全屏 configure B
 *     分两次发（冷启动时如此），A 被分发后 B 在第一次 flush 前进入 requested → 同样滞留。
 *     若 treeland 把两者合并成一个 configure，则不存在 A/B 对，本次无法复现（结果为 SKIP）。
 *
 * 实现要点：
 *   - WM_WAYLAND_CONFIGURE 是驱动内部消息，应用拿不到，只会在下一次消息检索时由 win32u
 *     直接处理；用 MsgWaitForMultipleObjects(QS_POSTMESSAGE) 等它入队再立刻分发。
 *   - 不能用带 WS_CAPTION 的窗口：首次处理 configure 时驱动会因服务端装饰协商翻转
 *     WS_CAPTION → SWP_FRAMECHANGED → 回调里提前 flush。窗口要建在 (0,0)，否则驱动的位置
 *     同步会做 SetWindowPos/flush。
 *
 * 协议层判定由 check_ack_order.py 基于 WAYLAND_DEBUG 输出完成，不依赖合成器是否严格。
 * 必须运行在 winewayland.drv（treeland 会话）上。
 *
 * 用法: ackconf.exe [-n 迭代次数] [-w 等待初始configure毫秒] [-s 等待B毫秒]
 *       不带 -n 时无限循环，直到按 ESC（需先点击测试窗口使其获得焦点）或关闭窗口；
 *       进程若被合成器终止，则不会打印 ACKCONF: SURVIVED。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HINSTANCE g_hInstance;
static BOOL g_paint_enabled = FALSE;
static BOOL g_hook_active = FALSE;      /* 正在分发初始 configure，WM_WINDOWPOSCHANGING 钩子生效 */
static BOOL g_hook_fired = FALSE;      /* 钩子已触发（初始 configure 已分发） */
static volatile BOOL g_escape = FALSE; /* 用户按了 ESC（或关闭了窗口），结束循环 */
static COLORREF g_color = RGB(0, 0, 0);
static const WCHAR CLASS_NAME[] = L"ackconf";

static void set_maximize_style_bits(HWND hWnd, BOOL on);

static LRESULT CALLBACK wnd_proc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_PAINT:
        if (g_paint_enabled)
        {
            /* 画点内容并 flush：EndPaint + GdiFlush 触发 surface 提交 → reconfigure → ack */
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);
            HBRUSH br = CreateSolidBrush(g_color);
            FillRect(hdc, &ps.rcPaint, br);
            DeleteObject(br);
            EndPaint(hWnd, &ps);
            GdiFlush();
        }
        else
        {
            /* 只验证区域，不产生 GDI flush */
            ValidateRect(hWnd, NULL);
        }
        return 0;
    case WM_WINDOWPOSCHANGING:
        /* 驱动分发 configure 时会调 SetWindowPos，这里就是"processing=A、requested 为空、
         * processed 为 FALSE"的同步点（PosChanging 的第一次 flush 在这之后才发生）。
         * 把驱动刚翻掉的 WS_MAXIMIZE 置回来，并留时间让合成器的最大化 configure B 到达
         * requested，这样接下来的第一次 flush 会走初始分支 ack B，A 就滞留在 processing 里。 */
        if (g_hook_active)
        {
            /* 驱动分发不带尺寸/状态的 configure 时，SetWindowPos 的 flags 正是
             * NOSIZE|NOMOVE|NOZORDER|NOACTIVATE|NOOWNERZORDER (0x217)，以此区分其它 SetWindowPos */
            const WINDOWPOS *wp0 = (const WINDOWPOS *)lp;
            if ((wp0->flags & 0x217) == 0x217 && !(wp0->flags & (SWP_FRAMECHANGED | SWP_SHOWWINDOW)))
            {
                g_hook_active = FALSE;
                g_hook_fired = TRUE;
                /* 置 WS_MAXIMIZE：随后 PosChanged 刷新配置时读到 MAXIMIZED，第二次 flush
                 * 因 A 不兼容而不会 ack A；且此时 processing 未处理完，驱动不会发 set_maximized */
                set_maximize_style_bits(hWnd, TRUE);
            }
        }
        return 0;
    case WM_KEYDOWN:
        /* Wayland 下按键只送给有焦点的 surface：需要先点击测试窗口，再按 ESC */
        if (wp == VK_ESCAPE) g_escape = TRUE;
        return 0;
    case WM_CLOSE:
        g_escape = TRUE;      /* 不在这里销毁，让本轮迭代正常结束后退出循环 */
        return 0;
    case WM_NCPAINT:
        return 0;
    case WM_NCACTIVATE:
        return TRUE;
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

static void set_maximize_style_bits(HWND hWnd, BOOL on)
{
    LONG style = GetWindowLongW(hWnd, GWL_STYLE);
    if (on) style |= WS_MAXIMIZE;
    else style &= ~WS_MAXIMIZE;
    SetWindowLongW(hWnd, GWL_STYLE, style);
}

/* 置/清 WS_MAXIMIZE 样式位并触发一次 pos-change：驱动在 pos-change 时据此发 set/unset_maximized。
 * 不用 ShowWindow(SW_MAXIMIZE)：popup 窗口铺满屏幕会被 win32u 判成 FULLSCREEN。 */
static void set_maximize_style(HWND hWnd, BOOL on)
{
    set_maximize_style_bits(hWnd, on);
    SetWindowPos(hWnd, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

static void pump_messages(DWORD ms)
{
    DWORD start = GetTickCount();
    MSG msg;
    while (GetTickCount() - start < ms)
    {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(1);
    }
}

/* 同步重绘一次：UpdateWindow 直接发送 WM_PAINT，不会处理已投递的消息 */
static void commit(HWND hWnd, COLORREF color)
{
    g_paint_enabled = TRUE;
    g_color = color;
    InvalidateRect(hWnd, NULL, FALSE);
    UpdateWindow(hWnd);
}

static void run_iteration(int iter, DWORD wait_ms, DWORD sleep_ms)
{
    HWND hWnd;
    RECT wsize;
    DWORD dwStart = GetTickCount();
    MSG msg;

    /* 无边框 popup，小于屏幕（否则被判定为 FULLSCREEN），建在 (0,0)（treeland 对新窗口报
     * configure_position(0,0)，不会因位置同步而做 SetWindowPos/flush）。不能带 WS_CAPTION：
     * 首次处理 configure 时驱动会因服务端装饰协商翻转 WS_CAPTION → SWP_FRAMECHANGED → 回调。 */
    /* 尺寸：严格等于工作区。最大化 configure 的尺寸就是工作区，驱动要求窗口不小于配置尺寸才
     * 认为"兼容"；又不能铺满整个屏幕，否则会被判成 FULLSCREEN（初始配置与 FULLSCREEN 是
     * "兼容"的，走不出缺陷分支）。所以任务栏必须处于显示状态（工作区 < 屏幕）。 */
    {
        HMONITOR mon = MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) wsize = mi.rcWork;
        else SetRect(&wsize, 0, 0, 1600, 900);
        if (iter == 1)
            printf("ACKCONF: monitor=%ldx%ld work=%ldx%ld%s\n",
                   (long)(mi.rcMonitor.right - mi.rcMonitor.left), (long)(mi.rcMonitor.bottom - mi.rcMonitor.top),
                   (long)(wsize.right - wsize.left), (long)(wsize.bottom - wsize.top),
                   (wsize.bottom - wsize.top == mi.rcMonitor.bottom - mi.rcMonitor.top &&
                    wsize.right - wsize.left == mi.rcMonitor.right - mi.rcMonitor.left)
                       ? "  WARN: 工作区等于屏幕（任务栏隐藏？），本次无法构造目标路径" : "");
    }
    hWnd = CreateWindowExW(0, CLASS_NAME, L"ackconf", WS_POPUP,
                           0, 0, wsize.right - wsize.left, wsize.bottom - wsize.top,
                           NULL, NULL, g_hInstance, NULL);
    if (!hWnd)
    {
        printf("ACKCONF: iter=%d CreateWindow failed %lu\n", iter, (unsigned long)GetLastError());
        return;
    }

    /* 步骤 1：显示窗口（普通状态，驱动不会发任何状态请求），等初始 configure A 入队后立刻分发。
     * WM_WAYLAND_CONFIGURE 是驱动内部消息，应用拿不到，只会在下一次消息检索时由 win32u
     * 直接处理，所以用 MsgWaitForMultipleObjects(QS_POSTMESSAGE) 等它入队，再用 PeekMessage
     * 分发。分发过程中：processing = A；PosChanging 的第一次 flush 因 requested 为空而失败；
     * 钩子里置 WS_MAXIMIZE → PosChanged 刷新配置读到 MAXIMIZED 并把 processed 置 TRUE；
     * 第二次 flush 因 A（无状态位）与 MAXIMIZED 不兼容而不会 ack A。 */
    g_paint_enabled = FALSE;
    g_hook_fired = FALSE;
    g_hook_active = FALSE;
    /* SW_SHOW：显示并激活（要能收到 ESC 按键）。此时还没有 WS_MAXIMIZE，无副作用；
     * 之后该样式位是在分发初始 configure 的钩子里才置上的。 */
    ShowWindow(hWnd, SW_SHOW);
    g_hook_active = TRUE;   /* 此刻起才会把 SetWindowPos 当作 configure 分发 */
    {
        DWORD start = GetTickCount();
        while (!g_hook_fired && GetTickCount() - start < wait_ms)
        {
            MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_POSTMESSAGE);
            while (!g_hook_fired && PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    }
    printf("ACKCONF: iter=%d hWnd=0x%lx step1 shown, initial configure %s (+%lu)\n",
           iter, (unsigned long)(uintptr_t)hWnd, g_hook_fired ? "dispatched" : "NOT dispatched",
           (unsigned long)(GetTickCount() - dwStart));

    /* 步骤 2：一次 pos-change → 驱动读到 WS_MAXIMIZE，发 set_maximized（此时 processed 已为
     * TRUE，走请求分支）。这次 pos-change 里的 flush 同样因 A 不兼容而不会 ack A。
     * 必须在 A 分发之后才请求：更早请求会被 treeland 合并进初始 configure，就没有 B 了。 */
    SetWindowPos(hWnd, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    /* 步骤 3：不泵消息地等待，让合成器的最大化 configure B 到达 requested，而它对应的
     * WM_WAYLAND_CONFIGURE 留在队列里不被处理（否则会顶掉滞留的 A）。 */
    Sleep(sleep_ms);

    /* 步骤 3b：提交。分支 1 因 A 不兼容被跳过，初始分支 ack B —— A 滞留在 processing（缺陷所在）。 */
    commit(hWnd, RGB(0x33, 0x66, 0x99));
    printf("ACKCONF: iter=%d step3 maximize requested, waited %lums, committed (+%lu)\n",
           iter, (unsigned long)sleep_ms, (unsigned long)(GetTickCount() - dwStart));

    /* 步骤 5：退出最大化状态 → 驱动发 unset_maximized；这次 pos-change 里的 flush 走分支 1，
     * 未修复的驱动在这里 ack 滞留的初始 serial → 致命协议错误。 */
    set_maximize_style(hWnd, FALSE);
    printf("ACKCONF: iter=%d step5 maximize style cleared (+%lu)\n", iter, (unsigned long)(GetTickCount() - dwStart));

    /* 步骤 6：再次提交。 */
    commit(hWnd, RGB(0x99, 0x66, 0x33));

    /* 步骤 7：留时间让合成器把错误事件送回。进程被终止则下面这行不会出现。 */
    pump_messages(500);
    printf("ACKCONF: iter=%d step7 still alive after 500ms (+%lu)\n",
           iter, (unsigned long)(GetTickCount() - dwStart));

    DestroyWindow(hWnd);
    pump_messages(100);
}

int main(int argc, char **argv)
{
    WNDCLASSW wndClass;
    int iters = 0, i;   /* iters <= 0：无限循环，按 ESC 退出 */
    DWORD wait_ms = 300, sleep_ms = 60;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) iters = atoi(argv[++i]);   /* <= 0: 无限循环 */
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) wait_ms = (DWORD)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) sleep_ms = (DWORD)atoi(argv[++i]);
        else { printf("usage: ackconf.exe [-n iters] [-w wait_ms] [-s sleep_ms]\n"); return 2; }
    }

    g_hInstance = GetModuleHandleW(NULL);
    memset(&wndClass, 0, sizeof(wndClass));
    wndClass.lpfnWndProc = wnd_proc;
    wndClass.hInstance = g_hInstance;
    wndClass.hbrBackground = NULL;
    wndClass.lpszClassName = CLASS_NAME;
    if (!RegisterClassW(&wndClass))
    {
        printf("ACKCONF: RegisterClass failed %lu\n", (unsigned long)GetLastError());
        return 2;
    }

    printf("ACKCONF: start %s wait=%lums sleep=%lums\n",
           iters > 0 ? "iters" : "infinite loop (ESC to stop)", (unsigned long)wait_ms,
           (unsigned long)sleep_ms);
    fflush(stdout);

    /* 不带 -n 时无限循环，直到用户按 ESC（或关闭窗口）。
     * 进程若被合成器的协议错误终止，下面的循环和 SURVIVED 都不会执行到。 */
    for (i = 1; iters <= 0 || i <= iters; i++)
    {
        run_iteration(i, wait_ms, sleep_ms);
        fflush(stdout);
        if (g_escape || (GetAsyncKeyState(VK_ESCAPE) & 0x8000))
        {
            g_escape = TRUE;
            printf("ACKCONF: ESC pressed, stop after %d iterations\n", i);
            break;
        }
    }

    /* 走到这里说明没有任何一次迭代触发致命协议错误 */
    printf("ACKCONF: SURVIVED iterations=%d%s\n", g_escape ? i : i - 1, g_escape ? " (stopped by ESC)" : "");
    fflush(stdout);
    return 0;
}
