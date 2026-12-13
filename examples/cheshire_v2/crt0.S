// Start-up of the Cheshire test: called by the boot ROM through PLATFORM_ROM, it ends the
// simulation with the return value of main, through SCRATCH_2 of the SoC registers, as the
// Cheshire runtime does.

    .section .text.init
    .globl _start
_start:
    .option push
    .option norelax
    la      gp, __global_pointer$
    .option pop
    la      sp, __stack_top

    // FPU on
    li      t0, (1 << 13)
    csrs    mstatus, t0

    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    sd      zero, 0(t0)
    addi    t0, t0, 8
    j       1b
2:
    call    main

    slli    a0, a0, 1
    ori     a0, a0, 1
    li      t0, 0x03000008
    sw      a0, 0(t0)
3:  wfi
    j       3b
