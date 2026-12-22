        movw r10, 0x0000
        movt r10, 0x00f0
        movw sp, 0x8000
        movw r0, msg
        call puts
        nop
        movi r1, 0
        movi r2, 100
sum:    add r1, r1, r2
        addi r2, -1
        cmpi r2, 0
        b ne, sum
        mov r0, r1
        call puthex
        nop
        movi r3, 10
        stb r3, [r10, 0]
        movi r4, 0
        movi r5, 1
        movi r6, 10
fib:    add r7, r4, r5
        mov r4, r5
        mov r5, r7
        addi r6, -1
        cmpi r6, 0
        b ne, fib
        stw r4, [r10, 4]
halt:   jmp halt
        nop

puts:   ldb r1, [r0, 0]
        cmpi r1, 0
        b eq, done
        stb r1, [r10, 0]
        addi r0, 1
        jmp puts
        nop
done:   ret
        nop

puthex: movi r2, 8
        movi r5, 28
digit:  mov r3, r0
        shr r3, r5
        movi r6, 15
        and r3, r3, r6
        cmpi r3, 9
        b hi, letter
        addi r3, 48
        jmp emit
        nop
letter: addi r3, 87
emit:   stb r3, [r10, 0]
        addi r5, -4
        addi r2, -1
        cmpi r2, 0
        b ne, digit
        ret
        nop

msg:    .asciz "hello from little\n"
