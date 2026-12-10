/*
 * Flash programming loop for the STM32 flash controllers Stm32Flash knows,
 * run from the target RAM by RamStub. ARMv6-M instructions only, so the same
 * code runs on every Cortex-M0 / M0+ / M3 / M4 / M7.
 *
 * The host streams the data through a ring buffer while the loop programs
 * it: the SWD transfers overlap the flash programming, and each write is
 * done when BSY says so, not after a fixed pause.
 *
 * Before the call the host unlocks the flash, clears the SR flags and sets
 * CR (PG, and PSIZE where there is one); it clears PG again afterwards. The
 * loop itself only writes the data, waits and checks.
 *
 * Entry (one per programming unit):
 *   r0  address of FLASH_SR; FLASH_CR is the next register (r0 + 4)
 *   r1  units to program, > 0
 *   r2  ring header (below), 4-aligned
 *   r3  end of the ring data (exclusive)
 *   r4  flash address of the first unit, aligned to the unit
 *
 * Ring header, written by the host before the call:
 *   +0   write pointer: where the host writes next. Written by the host
 *        after the data. 0 cancels.
 *   +4   read pointer: where the loop reads next. Written by the loop after
 *        each unit; 0 after an error.
 *   +8   SR busy mask
 *   +12  SR error mask
 *   +16  ring data start (r2 + kHeaderSize), the read pointer wraps to it
 * The ring is empty when both pointers are equal: the host leaves one unit
 * free.
 *
 * Exit: BKPT with r0 = 0 (done, or cancelled) or the SR value with the
 * error bits.
 */

    .syntax unified
    .cpu cortex-m0
    .thumb
    .text

    .equ IWDG_KR, 0x40003000
    .equ IWDG_RELOAD, 0xAAAA

    .global stub_program16
    .global stub_program32
    .global stub_program64

    .thumb_func
stub_program16:
1:  bl      wait_data
    ldrh    r6, [r5]
    strh    r6, [r4]
    adds    r4, #2
    adds    r5, #2
    bl      finish_unit
    subs    r1, #1
    bne     1b
    b       done

    .thumb_func
stub_program32:
1:  bl      wait_data
    ldr     r6, [r5]
    str     r6, [r4]
    adds    r4, #4
    adds    r5, #4
    bl      finish_unit
    subs    r1, #1
    bne     1b
    b       done

    // A double word: the controller starts once both words are written
    .thumb_func
stub_program64:
1:  bl      wait_data
    ldr     r6, [r5]
    str     r6, [r4]
    ldr     r6, [r5, #4]
    str     r6, [r4, #4]
    adds    r4, #8
    adds    r5, #8
    bl      finish_unit
    subs    r1, #1
    bne     1b
    b       done

// Waits until the ring has data: r5 = read pointer. Cancelled: to done.
    .thumb_func
wait_data:
    ldr     r6, [r2, #0]
    cmp     r6, #0
    beq     done
    ldr     r5, [r2, #4]
    cmp     r5, r6
    beq     wait_data
    bx      lr

// The unit is written and r5 points past it: waits for the controller,
// checks the errors, refreshes the watchdog and publishes the read pointer.
    .thumb_func
finish_unit:
    // Cortex-M7: the write may still be in the write buffer
    dsb
busy:
    ldr     r6, [r0]
    ldr     r7, [r2, #8]
    tst     r6, r7
    bne     busy
    ldr     r7, [r2, #12]
    tst     r6, r7
    bne     error
    // An independent watchdog started by the application keeps running:
    // reload it. Does nothing if it is not running.
    ldr     r6, =IWDG_KR
    ldr     r7, =IWDG_RELOAD
    str     r7, [r6]
    cmp     r5, r3
    blo     1f
    ldr     r5, [r2, #16]
1:  str     r5, [r2, #4]
    bx      lr

// r6 = SR
error:
    movs    r7, #0
    str     r7, [r2, #4]
    mov     r0, r6
    bkpt    #0

done:
    movs    r0, #0
    bkpt    #0

    .pool
