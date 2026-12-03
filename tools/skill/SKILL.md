---
name: mcu-debug
description: Debug, flash and test ARM Cortex-M MCU firmware from the command line through a networked SWD debug probe (GDB server on port 3333, RTT on 19021, target UART on 19022, usually reachable as gdb-xxxxxx.local) or through the same probe on USB (CMSIS-DAP v2 driven by OpenOCD, plus a USB virtual serial port for the target UART). Check target status, flash hex/bin/elf with pre-flash safety checks (read protection, protected bootloader/parameter ranges, product stamp), verify which firmware is on the board, read/write memory and variables, run GDB batch commands without kicking an IDE session, analyze HardFaults, and capture RTT and target serial logs reliably while sending commands. Use when the user flashes a board, debugs on hardware, reads RTT or serial logs, or tests firmware behavior on a real device through such a probe.
---

# MCU 调试（网络 / USB 调试器）

调试器通过 SWD 连接目标 MCU（ARM Cortex-M），电脑经两种方式使用它：

- **网络（默认，优先）**：调试器直接提供 GDB server（3333）、RTT（19021，通道 0 双向）、目标串口透传（19022），都是 TCP。`gdbs.py` 用 GDB 远程协议直接和 3333 对话（不需要 gdb），**不登录管理后台**。
- **USB**：调试器的 USB 口是 CMSIS-DAP v2 探针 + 一个 USB 虚拟串口（目标串口）。由电脑上的 OpenOCD 驱动：`gdbs.py usb-server` 在本机提供 GDB 3333、RTT 19021、Tcl 6666，其余命令和网络方式一样用。

脚本都在 `scripts/` 下，下文用 `$S` 指它的绝对路径；`G="python3 -I $S/gdbs.py"`（zsh 里写 `${=G}` 或写全命令，见坑 14）。

**HTTP（调试器管理后台的接口）尽量不用**：只有调试器日志（`logs`）、调试器缓存的串口/RTT 输出（`dump`）、调试器设置（`config`，如串口波特率）走 HTTP，只在用户要求或 TCP 做不到时用。

## 0. 先确认环境

- 选方式：用户给了调试器地址（`gdb-a1b2c3.local`、IP）就走网络；调试器用 USB 线接在电脑上、或网络不通时走 USB。不清楚就问用户。也可以看项目 `.vscode/launch.json` 的 `gdbTarget`。
- 环境变量（**每条命令都带上**，shell 状态不一定保留）：
  - 网络：`GDBS_HOST=<主机名或 IP>`
  - USB：`GDBS_USB=1`；`usb-server` 还要 `GDBS_OCD_TARGET`（OpenOCD 目标配置，如 `target/stm32f0x.cfg`、`target/stm32f1x.cfg`、`target/stm32g0x.cfg`）；兼容芯片 DPIDR 和原版不同时加 `GDBS_OCD_CPUTAPID`（如 `0x0bc11477`）
  - 端口改过时：`GDBS_GDB_PORT` / `GDBS_RTT_PORT` / `GDBS_UART_PORT` / `GDBS_HTTP_PORT` / `GDBS_OCD_TCL_PORT`
- 第一步永远是 `$G status`：网络方式显示目标（IDCODE、内核、Flash 驱动和扇区、RTT 控制块），以及 **GDB 控制连接是否被别人（IDE）占着**；USB 方式显示 OpenOCD 的目标状态、Flash、RTT。目标卡在 HardFault 等处理函数里时会提示。
- 网络可达性：`nc -z -G2 <host> 80`。**不要用 `nc -z <host> 3333` 探测**：连上 3333 就会让目标停一下（坑 1）。mDNS 解析不了就用 IP。
- **访问控制**：调试器设了管理密码时，没放行的电脑连调试端口会"连上立即被关闭"，脚本报退出码 6 并说明。处理顺序：① 请用户在管理后台「设置 → 访问控制」把本机加入白名单（一次即可）；② 用户给了 `GDBS_PASSWORD` 时，脚本只在被拒绝时登录一次放行本机（默认 8 小时）。不要主动去要密码。
- 工具：网络方式只要 Python 3；`gdb` 子命令要 `arm-none-eabi-gdb`；烧 elf、按符号读写、故障定位要 `arm-none-eabi-objcopy/nm/addr2line`；USB 方式要 `openocd`（`brew install open-ocd`）。
- **确认要烧/板上是哪种构建**：`arm-none-eabi-nm build/x.elf | grep -q _SEGGER_RTT`。很多项目发布版不初始化 RTT、开着看门狗（坑 9）。
- 烧录前确认 Flash 布局（链接脚本 `FLASH ORIGIN`）：有 bootloader 的工程烧**应用的 .hex**（自带地址），不要裸烧 .bin，不要动 bootloader 和参数区。
- 外设手册、模组说明第一次被用户提供时，把路径记到项目的说明文件或长期记忆里，下次不要让用户再给一次。

## 1. 状态、复位

```sh
$G status                     # 目标、Flash、RTT、GDB 控制连接是否被 IDE 占着
$G reset [--halt]             # 复位运行 / 停在复位向量
```

## 2. 烧录

```sh
$G flash build/app.hex                                   # 网络：GDB vFlash，调试器增量烧录(没变的扇区不擦不写)，写完 CRC 校验，复位运行
$G flash build/app.bin --addr 0x08005000                 # .bin 必须给地址
GDBS_KEEP=0x08000000-0x08005000 GDBS_STAMP_ADDR=0x08005200 $G flash build/app.hex   # 有 bootloader/参数区的项目
GDBS_USB=1 $G flash build/app.hex                        # USB：OpenOCD program ... verify reset
$G verify build/app.hex                                  # 板上 Flash 和镜像是否一致：确认板上跑的是不是这个固件
$G image build/app.hex [--keep R] [--word A]             # 只看镜像，不连调试器
```

输出里有 `FLASH OK` 即成功。烧录前检查（任何一项不过就停下，不烧）：

- 打印镜像地址段；段内 ≥1 KB 的 0xFF 填充会标出来（合并的整片固件常用它覆盖参数区，坑 11）；同目录有 .elf 时报告是不是调试版。
- `GDBS_KEEP` / `--keep`：镜像写到这些范围就拒绝（退出码 3）。
- 读保护：镜像起始地址的 Flash 读不出来、CPUID 能读，就当作开了读保护，停下（退出码 4）。解除读保护 = 整片擦除，**绝不自动解除**，告诉用户由用户决定。脚本不提供解除或开启读保护的功能。
- `GDBS_STAMP_ADDR` / `--stamp`：板上和镜像该地址的字（产品标识）不同就拒绝（退出码 5；板上是 0xFFFFFFFF 的空片放行）。用户确认后才加 `--force`。
- 网络方式下 GDB 控制连接被别人（多半是用户的 IDE）占着时拒绝（退出码 6）：让用户断开 IDE 调试，或在 IDE 里烧；只有用户同意踢掉它时才加 `--takeover`。
- `--no-reset` 烧完保持暂停。

网络方式 `status` 里显示 `Flash: no driver`：调试器只内置 STM32F0/F1/F3（及兼容芯片）的 Flash 驱动，其他芯片要用户在管理后台「Flash 算法」页上传芯片 Pack 里的 FLM；或者改用 USB 方式（用 OpenOCD 自己的 Flash 驱动）。

## 3. 读写内存、GDB 批处理

```sh
$G read 0x20000000 -n 16
$G read g_motor_state --elf build/app.elf             # 按符号读，大小取符号大小
$G read 0x40021024                                     # 外设寄存器，例如 STM32F0 RCC_CSR(复位原因)
$G write g_debug_level 3 --elf build/app.elf           # 按符号写，宽度取符号大小(-w 1|2|4 指定)
$G gdb --elf build/app.elf "info registers" "bt" "x/8wx 0x20000000"
$G gdb "monitor info"                                  # 网络：IDCODE、内核、断点/观察点数量、Flash 驱动
```

**会不会停核**：

| | 读写内存（read/write/verify/status） | gdb 子命令 |
|---|---|---|
| 网络，没有别人连着 GDB | 连上就是**控制连接，目标暂停**，命令结束断开后继续运行（几十到几百毫秒） | 同左 |
| 网络，IDE 连着 GDB | **只读监视连接，不停核**；控制类命令会被拒绝 | 只放行 x/print/set var 等，其余要 `--takeover` |
| USB（OpenOCD） | **不停核**（Tcl `read_memory`） | gdb 连上时 OpenOCD 停核，断开后继续运行 |

- 停核会打断目标时序；电机驱动等停核可能危险（外设和 PWM 照常跑，CPU 不再控制）。这类目标只读变量时：网络方式在用户 IDE 连着时读（监视连接不停核），或改用 USB 方式。
- 只读监视连接下 `monitor`、`continue`、`step`、`break`、写寄存器、烧录、复位会**接管为控制连接，踢掉 IDE**——脚本会拦，用户同意才加 `--takeover`。
- gdb 命令写进命令文件执行，某条出错就停在那里（连不上就不会继续执行后面的命令）。
- `monitor reset` 之后 GDB 显示的寄存器可能是旧的：再 `flushregs` 一次。
- 写内存触发功能只作为最后手段：优先用 RTT 命令台或产品协议。
- 结构体成员地址：`arm-none-eabi-gdb -batch -ex "print &s.field" build/app.elf`（只读 elf，不连目标）。

网络方式的 monitor 命令：`reset [halt|run]`、`halt`、`speed [kHz]`、`info`、`connect`、`rtt [start size]`、`incremental [on|off]`、`fault`、`faultcatch [on|off]`。USB 方式 `monitor` 后面是 OpenOCD 命令（`monitor reset halt`、`monitor mdw 0x20000000 4`）。

## 4. RTT 日志 + 命令（推荐流程）

网络方式由调试器提供 RTT；USB 方式由 `usb-server` 起的 OpenOCD 提供（本机 19021，找到控制块之前一直重试）。两种方式用法一样：

```sh
# 后台常驻(用后台任务、nohup 或 tmux 启动；不要在一次性 shell 里用 & 挂起，shell 结束时会被杀)
python3 -I $S/rtt_tool.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo       # 网络读 $GDBS_HOST；GDBS_USB=1 时读 127.0.0.1
# 发命令并等结果(前台，等到就返回)
python3 -I $S/rtt_cmd.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo "status" -w "status|ERR" -t 5
python3 -I $S/rtt_cmd.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo "hex:05 10" -w "..." -t 5   # 十六进制
python3 -I $S/rtt_cmd.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo "" -w "done|FAILED" -t 90    # 只等不发
python3 -I $S/rtt_check.py /tmp/rtt/run.log [--stale 15]                                 # 日志完整性
```

- `rtt_tool.py`：逐行带主机时间写日志；断线自动重连并写 `### disconnected/reconnected`；去掉 ANSI 颜色码；用了 RTT 虚拟终端（`SEGGER_RTT_SetTerminal`）时每行前面标 `N> `；从 FIFO 按行发给目标的下行通道 0（`hex:` 开头的行按十六进制发）。
- `rtt_cmd.py`：`-w` 正则（成功和失败都要匹配，否则失败时只能干等到超时）、`-t` 超时（单次 ≤ 100 s，很多运行环境的前台命令有时限，更长的过程分段等）、`-q` 匹配后多收几秒、`-x` 过滤周期行。超时会报最后一行日志距今多久。
- **等待一律交给 `rtt_cmd.py -w … -t N`**，不要写 `sleep 25; grep …` 或手写循环：等到了能立即返回，等不到会报日志停在什么时候。
- **汇报"设备正在…"之前先确认日志是新的**：`rtt_check.py run.log --stale 15`。周期状态行超过 2~3 个周期没更新 = 采集断了、网络断了或目标停了/复位了，不能当成"还在运行"汇报。
- 不起后台进程、只发一条看看：`$G send rtt "status" -t 1`（连上、发送、打印 1 秒内收到的、断开；会替换这个端口上已有的客户端，后台 `rtt_tool.py` 会自己重连）。
- 网络方式 RTT 和 GDB 能同时用，GDB 连接/断开不会踢掉 RTT（但停核时目标不出日志）。
- 找不到控制块：固件还没调用 `SEGGER_RTT_Init()`、是发布版，或 RAM 不在默认搜索范围 `0x20000000 + 64 KB`。网络：`$G gdb "monitor rtt 0x24000000 0x80000"`（调试器重启后恢复）；USB：`usb-server --rtt 0x24000000 0x80000`。
- 复位目标而不断开日志：让固件支持一个 RTT 命令（如 `r` → `NVIC_SystemReset()`），或 `$G reset`。网络方式目标复位后调试器自动重新找控制块；USB 方式控制块地址没变就继续收（`flash` 换固件后会让 OpenOCD 重新找）。
- 用完**停掉后台任务**：RTT 端口只接受一个客户端，我们一直连着时用户自己的 `nc` / RTT Viewer 会和它互相踢。

## 5. 目标串口

接线：调试器的串口 TX 接目标 RX、RX 接目标 TX，共地。网络（TCP 19022）和 USB 虚拟串口收到的是同一份数据，都能发送。

```sh
# 网络
python3 -I $S/rtt_tool.py /tmp/rtt/run.log /tmp/rtt/uart.fifo --uart                 # 后台：文本，行前缀 [UART]
python3 -I $S/rtt_tool.py /tmp/rtt/uart.log /tmp/rtt/uart.fifo --uart --hex           # 后台：二进制协议，空闲 50 ms 算一包，一包一行十六进制
# USB 虚拟串口(/dev/cu.usbmodem*，不给设备名自动找；--baud 设目标串口波特率)
python3 -I $S/rtt_tool.py /tmp/rtt/run.log /tmp/rtt/uart.fifo --serial --baud 115200
python3 -I $S/rtt_cmd.py /tmp/rtt/run.log /tmp/rtt/uart.fifo "hex:aa 55 01" -w "\[UART\] .*aa 55" -t 3
$G send uart "AT" --eol crlf -t 1          # 一次性收发(USB 方式走虚拟串口，--baud 设波特率)
```

- RTT 和串口写进**同一个 `run.log`**（各自的 FIFO），得到一条合并时间线：RTT 行无前缀，串口行带 `[UART]`。
- 网络方式的波特率用调试器上保存的设置（默认 115200 8N1）；要改且用户同意用 HTTP 时：`$G config uart_baud=921600`。USB 方式由 `--baud` 设，调试器不保存。
- 调试器一直缓存目标串口输出（最多 32 KB，没人连着也不丢）：想看之前发生了什么用 `$G dump uart [--hex]`（HTTP）。
- 打开串口不会复位目标（DTR/RTS 没接）。2 Mbaud 以上可能丢字节，高速先实测。

## 6. 故障分析（HardFault 等）

```sh
$G fault --elf build/app.elf               # 网络：调试器的故障分析 + addr2line；USB：停核读寄存器和压栈现场，再继续运行
$G gdb --elf build/app.elf "monitor fault" "bt"   # 网络：完整说明 + 穿过异常帧回溯
```

- `status` 提示"卡在 HardFault 处理函数里"就先跑 `fault`。
- 网络方式 GDB 连着时目标一出故障就停在出错那一刻（SIGSEGV），寄存器都是出错时的值，`bt` 直接回溯到出错函数。分析的结论码：`unaligned_access`、`no_memory_access`、`null_call`、`thumb_clear`、`pc_no_memory`、`peripheral_access`（外设时钟没开或保留地址）、`read_only_write`、`frame_unreadable`（栈溢出？）、`stkerr`、`preciserr`/`impreciserr`、`divbyzero`、`undefinstr`、`wrong_arch`、`lockup` 等。固件故意触发故障（如 bootloader 探测内存容量）时：`$G gdb "monitor faultcatch off"`。
- USB 方式只给出原始现场（异常号、CFSR/HFSR/MMFAR/BFAR、压栈的 r0-r3/r12/lr/pc/xpsr），原因要自己按寄存器推断；处理函数已经改了 lr 时找不到压栈帧，在处理函数入口设断点复现，或改用网络方式。
- M0/M0+ 没有 CFSR 等故障状态寄存器：从压栈的 pc 处的指令和寄存器推断访问地址（非对齐、不存在的地址、外设时钟没开、空函数指针）。

## 7. USB 方式

```sh
GDBS_OCD_TARGET=target/stm32f0x.cfg GDBS_OCD_CPUTAPID=0x0bc11477 python3 -I $S/gdbs.py usb-server   # 后台常驻
export GDBS_USB=1
$G status; $G flash build/app.hex; $G read g_x --elf build/app.elf
python3 -I $S/rtt_tool.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo        # RTT 读本机 19021
arm-none-eabi-gdb build/app.elf -ex "target extended-remote localhost:3333"   # IDE 也可连本机 3333
```

- `usb-server`：OpenOCD 用 CMSIS-DAP v2（USB bulk），只监听本机；GDB 断开后目标继续运行；输出 `### RTT 控制块已找到` 后 RTT 可用。可选 `--speed`（默认 4000 kHz）、`--serial <USB 序列号>`（接了多个调试器）、`--rtt START SIZE`、`GDBS_USB_VIDPID`。
- 目标配置在 OpenOCD 的 `scripts/target/` 下，按芯片系列选；兼容芯片报 `UNEXPECTED idcode` / `Invalid ACK` 时看日志里实际的 DPIDR，用 `GDBS_OCD_CPUTAPID` 覆盖。
- **USB 和网络不能同时访问目标**：OpenOCD 连着时调试器的网络 GDB/RTT 暂停访问目标。用完停掉 `usb-server`，网络方式随后恢复。USB 虚拟串口不受影响，两种方式下都能用。
- USB 方式没有调试器的增量烧录、故障分析、串口缓存；要这些就用网络方式。

## 8. 测试方法

- **先验证日志本身再测**：发一个命令（如复位），确认启动日志完整到达、主机时间与目标时间同步推进；跑一段日志量最大的场景后 `rtt_check.py` 无断线、无丢行。日志不完整的那次测试结论作废。
- **功能回归**：把命令表写成 (命令, 期望日志正则（成功|失败都匹配）, 超时)，逐条 `rtt_cmd.py`，保存输出；汇报 ✓/✗ 表 + **没测到的清单及原因**（需要断电、机械动作、多台设备……）。修完 bug 用同一条用例复测。
- **结论分级**：**[实测]**（在板子上看到了日志/现象）、**[推断]**（读代码/手册得出）。没上板就不说"已修复/能正常通讯"；推断的内存布局用 `$G read` 或一行 RTT 打印在板上确认。
- **先拿证据再修**：现场问题先加观测手段（复位原因、状态查询、日志），不要先上"自动恢复"之类掩盖现象的逻辑。

固件侧建议（让调试更可靠）：
1. **丢行检测**：RTT 默认不阻塞，缓冲满时整行丢弃。写前查 `SEGGER_RTT_GetAvailWriteSpace()`，不够就计数，恢复后打印 `*** N log lines lost ***`（`rtt_check.py` 默认匹配 `lines lost`）。
2. **RTT 命令台**：从下行通道按行读命令触发被测功能，不用调试器写内存。下行缓冲区 `BUFFER_SIZE_DOWN` ≥ 64。十六进制协议命令交给产品真实的帧解析函数。
3. **复位原因 + 运行时间命令**：现场问题先区分是不是复位了。
4. **主循环最大间隔**：周期日志里带上主循环最大间隔，用来排除 MCU 被阻塞。

## 坑

1. **连上 3333 就停核**（网络）：没有别人连着时，任何连接（`gdbs.py` 的 status/read/verify、`gdb`、甚至 `nc -z host 3333`）都会成为控制连接让目标暂停，断开才继续。探测可达性用端口 80；不想停核用 IDE 连着时的监视连接或 USB 方式。
2. **踢掉用户的 IDE**（网络）：IDE 连着时，任何控制类操作都会接管 GDB 控制权并关掉 IDE 的连接。脚本会拦，`--takeover` 要用户同意。
3. **每个端口只接受一个客户端**（RTT、串口）：新连接替换旧连接。`rtt_tool.py` 断线就重连，和用户的 `nc` 会互相踢；它发现"连上就被断开"会退避 30 s 并在日志里写明原因。`send` 也会替换掉已有的客户端。
4. **RTT 只在有人读时才读**（网络）：没有 RTT 客户端时调试器不读目标，输出留在目标自己的缓冲区，满了按目标的 RTT 模式丢行——固件若用 `SEGGER_RTT_MODE_BLOCK_IF_FIFO_FULL`，没人读时**目标会卡住**。
5. **断线期间的输出**：重连后先到的几行是缓冲区里残留的旧数据，不代表"没丢"；以固件丢行计数为准。网络静默断开靠 TCP keepalive 发现（约 25 s），这段时间日志看起来只是"没新行"——用 `rtt_check.py --stale`。
6. **下行写不下**：目标不读下行缓冲区（没有命令台或卡住）时，发过去的命令积压后被丢弃。命令没反应先确认固件在读下行通道、下行缓冲区够大；连续命令之间留间隔（`rtt_tool.py --line-delay`）。
7. **USB 和网络互斥**：OpenOCD（或 Keil/pyOCD）经 USB 连着时调试器的网络 GDB 和 RTT 暂停访问目标。网络方式连不上目标时先想到有没有 `usb-server` 或别的工具在用 USB。
8. **访问控制**：设了密码后，未放行的电脑连调试端口是"连上即被关闭"。优先请用户把本机加白名单；登录产生的放行在调试器重启后失效，白名单不会。
9. **发布版没有 RTT、开着看门狗**：一行 RTT 都收不到时先 `nm <elf> | grep _SEGGER_RTT`。IWDG 在停核时照样计数，停核超过超时就被复位，读到的状态已不是你以为的。必须停核时先冻结看门狗（STM32F0：读 RCC_APB2ENR `0x40021018`，把 bit22 DBGMCUEN 置 1 写回，再 `$G write 0x40015808 0x1800` 冻结 IWDG+WWDG；其他系列查参考手册的 DBGMCU 章节）。看门狗/复位类问题反过来只能在发布版上测。
10. **读保护（RDP）**：开了 Level 1 时调试口能连上，但 Flash 读不出、写不进；`flash` 检查到就停。Level 2 永久锁死，无法解除。发布版 bootloader 可能在首次启动时开 RDP。
11. **合并的整片固件会清参数区**：bootloader + 应用的合并 hex 常用 0xFF 填满中间的参数区，烧它 = 清掉标定、配对、地址等。日常只烧应用 hex；`image` 会标出填充段，`--keep` 会拒绝。
12. **FPB 断点残留**：调试会话异常中断（调试器掉电、OpenOCD 被杀）时，硬件断点会留在芯片里，系统复位清不掉，表现为每次复位后停在同一位置。修复：`$G write 0xE0002000 2`（FP_CTRL KEY=1, ENABLE=0），或给目标断电。
13. **低功耗**：STOP/STANDBY 会关调试口，连接断开。调试期间在固件里打开 `DBGMCU_CR` 的 DBG_STOP/DBG_STANDBY。
14. **zsh**：命令在 zsh 里执行时(macOS 默认)，`$G` 不会按空格拆开（用 `${=G}` 或写全命令）；带 `*`/`?` 的参数加引号；`echo ===` 会报 `= not found`。
15. **改了编译宏没 clean**：切换 DEBUG 等宏之后出现 `undefined reference`、两种构建大小完全一样、`Nothing to be done`，都是混了旧 .o：先 clean 再编。
16. **SWD 不稳**（`目标无响应`、偶发校验错，目标暂停时就好了）：降 SWD 时钟（网络：`$G gdb "monitor speed 500"`，保存在调试器上；USB：`usb-server --speed 1000`），缩短连线，检查共地。
17. **烧错产品/型号**：同一平台的不同产品可能共用 Flash 布局和参数区但参数含义不同，互烧会误读或重置参数。有产品标识的项目设 `GDBS_STAMP_ADDR`。

## 典型完整流程

```sh
export GDBS_HOST=gdb-a1b2c3.local                 # 或 USB：export GDBS_USB=1，并在后台跑 gdbs.py usb-server
$G status
make -j8 DEBUG=1                                   # 项目自己的构建命令；改过编译宏时先 clean
$G flash build/app.hex                             # 有 bootloader/参数区时带 GDBS_KEEP / GDBS_STAMP_ADDR
# 后台：python3 -I $S/rtt_tool.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo
# (可选)后台：python3 -I $S/rtt_tool.py /tmp/rtt/run.log /tmp/rtt/uart.fifo --uart   (USB：--serial)
python3 -I $S/rtt_cmd.py /tmp/rtt/run.log /tmp/rtt/cmd.fifo "r" -w "<启动完成的日志>" -t 15
python3 -I $S/rtt_check.py /tmp/rtt/run.log
# ... 测试 ...
# 停掉后台任务(rtt_tool、usb-server)
```

## 脚本一览

| 脚本 | 作用 |
|---|---|
| `gdbs.py` | status / read / write / reset / fault / image / flash / verify / send / gdb / usb-server；HTTP：logs / dump / config |
| `rtt_tool.py` | RTT、网络串口（`--uart`）或 USB 虚拟串口（`--serial`）采集到日志 + FIFO 发命令，断线重连，虚拟终端，`--hex` 按包记录 |
| `rtt_cmd.py` | 发一条命令并等日志出现结果 |
| `rtt_check.py` | 日志完整性：断线、丢行、时间戳断档、是否还在更新 |

`gdbs.py` 退出码：0 成功；1 错误；2 目标未连接/连不上调试器；3 写到保护范围；4 读保护；5 产品标识不同；6 调试器被占用（IDE 持有控制连接、访问控制拒绝、要密码）。
