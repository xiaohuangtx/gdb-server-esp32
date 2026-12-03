#!/usr/bin/env python3
"""发一行命令给目标(经 rtt_tool.py 的 FIFO)，等日志里出现指定内容，打印命令发出之后的新日志。

用法: rtt_cmd.py <log> <fifo> "<line>" [-w REGEX] [-t 秒] [-q 秒] [-x 排除REGEX]
  line 为空字符串时只等待不发送；以 "hex:" 开头按十六进制发送(例如 "hex:05 10")。
  -w  等待的正则(在命令之后的新日志里找)；不给则等 -t 秒
  -t  超时秒数(默认 10)，超时打印 "!!! TIMEOUT" 和最后一行日志距今多久。单次不超过 ~100 s(很多运行环境的前台命令有时限)，
      更长的过程分段等：rtt_cmd.py <log> <fifo> "" -w ... -t 100
  -q  匹配后再多收集的秒数(默认 0.5)
  -x  不打印匹配该正则的行(如周期状态行)，可多次给
"""
import argparse
import re
import time

ap = argparse.ArgumentParser()
ap.add_argument("log")
ap.add_argument("fifo")
ap.add_argument("line")
ap.add_argument("-w", "--wait")
ap.add_argument("-t", "--timeout", type=float, default=10)
ap.add_argument("-q", "--quiet", type=float, default=0.5)
ap.add_argument("-x", "--exclude", action="append", default=[])
a = ap.parse_args()


def read():
    try:
        return open(a.log, encoding="utf-8", errors="replace").read()
    except FileNotFoundError:  # 采集进程刚启动、日志还没建出来
        return ""


start = len(read())
if a.line:
    with open(a.fifo, "w") as f:
        f.write(a.line + "\n")
deadline = time.time() + a.timeout
hit = False
while time.time() < deadline:
    if a.wait and re.search(a.wait, read()[start:]):
        hit = True
        break
    time.sleep(0.2)
if hit:
    time.sleep(a.quiet)
ex = [re.compile(x) for x in a.exclude]
for l in read()[start:].splitlines():
    if not any(x.search(l) for x in ex):
        print(l)
if a.wait and not hit:
    print("!!! TIMEOUT waiting for /%s/" % a.wait)
    lines = read().splitlines()
    m = re.match(r"(\d\d):(\d\d):(\d\d) ", lines[-1]) if lines else None
    if m:
        t = time.localtime()
        age = (t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec - int(m.group(1)) * 3600
               - int(m.group(2)) * 60 - int(m.group(3))) % 86400
        print("!!! last log line %d s ago%s" % (age, "  -> 采集断了或目标停了/复位了，先查后台任务和目标" if age > 10 else ""))
