# VS Code 插件

在 VS Code 里直接使用本仓库的调试器：找设备、调试、烧录、看 RTT 和串口、分析 HardFault，都不用离开编辑器。

调试本身交给 [Cortex-Debug](https://marketplace.visualstudio.com/items?itemName=marus25.cortex-debug)（断点、变量、寄存器、SVD 外设、反汇编、Live Watch），插件负责它不管的部分：

| 功能 | 位置 |
|---|---|
| 扫描局域网里的调试器（mDNS），选择当前用哪一台 | 状态栏、活动栏「GDB-ESP32」 |
| 显示目标芯片、运行状态、HardFault、谁占着调试口，实时更新 | 状态栏、「调试器」视图 |
| 生成 Cortex-Debug 配置，自动填好调试器地址 | `launch.json` 里写 `"type": "gdb-esp32"` |
| RTT、目标串口 | VS Code 终端 |
| 烧录（增量烧录，烧完 CRC 校验） | 「操作」视图、资源管理器右键、命令面板 |
| 复位、复位并暂停 | 「操作」视图、命令面板 |
| 故障分析：标出出错的源码行，给出原因 | 出错时右下角提示、「操作」视图 |
| 管理密码 | 保存在系统密钥库，自动带上 |
| USB：调试器当作 CMSIS-DAP 探针，用电脑上的 OpenOCD 调试、烧录、复位 | 状态栏选「USB」，或配置里写 `"transport": "usb"` |
| J-Link：用 SEGGER J-Link 探针和官方工具调试、烧录、复位 | 状态栏选「J-Link」，或配置里写 `"transport": "jlink"` |

## 安装

1. 从 [Releases](https://github.com/xiaohuangtx/gdb-server-esp32/releases) 或 CI 的构建产物下载 `gdb-esp32.vsix`，然后：

   ```bash
   code --install-extension gdb-esp32.vsix
   ```

   也可以在 VS Code 扩展视图右上角的「…」里选「从 VSIX 安装」。Cortex-Debug 会自动从商店安装。

2. 安装 Arm GNU 工具链（`arm-none-eabi-gdb`），放进 PATH，或在设置里填 `cortex-debug.armToolchainPath`。故障分析用到的 `arm-none-eabi-addr2line` 也在里面。

## 快速开始

1. 打开固件项目，点状态栏左下角的 **GDB-ESP32**（或活动栏的 GDB-ESP32 图标），从扫描结果里选一台调试器。只扫到一台时，第一次调试或烧录会直接用它。
2. 按 F5，在调试器列表里选「GDB-ESP32」。插件列出项目里所有的 `.elf` / `.axf`（最新的在前），选一个要调试的（也可以浏览或手动输入路径）；接着选烧录用的文件：默认用 ELF / AXF 本身，Keil 工程建议选它生成的 `.hex`。选完保存到 `.vscode/launch.json`，以后按 F5 不再询问：

   ```json
   {
       "type": "gdb-esp32",
       "request": "launch",
       "name": "GDB-ESP32",
       "executable": "${workspaceFolder}/Objects/app.axf",
       "loadFile": "${workspaceFolder}/Objects/app.hex",
       "runToEntryPoint": "main"
   }
   ```

   「运行和调试」面板的配置下拉框里选「GDB-ESP32…」：列出项目里的 ELF / AXF，选一个后再选烧录用的文件（`launch.json` 里已经有这个 ELF 的配置时直接用它，不再问），同样保存到 `launch.json`；最后一项「选择调试文件…」可以浏览或手动输入。点「创建 launch.json 文件」也是同样的选择流程。之后要换文件，用「操作 → 调试文件…」或命令「GDB-ESP32: 选择调试文件（ELF / HEX）」，不用手改 `launch.json`。

3. 插件把配置换成 Cortex-Debug 的配置（`servertype: external`，`gdbTarget` 是调试器的 IP 和端口），复位、烧录（增量）、再复位后停在 `main`（`load` 会把 PC 设成 ELF 入口，Keil 是 `__main`，跳过 `Reset_Handler` / `SystemInit`，FPU 没打开就会 HardFault；加载后复位让芯片照常从复位向量启动），同时打开 RTT 终端；调试结束时 RTT 终端一起关闭（设置 `gdbEsp32.rtt.closeOnDebugStop`）。

`gdb-esp32` 配置支持的字段：

| 字段 | 说明 |
|---|---|
| `executable` | 带符号的 ELF（`.elf` / `.axf`），必填。没填或文件不存在时，启动调试会让你重新选 |
| `loadFile` | 烧录用的 hex：调试前的 `load` 和「烧录」都用它。不写时用 `executable` 本身；Keil 的 `.axf` 直接给 GDB `load` 会漏掉 flash 里的全局变量初值（RW 段只记了 RAM 地址），插件检测到这种 ELF 时自动按它的加载映像生成 hex 再 `load` |
| `device` | 用哪台调试器（主机名或 IP，可带 `:端口`）。不写时用状态栏里选中的 |
| `load` | 开始调试时烧录，默认 `true` |
| `runToEntryPoint` | 启动后运行到这个函数 |
| `svdFile` | 外设寄存器视图的 SVD 文件。用「操作 → SVD 文件…」选：Keil 工程（`.uvprojx`）指定的排在最前，还列出项目里的 `.svd` 和已安装芯片包（Keil / CMSIS-Toolbox 的 CMSIS Pack）里的，输入芯片型号可以搜索。芯片包里的文件写成 `${env:LOCALAPPDATA}/…` 或 `${userHome}/…`，换台电脑也能用 |
| `liveWatch` | 目标运行时读变量（Live Watch），默认 `true`。调试器把第二个 GDB 连接当作只读监视连接 |
| `openRtt` | 开始调试时打开 RTT 终端，默认按设置 `gdbEsp32.rtt.openOnDebug` |
| `request` | `launch`（复位、烧录）或 `attach`（不复位、不烧录，调试正在运行的固件） |
| `transport` | `network`（走网络）、`usb`（走 USB）或 `jlink`（用 J-Link），见下文。不写时按状态栏里的选择 |
| `openocdTarget` | 仅 USB：OpenOCD 目标配置，不写时用设置 `gdbEsp32.usb.target` |
| `jlinkDevice` | 仅 J-Link：芯片型号名（如 `STM32F407VG`），不写时用设置 `gdbEsp32.jlink.device` |

其他 Cortex-Debug 的字段（`preLaunchTask`、`rtos`、`overrideLaunchCommands` 等）原样传过去。

### 已经有 Cortex-Debug 配置

不用改。`"servertype": "external"`、`gdbTarget` 是 `.local` 名字的配置，插件会在启动 GDB 前把名字换成 IP（Windows 解析 `.local` 有时很慢甚至失败），设置 `gdbEsp32.resolveCortexDebugTargets` 可以关掉。也可以让地址跟着状态栏走：

```json
"gdbTarget": "${command:gdbEsp32.gdbTarget}"
```

## 通过 USB

ESP32-S2 / S3 / S31 的原生 USB 口接到电脑上时，调试器就是一个 CMSIS-DAP v2 探针，这时由电脑上的 OpenOCD 当 GDB server。适合没有 Wi-Fi、或者想要 USB 的速度和稳定性的时候。

1. 装 OpenOCD 0.12 或更新的版本（Windows 推荐 xPack OpenOCD；macOS `brew install open-ocd`；Linux 用发行版的包，普通用户访问 USB 要加 udev 规则 `ATTRS{idVendor}=="303a", ATTRS{idProduct}=="4010", MODE="0666"`）。放进 PATH，或设置 `gdbEsp32.usb.openocdPath`（也认 Cortex-Debug 的 `cortex-debug.openocdPath`）。
2. 点状态栏，选「USB（CMSIS-DAP，通过 OpenOCD）」。第一次会让你选芯片的 OpenOCD 目标配置（`target/stm32f1x.cfg` 等，按芯片系列选；网络那边识别到芯片时会推荐对应的），保存在工作区设置 `gdbEsp32.usb.target` 里，跟项目一起提交。
3. 之后按 F5 调试、点「烧录」「复位」都走 USB，状态栏显示插头图标（悬停可见 `USB · stm32f1x`）。在状态栏选回网络上的调试器就切换回网络。

也可以只让某个调试配置走 USB：

```json
{
    "type": "gdb-esp32",
    "request": "launch",
    "name": "GDB-ESP32 (USB)",
    "transport": "usb",
    "openocdTarget": "target/stm32f4x.cfg",
    "executable": "${workspaceFolder}/build/firmware.elf",
    "runToEntryPoint": "main"
}
```

- **调试**：插件生成 Cortex-Debug 的 `servertype: "openocd"` 配置（CMSIS-DAP 走 USB bulk、SWD、GDB 断开后目标继续运行，和 skill 的 `usb-server` 一样），OpenOCD 由 Cortex-Debug 启动和关闭。固件里有 `_SEGGER_RTT` 时自动打开 Cortex-Debug 的 RTT 终端。
- **烧录**：插件临时启动 OpenOCD，走它的 GDB server 烧录，检查（Flash 范围、保护范围、读保护）和 CRC 校验与网络方式相同，烧完复位运行，OpenOCD 随即退出。**不是增量烧录**（增量烧录在调试器固件里，只有网络方式有）。
- **复位**：临时启动 OpenOCD 执行 `reset run` / `reset halt`。
- USB 方式没有实时状态、故障分析和插件里的 RTT / 串口终端（RTT 在调试会话里看；目标串口在电脑上是一个 COM 口，用串口工具或「Serial Monitor」扩展打开）。
- USB 和网络不能同时访问目标：OpenOCD 连着时，网络那边的状态栏显示「被 USB 占用」。
- 出错时（找不到调试器、目标无应答、配置文件找不到）提示会说明原因，OpenOCD 的完整输出在「输出」面板的 GDB-ESP32 里。

| 设置 | 说明 |
|---|---|
| `gdbEsp32.transport` | 固定走 `network`、`usb` 或 `jlink`；留空按状态栏里的选择（按工作区保存在本机） |
| `gdbEsp32.usb.target` | OpenOCD 目标配置，OpenOCD 自带的或项目里的文件（`${workspaceFolder}/openocd.cfg`） |
| `gdbEsp32.usb.speed` | SWD 时钟，默认 4000 kHz；目标应答不稳定时调低 |
| `gdbEsp32.usb.cputapid` | 兼容芯片报 `UNEXPECTED idcode` 时，填 OpenOCD 输出里实际的 DPIDR |
| `gdbEsp32.usb.vidpid` | 调试器的 VID:PID，默认 `303a:4010`（固件 menuconfig 改过时同步修改）；留空表示任意 CMSIS-DAP 探针 |
| `gdbEsp32.usb.serial` | 插了多个调试器时用哪一个（USB 序列号） |
| `gdbEsp32.usb.openocdPath` | `openocd` 的路径 |

## 通过 J-Link

手边是 SEGGER J-Link（含板载的 J-Link OB）时，用 SEGGER 官方的 J-Link GDB Server 和 J-Link Commander，不用换驱动，和 J-Flash、Keil、Ozone 共存。

1. 安装 [J-Link Software and Documentation Pack](https://www.segger.com/downloads/jlink/)（V7 或更新）。插件按顺序找：设置 `gdbEsp32.jlink.path`（安装目录）→ Cortex-Debug 的 `cortex-debug.JLinkGDBServerPath` 所在目录 → PATH → SEGGER 的默认安装目录。
2. 点状态栏，选「J-Link（SEGGER）」。第一次会列出 J-Link 支持的 Cortex-M 芯片让你选型号（列表从 J-Link Commander 导出，按 J-Link 版本缓存；网络那边识别到芯片系列时排在最前），保存在工作区设置 `gdbEsp32.jlink.device` 里，跟项目一起提交。
3. 之后按 F5 调试、点「烧录」「复位」都用 J-Link。

也可以只让某个调试配置用 J-Link：

```json
{
    "type": "gdb-esp32",
    "request": "launch",
    "name": "GDB-ESP32 (J-Link)",
    "transport": "jlink",
    "jlinkDevice": "STM32F407VG",
    "executable": "${workspaceFolder}/build/firmware.elf",
    "runToEntryPoint": "main"
}
```

- **调试**：插件生成 Cortex-Debug 的 `servertype: "jlink"` 配置（SWD，复位用 `monitor reset` + `monitor halt`），J-Link GDB Server 由 Cortex-Debug 启动和关闭。固件里有 `_SEGGER_RTT` 时自动打开 Cortex-Debug 的 RTT 终端。
- **烧录**：先临时启动 J-Link GDB Server 检查目标（读保护、无应答），再用 J-Link Commander 的 `loadfile` 烧录整个镜像（J-Link 自己跳过没变的扇区），每个段用 `verifybin` 比对，最后复位运行。J-Link GDB Server 不提供 flash 扇区信息（没有 memory map），所以**设置了 `gdbEsp32.flash.keepRanges` 时拒绝烧录**：保护范围没法按扇区检查。`.bin` 的默认地址取 J-Link 芯片列表里的 flash 起始地址。
- **复位**：临时运行 J-Link Commander（`r` 后接 `g` / `h`）；调试中用 Cortex-Debug 的复位。
- 和 USB 方式一样没有实时状态、故障分析和插件里的 RTT / 串口终端。
- 出错时（找不到 J-Link、芯片型号不认识、目标无应答）提示会说明原因，J-Link 工具的完整输出在「输出」面板的 GDB-ESP32 里。

| 设置 | 说明 |
|---|---|
| `gdbEsp32.jlink.device` | J-Link 里的芯片型号名（`STM32F407VG`），用「操作 → J-Link 芯片型号…」选 |
| `gdbEsp32.jlink.speed` | SWD 时钟，默认 4000 kHz；目标应答不稳定时调低 |
| `gdbEsp32.jlink.serial` | 插了多个 J-Link 时用哪一个（S/N） |
| `gdbEsp32.jlink.path` | J-Link 软件包的安装目录 |

## 界面

### 状态栏

只占一个图标，鼠标移上去显示调试器、芯片、运行状态等详情，点击切换调试器：

| 图标 | 含义 |
|---|---|
| 信号塔 | 网络上的调试器，目标正常（运行中、空闲） |
| 暂停 | 目标已暂停 |
| 红底叉号 | 目标进了 HardFault 等故障，点击直接做故障分析 |
| 黄底锁 | 调试口被 Keil、OpenOCD 等通过 CMSIS-DAP 占用 |
| 黄底钥匙 | 设了管理密码而插件还不知道，点击输入 |
| 断开 | 连不上调试器 |
| 插头 | 走 USB（OpenOCD） |
| 虫子 | 用 J-Link（悬停可见 `J-Link · STM32F407VG`） |

选过调试器、或者工作区里有 `gdb-esp32` / `cortex-debug` 调试配置时才显示，别的项目里只有活动栏图标。

### 活动栏「GDB-ESP32」

- **调试器**：扫描到的、手动添加的调试器。当前使用的那台展开显示目标、Flash 驱动、SWD 时钟、GDB / RTT / 串口的状态。标题栏按钮：重新扫描、按地址添加；右键：使用、复制 GDB 地址、打开管理后台、移除（手动添加的）。
- **操作**：烧录、调试文件（调试用的 ELF / AXF 和烧录用的 hex）、SVD 文件、复位、复位并暂停、打开 RTT、打开串口、故障分析、打开管理后台、设置。标题栏按钮：「烧录指定文件…」每次都让你选文件；齿轮打开设置页面（只列出本插件的设置）。

Wi-Fi、OTA、FLM 算法、访问控制等不常用的设置不在插件里重做，用「打开管理后台」在浏览器里改。

### RTT 和串口终端

两个终端标签页：`RTT · gdb-a1b2c3`、`串口 · gdb-a1b2c3`。

- 输入一行按回车发送，行尾按设置 `gdbEsp32.rtt.lineEnding` / `gdbEsp32.uart.lineEnding`（默认 LF）。发出的内容以灰色 `→ …` 显示
- RTT 的虚拟终端（`SEGGER_RTT_SetTerminal()`）不拆成多个标签页：终端 0 以外的行前面标出 `1>` 这样的终端号，和管理后台「全部」一样
- 终端右键菜单：切换时间戳、切换十六进制显示（之后输入的内容也按十六进制字节发送，例如 `05 10 FF`）、重新连接
- 调试器的 RTT 和串口端口同一时刻只接受一个客户端。别的程序（`nc`、另一个 VS Code 窗口）连上后，终端会提示被接管，按回车再接管回来，不会来回抢
- Wi-Fi 断了会自动重连

### 烧录

「操作 → 烧录」、命令面板「GDB-ESP32: 烧录固件」，或在资源管理器里右键 `.hex` / `.elf` / `.axf` / `.bin` 文件。

- 烧哪个文件：设置 `gdbEsp32.firmware` → 调试配置里的 `loadFile`（没有则 `executable`）→ 都没有时列出工作区里最新的镜像让你选。`gdb-esp32` 调试配置里写的文件照原样烧，和调试前的 `load` 一致；其他来源给的是 ELF 并且旁边有同一次编译生成的 hex 时，烧 hex（和 `gdbs.py` 一样）；`.bin` 会问烧到哪个地址
- 插件自己解析镜像（hex，或 ELF / AXF 的加载段，Keil 的 AXF 按 armlink 的加载区处理），不经过 GDB 的 `load`
- 走 GDB 的 `vFlash` 协议，调试器做增量烧录，没变的扇区不擦不写；烧完逐段 CRC 校验，然后复位运行。完成提示里有用时和跳过的扇区数
- 烧录前检查：镜像是否都在 Flash 里、是否会擦到 `gdbEsp32.flash.keepRanges` 里的保护范围（按整扇区算）、芯片是否开了读保护（读保护不会自动解除，解除会整片擦除）
- 正在调试时，会问你是重新启动调试（重新启动会再烧一次）还是结束调试再烧录；GDB 被别人占着时，确认后才接管

### 故障分析

目标进入 HardFault 等故障时，右下角提示原因，可以点「分析」或「复位」。分析会：

- 用 `arm-none-eabi-addr2line` 把出错的 PC 和调用处（LR）换成源码行，打开出错的文件并跳到那一行，「问题」面板里也有一条
- 在旁边打开报告：结论（和管理后台相同的说法）、压栈的寄存器、CFSR / HFSR 等

ELF 按这个顺序找：正在调试的会话、调试配置、上次烧录的文件旁边、设置 `gdbEsp32.firmware`。目标没有故障时，「故障分析」会开启调试器的后台故障监测：之后一出故障，目标就停在出错的地方，再分析就最准。

### 管理密码

调试器设了管理密码时，连接（选中它、或打开带它的工作区）时就会弹出输入框（用户名固定为 `admin`）；取消后状态栏显示黄底钥匙，点击再输入。密码保存在系统密钥库（Windows 凭据管理器、macOS 钥匙串等），不写进任何文件。带密码的请求同时会让调试器放行这台电脑的调试端口（GDB、RTT、串口），所以设了密码后不用再先登录管理后台。命令「清除保存的管理密码」可以删掉保存的密码。

## 设置放在哪里

跟项目绑定的放进仓库的 `.vscode/settings.json`，跟人和电脑绑定的放用户设置：

| 设置 | 建议放 | 说明 |
|---|---|---|
| `gdbEsp32.device` | 一般不设 | 把工作区固定到一台调试器。不设时，状态栏里选的那台按工作区保存在本机，不进仓库；大家用同一台调试器（实验室固定工位）时才提交 |
| `gdbEsp32.firmware` | 仓库 | 要烧录的固件，路径或通配符（`build/*.hex`） |
| `gdbEsp32.flash.keepRanges` | 仓库 | 烧录绝不能擦除的范围，例如 `["0x0800F800-0x08010000"]` |
| `gdbEsp32.rtt.searchRange` | 仓库 | RTT 控制块的搜索范围，例如 `"0x20000000 0x10000"`。设了才下发给调试器 |
| `gdbEsp32.uart.baud`、`gdbEsp32.uart.format` | 仓库 | 目标串口的波特率和格式（`8N1`）。设了才下发给调试器，切换项目时不用去后台改 |
| `gdbEsp32.language` | 用户 | 插件提示、视图、状态栏的语言：`zh-cn`（默认）、`en`、`auto`（跟随 VS Code），改了立即生效。命令标题和设置说明由 VS Code 按它的显示语言显示 |
| `gdbEsp32.rtt.openOnDebug`、`gdbEsp32.rtt.closeOnDebugStop`、`gdbEsp32.terminal.timestamps`、`gdbEsp32.*.lineEnding` | 用户（仓库可覆盖） | 个人习惯 |
| `gdbEsp32.ports.*`、`gdbEsp32.scanTimeout`、`gdbEsp32.useMdns`、`gdbEsp32.addr2linePath` | 用户 | 跟这台电脑、这个网络有关 |
| `gdbEsp32.usb.target`、`gdbEsp32.usb.speed`、`gdbEsp32.usb.cputapid` | 仓库 | 由芯片决定 |
| `gdbEsp32.usb.serial`、`gdbEsp32.usb.vidpid`、`gdbEsp32.usb.openocdPath` | 用户 | 跟这台电脑、插着的调试器有关 |

调试器地址按这个顺序取：调试配置里的 `device`（或 Cortex-Debug 配置里写死的 `gdbTarget`）→ 设置 `gdbEsp32.device` → 这个工作区选过的 → 这台电脑上次用的 → 扫描（只有一台就直接用，有几台让你选）。

## 说明

- **只在本机运行**：插件声明为 UI 扩展，用 Remote-SSH、WSL、Dev Container 打开项目时也在本机运行，扫描和连接走本机的网络（调试器一般就在本机所在的局域网里）。
- **连接数**：调试器最多同时保持 5 个 HTTP 连接。每个用到调试器的 VS Code 窗口只占 1 个（事件推送的 WebSocket），其余请求都是短连接；窗口在后台超过 5 分钟（且没有在调试）就先断开，回到前台再连。没用过调试器的工作区不会连接。
- **烧录后总是复位运行**：GDB 断开时调试器会让目标继续运行，而 PC 还是旧固件的，所以不提供「烧录后保持暂停」。需要停住时，用调试会话（`launch` 会在烧录后停在入口）。
- **扫描不到**：调试器和电脑要在同一个网段，访客网络、路由器的 AP 隔离会挡住 mDNS，防火墙要放行 UDP 5353 的应答。扫不到时直接「按地址添加」，填 IP 即可。

## 开发

```bash
cd tools/vscode
npm install
npm test               # 单元测试：模拟调试器（test/fake_device.py，需要 Python 3）
npm run test:vscode    # 在 VS Code 里跑集成测试；VSCODE_PATH=<Code 可执行文件> 用本机的 VS Code
npm run package        # 生成 dist/gdb-esp32.vsix
```

调试插件本身：`npm run watch`，然后 `code --extensionDevelopmentPath=<仓库>/tools/vscode <固件项目>`。

| 文件 | 作用 |
|---|---|
| `src/core/` | 不依赖 VS Code 的部分（单元测试覆盖）：mDNS、HTTP、WebSocket、GDB 远程协议、hex / ELF 解析、烧录流程、故障说明、终端输出格式 |
| `src/device.ts` | 调试器的选择、地址解析、状态（WebSocket 推送）、密码 |
| `src/debug.ts` | `gdb-esp32` 调试配置 → Cortex-Debug 配置 |
| `src/debugFiles.ts`、`src/core/svd.ts` | 选调试用的 ELF / AXF、烧录用的 hex 和 SVD 文件，写进 `launch.json` |
| `src/flashing.ts`、`src/firmware.ts` | 烧录、复位、选固件文件 |
| `src/fault.ts` | 故障分析、源码定位 |
| `src/usb.ts`、`src/core/openocd.ts` | USB：OpenOCD 的参数、启动、目标配置选择 |
| `src/jlink.ts`、`src/core/jlink.ts` | J-Link：工具查找、GDB Server / Commander 的参数和启动、芯片型号选择 |
| `src/terminals.ts` | RTT 和串口终端 |
| `src/views.ts`、`src/statusBar.ts`、`src/picker.ts`、`src/present.ts` | 界面 |
| `l10n/`、`package.nls*.json` | 中文界面。插件自己的文字由 `src/util.ts` 的 `t()` 按设置 `gdbEsp32.language` 翻译；`package.nls*.json` 由 VS Code 按显示语言选 |
| `test/fake_device.py` | 模拟调试器：管理后台 API、WebSocket、RTT、串口；GDB 和 mDNS 复用 `tools/keil/tests` 的模拟 |
| `test/fake_jlink.py` | 模拟 J-Link GDB Server 和 J-Link Commander：J-Link 烧录、复位的测试用它 |
| `test/fake_openocd.py` | 模拟 OpenOCD：USB 烧录、复位的测试用它；装了真的 OpenOCD 时，单元测试还会用真的检查命令能否解析 |
