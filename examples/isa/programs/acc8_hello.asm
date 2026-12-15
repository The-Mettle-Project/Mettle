        lsp 0xfe00
        jsr puts
        lda #0
        sta fa
        lda #1
        sta fb
        ldi y, #10
fib:    lda fa
        clc
        adc fb
        tai x
        lda fb
        sta fa
        tia x
        sta fb
        dec y
        b ne, fib
        lda fa
        jsr putdec
        lda #10
        sta 0xff00
        lda fa
        sta 0xff01
halt:   jmp halt

puts:   ldi x, #0
next:   lda msg,x
        cmp #0
        b eq, pdone
        sta 0xff00
        inc x
        jmp next
pdone:  rts

putdec: ldi x, #0
tens:   cmp #10
        b cc, ones
        sec
        sbc #10
        inc x
        jmp tens
ones:   push
        tia x
        clc
        adc #48
        sta 0xff00
        pop
        clc
        adc #48
        sta 0xff00
        rts

fa:     .byte 0
fb:     .byte 0
msg:    .asciz "hello from acc8\n"
