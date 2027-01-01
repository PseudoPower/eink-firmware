/* 原地使用的只读数据。解释器直接执行映射的应用，要求按字对齐。 */
    .macro embed name, file
    .section .rodata.embedded_\name, "a"
    .global \name\()_start, \name\()_end
    .balign 16
\name\()_start:
    .incbin "\file"
\name\()_end:
    .byte 0
    .endm

    embed font, FONT_FILE
    embed launcher, LAUNCHER_FILE
