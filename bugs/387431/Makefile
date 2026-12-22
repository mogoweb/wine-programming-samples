# ==========================================
# Bug 387431 复现程序 (Win32 + Wine Wayland)
#   ackconf.exe    xdg_surface ack_configure 乱序导致进程被合成器终止
#   maxrestore.exe 在途最大化没有被取消, 还原请求丢失 (窗口卡在最大化)
# ==========================================

# 编译器设置
# 默认使用 Linux 下的 MinGW-w64 交叉编译器（64 位）
# 如果你在 MSYS2/MinGW 环境下原生编译，可以执行 `make CC=gcc`
# 32 位容器可用 `make CC=i686-w64-mingw32-gcc`
CC = x86_64-w64-mingw32-gcc

# 编译选项
# -Wall -Wextra: 开启常见警告
# -O2: 基础优化
CFLAGS = -Wall -Wextra -O2

# 链接选项
# -mwindows: 链接基础的 Windows GUI 库 (User32, Gdi32 等)
# -mconsole: 强制打开控制台，以便我们在终端能看到 printf 输出
LDFLAGS = -mwindows -mconsole

# 最终生成的目标文件
TARGETS = ackconf.exe maxrestore.exe minrestore.exe

# 默认目标
.PHONY: all
all: $(TARGETS)

ackconf.exe: ackconf.c
	@echo "  $(CC)      $@"
	@$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

maxrestore.exe: maxrestore.c
	@echo "  $(CC)      $@"
	@$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

minrestore.exe: minrestore.c
	@echo "  $(CC)      $@"
	@$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

# 清理生成的文件
.PHONY: clean
clean:
	@echo "  CLEAN   $(TARGETS)"
	@rm -f $(TARGETS)
	@rm -rf out-* prefix

# 提供使用帮助说明
.PHONY: help
help:
	@echo "可用命令:"
	@echo "  make          - 编译 ackconf.exe maxrestore.exe minrestore.exe"
	@echo "  make clean    - 清理生成的文件"
	@echo "  make CC=gcc   - (可选) 在 Windows/MSYS2 环境下使用原生 gcc 编译"
	@echo ""
	@echo "运行 (必须在 treeland 会话中，走 Wine Wayland 驱动):"
	@echo "  ./run_ackconf_test.sh            # 无限循环复现 + 判定，点击测试窗口后按 ESC 停止"
	@echo "  ./run_ackconf_test.sh -n 20      # 固定轮数 (自动化)"
	@echo "  wine ackconf.exe                 # 直接运行，仅看 ACKCONF 输出"
	@echo ""
	@echo "在途最大化取消 (bug 387431 的另一半, 独立于 ackconf):"
	@echo "  ./run_maxrestore_test.sh         # 无限循环: SW_MAXIMIZE 后立刻 SW_RESTORE, ESC 停止"
	@echo "  ./run_maxrestore_test.sh -n 20   # 固定轮数 (自动化)"
	@echo "  wine maxrestore.exe               # 直接运行，仅看 MAXRESTORE 输出"
	@echo ""
	@echo "最小化处理 (90ac943): 占位位置/状态优先级/占位内容"
	@echo "  ./run_minimize_test.sh           # 无限循环: 最小化/还原各阶段, ESC 停止"
	@echo "  ./run_minimize_test.sh -n 20     # 固定轮数 (自动化)"
	@echo "  wine minrestore.exe              # 直接运行，仅看 MINRESTORE 输出"
