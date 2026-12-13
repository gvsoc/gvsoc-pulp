OUTPUT_ARCH("riscv")
ENTRY(_start)

MEMORY
{
    dram (rwx) : ORIGIN = 0x80000000, LENGTH = 0x100000
}

SECTIONS
{
    .text : { *(.text.init) *(.text .text.*) } > dram
    .rodata : { *(.rodata .rodata.*) *(.srodata .srodata.*) } > dram
    .data : { *(.data .data.*) } > dram
    .sdata : {
        __global_pointer$ = . + 0x800;
        *(.sdata .sdata.*)
    } > dram
    .bss : {
        . = ALIGN(8);
        __bss_start = .;
        *(.sbss .sbss.*) *(.bss .bss.*) *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    } > dram
    . = ALIGN(16);
    . = . + 0x4000;
    __stack_top = .;
}
