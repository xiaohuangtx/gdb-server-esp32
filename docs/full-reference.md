# gdb-server-esp32 完整参考

把 ESP32 做成 ARM Cortex-M 的调试器，通过 SWD 连接目标芯片（主要在 ESP32-S3 上开发和实测，也支持 ESP32、S2、S31、C3、C5、C6、C61）：

- **无线**：在 Wi-Fi 上直接提供 **GDB server** 和 **SEGGER RTT** 端口。电脑端只需要 `arm-none-eabi-gdb` 和 `nc`，不用装 OpenOCD、pyOCD 或任何 USB 驱动
- **有线**：原生 USB 口是一个 **CMSIS-DAP v2** 探针，OpenOCD、pyOCD、probe-rs、Keil 都能直接用，支持的芯片范围由这些工具决定（需要带 USB OTG 的 ESP32-S2 / S3 / S31）

本文是实现细节参考，不是上手教程。首次使用请先看[项目 README](../README.md)；默认配置和可调参数以 [`main/Kconfig.projbuild`](../main/Kconfig.projbuild) 为准。

## 内容导航

- [功能](#功能)
- [目录结构](#目录结构)
- [接线](#接线)
- [编译烧录](#编译烧录)
- [使用](#使用)
- [故障分析](#故障分析)
- [用 AI Agent 调试](#用-ai-agent-调试)
- [常见问题](#常见问题)
- [限制和后续](#限制和后续)
- [实测](#实测)

## 功能

- SWD：GPIO 模拟时序，时钟可调（默认 2 MHz，ESP32-S3 实测最高约 4.3 MHz）；GPIO 驱动强度可调（默认偏弱，避免杜邦线上的振铃）；支持 JTAG→SWD 切换和 dormant 唤醒（SWJ-DP v2）；可选 NRST 硬件复位，没接时自动改用 SYSRESETREQ
- 调试：所有 Cortex-M（M0 / M0+ / M3 / M4 / M7 / M23 / M33 / M55…）通用。支持暂停 / 继续 / 单步、寄存器（含 FPU 的 d0–d15、fpscr，以及 msp / psp / primask / basepri / faultmask / control）、内存读写、FPB 硬件断点、RAM 中的软件断点（BKPT）、DWT 观察点（watch / rwatch / awatch）
- 故障分析：GDB 连接时目标一出 HardFault（M3 及以上还有 MemManage / BusFault / UsageFault）就暂停在出错的那一刻，GDB 控制台打印出错位置和原因，`bt` 直接回溯到出错的函数。M3 / M4 等解读 CFSR / HFSR / MMFAR / BFAR；没有这些寄存器的 M0 / M0+ 从压栈的寄存器和出错的指令推断（非对齐访问、访问不存在的地址、空函数指针等）。管理后台也能发现目标卡在故障里并分析，见[故障分析](#故障分析)
- 烧录：GDB `load` 通过 `vFlash` 命令写入 Flash，写完逐块读回校验。默认**增量烧录**：每个扇区先和 Flash 里现有的内容比对，没变的扇区不擦不写，重复 `load` 同一个或只改了一点的固件快得多，见[增量烧录](#增量烧录)。支持 `qCRC`，`compare-sections` 由设备计算 CRC，不用把内容读回电脑。内置 **STM32F0 / F1 / F3**（及兼容芯片，包括用 Cortex-M0+ 内核、自报 F0 型号的兼容 F072）、**F2 / F4 / F7**、**L4 / L4+ / G0 / G4 / C0** 的驱动，见[烧录速度](#烧录速度)；其他芯片在管理后台上传芯片 CMSIS-Pack 里的 **FLM 烧录算法**即可 `load`，见[上传 FLM 烧录算法](#上传-flm-烧录算法)。不用 GDB 时也可以在管理后台直接烧录 `.hex` / `.bin` 文件，见[在管理后台烧录 hex / bin](#在管理后台烧录-hex--bin)
- RTT：TCP 端口 19021（和 J-Link 的 RTT telnet 端口相同）转发通道 0，双向收发。目标运行中也能用，可以和 GDB 同时使用；目标复位或换固件后自动重新查找控制块。管理后台「RTT」页也能直接查看输出和发送，并像 RTT Viewer 一样按虚拟终端分开显示
- 串口透传：目标的串口通过 TCP 端口 19022 双向收发（相当于一个 Wi-Fi 串口线），波特率、数据位、校验、停止位可在管理后台设置；收到的内容一直缓存，管理后台「串口」页可以按文本或十六进制查看（每行带浏览器收到的时间）、发送文本或十六进制。有原生 USB 的芯片上，同一个串口也出现在 USB 上（USB 虚拟串口），可以和 USB CMSIS-DAP 同时使用
- USB CMSIS-DAP v2（ESP32-S2 / S3 / S31）：CMSIS-DAP 命令包为 64 字节，最多可连发 4 个包；S31 的 USB 高速 bulk 端点为 512 字节。带 MS OS 2.0 描述符，Windows 免驱。USB 主机使用期间，GDB 和 RTT 暂停访问目标（USB 虚拟串口不受影响）
- 无线 CMSIS-DAP（elaphureLink 协议，TCP 3240）：Keil MDK 通过 elaphureLink 代理无线调试，OpenOCD（elaphureLink 版）、pyOCD（elaphureLink 插件）也能用；网络上用 1400 字节的包。和 USB CMSIS-DAP 同一时刻只能有一个在用
- 网络：GDB、RTT 和串口有活动时保持 Wi-Fi 常开；连续空闲达到配置的超时时间后，连接路由器时可进入 modem sleep（热点不会省电）。用 mDNS 发布 `gdb-xxxxxx.local`（IPv4 + IPv6，所有服务双栈监听），不用记 IP；名称可以在管理后台改
- Wi-Fi：保存多个 SSID，没有配置时开启配网热点；已保存的 Wi-Fi 都连不上时开启设备热点，电脑直接连设备调试，见[没有 Wi-Fi 时](#没有-wi-fi-时)
- 多个 GDB 连接：第一个连接控制目标；之后的连接是只读监视连接，不暂停目标，目标运行中也能读写内存，可用于 Cortex-Debug 的 Live Watch。客户端也可以在第一个包 `qSupported` 里带上 `gdbs-watch+`，即使没有控制连接也作为监视连接、不暂停目标（`tools/skill` 的脚本读写内存时就这样用）。监视连接一旦发出运行控制、断点、写寄存器、烧录或 `monitor` 命令（只查看的 `help`、`info`、不带参数的 `rtt` / `speed` / `incremental` / `faultcatch` 除外），就接管为控制连接，替换掉旧的（例如 Wi-Fi 断线后残留的旧连接）
- 管理后台：`http://gdb-xxxxxx.local/` 查看目标状态（IDCODE、内核、Flash、运行 / 暂停）、GDB 和 RTT 的连接情况，复位目标，设置 SWD 时钟、RTT 搜索范围和 mDNS 名称，烧录 hex / bin 文件，上传 FLM 烧录算法，管理 Wi-Fi，升级本设备固件（OTA，4MB 版本没有），查看运行日志和 RTT 输出，设置谁能连接调试端口。这些功能也都能通过 HTTP 接口调用，见 [HTTP API](http-api.md)
- 访问控制：设置管理密码后，调试端口（GDB、RTT、串口透传、elaphureLink）只接受白名单里的电脑和最近登录过管理后台的电脑（默认放行 8 小时）；不用的服务可以在后台关闭。没设密码时不拦截，见[访问控制](#访问控制)
- BOOT 按键：长按进入 Wi-Fi 配网
- AI Agent 调试：附带一个 skill（`tools/skill/`），让 AI Agent 通过本设备烧录、读写内存、看 RTT / 串口日志、分析故障，见[用 AI Agent 调试](#用-ai-agent-调试)

## 目录结构

```
gdb-server-esp32/
├── CMakeLists.txt
├── sdkconfig.defaults[.esp32|.esp32s2|.esp32s3|.esp32s31|.esp32c3|.esp32c5|.esp32c6|.esp32c61]
├── partitions/            # 4m / 8m / 16m 分区表，都带 flm 分区（4m 没有 OTA），ESP32-S3 / S31 默认 16m，其他默认 4m
├── tools/skill/           # 给 AI Agent 用的 MCU 调试 skill（SKILL.md + 脚本），见「用 AI Agent 调试」
└── main/
    ├── main.cc            # NVS 初始化，启动 Application
    ├── application.cc/h   # 主事件循环、Schedule()、模块组装、mDNS
    ├── settings.cc/h      # NVS 封装
    ├── encoding.cc/h      # Base64（管理后台登录）、十六进制编解码（GDB 协议）
    ├── text_ring.cc/h     # 文本环形缓冲区，管理后台按位置增量读取（日志、RTT 输出共用）
    ├── log_buffer.cc/h    # 日志缓存（管理后台查看）
    ├── Kconfig.projbuild  # menuconfig 配置项
    ├── idf_component.yml  # 依赖：espressif/button、espressif/cjson、espressif/mdns、espressif/esp_tinyusb
    ├── debug/
    │   ├── swd.*          # SWD 线协议：GPIO 时序、请求 / 应答 / 数据、线复位、JTAG→SWD
    │   ├── dap.*          # ADIv5 调试端口：DP / AP 寄存器、上电、MEM-AP 内存读写（自增、1KB 边界、字节 / 半字）
    │   ├── cortex_m.*     # Cortex-M 内核：DHCSR 运行控制、DCRSR 寄存器、FPB 断点、DWT 观察点、故障捕获
    │   ├── fault_analyzer.* # 故障分析：故障状态寄存器、压栈的寄存器、出错的指令、向量表
    │   ├── fault_monitor.* # 后台故障监测：不连 GDB 时打开故障捕获，轮询内核是否停在故障上
    │   ├── flash_driver.* # Flash 驱动接口（扇区布局、写入单位、擦除值）
    │   ├── stm32_protect.* # STM32F0 / F1 / F3 读保护：读取等级和唯一 ID、烧录前解除、烧录后开启
    │   ├── stm32_flash.*  # STM32 Flash 驱动：F0/F1/F3、F2/F4/F7、L4/G0/G4/C0 三类控制器（按 DBGMCU_IDCODE 识别型号、容量和 Bank）
    │   ├── ram_stub.*     # 在目标 RAM 里运行的编程小程序 + 环形缓冲推送数据（源码 stubs/stm32_stub.S，gen_stub.sh 生成 .inc）
    │   ├── flm_store.*    # 上传的 FLM 烧录算法：存在 flm 分区（每个 64 KB 槽位），按规则为目标选择
    │   ├── flm_flash.*    # 用 FLM 算法烧录：载入目标 RAM，调用 Init / EraseSector / ProgramPage / UnInit
    │   ├── flash_programmer.* # 按写入单位缓冲数据再编程（管理后台烧录文件也用它按扇区擦除）
    │   ├── flash_loader.* # GDB load 和管理后台：增量烧录，按扇区比对现有内容，只擦写有变化的扇区
    │   └── probe.*        # 调试器：连接 / 重连目标、复位、共享锁、给管理后台的状态
    ├── gdb/
    │   ├── gdb_connection.* # GDB 远程协议的数据包收发：校验和、+/- 应答、no-ack 模式、Ctrl-C、转义
    │   └── gdb_server.*   # GDB 命令：寄存器、内存、断点、继续 / 单步、target.xml、memory-map、vFlash、monitor
    ├── rtt/
    │   └── rtt_server.*   # RTT：查找控制块、轮询上行缓冲区、写入下行缓冲区、缓存上行输出给管理后台
    ├── uart/
    │   └── uart_bridge.*  # 串口透传：UART1 ↔ TCP / USB 虚拟串口，缓存收到的内容给管理后台
    ├── usb/
    │   ├── cmsis_dap.*    # CMSIS-DAP 命令处理（与传输方式无关）
    │   └── usb_dap.*      # TinyUSB：USB 描述符（CMSIS-DAP + CDC 虚拟串口复合设备）、MS OS 2.0、收发包任务
    ├── network/
    │   ├── wifi_service.* # Wi-Fi 连接（扫描 → 连接最强的已保存 Wi-Fi → 重试）+ 配网热点 / 设备热点切换
    │   ├── wifi_store.*   # 已保存的 Wi-Fi（NVS namespace `wifi`）
    │   ├── config_portal.* # 配网页面（/setup，config_portal.html，挂在管理后台的服务器上）+ 强制门户跳转
    │   ├── dns_server.*   # 热点的 DNS：配网热点把所有域名解析到 192.168.4.1，设备热点只解析本机名称
    │   └── elaphure_link.* # 无线 CMSIS-DAP：elaphureLink 握手，从 TCP 字节流里拆出完整的 DAP 命令处理
    ├── web/
    │   ├── web_server.*   # 管理后台 HTTP 服务 + OTA + FLM 算法管理 + 烧录 hex / bin
    │   ├── http_utils.*   # JSON 请求 / 响应工具（管理后台与配网页面共用）
    │   └── admin.html     # 管理后台页面（编译时嵌入固件）
    └── peripherals/
        └── button.*       # 按键封装
```

## 接线

| ESP32-S3 | 目标板 | 说明 |
|---|---|---|
| GPIO4 | SWCLK | |
| GPIO5 | SWDIO | 内部已上拉 |
| GPIO6 | NRST | 可选，开漏输出。复位后检查 DHCSR.S_RESET_ST，NRST 没接或没起作用时自动改用 AIRCR.SYSRESETREQ |
| GND | GND | **必须共地** |
| GPIO17 | RX | 可选，串口透传：ESP32 发送 → 目标接收 |
| GPIO18 | TX | 可选，串口透传：目标发送 → ESP32 接收，内部已上拉 |

引脚和驱动强度可在 `menuconfig > GDB Server Configuration > SWD` 中修改，串口透传的引脚、端口和默认波特率在 `UART bridge` 中（不需要时可以关闭）。其他芯片的默认引脚：

| 芯片 | SWCLK / SWDIO / NRST | 串口透传 TX / RX | BOOT 按键 |
|---|---|---|---|
| ESP32-S3 | GPIO4 / 5 / 6 | GPIO17 / 18 | GPIO0 |
| ESP32 | GPIO4 / 5 / **25** | GPIO26 / 27 | GPIO0 |
| ESP32-S2 / S31 | GPIO4 / 5 / 6 | GPIO3 / 2 | GPIO0 / GPIO61 |
| ESP32-C3 / C6 / C61 | GPIO4 / 5 / 6 | GPIO3 / 2 | GPIO9 |
| ESP32-C5 | GPIO4 / 5 / 6 | GPIO**23** / **24** | GPIO28 |

ESP32 的 GPIO6~11 接模组内部的 Flash，所以 NRST 改用 GPIO25；ESP32-C5 的 GPIO2 / GPIO3 是启动配置（strapping）引脚，所以串口透传改用 GPIO23 / GPIO24。

> **驱动强度**：ESP32 默认的 GPIO 驱动（约 20 mA）边沿很陡，在杜邦线上会振铃，有的目标会把振铃当成额外的 SWCLK 边沿而失去同步（表现为校验错、无应答，目标运行时更明显）。实测一颗兼容 STM32F072：驱动强度 2 时 2~15% 的传输出错，3 时全部出错，0 和 1 在所有时钟下都没有错误。所以默认用 1（约 10 mA），连线很长或频繁出错时再试 0。

两边都是 3.3V 电平，可以直接相连；1.8V 的目标需要加电平转换。ESP32 和目标板分别供电时，先给目标上电，或者用 `monitor connect` 重新连接。

## 编译烧录

需要 ESP-IDF v6.1 及以上。ESP32-S31 在 v6.1 中还是预览目标，要用 `idf.py --preview set-target esp32s31`。已在 ESP-IDF v6.1 + ESP32-S3（16 MB Flash，8 MB PSRAM）上实测，其他芯片只验证了能编译，目标是一颗兼容 STM32F072 的芯片（Cortex-M0+，DEV_ID 0x448），见文末[实测](#实测)。

```bash
idf.py set-target esp32s3
idf.py menuconfig              # 可选：GDB Server Configuration
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

> 修改 `sdkconfig.defaults` 后需要删除 `sdkconfig` 或重新 `set-target` 才会生效。

分区表（固件约 1.5~1.7MB），都有 2MB 的 `flm` 分区存放上传的 FLM 烧录算法：

| 分区表 | 内容 |
|---|---|
| `partitions/4m.csv` | 一个约 2MB 的应用分区 + `flm`，**没有 OTA**（FLM 比 OTA 更有用）：只能用串口升级 |
| `partitions/8m.csv` | 两个约 3MB 的 OTA 分区 + `flm` |
| `partitions/16m.csv` | 两个约 4MB 的 OTA 分区 + `flm` |

默认配置：ESP32-S3 按 16MB Flash、八线 PSRAM（N16R8），ESP32-S31 按 16MB Flash、八线 PSRAM；ESP32 / S2 / C3 / C5 / C6 / C61 按 4MB Flash（这几种芯片有 4MB 的模组，4MB 版本在更大的 Flash 上也能用）。支持 PSRAM 的芯片都开了 PSRAM（C3 / C6 不支持），容量自动识别，没有 PSRAM 的模组也能运行。ESP32-S3 的 PSRAM 只能编译时选四线（R2 型号）或八线（R8 / R16 型号），选错了 PSRAM 用不上，但固件照常运行。其他组合在 menuconfig 中改 Flash 大小、分区表和 PSRAM 模式。

不想自己编译的话，[Releases](https://github.com/xiaohuangtx/gdb-server-esp32/releases) 里有编好的固件，覆盖各芯片官方模组的 Flash / PSRAM 组合，发行说明里列了每个文件适用的模组。文件名形如 `gdb-server-esp32-v0.1.0-esp32s3-full-16m-octal.bin`：`full` 含 bootloader 和分区表，用串口烧到 `0x0`；`ota` 在管理后台「固件升级」上传，要选和设备当前分区表相同的文件（4m 没有 OTA，不提供）；`4m` / `8m` / `16m` 是分区表，`quad` / `octal` 是 ESP32-S3 的 PSRAM 模式。

> 分区表只能用串口烧录（`idf.py flash`），OTA 升级不会更新它。从旧的 4MB / 8MB 分区表（没有 `flm`）升级过来的设备，要用串口烧一次完整固件才有 `flm` 分区。

> ESP32-S3 启用 USB CMSIS-DAP 后，原生 USB 口由 TinyUSB 接管，不再是 USB-Serial-JTAG，所以要通过开发板的 **UART 口**（CH343 / CP2102 等）烧录和看日志。只有原生 USB 口的板子：按住 BOOT 再复位进入下载模式后烧录，或者在 menuconfig 中关闭 `USB CMSIS-DAP`。ESP32-S2 本来就没有 USB-Serial-JTAG；ESP32-S31 的 USB OTG 和 USB-Serial-JTAG 是两组独立的引脚，互不影响。

## 使用

1. **配网**：首次启动设备会开启热点 `GDB-XXXXXX`（XXXXXX 为 MAC 地址后 3 字节）。手机连上后一般会自动弹出配网页面，没弹出就打开 `http://192.168.4.1/setup`。之后长按 BOOT 键可以重新配网。配网热点上管理后台（`http://192.168.4.1/` 或 `gdb-xxxxxx.local`）和调试端口也能用，不配网也可以先连热点调试。已保存的 Wi-Fi 都连不上时设备会自己开热点，见[没有 Wi-Fi 时](#没有-wi-fi-时)。
2. **找到设备**：串口日志或管理后台会显示主机名，默认由 MAC 地址生成，例如 `gdb-a1b2c3.local`，可以在管理后台「设置」页改成自定义名称（如 `stm32-lab.local`）。下文都用这个名字，mDNS 不可用时换成 IP 地址。
3. **GDB 调试**：

```bash
arm-none-eabi-gdb build/firmware.elf
(gdb) target extended-remote gdb-a1b2c3.local:3333
(gdb) monitor reset halt
(gdb) load
(gdb) break main
(gdb) continue
```

   GDB 连接时会暂停目标；断开或 `detach` 时会清除断点、观察点，让目标继续运行。

4. **只烧录不调试**：

```bash
arm-none-eabi-gdb -batch -ex "target extended-remote gdb-a1b2c3.local:3333" \
  -ex "monitor reset halt" -ex load -ex "monitor reset" build/firmware.elf
```

5. **RTT 日志**：

```bash
nc gdb-a1b2c3.local 19021
```

   收到的是上行通道 0 的输出，键入的内容写入下行通道 0。默认在 `0x20000000` 起 64KB 内查找控制块，RAM 不在这里时用 `monitor rtt <起始地址> <长度>` 或管理后台修改（重启后恢复 menuconfig 的默认值）。

   也可以打开管理后台的「RTT」页：按文本或十六进制查看输出（每行带浏览器收到的时间），发送文本或十六进制到下行通道 0。停留在这一页时 ESP32 会读取目标（不需要 `nc`），离开约 15 秒后停止。收到的输出缓存在 ESP32 内存中（有 PSRAM 时 32KB，否则 4KB），可以下载。

   目标用 `SEGGER_RTT_SetTerminal()` / `SEGGER_RTT_TerminalOut()` 输出到虚拟终端时，「RTT」页和 J-Link RTT Viewer 一样按终端分开显示：「全部」里每行前面标出终端号（如 `1>`），也可以切到单个终端查看和下载。`nc` 收到的仍是原始数据（带 `0xFF` 加终端号的切换标记），和 J-Link 的 RTT telnet 端口一致。

6. **目标串口**：

```bash
nc gdb-a1b2c3.local 19022
```

   ESP32 的 GPIO17 接目标 RX、GPIO18 接目标 TX，默认 115200 8N1，在管理后台「串口」页修改波特率（可从列表选择，或选「自定义」输入 300~5000000）、数据位（5~8）、校验（无 / 奇 / 偶）、停止位（1 / 1.5 / 2），保存在 NVS。收到的内容转发给客户端，键入的内容从 TX 发出；`nc` 发送的是原始字节，不要用 `telnet`（会夹带协商字节）。

   也可以用 USB：接上原生 USB 口后电脑上会多出一个串口（macOS `/dev/cu.usbmodemXXXX`，Linux `/dev/ttyACMx`，Windows 的 COM 口，Win10 起免驱），用任何串口工具打开即可，见 [USB 虚拟串口](#usb-虚拟串口)。Wi-Fi、USB、管理后台三处收到的是同一份数据，都能发送。

   目标串口收到的内容一直缓存在 ESP32 内存中（有 PSRAM 时 32KB，否则 4KB），没有客户端连接时也不丢，管理后台「串口」页可以查看和下载，也能发送一行文本（可选追加 CR LF / LF / CR）或十六进制字节（例如 `05 10`）。查看时可以选「文本」或「十六进制」显示：目标发的是二进制数据（协议帧等）时用十六进制，不会出现乱码，下载得到的是原始字节（`.bin`）；修改波特率等设置的位置在两种显示里都有标记。「超时换行」：收到数据前线路空闲超过这个时间（默认 100 ms，0 为不换行，保存在 NVS）就另起一行，不带换行符的输出也能一条一行；十六进制显示时就是按包显示，每包从新的一行开始。空闲时间由设备在收到数据时记录（精度约 10 ms），改了这个值后已经显示的内容也按新值重新分行。只有一个客户端，新连接会替换旧连接；网络一时发不出去的数据先缓存（有 PSRAM 时 64 KB，否则 8 KB），缓存满了多出的部分只对这个客户端丢弃，不影响 USB 虚拟串口和管理后台；客户端 5 秒一点数据都收不下就断开它。

7. **VS Code（Cortex-Debug）**：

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

   `liveWatch` 让 Cortex-Debug 再开一个 GDB 连到同一端口，作为只读监视连接，在目标运行时读取「Live Watch」视图里的变量。Cortex-Debug 会提示 external 类型未正式支持 Live Watch，可以忽略。

   装了 [VS Code 插件](../tools/vscode/README.md) 时，`launch.json` 里写 `"type": "gdb-esp32"` 即可，插件会换成上面这样的配置并填好调试器的地址；烧录、RTT / 串口终端、故障分析也在插件里。

### USB CMSIS-DAP

把开发板的原生 USB 口（ESP32-S3 / S2 为 GPIO19 / GPIO20，ESP32-S31 为专用的高速 USB OTG 引脚）接到电脑，会识别为 `GDB-XXXXXX CMSIS-DAP`：

```bash
# OpenOCD
openocd -f interface/cmsis-dap.cfg -c "adapter speed 2000" -f target/stm32f0x.cfg
# pyOCD
pyocd list
pyocd flash -t stm32f072rb firmware.hex
# probe-rs
probe-rs run --chip STM32F072RBTx firmware.elf
```

- 只支持 SWD（没有 JTAG、SWO）
- USB 主机发出连接以外的命令后，GDB 和 RTT 会暂停访问目标，直到主机执行 `DAP_Disconnect`，或者 3 秒没有新命令。之后 GDB 和 RTT 会重新连接目标
- 和 elaphureLink 同一时刻只能有一个在用：一个在用时，另一个的命令会被拒绝（`DAP_Connect` 返回失败），等前一个结束
- 默认 VID / PID 为 `0x303A:0x4010`（Espressif VID 下 TinyUSB 的测试 PID），开发用没问题；做成产品时，到 Espressif 免费申请一个 PID，在 menuconfig 中修改

### USB 虚拟串口

启用串口透传时（默认），USB 设备是复合设备：CMSIS-DAP（接口 0）加一个 CDC 虚拟串口（接口 1、2），电脑上同时出现调试器和串口。虚拟串口只接 ESP32 的 UART1，不访问 SWD，所以 OpenOCD / pyOCD 调试的同时可以照常收发串口。

- **波特率等设置**：和普通 USB 转串口一样，电脑串口工具设置的波特率、数据位（5~8）、校验（无 / 奇 / 偶）、停止位（1 / 1.5 / 2）会应用到目标串口，但不保存；管理后台「串口」页的设置会保存，重启后仍然有效。两边以最后一次设置为准，管理后台显示当前的设置。不支持 Mark / Space 校验（按无校验处理）
- **流控**：电脑发得比串口快时，USB 会让电脑等待，不丢数据。目标发来的数据：没有程序打开串口时只保留最近的 4 KB（打开串口时会先收到这部分）；打开了但电脑来不及读时，多出的部分丢弃，不会拖慢 Wi-Fi 和管理后台；反过来 Wi-Fi 客户端收得慢也不会拖慢 USB 虚拟串口
- **DTR / RTS** 不接任何引脚（打开串口不会复位目标）
- **Linux**：ModemManager 可能会探测新出现的 `ttyACM` 并发送 AT 命令（目标会收到），不需要时加 udev 规则 `ENV{ID_MM_DEVICE_IGNORE}="1"` 或停用 ModemManager；以默认设置打开串口（例如直接 `cat /dev/ttyACM0`）会把波特率改成 9600，先用 `stty -F /dev/ttyACM0 115200` 或串口工具设置
- **Windows**：从没有虚拟串口的旧固件升级后，设备版本号从 1.00 变成 2.00，Windows 会按新设备重新识别。如果调试器或串口仍然没有出现，在设备管理器里卸载这个设备（勾选删除驱动）后重新插入
- 不需要虚拟串口时在 menuconfig `UART bridge` 中关闭 `Also as a serial port on the native USB port`，USB 设备变回只有 CMSIS-DAP

### elaphureLink（无线 CMSIS-DAP）

设备在 TCP 3240 端口提供 elaphureLink 协议的 CMSIS-DAP，不接 USB 也能用 Keil 等只认 CMSIS-DAP 的工具调试：

- **Keil MDK**：在 Windows 上运行 elaphureLink 代理（windowsair/elaphureLink），填设备的 IP 地址连接，之后在 Keil 的 Debug 设置里选 CMSIS-DAP 调试器
- **OpenOCD**：用支持 elaphureLink 的版本（windowsair/openocd-elaphurelink，官方版没有这个后端）：

```bash
openocd -c "adapter driver cmsis-dap" -c "cmsis-dap backend elaphurelink" \
  -c "cmsis-dap elaphurelink addr 192.168.1.50" -f target/stm32f0x.cfg
```

- **pyOCD**：官方版不支持，需要第三方的 elaphureLink 插件

说明：

- 连接后先交换 12 字节的握手，之后传的都是标准 CMSIS-DAP 命令。设备从收到的字节流里按命令格式拆出完整的命令依次处理，一个 TCP 包里有多条命令、或者一条命令分在两个包里都可以；同一批到达的命令，回应一起发回
- 包大小报 1400 字节（USB 是 64 字节）：Wi-Fi 上每次往返要几毫秒，包越大往返越少。即便如此，下载和单步仍比 USB 慢。elaphureLink 的 Keil 驱动不看设备报的包大小，固定按 1400 字节组包（读代码一次读 1 KB），回应也必须装进一个 TCP 包，所以不能比这个小，也不能超过 TCP MSS（1440）
- 主机发出第一条访问目标的命令后，GDB 和 RTT 暂停访问目标，直到主机执行 `DAP_Disconnect` 或者断开连接（不像 USB 那样 3 秒没命令就恢复，因为 Keil 停在断点时可能很久不发命令）。Wi-Fi 断线没有正常断开时，约 25 秒后（TCP keepalive）才释放
- 和 USB CMSIS-DAP 同一时刻只能有一个在用，后来的那个的命令会被拒绝
- 只接受一个客户端，新连接会替换旧连接。协议本身没有密码，谁能连接由[访问控制](#访问控制)决定
- 只用 GDB / Cortex-Debug 时不需要它：GDB server 本身就是无线的，而且烧录、断点都在 ESP32 上完成，比走 elaphureLink 快
- 不需要时在 menuconfig `elaphureLink (CMSIS-DAP over Wi-Fi)` 中关闭

### monitor 命令

| 命令 | 作用 |
|---|---|
| `monitor reset [halt\|run]` | 复位目标，`halt` 停在复位向量（有 NRST 时拉低 NRST，否则用 SYSRESETREQ） |
| `monitor halt` | 暂停内核 |
| `monitor speed [kHz]` | 查看 / 设置 SWD 时钟，保存到 NVS；`0` 为尽可能快 |
| `monitor info` | IDCODE、内核、断点 / 观察点数量、Flash 驱动 |
| `monitor connect` | 重新连接目标（例如目标重新上电后） |
| `monitor rtt [start size]` | 查看 / 设置 RTT 控制块搜索范围 |
| `monitor incremental [on\|off]` | 查看 / 设置增量烧录（默认 on），保存到 NVS |
| `monitor fault` | 分析目标为什么进了故障处理（HardFault 等），见[故障分析](#故障分析) |
| `monitor faultcatch [on\|off]` | 查看 / 设置发生故障时是否暂停（默认 on），保存到 NVS |

> `monitor reset` 后 GDB 不知道寄存器已经变了，显示的可能还是旧值；`continue` 一次或执行 `flushregs` 即可。

### 端口

| 端口 | 用途 |
|---|---|
| 3333 | GDB server（和 OpenOCD 默认端口相同） |
| 19021 | RTT 通道 0 |
| 19022 | 目标串口透传 |
| 3240 | elaphureLink（无线 CMSIS-DAP） |
| 80 | 管理后台 |

端口可在 menuconfig 中修改。RTT、串口透传和 elaphureLink 各只接受一个客户端，新连接会替换旧连接（例如 Wi-Fi 断线后残留的旧连接）。GDB 除了控制连接，最多再接受 2 个只读监视连接，再多时关闭最早的监视连接。

### 没有 Wi-Fi 时

在没有路由器的地方（客户现场、产线、户外），设备会自己开热点，电脑直接连设备调试：

- **什么时候开**：已保存的 Wi-Fi 一个都扫不到时，开机约 15 秒（连续两次扫描都没找到）开启热点；扫得到但连不上（比如密码改了）时，等 60 秒；用着用着断线、60 秒内没连回来，也会开启。热点名称和配网热点一样，是 `GDB-XXXXXX`
- **怎么用**：电脑连上热点后，GDB、RTT、串口透传、elaphureLink、管理后台都和连路由器时一样用，地址还是 `gdb-xxxxxx.local`（mDNS 在热点上也能用），也可以用 `192.168.4.1`。skill 不用改
- **不影响电脑上网**：热点不提供上网，也不把自己设成网关，DNS 只解析设备自己的名称。电脑同时插着网线或连着手机 USB 共享时，照常通过它们上网；不会弹出"登录网络"窗口。手机连上会提示"此网络无法访问互联网"，选保持连接即可
- **热点密码**：在管理后台「Wi-Fi」页设置（8~63 个英文字母、数字或英文符号），下次开启热点时生效；默认值可以在 menuconfig 的 `Default hotspot password` 里设置。**没设密码时热点是开放的**，附近的人都能连上并读写目标芯片，建议设置热点密码，或者设置管理密码配合[访问控制](#访问控制)（在热点上登录管理后台的电脑才能连调试端口）。首次配网和长按 BOOT 键打开的配网热点始终没有密码，忘记热点密码时可以用它重新配网
- **什么时候关**：有设备连着热点时不会关，调试不会被打断；没人连时每 10 秒扫描一次，发现已保存的 Wi-Fi 就关掉热点，回去连它。也可以在管理后台「Wi-Fi」页点「关闭热点，连接已保存的 Wi-Fi」。热点关掉后如果还是连不上，热点会再次开启，并且至少保持 1 分钟才会再次自动关闭（之后依次 2、4……最长 10 分钟），避免反复切换
- **信道**：从 1 / 6 / 11 里选最近一次扫描看到最空闲的那个。有设备连着热点时不做后台扫描（扫描会让无线电暂时离开热点的信道，GDB 和 RTT 会卡一下）
- 不想等热点、或者经常在固定的地方用：把手机热点也存成一个 Wi-Fi，电脑也连手机热点，效果一样，电脑还能上网

### 访问控制

GDB、RTT、串口透传、elaphureLink 的协议本身都没有密码，GDB、`nc`、Keil 也不会发送密码，所以由设备按来源决定接不接受连接。在管理后台「设置」页的「访问控制」中设置：

- **没有设置管理密码（默认）**：不拦截，局域网内都能连接，和以前一样
- **设置了管理密码**：调试端口只接受
  - **白名单**里的电脑，不用登录。每行一个：IP 地址、网段（如 `192.168.1.0/24`）、IPv6 地址（可带前缀长度）或 MAC 地址，最多 32 条。页面上有「把本机加入白名单」按钮
  - **登录过管理后台**的电脑：用浏览器打开管理后台并登录，这台电脑就放行 8 小时（时长可设，1~720 小时），开着页面时一直续期。设置密码的那台电脑立即放行
- **开放的服务**：不用的服务可以单独关闭（有没有密码都有效），关闭后连接一律拒绝。串口透传的开关只管网络端口，USB 虚拟串口和后台「串口」页不受影响

细节：

- **按 MAC 识别同一台电脑**：在管理后台登录时，设备记下这台电脑的 IP，也记下 IP 对应的 MAC 地址。macOS 等系统用 `.local` 主机名时，浏览器可能走 IPv6、GDB 却走 IPv4（或反过来），按 MAC 识别后都能放行。白名单写 MAC 地址也是同样效果。MAC 只在同一局域网内看得到，跨路由器的连接只能按 IP 匹配
- **什么时候断开已有连接**：撤销放行、修改白名单、关闭服务、设置密码之后，不再允许的已有连接会立即断开。放行时间到期**不会**断开正在用的连接（比如调试到一半），只是之后的新连接不再接受
- **被拒绝的连接**：设备日志记录被拒绝的连接（同一来源 10 秒内只记一次），「访问控制」里列出最近 16 个，包括来源 IP、MAC、服务和次数；对方看到的是连接刚建立就被关闭
- **放行列表只存在内存里**：本设备重启后清空，重新登录后台即可
- **防护的边界**：只能挡住"随便连上来"的情况。局域网里能伪造 IP / MAC 的人、和你共用同一个出口 IP 的设备（例如在 NAT 后面）挡不住。管理后台是 HTTP，密码在网络上明文传输。需要更严格的隔离时，把设备放进单独的网络（VLAN、单独的路由器）
- 管理后台（80 端口）不受这些规则限制，它本身就要求密码

### 上传 FLM 烧录算法

内置驱动之外的芯片，用芯片厂商 CMSIS-Pack（`.pack`，就是 zip）里 `Flash/` 目录下的 `.FLM` 文件烧录，Keil 装过 Pack 的话在 `Keil_v5/Packs/<厂商>/<系列>_DFP/<版本>/CMSIS/Flash/`（或 `Keil_v5/ARM/Flash/`）。

1. 管理后台「Flash 算法」页选择 `.FLM`，页面会解析并显示 Flash 地址、大小、扇区和算法需要的 RAM
2. 填写目标 **RAM 起始地址和大小**：算法代码、一页数据缓冲和栈都放在这里，烧录时这段 RAM 会被覆盖。至少要页面上提示的大小，多出的部分用作栈
3. 连着目标上传时，默认勾选「上传后绑定当前连接的芯片」：设备读出这颗芯片的特征存成算法的一条规则，以后连上同样的芯片就自动用它，不用手填
4. 上传后立即生效；已经连着的 GDB 要重新连接，才能拿到新的 Flash 布局（memory-map）

调试器里已经有相同的算法（代码、Flash 参数（含扇区表、超时、擦除值）和 RAM 都一样，不看名称）时，上传前会提示：确定就不再存一份，把当前芯片绑定到已有的那个、表单里的手动规则加到它上面；取消则照常另存一份。`gdbs.py flm` 和 Keil 插件也按同样的条件认出已有的算法，只绑定不重复上传，所以在管理后台改名不影响以后复用。

**芯片特征**由设备自己读：CPUID（内核型号）、CoreSight ROM 表的厂商和零件号，以及 STM32 式的 ID 寄存器（DBGMCU_IDCODE 的 DEV_ID：Cortex-M0 / M0+ 试 `0x40015800`、`0xE0042000`，其他内核试 `0xE0042000`、`0xE0044000`、`0x5C001000`，读两次一致才算）。GD32、PY32、AT32 等兼容 STM32 的芯片也有这个寄存器；没有的芯片只能按内核和 ROM 表区分，同内核的两款芯片可能分不开，这时用手动规则。同系列不同容量的芯片 ID 往往相同，分不开。

**Flash 范围按算法，不按型号截短**：从 `.pack` 选了容量较小的型号时，存下的仍是算法完整的范围（`STM32F4xx_1024.FLM` 就是 1 MB），因为绑定按芯片特征匹配，同一个特征的大容量型号也要能用这个算法；页面另外显示这个型号的容量供核对。连上芯片时设备按扇区二分查找调试口能读到哪里（只读、不停核，一般不到 1 ms），能读到的比算法小时，`monitor info` 和概览页会显示出来，「整片擦除」在 FLM 没有 EraseChip 时也只擦到这里（否则算法在不存在的扇区上报错或超时）。GDB 的 memory-map 和烧录范围仍按算法完整的范围：有的芯片读擦除过的页（ECC）或保护区也会出错，读不到不一定是到头了，所以探测结果只用在估小了也没坏处的地方；边界上下抽查不一致时（中间夹着读不了的区域）不采用。

**规则**：一个算法最多 16 条，芯片命中任意一条就用它。多颗芯片共用一个算法时，连上每颗芯片后在列表里点「绑定当前芯片」。一颗芯片只绑定在一个算法上，绑定到新算法时自动从旧算法移除。也可以手动添加规则：连接时读取一个寄存器，`(值 & 掩码) == 设定值` 就算命中，例如 STM32 的 DEV_ID（掩码 `0xFFF`）：F0 / G0 / L0 在 `0x40015800`，F1 / F2 / F3 / F4 / F7 / L1 / L4 等在 `0xE0042000`，H7 在 `0x5C001000`，可以用一条规则覆盖整个系列。

连接目标时按这个顺序选择驱动：

1. **强制使用**的算法
2. 绑定了这颗芯片的算法，然后是手动规则命中的算法（绑定的更具体，优先）
3. 指定为**默认**的算法
4. 内置驱动
5. 第一个没有规则的算法

第 3、5 步先只读检查算法的 Flash 起始地址和 RAM 区域在芯片上能不能读，读不了就跳过（能分开 Flash 地址或 RAM 布局不同的芯片）。

所以只调一种芯片时，上传一个算法就够了；同一种芯片想用 FLM 代替内置驱动，就绑定芯片、指定为默认或者强制使用。没有指定默认时，没有规则的算法只用在内置驱动不支持的芯片上。`monitor info` 的 Flash 一行显示当前用的驱动，FLM 的名字后面带 `(FLM)`；设备日志的 `Chip:` 一行是读到的芯片特征。旧固件上传的算法（单条匹配规则）会自动转换成新格式，规则保留。

烧录时设备把算法和一个 BKPT 返回地址写进目标 RAM，按 CMSIS 的顺序调用 `Init(1)` → `EraseSector`… → `UnInit(1)` → `Init(2)` → `ProgramPage`… → `UnInit(2)`，每次调用前关中断（PRIMASK）、用这段 RAM 末尾作栈；`load` 结束后恢复内核寄存器。每页编程后读回校验，所以 Flash 要能直接读（片外 SPI Flash 要映射到地址空间）。超时取 FLM 里的 `toProg` / `toErase` 的两倍。

最多存 32 个算法，每个算法（代码 + 扇区表）不超过 64 KB。

### 在管理后台烧录 hex / bin

不开 GDB 也能烧录：管理后台「烧录」页选择本地的 `.hex`（Intel HEX）或 `.bin` 文件，再选 Flash 算法，点「开始烧录」。

- **Flash 算法**：「自动」用目标当前的烧录驱动（内置驱动或按规则选中的 FLM，和 GDB `load` 用的一样）；也可以手动选一个已上传的 FLM，只用于这一次烧录，不改变目标的绑定
- **`.bin`** 不含地址，要填烧录起始地址，默认是所选算法的 Flash 起始地址；**`.hex`** 按文件里的地址烧录，有间隔的数据分段写入（最多 256 段）
- 默认**增量烧录**：没变的扇区不擦不写，见[增量烧录](#增量烧录)；关掉后每次都擦写文件用到的全部扇区
- 默认只擦除文件用到的扇区，其余内容保留；勾选「整片擦除」则擦除整个 Flash（FLM 有 `EraseChip` 时用它）
- 烧录前先复位并暂停目标，每页写入后读回校验；默认烧录完成后复位运行
- 点「开始烧录」（不再弹确认框）后设备反复检测目标，连上并连续两次检测成功后自动开始，适合先点开始、再用探针顶住烧录口的用法；目标已经连着时立即开始，等待中可以停止
- **连续烧录**：烧完一片（或失败）后，要先检测到它被取下（SWD 连续两次无响应），再等下一片连上自动烧录，页面统计成功 / 失败 / 跳过的片数。新连上的芯片和上一片是同一颗（松开又顶上、或者芯片休眠一阵没响应）时跳过不烧：STM32F0 / F1 / F3 及兼容芯片按 96 位唯一 ID 判断；其他芯片按 4 KB 块比对 Flash 的 CRC，和文件完全一致就当作同一片，空片或其他内容在第一个块就比出不同，几乎不耗时
- **读保护**：可选烧录前解除、烧录后开启，见[读保护](#读保护stm32f0--f1--f3-及兼容芯片)
- 文件在浏览器里解析，设备边接收边烧录，不需要把整个文件放进 ESP32 内存。GDB 连接时不能在这里烧录；烧录期间 RTT 和 GDB 只读监视连接暂停访问目标，管理后台也不响应其他请求。页面上的进度由设备通过 WebSocket 报告，是已写入并校验的数据量

### 读保护（STM32F0 / F1 / F3 及兼容芯片）

芯片开了读保护（RDP Level 1）时调试口还能连上，但 Flash 读不出、擦不掉也写不进。概览页显示当前芯片的读保护等级；「烧录」页有两个选项：

- **烧录前解除读保护**：芯片是 Level 1 时先解除再烧录；不勾选时遇到 Level 1 直接报错。解除时芯片自己擦除整片 Flash（读保护的作用就是这个）
- **烧录后开启读保护**：烧录并校验完后写入 Level 1。开启后调试器连着时目标不能从 Flash 运行，所以不再复位运行；取下、重新上电后正常运行

规则：

- 只支持 STM32F0 / F1 / F3 和报告相同 DEV_ID 的兼容芯片（APM32、GD32 等）。其他芯片勾选「开启读保护」会报错，不写任何东西
- 「无保护」的值：F0 / F3（含 APM32F0 等兼容芯片）是 0xAA；F1（ST 原厂和 GD32F10x、APM32F1 等兼容芯片）是 0xA5。F0 / F3 重新加载后仍是 Level 1 就换另一个再试；F1 不能重新加载，按 0xA5 写入
- 开启时 RDP 写 0xBB（对两种约定都是 Level 1），USER、DATA0 / DATA1、写保护（WRP）原样保留；解除时 USER、DATA 保留，WRP 清除
- 从不写 0xCC（Level 2，永久锁死）；0xAA、0xA5、0xBB 的 bit 5 都是 1，编程只会把 1 写成 0，写到一半断电也不会变成 0xCC（此时芯片是 Level 1，可以再解除）。Level 2 的芯片调试口已关闭，无法解除
- F0 / F3 由设备触发重新加载选项字节，立即生效并确认；F1 没有这个功能，要给目标重新上电才生效
- 连续烧录时按芯片的 96 位唯一 ID 判断是不是同一片，开了读保护也能读，所以「开启读保护」和「解除读保护」一起勾选时，刚烧好并加了保护的那片不会被当成新芯片再解除、再烧一遍

### 烧录速度

内置驱动编程时把一个 140 字节的小程序放到目标 RAM `0x20000000` 起的 2.6 KB 里运行（会覆盖这段 RAM，和 FLM 一样；寄存器在烧录结束后恢复）。设备通过 SWD 往 RAM 里的环形缓冲区连续写数据，小程序一边取一边按控制器的写入单位（F0/F1/F3 半字、F2/F4/F7 字、L4/G0/G4/C0 双字）写 Flash，每次查 BSY 和错误位，同时喂独立看门狗。SWD 传输和 Flash 编程同时进行，不再按固定时间等待。写完读回校验；F2/F4/F7、L4/G0/G4/C0 会先清空 Flash 的指令 / 数据缓存（ART），免得读到旧内容。擦除仍由设备直接写寄存器。日志里会打印 `Flash done: N bytes in X ms (Y KB/s)`。

F0 / F1 / F3 上小程序跑不起来时（例如 RAM 异常），退回旧方式：通过调试口连续写半字，每个半字之间留 50 µs 的 SWD 空闲时钟（原版 STM32 编程时会让总线等待，有的兼容芯片不会，写得太快会被丢掉），写完读回校验，没写进去的半字逐个补写。

识别和限制：
- F2/F4/F7 用 PSIZE x32 编程和擦除，要求供电 2.7 V 以上；F42x/43x/469/479 的双 Bank（2 MB，或 1 MB 开了 DB1M）按 Bank 2 扇区号加 0x10 擦除；F76x/77x 只支持单 Bank 模式（出厂默认）
- L4/L4+/G0B/G4 按选项字节判断单 / 双 Bank 和页大小；G47x/48x 容量不满 512 KB 又是双 Bank 时两个 Bank 地址不连续，不支持
- WB / WL（有 CPU2 和安全区）、L0 / L1、L5 / U5、H7 没有内置驱动，用 FLM

改用 RAM 小程序之前（逐个半字直写）的实测，48 KB 应用：Wi-Fi GDB `load` 约 4.5 s（约 11 KB/s，含擦除和校验）；USB 上 OpenOCD（用 RAM 里的烧录算法）约 1 s。

OpenOCD 连兼容芯片时，DPIDR 可能和原版不同（例如 0x0BC11477），先覆盖期望值：

```bash
openocd -f interface/cmsis-dap.cfg -c "transport select swd" -c "set CPUTAPID 0x0bc11477" \
  -f target/stm32f0x.cfg -c "adapter speed 4000" -c "program firmware.hex verify reset exit"
```

### 增量烧录

调试时常常反复 `load`（Cortex-Debug 每次启动都会 `load`），而两次之间固件往往没变或只改了一点，所以 GDB `load` 默认增量烧录：

- GDB 要求擦除的扇区先不擦。收到一个扇区的全部数据后，读出 Flash 里的现有内容比对（扇区里 GDB 没写的部分应为擦除值），一样就跳过，不一样才擦除并写入这个扇区
- 读比擦写快得多：没变的扇区只需要读一遍；变了的扇区通常第一个 1 KB 就比出不同，几乎不多花时间
- GDB 要求擦除、但没有写数据的扇区：已经是空的就跳过，否则擦除。结果和全部擦写完全一样
- 设备日志里会打印 `N of M sectors unchanged, left alone`。GDB 显示的 `Transfer rate` 按它发送的数据量计算，跳过的扇区也算在内，所以会显得很快
- 扇区太大（超过 256 KB），或者内存放不下一个扇区（没有 PSRAM 时大扇区可能放不下）时，这个扇区按原来的方式先擦后写
- 想要每次都完整擦写（例如怀疑 Flash 内容有问题），用 `monitor incremental off`，设置保存在 NVS 里

管理后台「烧录」页用同样的方法，由页面上的「增量烧录」开关控制（默认打开），不受 `monitor incremental` 影响；勾选「整片擦除」时不起作用。

### 故障分析

**GDB 连接时**，目标一发生故障就暂停：设备在 DEMCR 中打开向量捕获（M0 / M0+ / M23 只有 HardFault；M3 及以上还有 MemManage、BusFault、UsageFault 和异常进入 / 返回时的故障），内核在压完栈、还没执行故障处理函数第一条指令时停下，所有寄存器都还是出错时的值。GDB 收到 SIGSEGV，控制台先打印分析结果：

```
*** HardFault ***
Faulting code (Thread, main stack):
  pc 0x08005a3c  lr 0x08005a11  sp 0x20001f80  xpsr 0x01000000
  r0 0x20000102  r1 0x00000007  r2 0x00000002  r3 0x00000003  r12 0x0000000c
  instruction at pc: str r1, [r0, #4]
Causes:
  - Unaligned 4-byte access to 0x20000106
"bt" shows the call stack of the faulting code
```

GDB 认得异常栈帧，`bt` 会经过 `<signal handler called>` 回溯到出错的函数。Cortex-Debug 里表现为停在异常上。之后 `continue` 会进入固件自己的故障处理函数。

分析的内容：

- **M3 / M4 / M7 / M33 等**：逐位解释 CFSR、HFSR（精确 / 不精确总线错误、MPU 违规、未定义指令、非法状态、除零、非对齐、栈溢出、升级为 HardFault 等），有效时给出 MMFAR / BFAR 里的出错地址。非对齐访问没有地址寄存器：设备反汇编出错的指令（含 32 位的 LDR.W / STR.W、LDRD / STRD、LDM / STM、PUSH.W / POP.W、LDREX / STREX），用出错时的寄存器算出访问的地址
- **M0 / M0+（没有这些寄存器）**：读出压栈的 PC 处的指令，用出错时的寄存器算出访问的地址，判断是非对齐访问、访问不存在的地址、外设区的保留地址，还是写 Flash；M3 的 Thumb-2 代码跑在 M0 上会提示指令不存在
- **所有内核**：Thumb 位为 0（空函数指针、函数指针错误、向量表地址最低位没置 1）、PC 跑到不能执行或不存在的地址、栈帧读不到（栈溢出），以及向量表里的初始 SP 和相关异常的向量是否有效
- **Lockup**（M0 在 HardFault 里再出错，或复位时向量表有问题）：GDB 运行中目标锁死时，设备把它停下并按 SIGSEGV 报告

`monitor fault` 随时重新打印分析结果；不在故障处理中时说明这一点，M3 及以上还会列出之前的故障留下的 CFSR / HFSR 标志。少数固件会故意触发故障（例如 bootloader 访问可能不存在的地址来探测内存容量），这时用 `monitor faultcatch off` 关闭捕获。

**不连 GDB 时**，管理后台每次刷新状态会读一次 ICSR（目标运行时也能读），目标卡在故障处理函数里时状态显示为红色的「卡在 HardFault 中」。点「故障分析」，设备暂停目标、分析、再让它继续（它本来就卡在处理函数里），结果显示在「调试目标」卡片下方，附带查看出错源码行的 `addr2line` 命令。GDB 捕获的故障也会显示在这里。

点「故障分析」时目标不在故障中，且没有 GDB 连接，设备就开始**后台故障监测**：和 GDB 一样打开向量捕获，然后每 200 ms 读一次 DHCSR。内核因为进入故障处理函数停下（或者锁死）时，设备立即分析，结果和 GDB 捕获的一样准确（所有寄存器都是出错时的值），自动显示在卡片下方，来源标为「后台监测捕获」。之后内核**保持暂停在故障现场**，可以接上 GDB 查看调用栈；点「复位运行」重新开始，或者点「断开」让固件自己的故障处理函数继续执行。

监测期间按钮变成「停止监测」，「调试目标」卡片里显示监测状态。监测在以下情况结束：捕获到故障、GDB 连接（由 GDB 的 `monitor faultcatch` 设置接管）、CMSIS-DAP 主机（USB 或 elaphureLink）接管目标、目标连续 3 秒无响应（SWD 线拔掉、目标断电）、点「断开」或「停止监测」。监测开关不保存，设备重启后不会自动开启。

监测期间目标保持连接，不会 30 秒空闲后自动断开；目标复位或短暂掉电（3 秒内恢复）后，设备重新连接时会再次打开捕获。注意调试功能一直打开带来的影响：固件里的 `BKPT`（包括半主机调用）会让内核停下而不是进 HardFault，设备不会把它当成故障；低功耗模式下调试域保持供电，睡眠电流会偏大；停在故障现场时看门狗是否继续计数取决于芯片的 DBGMCU 设置，可能把目标复位，但分析结果在停下的那一刻已经保存。

不在故障发生的那一刻暂停时，处理函数可能已经执行了一段：设备会跳过处理函数开头的 push / sub sp 找到压栈的寄存器；r4–r11 可能已被改动，依赖它们的推断会跳过，结果里会注明。

### 用 AI Agent 调试

`tools/skill/` 是一个 MCU 调试 skill（[SKILL.md](../tools/skill/SKILL.md) 加几个 Python 脚本），让 AI Agent 通过本设备调试目标板：

- 查看目标状态，烧录 hex / bin / elf。烧录前先检查：镜像会不会写到 bootloader / 参数区、目标有没有读保护、板上的产品标识和镜像是否一致，不对就不烧
- 读写内存、变量（可按 elf 里的符号名）和寄存器，发 monitor 命令、在一个连接里连续做几件事，故障分析（定位到函数和源码行），确认板上跑的是不是某个固件
- 在后台把 RTT 和目标串口记录到同一个带时间的日志里，按行发命令并等待结果，检查日志有没有断线、丢行
- 芯片没有 Flash 驱动时自己找 FLM 算法：按工程文件和芯片特征认出型号，在本地 pack 目录和 Keil 在线 pack 索引里找到芯片的 CMSIS-Pack（在线的只按范围下载用到的几百 KB），按 .pdsc 选出算法、Flash 大小和 RAM，先只读检查 Flash 和 RAM 在芯片上能读，再上传并绑定当前芯片（`gdbs.py flm`）。芯片已经在用内置驱动时不会替换

调试走网络时，脚本直接用 GDB 远程协议连 3333 端口，RTT、串口也走 TCP 端口，不需要登录管理后台。只有设备日志、串口缓存、设置和 FLM 算法这几项用 HTTP。走 USB 时用 OpenOCD 驱动本设备的 CMSIS-DAP，目标串口用 USB 虚拟串口。Windows、Linux、macOS 都能用。

**安装**：把 `tools/skill` 复制或链接到所用 Agent 读取 skill 的目录下，目录名用 `mcu-debug`：

```bash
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

**使用**：告诉 Agent 设备地址（如 `gdb-a1b2c3.local` 或 IP），或者说明设备是用 USB 接的、目标芯片是什么型号，然后直接说要做的事，例如「把 build/app.hex 烧进去，看 RTT 日志里启动是否正常」。设了管理密码时，在管理后台「设置 → 访问控制」把电脑加入白名单，就不用把密码告诉 Agent。

走网络时只需要 Python 3：elf 的烧录数据、符号和源码行由脚本自己解析，不需要 `arm-none-eabi-*` 工具链（只有回溯调用栈、按类型打印变量时才要 `arm-none-eabi-gdb`）；走 USB 时需要 OpenOCD。脚本也可以自己在命令行里用（Windows 上把 `python3` 换成 `py -3`）：

```bash
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local status
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local flash build/app.hex
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local read g_counter --elf build/app.elf
python3 tools/skill/scripts/gdbs.py --host gdb-a1b2c3.local flm add https://www.keil.com/pack/Keil.STM32F4xx_DFP.3.1.1.pack --device STM32F407VG
python3 tools/skill/scripts/gdbs.py -h
```

> 网络方式下，脚本读写内存、`verify`、`status` 用监视连接，不暂停目标；读寄存器、复位、烧录、故障分析要控制连接，没有别的 GDB 连着时会让目标暂停，命令结束后继续运行。本设备固件太旧（不支持 `gdbs-watch+`）时读内存也会暂停，脚本会提示升级。

## 常见问题

- **`目标无响应`**：检查 GND 是否共地、SWDIO / SWCLK 是否接反、目标是否上电。导线较长或用杜邦线时，把 SWD 时钟调到 500 kHz 试试。
- **偶发校验错 / 无应答，目标暂停时就好了**：多半是 SWCLK 振铃，把 `SWD_DRIVE_STRENGTH` 调到 0（见[接线](#接线)）。
- **能连上但 `load` 报错**：先用 `monitor info` 看 Flash 一行，显示「no driver」表示这个芯片还没有 Flash 驱动，在管理后台上传它的 FLM（或用 skill 的 `gdbs.py flm add`）。用 FLM 时日志里出现「stopped at … instead of returning」或「did not return」，多半是 RAM 起始地址 / 大小填错，或者选错了算法（容量、型号不对）。管理后台「系统」页的日志里出现「Write protected」，表示选项字节开了写保护。目标开了读保护（RDP）时，内存读写都会失败。
- **RTT 一直找不到控制块**：确认固件已经调用过 `SEGGER_RTT_Init()` 或打印过日志，并用 `monitor rtt` 把搜索范围设到目标 RAM 上。
- **目标进入低功耗后连接断开**：STOP / STANDBY 模式会关闭调试端口。调试期间可以在固件里打开 `DBGMCU_CR` 的 DBG_STOP / DBG_STANDBY 位。
- **用 USB 线给 ESP32 供电，又用 USB 线给目标供电**：两边的地会通过电脑连通，一般没问题；目标是电机驱动等噪声大的板子时，建议 ESP32 单独用电池或充电宝供电，靠 Wi-Fi 实现隔离。

## 限制和后续

- 内置 Flash 驱动只有 STM32F0 / F1 / F3（XL 容量的 F1 只支持第一个 Bank）、F2 / F4 / F7、L4 / L4+ / G0 / G4 / C0，其他芯片靠上传 FLM。每个目标只用一个算法，覆盖一段连续的 Flash：双 Bank 分成两个 FLM、选项字节等另一个算法负责的区域不能在同一次 `load` 里烧
- FLM 不使用 Verify / BlankCheck 函数（用读回校验代替）；带 TrustZone 的 ARMv8-M 芯片还没有测试过
- 只支持 AP 0（单核 Cortex-M）；ADIv6、SWD multidrop（如 RP2040）、多核芯片暂不支持
- ARMv8-M 的观察点只支持 1 / 2 / 4 字节
- 不支持 semihosting
- 故障分析：M3 的 CFSR / HFSR 解读已在 STM32F103 上实测，M4 / M7 / M33 等按 ARM 文档实现，还没有在实际芯片上验证。TrustZone（SecureFault、安全状态的栈帧）不分析
- 串口透传：921600 及以下的波特率在 GPIO17 / 18 短接的环回测试中没有丢数据；2 Mbaud 偶尔丢几个字节（约十万分之一），3 Mbaud 约丢 2%，高速串口请先实测
- 只在有 RTT 客户端连接或打开管理后台「RTT」页时才读取 RTT，其余时间目标的输出留在目标自己的缓冲区里（满了按目标的 RTT 模式丢弃或阻塞）
- S2 / S3 使用全速 USB（12 Mbps），S31 使用高速 USB；CMSIS-DAP 命令包仍为 64 字节，单条命令往返约 0.2 ms。还没有实现 DAP_QueueCommands 和 SWO

## 实测

ESP32-S3 + 兼容 STM32F072（Cortex-M0+，CPUID 0x410CC601，DPIDR 0x0BC11477，DEV_ID 0x448），目标板跑 bootloader（0x08000000）+ 应用（0x08005000），NRST 未接：

| 项目 | 结果 |
|---|---|
| Wi-Fi GDB | 连接即暂停；寄存器（含 msp/psp/primask/control）、内存读写、非法地址报错后链路不断；`load` + `compare-sections` 全部一致；`monitor reset halt` 停在 bootloader 复位入口；`break main`、next/step/stepi/finish；`watch`/`awatch`（2 个 DWT）、4 个硬件断点，超出时报错；Ctrl-C 中断；detach 后目标继续运行 |
| Wi-Fi RTT | 控制块自动找到；上行日志实时到达；下行命令（Atom_motor 的 `0510`）有应答；目标自己复位后启动日志完整 |
| 管理后台 | 连接 / 复位运行 / 复位暂停 / SWD 时钟 / RTT 范围 / 状态显示 |
| USB CMSIS-DAP | pyOCD（halt / step / reset halt / 读写内存 / 整片读 85 KB/s）、OpenOCD（烧录 + 校验）；目标运行中各时钟下 2000 次读 0 错误 |
| 互斥 | USB 主机使用期间 GDB 访问被拒绝、管理后台显示「USB CMSIS-DAP 正在使用」，USB 结束后 GDB、RTT 自动恢复 |
| mDNS | 用主机名连接：解析约 5 ms，GDB 连接 < 1 s |
| 故障分析 | 测试程序放在 SRAM 里运行（不动 Flash）。GDB 连接时：非对齐写、空函数指针、读不存在的地址（0x30000000）、Thumb-2 指令、`udf`、栈指针指到不存在的地址、任务栈（PSP）里出错、IRQ 0 里出错、中断向量最低位为 0，都停在出错的那一刻，原因判断正确，`bt` 能穿过异常帧回溯；故障处理函数里再出错导致的 Lockup 被发现并报告。不连 GDB 时：管理后台显示卡在 HardFault 中，分析结果和连 GDB 时相同；处理函数是 `-O0` 的 C 函数（先 push 了寄存器）时也能找到压栈帧。写已锁定的 Flash 在这颗芯片上不触发故障 |

STM32F103C8（Cortex-M3 r1p1，DPIDR 0x1BA01477，DEV_ID 0x410），NRST 未接，目标串口未接：

| 项目 | 结果 |
|---|---|
| Wi-Fi GDB | 寄存器（含 msp/psp/primask/basepri/faultmask/control）、8/16/32 位内存读写、非法地址报错；6 个 FPB 断点、RAM 里的软件断点（读内存看不到 BKPT）、4 个 DWT 观察点（watch / rwatch / awatch，1/2/4 字节），超出时报错；step / next / finish / Ctrl-C；控制连接 + 2 个监视连接、接管、断开后断点清除且目标继续运行 |
| 烧录 | 内置 STM32F1 驱动和 FLM：GDB `load` + `compare-sections`、增量烧录（同一镜像 27 个扇区全部跳过，0.9 s）、`monitor incremental off`、最后一个扇区 0x0801FC00；管理后台烧录 hex / bin、整片擦除、校验、错误参数 |
| 故障分析 | 非对齐（LDM / LDRD / STRD / LDR.W / STR.W / LDREX / LDRH.W / STMDB，给出访问地址）、精确 / 不精确总线错误、Thumb 位为 0、空函数指针、UDF、除零、固件里的 BKPT、压栈出错、HardFault 里再出错导致的 Lockup；打开 MemManage / BusFault / UsageFault 后按各自的异常报告；不连 GDB 时的后台监测 |
| 其他 | RTT（2000 行无丢失、目标复位后 21 ms 内重新找到、虚拟终端）；elaphureLink（DAP_Info、SWD 序列、AP 读内存、TransferBlock、ExecuteCommands、和 GDB 互斥）；串口透传（GPIO17 / 18 短接环回，921600 7E2）；访问控制的服务开关；FLM 上传 / 强制 / 默认 / 绑定 / 删除；SWD 100 kHz~最快读 Flash 无错 |

## 许可证

本项目源码采用 [GNU GPL v3.0](../LICENSE)。再分发或发布修改版本时，应保留许可证和版权声明、标明修改，并按 GPL v3.0 履行源码提供等义务；项目按“现状”提供，不附带担保。第三方组件遵循各自许可证。


