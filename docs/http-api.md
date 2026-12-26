# HTTP API

管理后台用到的所有功能，都通过 80 端口上的 HTTP 接口提供。脚本、CI 和测试架可以直接调用这些接口：烧录、复位、查看状态，以及读取 RTT、串口和运行日志。`tools/skill/scripts/gdbs.py` 和 Keil 插件用的也是这些接口。

下文用 `gdb-a1b2c3.local` 代表设备地址。

> 这些接口没有版本号。以后可能增加字段，已有字段尽量不改；客户端请忽略不认识的字段。

## 目录

- [通用约定](#通用约定)
- [接口一览](#接口一览)
- [状态](#状态)
- [目标](#目标)
- [烧录与校验](#烧录与校验)
- [RTT、串口和运行日志](#rtt串口和运行日志)
- [故障分析](#故障分析)
- [Flash 算法（FLM）](#flash-算法flm)
- [设置](#设置)
- [访问控制](#访问控制)
- [Wi-Fi](#wi-fi)
- [本设备固件和重启](#本设备固件和重启)
- [事件推送（WebSocket）](#事件推送websocket)
- [示例：CI 里烧录并检查 RTT 输出](#示例ci-里烧录并检查-rtt-输出)

## 通用约定

**认证**：没有设置管理密码时不需要认证。设置了密码后，每个请求都要带 HTTP Basic 认证，用户名固定为 `admin`：

```bash
curl -u admin:密码 http://gdb-a1b2c3.local/api/status
```

认证通过后，这台电脑会同时获得调试端口（GDB、RTT、串口透传、elaphureLink）的访问权限，有效期是「放行时长」（默认 8 小时），见[访问控制](#访问控制)。

**跨站请求**：GET 以外的请求，如果带了 `Sec-Fetch-Site`（且值不是 `same-origin` / `none`），或者带了和 `Host` 不一致的 `Origin`，会被拒绝（403）。curl、Python 等客户端默认不发这两个头，不受影响。

**请求体**：
- JSON 请求必须带 `Content-Type: application/json`，长度不超过 4096 字节，否则返回「请求格式错误」
- 二进制请求（烧录、校验、上传 FLM、OTA）必须带 `Content-Type: application/octet-stream`
- 二进制格式里的整数都是小端序

**响应**：
- 成功：`200`，JSON。只表示成功的接口返回 `{"success": true}`
- 失败：JSON `{"error": "原因"}`，原因是中文，可以直接显示给用户。状态码如下：

| 状态码 | 含义 |
|---|---|
| 400 | 请求格式或参数错误 |
| 401 | 未认证（响应体是纯文本 `Unauthorized`） |
| 403 | 跨站请求被拒绝 |
| 404 | 接口不存在（纯文本），或固件没有启用这个功能（JSON，例如没有启用串口透传） |
| 409 | 当前状态下做不了：目标没连上、GDB 正在使用、读写目标失败等 |
| 503 | 发送到目标失败（RTT 控制块还没找到、串口发送失败） |

**数字**：地址、ID 寄存器等 32 位值在 JSON 里都是十进制数字（例如 `0x08000000` 写成 `134217728`）。

**和 GDB 的关系**：GDB 连着时，复位、断开和烧录接口会返回 409，需要在 GDB 里用 `monitor reset` / `load` 操作，或者先断开 GDB。其他读目标的接口（读寄存器、校验、故障分析）和 GDB 共用一个调试口，会短暂排队等待。

## 接口一览

| 方法 | 路径 | 作用 |
|---|---|---|
| GET | `/api/status` | 设备、目标和各项服务的状态 |
| POST | `/api/target/connect` | 重新连接目标 |
| POST | `/api/target/release` | 断开目标，让目标继续运行 |
| POST | `/api/target/reset` | 复位目标 |
| POST | `/api/target/present` | 检查目标是否有应答 |
| POST | `/api/target/read` | 读目标的一个 32 位字 |
| GET | `/api/target/protection` | 读 STM32 读保护等级和 UID |
| POST | `/api/target/program` | 烧录 |
| POST | `/api/target/verify` | 按 CRC 校验目标内存 |
| GET | `/api/rtt` | 读 RTT 输出 |
| POST | `/api/rtt/send` | 发送到 RTT |
| POST | `/api/rtt/clear` | 清空设备上缓存的 RTT 输出 |
| GET | `/api/uart` | 读目标串口收到的数据 |
| POST | `/api/uart/send` | 从目标串口发送 |
| POST | `/api/uart/clear` | 清空设备上缓存的串口数据 |
| GET | `/api/logs` | 本设备的运行日志 |
| GET | `/api/fault` | 最近一次的故障分析结果 |
| POST | `/api/fault` | 立即分析目标 |
| POST | `/api/fault/monitor/stop` | 停止后台故障监测 |
| GET / POST / PUT / DELETE | `/api/flm` | 列出 / 上传 / 修改 / 删除 Flash 算法 |
| POST | `/api/flm/bind` | 把当前芯片绑定到一个算法 |
| POST | `/api/flm/forced` | 设置强制使用的算法 |
| POST | `/api/flm/default` | 设置默认算法 |
| GET / POST | `/api/config` | 查看 / 修改设置 |
| GET / POST | `/api/access` | 查看 / 修改访问控制 |
| POST | `/api/access/revoke` | 收回一台电脑的放行 |
| GET / POST / PUT / DELETE | `/api/wifi` | 列出 / 添加 / 修改 / 删除保存的 Wi-Fi |
| POST | `/api/wifi/hotspot` | 设置设备热点密码 |
| POST | `/api/wifi/hotspot/exit` | 关闭设备热点，重新连接保存的 Wi-Fi |
| POST | `/api/wifi/power-save` | 设置省电等待时间 |
| POST | `/api/wifi/config-mode` | 进入配网模式 |
| POST | `/api/ota` | 升级本设备固件 |
| POST | `/api/reboot` | 重启本设备 |
| GET | `/api/events/token` | 获取事件推送的令牌 |
| GET（WebSocket） | `/api/events` | 状态变化推送 |

## 状态

### GET /api/status

返回设备、目标和各项服务的当前状态。字段较多，下面只列出常用的：

```json
{
  "version": "v1.4.0", "chip": "esp32s3", "hostname": "gdb-a1b2c3", "uptime": 3600,
  "wifi": {"ssid": "lab", "ip": "192.168.1.50", "rssi": -52, "hotspot": false, "power_save": false},
  "swd": {"clock_khz": 2000},
  "target": {
    "attached": true, "state": "halted", "idcode": 196907127, "core": "Cortex-M0+",
    "flash": "STM32F0", "flash_start": 134217728, "flash_size": 131072, "flm_id": -1,
    "fault": 0, "fault_monitor": "off", "rdp_level": 0, "error": "", "external": false
  },
  "gdb": {"connected": false, "client": "", "running": false, "watchers": 0},
  "rtt": {"found": true, "address": 536870912, "connected": false, "active": true},
  "uart": {"enabled": true, "baud": 115200, "format": "8N1", "connected": false}
}
```

`target` 的主要字段：

| 字段 | 含义 |
|---|---|
| `attached` | 是否连着目标 |
| `released` | `"idle"`：空闲后自动断开；`"manual"`：手动断开（`/api/target/release`）；空字符串：其他情况 |
| `state` | `running` / `halted` / `sleeping` / `lockup` / `unknown` |
| `core` | 内核型号 |
| `flash` | 当前使用的 Flash 驱动名，空字符串表示没有驱动 |
| `flash_start` / `flash_size` | Flash 范围（按驱动或算法） |
| `flash_readable` | 实际能读到的大小（探测结果，0 表示没有探测） |
| `flm_id` | 当前使用的 FLM 算法 ID，-1 表示使用内置驱动或没有驱动 |
| `fault` | 目标当前所在的故障异常号，0 表示不在故障中 |
| `fault_seq` | 故障分析结果的序号，每产生一次新结果加 1 |
| `fault_monitor` | 后台故障监测状态：`off` / `armed` / `caught` / `gdb` / `external` / `released` / `lost` |
| `rdp_level` | STM32 读保护等级，-1 表示未知 |
| `error` | 最近一次连接或访问目标的错误 |
| `external` / `external_host` | 目标正被 USB CMSIS-DAP 或 elaphureLink 使用，以及使用者名称 |

其他对象：`usb`（USB CMSIS-DAP）、`elaphurelink`、`access`（访问控制概况）、`heap`（本设备内存）、`ota`（OTA 分区）。

## 目标

### POST /api/target/connect

断开后重新连接目标（例如目标重新上电之后）。不需要请求体。连接失败时返回 409，`error` 是失败原因。

### POST /api/target/release

断开调试连接。如果目标是暂停的，会先让它继续运行。GDB 连着时返回 409。断开后，其他接口访问目标时会自动重新连接。

### POST /api/target/reset

```json
{"halt": false}
```

复位目标。`halt` 为 `true` 时停在复位向量，省略时等同于 `false`（这时也可以不带请求体）。如果接了 NRST，用 NRST 复位，否则用 SYSRESETREQ。GDB 连着时返回 409。

### POST /api/target/present

检查目标是否有应答。目标有应答时不改变连接状态；没有应答时按断开处理，下次访问目标时会重新连接。适合等待测试架上换板子时轮询。返回：

```json
{"present": true, "error": ""}
```

没有应答时 `error` 是 `"目标无响应"`；目标被 USB CMSIS-DAP 或 elaphureLink 占用时，`error` 是 `"<名称> 正在使用"`。

### POST /api/target/read

```json
{"addr": 3758366720}
```

读一个 32 位字，地址必须 4 字节对齐。返回 `{"value": 1078}`。

一次只能读一个字，适合读 ID 寄存器这类单个值。要读大块内存或变量，请用 GDB 监视连接（`gdbs.py read`），见[完整参考](full-reference.md)中「多个 GDB 连接」一节。

### GET /api/target/protection

连接目标，读取 STM32 的读保护信息：

```json
{"supported": true, "family": "STM32F1", "genuine_st": true, "f1": true, "level": 0, "unlock_value": 165, "uid": "..."}
```

`supported` 为 `false` 表示这颗芯片不支持（目前只支持 STM32F0 / F1 / F3 及兼容芯片）。`level` 的取值是 0 / 1 / 2。

## 烧录与校验

### POST /api/target/program

把数据烧进目标 Flash，`Content-Type: application/octet-stream`。请求体依次是：

1. 头部，16 字节：

| 偏移 | 类型 | 字段 | 说明 |
|---|---|---|---|
| 0 | u32 | magic | `0x4D475250`（字节序列为 `"PRGM"`） |
| 4 | i32 | algorithm | FLM 算法 ID；-1 表示用当前目标自动选中的驱动 |
| 8 | u32 | flags | 见下表 |
| 12 | u32 | segment_count | 数据段数，1 到 256 |

2. 段表：每段 8 字节，依次是 `u32 addr` 和 `u32 size`。各段必须按地址升序排列、互不重叠，`size` 不能为 0
3. 数据：各段的数据依次拼接

请求体总长度必须正好等于 `16 + 8 × 段数 + 数据总长`。

`flags`：

| 位 | 含义 |
|---|---|
| `1 << 0` | 整片擦除。不设置时只擦除有数据的扇区 |
| `1 << 1` | 烧录完成后复位并运行（和 `1 << 3` 同时设置时不复位） |
| `1 << 2` | 芯片有读保护（Level 1）时先解除。解除读保护会擦除整片 Flash |
| `1 << 3` | 烧录完成后开启读保护 Level 1（只支持 STM32F0 / F1 / F3 及兼容芯片） |
| `1 << 4` | 增量烧录：逐个扇区和 Flash 现有内容比对，一样的不擦不写。和 `1 << 0` 同时设置时不起作用 |

烧录前会自动复位并暂停目标；数据一边接收一边烧录，最后读回校验。GDB 连着时返回 409。成功时返回：

```json
{"success": true, "bytes": 49152, "ms": 2310, "flash": "STM32F1", "reset": true,
 "unlocked": false, "protect": false, "power_cycle": false,
 "incremental": true, "sectors": 27, "unchanged": 25, "programmed": 4096}
```

`sectors`（文件用到的扇区数）、`unchanged`（其中没变、跳过的扇区数）和 `programmed`（实际写入的字节数）只在增量烧录时有。

`power_cycle` 为 `true` 表示读保护的改动要给目标重新上电后才生效（STM32F1）。

不设置 `1 << 4` 时，每次都擦除用到的扇区再写入。不支持增量烧录的旧固件会忽略这一位，照常全部擦写（返回结果里没有 `incremental`）。

**进度**：烧录期间设备不响应其他 HTTP 请求，但会向已经连着的 `/api/events` 推送进度，见[事件推送](#事件推送websocket)。请求地址可以带上 `?job=<标识>`（最多 23 个字母或数字），推送的消息里会原样带回，用来认出是哪次烧录。

用 Python 烧录一个 `.bin` 文件：

```python
import struct, urllib.request

def program(host, segments, flags=1 << 1, algorithm=-1):
    """segments: [(地址, bytes), ...]，按地址升序排列"""
    body = struct.pack("<IiII", 0x4D475250, algorithm, flags, len(segments))
    body += b"".join(struct.pack("<II", addr, len(data)) for addr, data in segments)
    body += b"".join(data for _, data in segments)
    req = urllib.request.Request("http://%s/api/target/program" % host, body,
                                 {"Content-Type": "application/octet-stream"})
    # 设置了密码时加上：req.add_header("Authorization", "Basic " + base64("admin:密码"))
    return urllib.request.urlopen(req, timeout=300).read()

program("gdb-a1b2c3.local", [(0x08000000, open("firmware.bin", "rb").read())])
```

### POST /api/target/verify

检查目标内存是否是预期的内容，不需要把内容传给设备。`Content-Type: application/octet-stream`，请求体由若干个 12 字节的块组成，每块依次是：

| 类型 | 字段 | 说明 |
|---|---|---|
| u32 | addr | 起始地址 |
| u32 | size | 1 到 4096 字节 |
| u32 | crc | 这段内容应有的 CRC-32（和 zlib 的 `crc32` 相同） |

最多 1024 块。设备按顺序读取并计算 CRC，遇到第一个不一致的块就停止：

```json
{"match": false, "addr": 134221824}
```

`addr` 是第一个不一致的块的起始地址；`match` 为 `true` 时 `addr` 是 0。读取失败（例如有读保护）时返回 409。

```python
import struct, zlib
def verify_body(addr, data, block=4096):
    return b"".join(struct.pack("<III", addr + i, len(data[i:i + block]), zlib.crc32(data[i:i + block]))
                    for i in range(0, len(data), block))
```

## RTT、串口和运行日志

这三个接口都按「从上次读到的位置继续读」的方式工作，适合轮询：

- 第一次请求不带参数，返回设备上缓存的全部内容
- 响应头 `X-Log-Boot` 和 `X-Log-Next` 记下来，下次请求带上 `?boot=<X-Log-Boot>&since=<X-Log-Next>`，只返回之后的新内容
- 响应头 `X-Log-Reset: 1` 表示这次返回的不是接着上次的内容，而是从缓存里最早的内容开始（第一次请求、设备重启、缓存被清空，或者新内容太多、上次读到的位置之后有一部分已经被覆盖）。客户端这时应该丢弃已显示的内容，重新显示

### GET /api/logs

本设备的运行日志，`text/plain`，已去掉颜色控制码。管理后台「系统」页显示的就是它；烧录失败时，详细原因在这里。

```bash
curl -s http://gdb-a1b2c3.local/api/logs | tail -20
```

### GET /api/rtt

RTT 上行通道 0 的输出，`application/octet-stream`。

只有在 RTT 客户端（19021 端口）连着，或者最近 15 秒内请求过这个接口时，设备才会读取目标的 RTT。所以只用 HTTP 时，要至少每 15 秒请求一次，否则目标的输出会留在目标自己的缓冲区里（缓冲区满了按目标的 RTT 模式丢弃或阻塞）。

响应体先是目标输出的原始字节，后面跟着几段附加数据，供管理后台显示用。只要文本的话，按下面的长度截掉后面的部分即可：

```text
输出字节数 = 响应体长度 − 8 × X-Rtt-Terminals − 8 × X-Log-Times − X-Log-Sent
```

附加数据依次是：

1. `X-Rtt-Terminals` 个虚拟终端切换记录，每个 8 字节：`u32` 在输出中的偏移，`u32` 从这里开始的终端号
2. `X-Log-Times` 个接收时间记录，每个 8 字节：`u32` 在输出中的偏移，`u32` 收到时间距 `X-Log-Now` 的毫秒数。`X-Log-Now` 是设备启动以来的毫秒数
3. `X-Log-Sent` 字节的已发送记录：管理后台、TCP 客户端或 USB 发给目标的内容，以及发送的时间和位置

其他响应头：`X-Log-Start` 是这次第一个字节的位置；`X-Rtt-Notes` 记录在哪里找到了控制块，格式为 `"<位置> <说明>"`，多条之间用逗号分隔。

```python
data = resp.read()
h = resp.headers
n = len(data) - 8 * int(h["X-Rtt-Terminals"]) - 8 * int(h["X-Log-Times"]) - int(h["X-Log-Sent"])
text = data[:n].decode("utf-8", "replace")
```

### POST /api/rtt/send

写入 RTT 下行通道 0。下面两种写法二选一：

```json
{"text": "help\n"}
{"hex": "05 10"}
```

`hex` 中可以用空格、逗号、冒号、短横线或换行分隔。各组按自己的位数解析，位数为奇数的组在前面补 0：`"5 10"` 是 `05 10`，`"510"` 是 `05 10`。

控制块还没找到、目标没有下行缓冲区，或者目标没有读走之前发送的数据时，返回 503。

### POST /api/rtt/clear

清空设备上缓存的 RTT 输出和发送记录。之后用旧的 `boot` / `since` 请求，会收到 `X-Log-Reset: 1`。

### GET /api/uart

目标串口收到的数据，格式同 `/api/rtt`，只是第一段附加数据换成了停顿记录：

```text
数据字节数 = 响应体长度 − 8 × X-Uart-Gaps − 8 × X-Log-Times − X-Log-Sent
```

- `X-Uart-Gaps` 个停顿记录，每个 8 字节：`u32` 在数据中的偏移，`u32` 这段数据之前线路空闲的毫秒数（至少 10 ms 才记录）
- `X-Uart-Notes`：串口参数改变的位置，格式为 `"<位置> <波特率> <格式>"`，多条之间用逗号分隔，例如 `"1024 115200 8N1,5000 9600 7E1"`

串口数据一直在缓存，不需要像 RTT 那样定期请求。固件没有启用串口透传时返回 404。

### POST /api/uart/send、POST /api/uart/clear

用法同 `/api/rtt/send`、`/api/rtt/clear`。

## 故障分析

### GET /api/fault

返回最近一次的故障分析结果（来自 GDB 或管理后台），没有时返回 `{"report": null}`。

### POST /api/fault

立即分析目标，需要带 `Content-Type: application/json`（请求体可以是 `{}`）。如果目标卡在故障处理函数里，会暂停目标、分析，然后恢复运行。如果目标不在故障中，并且 GDB 没有连着，会开启后台故障监测：之后目标一出故障就暂停在出错的地方，`/api/status` 的 `target.fault_monitor` 变成 `caught`。

```json
{
  "report": {
    "fault": true, "exception": 3, "exception_name": "HardFault", "lockup": false, "at_entry": true,
    "source": "web", "age": 0,
    "frame": {"r0": 0, "r1": 0, "r2": 0, "r3": 0, "r12": 0, "lr": 134218001, "pc": 134218034,
              "xpsr": 1627389952, "sp": 536891344, "psp": false, "exception": 0, "exception_name": "Thread"},
    "status": {"cfsr": 33280, "hfsr": 1073741824, "mmfar": 0, "bfar": 805306368},
    "instruction": "...",
    "findings": [{"code": "forced", "extra": 0}, {"code": "preciserr", "address": 805306368, "extra": 0}]
  },
  "monitor": "off"
}
```

- `frame`：异常压栈的寄存器，找不到压栈帧时没有这个字段；`frame.exception` 是出错时所在的异常（0 表示线程模式）
- `status`：只有 M3 及以上内核才有（CFSR / HFSR / MMFAR / BFAR）
- `findings[].code`：分析结论，是固定的英文键，可以在程序里判断。部分结论带 `address`（出错的访问地址）。可能的值有：
  `lockup` `iaccviol` `daccviol` `munstkerr` `mstkerr` `mlsperr` `ibuserr` `preciserr` `impreciserr` `unstkerr` `stkerr` `lsperr` `undefinstr` `invstate` `invpc` `nocp` `stkof` `unaligned` `divbyzero` `vecttbl` `forced` `debugevt` `null_call` `thumb_clear` `pc_xn` `pc_no_memory` `wrong_arch` `udf` `unaligned_access` `no_memory_access` `peripheral_access` `read_only_write` `frame_unreadable` `frame_not_found` `not_at_entry` `bad_initial_sp` `bad_vector` `bad_vector_table` `no_fault` `stale_flags`

### POST /api/fault/monitor/stop

停止后台故障监测。

## Flash 算法（FLM）

### GET /api/flm

列出已上传的算法，同时连接目标，读取当前芯片的特征：

```json
{
  "available": true, "capacity": 16, "max_size": 65520, "max_rules": 16,
  "forced": -1, "default": -1, "active": 2,
  "chip": {"cpuid": 1091551776, "rom_id": 0, "addr": 3758366720, "mask": 4095, "value": 1040},
  "items": [{
    "id": 2, "name": "STM32F10x 128KB", "device": "STM32F10x Med-density Flash",
    "flash_start": 134217728, "flash_size": 131072, "page_size": 1024, "sectors": "1 KB",
    "image_size": 1220, "image_crc": 0, "algo_crc": 0, "required_ram": 2400,
    "ram_start": 536870912, "ram_size": 8192,
    "rules": [{"cpuid": 1091551776, "rom_id": 0, "addr": 3758366720, "mask": 4095, "value": 1040}]
  }]
}
```

`active` 是当前芯片在用的算法 ID，-1 表示没有使用 FLM。`chip` 是当前芯片的特征，格式和规则相同；没连着目标时为 `null`。

### POST /api/flm

上传一个算法，`Content-Type: application/octet-stream`。请求体不是原始的 `.FLM` 文件，而是从 FLM 的 ELF 中提取出的记录：256 字节的头部（`FlmRecordHeader`），然后是规则表、扇区表和算法代码。具体格式见 `main/debug/flm_store.h`。

自己生成这个记录比较繁琐，建议直接用现成的工具：

- `python gdbs.py flm add <文件.FLM> --ram <起始> <大小>`（见 [skill 说明](../tools/skill/README.md)），生成记录的代码在 `tools/skill/scripts/flm.py`
- 管理后台的「Flash 算法」页

带上 `?bind=1` 时，上传后同时把当前连接的芯片绑定到这个算法。返回：

```json
{"success": true, "id": 3, "bound": true, "bind_error": "", "moved_from": ["旧算法名"]}
```

`moved_from` 列出这颗芯片原来绑定的算法（绑定到新算法后，会从这些算法中移除）。

### PUT /api/flm

```json
{"id": 3, "name": "新名称", "ram_start": 536870912, "ram_size": 8192,
 "rules": [{"addr": 3758366720, "mask": 4095, "value": 1040}]}
```

修改名称、RAM 区域和规则。`rules` 会整体替换原有规则，最多 16 条；规则中省略的字段按 0 处理（0 表示不限）。

### DELETE /api/flm

请求体为 `{"id": 3}`，删除这个算法。

### POST /api/flm/bind

请求体为 `{"id": 3}`，把当前连接的芯片绑定到这个算法。返回 `{"success": true, "moved_from": [...]}`。

### POST /api/flm/forced、POST /api/flm/default

请求体为 `{"id": 3}`，把这个算法设为强制使用或默认算法；`{"id": -1}` 表示取消。驱动的选择顺序见[完整参考](full-reference.md#上传-flm-烧录算法)。

## 设置

### GET /api/config

```json
{
  "swd_clock_khz": 2000, "swd_clock_default": 2000,
  "rtt_search_start": 536870912, "rtt_search_size": 65536,
  "uart_baud": 115200, "uart_data_bits": 8, "uart_parity": "N", "uart_stop_bits": 1, "uart_break_ms": 0,
  "has_password": false, "mdns_name": "", "mdns_default": "gdb-a1b2c3"
}
```

固件没有启用串口透传时，没有 `uart_*` 字段。

### POST /api/config

所有字段都可以省略，只修改传入的字段。所有字段校验通过后才会保存，有一项不合法就什么都不改。

| 字段 | 说明 |
|---|---|
| `swd_clock_khz` | 0 到 20000，0 表示尽可能快 |
| `rtt_search_start` / `rtt_search_size` | 必须同时提供；大小在 16 字节到 16 MB 之间 |
| `uart_baud` | 300 到 5000000 |
| `uart_data_bits` | 5 到 8 |
| `uart_parity` | `"N"` / `"O"` / `"E"` |
| `uart_stop_bits` | 1、1.5 或 2 |
| `uart_break_ms` | 串口页面在数据停顿多久后换行，0 表示不换行，否则为 10 到 60000 |
| `password` | 管理密码，最多 64 字节；空字符串表示取消密码 |
| `mdns_name` | 不含 `.local`；空字符串表示恢复默认名称 |

```bash
curl -X POST -H "Content-Type: application/json" -d '{"swd_clock_khz": 500}' http://gdb-a1b2c3.local/api/config
```

修改密码后，之后的请求要使用新密码。

## 访问控制

### GET /api/access

```json
{
  "password": true, "hours": 8, "max_hours": 720,
  "whitelist": ["192.168.1.0/24"],
  "services": [{"key": "gdb", "port": 3333, "enabled": true}, {"key": "rtt", "port": 19021, "enabled": true}],
  "grants": [{"ip": "192.168.1.20", "mac": "aa:bb:cc:dd:ee:ff", "remaining": 28000}],
  "refused": [{"ip": "192.168.1.30", "mac": "", "service": "gdb", "ago": 12, "count": 3}],
  "you": {"ip": "192.168.1.20", "mac": "aa:bb:cc:dd:ee:ff"}
}
```

`grants` 是当前放行的电脑，`remaining` 是剩余秒数（小于等于 0 表示已过期）。`refused` 是最近被拒绝的连接，`ago` 是距今的秒数。

### POST /api/access

所有字段都可以省略：

```json
{"hours": 8, "whitelist": ["192.168.1.0/24", "aa:bb:cc:dd:ee:ff"], "services": {"elaphurelink": false}}
```

- `hours`：放行时长，1 到 720 小时
- `whitelist`：整体替换白名单，最多 32 条。每条可以是 IP、网段、IPv6 地址或 MAC 地址
- `services`：开关各个调试服务，键为 `gdb` / `rtt` / `uart` / `elaphurelink`

### POST /api/access/revoke

请求体为 `{"ip": "192.168.1.20"}`，收回这台电脑的放行。它重新登录管理后台（或调用任意一个接口）后会再次获得放行。

## Wi-Fi

| 请求 | 请求体 | 说明 |
|---|---|---|
| `GET /api/wifi` | — | 保存的网络列表（不返回密码，只返回 `has_password`）、热点和省电设置 |
| `POST /api/wifi` | `{"ssid", "password"}` | 添加网络；`password` 省略或为空表示开放网络 |
| `PUT /api/wifi` | `{"ssid", "new_ssid", "password"}` | 修改网络；省略的字段保持不变 |
| `DELETE /api/wifi` | `{"ssid"}` | 删除网络 |
| `POST /api/wifi/hotspot` | `{"password"}` | 设备热点的密码，空字符串表示开放热点；下次开启热点时生效 |
| `POST /api/wifi/hotspot/exit` | — | 关闭设备热点，连接保存的 Wi-Fi；都连不上时会重新开启热点 |
| `POST /api/wifi/power-save` | `{"timeout"}` | 没有调试活动多少秒后进入省电，0 表示不省电，最大 86400 |
| `POST /api/wifi/config-mode` | — | 进入配网模式。设备会断开当前网络，这个连接也会中断 |

## 本设备固件和重启

### POST /api/ota

请求体是本设备的应用固件（`build/gdb-server-esp32.bin`），`Content-Type: application/octet-stream`。设备会检查芯片型号和项目名，写入后校验，成功后约 1 秒重启。4 MB Flash 的版本没有 OTA 分区，会返回 400。

```bash
curl -X POST -H "Content-Type: application/octet-stream" --data-binary @build/gdb-server-esp32.bin \
  http://gdb-a1b2c3.local/api/ota
```

### POST /api/reboot

约 1 秒后重启本设备。

## 事件推送（WebSocket）

`/api/events` 是一个 WebSocket，状态或输出有变化时推送一条文本消息（最快每 100 ms 一次）：

```json
{"type": "status"}
```

`type` 的取值：`status`（`/api/status` 中会因事件变化的部分有变化）、`logs`、`rtt`、`uart`（有新内容）。消息只是通知，客户端收到后再去请求对应的接口。

烧录（`/api/target/program`）期间还会推送进度，最快每 200 ms 一次，阶段开始和结束时立即推送：

```json
{"type": "program", "job": "a1b2c3", "stage": "write", "done": 20480, "total": 49152, "skipped": 8192}
```

- `job`：请求地址里的 `?job=`，没有时是空字符串
- `stage`：`erase` 是擦除，`done` / `total` 是扇区数（FLM 算法一次擦除整片时，`done` 一直是 0）；`write` 是写入，`done` / `total` 是字节数，`done` 只算已经写入并校验过的。增量烧录没有单独的 `erase` 阶段
- `skipped`：增量烧录时，`done` 里因为内容没变而跳过的字节数
- 推送 `write` 的 `done` 等于 `total` 之后，设备可能还要开启读保护或复位目标。是否成功以 HTTP 响应为准

握手要求：
- 认证：带 Basic 认证头，或者带 `?token=<令牌>`。令牌通过 `GET /api/events/token` 获取（返回 `{"token": "..."}`），修改密码后令牌失效
- `Origin` 头必须是 `http://<Host>`，例如 `Origin: http://gdb-a1b2c3.local`。非浏览器客户端要自己加上这个头

设备同时最多保持 5 个 HTTP 连接（每个打开的管理后台页面会占用一个 WebSocket），所以脚本不要长期占用多个连接。

## 示例：CI 里烧录并检查 RTT 输出

```python
import time, urllib.request

HOST = "gdb-a1b2c3.local"

def get(path):
    return urllib.request.urlopen("http://%s%s" % (HOST, path), timeout=10)

# 1. 烧录并运行（program() 见「烧录与校验」）
program(HOST, [(0x08000000, open("firmware.bin", "rb").read())])

# 2. 读 RTT，直到出现 "ALL TESTS PASSED" 或超时
query, text, deadline = "", "", time.time() + 30
while time.time() < deadline:
    r = get("/api/rtt" + query)
    data, h = r.read(), r.headers
    n = len(data) - 8 * int(h["X-Rtt-Terminals"]) - 8 * int(h["X-Log-Times"]) - int(h["X-Log-Sent"])
    chunk = data[:n].decode("utf-8", "replace")
    text = chunk if h["X-Log-Reset"] == "1" else text + chunk
    query = "?boot=%s&since=%s" % (h["X-Log-Boot"], h["X-Log-Next"])
    if "ALL TESTS PASSED" in text:
        break
    if "FAIL" in text:
        raise SystemExit(text)
    time.sleep(0.2)
else:
    raise SystemExit("超时：\n" + text)
```
