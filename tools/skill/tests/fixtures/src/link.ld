/* 和常见的 STM32 工程一样：代码在 Flash，.data 的初值在 Flash、运行时在 RAM；
   .product_id 放在固定地址，和前面的代码之间留出空隙(按节取时空隙不写) */
MEMORY { FLASH (rx) : ORIGIN = 0x08000000, LENGTH = 64K  RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 8K }
ENTRY(_start)
SECTIONS {
  .text : { *(.text*) *(.rodata*) } > FLASH
  .product_id 0x08000400 : { KEEP(*(.product_id)) } > FLASH
  .data : { *(.data*) } > RAM AT > FLASH
  .bss : { *(.bss*) *(COMMON) } > RAM
}
