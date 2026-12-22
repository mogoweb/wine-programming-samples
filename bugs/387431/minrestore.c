/*
 * minrestore.c — 回归测试程序（bug 387431 相关：最小化处理错误，提交 90ac943 修复）
 *
 * 该提交修复的三个缺陷：
 *   ① 占位位置被当成真实位置：最小化的窗口被 Windows 放到 (-32000,-32000)，修复前驱动把这个
 *      位置通过 treeland_wine_window_control.set_position 发给合成器 → 合成器把刚最小化的窗口
 *      重新显示（屏幕外）并上报"已还原"，在驱动里引发 restore/re-maximize 链。
 *      修复：wayland_surface_set_wine_position() 在最小化时不请求位置。
 *   ② 状态优先级：最大化状态下最小化的窗口保留 WS_MAXIMIZE 样式（为了还原回最大化），修复前
 *      驱动上报 MAXIMIZED（MINIMIZED 是最后优先级）→ set_minimized 永远发不出去，合成器里
 *      窗口卡在最大化。修复：wayland_win_data_get_config() 里 MINIMIZED 优先。
 *   ③ 占位内容被提交：最小化时窗口 surface 是 160x31 占位尺寸，修复前其内容照样提交 → 还原时
 *      先显示一个被拉伸的小窗再变大。修复：最小化时不提交占位内容。
 *
 * 阶段（每轮用一个新窗口，普通 640x480 带标题栏窗口，不依赖任务栏状态）：
 *   A  SW_MINIMIZE → SW_RESTORE                     普通最小化/还原 sanity
 *   B  SW_MAXIMIZE → SW_MINIMIZE → (iconic 态再触发一次 pos-change) → SW_RESTORE
 *      缺陷 ①② 的主路径。关键点是 iconic 态的第二次 pos-change（SWP_FRAMECHANGED）：
 *      此时 WS_MAXIMIZE 已回到样式里，win32u 按"还原到最大化位置"重新放置窗口——
 *      修复前驱动把这个位置请求发给合成器，刚最小化的窗口被拉回（B15 解除最小化），
 *      随后应用的还原意图丢失（B2 不再是最大化）；修复后 MINIMIZED 优先 + 位置门控，
 *      窗口保持最小化，还原回最大化。
 *   C  最小化状态下触发内容变化再还原                缺陷 ③ 期间无提交（脚本看协议流 TRACE）
 *
 * 判定（run_minimize_test.sh 结合 WAYLAND_DEBUG=client + WINEDEBUG=+waylanddrv）：
 *   FAIL-1   协议流出现 -> treeland_wine_window_control_v1#N.set_position(-32000, ...)（缺陷 ①）
 *   FAIL-2'  最小化状态下（B1..B2）协议流出现 set_maximized（缺陷 ② 的 re-maximize 形态）
 *   FAIL-2   阶段 B（B0..B1）没有 set_minimized（缺陷 ② 的原始形态；win32u 在最小化那次
 *            pos-change 时会先清掉 WS_MAXIMIZE，所以本环境触发的是 FAIL-2' 而不是它）
 *   应用层   B15 仍 iconic、B2/C0 还原回最大化（修复前：B15 被拉回、B2 zoomed=0）
 *
 * 用法: minrestore.exe [-n 轮数] [-w 泵消息毫秒]
 *       不带 -n 时无限循环，直到按 ESC（测试窗口有焦点）或关闭窗口。
 * 退出码: 0 PASS / 1 FAIL（应用层判据失败）/ 2 ERROR / 130 ESC 停止
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HINSTANCE g_hInstance;
static volatile BOOL g_escape = FALSE;
static const WCHAR CLASS_NAME[] = L"minrestore";

static LRESULT CALLBACK wnd_proc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) g_escape = TRUE;
        return 0;
    case WM_CLOSE:
        g_escape = TRUE;
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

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

static HWND create_window(void)
{
    HWND hWnd = CreateWindowExW(0, CLASS_NAME, L"minrestore", WS_OVERLAPPEDWINDOW,
                                100, 100, 640, 480, NULL, NULL, g_hInstance, NULL);
    if (hWnd) ShowWindow(hWnd, SW_SHOWNORMAL);
    return hWnd;
}

static void print_rect(const char *tag, HWND hWnd)
{
    RECT rc;
    GetWindowRect(hWnd, &rc);
    printf("MINRESTORE: %s zoomed=%d iconic=%d rect=(%ld,%ld) %ldx%ld\n", tag,
           IsZoomed(hWnd) != 0, IsIconic(hWnd) != 0,
           (long)rc.left, (long)rc.top, (long)(rc.right - rc.left), (long)(rc.bottom - rc.top));
}

static BOOL same_rect(const RECT *a, const RECT *b)
{
    return a->left == b->left && a->top == b->top &&
           a->right == b->right && a->bottom == b->bottom;
}

int main(int argc, char *argv[])
{
    int iters = 0, i, bad = 0, done = 0;
    DWORD pump_ms = 1200;
    WNDCLASSW wc;
    MSG msg;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) pump_ms = (DWORD)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help"))
        {
            printf("usage: minrestore.exe [-n rounds] [-w pump_ms]\n");
            return 0;
        }
    }
    if (pump_ms < 300) pump_ms = 300;

    g_hInstance = GetModuleHandleW(NULL);
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = g_hInstance;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = CLASS_NAME;
    if (!RegisterClassW(&wc))
    {
        printf("MINRESTORE: RegisterClass failed: %lu\n", GetLastError());
        return 2;
    }

    printf("MINRESTORE: start %s pump=%lums\n",
           iters ? "rounds" : "infinite loop (ESC to stop)", (unsigned long)pump_ms);

    for (i = 1; iters == 0 || i <= iters; i++)
    {
        HWND hWnd;
        RECT rc0, rc;

        if (g_escape) break;
        hWnd = create_window();
        if (!hWnd)
        {
            printf("MINRESTORE: CreateWindow failed: %lu\n", GetLastError());
            return 2;
        }
        pump_messages(pump_ms); /* 等初始 configure 处理完 */
        GetWindowRect(hWnd, &rc0);
        print_rect("A0 created", hWnd);

        /* ---- 阶段 A：普通最小化/还原 ---- */
        ShowWindow(hWnd, SW_MINIMIZE);
        pump_messages(pump_ms);
        print_rect("A1 minimized", hWnd);
        if (!IsIconic(hWnd))
        {
            printf("MINRESTORE: FAIL A SW_MINIMIZE did not minimize the window\n");
            bad++;
        }
        ShowWindow(hWnd, SW_RESTORE);
        pump_messages(pump_ms);
        print_rect("A2 restored", hWnd);
        GetWindowRect(hWnd, &rc);
        if (!same_rect(&rc, &rc0))
        {
            printf("MINRESTORE: FAIL A restore did not return to the original geometry\n");
            bad++;
        }

        /* ---- 阶段 B：最大化状态下最小化（缺陷 ①②）---- */
        ShowWindow(hWnd, SW_MAXIMIZE);
        pump_messages(pump_ms);
        if (!IsZoomed(hWnd))
        {
            DestroyWindow(hWnd);
            printf("MINRESTORE: ERROR SW_MAXIMIZE did not maximize (environment)\n");
            return 2;
        }
        print_rect("B0 maximized", hWnd);
        ShowWindow(hWnd, SW_MINIMIZE);
        pump_messages(pump_ms);
        print_rect("B1 minimized-while-maximized", hWnd);
        if (!IsIconic(hWnd))
        {
            printf("MINRESTORE: FAIL B window did not minimize while maximized\n");
            bad++;
        }
        /* 最小化状态下再触发一次 pos-change：此时 WS_MAXIMIZE 已回到样式里，驱动读到的
         * 是 MAXIMIZED|MINIMIZED。状态优先级缺陷（MINIMIZED 最后）在这里暴露：修复前
         * 驱动会上报 MAXIMIZED 并向合成器补发 set_maximized —— 刚最小化的窗口被拉回；
         * 修复后 MINIMIZED 优先，什么都不该发。脚本从协议流判定。 */
        SetWindowPos(hWnd, NULL, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        pump_messages(pump_ms);
        print_rect("B15 pos-change while iconic", hWnd);
        if (!IsIconic(hWnd))
        {
            printf("MINRESTORE: FAIL B window un-minimized by a mere pos-change\n");
            bad++;
        }
        /* 保持最小化一会在泵消息，让驱动/合成器有时间走完（修复前的）错误链条 */
        pump_messages(pump_ms);
        ShowWindow(hWnd, SW_RESTORE);
        pump_messages(pump_ms);
        print_rect("B2 restored", hWnd);
        if (!(IsZoomed(hWnd) && !IsIconic(hWnd)))
        {
            printf("MINRESTORE: FAIL B restore did not return to the maximized state\n");
            bad++;
        }

        /* ---- 阶段 C：最小化状态下触发内容变化后还原（缺陷 ③ 期间）---- */
        ShowWindow(hWnd, SW_MINIMIZE);
        pump_messages(pump_ms);
        /* 窗口内容过时时仍触发一次重绘尝试：占位 surface 尺寸下提交与否由脚本从协议流判断 */
        InvalidateRect(hWnd, NULL, TRUE);
        pump_messages(pump_ms);
        ShowWindow(hWnd, SW_RESTORE);
        pump_messages(pump_ms);
        print_rect("C0 restored", hWnd);
        GetWindowRect(hWnd, &rc);
        if (rc.left <= -30000 || rc.top <= -30000)
        {
            printf("MINRESTORE: FAIL C window restored at the placeholder position\n");
            bad++;
        }

        DestroyWindow(hWnd);
        pump_messages(300);
        done = i;
        printf("MINRESTORE: iter=%d done, bad phases so far=%d\n", i, bad);
        if (bad) break;
    }

    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) continue;
        DispatchMessageW(&msg);
    }

    if (bad)
    {
        printf("MINRESTORE: FAIL %d phase(s) misbehaved (iter=%d)\n", bad, done);
        return 1;
    }
    printf("MINRESTORE: SURVIVED iterations=%d%s\n", done, g_escape ? " (stopped by ESC)" : "");
    return 0;
}
