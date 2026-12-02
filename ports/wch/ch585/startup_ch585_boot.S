    .macro vector handler
    .weak \handler
    .set \handler, .Ldefault_irq
    .word \handler
    .endm

    .macro copy_words source, start, end
    la a0, \source
    la a1, \start
    la a2, \end
    bgeu a1, a2, 2f
1:
    lw t0, 0(a0)
    sw t0, 0(a1)
    addi a0, a0, 4
    addi a1, a1, 4
    bltu a1, a2, 1b
2:
    .endm

    .section .init,"ax",@progbits
    .global _start
    .align 1
_start:
    j handle_reset

    .section .vector,"ax",@progbits
    .global _vector_base
    .align 1
_vector_base:
    .word 0, 0
    vector NMI_Handler
    vector HardFault_Handler
    .word 0xF3F9BDA9
    vector Ecall_M_Mode_Handler
    .word 0, 0
    vector Ecall_U_Mode_Handler
    vector Break_Point_Handler
    .word 0, 0
    vector SysTick_Handler
    .word 0
    vector SW_Handler
    .word 0
    vector TMR0_IRQHandler
    vector GPIOA_IRQHandler
    vector GPIOB_IRQHandler
    vector SPI0_IRQHandler
    vector BB_IRQHandler
    vector LLE_IRQHandler
    vector USB_IRQHandler
    .word 0
    vector TMR1_IRQHandler
    vector TMR2_IRQHandler
    vector UART0_IRQHandler
    vector UART1_IRQHandler
    vector RTC_IRQHandler
    vector ADC_IRQHandler
    vector I2C_IRQHandler
    vector PWMX_SPI1_IRQHandler
    vector TMR3_IRQHandler
    vector UART2_IRQHandler
    vector UART3_IRQHandler
    vector WDOG_BAT_IRQHandler
    vector NFC_IRQHandler
    vector USB2_DEVICE_IRQHandler
    vector USB2_HOST_IRQHandler
    vector LED_IRQHandler

    .section .vector_handler,"ax",@progbits
    .align 1
.Ldefault_irq:
    j .Ldefault_irq

    .section .handle_reset,"ax",@progbits
    .weak handle_reset
    .align 1
handle_reset:
    csrci mstatus, 8
    .option push
    .option norelax
    la gp, __global_pointer$
    .option pop
    la sp, _eusrstack

    copy_words _highcode_init_lma, _highcode_init_vma_start, _highcode_init_vma_end
    fence.i
    la t0, .Lram_init
    jr t0

    .section .highcode_init,"ax",@progbits
    .align 1
.Lram_init:
    /* Clock and Flash timing setup runs from SRAM. */
    jal highcode_init
    copy_words _highcode_lma, _highcode_vma_start, _highcode_vma_end
    copy_words _data_lma, _data_vma, _edata

    la a0, _sbss
    la a1, _ebss
    bgeu a0, a1, 2f
1:
    sw zero, 0(a0)
    addi a0, a0, 4
    bltu a0, a1, 1b
2:
    li t0, 0x25
    csrw 0xbc0, t0
    li t0, 3
    csrw 0x804, t0
    csrwi 0xbc1, 1

    /* PFIC absolute-address vector table. */
    la t0, _vector_base
    ori t0, t0, 3
    csrw mtvec, t0
    fence.i

    la t0, main
    csrw mepc, t0
    /* MPP = M-mode, MPIE = 1. Interrupts enable on mret. */
    li t0, 0x1880
    csrw mstatus, t0
    mret
