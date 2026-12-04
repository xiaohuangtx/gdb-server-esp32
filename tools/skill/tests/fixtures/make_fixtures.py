#!/usr/bin/env python3
"""重新生成 ELF 测试样本和标准答案(要 arm-none-eabi 工具链；平时跑测试不需要)。

  python3 make_fixtures.py

对 src/ 下的源码按 DWARF 2/4/5、-O0/-O2 编译出 d<版本>_<优化>.elf，再用工具链生成标准答案放进 expected/：
  <名字>.hex    arm-none-eabi-objcopy -O ihex 的输出(按节取的烧录数据，GCC 工程自己的 hex 也是这样来的)
  <名字>.json   全局符号(nm -S)和代码区每个偶数地址的源码行(addr2line)
另外把 flm/algo.c 编成 flm/test.FLM(自己写的测试算法，不真的烧录)，给 test_flm.py 用。
test_elf.py 拿 mcu_common.Elf 的结果和这些答案逐项对比。
"""
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CC = "arm-none-eabi-gcc"
BUILDS = [(2, "O0"), (4, "O2"), (5, "O0"), (5, "O2")]


def run(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, cwd=HERE).stdout.decode("utf-8", "replace")


def main():
    if not shutil.which(CC):
        sys.exit("要 arm-none-eabi 工具链")
    os.makedirs(os.path.join(HERE, "expected"), exist_ok=True)
    for version, opt in BUILDS:
        name = "d%d_%s" % (version, opt)
        elf = name + ".elf"
        # 路径换成 /project，样本里不带本机目录
        run(CC, "-g", "-gdwarf-%d" % version, "-" + opt, "-mcpu=cortex-m4", "-mthumb", "-nostdlib",
            "-Isrc", "-ffile-prefix-map=%s=/project" % HERE, "-T", "src/link.ld",
            "src/a.c", "src/sub/b.c", "-o", elf)
        run("arm-none-eabi-objcopy", "-O", "ihex", elf, os.path.join("expected", name + ".hex"))
        symbols = {}
        for line in run("arm-none-eabi-nm", "-S", elf).splitlines():
            p = line.split()
            if len(p) == 4 and p[2] in "BDRT":
                value = int(p[0], 16)
                symbols[p[3]] = [value & ~1 if p[2] == "T" and value & 1 else value, int(p[1], 16)]
        text = [l.split() for l in run("arm-none-eabi-readelf", "-S", "-W", elf).splitlines() if " .text " in l][0]
        addr, size = int(text[text.index(".text") + 2], 16), int(text[text.index(".text") + 4], 16)
        addrs = list(range(addr, addr + size, 2))
        out = run("arm-none-eabi-addr2line", "-e", elf, *["0x%x" % a for a in addrs]).splitlines()
        lines = {"0x%x" % a: l.split(" (discriminator")[0] for a, l in zip(addrs, out)}
        with open(os.path.join(HERE, "expected", name + ".json"), "w") as f:
            json.dump({"symbols": symbols, "lines": lines}, f, indent=0, sort_keys=True)
        print("%s: %d 符号, %d 个地址" % (elf, len(symbols), len(lines)))
    # 测试用的 FLM 烧录算法(test_flm.py)：和 Keil 的 FLM 一样，PrgCode/PrgData 从 0 链接，设备描述在 DevDscr
    run(CC, "-Os", "-mcpu=cortex-m0", "-mthumb", "-nostdlib", "-Wl,--no-warn-rwx-segments",
        "-T", "flm/flm.ld", "flm/algo.c", "-o", "flm/test.FLM")
    print("flm/test.FLM")


if __name__ == "__main__":
    main()
