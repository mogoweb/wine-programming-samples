/*
 * maxrestore.c — 回归测试程序（bug 387431 相关：在途最大化没有被取消）
 *
 * 缺陷：wayland_surface_update_state_toplevel() 只在 current.state 含 MAXIMIZED 时才向合成器发
 * unset_maximized。但合成器可能已经（或即将）最大化，而 current 还没有体现：
 *   1) 我们发过 set_maximized、合成器还没用 configure 确认       （pending_state 阶段）
 *   2) 合成器的最大化 configure 已入队、窗口线程还没处理          （requested 阶段）
 * 应用在这两个阶段里还原窗口（清 WS_MAXIMIZE）时，驱动不会通知合成器。随后窗口线程处理
 * 该 configure，把窗口又翻回 WS_MAXIMIZE —— 应用的还原请求丢失，窗口卡在最大化，而合成器
 * 与窗口状态不再一致。这正是"反复最大化/还原后界面异常"的另一半成因（协议错误那一半见
 * ackconf.c）。
 *
 * 阶段（每轮用一个新窗口）：
 *   A  SW_MAXIMIZE → 泵消息 → 应最大化；SW_RESTORE → 泵消息 → 应还原   （基本功能 sanity）
 *   B  SW_MAXIMIZE 后不泵消息、立刻 SW_RESTORE                           （pending_state 阶段）
 *   C  SW_MAXIMIZE 后不泵消息、只等 WM_WAYLAND_CONFIGURE 入队，再 SW_RESTORE（requested 阶段）
 * B/C 结束后泵消息 2.5s，检查 IsZoomed()：若仍为最大化，说明过期的最大化 configure 被应用，
 * 而驱动没有把它取消掉。
 *
 * 实现要点：
 *   - ShowWindow 中的 SetWindowPos 只同步发送消息，不会分发已投递的消息，所以 B/C 的时序
 *     完全由程序掌握。
 *   - WM_WAYLAND_CONFIGURE 是驱动内部消息，应用拿不到；用 MsgWaitForMultipleObjects(QS_POSTMESSAGE)
 *     等它入队即可，不能分发。
 *
 * 用法: maxrestore.exe [-n 轮数] [-w 泵消息毫秒]
 *       不带 -n 时无限循环，直到按 ESC（测试窗口有焦点）或关闭窗口；任一窗口卡在最大化即 FAIL。
 * 退出码: 0 PASS / 1 FAIL / 2 ERROR（阶段 A 失败，环境不支持）/ 130 ESC 停止
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static HINSTANCE g_hInstance;
static volatile BOOL g_escape = FALSE; /* 用户按了 ESC（或关闭了窗口），结束循环 */
static const WCHAR CLASS_NAME[] = L"maxrestore";

static LRESULT CALLBACK wnd_proc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) g_escape = TRUE;
        return 0;
    case WM_CLOSE:
        g_escape = TRUE;
        return 0; /* 不销毁，由主流程 DestroyWindow */
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

/* 泵消息 ms 毫秒。WM_QUIT 直接丢弃（窗口由主流程销毁）。 */
static void pump_messages(DWORD ms)
{
    DWORD end = GetTickCount() + ms;
    MSG msg;

    while (GetTickCount() < end)
    {
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        MsgWaitForMultipleObjects(0, NULL, FALSE, 20, QS_ALLINPUT);
    }
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

/* 不分发消息，等有已投递消息入队（最多 ms 毫秒）。返回是否等到。 */
static BOOL wait_posted_message(DWORD ms)
{
    return MsgWaitForMultipleObjects(0, NULL, FALSE, ms, QS_POSTMESSAGE) == WAIT_OBJECT_0;
}

static HWND create_window(void)
{
    HWND hWnd = CreateWindowExW(0, CLASS_NAME, L"maxrestore",
                                WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZE & ~WS_MINIMIZE,
                                100, 100, 640, 480, NULL, NULL, g_hInstance, NULL);
    if (hWnd) ShowWindow(hWnd, SW_SHOWNORMAL);
    return hWnd;
}

/* 返回 1=仍最大化（缺陷），0=已还原，-1=阶段 A 失败 */
static int run_phase(HWND hWnd, char phase, DWORD pump_ms)
{
    BOOL zoomed;
    RECT rc;

    printf("MAXRESTORE: %c start zoomed=%d\n", phase, IsZoomed(hWnd));

    switch (phase)
    {
    case 'A':
        ShowWindow(hWnd, SW_MAXIMIZE);
        pump_messages(pump_ms);
        if (!IsZoomed(hWnd))
        {
            printf("MAXRESTORE: A SW_MAXIMIZE did not maximize the window\n");
            return -1;
        }
        ShowWindow(hWnd, SW_RESTORE);
        break;
    case 'B':
        /* 不泵消息：合成器的最大化 configure 还没到，驱动处于 pending_state 阶段 */
        ShowWindow(hWnd, SW_MAXIMIZE);
        ShowWindow(hWnd, SW_RESTORE);
        break;
    case 'C':
        /* 等最大化 configure 入队但不分发：驱动处于 requested 阶段 */
        ShowWindow(hWnd, SW_MAXIMIZE);
        wait_posted_message(pump_ms);
        ShowWindow(hWnd, SW_RESTORE);
        break;
    }

    pump_messages(pump_ms);
    zoomed = IsZoomed(hWnd);
    GetWindowRect(hWnd, &rc);
    printf("MAXRESTORE: %c end zoomed=%d rect=%ldx%ld\n", phase, zoomed,
           (long)(rc.right - rc.left), (long)(rc.bottom - rc.top));
    return zoomed ? 1 : 0;
}

int main(int argc, char *argv[])
{
    int iters = 0;          /* 0 = 无限循环 */
    DWORD pump_ms = 1500;
    int i, bad = 0, done = 0;
    WNDCLASSW wc;
    MSG msg;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) pump_ms = (DWORD)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help"))
        {
            printf("usage: maxrestore.exe [-n rounds] [-w pump_ms]\n");
            return 0;
        }
    }
    if (pump_ms < 200) pump_ms = 200;

    g_hInstance = GetModuleHandleW(NULL);
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = g_hInstance;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = CLASS_NAME;
    if (!RegisterClassW(&wc))
    {
        printf("MAXRESTORE: RegisterClass failed: %lu\n", GetLastError());
        return 2;
    }

    printf("MAXRESTORE: start %s pump=%lums\n", iters ? "rounds" : "infinite loop (ESC to stop)",
           (unsigned long)pump_ms);

    for (i = 1; iters == 0 || i <= iters; i++)
    {
        HWND hWnd;
        int r;

        if (g_escape) break;
        hWnd = create_window();
        if (!hWnd)
        {
            printf("MAXRESTORE: CreateWindow failed: %lu\n", GetLastError());
            return 2;
        }
        /* 让初始 configure 被处理并确认 */
        pump_messages(pump_ms);

        r = run_phase(hWnd, 'A', pump_ms);
        if (r < 0)
        {
            DestroyWindow(hWnd);
            printf("MAXRESTORE: ERROR phase A failed (environment does not maximize via the driver?)\n");
            return 2;
        }

        r = run_phase(hWnd, 'B', pump_ms);
        if (r) bad++;
        DestroyWindow(hWnd);
        pump_messages(300);
        if (g_escape) break;

        hWnd = create_window();
        if (!hWnd) return 2;
        pump_messages(pump_ms);
        r = run_phase(hWnd, 'C', pump_ms);
        if (r) bad++;
        DestroyWindow(hWnd);
        pump_messages(300);
        done = i;

        printf("MAXRESTORE: iter=%d done, stuck windows so far=%d\n", i, bad);
        if (bad) break;
    }

    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) continue;
        DispatchMessageW(&msg);
    }

    if (bad)
    {
        printf("MAXRESTORE: FAIL %d window(s) stuck maximized after restore (iter=%d)\n", bad, done);
        return 1;
    }
    printf("MAXRESTORE: SURVIVED iterations=%d%s\n", done, g_escape ? " (stopped by ESC)" : "");
    return 0;
}
