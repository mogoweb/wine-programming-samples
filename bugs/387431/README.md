# Bug 387431 复现：xdg_surface ack_configure 乱序导致进程被合成器终止

复现 Wine Wayland 驱动（`winewayland.drv`）中一个 ack 顺序缺陷：新建 toplevel 时，驱动把初始
configure 留在 `processing` 里，随后用"初始 configure 分支"ack 了更新的 configure，之后又把旧的
ack 一遍。旧 serial 早已被消费，合成器（treeland，wlroots `configure_list` 语义）据此报
`xdg_surface.invalid_serial`，Wine 的事件线程随即终止进程——表现为"窗口消失只剩托盘图标、
托盘点不动"。

原始触发场景：阿里云盘（Electron 应用）在 treeland 下反复点视频播放器的最大化/还原，1~20 次后
界面消失。本示例用一个纯 Win32 窗口把缺陷条件造出来，不依赖手点和运气。

## 缺陷分析

`wayland_surface_reconfigure_xdg()`（`dlls/winewayland.drv/wayland_surface.c`）在每次提交时：

```
分支 1: processing 已处理且与窗口"兼容"          → ack(processing.serial)
分支 2: current.serial == 0 且 requested 兼容    → ack(requested.serial)      ← 不清理 processing
```

触发条件只有两个：**A 在 `processing` 里（未被 ack）、B 在 `requested` 里，此时发生一次 flush**。
分支 2 ack 了 B（按协议，同时消费了 A），但 A 仍留在 `processing` 里；之后窗口状态变化使 A
变得"兼容"，分支 1 再次 ack A → 致命协议错误。

原始日志中的时序（A = 初始 configure 21086，B = 全屏 configure 21087）：

```
configure(21086) → processing = 21086
configure(21087) → requested
ack_configure(21087)                 ← 初始分支，A 滞留
...
ack_configure(21086)                 ← 分支 1，A 早已被消费 → invalid_serial
wl_display.error(xdg_wm_base, 4, "wrong configure serial: 21086")
```

修复方向：ack 统一走"只 ack 最新 serial、每个 serial 只 ack 一次、绝不回退"的入口；初始分支
ack 后丢弃被取代的 `processing`。

## 程序说明

| 文件 | 说明 |
|------|------|
| `ackconf.c` | 复现程序：创建窗口并按缺陷时序操作，打印每一步（`ACKCONF:` 前缀）。默认无限循环，按 ESC 退出；`-n N` 指定轮数 |
| `check_ack_order.py` | 协议层检查：解析 `WAYLAND_DEBUG` 输出，按 xdg-shell 规则检查 ack 是否合法 |
| `run_ackconf_test.sh` | 一键运行 + 判定（FAIL / PASS / SKIP / ERROR）。不带 `-n` 时无限循环直到按 ESC，终端实时显示 `ACKCONF:` 行和致命错误 |
| `maxrestore.c` | 复现程序（第二个缺陷）：`SW_MAXIMIZE` 后立刻/在 configure 入队后 `SW_RESTORE`，检查窗口是否被过期的最大化 configure 翻回去（`MAXRESTORE:` 前缀）。默认无限循环，按 ESC 退出；`-n N` 指定轮数 |
| `run_maxrestore_test.sh` | 第二个缺陷的一键运行 + 判定（FAIL / PASS / SKIP / ERROR / STOPPED） |
| `minrestore.c` | 复现程序（第三个缺陷，提交 90ac943）：最小化占位位置 (-32000,-32000) 被当作真实位置、MINIMIZED 上报优先级、占位内容提交（`MINRESTORE:` 前缀）。默认无限循环，按 ESC 退出 |
| `run_minimize_test.sh` | 第三个缺陷的一键运行 + 判定（FAIL-1 / FAIL-2' / PASS / SKIP / ERROR / STOPPED） |
| `Makefile` | `make` 生成 `ackconf.exe`、`maxrestore.exe`、`minrestore.exe` |

### 复现步骤

| 步骤 | 程序动作 | 驱动内对应 |
|------|----------|------------|
| 1 | 显示工作区大小的无边框窗口；等初始 configure A 入队后立刻分发 | `processing = A`；分发经过 `WM_WINDOWPOSCHANGING`，钩子里置 WS_MAXIMIZE → 之后的 flush 因 A 与 MAXIMIZED 不兼容而不会 ack A |
| 2 | 一次 pos-change | 驱动发 `set_maximized` |
| 3 | 不泵消息地等待，让最大化 configure B 进入 `requested` | |
| 4 | 提交 | 分支 1 不兼容 → 初始分支 ack B，**A 滞留**（缺陷所在） |
| 5 | 清 WS_MAXIMIZE + pos-change | 驱动发 `unset_maximized`；flush 走分支 1 ack 已被消费的 A → **致命错误** |
| 6 | 泵消息 500ms | 未修复：进程被终止，不打印 `SURVIVED`；已修复：打印 `ACKCONF: SURVIVED` |

### 前置条件

- **必须在 treeland 会话中运行**（走 `winewayland.drv`）；走 X11 驱动时没有 Wayland 协议输出，脚本报 SKIP。
- **任务栏处于显示状态（工作区 < 屏幕）**。此时上述步骤的时序完全由程序掌握，结果是确定的。
  任务栏隐藏时窗口会被判成 FULLSCREEN，只能走原始日志那种时序（依赖合成器是否把初始/全屏
  configure 分开发），脚本除 FAIL 外一律报 SKIP。

### 实现要点

调试过程中发现的几个 Wine 机制，决定了示例为什么必须这样写：

- `WM_WAYLAND_CONFIGURE` 是驱动内部消息（`message & 0x80000000`），`PeekMessage` 永远不会
  把它返回给应用：`PM_REMOVE` 时由 win32u 直接处理，`PM_NOREMOVE` 时跳过。所以用
  `MsgWaitForMultipleObjects(QS_POSTMESSAGE)` 等它入队再立刻分发。
- `PeekMessage` / `MsgWaitForMultipleObjects` 在入口或空闲时会 flush 所有窗口 surface。flush 若
  发生在 A 分发之前（`requested` 仍非空），初始分支会当场把 A ack 掉——A 的分发要紧跟入队，
  且分发期间的 flush 要靠"不兼容"挡住。
- 带 `WS_CAPTION` 的窗口会在首次处理 configure 时被驱动翻转样式（服务端装饰协商）→
  `SWP_FRAMECHANGED` → 提前 flush。窗口要建在 (0,0)，否则驱动的位置同步会做 SetWindowPos/flush。
- 创建时就带 `WS_MAXIMIZE` 会让 win32u 按最大化尺寸放置窗口 → 被判成 FULLSCREEN；
  `ShowWindow(SW_SHOWNORMAL)` 会清掉 `WS_MAXIMIZE`，要用 `SW_SHOWNA`。

## 编译

```bash
cd bugs/387431
make                    # 默认 x86_64-w64-mingw32-gcc
make CC=i686-w64-mingw32-gcc   # 32 位
make CC=gcc             # MSYS2/MinGW 原生编译
```

## 运行

```bash
# 一键复现 + 判定（默认用系统 deepin-wine11-stable，容器 ./prefix 首次运行自动创建）
./run_ackconf_test.sh                         # 无限循环模式：点击测试窗口后按 ESC 停止
./run_ackconf_test.sh -n 20 -w 500 -s 120     # 固定 20 轮（自动化用），更长等待

# 用构建树的 wine（例如对照补丁前后）
export WINEDLLPATH=<wine-build>/dlls:<wine-build>/libs/wine
WINE_BIN=<wine-build>/wine WINEPREFIX=$HOME/ackconf-prefix ./run_ackconf_test.sh -n 5

# 直接运行：无限循环，按 ESC 退出（见下）
WAYLAND_DEBUG=1 WINEDEBUG=+waylanddrv wine ackconf.exe
```

### 无限循环模式

不带 `-n` 时程序无限重复复现步骤，直到用户按 **ESC**（或关闭测试窗口）：

```
ACKCONF: start infinite loop (ESC to stop) wait=300ms sleep=60ms
ACKCONF: iter=1 hWnd=0x2004e step1 shown, initial configure dispatched (+20)
...
ACKCONF: ESC pressed, stop after 18 iterations
ACKCONF: SURVIVED iterations=18 (stopped by ESC)
```

- 未修复的驱动：循环中的某一轮会触发协议错误，进程被合成器终止，**不会打印 `SURVIVED`**
  （`run_ackconf_test.sh` 会立即在终端打出 `wrong configure serial` 并判定 FAIL）。
- 已修复的驱动：一直循环到按 ESC，最后打印 `SURVIVED`；用 Ctrl-C 中断则报 STOPPED，不算失败。
- Wayland 下按键只送给有焦点的 surface：请先**点击一下测试窗口**再按 ESC（每轮都会新建窗口，
  合成器通常会把焦点给新窗口；若 ESC 没反应，再点一下窗口）。也可直接关闭测试窗口（Alt+F4 /
  点关闭）退出。
- `-w` / `-s` 可调整每轮中等待初始 configure 和等待 B 的时间。

脚本自动探测会话 socket（`$XDG_RUNTIME_DIR/treeland.socket` / `wayland-0`），可用
`WAYLAND_DISPLAY` / `WINE_BIN` / `WINEPREFIX` 环境变量覆盖。注意 WINEPREFIX 必须位于本人所有的
目录：Wine 会拒绝在 `/tmp` 这类目录下创建容器（`'/tmp' is not owned by you`）。要在阿里云盘的玲珑沙箱里跑：

```bash
ll-cli run com.adrive.deepin -- env WINEPREFIX=~/.deepinwine/com.adrive.deepin.linglong \
    WAYLAND_DEBUG=1 WINEDEBUG=+waylanddrv \
    /runtime/deepin-wine11-stable/bin/wine ackconf.exe -n 5
python3 check_ack_order.py <日志>
```

## 判定

`check_ack_order.py` 直接检查 `WAYLAND_DEBUG` 协议流：每个 `xdg_surface` 上 ack 的 serial 必须仍在
"已发送未确认"列表里（ack 会消费它及所有更早的）。**不依赖合成器是否严格**，在宽松的合成器上
也能判出乱序。`越过的configure` 是覆盖度指标：>0 表示确实出现了"新 configure 被 ack、旧的仍未
确认"。

| 结果 | 含义 |
|------|------|
| `RESULT: FAIL` | 日志有 `xdg_wm_base#N: error 4: wrong configure serial: S`，无 `ACKCONF: SURVIVED`，检查报 `*** 违规` —— 驱动存在缺陷 |
| `RESULT: PASS` | `ACKCONF: SURVIVED iterations=N`，`违规ack=0`，且 `越过的configure > 0`（目标路径被走到但未出错） |
| `RESULT: SKIP` | 没走 Wayland 驱动 / 没触发到目标路径 / 任务栏隐藏（见前置条件） |

验证记录（deepin-wine 11.0，treeland，构建树 wine）：任务栏显示时未修复驱动 FAIL（第 1 轮迭代
即命中）、修复后 PASS（`SURVIVED iterations=5`，`越过的configure=1`，`违规ack=0`）。任务栏隐藏
（终端全屏，工作区==屏幕）时走"路径 2"，结果有随机性：交替各跑 10 次，未修复 5/10 被合成器
终止（`wrong configure serial: 78300/79216/85642/86604/87540`），仅修 ack 乱序的驱动 10/10 存活
（共 100 轮，`违规ack=0`；此状态判定为 SKIP，但 FAIL 仍可信）。

## 第三个缺陷：最小化处理错误（minrestore，提交 90ac943）

提交 90ac943 修复的三个缺陷（同属 387431 症状链，详见 `minrestore.c` 头部注释）：

| 缺陷 | 表现 | 判据 |
|------|------|------|
| ① 占位位置当真实位置 | 最小化时窗口在 (-32000,-32000)，驱动照发给合成器 → 合成器把刚最小化的窗口拉回屏幕 | 协议流出现 `set_position(-32000, ...)` |
| ② MINIMIZED 优先级 | 最大化状态下最小化的窗口保留 `WS_MAXIMIZE` 样式，修复前上报成 MAXIMIZED | iconic 态的 pos-change 后窗口被解除最小化（应用层直接可见） |
| ③ 占位内容提交 | 160x31 的占位 surface 内容被提交 → 还原时先显示拉伸的小窗 | 协议流无提交 + TRACE `minimized, not committing` |

```bash
./run_minimize_test.sh             # 无限循环，ESC 停止
./run_minimize_test.sh -n 20       # 固定轮数（自动化）
```

验证记录（同上环境，构建 90ac943~1 与 HEAD 对照，各 2 轮，日志在内部仓库
`test/bugs/387431/evidence-minimize/`）：修复前 FAIL——B 阶段 iconic 态一次 pos-change 就把
窗口拉回（应用层 `B window un-minimized by a mere pos-change`），还原意图丢失（`B restore did
not return to the maximized state`），协议层 `set_position(-32000)` 3 次；HEAD 全部干净，PASS，
门控 TRACE 1670 次。注：缺陷 ② 在本环境以 re-maximize 形态触发（win32u 在最小化的第一次
pos-change 时 WS_MAXIMIZE 尚未恢复，`set_minimized` 能正常发出）。

## 第二个缺陷：在途最大化没有被取消（maxrestore）

`wayland_surface_update_state_toplevel()` 只在 `current.state` 含 MAXIMIZED 时才向合成器发
`unset_maximized`。但合成器可能已经（或即将）最大化，而 `current` 还没有体现：

| 阶段 | 状态 |
|------|------|
| pending_state | 我们发过 `set_maximized`，合成器还没用 configure 确认 |
| requested | 合成器的最大化 configure 已入队、窗口线程还没处理 |
| processing | configure 已应用（`WS_MAXIMIZE` 已翻转）但还没 ack |

应用在这些窗口期里还原窗口（清 `WS_MAXIMIZE`）时，驱动什么都不发；随后窗口线程处理该
configure，把窗口又翻回 `WS_MAXIMIZE`——应用的还原请求丢失，窗口卡在最大化，合成器与窗口
状态不再一致。这是"反复最大化/还原后界面异常"的另一半，与上面的 ack 乱序相互独立
（只修 ack 乱序时本缺陷仍在）。

复现阶段（每轮用一个新窗口）：

| 阶段 | 操作 | 期望（修复后） |
|------|------|----------------|
| A | `SW_MAXIMIZE` → 泵消息 → `SW_RESTORE` | 最大化/还原都正常（sanity） |
| B | `SW_MAXIMIZE` 后不泵消息、立刻 `SW_RESTORE`（pending_state 阶段） | 还原成功 |
| C | `SW_MAXIMIZE` 后只等 configure 入队再 `SW_RESTORE`（requested 阶段） | 还原成功 |

协议层的差别（第 1 轮，`WAYLAND_DEBUG=client`）：未修复时 `set_maximized` 之后**从未发出**
`unset_maximized`，合成器停在 `configure(1920,1043, maximized)`；修复后 restore 立刻发出
`unset_maximized`，合成器最终落到 `configure(640,480)`。

```bash
./run_maxrestore_test.sh            # 无限循环，ESC 停止
./run_maxrestore_test.sh -n 20      # 固定轮数（自动化）
```

判定与 `run_ackconf_test.sh` 类似（FAIL / PASS / SKIP / ERROR / STOPPED）。本测试用普通
640x480 带标题栏窗口，不依赖任务栏状态。验证记录（同上环境）：未修复 FAIL（B、C 卡在
1920x1043）；仅修 ack 乱序 FAIL（同上，证明两个缺陷独立）；两者都修后 PASS（3 轮全部还原，
`set/unset_maximized=9/11`，协议无违规）。
