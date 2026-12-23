// SPDX-License-Identifier: Apache-2.0
//
// Inner loops of jpeg420.c for the Cortex-M0+ (ARMv6-M, Thumb-1).
//
// Each function gives exactly the results of its C counterpart in jpeg420.c,
// where the algorithms are easier to follow. Cycle counts in comments assume
// zero-wait-state RAM and the RP2040's single-cycle multiplier.
#if defined(__ARM_ARCH_6M__)

    .syntax unified
    .cpu cortex-m0plus
    .thumb

.macro FUNC name
    .section .time_critical.\name, "ax", %progbits
    .global \name
    .type \name, %function
    .thumb_func
    .balign 4
\name:
.endm

.macro SAVE_ALL
    push {r4-r7, lr}
    mov r4, r8
    mov r5, r9
    mov r6, r10
    mov r7, r11
    push {r4-r7}
.endm

.macro RESTORE_ALL
    pop {r4-r7}
    mov r8, r4
    mov r9, r5
    mov r10, r6
    mov r11, r7
    pop {r4-r7, pc}
.endm

// ============================================================================
// uint32_t jpeg420_block(jpeg420_bits_t *in, int32_t *coef, jpeg420_comp_t *c)
//
//   r0 bits  r1 left  r2 dq  r3 flags  r4 e  r5 value  r6 table  r7 scratch
//   r8 coef  r9 src   r10 scratch      r11 end of dq   r12 scratch
//   [sp] in, [sp, #4] c
// ============================================================================

// Top up `bits` with 16 more. Needs left < 0. Clobbers r7, r10.
.macro REFILL
    mov r10, r4
    mov r4, r9
    ldrh r7, [r4]
    adds r4, #2
    mov r9, r4
    rev16 r7, r7
    rsbs r4, r1, #0
    lsls r7, r4
    orrs r0, r7
    adds r1, #16
    mov r4, r10
.endm

// r5 = the next r7 (1..15) bits as a signed JPEG value, and consume them.
// Clobbers r4, r7, r10, r12.
.macro VALUE_BITS
    mov r12, r7
    movs r5, #32
    subs r5, r7
    movs r4, r0
    lsrs r4, r5         // the bits as an unsigned number
    mvns r7, r0
    asrs r7, #31        // -1 if the first bit is 0 (negative value)
    lsrs r7, r5         // 2^size - 1 in that case
    subs r5, r4, r7
    mov r7, r12
    lsls r0, r7
    subs r1, r7
    bpl 9f
    REFILL
9:
.endm

FUNC jpeg420_block
    SAVE_ALL
    push {r0, r2}
    mov r8, r1
    movs r7, r2
    ldr r4, [r0, #8]
    mov r9, r4
    ldr r1, [r0, #4]
    ldr r0, [r0, #0]
    ldr r2, [r7, #0]    // dq
    ldr r6, [r7, #4]    // DC table
    movs r3, #0

    // DC difference
    lsrs r4, r0, #23
    lsls r4, #2
    ldr r4, [r6, r4]
    lsls r0, r4         // shifts by the low byte: the length
    uxtb r7, r4
    subs r1, r7
    bpl 1f
    REFILL
1:  asrs r5, r4, #16
    bne 3f
    lsrs r7, r4, #8
    cmp r4, #0
    mov r4, r7          // keeps the flags
    bne 2f
    bl long_code
2:  movs r5, #0
    lsls r7, r4, #28    // size of the value
    beq 3f
    lsrs r7, #28
    VALUE_BITS
3:  ldr r7, [sp, #4]
    ldr r4, [r7, #12]
    adds r5, r4         // new prediction
    str r5, [r7, #12]
    ldr r6, [r7, #8]    // AC table
    movs r4, #128
    lsls r4, #2
    adds r4, r2
    mov r11, r4         // dq + 64
    ldmia r2!, {r4, r7}
    muls r5, r4
    mov r7, r8
    str r5, [r7]

    // One coefficient per pass, 24 cycles plus refills.
ac_loop:
    lsrs r4, r0, #23
    lsls r4, #2
    ldr r4, [r6, r4]
    lsls r0, r4
    asrs r5, r4, #16
    beq ac_special
    uxtb r7, r4
    subs r1, r7
    bmi ac_refill
ac_refilled:
    lsls r4, #16
    lsrs r4, #24        // run * 8
    adds r2, r4
ac_store:
    ldmia r2!, {r4, r7}
    muls r5, r4
    orrs r3, r7         // N = last coefficient (the next two keep the flags)
    uxtb r7, r7
    add r7, r8
    str r5, [r7]
    bpl ac_loop

ac_done:
    lsls r3, #1         // drop the "last" flag
    lsrs r3, #1
    pop {r6, r7}
    str r0, [r6, #0]
    str r1, [r6, #4]
    mov r4, r9
    str r4, [r6, #8]
    movs r0, r3
    RESTORE_ALL

ac_refill:
    REFILL
    b ac_refilled

    // No value in the table entry: end of block, 16 zeros, a long value or a
    // long code.
ac_special:
    cmp r4, #0
    beq ac_long
    uxtb r7, r4
    subs r1, r7
    bpl 1f
    REFILL
1:  lsrs r4, #8
    beq ac_done         // end of block
ac_symbol:
    lsls r7, r4, #28
    beq ac_zeros
    lsrs r7, #28
    lsrs r4, #4
    lsls r4, #3
    adds r2, r4
    VALUE_BITS
    b ac_store

ac_zeros:
    cmp r4, #0xF0
    bne ac_done
    adds r2, #128
    cmp r2, r11
    blo ac_loop
    b ac_done

ac_long:
    bl long_code
    cmp r4, #0
    bne ac_symbol
    b ac_done

// Decode and consume a code of 10..16 bits with table r6 -> r4 = symbol (0 if
// there is no such code). Clobbers r5, r7, r10, r12.
    .thumb_func
long_code:
    lsrs r4, r0, #16
    movs r7, #128
    lsls r7, #4
    adds r7, r6         // -> limit[]
1:  ldmia r7!, {r5}
    cmp r4, r5
    bhs 1b
    ldr r5, [r7, #28]   // offset[]
    subs r7, r6
    lsrs r7, #2
    subs r7, #255
    subs r7, #248       // code length
    cmp r7, #17
    beq 3f
    mov r12, r7
    rsbs r7, r7, #0
    adds r7, #16
    lsrs r4, r7
    adds r4, r5
    uxtb r4, r4
    adds r4, r6
    movs r5, #132       // symbols[] at 2112
    lsls r5, #4
    ldrb r4, [r4, r5]
    mov r7, r12
2:  lsls r0, r7
    subs r1, r7
    bpl 4f
    REFILL
4:  bx lr
3:  movs r4, #0
    movs r7, #16
    b 2b

// ============================================================================
// Fast IDCT (AAN), one dimension. All variants leave
//   r9 t0  r10 t1  r11 t2  r12 t3  (even part)
//   r2 t7  r6 t6   r4 t5   r5 t4   (odd part)
// so that the outputs are t0+-t7, t1+-t6, t2+-t5, t3-+t4.
// The multipliers are 8-bit fractions; 362/256 is done as 181/128.
// ============================================================================

// Two inputs: r3, r4.
.macro IDCT2
    mov r9, r3
    mov r10, r3
    mov r11, r3
    mov r12, r3
    movs r2, r4
    movs r6, #217
    muls r6, r4
    asrs r6, #8
    movs r5, #51
    muls r5, r4
    asrs r5, #8
    rsbs r5, r5, #0
    movs r7, #145
    muls r4, r7
    asrs r4, #8
.endm

// Four inputs: r3..r6.
.macro IDCT4
    movs r7, #106
    muls r7, r5
    asrs r7, #8
    adds r2, r3, r5
    mov r9, r2
    subs r5, r3, r5
    mov r12, r5
    adds r7, r3
    mov r10, r7
    lsls r3, #1
    subs r3, r7
    mov r11, r3

    adds r2, r4, r6     // t7
    subs r3, r4, r6
    movs r7, #181
    muls r7, r3
    asrs r7, #7
    ldr r5, =473
    muls r3, r5
    asrs r3, #8         // z5
    ldr r5, =669
    muls r6, r5
    asrs r6, #8
    adds r6, r3
    subs r6, r2         // t6
    subs r7, r6         // t5
    ldr r5, =277
    muls r4, r5
    asrs r4, #8
    subs r4, r3
    adds r5, r4, r7     // t4
    movs r4, r7
.endm

// Eight inputs: words at [r0].
.macro IDCT8
    ldr r3, [r0, #0]
    ldr r4, [r0, #16]
    ldr r5, [r0, #8]
    ldr r6, [r0, #24]
    adds r2, r3, r4
    subs r3, r4
    adds r4, r5, r6
    subs r5, r6
    movs r6, #181
    muls r5, r6
    asrs r5, #7
    subs r5, r4
    adds r6, r2, r4
    mov r9, r6
    subs r2, r4
    mov r12, r2
    adds r7, r3, r5
    mov r10, r7
    subs r3, r5
    mov r11, r3

    ldr r3, [r0, #20]
    ldr r4, [r0, #12]
    ldr r5, [r0, #4]
    ldr r6, [r0, #28]
    adds r7, r3, r4     // z13
    subs r3, r4         // z10
    adds r4, r5, r6     // z11
    subs r5, r6         // z12
    adds r2, r4, r7     // t7
    subs r4, r7
    movs r7, #181
    muls r4, r7
    asrs r4, #7
    adds r7, r3, r5
    ldr r6, =473
    muls r7, r6
    asrs r7, #8         // z5
    ldr r6, =-669
    muls r3, r6
    asrs r3, #8
    adds r3, r7
    subs r6, r3, r2     // t6
    subs r4, r6         // t5
    ldr r3, =277
    muls r5, r3
    asrs r5, #8
    subs r5, r7
    adds r5, r4         // t4
.endm

// r3 = 2, 4 or 8: how many columns are not empty. In: r2 flags. Clobbers r4.
.macro USED_COLUMNS
    lsrs r3, r2, #8
    uxtb r3, r3
    lsrs r4, r2, #24
    lsls r4, #1
    orrs r4, r3
    movs r3, #8
    cmp r4, #16
    bhs 9f
    movs r3, #4
    cmp r4, #4
    bhs 9f
    movs r3, #2
9:
.endm

// ============================================================================
// void jpeg420_columns(int32_t *coef, int32_t *work, uint32_t flags)
//   r0 coef  r1 work  r8 flags >> 8 (shifted right once per column)
//   [sp] end of the first row of work
// ============================================================================
FUNC jpeg420_columns
    SAVE_ALL
    USED_COLUMNS
    lsls r3, #2
    adds r3, r1
    push {r3}
    lsrs r2, #8
    mov r8, r2
col_loop:
    mov r3, r8
    lsrs r3, #1
    mov r8, r3
    bcc col_flat        // nothing below row 0
    lsls r3, #24
    bmi col_full        // something below row 3

    ldmia r0!, {r3-r6}
    subs r0, #16
    movs r2, #0
    movs r7, #0
    stmia r0!, {r2, r7}
    stmia r0!, {r2, r7}
    adds r0, #16
    mov lr, r0
    IDCT4
col_store:
    movs r0, #128
    adds r0, r1
    mov r3, r9
    adds r7, r3, r2
    subs r3, r2
    str r7, [r1, #0]
    str r3, [r0, #96]
    mov r3, r10
    adds r7, r3, r6
    subs r3, r6
    str r7, [r1, #32]
    str r3, [r0, #64]
    mov r3, r11
    adds r7, r3, r4
    subs r3, r4
    str r7, [r1, #64]
    str r3, [r0, #32]
    mov r3, r12
    subs r7, r3, r5
    adds r3, r5
    str r7, [r1, #96]
    str r3, [r0, #0]
    mov r0, lr
col_next:
    adds r1, #4
    ldr r7, [sp]
    cmp r1, r7
    bne col_loop
    add sp, #4
    RESTORE_ALL

col_flat:
    ldr r3, [r0]
    movs r4, #0
    str r4, [r0]
    adds r0, #32
    movs r7, #128
    adds r7, r1
    str r3, [r1, #0]
    str r3, [r1, #32]
    str r3, [r1, #64]
    str r3, [r1, #96]
    str r3, [r7, #0]
    str r3, [r7, #32]
    str r3, [r7, #64]
    str r3, [r7, #96]
    b col_next

col_full:
    IDCT8
    movs r3, #0
    movs r7, #0
    stmia r0!, {r3, r7}
    stmia r0!, {r3, r7}
    stmia r0!, {r3, r7}
    stmia r0!, {r3, r7}
    mov lr, r0
    b col_store
    .ltorg

// ============================================================================
// Second pass. BUTTERFLY turns the t values into the eight samples, still with
// 8 fraction bits (FRACTION in jpeg420.c), and clamps them to 0..65535:
//   r9 r10 r11 r12  samples 0..3      r5 r4 r6 r2  samples 4..7
// Clobbers r0, r1, r3, r7.
// ============================================================================
.macro BUTTERFLY
    mov r3, r9
    adds r0, r3, r2
    subs r2, r3, r2
    mov r9, r0
    movs r1, r0
    orrs r1, r2
    mov r3, r10
    adds r0, r3, r6
    subs r6, r3, r6
    mov r10, r0
    orrs r1, r0
    orrs r1, r6
    mov r3, r11
    adds r0, r3, r4
    subs r4, r3, r4
    mov r11, r0
    orrs r1, r0
    orrs r1, r4
    mov r3, r12
    subs r0, r3, r5
    adds r5, r3, r5
    mov r12, r0
    orrs r1, r0
    orrs r1, r5
    lsrs r1, #16        // any sample negative or above 65535?
    beq 9f
    bl clamp_samples
9:
.endm

.macro CLAMP reg
    asrs r3, \reg, #31
    bics \reg, r3
    cmp \reg, r7
    ble 8f
    movs \reg, r7
8:
.endm

.macro CLAMP_HIGH reg
    mov r0, \reg
    CLAMP r0
    mov \reg, r0
.endm

    .section .time_critical.jpeg420_clamp, "ax", %progbits
    .balign 4
    .thumb_func
clamp_samples:
    ldr r7, =65535
    CLAMP r2
    CLAMP r4
    CLAMP r5
    CLAMP r6
    CLAMP_HIGH r9
    CLAMP_HIGH r10
    CLAMP_HIGH r11
    CLAMP_HIGH r12
    bx lr
    .ltorg

// ============================================================================
// void jpeg420_rows_c(const int32_t *work, uint16_t *out, uint32_t flags)
//   [sp] out  [sp, #4] end of work  [sp, #8] work
// ============================================================================
.macro CHROMA_OUT       // samples -> out[0, 2, .. 14] as sample * 8
    ldr r0, [sp, #0]
    mov r1, r9
    mov r3, r10
    lsrs r1, #8
    lsls r1, #3
    strh r1, [r0, #0]
    lsrs r3, #8
    lsls r3, #3
    strh r3, [r0, #4]
    mov r1, r11
    mov r3, r12
    lsrs r1, #8
    lsls r1, #3
    strh r1, [r0, #8]
    lsrs r3, #8
    lsls r3, #3
    strh r3, [r0, #12]
    lsrs r5, #8
    lsls r5, #3
    strh r5, [r0, #16]
    lsrs r4, #8
    lsls r4, #3
    strh r4, [r0, #20]
    lsrs r6, #8
    lsls r6, #3
    strh r6, [r0, #24]
    lsrs r2, #8
    lsls r2, #3
    strh r2, [r0, #28]
    adds r0, #32
    str r0, [sp, #0]
.endm

.macro NEXT_ROW loop    // advance work, loop until its end
    ldr r0, [sp, #8]
    adds r0, #32
    str r0, [sp, #8]
    ldr r1, [sp, #4]
    cmp r0, r1
    beq 9f
    b \loop
9:
.endm

FUNC jpeg420_rows_c
    SAVE_ALL
    USED_COLUMNS
    movs r4, #255
    adds r4, #1
    adds r4, r0
    sub sp, #12
    str r1, [sp, #0]
    str r4, [sp, #4]
    str r0, [sp, #8]
    cmp r3, #4
    blo rows_c2
    beq 1f
    b rows_c8
1:  b rows_c4
rows_c2:
    ldmia r0!, {r3, r4}
    IDCT2
    BUTTERFLY
    CHROMA_OUT
    NEXT_ROW rows_c2
    b rows_c_end
rows_c4:
    ldmia r0!, {r3-r6}
    IDCT4
    BUTTERFLY
    CHROMA_OUT
    NEXT_ROW rows_c4
rows_c_end:
    add sp, #12
    RESTORE_ALL
    .ltorg
rows_c8:
    IDCT8
    BUTTERFLY
    CHROMA_OUT
    NEXT_ROW rows_c8
    b rows_c_end
    .ltorg

// ============================================================================
// void jpeg420_rows_y565(const int32_t *work, uint8_t *out, uint32_t flags,
//                        const uint8_t *const (*rgb)[3], uint32_t stride)
// void jpeg420_rows_y888(the same, int32_t flip)
// void jpeg420_rows_y444(like y888, but with one chroma sample per pixel)
//   [sp] out  [sp, #4] end of work  [sp, #8] work  [sp, #12] rgb  [sp, #16] stride
//   [sp, #20] flip  r8 dither of the current row (neither with RGB565)
//
// All come from the macro ROWS_Y and differ only in how a pixel is written,
// how many pixels (`share`, 1 or 2) use the same chroma sample in each direction,
// and whether they can dither.
// ============================================================================
// Pixel number n of the row: r5 = sample, r2 r3 r4 = tables, r1 = out.
.macro PIXEL565 n
    lsrs r5, #8
    lsls r5, #1
    ldrh r6, [r2, r5]
    ldrh r7, [r3, r5]
    orrs r6, r7
    ldrh r7, [r4, r5]
    orrs r6, r7
    strh r6, [r1, #(\n * 2)]
.endm

.macro PIXEL888 n       // the index has two fraction bits (FINE in jpeg420.c)
    lsrs r5, #6
    ldrb r6, [r2, r5]
    strb r6, [r1, #(\n * 3)]
    ldrb r6, [r3, r5]
    strb r6, [r1, #(\n * 3 + 1)]
    ldrb r6, [r4, r5]
    strb r6, [r1, #(\n * 3 + 2)]
.endm

// Before the second pixel of a pair: load its own chroma sample, if it has one.
.macro SECOND share
.if \share == 1
    ldmia r0!, {r2-r4}
.endif
.endm

.macro LUMA_OUT pixel, share
    push {r2, r4, r5, r6}
    ldr r1, [sp, #16]
    ldr r0, [sp, #28]
    ldmia r0!, {r2-r4}  // where this chroma sample's Y starts in the R, G, B tables
    mov r5, r9
    \pixel 0
    SECOND \share
    mov r5, r10
    \pixel 1
    ldmia r0!, {r2-r4}
    mov r5, r11
    \pixel 2
    SECOND \share
    mov r5, r12
    \pixel 3
    ldmia r0!, {r2-r4}
    ldr r5, [sp, #8]
    \pixel 4
    SECOND \share
    ldr r5, [sp, #4]
    \pixel 5
    ldmia r0!, {r2-r4}
    ldr r5, [sp, #12]
    \pixel 6
    SECOND \share
    ldr r5, [sp, #0]
    \pixel 7
    add sp, #16
    ldr r2, [sp, #16]
    adds r1, r2
    str r1, [sp, #0]
.endm

// With share = 2, each chroma row serves two pixel rows, and r0 is 4 samples into
// the current one. Otherwise it is at the next row already.
.macro NEXT_LUMA_ROW loop, share
    ldr r3, [sp, #8]
    adds r3, #32
    str r3, [sp, #8]
    ldr r4, [sp, #4]
    subs r4, r3
    beq 9f
.if \share == 2
    lsls r4, #26        // rows left: odd -> same chroma row again
    bne 8f
    adds r0, #48
.endif
    str r0, [sp, #12]
8:  movs r0, r3
    b \loop
9:
.endm

// Before BUTTERFLY: add the dither to the even samples of the row, subtract it from
// the odd ones, and get the next row's. 9 cycles.
.macro DITHER_ROW
    mov r7, r8
    adds r2, r7
    subs r6, r7
    adds r4, r7
    adds r5, r7
    ldr r3, [sp, #20]
    eors r7, r3
    mov r8, r7
.endm

.macro ROWS_Y name, pixel, share, dither
FUNC \name
    SAVE_ALL
    ldr r7, [sp, #36]   // stride
    movs r5, r3
.if \dither
    ldr r6, [sp, #40]   // flip
    asrs r4, r6, #2
    subs r4, r6, r4
    mov r8, r4
.endif
    USED_COLUMNS
    movs r4, #255
    adds r4, #1
    adds r4, r0
    sub sp, #24
    str r1, [sp, #0]
    str r4, [sp, #4]
    str r0, [sp, #8]
    str r5, [sp, #12]
    str r7, [sp, #16]
.if \dither
    str r6, [sp, #20]
.endif
    cmp r3, #4
    blo \name\()_2
    beq 1f
    b \name\()_8
1:  b \name\()_4
\name\()_2:
    ldmia r0!, {r3, r4}
    IDCT2
.if \dither
    DITHER_ROW
.endif
    BUTTERFLY
    LUMA_OUT \pixel, \share
    NEXT_LUMA_ROW \name\()_2, \share
\name\()_end:
    add sp, #24
    RESTORE_ALL
    .ltorg
\name\()_4:
    ldmia r0!, {r3-r6}
    IDCT4
.if \dither
    DITHER_ROW
.endif
    BUTTERFLY
    LUMA_OUT \pixel, \share
    NEXT_LUMA_ROW \name\()_4, \share
    b \name\()_end
    .ltorg
\name\()_8:
    IDCT8
.if \dither
    DITHER_ROW
.endif
    BUTTERFLY
    LUMA_OUT \pixel, \share
    NEXT_LUMA_ROW \name\()_8, \share
    b \name\()_end
    .ltorg
.endm

    ROWS_Y jpeg420_rows_y565, PIXEL565, 2, 0
    ROWS_Y jpeg420_rows_y888, PIXEL888, 2, 1
    ROWS_Y jpeg420_rows_y444, PIXEL888, 1, 1

// ============================================================================
// void jpeg420_chroma(const uint16_t (*cbcr)[2], const uint8_t *(*rgb)[3],
//                     const cb_entry_t *cb, const cr_entry_t *cr)
// ============================================================================
FUNC jpeg420_chroma
    push {r4-r7, lr}
    movs r7, #255
    adds r7, #1
    adds r7, r0
    mov r12, r7
1:
    .rept 4
    ldrh r7, [r0, #0]
    adds r7, r2
    ldmia r7!, {r5, r6} // Cb: green, blue
    ldrh r7, [r0, #2]
    adds r0, #4
    adds r7, r3
    ldr r4, [r7, #0]    // Cr: red, green offset
    ldr r7, [r7, #4]
    adds r5, r7
    stmia r1!, {r4-r6}
    .endr
    cmp r0, r12
    bne 1b
    pop {r4-r7, pc}

// void jpeg420_chroma_fill(const uint8_t *(*rgb)[3], const uint8_t *const entry[3])
FUNC jpeg420_chroma_fill
    push {r4, lr}
    ldmia r1!, {r2-r4}
    movs r1, #8
1:
    .rept 8
    stmia r0!, {r2-r4}
    .endr
    subs r1, #1
    bne 1b
    pop {r4, pc}

#endif
