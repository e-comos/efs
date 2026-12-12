ENTRY(_start)

SECTIONS
{
    . = 0xA00000;

    .text : ALIGN(4K) {
        *(.text.entry)
        *(.text*)
    }

    .rodata : ALIGN(4K) {
        *(.rodata*)
    }

    .data : ALIGN(4K) {
        *(.data*)
        *(COMMON)
        *(.bss*)
    }
}
