/* Minimal startup for ISA tests: stack, .data copy, .bss clear, call main,
 * report main's return value through the emulator test port. */
        .section .reset, "ax"
        .global _start
_start:
        mov     sp, 98304               /* top of the 96 KB SRAM */
        lddpc   r8, 1f
        lddpc   r9, 2f
        lddpc   r10, 3f
copy:   cp.w    r9, r10
        brhs    copied
        ld.w    r11, r8++
        st.w    r9++, r11
        rjmp    copy
copied: lddpc   r9, 4f
        lddpc   r10, 5f
        mov     r11, 0
zero:   cp.w    r9, r10
        brhs    zeroed
        st.w    r9++, r11
        rjmp    zero
zeroed: rcall   main
        mov     r8, -45056              /* 0xFFFF5000: test port */
        st.w    r8[4], r12              /* exit code */
hang:   rjmp    hang
        .balign 4
1:      .long   _data_lma
2:      .long   _data_start
3:      .long   _data_end
4:      .long   _bss_start
5:      .long   _bss_end
