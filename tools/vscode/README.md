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

## 安装

1. 从 [Releases](https://github.com/xiaohuangtx/gdb-server-esp32/releases) 或 CI 的构建产物下载 `gdb-esp32.vsix`，然后：

   ```bash
   code --install-extension gdb-esp32.vsix
   ```

   也可以在 VS Code 扩展视图右上角的「…」里选「从 VSIX 安装」。Cortex-Debug 会自动从商店安装。

2. 安装 Arm GNU 工具链（`arm-none-eabi-gdb`），放进 PATH，或在设置里填 `cortex-debug.armToolchainPath`。故障分析用到的 `arm-none-eabi-addr2line` 也在里面。

## 快速开始

1. 打开固件项目，点状态栏左下角的 **GDB-ESP32**（或活动栏的 GDB-ESP32 图标），从扫描结果里选一台调试器。只扫到一台时，第一次调试或烧录会直接用它。
2. 在 `.vscode/launch.json` 里加一个配置（在「运行和调试」里点「添加配置」，选「GDB-ESP32: 烧录并调试」也能生成）：

   ```json
   {
       "type": "gdb-esp32",
       "request": "launch",
       "name": "GDB-ESP32",
       "executable": "${workspaceFolder}/build/firmware.elf",
       "runToEntryPoint": "main"
   }
   ```

3. 按 F5：插件把它换成 Cortex-Debug 的配置（`servertype: external`，`gdbTarget` 是调试器的 IP 和端口），烧录（增量）后停在 `main`，同时打开 RTT 终端。

`gdb-esp32` 配置支持的字段：

| 字段 | 说明 |
|---|---|
| `executable` | 带符号的 ELF（`.elf` / `.axf`），必填 |
| `device` | 用哪台调试器（主机名或 IP，可带 `:端口`）。不写时用状态栏里选中的 |
| `load` | 开始调试时烧录，默认 `true` |
| `runToEntryPoint` | 启动后运行到这个函数 |
| `svdFile` | 外设寄存器视图的 SVD 文件 |
| `liveWatch` | 目标运行时读变量（Live Watch），默认 `true`。调试器把第二个 GDB 连接当作只读监视连接 |
| `openRtt` | 开始调试时打开 RTT 终端，默认按设置 `gdbEsp32.rtt.openOnDebug` |
| `request` | `launch`（复位、烧录）或 `attach`（不复位、不烧录，调试正在运行的固件） |

其他 Cortex-Debug 的字段（`preLaunchTask`、`rtos`、`overrideLaunchCommands` 等）原样传过去。

### 已经有 Cortex-Debug 配置

不用改。`"servertype": "external"`、`gdbTarget` 是 `.local` 名字的配置，插件会在启动 GDB 前把名字换成 IP（Windows 解析 `.local` 有时很慢甚至失败），设置 `gdbEsp32.resolveCortexDebugTargets` 可以关掉。也可以让地址跟着状态栏走：

```json
"gdbTarget": "${command:gdbEsp32.gdbTarget}"
```

## 界面

### 状态栏

```text
gdb-a1b2c3 · STM32F0 · 运行中
```

点击切换调试器。目标进了 HardFault 时变红，点击直接做故障分析；调试口被 Keil、OpenOCD 等通过 CMSIS-DAP 占用时变黄；设了管理密码而插件还不知道时显示「需要密码」，点击输入。选过调试器、或者工作区里有 `gdb-esp32` / `cortex-debug` 调试配置时才显示，别的项目里只有活动栏图标。

### 活动栏「GDB-ESP32」

- **调试器**：扫描到的、手动添加的调试器。当前使用的那台展开显示目标、Flash 驱动、SWD 时钟、GDB / RTT / 串口的状态。标题栏按钮：重新扫描、按地址添加；右键：使用、复制 GDB 地址、打开管理后台、移除（手动添加的）。
- **操作**：烧录、复位、复位并暂停、打开 RTT、打开串口、故障分析、打开管理后台。标题栏按钮「烧录指定文件…」每次都让你选文件。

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

- 烧哪个文件：设置 `gdbEsp32.firmware` → 调试配置里的 `executable` → 都没有时列出工作区里最新的镜像让你选。给的是 ELF 并且旁边有同一次编译生成的 hex 时，烧 hex（和 `gdbs.py` 一样）；`.bin` 会问烧到哪个地址
- 走 GDB 的 `vFlash` 协议，调试器做增量烧录，没变的扇区不擦不写；烧完逐段 CRC 校验，然后复位运行。完成提示里有用时和跳过的扇区数
- 烧录前检查：镜像是否都在 Flash 里、是否会擦到 `gdbEsp32.flash.keepRanges` 里的保护范围（按整扇区算）、芯片是否开了读保护（读保护不会自动解除，解除会整片擦除）
- 正在调试时，会问你是重新启动调试（重新启动会再烧一次）还是结束调试再烧录；GDB 被别人占着时，确认后才接管

### 故障分析

目标进入 HardFault 等故障时，右下角提示原因，可以点「分析」或「复位」。分析会：

- 用 `arm-none-eabi-addr2line` 把出错的 PC 和调用处（LR）换成源码行，打开出错的文件并跳到那一行，「问题」面板里也有一条
- 在旁边打开报告：结论（和管理后台相同的说法）、压栈的寄存器、CFSR / HFSR 等

ELF 按这个顺序找：正在调试的会话、调试配置、上次烧录的文件旁边、设置 `gdbEsp32.firmware`。目标没有故障时，「故障分析」会开启调试器的后台故障监测：之后一出故障，目标就停在出错的地方，再分析就最准。

### 管理密码

调试器设了管理密码时，第一次用到会弹出输入框（用户名固定为 `admin`）。密码保存在系统密钥库（Windows 凭据管理器、macOS 钥匙串等），不写进任何文件。带密码的请求同时会让调试器放行这台电脑的调试端口（GDB、RTT、串口），所以设了密码后不用再先登录管理后台。命令「清除保存的管理密码」可以删掉保存的密码。

## 设置放在哪里

跟项目绑定的放进仓库的 `.vscode/settings.json`，跟人和电脑绑定的放用户设置：

| 设置 | 建议放 | 说明 |
|---|---|---|
| `gdbEsp32.device` | 一般不设 | 把工作区固定到一台调试器。不设时，状态栏里选的那台按工作区保存在本机，不进仓库；大家用同一台调试器（实验室固定工位）时才提交 |
| `gdbEsp32.firmware` | 仓库 | 要烧录的固件，路径或通配符（`build/*.hex`） |
| `gdbEsp32.flash.keepRanges` | 仓库 | 烧录绝不能擦除的范围，例如 `["0x0800F800-0x08010000"]` |
| `gdbEsp32.rtt.searchRange` | 仓库 | RTT 控制块的搜索范围，例如 `"0x20000000 0x10000"`。设了才下发给调试器 |
| `gdbEsp32.uart.baud`、`gdbEsp32.uart.format` | 仓库 | 目标串口的波特率和格式（`8N1`）。设了才下发给调试器，切换项目时不用去后台改 |
| `gdbEsp32.rtt.openOnDebug`、`gdbEsp32.terminal.timestamps`、`gdbEsp32.*.lineEnding` | 用户（仓库可覆盖） | 个人习惯 |
| `gdbEsp32.ports.*`、`gdbEsp32.scanTimeout`、`gdbEsp32.useMdns`、`gdbEsp32.addr2linePath` | 用户 | 跟这台电脑、这个网络有关 |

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
| `src/flashing.ts`、`src/firmware.ts` | 烧录、复位、选固件文件 |
| `src/fault.ts` | 故障分析、源码定位 |
| `src/terminals.ts` | RTT 和串口终端 |
| `src/views.ts`、`src/statusBar.ts`、`src/picker.ts`、`src/present.ts` | 界面 |
| `l10n/`、`package.nls*.json` | 中文界面（其他语言显示英文） |
| `test/fake_device.py` | 模拟调试器：管理后台 API、WebSocket、RTT、串口；GDB 和 mDNS 复用 `tools/keil/tests` 的模拟 |
