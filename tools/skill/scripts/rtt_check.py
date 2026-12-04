#!/usr/bin/env python3
"""检查 RTT 日志完整性。报告：
  - rtt_tool.py 写的断线标记(### disconnected)
  - 固件报告的丢行(--lost-regex，默认匹配 "lines lost")
  - 最后一行的主机时间离现在多久(--stale 秒：超过即报错)。汇报"设备还在跑"之前先用它确认采集没断
  - 可选：目标时间戳间隔超限(--ts-regex 取第 1 组为毫秒时间戳，--max-gap 毫秒；
    只检查匹配 --gap-line 的行，例如周期状态行；时间戳变小视为目标重启)

用法: rtt_check.py [log] [--dir D] [--stale 秒] [--lost-regex R] [--ts-regex R --max-gap MS [--gap-line R]]
退出码：0 完整 / 1 有问题
"""
import argparse
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I 不会自动加脚本目录
from mcu_common import log_dir, setup_console  # noqa: E402

setup_console()

ap = argparse.ArgumentParser()
ap.add_argument("log", nargs="?", help="默认 <dir>/run.log")
ap.add_argument("--dir", default=log_dir(), help="采集目录，和 rtt_tool.py 的一样")
ap.add_argument("--lost-regex", default=r"lines lost")
ap.add_argument("--ts-regex", help=r"例: '\[\s*(\d+) motor\]'")
ap.add_argument("--max-gap", type=int)
ap.add_argument("--stale", type=float, help="最后一行超过这么多秒没更新就报错(周期状态行间隔的 2~3 倍)")
ap.add_argument("--gap-line", default="", help="只检查匹配该正则的行的间隔，默认所有带时间戳的行")
a = ap.parse_args()
a.log = a.log or os.path.join(a.dir, "run.log")
if not os.path.exists(a.log):
    sys.exit("error: 没有日志 %s(rtt_tool.py 没启动过？用的是别的 --dir？)" % a.log)

lost = re.compile(a.lost_regex)
ts = re.compile(a.ts_regex) if a.ts_regex else None
gap_line = re.compile(a.gap_line)
problems, n, last, last_host, line = [], 0, None, None, ""
with open(a.log, encoding="utf-8", errors="replace") as f:
    log_lines = f.read().splitlines()
for raw in log_lines:
    line = raw.rstrip("\n")
    n += 1
    m = re.match(r"(\d\d):(\d\d):(\d\d)(?:\.\d+)? ", line)
    if m:
        last_host = m.groups()
    if "### disconnected" in line:
        problems.append("disconnect: " + line)
    if lost.search(line):
        problems.append("lost: " + line)
    if ts and a.max_gap and gap_line.search(line):
        m = ts.search(line)
        if m:
            t = int(m.group(1))
            if last is not None and t >= last and t - last > a.max_gap:
                problems.append("gap %d ms before: %s" % (t - last, line))
            last = t
print("%s: %d lines checked" % (a.log, n))
if last_host:
    now = time.localtime()
    age = (now.tm_hour * 3600 + now.tm_min * 60 + now.tm_sec) - (
        int(last_host[0]) * 3600 + int(last_host[1]) * 60 + int(last_host[2]))
    age %= 86400  # 跨零点
    print("last line at %s:%s:%s (%d s ago)" % (last_host + (age,)))
    if "### stopped" in line:
        print("collector stopped: 采集进程已被停掉，之后的输出没有记录")
    elif a.stale is not None and age > a.stale:
        problems.append("stale: no new line for %d s (采集进程断了或目标停了，不能当作仍在运行)" % age)
if problems:
    print("\n".join(problems))
    sys.exit(1)
print("OK: no disconnects, no lost lines" + (", no gaps" if ts and a.max_gap else ""))
