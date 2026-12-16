# 读写内存、寄存器、monitor / batch / gdb

```sh
$G read 0x20000000 -n 16
$G read g_motor_state --elf build/app.elf     # 按符号读，大小取符号大小(static 变量被改名时会提示相近的名字)
$G read 0x40021024                             # 外设寄存器，例如 STM32F0 RCC_CSR(复位原因)
$G write g_debug_level 3 --elf build/app.elf   # 按符号写，宽度取符号大小(-w 1|2|4 指定)
$G regs --elf build/app.elf                    # 内核寄存器 + 当前模式(线程/异常号) + pc/lr 的函数和源码行
$G monitor info                                # 网络：IDCODE、内核、断点/观察点数量、Flash 驱动
$G batch reset --halt + regs --elf build/app.elf + read 0x20000000 -n 64
```

符号和源码行由脚本自己读 ELF（符号表 + DWARF 行号表），不需要 arm-none-eabi 工具链。

## 会不会停核

| | read/write/verify/status | regs/reset/fault/monitor/flash | gdb 子命令 |
|---|---|---|---|
| 网络，没有别人连着 GDB | **监视连接，不停核** | **控制连接，目标暂停**，命令结束断开后继续运行（几十到几百毫秒） | 同中间一列 |
| 网络，IDE 连着 GDB | 监视连接，不停核 | 会被拒绝（会踢掉 IDE），要 `--takeover` | 只放行 x/print/set var 等，其余要 `--takeover` |
| USB（OpenOCD） | 不停核（Tcl `read_memory`），verify 也不停 | regs、fault 停核读完再恢复；reset、flash 照常 | gdb 连上时 OpenOCD 停核，断开后继续运行 |

- 网络方式的"不停核"要调试器固件支持（`qSupported` 里的 `gdbs-watch+`）；固件太旧时脚本退回控制连接（会短暂停核），并提示升级调试器固件。`batch` 只有全部步骤都是 read/write/verify/status 时才用监视连接。
- 停核会打断目标的时序。电机驱动之类停核可能有危险（外设和 PWM 照常运行，CPU 却不再控制）。这类目标只用不停核的命令；读寄存器必须停核（Cortex-M 只能在停核时经调试口读内核寄存器）。
- 目标运行时读多字节数据不是原子的：读结构体时目标可能正在改它，读到的值可能一半旧一半新。要一致的快照用 `batch halt + read ...`（停核读）。运行时写内存也可能和固件自己写同一个变量冲突。
- IDE 连着时，`monitor`（不带参数的 `info`、`rtt`、`speed`、`incremental`、`faultcatch`、`help` 只查看，不算）、复位、烧录、写寄存器都会**接管为控制连接，踢掉 IDE**。脚本会拦下来，用户同意后才加 `--takeover`。
- 监视连接下的 `regs`：IDE 让目标停着时是当前值；目标在运行时是 IDE 上次停下时的值（全 0 表示没有缓存值）。
- **网络方式下停核留不到下一条命令**：每条命令结束断开连接时，调试器一定让目标继续运行。单独的 `halt`、`reset --halt` 只在 USB 方式下可用，`resume`、`flash --no-reset` 在网络方式下一律拒绝（不会去连接）。要停着连续做几件事，用 `batch`，所有步骤共用一个连接，`halt` 和 `reset --halt` 在 batch 里可以用。

## monitor 和 batch

- `$G monitor CMD ...`：网络方式是调试器的 monitor 命令，USB 方式是 OpenOCD 命令（`monitor "reset halt"`、`monitor "mdw 0x20000000 4"`）。网络方式的 monitor 命令：`reset [halt|run]`、`halt`、`speed [kHz]`、`info`、`connect`、`rtt [start size]`、`incremental [on|off]`、`fault`、`faultcatch [on|off]`。
- `$G batch 步骤 + 步骤 + ...`：每个步骤就是一个子命令（不带 `$G`），用单独的 `+` 分开，依次执行，某步出错就停。不能放进 batch 的：ping、image、send、gdb、usb-server、logs、dump、config。
- 用写内存来触发功能只作为最后手段，优先用 RTT 命令台或产品协议。

## gdb 子命令（可选，要装 arm-none-eabi-gdb）

只在脚本做不到的事上用：回溯调用栈（`bt`）、按类型打印结构体（`print s`）、查结构体成员地址（`print &s.field`）。

```sh
$G gdb --elf build/app.elf "bt" "print g_state"
arm-none-eabi-gdb -batch -ex "print &s.field" build/app.elf    # 只读 elf，不连目标
```

- 命令写进命令文件执行，某条出错就停在那里（连不上时不会继续执行后面的命令）。
- `monitor reset` 之后 GDB 显示的寄存器可能还是旧的，再执行一次 `flushregs`。

## 看门狗

IWDG 在停核时照样计数，停核超过超时时间就会被复位，读到的状态已经不是你以为的那样。必须停核时先冻结看门狗：STM32F0 上读 RCC_APB2ENR `0x40021018`，把 bit22 DBGMCUEN 置 1 写回，再 `$G write 0x40015808 0x1800` 冻结 IWDG+WWDG；其他系列查参考手册的 DBGMCU 章节。反过来，看门狗和复位类问题只能在发布版上测。

## FPB 断点残留

调试会话异常中断（调试器掉电、OpenOCD 被杀）时，硬件断点会留在芯片里，系统复位也清不掉，表现为每次复位后都停在同一个位置。修复：`$G write 0xE0002000 2`（FP_CTRL KEY=1, ENABLE=0），或者给目标断电。
