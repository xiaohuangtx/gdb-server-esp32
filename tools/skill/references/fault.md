# 故障分析（HardFault 等）

```sh
$G fault --elf build/app.elf                      # 网络：调试器的故障分析 + 函数和源码行；USB：停核读寄存器和压栈现场，再继续运行
$G monitor fault                                  # 网络：调试器的完整说明
$G regs --elf build/app.elf                       # 只看当前寄存器和所处的异常
$G gdb --elf build/app.elf "bt"                   # 穿过异常帧回溯调用栈(可选，要装 arm-none-eabi-gdb)
```

- `status` 或 `regs` 提示"卡在 / 停在 HardFault 处理函数里"，就先跑 `fault`。
- 网络方式：有 GDB 控制连接时（例如用户的 IDE 正在调试），目标一出故障就停在出错的那一刻（SIGSEGV），寄存器都是出错时的值；没人连着时目标会进自己的故障处理函数，`fault` 按压栈的现场分析。
- 分析结论码：`unaligned_access`、`no_memory_access`、`null_call`、`thumb_clear`、`pc_no_memory`、`peripheral_access`（外设时钟没开或保留地址）、`read_only_write`、`frame_unreadable`（栈溢出？）、`stkerr`、`preciserr`/`impreciserr`、`divbyzero`、`undefinstr`、`wrong_arch`、`lockup` 等。
- 固件故意触发故障时（如 bootloader 探测内存容量）：`$G monitor "faultcatch off"`。
- `--elf` 给出的 lr 位置是调用处（返回地址往回一条指令），和 gdb 回溯显示的一致。
- USB 方式只给出原始现场（异常号、CFSR/HFSR/MMFAR/BFAR、压栈的 r0-r3/r12/lr/pc/xpsr），原因要自己根据寄存器推断。处理函数已经改了 lr 时找不到压栈帧：在处理函数入口设断点后复现，或改用网络方式。
- M0/M0+ 没有 CFSR 等故障状态寄存器：从压栈的 pc 处的指令和寄存器推断访问的地址（非对齐、不存在的地址、外设时钟没开、空函数指针）。
