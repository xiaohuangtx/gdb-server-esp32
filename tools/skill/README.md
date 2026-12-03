# mcu-debug：MCU 调试 skill

给 AI Agent 用的 skill：通过网络 / USB 调试器调试 ARM Cortex-M 目标板，包括查看状态、带安全检查的烧录、读写内存、GDB 批处理（不踢掉 IDE 的调试会话）、故障分析、RTT / 串口日志采集和发命令。说明见 [SKILL.md](SKILL.md)。

- **网络**：直接用 GDB 远程协议连调试器的 3333 端口，RTT（19021）、串口（19022）也是 TCP，不登录管理后台
- **USB**：调试器的 USB 口是 CMSIS-DAP，由 OpenOCD 驱动（`gdbs.py usb-server`）；目标串口用 USB 虚拟串口

安装：把 `tools/skill` 目录复制或链接到所用 Agent 读取 skill 的目录下，目录名用 `mcu-debug`，例如：

```sh
ln -s "$(pwd)/tools/skill" <Agent 的 skill 目录>/mcu-debug
```

使用时告诉 Agent 调试器地址（如 `gdb-a1b2c3.local` 或 IP），或者说明调试器是用 USB 接的、芯片是什么型号。调试器设了管理密码时，在管理后台「设置 → 访问控制」把电脑加入白名单，就不需要把密码告诉 Agent。脚本也可以直接用：

```sh
export GDBS_HOST=gdb-a1b2c3.local
python3 tools/skill/scripts/gdbs.py status
python3 tools/skill/scripts/gdbs.py flash build/app.hex

# USB
GDBS_OCD_TARGET=target/stm32f0x.cfg python3 tools/skill/scripts/gdbs.py usb-server &
GDBS_USB=1 python3 tools/skill/scripts/gdbs.py status

python3 tools/skill/scripts/gdbs.py -h
```

网络方式只依赖 Python 3 标准库；USB 方式需要 OpenOCD；烧 elf、按符号读写、GDB 批处理需要 `arm-none-eabi-*` 工具链。
