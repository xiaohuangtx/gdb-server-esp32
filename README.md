# gdb-server-esp32

把 ESP32 变成一个通过 SWD 连接目标芯片的 Cortex-M 调试器：一块低成本开发板，同时提供无线调试、USB 探针、RTT 和目标串口。

- **无线即用**：Wi-Fi 上直接提供 GDB、SEGGER RTT、目标串口和 CMSIS-DAP（elaphureLink）。GDB/RTT 路径不依赖 OpenOCD。
- **一线多用**：ESP32-S2 / S3 / S31 的原生 USB 可作为 CMSIS-DAP v2 探针，并同时提供目标 USB 虚拟串口。
- **烧录更省事**：内置 STM32F0 / F1 / F2 / F3 / F4 / F7 / L4 / G0 / G4 / C0 驱动；其他芯片上传 CMSIS-Pack 中的 FLM 算法即可，GDB `load` 默认增量烧录。
- **调试信息完整**：支持断点、观察点、寄存器/内存读写、RTT、串口透传和 HardFault 分析。
- **适合自动化**：附带只依赖 Python 3 的 MCU 调试 skill，可被 AI Agent 或脚本直接调用。
- **IDE 集成**：[VS Code 插件](tools/vscode/README.md)（扫描调试器、调试、烧录、RTT / 串口终端、故障定位）和 [Keil µVision 驱动](tools/keil/README.md)。

完整功能说明、配置细节、已知限制和实测记录见[文档索引](docs/README.md)。

## 后台管理截图

<table>
  <tr>
    <td align="center">
      <strong>概览</strong><br>
      <img src="docs/images/dash/dashboard-1.png" width="420">
    </td>
    <td align="center">
      <strong>Flash 算法</strong><br>
      <img src="docs/images/dash/dashboard-4.png" width="420">
    </td>
  </tr>
  <tr>
    <td align="center">
      <strong>RTT</strong><br>
      <img src="docs/images/dash/dashboard-2.png" width="420">
    </td> 
    <td align="center">
      <strong>串口</strong><br>
      <img src="docs/images/dash/dashboard-6.png" width="420">
    </td>
  </tr>
  <tr>
    <td align="center">
      <strong>烧录</strong><br>
      <img src="docs/images/dash/dashboard-3.png" width="420">
    </td>
    <td align="center">
      <strong>系统</strong><br>
      <img src="docs/images/dash/dashboard-5.png" width="420">
    </td>
  </tr>
</table>

## 快速开始

### 1. 接线

默认以 ESP32-S3 为例：

| ESP32-S3 | 目标板 | 说明 |
|---|---|---|
| GPIO4 | SWCLK | SWD 时钟 |
| GPIO5 | SWDIO | 内部已上拉 |
| GPIO6 | NRST | 可选 |
| GND | GND | **必须共地** |
| GPIO17 | RX | 可选，目标串口接收 |
| GPIO18 | TX | 可选，目标串口发送 |

两边都是 3.3 V 电平时可以直接连接；1.8 V 目标需要电平转换。引脚、SWD 时钟、驱动强度和串口配置都可以在 `menuconfig` 中修改。

其他芯片的默认引脚：

| 芯片 | SWCLK / SWDIO / NRST | 串口 TX / RX | BOOT |
|---|---|---|---|
| ESP32-S3 | 4 / 5 / 6 | 17 / 18 | 0 |
| ESP32 | 4 / 5 / 25 | 26 / 27 | 0 |
| ESP32-S2 / S31 | 4 / 5 / 6 | 3 / 2 | 0 / 61 |
| ESP32-C3 / C6 / C61 | 4 / 5 / 6 | 3 / 2 | 9 |
| ESP32-C5 | 4 / 5 / 6 | 23 / 24 | 28 |

如果遇到偶发校验错误或目标无响应，先把 SWD 时钟降到 500 kHz；使用杜邦线时可把 GPIO 驱动强度调低。

### 2. 编译和烧录

需要 ESP-IDF v6.1 或更高版本。ESP32-S31 在 ESP-IDF v6.1 中仍是 preview target：

```bash
idf.py set-target esp32s3
idf.py menuconfig
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

ESP32-S31：

```bash
idf.py --preview set-target esp32s31
```

默认配置为：S3 / S31 使用 16 MB Flash，其他型号使用 4 MB Flash；支持的芯片会启用 PSRAM。需要修改 Flash、PSRAM 或分区表时，在 `menuconfig` 中调整。

预编译固件见 [Releases](https://github.com/xiaohuangtx/gdb-server-esp32/releases)。4 MB 固件没有 OTA，只能通过串口升级；S3 启用 USB CMSIS-DAP 后，原生 USB 口由 TinyUSB 接管，烧录时请使用开发板的 UART 口，或暂时关闭 USB CMSIS-DAP。

### 3. 连接 Wi-Fi

首次启动会开启 `GDB-XXXXXX` 配网热点。手机或电脑连接后访问：

```text
http://192.168.4.1
```

配置完成后，设备默认通过 mDNS 使用类似下面的地址访问：

```text
gdb-a1b2c3.local
```

没有可用 Wi-Fi 时，设备会自动开启设备热点；连接该热点后仍使用同样的地址或 `192.168.4.1`。长按 BOOT 键可以重新进入配网。

## 常用用法

### GDB 调试和烧录

```bash
arm-none-eabi-gdb build/firmware.elf
(gdb) target extended-remote gdb-a1b2c3.local:3333
(gdb) monitor reset halt
(gdb) load
(gdb) break main
(gdb) continue
```

GDB 连接时会暂停目标；断开或 `detach` 后会清除断点并继续运行。`load` 和管理后台的「烧录」页默认使用增量烧录，重复烧录时跳过未变化的扇区。

只烧录、不进入交互式调试：

```bash
arm-none-eabi-gdb -batch \
  -ex "target extended-remote gdb-a1b2c3.local:3333" \
  -ex "monitor reset halt" -ex load -ex "monitor reset" \
  build/firmware.elf
```

### RTT

```bash
nc gdb-a1b2c3.local 19021
```

默认在 `0x20000000` 起的 64 KB 范围内查找 RTT 控制块。必要时使用：

```text
monitor rtt <起始地址> <长度>
```

也可以在管理后台的「RTT」页面查看和发送数据。

### 目标串口

```bash
nc gdb-a1b2c3.local 19022
```

默认配置为 115200 8N1，可在管理后台修改。不要使用 `telnet`，因为它会插入协议协商字节。启用 USB 虚拟串口后，也可以直接使用电脑上的 `/dev/cu.usbmodemXXXX`、`/dev/ttyACMx` 或 COM 口。

### VS Code

推荐安装 [VS Code 插件](tools/vscode/README.md)（Releases 里的 `gdb-esp32.vsix`）：在状态栏选择调试器，`launch.json` 写成下面这样就能按 F5 调试，地址由插件填写；还可以烧录、在终端里看 RTT 和串口、分析 HardFault 并定位到源码行。

```json
{
  "type": "gdb-esp32",
  "request": "launch",
  "name": "GDB-ESP32",
  "executable": "${workspaceFolder}/build/firmware.elf",
  "runToEntryPoint": "main"
}
```

不装插件时，直接用 Cortex-Debug：

```json
{
  "type": "cortex-debug",
  "request": "launch",
  "name": "ESP32 GDB server",
  "servertype": "external",
  "gdbTarget": "gdb-a1b2c3.local:3333",
  "executable": "build/firmware.elf",
  "overrideLaunchCommands": ["monitor reset halt", "load"],
  "overrideRestartCommands": ["monitor reset halt"],
  "liveWatch": { "enabled": true, "samplesPerSecond": 4 }
}
```

`liveWatch` 会建立只读监视连接，在目标运行时读取变量。

## USB CMSIS-DAP

将 ESP32-S2 / S3 / S31 的原生 USB 接到电脑后，可使用 OpenOCD、pyOCD、probe-rs、Keil 等工具：

```bash
# OpenOCD
openocd -f interface/cmsis-dap.cfg -c "adapter speed 2000" -f target/stm32f0x.cfg

# pyOCD
pyocd list
pyocd flash -t stm32f072rb firmware.hex

# probe-rs
probe-rs run --chip STM32F072RBTx firmware.elf
```

USB CMSIS-DAP 只支持 SWD，不支持 JTAG、SWO。USB 主机使用目标时，GDB 和 RTT 会暂时让出 SWD；USB 会话结束后自动恢复。

无线 CMSIS-DAP 通过 elaphureLink 使用 TCP 3240，适合需要 CMSIS-DAP 的 Keil、OpenOCD 或 pyOCD 环境。只使用 GDB / Cortex-Debug 时不需要它，GDB server 本身已经支持无线调试。

## 管理后台和端口

管理后台：

```text
http://gdb-a1b2c3.local/
```

后台可以查看目标状态、复位目标、调整 SWD / RTT 配置、烧录 `.hex` / `.bin`、上传 FLM 算法、管理 Wi-Fi、升级固件和查看日志。

| 端口 | 用途 |
|---:|---|
| 3333 | GDB server |
| 19021 | RTT 通道 0 |
| 19022 | 目标串口透传 |
| 3240 | elaphureLink |
| 80 | 管理后台 |

端口可以在 `menuconfig` 中修改。GDB 最多支持一个控制连接和两个只读监视连接；RTT、串口透传和 elaphureLink 各支持一个客户端。

调试协议本身没有密码。设置管理密码后，可以在后台配置白名单和服务开关，限制 GDB、RTT、串口和 elaphureLink 的访问。

## Flash 算法

内置驱动支持 STM32F0 / F1 / F3（及报告相同 DEV_ID 的兼容芯片）、F2 / F4 / F7、L4 / L4+ / G0 / G4 / C0。其他芯片可以从厂商 CMSIS-Pack 的 `Flash/` 目录取得 `.FLM` 文件，在管理后台「Flash 算法」页面上传。

上传时需要填写目标 RAM 起始地址和大小；算法代码、数据缓冲区和栈都会放在这段 RAM 中。上传后可以绑定当前芯片，设备之后会按芯片特征自动选择算法。

如果只需要一次烧录，也可以在后台「烧录」页面直接选择 `.hex` / `.bin` 文件和 FLM 算法。`.bin` 需要填写起始地址，`.hex` 使用文件中的地址。

## 故障分析

GDB 连接期间，设备会捕获 HardFault；在支持的 Cortex-M 内核上也会捕获 MemManage、BusFault 和 UsageFault，并在异常处理函数执行前暂停。GDB 控制台会打印故障 PC、寄存器、指令和可能原因，`bt` 可以回溯到出错函数。

也可以在后台查看目标是否卡在 HardFault 中，并执行「故障分析」。目标没有故障时点「故障分析」会开始后台监测：没有 GDB 连接时一旦发生故障，目标就暂停在故障现场并自动分析；GDB 连接时监测自动退出。

## AI Agent 调试

`tools/skill/` 提供 MCU 调试 skill，网络方式只需要 Python 3；支持查看状态、烧录镜像、读写内存和寄存器、查看 RTT / 串口日志、分析故障，以及自动查找和上传 FLM。

安装：

```bash
# Codex CLI
mkdir -p ~/.codex/skills
ln -sfn "$(pwd)/tools/skill" ~/.codex/skills/mcu-debug

# Claude Code
mkdir -p ~/.claude/skills
ln -sfn "$(pwd)/tools/skill" ~/.claude/skills/mcu-debug
```

安装后重启对应 CLI，或重新打开会话使 skill 生效。

命令行脚本示例：

```bash
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local status
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local flash build/app.hex
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local read g_counter --elf build/app.elf
python3 tools/skill/scripts/gdbs.py -h
```

详细说明见 [tools/skill/README.md](tools/skill/README.md) 和 [SKILL.md](tools/skill/SKILL.md)。

## 常见问题

- **目标无响应**：确认目标已上电、GND 共地、SWDIO / SWCLK 没有接反；降低 SWD 时钟。
- **偶发校验错误**：缩短 SWD 线，或降低 GPIO 驱动强度。
- **`load` 报没有 Flash 驱动**：上传目标芯片对应的 FLM，或使用 `gdbs.py flm` 自动查找。
- **RTT 找不到控制块**：确认固件初始化过 RTT，并用 `monitor rtt` 修改搜索范围。
- **低功耗后无法调试**：目标进入 STOP / STANDBY 后可能关闭调试口，调试时开启相应的 `DBGMCU` 保持位。
- **USB 虚拟串口没有出现**：确认已启用 `UART bridge`；Linux 可检查 ModemManager 是否向串口发送了探测命令。

## 当前限制

- 只支持 AP 0；暂不支持 ADIv6、SWD multidrop 和多核芯片。
- 暂不支持 semihosting、SWO 和 DAP_QueueCommands。
- 内置 Flash 驱动只覆盖上面几个 STM32 系列（不含 WB / WL / L0 / L1 / L5 / U5 / H7 等），其他芯片需要 FLM。
- ARMv8-M TrustZone 和 SecureFault 尚未完整分析。
- 高速串口和特殊目标芯片请先实测。

## 致谢

- [CMSIS-DAP](https://github.com/ARM-software/CMSIS-DAP)
- [Open-CMSIS-Pack-Spec](https://github.com/Open-CMSIS-Pack/Open-CMSIS-Pack-Spec)
- [elaphureLink](https://github.com/windowsair/elaphureLink)
- [Cortex-Debug](https://github.com/Marus/cortex-debug)

## 许可证和反馈

本项目采用 [GNU GPL v3.0](LICENSE) 发布。你可以运行、复制、修改和再分发本项目；再分发源码或修改版本时，需要保留许可证和版权声明，标明所做修改，并继续使用 GPL v3.0。项目按“现状”提供，不附带任何明示或默示担保。

项目依赖和第三方组件仍分别受其原许可证约束，详见各组件的许可证文件。

项目仓库：[github.com/xiaohuangtx/gdb-server-esp32](https://github.com/xiaohuangtx/gdb-server-esp32)
