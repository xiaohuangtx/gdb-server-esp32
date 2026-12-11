# 烧录

## 烧之前

- **Flash 布局**：看链接脚本的 `FLASH ORIGIN`。有 bootloader 的工程烧**应用的 .hex**（自带地址），不要裸烧 .bin，不要动 bootloader 和参数区。
- **构建类型**：`$G image build/app.hex`（同目录有 .elf 时）或 `$G image build/app.elf` 会报告有没有 `_SEGGER_RTT`，有就是调试版。很多项目的发布版不初始化 RTT、开着看门狗。
- **改了编译宏要先 clean**：切换 DEBUG 等宏后出现 `undefined reference`、两种构建大小完全一样、`Nothing to be done`，都是混了旧 .o。

## 命令

```sh
$G flash build/app.hex                       # 网络：GDB vFlash，调试器增量烧录(没变的扇区不擦不写)，写完 CRC 校验，复位运行
$G flash build/app.elf                       # elf 由脚本自己解析，和 objcopy -O ihex 取的数据一样
$G flash build/app.bin --addr 0x08005000     # .bin 必须给地址
$G flash build/app.hex --keep 0x08000000-0x08005000 --stamp 0x08005200   # 有 bootloader/参数区的项目
$G verify build/app.hex                      # 板上 Flash 和镜像是否一致
$G image build/app.hex [--keep R] [--word A] # 只看镜像，不连调试器
```

USB 方式（`$G` 带 `--usb`）由 OpenOCD `program ... verify reset` 烧录；`--no-reset` 烧完保持暂停只在 USB 方式可用。

**优先烧编译生成的 .hex。** 给 `image`/`flash`/`verify` 的是 ELF 时，脚本先找同目录同名的 `.hex`：和 ELF 同一次编译生成的（不比 ELF 旧）就用它；比 ELF 旧说明不是这次编译的，不用它，改为解析 ELF 并提示；没有 hex 才解析 ELF。输出第一行 `###` 会写明用的是哪个文件。

**解析 ELF 时**（GCC 的 `.elf`、Keil 的 `.axf`、IAR/TI 的 `.out`）按文件内容识别，不看扩展名；只接受 32 位 ARM 的可执行 ELF，误拿 RISC-V、ESP32 的固件或 `.o` 会被拒绝。取数据的方式和各自 IDE 生成的 hex 一致（`image` 会打印用的是哪种）：

- Keil（armlink）：按装载区域取，包括节之间的对齐填充。不要用 arm-none-eabi-objcopy 转 Keil 的 .axf，它会把 RW 初值放到 RAM 地址上。
- GCC 等其他工具链：按节取，和 objcopy 一样，节之间空着的地址不写（链接脚本可能在那里留了参数区）。
- IAR、TI 生成的 ELF 没有实测过；没有 hex 时让 IDE 打开 hex 输出，或先 `image` 看地址段对不对。

USB 方式也是把检查过的同一份数据写成临时 hex 交给 OpenOCD，不让 OpenOCD 自己解析 ELF。

`--keep`、`--stamp` 也可以用环境变量 `GDBS_KEEP`、`GDBS_STAMP_ADDR` 给（项目固定的值可以写进项目说明）。

## 烧录前检查（任何一项不过就停下，不烧）

- 打印镜像的地址段；段内 ≥1 KB 的 0xFF 填充会标出来；同目录有 .elf 时报告是调试版还是发布版。
- `--keep`：镜像写到这些范围就拒绝（退出码 3）。擦除按整扇区，连上后还会按目标的扇区布局再查一遍：保护范围和镜像落在同一个扇区里（比如 F4 的 16 KB 扇区、F1 的 1/2 KB 页）也拒绝；拿不到扇区布局时同样拒绝。
- **读保护**：镜像起始地址的 Flash 读不出、CPUID 能读，就当作开了读保护，停下（退出码 4）。解除读保护 = 整片擦除（bootloader、参数、标定全部丢失），**绝不自动解除**，告诉用户，由用户决定。脚本不提供解除或开启读保护的功能。Level 1：调试口能连上，但 Flash 读不出、写不进；Level 2：永久锁死，无法解除。发布版 bootloader 可能在首次启动时打开 RDP。
- `--stamp`：板上和镜像在该地址的字（产品标识）不同就拒绝（退出码 5；板上是 0xFFFFFFFF 的空片放行）。用户确认后才加 `--force`。同一平台的不同产品可能共用 Flash 布局和参数区，但参数含义不同，互相烧会误读或重置参数。
- 网络方式下 GDB 控制连接被别人（多半是用户的 IDE）占着时拒绝（退出码 6）：请用户断开 IDE 调试或在 IDE 里烧；用户同意踢掉它时才加 `--takeover`。
- 网络方式拒绝 `--no-reset`：断开连接时调试器一定让目标继续运行，保持不了暂停；而且不复位的话，目标会从烧录前停住的地方接着跑新代码。

## 合并的整片固件会清参数区

bootloader + 应用的合并 hex 常用 0xFF 填满中间的参数区，烧它就等于清掉标定、配对、地址等数据。日常只烧应用的 hex；`image` 会标出填充段，`--keep` 会拒绝。

## `status` 显示 `Flash: no driver`（网络方式）

调试器只内置 STM32F0/F1/F3（及兼容芯片）的 Flash 驱动。其他芯片按 [flm.md](flm.md) 认出型号、找到芯片 Pack 里的 FLM 算法，用 `flm add` 子命令上传并绑定；也可以让用户在管理后台「Flash 算法」页上传，或者改用 USB 方式（用 OpenOCD 自带的 Flash 驱动）。

烧录失败的细节在调试器日志里：`$G logs`（HTTP）。
