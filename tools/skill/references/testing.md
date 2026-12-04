# 测试方法

## 典型流程

```sh
$G ping                                            # $G = PY $S/gdbs.py --host gdb-a1b2c3.local(USB：--usb，并在后台运行 usb-server)
$G status
make -j8 DEBUG=1                                   # 项目自己的构建命令；改过编译宏时先 clean
$G flash build/app.hex                             # 有 bootloader/参数区时带上 --keep / --stamp
# 后台：PY $S/rtt_tool.py --host gdb-a1b2c3.local
# (可选)后台：PY $S/rtt_tool.py --host gdb-a1b2c3.local --uart        (USB：--serial)
PY $S/rtt_cmd.py "r" -w "<启动完成的日志>" -t 15
PY $S/rtt_check.py
# ... 测试 ...
PY $S/rtt_cmd.py --stop --all                      # USB 方式再加 $G usb-server --stop
```

## 原则

- **先验证日志本身，再测**：发一条命令（如复位），确认启动日志完整到达、主机时间与目标时间同步推进；跑一段日志量最大的场景后，`rtt_check.py` 报告无断线、无丢行。日志不完整的那次测试，结论作废。
- **功能回归**：把命令表写成（命令，期望的日志正则（成功和失败都能匹配），超时），逐条用 `rtt_cmd.py` 执行并保存输出。汇报 ✓/✗ 表，加上**没测到的清单及原因**（需要断电、机械动作、多台设备……）。修完 bug 用同一条用例复测。
- **结论分级**：[实测]（在板子上看到了日志或现象）、[推断]（读代码或手册得出）。没上板验证过，就不说"已修复"或"能正常通讯"；推断出的内存布局用 `$G read` 或一行 RTT 打印在板上确认。
- **先拿证据，再修**：现场问题先加观测手段（复位原因、状态查询、日志），不要先上"自动恢复"之类会掩盖现象的逻辑。

## 固件侧建议（让调试更可靠）

1. **丢行检测**：RTT 默认不阻塞，缓冲区满时整行丢弃。写之前查 `SEGGER_RTT_GetAvailWriteSpace()`，空间不够就计数，恢复后打印 `*** N log lines lost ***`（`rtt_check.py` 默认匹配 `lines lost`）。
2. **RTT 命令台**：从下行通道按行读命令来触发被测功能，不用调试器写内存。下行缓冲区 `BUFFER_SIZE_DOWN` ≥ 64。十六进制协议命令交给产品真实的帧解析函数处理。
3. **复位原因 + 运行时间命令**：现场问题先分清是不是复位了。
4. **主循环最大间隔**：在周期日志里带上主循环的最大间隔，用来排除 MCU 被阻塞。
