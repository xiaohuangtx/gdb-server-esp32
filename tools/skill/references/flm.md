# FLM 烧录算法（网络方式）

调试器只内置 STM32F0/F1/F3（及兼容芯片）的 Flash 驱动，其他芯片要有一个 CMSIS-Pack 里的 FLM 算法。`$G status` 显示 `Flash: no driver`，或者烧录报「no driver」时，按下面的步骤自己找算法、上传并绑定。绑定后，同一种芯片连上就自动用它。USB 方式不需要这些（OpenOCD 自带 Flash 驱动）。

## 1. 认出芯片

```sh
$G flm                                       # 芯片特征、当前的 Flash 驱动、已上传的算法
```

`芯片：` 一行是调试器读到的内核、ROM 表厂商和 ID 寄存器（STM32 是 DBGMCU 的 DEV_ID）；是 STM32 的编号时还会给出对应的系列（兼容芯片常用同一个编号，只作参考）。

**要的是精确型号**（例如 `STM32F407VG`，容量不同的型号算法和 Flash 大小不同）。按这个顺序找，前面的找到了就不用往后：

1. 用户说过的型号、项目说明 / 长期记忆里记的。
2. 工程文件：Keil `*.uvprojx` 的 `<Device>`（`<PackID>` 是它用的 pack）；STM32CubeMX `*.ioc` 的 `Mcu.UserName`；CMake / Makefile 的 `-DSTM32F407xx` 之类的宏；IAR `*.ewp` 的芯片选项；`.vscode/launch.json` 的 `device`。
3. 编译出的 ELF：器件头文件名（`strings build/app.elf | grep -iE '[a-z0-9]+x[a-z0-9]?\.h'`，例如 `stm32f072xb.h` = STM32F072，xB = 128 KB）；链接脚本的 `FLASH` / `RAM` 的 ORIGIN、LENGTH 能核对容量。

和 `$G flm` 显示的内核、DEV_ID 对不上，或者只知道系列不知道容量时，**问用户**，不要猜。

## 2. 找算法

```sh
$G flm find STM32F407VG                      # 本地 pack 目录 + Keil 在线 pack 索引
$G flm find STM32F407VG --dir ~/work/proj    # 再找工程目录(有的工程自带 .FLM)
```

- 本地：Keil / CMSIS-Toolbox 的 pack 目录（`%LOCALAPPDATA%\Arm\Packs`、`C:\Keil_v5\ARM\PACK`、`~/.cache/arm/packs`、`$CMSIS_PACK_ROOT`）和下载目录。列出的「型号」是 pack 的 .pdsc 里匹配的芯片。
- 在线：Keil 的 pack 索引，按 pack 名字匹配（`STM32F407VG` → `STM32F4xx_DFP`）。设备支持包（DFP）排前面，开发板的 BSP 包里没有算法。
- 找不到时换写法：系列名（`STM32F4`、`GD32F30`）、厂商的 pack 名（Nuvoton `NuMicro`、Nordic `nRF`、Microchip 去掉 `AT` 前缀）。Keil 索引里没有的厂商（例如 Artery AT32 的 pack 在厂商官网），问用户要 pack 文件或下载地址。

## 3. 先看，再上传

```sh
$G flm add https://www.keil.com/pack/Keil.STM32F4xx_DFP.3.1.1.pack --device STM32F407VG --dry-run
$G flm add https://www.keil.com/pack/Keil.STM32F4xx_DFP.3.1.1.pack --device STM32F407VG
```

来源可以是：本地 `.pack`、已安装的 pack 目录、`.pdsc`、单个 `.FLM`，或 `.pack` / `.FLM` 的 URL（在线 pack 只按范围下载目录、.pdsc 和用到的 FLM，几百 KB）。

- `--device`：pack 里的型号，前缀即可（`STM32F407VG` 匹配 `STM32F407VGTx`）。匹配到几个型号时：它们的算法、RAM、Flash 都一样就取第一个，否则报错并列出候选，写具体一点。
- 算法：默认取这个型号的默认算法里起始地址最低的（主 Flash）；选项字节、OTP 等另外的算法用 `--algo <文件名的一部分>`。
- **Flash 范围不截短**：记录里是算法完整的范围（`STM32F4xx_1024.FLM` 就是 1 MB），即使这个型号只有 512 KB——绑定按芯片特征（DEV_ID 等）匹配，同一个特征常常对应几种容量，容量大的型号也要能用这个算法。`这个型号的 Flash` 一行是 .pdsc 里这个型号的大小，只用于只读检查。调试器连上芯片时会探测调试口能读到哪里，`$G flm`、`$G status` 的 Flash 一行会显示「能读到 xx」。
- 名称默认是 FLM 的设备描述（例如 `STM32F4xx 1MB Flash`，和管理后台一样），`--name` 可改。
- RAM 取 .pdsc 里算法自己的 RAMstart/RAMsize，没有就取芯片的 RAM（只取够用的大小）。
- **`--dry-run` 的输出要核对**：Flash 起始地址、扇区和芯片手册 / 链接脚本一致，`这个型号的 Flash` 和芯片的容量一致，RAM 在芯片的 RAM 里。单个 `.FLM` 没有芯片信息，RAM 默认 0x20000000，不对就用 `--ram 0x20000000 0x2000` 给。

不带 `--dry-run` 时依次：

1. 只读检查：这个型号的 Flash 两端（单个 `.FLM` 不知道大小，只查起始地址）、RAM 两端在芯片上能读（监视连接，不停核）。读不了多半是型号选错了（容量或 RAM 不对），也可能芯片开了读保护：**停下核对型号**，确认没错时才加 `--no-check`。
2. 上传并绑定当前芯片；调试器里已有相同的算法（代码、Flash 参数（含扇区表、超时、擦除值）、RAM 都一样，不看名称：管理后台改过名也认得出；旧固件只比代码 CRC 和主要参数，更旧的不报 CRC 时连名称一起比）就只绑定，不重复上传，名称保持调试器里的。同一个算法换个型号再 `add` 也是这样。
3. 输出 `FLM OK #<id> <名字>，已绑定当前芯片` 和现在的 Flash 驱动。已经连着的 GDB / IDE 要重新连接才拿到新的 Flash 布局。

然后正常烧录（`$G flash ...`）。烧录报「stopped at … instead of returning」或「did not return」：RAM 地址 / 大小不对，或者算法选错了（看 `$G logs`）。

## 红线

- **芯片已经在用内置驱动时不上传**（脚本拒绝，退出码 1）：绑定的 FLM 会代替内置驱动。只有用户要求改用 FLM 时才加 `--force`。
- **不删除、不改绑用户的算法**，除非用户同意：`flm remove`、`flm bind` 会影响别的芯片用哪个算法。槽位满了（脚本报错）就告诉用户，让用户决定删哪个。
- 型号没确认（工程文件、用户、芯片特征对不上）就不上传。
- 管理后台设了密码时要 `GDBS_PASSWORD`：请用户提供，或请用户在管理后台「Flash 算法」页自己上传。

## 其他命令

```sh
$G flm bind 3                                # 当前芯片改用 #3(原来绑定的算法会让出这颗芯片)
$G flm remove 3                              # 删除 #3(要用户同意)
```

调试器的选择顺序（强制使用 > 绑定 / 规则匹配 > 指定的默认算法 > 内置驱动 > 第一个没有规则的算法）、每个目标只用一个算法等限制，见项目 README「上传 FLM 烧录算法」。
