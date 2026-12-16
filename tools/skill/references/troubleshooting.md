# 其他问题

| 现象 | 原因 / 处理 |
|---|---|
| `discover` 一台都没找到 | 调试器没上电、电脑和它不在同一网络（访客网络、路由器开了 AP 隔离、电脑连着 VPN）、防火墙拦了 UDP 5353 的应答。知道 IP 就直接 `--host IP`；调试器开着自己的热点时，电脑连上热点后用 `192.168.4.1` |
| `ping` 解析不了或很慢 | 调试器没上电、不在同一网络，或 mDNS 不通（系统解析不了时脚本已经自己查过一次 mDNS）：改用 IP（`ping` 会显示解析出的 IP） |
| 调试端口"连上就被关闭"（退出码 6） | 设了管理密码后开启了访问控制，本机不在白名单里。优先请用户在「设置 → 访问控制」把本机加进白名单，调试器重启后也有效。用户给了 `GDBS_PASSWORD` 环境变量时，脚本只在被拒绝时登录一次放行本机（默认 8 小时，调试器重启后失效） |
| 网络方式连得上调试器，但目标连不上 | 有 `usb-server`、Keil、pyOCD 正经 USB 占着目标（见 [usb.md](usb.md)）；或者接线、供电、共地有问题 |
| `目标无响应`、偶发校验错，目标暂停时就好了 | SWD 不稳：降低时钟（网络：`$G monitor "speed 500"`，设置保存在调试器上；USB：`usb-server --speed 1000`），缩短连线，检查共地 |
| 进低功耗后连接断开 | STOP/STANDBY 会关掉调试口。调试期间在固件里打开 `DBGMCU_CR` 的 DBG_STOP/DBG_STANDBY |
| 每次复位都停在同一个位置 | FPB 断点残留，见 [memory.md](memory.md) |
| 停核读到的状态不对、目标莫名复位 | 看门狗在停核时照样计数，见 [memory.md](memory.md) |
| `undefined reference`、两种构建大小一样、`Nothing to be done` | 改了编译宏没 clean，混了旧 .o：先 clean 再编 |
| Windows 上 `python3` 打开了应用商店或找不到 | 用 `py -3` 或 `python` |
| 输出中文乱码 | 脚本输出固定是 UTF-8；终端或调用方按别的编码解码时会乱码，按 UTF-8 读 |

端口改过时设环境变量：`GDBS_GDB_PORT` / `GDBS_RTT_PORT` / `GDBS_UART_PORT` / `GDBS_HTTP_PORT` / `GDBS_OCD_TCL_PORT`。

调试器自己的运行日志（烧录失败的细节、被拒绝的连接）：`$G logs [-f]`（HTTP）。
