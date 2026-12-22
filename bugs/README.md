# bugs/ — Bug 复现示例

存放用于复现特定 bug 的示例程序。每个子目录以 bug 编号命名，包含最小的复现代码、必要的
辅助脚本，以及 README 中的缺陷分析、复现步骤和判定方法。

与其它示例目录的区别：这里的程序不是为了演示 API 用法，而是把触发某个缺陷所需的精确条件
（时序、窗口状态、协议序列）确定性地造出来，因此通常附带自动化的运行/判定脚本，可用作
回归测试。

| Bug | 说明 |
|-----|------|
| [387431](https://pms.uniontech.com/bug-view-387431.html) | Wine Wayland 驱动两处缺陷（阿里云盘播放器反复最大化/还原后界面消失）：① `xdg_surface ack_configure` 乱序——新建 toplevel 时初始 configure 滞留，之后被再次 ack，合成器报 `invalid_serial` 终止进程（`ackconf`）；② 在途最大化没有被取消——合成器的最大化 configure 在途时应用还原窗口，还原请求丢失，窗口被过期的 configure 翻回最大化（`maxrestore`） |
