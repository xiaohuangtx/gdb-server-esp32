# Arm µVision AGDI 头文件

Keil µVision 调试驱动接口（AGDI）的头文件，原样取自 Arm 发布的 Cortex-M 调试驱动模板（DbgCM），
经 [windowsair/elaphureLink](https://github.com/windowsair/elaphureLink)（`elaphureLinkAGDI/`）转载：

| 文件 | 说明 |
|---|---|
| `AGDI.H` | AGDI 函数、结构和常量 |
| `agdi_types.h` | 基本类型 |
| `BOM.H` | µVision 内部结构（`struct bom`、`struct qdll` 等） |
| `ComTyp.h` | 原名 `COMTYP.H`，改成 `BOM.H` 引用的大小写，Linux 上也能找到 |
| `UVSOCK.h` | `BOM.H` 引用 |

Copyright (C) 1999-2009 KEIL, 2009-2020 ARM Limited，版权声明见各文件开头。除 `COMTYP.H` 改名外未作修改。

这些文件**不适用**本仓库的 GPLv3 许可证，以各文件开头 Arm 的版权声明和条款为准
（"ARM Limited (ARM) is supplying this software for use with Keil uVision"）。
