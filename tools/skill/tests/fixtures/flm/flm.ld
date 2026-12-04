/* 和 Keil FLM 一样：代码、数据从 0 开始链接，分在 PrgCode、PrgData 两段，设备描述在 DevDscr */
SECTIONS {
  PrgCode 0 : { *(.text*) *(.rodata*) }
  PrgData : { *(.data*) *(.bss*) *(COMMON) }
  DevDscr : { KEEP(*(DevDscr)) }
}
