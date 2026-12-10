# Keil µVision 调试驱动（ESP32 GDB Server）

Keil MDK 的调试驱动（AGDI DLL），直接连接调试器的 GDB server（TCP 3333），**不需要 elaphureLink**。
在 Keil 里选它当调试器后，调试和下载都通过 Wi-Fi 走调试器的 GDB server。

## 功能

| 功能 | 说明 |
|---|---|
| 连接、复位 | 连接后可选复位并停住（Settings 里设置） |
| 运行、停止、单步 | 包括 Run to Cursor、Step Over/Out；`__breakpoint()` 指令会自动跨过 |
| 断点 | 硬件断点（数量见连接时的输出），支持计数和断点命令 |
| 数据断点 | Access Breakpoint（读、写、读写），大小需为 2ⁿ 且地址对齐 |
| 运行中看内存 | Memory、Watch 窗口运行时每 500 ms 刷新（走单独的 watch 连接，不打断目标） |
| 寄存器窗口 | Core、Banked、System、Internal（含周期数和时间），有 FPU 时含 FPU |
| Flash 下载（LOAD） | 用存在调试器里的 FLM 编程，已有相同内容的扇区自动跳过；可选校验、全片擦除、下载后复位运行 |
| 上传算法 | Settings 里一键把器件的 FLM 存进调试器并绑定当前芯片，默认选中工程里器件的算法 |
| RTT 输出到 printf 窗口 | 可选：调试时自动连上调试器的 RTT 端口，把通道 0 的输出显示在 Debug (printf) Viewer 里 |

不支持：

- 条件断点（每条指令都要求值的那种）。
- Trace（ITM/ETM）。RTT 可以显示在 Debug (printf) Viewer 里（见下面的 [RTT 输出](#rtt-输出到-debug-printf-viewer)），但不能从那里往目标发送；
  串口日志请继续用调试器的 19022 端口。
- 运行中增删断点会让目标停顿一下再继续运行。

## 安装

1. 关闭 Keil µVision。
2. 解压 `GdbEsp32-keil.zip`，双击 `install.bat`。
   它会自动找到 Keil（注册表或 `C:\Keil_v5`），并按 µVision 是 64 位还是 32 位选用对应的 DLL：
   - 把 DLL 复制成 `<Keil>\ARM\BIN\GdbEsp32.dll`；
   - 在 `TOOLS.INI` 里注册驱动，并先备份原文件为 `TOOLS.INI.bak-日期`。
   需要管理员权限时会弹窗请求。Keil 装在别处时，运行 `install.bat -KeilPath D:\Keil_v5`。
3. 卸载：双击 `uninstall.bat`。重复运行 `install.bat` 不会重复注册，也会修复不完整的注册。

<details>
<summary>手动安装</summary>

1. 把 `x64\GdbEsp32.dll` 复制到 `<Keil>\ARM\BIN\`。32 位的旧版 µVision（MDK 5.36 及以前）用 `x86\GdbEsp32.dll`。
2. 编辑 `<Keil>\TOOLS.INI` 的 `[ARMADS]` 段：
   - 加一行 `TDRV20=BIN\GdbEsp32.dll("ESP32 GDB Server (Wi-Fi)")`，其中 20 换成没被占用的编号；
   - 在 `CPUDLLx=SARMCM3.DLL(...)` 和 `SARMV8M.DLL(...)` 两行的括号里、`)` 之前加上 `,TDRV20`（`)` 后面的 `# Tool Settings ...` 注释保持不动），例如：
     `CPUDLL1=SARMCM3.DLL(TDRV17,TDRV18,TDRV20)	# Tool Settings for Cortex-M Devices`

</details>

## 使用

1. **Options for Target → Debug**：右侧 **Use** 选 `ESP32 GDB Server (Wi-Fi)`，点 **Settings**：
   - 点 **Scan** 扫描局域网内的调试器（mDNS，约 2 秒），在 **Address** 下拉列表里选一个，端口会一起填好；
     还没设置地址时，打开对话框就会自动扫描。也可以直接填 `gdb-xxxxxx.local` 或 IP，**Port** 一般是 3333；
   - **Test** 会显示调试器和目标的状态，不会让目标停下；
   - **Upload algorithm...**（上传算法）：把 Flash 算法存进调试器，见下面的[上传 Flash 算法](#上传-flash-算法)；
   - **Reset and halt the target when the debug session starts**：开始调试时是否先复位。
   - **Show RTT output in the Debug (printf) Viewer**（RTT 输出到 Debug (printf) Viewer 窗口）和它右边的 **Port**（默认 19021）：
     见下面的 [RTT 输出](#rtt-输出到-debug-printf-viewer)。
   - 左下角 **Language** 切换语言（默认 English，可选中文），对设置对话框和驱动的提示（弹窗、
     Build Output、进度条）都生效。语言是每个用户自己的偏好，保存在注册表 `HKCU\Software\GdbEsp32`，
     不写进工程。µVision 的弹窗和输出窗口只能显示系统代码页（ANSI）里的字符，所以中文提示需要
     Windows 的"非 Unicode 程序的语言"是中文；否则提示仍用英文（设置对话框不受影响）。
2. **Options for Target → Utilities**：勾选 **Use Debug Driver**，点 **Settings** 设置下载选项（擦除、编程、校验、复位运行）。
   Flash Download 页的 Programming Algorithm 列表不起作用：编程用的是存在调试器里的 FLM。
3. 之后照常用 **Load**（F8）下载、**Start Debug Session**（Ctrl+F5）调试。
   开始调试时 µVision 会加载程序：Flash 部分不写，只核对调试器上的内容（CRC）；Flash 里不是这个程序时，Command 窗口会提示先下载。

扫描不到时：电脑和调试器要在同一个网段（mDNS 组播不跨路由器），否则直接填 IP。
`.local` 名字由驱动自己用 mDNS 解析，不依赖 Windows 是否支持 `.local`。

连接时 Command 窗口会显示内核型号、硬件断点和数据断点的数量。
没上传 FLM 时也会提示，此时 Flash 下载会失败，但调试不受影响。

### 上传 Flash 算法

调试器用存在它里面的 FLM 烧写 Flash。每种芯片上传一次即可，之后每次下载都不用再管算法：

1. 接好目标芯片，在 Settings 里填好调试器地址，点 **Upload algorithm...**。
2. 驱动从工程里找到器件默认的算法，解析后在确认框里显示它的文件、Flash 范围、扇区和 RAM，点 **Store**（存入）即可。
   要用别的 `.FLM`（外部 Flash、自己编译的算法、器件的第二个算法等），点 **Other file...**（其他文件），
   文件选择框打开在器件所在的 pack 目录；在文件框里取消会回到确认框。
   工程里找不到算法时（没保存工程、没指定算法、pack 没装），直接打开文件选择框，Settings 的信息框里会说明原因。
3. 驱动在本地解析 FLM，然后调用调试器的 `POST /api/flm?bind=1`（和管理页上传是同一个接口）把算法存进调试器，并绑定到当前连接的芯片。
   调试器里已经有完全相同的算法时不会重复存，只会重新绑定。
4. 调试器设了管理密码时会弹窗要密码。密码只在这次 µVision 运行期间记在内存里，不写进工程或注册表。

细节：

- 驱动从工程文件（`.uvprojx`）里读器件的 `PackID` 和 `FlashDriverDll`。`FlashDriverDll` 为空时（有些工程如此），
  改读旁边 `.uvoptx` 里各调试器 Flash Download 页的算法（优先 `UL2CM3`，即器件默认的那份）。pack 目录按 `TOOLS.INI` 的 `RTEPATH`、`CMSIS_PACK_ROOT`、
  `%LOCALAPPDATA%\Arm\Packs`、`<Keil>\ARM\PACK` 的顺序找。工程用的 pack 版本不在时，用已装的最新版本。
  读的是已保存的工程文件，刚在 Options 里改过器件的话，要先保存工程。
- 算法用的 RAM 依次取：工程的 RAM for Algorithm（`-FD`、`-FC`），器件的 IRAM（只取够用的大小），都没有时才用 `0x20000000`。
  后一种情况会在结果里注明，请到管理页核对。
- 芯片正在用调试器的内置驱动时，会先问一句再绑定，因为绑定后 FLM 会代替内置驱动。
- 已经在运行的调试会话要重新开始，才会用新的 Flash 布局。

### RTT 输出到 Debug (printf) Viewer

在 Settings 里勾选 **Show RTT output in the Debug (printf) Viewer** 后，每次开始调试（Load 不会），驱动都会连上调试器的
RTT 端口（Port，默认 19021，和固件 menuconfig 里的 `RTT TCP port` 一致），把目标 RTT 上行通道 0 的输出显示在
**View → Serial Windows → Debug (printf) Viewer** 里，不需要 SWO/ITM，也不用打开 Trace。Command 窗口会显示 `RTT gdb-xxxxxx.local:19021: ...`。

- 目标运行时实时显示；停在断点时目标不输出，继续运行后接着显示。
- 输出里的 ANSI 颜色码（`RTT_CTRL_TEXT_*`）和虚拟终端切换（`SEGGER_RTT_SetTerminal`）会被去掉，各终端的输出合在一起显示。
  其他字节原样交给 µVision，所以中文要按 µVision 的代码页输出（中文 Windows 是 GBK）。
- 调试器的 RTT 端口同一时刻只接受一个客户端。调试期间再用 `nc`、RTT Viewer 或 skill 的 `rtt_tool.py` 连 RTT 端口，
  Keil 这边就会断开，Command 窗口提示 `RTT: the debugger closed the connection ...`，之后这次调试会话不再显示 RTT（不会抢回来）。
  管理后台的「RTT」页不占这个连接，可以同时看。
- 连不上 RTT 端口（端口不对、管理后台里关了 RTT 服务等）时只在 Command 窗口提示一行，调试照常进行。
- 控制块不在默认的搜索范围里时，和用 `nc` 一样，用 `monitor rtt <起始地址> <长度>` 或管理后台设置。

调试期间，其他 GDB 客户端只能以只读的 watch 方式连接（例如 skill 的内存读取和 `monitor info`），不会抢走 Keil 的会话。
调试器断开（Wi-Fi 掉线、重启）时，驱动会弹出提示并结束调试会话。

## 构建（macOS / Linux）

```sh
brew install mingw-w64        # Linux: apt install mingw-w64
./build.sh                    # → dist/GdbEsp32-keil.zip（x64、x86 两个 DLL 和安装脚本）
```

驱动用到 `std::thread`，MinGW 要用 posix 线程模型。Homebrew 的默认就是；Debian / Ubuntu 默认是 win32，要切换：
`sudo update-alternatives --set x86_64-w64-mingw32-g++ /usr/bin/x86_64-w64-mingw32-g++-posix`
（`gcc` 和 `i686-w64-mingw32-*` 同样处理）。

DLL 静态链接 C++ 运行库，只依赖 Windows 自带的 DLL（Windows 10 起自带 UCRT）。

## 测试

```sh
python3 tests/run_tests.py
```

- `tests/fake_gdb_server.py`：模拟调试器的 GDB server 和一个 Cortex-M4F 目标（运行、断点、数据断点、Flash、qCRC、断线）。
- `tests/fake_mdns.py`：模拟几台以不同方式应答 mDNS 的调试器。
- `tests/fake_admin.py`：模拟调试器管理接口里和算法有关的部分（`/api/flm`、`/api/status`、绑定、管理密码）。
- `tests/fake_rtt.py`：模拟调试器的 RTT 端口（带颜色码和虚拟终端切换的输出，持续发送或像被别的客户端替换那样关闭连接）。
- `tests/upload_test.cc`：本机编译，测试上传算法。FLM 解析和组装的结果与 `tools/skill/scripts/flm.py` 逐字节比较，
  另外覆盖工程文件解析、JSON，以及对 `fake_admin.py` 的上传（密码、去重、拒绝、绑定失败等）。
- `tests/session_test.cc`：本机编译，测试协议层（`DebugSession`、`GdbClient`、mDNS 扫描和解析、设置字符串、RTT 的读取和过滤）。
- `tests/uv_host.cc`：模拟 µVision 加载 `GdbEsp32.dll` 并按 µVision 的方式调用它，覆盖调试会话、Flash 下载、断线处理、设置对话框（含扫描）
  和 RTT 输出到 Debug (printf) Viewer。
  需要 Wine（找不到时跳过）；可用环境变量 `WINE` 指定 wine 程序。
- `tests/test_install.py`：在模拟的 Keil 目录上运行 `install.ps1`（安装、重复安装、修复、卸载后逐字节还原）。
  需要 PowerShell（`pwsh`，或用环境变量 `PWSH` 指定；找不到时跳过）。

CI：`tools/keil/` 有改动时，`.github/workflows/keil.yml` 在 Ubuntu 上用 Wine 和 Xvfb 跑全部测试并打包，
zip 在该次运行的 Artifacts 里。打版本 tag 时，`build.yml` 会把 `GdbEsp32-keil.zip` 和固件一起放进 Release。

## 代码结构

| 文件 | 内容 |
|---|---|
| `src/agdi.cc` | µVision 调用的 AG_xxx 接口：连接、内存、寄存器、断点、运行控制、Flash 下载 |
| `src/register_view.cc` | 寄存器窗口的布局和显示 |
| `src/setup_dialog.cc`、`src/driver.rc` | Settings 对话框 |
| `src/upload_algorithm.cc` | "上传算法"按钮：找 pack 和默认算法、确认框、文件选择框、密码框 |
| `src/flm.cc` | 解析 `.FLM`，组装调试器保存的记录（从 `tools/skill/scripts/flm.py` 移植） |
| `src/flm_upload.cc`、`src/http_client.cc`、`src/json.cc` | 调用调试器的管理接口上传、绑定算法 |
| `src/keil_project.cc` | 从工程文件读器件、pack 和默认算法 |
| `src/i18n.cc`、`src/i18n_win.cc` | 多语言词库（加语言见 `i18n.cc` 开头的说明）；保存的语言选择和代码页转换 |
| `src/debug_session.cc` | 与 GDB server 的调试会话（控制连接 + watch 连接） |
| `src/rtt_printf.cc` | 调试时读调试器的 RTT 端口，去掉颜色码和终端切换，交给 Debug (printf) Viewer |
| `src/gdb_client.cc`、`src/tcp_socket.cc` | GDB 远程协议和 TCP |
| `src/mdns.cc` | mDNS：扫描调试器、解析 `.local` 名字 |
| `src/driver_config.cc` | 保存在工程里的驱动设置 |
| `vendor/arm_agdi/` | Arm 的 AGDI 头文件（来源见其中的 README） |

## 许可证

驱动的代码（`src/`、`tests/`、安装脚本）和仓库一样使用 GPLv3。
`vendor/arm_agdi/` 里的头文件版权属于 Arm（Keil），不在 GPLv3 之内，按各文件开头的 Arm 原条款使用，
仅用于编译与 Keil µVision 配合使用的驱动。
