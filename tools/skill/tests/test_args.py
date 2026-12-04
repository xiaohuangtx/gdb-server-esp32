"""参数：通用参数写在子命令前后都行、batch 拆步骤、文档里的每条命令都能被解析"""
import contextlib
import glob
import io
import os
import re
import shlex
import tempfile
import unittest

from support import SCRIPTS, gdbs, run, script_env

SKILL = os.path.dirname(SCRIPTS)


def parse(argv):
    """-> argparse 结果；解析失败返回 None"""
    with contextlib.redirect_stderr(io.StringIO()):
        try:
            return gdbs.build_parser().parse_args(argv)
        except SystemExit:
            return None


class GlobalOptions(unittest.TestCase):
    def test_positions(self):
        cases = [
            (["image", "x.hex"], (None, False, False)),
            (["--takeover", "flash", "x.hex"], (None, False, True)),
            (["flash", "x.hex", "--takeover"], (None, False, True)),
            (["--host", "h1", "status"], ("h1", False, False)),
            (["read", "--host", "h2", "0x0", "--usb"], ("h2", True, False)),
            (["--host", "h1", "read", "0x0", "--host", "h3"], ("h3", False, False)),
        ]
        for argv, want in cases:
            with self.subTest(argv):
                a = parse(argv)
                self.assertEqual((a.host, a.usb, a.takeover), want)


class Batch(unittest.TestCase):
    def steps(self, *argv):
        ap = gdbs.build_parser()
        with contextlib.redirect_stderr(io.StringIO()):
            return [(name, args) for name, _, args in gdbs.parse_batch(ap, ap.parse_args(["batch"] + list(argv)))]

    def test_split(self):
        got = self.steps("reset", "--halt", "+", "regs", "--elf", "a.elf", "+", "read", "0x20000000", "-n", "16")
        self.assertEqual(got, [("reset", ["reset", "--halt"]), ("regs", ["regs", "--elf", "a.elf"]),
                               ("read", ["read", "0x20000000", "-n", "16"])])

    def test_denied_steps(self):
        for step in ("ping", "image", "send", "gdb", "logs", "batch"):
            with self.subTest(step), self.assertRaises(SystemExit):
                self.steps("regs", "+", step, "x")

    def test_watch_choice(self):
        """全部是只读步骤才用监视连接"""
        ap = gdbs.build_parser()

        def watch(*argv):
            a = ap.parse_args(["batch"] + list(argv))
            return all(gdbs.watch_step(s, sa) for s, sa, _ in gdbs.parse_batch(ap, a))
        self.assertTrue(watch("read", "0x0", "+", "verify", "x.hex", "+", "monitor", "info", "rtt"))
        self.assertFalse(watch("read", "0x0", "+", "regs"))
        self.assertFalse(watch("monitor", "info", "fault"))


class Docs(unittest.TestCase):
    def docs(self):
        return [os.path.join(SKILL, "SKILL.md")] + sorted(glob.glob(os.path.join(SKILL, "references", "*.md")))

    def test_gdbs_examples_parse(self):
        """文档里每条 `$G ...` 都是能用的命令(说明文字里的 $G 跳过)"""
        n = 0
        for path in self.docs():
            with open(path, encoding="utf-8") as f:
                lines = f.readlines()
            for i, line in enumerate(lines, 1):
                for m in re.finditer(r"\$G ([^`#|\n]*)", line):
                    cmd = re.sub(r"\s*\[[^\]]*\]", "", m.group(1)).strip()   # [可选参数] 记号
                    cmd = cmd.replace("<调试器>", "h")
                    try:
                        argv = shlex.split(cmd)
                    except ValueError:
                        continue
                    if not argv or argv[0] not in gdbs.build_parser()._subparsers._group_actions[0].choices:
                        continue  # 说明文字，例如 "$G = ..."、"用 $G read 确认"
                    if argv[0] == "batch" and "步骤" in cmd:
                        continue
                    n += 1
                    a = parse(argv)
                    if a is None and len(argv) == 1:
                        continue  # 正文里提到命令名，例如 "用 `$G read` 确认"
                    with self.subTest("%s:%d" % (os.path.basename(path), i), cmd=cmd):
                        self.assertIsNotNone(a, "解析不了")
                        if a.cmd == "batch":
                            with contextlib.redirect_stderr(io.StringIO()):
                                gdbs.parse_batch(gdbs.build_parser(), a)
        self.assertGreater(n, 40)

    def test_rtt_examples_parse(self):
        """文档里的 rtt_cmd.py / rtt_check.py 示例：参数都认识(空目录下运行，只看是不是参数错误，退出码 2)"""
        with tempfile.TemporaryDirectory() as d:
            for path in self.docs():
                with open(path, encoding="utf-8") as f:
                    text = f.read()
                for m in re.finditer(r"PY \$S/(rtt_cmd|rtt_check)\.py([^`#\n]*)", text):
                    args = shlex.split(re.sub(r"<[^>]*>", "x", m.group(2)))
                    extra = ["-t", "0"] if m.group(1) == "rtt_cmd" else []  # 放最后：盖掉示例里的 -t 90
                    with self.subTest(m.group(0)):
                        rc, out = run(m.group(1) + ".py", "--dir", d, *(args + extra), env=script_env())
                        self.assertNotEqual(rc, 2, out)


if __name__ == "__main__":
    unittest.main()
