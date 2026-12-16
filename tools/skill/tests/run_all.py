#!/usr/bin/env python3
"""mcu-debug skill 的离线测试：不需要调试器、目标板，也不需要 arm-none-eabi 工具链，只要 Python 3。
改了 scripts/ 下的脚本之后跑一遍：

  python3 run_all.py            # 全部(约 40 秒)
  python3 run_all.py -k elf     # 只跑名字里带 elf 的
  python3 run_all.py -v         # 每项都列出来

测什么：
  test_static   能编译、没有未定义的名字、只用标准库
  test_args     参数写法、batch 拆步骤、文档里的每条 $G 命令都能被解析
  test_elf      ELF 解析：烧录数据(和 objcopy 一致，Keil 按装载区域)、符号、源码行(DWARF 2/4/5)、拒绝错误的文件、
                优先用 hex、hex 读写
  test_net      网络方式(假调试器)：哪些命令停核、IDE 占着时拦截、旧固件退回、vFlash 烧录 + CRC 校验、ping
  test_usb      USB 方式(假 OpenOCD)：regs/halt/resume、交给 OpenOCD 的是检查过的 hex、usb-server --stop
  test_rtt      RTT/串口采集：收发、十六进制、断线重连、停止、拒绝重复启动、残留控制文件
  test_serial   串口：POSIX 用伪终端实测；Windows 的代码用模拟的 kernel32 和注册表跑一遍
  test_mdns     mDNS 查询包的构造和应答解析、找局域网里的调试器(discover)
  test_flm      FLM 算法：解析和组装(和管理后台的 JS 逐字节对比，要 node)、.pdsc 选型号、pack 来源(含按范围下载)、
                查找、flm add 上传绑定(假调试器)

另外：设环境变量 MCU_DEBUG_SAMPLES=<目录>[<路径分隔符><目录>...] 时，test_elf 会把这些目录里的
.elf/.axf/.out 和同名、同一次编译生成的 .hex 逐字节对比(用你自己工程的真实固件验证 ELF 解析)。
重新生成 fixtures/ 下的样本：fixtures/make_fixtures.py(要 arm-none-eabi 工具链)。
"""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)  # python -I 不会自动加脚本目录


def main():
    argv = [sys.argv[0], "discover", "-s", HERE, "-p", "test_*.py"] + sys.argv[1:]
    if "-v" not in argv:
        argv.append("-v")
    unittest.main(module=None, argv=argv)


if __name__ == "__main__":
    main()
