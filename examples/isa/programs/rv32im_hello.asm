        lui t0, 0x10000
        lui sp, 0x80100
        lui a0, (msg + 0x800) >> 12
        addi a0, a0, ((msg & 0xfff) ^ 0x800) - 0x800
        jal ra, puts
        addi a1, zero, 0
        addi a2, zero, 100
sum:    add a1, a1, a2
        addi a2, a2, -1
        bnez a2, sum
        mv a0, a1
        jal ra, putdec
        addi a3, zero, 10
        sb a3, 0(t0)
        addi a0, zero, -7
        addi a1, zero, 6
        mul a0, a0, a1
        addi a1, zero, 4
        div a0, a0, a1
        neg a0, a0
        jal ra, putdec
        addi a3, zero, 10
        sb a3, 0(t0)
        addi a4, zero, 0
        addi a5, zero, 1
        addi a6, zero, 10
fib:    add a7, a4, a5
        mv a4, a5
        mv a5, a7
        addi a6, a6, -1
        bnez a6, fib
        lui t1, 0x100
        slli a4, a4, 16
        lui t2, 3
        addi t2, t2, 0x333
        or a4, a4, t2
        sw a4, 0(t1)
halt:   j halt

puts:   lbu t3, 0(a0)
        beqz t3, done
        sb t3, 0(t0)
        addi a0, a0, 1
        j puts
done:   ret

putdec: addi t3, sp, -1
        mv t4, t3
        addi t5, zero, 10
digits: remu t6, a0, t5
        addi t6, t6, 48
        addi t4, t4, -1
        sb t6, 0(t4)
        divu a0, a0, t5
        bnez a0, digits
print:  lbu t6, 0(t4)
        sb t6, 0(t0)
        addi t4, t4, 1
        bne t4, t3, print
        ret

msg:    .asciz "hello from rv32im\n"
