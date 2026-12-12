/* ARMv4T SHA-256 compression helpers for the native Palm resource.
 * Both routines are leaf functions. Save r4-r11 and lr so r12 and lr
 * can hold scratch values. Neither routine needs writable globals. */
.syntax unified
.arm
.text
.p2align 2

/* For word t, r0 + 4*step points to W[t-16] (old), x is W[t-15]
 * and y holds W[t-2]. Combine those with W[t-7] at byte offset 36.
 * After its last use, old can be replaced by old+K in the schedule. */
.macro expand step,old,x,y,k
    ldr r12,[r0,#(36+4*\step)]
    ror lr,\y,#17
    eor lr,lr,\y,ror #19
    add r12,r12,\old
    eor lr,lr,\y,lsr #10
    add \k,\k,\old
    add \y,r12,lr
    ror r12,\x,#7
    eor r12,r12,\x,ror #18
    eor r12,r12,\x,lsr #3
    add \y,\y,r12
    str \y,[r0,#(64+4*\step)]
.endm

/* Compute three words from four consecutive inputs, retaining the two
 * most recent expansion results across groups in r2 and r3. */
.macro expand_three even,odd
    ldm r0,{r4-r7}
    ldmia r1!,{r8-r10}
    expand 0,r4,r5,\even,r8
    expand 1,r5,r6,\odd,r9
    expand 2,r6,r7,\even,r10
    stmia r0!,{r8-r10}
.endm

/* r0 = schedule, r1 = input bytes, r2 = round constants. Stack 36 bytes. */
.global sha256_arm_prepare
.type sha256_arm_prepare,%function
sha256_arm_prepare:
    push {r4-r11,lr}
    tst r1,#3
    bne 2f
    /* Byte-swap aligned words by exchanging alternate bytes, then
     * rotating. Reuse the 0x00ff00ff mask for the entire block. */
    mov r11,#255
    orr r11,r11,r11,lsl #16
    .rept 2
        ldmia r1!,{r3-r10}
        .irp v,r3,r4,r5,r6,r7,r8,r9,r10
            eor r12,\v,\v,ror #16
            and r12,r11,r12,lsr #8
            eor \v,r12,\v,ror #8
        .endr
        stmia r0!,{r3-r10}
    .endr
    b 3f
2:
    /* No unaligned word loads or reads outside the 64-byte buffer. */
    .set off,0
    .rept 2
        .irp v,r3,r4,r5,r6,r7,r8,r9,r10
            ldrb \v,[r1,#(off+3)]
            ldrb r11,[r1,#off]
            ldrb r12,[r1,#(off+1)]
            ldrb lr,[r1,#(off+2)]
            orr \v,\v,r11,lsl #24
            orr \v,\v,r12,lsl #16
            orr \v,\v,lr,lsl #8
            .set off,off+4
        .endr
        stmia r0!,{r3-r10}
    .endr
3:
    /* r9 and r10 still contain W[14] and W[15]. Expand 48 words. */
    mov r1,r2
    mov r2,r9
    mov r3,r10
    sub r0,r0,#64
    mov r11,#8
4:
    expand_three r2,r3
    expand_three r3,r2
    subs r11,r11,#1
    bne 4b

    /* Fold in the constants for the last sixteen words. */
    .rept 4
        ldm r0,{r2-r5}
        ldmia r1!,{r6-r9}
        add r2,r2,r6
        add r3,r3,r7
        add r4,r4,r8
        add r5,r5,r9
        stmia r0!,{r2-r5}
    .endr
    pop {r4-r11,lr}
    bx lr
.size sha256_arm_prepare,.-sha256_arm_prepare

/* Each schedule word already includes its round constant. Factoring
 * the shared rotation out of each sigma lets ADD perform that rotation.
 * t = h + (W+K) + Choose(e,f,g) + big_sigma1(e)
 * d += t; h = t + big_sigma0(a) + Majority(a,b,c)
 * On entry bc=b^c. Pass tmp as bc next round, since tmp=a^b. */
.macro round a,b,c,d,e,f,g,h,word,bc,tmp
    add \h,\h,\word
    eor \tmp,\e,\e,ror #5
    eor \tmp,\tmp,\e,ror #19
    add \h,\h,\tmp,ror #6
    eor \tmp,\f,\g
    and \tmp,\tmp,\e
    eor \tmp,\tmp,\g
    add \h,\h,\tmp
    add \d,\d,\h
    eor \tmp,\a,\a,ror #11
    eor \tmp,\tmp,\a,ror #20
    add \h,\h,\tmp,ror #2
    eor \tmp,\a,\b
    and \bc,\bc,\tmp
    eor \bc,\bc,\b
    add \h,\h,\bc
.endm

/* r0 = chaining state, r1 = shared schedule. Stack 40 bytes.
 * r2-r9 hold the working state throughout. Rotate the register roles
 * every round and alternate r10/r11 for the saved XOR and scratch.
 * Saving the state pointer frees r0 for the loop counter. */
.global sha256_arm_apply
.type sha256_arm_apply,%function
sha256_arm_apply:
    push {r0,r4-r11,lr}
    ldm r0,{r2-r9}
    mov r0,#8
    eor r10,r3,r4
1:
    ldmia r1!,{r11,r12,lr}
    round r2,r3,r4,r5,r6,r7,r8,r9,r11,r10,r11
    round r9,r2,r3,r4,r5,r6,r7,r8,r12,r11,r10
    round r8,r9,r2,r3,r4,r5,r6,r7,lr,r10,r11
    ldmia r1!,{r10,r12,lr}
    round r7,r8,r9,r2,r3,r4,r5,r6,r10,r11,r10
    round r6,r7,r8,r9,r2,r3,r4,r5,r12,r10,r11
    round r5,r6,r7,r8,r9,r2,r3,r4,lr,r11,r10
    ldmia r1!,{r11,r12}
    round r4,r5,r6,r7,r8,r9,r2,r3,r11,r10,r11
    round r3,r4,r5,r6,r7,r8,r9,r2,r12,r11,r10
    subs r0,r0,#1
    bne 1b

    /* Add the original state in two halves, then write back all eight. */
    pop {r0}
    ldmia r0!,{r10,r11,r12,lr}
    add r2,r2,r10
    add r3,r3,r11
    add r4,r4,r12
    add r5,r5,lr
    ldmia r0!,{r10,r11,r12,lr}
    add r6,r6,r10
    add r7,r7,r11
    add r8,r8,r12
    add r9,r9,lr
    stmdb r0!,{r2-r9}
    pop {r4-r11,lr}
    bx lr
.size sha256_arm_apply,.-sha256_arm_apply
