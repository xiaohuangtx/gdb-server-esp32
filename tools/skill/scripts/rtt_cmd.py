#!/usr/bin/env python3
"""给后台 rtt_tool.py 发一行命令，等日志里出现指定内容，打印命令发出之后的新日志；也用来停止 / 查看采集。

用法: rtt_cmd.py ["<line>"] [-w REGEX] [-t 秒] [-q 秒] [-x 排除REGEX] [--uart] [--dir D]
      rtt_cmd.py --stop [--uart | --all] [--dir D]
      rtt_cmd.py --status [--dir D]
  line     发给目标的一行(自动加换行)；"hex:" 开头按十六进制发送(例如 "hex:05 10")；不给或空字符串只等待不发送
  --uart   发给串口那一路(rtt_tool.py --uart / --serial)，默认 RTT
  -w  等待的正则(在命令之后的新日志里找)，成功和失败都要能匹配；不给则等 -t 秒
  -t  超时秒数(默认 10)，超时打印 "!!! TIMEOUT"、最后一行日志距今多久，退出码 1。单次不超过 ~100 s
      (很多运行环境的前台命令有时限)，更长的过程分段等：rtt_cmd.py -w ... -t 100
  -q  匹配后再多收集的秒数(默认 0.5)
  -x  不打印匹配该正则的行(如周期状态行)，可多次给
  --stop    停止采集(日志末尾写 ### stopped)；--all 停掉这个目录里所有的
  --status  列出这个目录里在运行的采集
  --dir     采集目录，和 rtt_tool.py 的一样(默认 $GDBS_LOG_DIR 或 <系统临时目录>/mcu-debug)
"""
import argparse
import glob
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I 不会自动加脚本目录
from mcu_common import ctl_request, log_dir, setup_console  # noqa: E402

setup_console()
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("line", nargs="?", default="")
ap.add_argument("-w", "--wait")
ap.add_argument("-t", "--timeout", type=float, default=10)
ap.add_argument("-q", "--quiet", type=float, default=0.5)
ap.add_argument("-x", "--exclude", action="append", default=[])
ap.add_argument("--uart", action="store_true")
ap.add_argument("--dir", default=log_dir())
ap.add_argument("--log", help="日志文件，默认取正在运行的 rtt_tool.py 的，否则 <dir>/run.log")
ap.add_argument("--stop", action="store_true")
ap.add_argument("--all", action="store_true")
ap.add_argument("--status", action="store_true")
a = ap.parse_args()
ctl = os.path.join(a.dir, ("uart" if a.uart else "rtt") + ".ctl")
NOT_RUNNING = "后台 rtt_tool.py%s 没在运行(%s)：先在后台启动它" % (" --uart/--serial" if a.uart else "", a.dir)


def request(path, req):
    try:
        return ctl_request(path, req)
    except FileNotFoundError:
        sys.exit("error: " + NOT_RUNNING)
    except ConnectionRefusedError:  # 控制文件是上次没正常退出留下的
        sys.exit("error: " + NOT_RUNNING + "(上次没有正常退出)")
    except (OSError, ValueError) as e:
        sys.exit("error: rtt_tool.py 没有正常应答(%s)：rtt_cmd.py --status 看一下" % (e or type(e).__name__))


if a.status or a.stop:
    paths = sorted(glob.glob(os.path.join(a.dir, "*.ctl"))) if (a.status or a.all) else [ctl]
    for path in paths:
        name = os.path.basename(path)[:-4]
        try:
            r = ctl_request(path, {"op": "stop" if a.stop else "ping"})
        except FileNotFoundError:
            print("%-5s 没在运行" % name)
            continue
        except ConnectionRefusedError:
            print("%-5s 没在运行(上次没正常退出，清掉控制文件)" % name)
            try:
                os.remove(path)
            except OSError:
                pass
            continue
        except (OSError, ValueError) as e:
            print("%-5s 没有正常应答(%s)" % (name, e or type(e).__name__))
            continue
        if a.stop:
            print("%-5s 已停止(pid %s)" % (name, r.get("pid", "?")))
        else:
            print("%-5s pid %s  %s  %s  日志 %s" % (name, r["pid"], r.get("source") or "-",
                                                   "已连接" if r.get("connected") else "等待连接/重连中", r["log"]))
    if not paths:
        print("没有在运行的采集(%s)" % a.dir)
    sys.exit(0)


class Tail:
    """只读命令发出之后新增的部分：日志采了几个小时、几十 MB 也不会越轮询越慢"""

    def __init__(self, path):
        self.path = path
        try:
            self.pos = os.path.getsize(path)
        except OSError:  # 采集进程刚启动、日志还没建出来
            self.pos = 0
        self.data = b""

    def poll(self):
        try:
            with open(self.path, "rb") as f:
                if os.fstat(f.fileno()).st_size < self.pos:  # 日志被清空或重建了：从头读
                    self.pos = 0
                f.seek(self.pos)
                new = f.read()
        except OSError:
            new = b""
        self.pos += len(new)
        self.data += new
        return self.data.decode("utf-8", "replace")

    def last_line(self):
        try:
            with open(self.path, "rb") as f:
                f.seek(max(0, os.fstat(f.fileno()).st_size - 4096))
                lines = f.read().decode("utf-8", "replace").splitlines()
        except OSError:
            return ""
        return lines[-1] if lines else ""


if a.line:
    log_path = a.log or request(ctl, {"op": "ping"})["log"]
else:
    log_path = a.log
    if not log_path:
        try:
            log_path = ctl_request(ctl, {"op": "ping"})["log"]
        except (OSError, ValueError, KeyError):
            log_path = os.path.join(a.dir, "run.log")
tail = Tail(log_path)
if a.line:
    r = request(ctl, {"op": "send", "line": a.line})
    if not r.get("ok"):
        sys.exit("error: %s" % r.get("error"))
# rtt_tool.py 给发出的命令记的 "### sent 'status\n'" 不算目标的应答：-w 不在这种行里找(照样打印)
SENT = re.compile(r"\d\d:\d\d:\d\d\.\d+ (?:\S+ )?### sent ")


def replies(text):
    return "\n".join(l for l in text.splitlines() if not SENT.match(l))


deadline = time.time() + a.timeout
hit = False
while time.time() < deadline:
    if a.wait and re.search(a.wait, replies(tail.poll())):
        hit = True
        break
    time.sleep(0.2)
if hit:
    time.sleep(a.quiet)
ex = [re.compile(x) for x in a.exclude]
for l in tail.poll().splitlines():
    if not any(x.search(l) for x in ex):
        print(l)
if a.wait and not hit:
    print("!!! TIMEOUT waiting for /%s/" % a.wait)
    m = re.match(r"(\d\d):(\d\d):(\d\d)(?:\.\d+)? ", tail.last_line())
    if m:
        t = time.localtime()
        age = (t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec - int(m.group(1)) * 3600
               - int(m.group(2)) * 60 - int(m.group(3))) % 86400
        print("!!! last log line %d s ago%s" % (age, "  -> 采集断了或目标停了/复位了，先 rtt_cmd.py --status 再查目标"
                                                if age > 10 else ""))
    sys.exit(1)
