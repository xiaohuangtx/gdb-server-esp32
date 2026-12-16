# mcu-debug：MCU 调试 skill

给 AI Agent 用的 skill：通过网络 / USB 调试器调试 ARM Cortex-M 目标板，包括查看状态、带安全检查的烧录、读写内存和寄存器、monitor 命令（不踢掉 IDE 的调试会话）、故障分析、RTT / 串口日志采集和发命令。说明见 [SKILL.md](SKILL.md)。

- **网络（推荐）**：直接用 GDB 远程协议连调试器的 3333 端口，RTT（19021）、串口（19022）也是 TCP，不登录管理后台。**只需要 Python 3**（标准库），不需要 gdb、OpenOCD 或 arm-none-eabi 工具链：ELF 的烧录数据、符号、源码行都由脚本自己解析，系统解析不了 `.local` 时脚本自己查 mDNS。
- **USB**：调试器的 USB 口是 CMSIS-DAP，由 OpenOCD 驱动（`gdbs.py usb-server`）；目标串口用 USB 虚拟串口。

Windows、Linux、macOS 通用。

安装：将本目录复制或链接为 `mcu-debug`。也可以从 Releases 下载 `mcu-debug-skill.zip`（不含测试），解压到 `~/.claude/skills/` 或 `~/.codex/skills/`。从仓库安装时常用 CLI 的命令如下：

```sh
# Codex CLI（macOS / Linux）
mkdir -p ~/.codex/skills
ln -sfn "$(pwd)/tools/skill" ~/.codex/skills/mcu-debug

# Claude Code（macOS / Linux）
mkdir -p ~/.claude/skills
ln -sfn "$(pwd)/tools/skill" ~/.claude/skills/mcu-debug

# Windows cmd：将路径替换为对应的 skill 目录
mklink /J "%USERPROFILE%\.codex\skills\mcu-debug" "%CD%\tools\skill"
mklink /J "%USERPROFILE%\.claude\skills\mcu-debug" "%CD%\tools\skill"
```

安装后重启对应 CLI，或重新打开会话使 skill 生效。

使用时告诉 Agent 调试器地址（如 `gdb-a1b2c3.local` 或 IP），或者说明调试器是用 USB 接的、芯片是什么型号；不记得地址时 Agent 会用 `gdbs.py discover` 在局域网里找。调试器设了管理密码时，在管理后台「设置 → 访问控制」把电脑加入白名单，就不需要把密码告诉 Agent。脚本也可以直接用（Windows 上把 `python3` 换成 `py -3`）：

```sh
python3 tools/skill/scripts/gdbs.py discover                             # 局域网里的调试器
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local status
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local flash build/app.hex
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local flm find STM32F407VG    # 没有 Flash 驱动时找 FLM 算法
python3 tools/skill/scripts/rtt_tool.py --host gdb-a1b2c3.local          # RTT 日志，另开一个终端：
python3 tools/skill/scripts/rtt_cmd.py "status" -w "status" -t 5

# USB
python3 tools/skill/scripts/gdbs.py --usb usb-server --target target/stm32f0x.cfg
python3 tools/skill/scripts/gdbs.py --usb status

python3 tools/skill/scripts/gdbs.py -h
```

只有回溯调用栈、按类型打印变量时才要 `arm-none-eabi-gdb`（`gdbs.py gdb` 子命令）。

## 测试

改了 `scripts/` 下的脚本之后跑一遍离线测试（不需要调试器、目标板和 arm-none-eabi 工具链，约 40 秒）：

```sh
python3 tools/skill/tests/run_all.py            # 全部
python3 tools/skill/tests/run_all.py -k elf     # 只跑名字里带 elf 的
```

测试用假的调试器、OpenOCD、RTT 端口和伪终端检查：ELF 解析（和工具链的结果逐字节对比）、哪些命令会停核、IDE 占着时的拦截、烧录检查、RTT/串口采集、串口（Windows 分支用模拟的系统接口）、mDNS（解析和找调试器）、FLM 算法（解析和组装的记录和管理后台的 JS 逐字节对比，装了 node 时直接跑它）。每个测试文件开头写着它测什么。

用自己工程的真实固件验证 ELF 解析：`MCU_DEBUG_SAMPLES=<工程目录> python3 tools/skill/tests/run_all.py -k Samples`，会把目录里的 .elf/.axf/.out 和同一次编译生成的 .hex 逐字节对比（多个目录用 `:` 分隔，Windows 用 `;`）。

测试替代不了上板验证：它们只能证明脚本对调试器协议的理解和对文件的处理是对的。
