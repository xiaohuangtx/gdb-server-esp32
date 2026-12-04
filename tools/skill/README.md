# mcu-debug：MCU 调试 skill

给 AI Agent 用的 skill：通过网络 / USB 调试器调试 ARM Cortex-M 目标板，包括查看状态、带安全检查的烧录、读写内存和寄存器、monitor 命令（不踢掉 IDE 的调试会话）、故障分析、RTT / 串口日志采集和发命令。说明见 [SKILL.md](SKILL.md)。

- **网络（推荐）**：直接用 GDB 远程协议连调试器的 3333 端口，RTT（19021）、串口（19022）也是 TCP，不登录管理后台。**只需要 Python 3**（标准库），不需要 gdb、OpenOCD 或 arm-none-eabi 工具链：ELF 的烧录数据、符号、源码行都由脚本自己解析，系统解析不了 `.local` 时脚本自己查 mDNS。
- **USB**：调试器的 USB 口是 CMSIS-DAP，由 OpenOCD 驱动（`gdbs.py usb-server`）；目标串口用 USB 虚拟串口。

Windows、Linux、macOS 通用。

安装：把 `tools/skill` 目录复制或链接到所用 Agent 读取 skill 的目录下，目录名用 `mcu-debug`，例如：

```sh
ln -s "$(pwd)/tools/skill" <Agent 的 skill 目录>/mcu-debug                 # macOS / Linux
mklink /J "<Agent 的 skill 目录>\mcu-debug" "%CD%\tools\skill"             # Windows(cmd)
```

使用时告诉 Agent 调试器地址（如 `gdb-a1b2c3.local` 或 IP），或者说明调试器是用 USB 接的、芯片是什么型号。调试器设了管理密码时，在管理后台「设置 → 访问控制」把电脑加入白名单，就不需要把密码告诉 Agent。脚本也可以直接用（Windows 上把 `python3` 换成 `py -3`）：

```sh
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local status
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local flash build/app.hex
python3 tools/skill/scripts/rtt_tool.py --host gdb-a1b2c3.local          # RTT 日志，另开一个终端：
python3 tools/skill/scripts/rtt_cmd.py "status" -w "status" -t 5

# USB
python3 tools/skill/scripts/gdbs.py --usb usb-server --target target/stm32f0x.cfg
python3 tools/skill/scripts/gdbs.py --usb status

python3 tools/skill/scripts/gdbs.py -h
```

只有回溯调用栈、按类型打印变量时才要 `arm-none-eabi-gdb`（`gdbs.py gdb` 子命令）。
