#!/usr/bin/env python3
"""check_ack_order.py — 检查 WAYLAND_DEBUG 输出里 xdg_surface 的 ack_configure 是否合法。

规则（xdg-shell 规范 / wlroots configure_list 语义，treeland 即按此实现）：
  - configure(S)：S 进入该 xdg_surface 的"已发送未确认"列表
  - ack_configure(S)：S 必须在列表中；命中则消费 S 及所有更早的
  - 违规：ack 的 S 不在列表中（已被消费 / 从未发送）→ 合成器报 invalid_serial

另统计"越过的 configure"：ack 了更新的 serial 而更早的仍未确认。协议允许这样做，
但它正是把旧 configure 滞留在驱动里的危险路径——测试要复现问题就必须走到这一步，
所以把它作为"覆盖度"指标输出，用来区分"真通过"和"根本没触发到"。

用法: check_ack_order.py <WAYLAND_DEBUG 日志>
退出码: 0=通过  1=发现违规  2=日志里没有 wayland 协议输出
"""
import re
import sys

RE_CONF = re.compile(r'\bxdg_surface#(\d+)\.configure\((\d+)\)')
RE_ACK = re.compile(r'->\s*xdg_surface#(\d+)\.ack_configure\((\d+)\)')
RE_ERR = re.compile(r'wl_display#\d+\.error\((.*)\)')


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    outstanding = {}   # xdg_surface id -> [serial, ...]（旧→新）
    last_acked = {}    # xdg_surface id -> serial
    violations = []
    skipped = 0        # ack 新 serial 时被一并消费的更早 serial 个数
    n_conf = n_ack = 0
    errors = []

    with open(sys.argv[1], 'r', errors='replace') as f:
        for lineno, line in enumerate(f, 1):
            m = RE_CONF.search(line)
            if m:
                obj, serial = m.group(1), int(m.group(2))
                outstanding.setdefault(obj, []).append(serial)
                n_conf += 1
                continue
            m = RE_ACK.search(line)
            if m:
                obj, serial = m.group(1), int(m.group(2))
                n_ack += 1
                lst = outstanding.setdefault(obj, [])
                if serial in lst:
                    idx = lst.index(serial)
                    skipped += idx            # 更早仍未确认的被一并消费
                    del lst[:idx + 1]
                else:
                    violations.append((lineno, obj, serial, last_acked.get(obj), list(lst)))
                last_acked[obj] = serial
                continue
            m = RE_ERR.search(line)
            if m:
                errors.append((lineno, m.group(1).strip()))

    if n_conf == 0 and n_ack == 0:
        print('CHECK: 没有 wayland 协议输出 — 测试没有跑在 winewayland.drv 上（SKIP）')
        return 2

    print(f'CHECK: configure={n_conf} ack_configure={n_ack} '
          f'越过的configure={skipped} 违规ack={len(violations)} 合成器error={len(errors)}')
    for obj, lst in outstanding.items():
        if lst:
            print(f'CHECK:   xdg_surface#{obj} 结束时仍未确认: {lst}')
    for lineno, obj, serial, last, lst in violations:
        print(f'CHECK: *** 违规 行{lineno}: ack_configure({serial}) on xdg_surface#{obj} '
              f'不在未确认列表 {lst}（上次 ack={last}）→ invalid_serial')
    for lineno, msg in errors:
        print(f'CHECK: *** 合成器错误 行{lineno}: {msg}')

    if skipped == 0 and not violations:
        print('CHECK: 注意: 没有出现"越过旧 configure"的情况，没有触发到目标路径。'
              '常见原因: 任务栏隐藏导致窗口被判为 FULLSCREEN 且 treeland 合并了 configure；'
              '让任务栏保持显示，或隔几秒（冷启动）再跑一次')
    return 1 if violations else 0


if __name__ == '__main__':
    sys.exit(main())
