# RTT 和目标串口

网络方式由调试器提供 RTT；USB 方式由 `usb-server` 起的 OpenOCD 提供（本机 19021，找到控制块之前一直重试）。两种方式用法相同（USB 方式 `rtt_tool.py` 不给 `--host`，设 `GDBS_USB=1` 或给 `--host 127.0.0.1`）。

## 脚本

- `rtt_tool.py`（后台常驻）：逐行带主机时间（`HH:MM:SS.mmm`）写日志；断线自动重连，并写 `### disconnected/reconnected`；去掉 ANSI 颜色码（`--keep-ansi` 保留）；用了 RTT 虚拟终端（`SEGGER_RTT_SetTerminal`）时每行前面标 `N> `；被停掉时写 `### stopped`。命令经本机 127.0.0.1 上的控制端口收发（端口记在 `<dir>/rtt.ctl`、`uart.ctl`），同一路只能运行一个。
- `rtt_cmd.py`：`-w` 正则（成功和失败都要能匹配，否则失败时只能干等到超时）、`-t` 超时（单次 ≤ 100 s，很多运行环境的前台命令有时限）、`-q` 匹配后再多收几秒、`-x` 过滤周期行（可多次）、`--uart` 发给串口那一路。发送失败（采集没在运行、目标端口断线重连中）立即报错；超时退出码 1，并报告最后一行日志距今多久。`--status` 列出在运行的采集，`--stop [--uart|--all]` 停止。
- `rtt_check.py`：断线标记、固件报告的丢行（`--lost-regex`，默认 `lines lost`）、`--stale N`（最后一行超过 N 秒就报错）、目标时间戳断档（`--ts-regex` 取第 1 组为毫秒，`--max-gap`，`--gap-line` 只看周期行）。
- 三个脚本默认用同一个目录 `<系统临时目录>/mcu-debug`（或 `$GDBS_LOG_DIR`）；用 `--dir` 改时三个都要带上，同时调两块板子就各用一个 `--dir`。
- 不起后台进程、只发一条看看：`$G send rtt "status" -t 1`（连上、发送、打印 1 秒内收到的、断开）。它会替换这个端口上已有的客户端，后台 `rtt_tool.py` 会自己重连。

## RTT

- 网络方式下 RTT 和 GDB 能同时用，GDB 连接或断开不会踢掉 RTT（但停核时目标不出日志）。
- **一行都收不到**：先 `$G image build/app.elf` 看有没有 `_SEGGER_RTT`，发布版通常没有 RTT。有的话，可能是固件还没调用 `SEGGER_RTT_Init()`，或者 RAM 不在默认搜索范围 `0x20000000 + 64 KB` 里。网络：`$G monitor "rtt 0x24000000 0x80000"`（调试器重启后恢复默认）；USB：`usb-server --rtt 0x24000000 0x80000`。
- **复位目标而不断开日志**：让固件支持一条 RTT 命令（如 `r` → `NVIC_SystemReset()`），或者 `$G reset`。网络方式下目标复位后，调试器会自动重新找控制块；USB 方式控制块地址没变就继续收（`flash` 换了固件后会让 OpenOCD 重新找）。
- **RTT 只在有人读时才读**（网络）：没有 RTT 客户端时调试器不读目标，输出留在目标自己的缓冲区里，满了就按目标的 RTT 模式丢行。固件如果用 `SEGGER_RTT_MODE_BLOCK_IF_FIFO_FULL`，没人读时**目标会卡住**。
- **断线期间的输出**：重连后先到的几行是缓冲区里残留的旧数据，不能说明"没丢"，以固件的丢行计数为准。网络静默断开要靠 TCP keepalive 才能发现（约 25 s），这段时间日志看起来只是"没有新行"，所以要用 `rtt_check.py --stale` 确认。
- **命令没反应（下行写不下）**：目标不读下行缓冲区（没有命令台或卡住）时，发过去的命令会积压，然后被丢弃。先确认固件在读下行通道、下行缓冲区够大；连续的命令之间留出间隔（`rtt_tool.py --line-delay`，默认 0.05 s）。
- **每个端口只接受一个客户端**：新连接会替换旧连接。`rtt_tool.py` 断线就重连，会和用户的 `nc` / RTT Viewer 互相踢；它发现"连上就被断开"时会退避 30 s，并在日志里写明原因。

## 目标串口

接线：调试器的串口 TX 接目标 RX、RX 接目标 TX，共地。网络（TCP 19022）和 USB 虚拟串口收到的是同一份数据，两边都能发送。

```sh
PY $S/rtt_tool.py --host <调试器> --uart              # 网络，文本，行前缀 [UART]，和 RTT 写进同一个 run.log
PY $S/rtt_tool.py --host <调试器> --uart --hex        # 二进制协议：空闲 50 ms(--gap)算一包，一包一行十六进制
PY $S/rtt_tool.py --serial --baud 115200              # USB 虚拟串口：按调试器的 USB VID/PID 自动找，或 --serial COM5 / /dev/ttyACM0
PY $S/rtt_cmd.py --uart "hex:aa 55 01" -w "\[UART\] .*aa 55" -t 3
$G send uart "AT" --eol crlf -t 1                     # 一次性收发(USB 方式走虚拟串口，--baud)
```

- RTT 和串口写进**同一个 `run.log`**，得到一条合并的时间线：RTT 行没有前缀，串口行带 `[UART]`。
- USB 串口自动查找：Windows 查注册表、Linux 查 sysfs，都按 VID/PID（默认 `303a:4010`，固件改过就设 `GDBS_USB_VIDPID=vid:pid`）认出调试器的串口；macOS 认不出 VID/PID，只有一个 `/dev/cu.usbmodem*` 时才自动选，否则用 `--serial` 指定。`$G --usb ping` 会列出看到的串口。
- 网络方式的波特率用调试器上保存的设置（默认 115200 8N1）。要改，并且用户同意用 HTTP 时：`$G config uart_baud=921600`。USB 方式由 `--baud` 设置，调试器不保存。
- 调试器一直缓存目标串口的输出（最多 32 KB，没人连着也不丢）。想看之前发生了什么：`$G dump uart [--hex]`（HTTP）。
- 打开串口不会复位目标（DTR/RTS 没有接）。2 Mbaud 以上可能丢字节，高速率先实测。
