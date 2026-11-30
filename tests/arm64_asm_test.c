#include "codegen/asm/arm64_asm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
static int g_pass = 0;

static const struct {
  const char *text;
  unsigned word;
} SINGLE[] = {
    {"add x0, x1, x2", 0x8b020020U},
    {"add w3, w4, w5", 0x0b050083U},
    {"add x0, x1, #1", 0x91000420U},
    {"add x0, x1, #4095", 0x913ffc20U},
    {"add x0, x1, #4096", 0x91400420U},
    {"add x0, x1, #1, lsl #12", 0x91400420U},
    {"add sp, sp, #16", 0x910043ffU},
    {"add x29, sp, #0", 0x910003fdU},
    {"add x0, sp, x1", 0x8b2163e0U},
    {"add x0, x1, x2, lsl #3", 0x8b020c20U},
    {"add x0, x1, x2, asr #63", 0x8b82fc20U},
    {"add x0, x1, w2, uxtw", 0x8b224020U},
    {"add x0, x1, w2, sxtw #2", 0x8b22c820U},
    {"add w0, w1, w2, uxtb", 0x0b220020U},
    {"add x0, x1, x2, sxtx #1", 0x8b22e420U},
    {"adds x0, x1, #7", 0xb1001c20U},
    {"adds w0, w1, w2, lsr #5", 0x2b421420U},
    {"sub x0, x1, #16", 0xd1004020U},
    {"sub sp, sp, #32", 0xd10083ffU},
    {"sub x0, x1, x2", 0xcb020020U},
    {"subs x0, x1, x2", 0xeb020020U},
    {"subs w0, w1, #1", 0x71000420U},
    {"add x0, x1, #-8", 0xd1002020U},
    {"sub x0, x1, #-8", 0x91002020U},
    {"cmp x0, #5", 0xf100141fU},
    {"cmp w0, w1", 0x6b01001fU},
    {"cmp x0, x1, lsl #2", 0xeb01081fU},
    {"cmp sp, x1", 0xeb2163ffU},
    {"cmn x0, #1", 0xb100041fU},
    {"cmn w3, w4", 0x2b04007fU},
    {"neg x0, x1", 0xcb0103e0U},
    {"neg w0, w1, lsl #2", 0x4b010be0U},
    {"negs x2, x3", 0xeb0303e2U},
    {"and x0, x1, x2", 0x8a020020U},
    {"and x0, x1, #0xff", 0x92401c20U},
    {"and w0, w1, #0xffff0000", 0x12103c20U},
    {"and sp, x1, #0xfffffffffffffff0", 0x927cec3fU},
    {"ands x0, x1, #1", 0xf2400020U},
    {"ands w2, w3, w4, ror #7", 0x6ac41c62U},
    {"orr x0, x1, x2", 0xaa020020U},
    {"orr x0, x1, #0x5555555555555555", 0xb200f020U},
    {"orr w0, w1, #0x7f", 0x32001820U},
    {"eor x0, x1, x2, lsl #1", 0xca020420U},
    {"eor w0, w0, #0x80000000", 0x52010000U},
    {"bic x0, x1, x2", 0x8a220020U},
    {"bics w0, w1, w2", 0x6a220020U},
    {"orn x0, x1, x2", 0xaa220020U},
    {"eon x0, x1, x2, lsr #3", 0xca620c20U},
    {"tst x0, #7", 0xf240081fU},
    {"tst w0, w1", 0x6a01001fU},
    {"mvn x0, x1", 0xaa2103e0U},
    {"mvn w0, w1, lsl #4", 0x2a2113e0U},
    {"mov x0, x1", 0xaa0103e0U},
    {"mov w0, w1", 0x2a0103e0U},
    {"mov x0, sp", 0x910003e0U},
    {"mov sp, x0", 0x9100001fU},
    {"mov x0, #0", 0xd2800000U},
    {"mov x0, #1", 0xd2800020U},
    {"mov x0, #0xffff", 0xd29fffe0U},
    {"mov x0, #0x10000", 0xd2a00020U},
    {"mov x0, #0xffff00000000", 0xd2dfffe0U},
    {"mov x0, #-1", 0x92800000U},
    {"mov w0, #-1", 0x12800000U},
    {"mov x0, #-2", 0x92800020U},
    {"mov x0, #0xfffffffffffeffff", 0x92a00020U},
    {"mov w0, #0xffff0000", 0x52bfffe0U},
    {"mov x0, #0x5555555555555555", 0xb200f3e0U},
    {"mov w0, #0x7fffffff", 0x12b00000U},
    {"mov x0, xzr", 0xaa1f03e0U},
    {"movz x0, #0x1234, lsl #16", 0xd2a24680U},
    {"movz w0, #5", 0x528000a0U},
    {"movn x0, #0", 0x92800000U},
    {"movk x0, #0xbeef, lsl #48", 0xf2f7dde0U},
    {"movk w1, #0xdead, lsl #16", 0x72bbd5a1U},
    {"lsl x0, x1, #3", 0xd37df020U},
    {"lsl w0, w1, #31", 0x53010020U},
    {"lsr x0, x1, #63", 0xd37ffc20U},
    {"lsr w0, w1, #1", 0x53017c20U},
    {"asr x0, x1, #2", 0x9342fc20U},
    {"asr w0, w1, #30", 0x131e7c20U},
    {"ror x0, x1, #8", 0x93c12020U},
    {"ror w0, w1, #3", 0x13810c20U},
    {"lsl x0, x1, x2", 0x9ac22020U},
    {"lsr w0, w1, w2", 0x1ac22420U},
    {"asr x0, x1, x2", 0x9ac22820U},
    {"ror x0, x1, x2", 0x9ac22c20U},
    {"lslv x0, x1, x2", 0x9ac22020U},
    {"sxtb x0, w1", 0x93401c20U},
    {"sxth w0, w1", 0x13003c20U},
    {"sxtw x0, w1", 0x93407c20U},
    {"uxtb w0, w1", 0x53001c20U},
    {"uxth w0, w1", 0x53003c20U},
    {"ubfx x0, x1, #4, #8", 0xd3442c20U},
    {"sbfx w0, w1, #3, #5", 0x13031c20U},
    {"ubfiz x0, x1, #2, #10", 0xd37e2420U},
    {"sbfiz x0, x1, #1, #31", 0x937f7820U},
    {"bfi x0, x1, #8, #16", 0xb3783c20U},
    {"bfxil w0, w1, #4, #4", 0x33041c20U},
    {"bfc x0, #3, #4", 0xb37d0fe0U},
    {"ubfm x0, x1, #3, #7", 0xd3431c20U},
    {"sbfm w0, w1, #0, #7", 0x13001c20U},
    {"bfm x0, x1, #60, #3", 0xb37c0c20U},
    {"extr x0, x1, x2, #13", 0x93c23420U},
    {"extr w0, w1, w2, #7", 0x13821c20U},
    {"mul x0, x1, x2", 0x9b027c20U},
    {"mul w0, w1, w2", 0x1b027c20U},
    {"madd x0, x1, x2, x3", 0x9b020c20U},
    {"msub w0, w1, w2, w3", 0x1b028c20U},
    {"mneg x0, x1, x2", 0x9b02fc20U},
    {"smull x0, w1, w2", 0x9b227c20U},
    {"umull x0, w1, w2", 0x9ba27c20U},
    {"smaddl x0, w1, w2, x3", 0x9b220c20U},
    {"umsubl x0, w1, w2, x3", 0x9ba28c20U},
    {"smulh x0, x1, x2", 0x9b427c20U},
    {"umulh x0, x1, x2", 0x9bc27c20U},
    {"sdiv x0, x1, x2", 0x9ac20c20U},
    {"udiv w0, w1, w2", 0x1ac20820U},
    {"adc x0, x1, x2", 0x9a020020U},
    {"adcs w0, w1, w2", 0x3a020020U},
    {"sbc x0, x1, x2", 0xda020020U},
    {"sbcs x0, x1, x2", 0xfa020020U},
    {"ngc x0, x1", 0xda0103e0U},
    {"csel x0, x1, x2, eq", 0x9a820020U},
    {"csel w0, w1, w2, lt", 0x1a82b020U},
    {"csinc x0, x1, x2, ne", 0x9a821420U},
    {"csinv x0, x1, x2, hs", 0xda822020U},
    {"csneg x0, x1, x2, lo", 0xda823420U},
    {"cset x0, eq", 0x9a9f17e0U},
    {"cset w0, gt", 0x1a9fd7e0U},
    {"csetm x0, ne", 0xda9f03e0U},
    {"cinc x0, x1, mi", 0x9a815420U},
    {"cinv w0, w1, pl", 0x5a814020U},
    {"cneg x0, x1, vs", 0xda817420U},
    {"ccmp x0, x1, #4, ne", 0xfa411004U},
    {"ccmp w0, #5, #0, eq", 0x7a450800U},
    {"ccmn x0, #31, #15, al", 0xba5fe80fU},
    {"rbit x0, x1", 0xdac00020U},
    {"rev x0, x1", 0xdac00c20U},
    {"rev w0, w1", 0x5ac00820U},
    {"rev16 x0, x1", 0xdac00420U},
    {"rev32 x0, x1", 0xdac00820U},
    {"clz x0, x1", 0xdac01020U},
    {"cls w0, w1", 0x5ac01420U},
    {"ldr x0, [x1]", 0xf9400020U},
    {"ldr x0, [x1, #8]", 0xf9400420U},
    {"ldr x0, [x1, #32760]", 0xf97ffc20U},
    {"ldr w0, [x1, #4]", 0xb9400420U},
    {"ldr x0, [x1, #-8]", 0xf85f8020U},
    {"ldr x0, [x1, #3]", 0xf8403020U},
    {"ldr x0, [sp, #16]", 0xf9400be0U},
    {"ldr x0, [x1, #16]!", 0xf8410c20U},
    {"ldr x0, [x1], #16", 0xf8410420U},
    {"ldr x0, [x1, #-256]!", 0xf8500c20U},
    {"ldr w0, [x1], #-4", 0xb85fc420U},
    {"ldr x0, [x1, x2]", 0xf8626820U},
    {"ldr x0, [x1, x2, lsl #3]", 0xf8627820U},
    {"ldr w0, [x1, w2, uxtw]", 0xb8624820U},
    {"ldr w0, [x1, w2, sxtw #2]", 0xb862d820U},
    {"ldr x0, [x1, x2, sxtx]", 0xf862e820U},
    {"ldrb w0, [x1]", 0x39400020U},
    {"ldrb w0, [x1, #4095]", 0x397ffc20U},
    {"ldrb w0, [x1, x2]", 0x38626820U},
    {"ldrh w0, [x1, #2]", 0x79400420U},
    {"ldrsb x0, [x1, #1]", 0x39800420U},
    {"ldrsb w0, [x1, #1]", 0x39c00420U},
    {"ldrsh x0, [x1, #2]", 0x79800420U},
    {"ldrsh w0, [x1]", 0x79c00020U},
    {"ldrsw x0, [x1, #4]", 0xb9800420U},
    {"ldrsw x0, [x1], #4", 0xb8804420U},
    {"strb w0, [x1, #1]", 0x39000420U},
    {"strh w0, [x1, #6]", 0x79000c20U},
    {"str x0, [x1]", 0xf9000020U},
    {"str w0, [sp, #12]", 0xb9000fe0U},
    {"str x0, [sp, #-16]!", 0xf81f0fe0U},
    {"str x0, [x1, x2, lsl #3]", 0xf8227820U},
    {"ldur x0, [x1, #-1]", 0xf85ff020U},
    {"ldur w0, [x1, #3]", 0xb8403020U},
    {"stur x0, [x1, #8]", 0xf8008020U},
    {"ldurb w0, [x1, #-1]", 0x385ff020U},
    {"ldursw x0, [x1, #1]", 0xb8801020U},
    {"ldr s0, [x1]", 0xbd400020U},
    {"ldr d0, [x1, #8]", 0xfd400420U},
    {"ldr q0, [x1, #16]", 0x3dc00420U},
    {"ldr b0, [x1]", 0x3d400020U},
    {"ldr h0, [x1, #2]", 0x7d400420U},
    {"str d1, [sp, #8]", 0xfd0007e1U},
    {"str q2, [x0], #32", 0x3c820402U},
    {"str s3, [x0, x1, lsl #2]", 0xbc217803U},
    {"ldp x0, x1, [sp]", 0xa94007e0U},
    {"ldp x0, x1, [sp, #16]", 0xa94107e0U},
    {"ldp x29, x30, [sp], #16", 0xa8c17bfdU},
    {"stp x29, x30, [sp, #-16]!", 0xa9bf7bfdU},
    {"stp w0, w1, [x2, #8]", 0x29010440U},
    {"ldp d8, d9, [sp, #32]", 0x6d4227e8U},
    {"stp q0, q1, [x0, #-64]", 0xad3e0400U},
    {"ldpsw x0, x1, [x2, #8]", 0x69410440U},
    {"ldnp x0, x1, [x2]", 0xa8400440U},
    {"stnp d0, d1, [x2, #16]", 0x6c010440U},
    {"ldxr x0, [x1]", 0xc85f7c20U},
    {"ldxr w0, [x1]", 0x885f7c20U},
    {"ldaxr x0, [x1]", 0xc85ffc20U},
    {"ldxrb w0, [x1]", 0x085f7c20U},
    {"ldaxrh w0, [x1]", 0x485ffc20U},
    {"stxr w2, x0, [x1]", 0xc8027c20U},
    {"stlxr w2, w0, [x1]", 0x8802fc20U},
    {"stxrb w2, w0, [x1]", 0x08027c20U},
    {"ldar x0, [x1]", 0xc8dffc20U},
    {"ldarb w0, [x1]", 0x08dffc20U},
    {"stlr x0, [x1]", 0xc89ffc20U},
    {"stlrh w0, [x1]", 0x489ffc20U},
    {"ldadd x0, x1, [x2]", 0xf8200041U},
    {"ldaddal w0, w1, [x2]", 0xb8e00041U},
    {"ldadda x0, x1, [x2]", 0xf8a00041U},
    {"ldaddl x0, x1, [x2]", 0xf8600041U},
    {"ldaddalb w0, w1, [x2]", 0x38e00041U},
    {"ldclr x0, x1, [x2]", 0xf8201041U},
    {"ldeor w0, w1, [x2]", 0xb8202041U},
    {"ldset x0, x1, [x2]", 0xf8203041U},
    {"ldsmax x0, x1, [x2]", 0xf8204041U},
    {"ldumin w0, w1, [x2]", 0xb8207041U},
    {"stadd x0, [x2]", 0xf820005fU},
    {"staddl w0, [x2]", 0xb860005fU},
    {"stsetb w0, [x2]", 0x3820305fU},
    {"swp x0, x1, [x2]", 0xf8208041U},
    {"swpal w0, w1, [x2]", 0xb8e08041U},
    {"swpb w0, w1, [x2]", 0x38208041U},
    {"cas x0, x1, [x2]", 0xc8a07c41U},
    {"casal w0, w1, [x2]", 0x88e0fc41U},
    {"casa x0, x1, [x2]", 0xc8e07c41U},
    {"casl x0, x1, [x2]", 0xc8a0fc41U},
    {"casb w0, w1, [x2]", 0x08a07c41U},
    {"prfm pldl1keep, [x0]", 0xf9800000U},
    {"prfm pstl2strm, [x0, #64]", 0xf9802013U},
    {"prfm pldl1strm, [x0, #-8]", 0xf89f8001U},
    {"br x0", 0xd61f0000U},
    {"blr x1", 0xd63f0020U},
    {"ret", 0xd65f03c0U},
    {"ret x2", 0xd65f0040U},
    {"nop", 0xd503201fU},
    {"yield", 0xd503203fU},
    {"wfe", 0xd503205fU},
    {"wfi", 0xd503207fU},
    {"sev", 0xd503209fU},
    {"sevl", 0xd50320bfU},
    {"isb", 0xd5033fdfU},
    {"dsb sy", 0xd5033f9fU},
    {"dsb ish", 0xd5033b9fU},
    {"dmb ishld", 0xd50339bfU},
    {"dmb oshst", 0xd50332bfU},
    {"clrex", 0xd5033f5fU},
    {"svc #0", 0xd4000001U},
    {"hvc #1", 0xd4000022U},
    {"brk #0x3e8", 0xd4207d00U},
    {"hlt #0", 0xd4400000U},
    {"eret", 0xd69f03e0U},
    {"mrs x0, tpidr_el0", 0xd53bd040U},
    {"msr tpidr_el0, x1", 0xd51bd041U},
    {"mrs x0, nzcv", 0xd53b4200U},
    {"msr nzcv, x0", 0xd51b4200U},
    {"mrs x0, cntvct_el0", 0xd53be040U},
    {"mrs x0, cntfrq_el0", 0xd53be000U},
    {"mrs x1, fpcr", 0xd53b4401U},
    {"msr fpsr, x2", 0xd51b4422U},
    {"mrs x0, s3_3_c13_c0_2", 0xd53bd040U},
    {"msr daifset, #2", 0xd50342dfU},
    {"msr daifclr, #15", 0xd5034fffU},
    {"dc civac, x0", 0xd50b7e20U},
    {"dc zva, x1", 0xd50b7421U},
    {"ic iallu", 0xd508751fU},
    {"ic ivau, x2", 0xd50b7522U},
    {"tlbi vmalle1", 0xd508871fU},
    {"tlbi vae1is, x3", 0xd5088323U},
    {"fmov s0, s1", 0x1e204020U},
    {"fmov d0, d1", 0x1e604020U},
    {"fmov s0, w1", 0x1e270020U},
    {"fmov w0, s1", 0x1e260020U},
    {"fmov d0, x1", 0x9e670020U},
    {"fmov x0, d1", 0x9e660020U},
    {"fadd s0, s1, s2", 0x1e222820U},
    {"fadd d0, d1, d2", 0x1e622820U},
    {"fsub d0, d1, d2", 0x1e623820U},
    {"fmul s0, s1, s2", 0x1e220820U},
    {"fdiv d0, d1, d2", 0x1e621820U},
    {"fmax d0, d1, d2", 0x1e624820U},
    {"fminnm s0, s1, s2", 0x1e227820U},
    {"fnmul d0, d1, d2", 0x1e628820U},
    {"fabs d0, d1", 0x1e60c020U},
    {"fneg s0, s1", 0x1e214020U},
    {"fsqrt d0, d1", 0x1e61c020U},
    {"frintz d0, d1", 0x1e65c020U},
    {"frinta s0, s1", 0x1e264020U},
    {"fmadd d0, d1, d2, d3", 0x1f420c20U},
    {"fmsub s0, s1, s2, s3", 0x1f028c20U},
    {"fnmadd d0, d1, d2, d3", 0x1f620c20U},
    {"fnmsub d0, d1, d2, d3", 0x1f628c20U},
    {"fcmp d0, d1", 0x1e612000U},
    {"fcmp s0, #0.0", 0x1e202008U},
    {"fcmpe d0, d1", 0x1e612010U},
    {"fcsel d0, d1, d2, gt", 0x1e62cc20U},
    {"fcvt d0, s1", 0x1e22c020U},
    {"fcvt s0, d1", 0x1e624020U},
    {"fcvt h0, s1", 0x1e23c020U},
    {"fcvt s0, h1", 0x1ee24020U},
    {"fcvt d0, h1", 0x1ee2c020U},
    {"fcvt h0, d1", 0x1e63c020U},
    {"scvtf d0, x1", 0x9e620020U},
    {"scvtf s0, w1", 0x1e220020U},
    {"ucvtf d0, w1", 0x1e630020U},
    {"fcvtzs x0, d1", 0x9e780020U},
    {"fcvtzs w0, s1", 0x1e380020U},
    {"fcvtzu x0, s1", 0x9e390020U},
    {"fcvtns x0, d1", 0x9e600020U},
    {"fcvtms w0, d1", 0x1e700020U},
    {"fcvtas x0, s1", 0x9e240020U},
    {"fadd h0, h1, h2", 0x1ee22820U},
};

static const char BLOCK[] =
    "start:\n"
    "  cbz x0, done\n"
    "  sub x0, x0, #1\n"
    "  b.ne start\n"
    "1: add x1, x1, #1\n"
    "  tbnz w1, #3, 1b\n"
    "  b 2f\n"
    "  nop\n"
    "2: adr x2, start\n"
    "  ldr x3, lit\n"
    "  bl external_fn\n"
    "  b external_fn\n"
    "  adrp x4, some_global\n"
    "  add x4, x4, :lo12:some_global\n"
    "  ldr x5, [x4, :lo12:some_global]\n"
    "  ldr w6, [x4, :lo12:other+4]\n"
    "  strb w7, [x4, :lo12:other+1]\n"
    "  ldr q0, [x4, :lo12:vec]\n"
    "done:\n"
    "  ret // trailing\n"
    "  .p2align 3\n"
    "lit:\n"
    "  .quad 0x1122334455667788\n"
    "  .quad external_fn+16\n"
    "  .word 7, -1\n"
    "  .hword 0x1234\n"
    "  .byte 1, 2\n"
    "  .ascii \"ab\\n\"\n"
    "  .asciz \"c\\x41\"\n"
    "  .balign 4\n"
    "  .zero 3, 0xaa\n"
    "  .balign 8\n"
    "  .quad lit\n"
    ;

static const char BLOCK_BYTES[] =
    "200200b4000400d1c1ffff5421040091e1ff1f37020000141f2003d522ffff10"
    "4301005800000094000000140400009084000091850040f9860040b987000039"
    "8000c03dc0035fd68877665544332211000000000000000007000000ffffffff"
    "3412010261620a6341000000aaaaaa000000000000000000"
    ;

static void check(int ok, const char *what) {
  if (ok) {
    g_pass++;
  } else {
    g_fail++;
    printf("  FAIL %s\n", what);
  }
}

static unsigned word_at(const Arm64AsmResult *r, size_t offset) {
  return (unsigned)r->code[offset] | (unsigned)r->code[offset + 1] << 8 |
         (unsigned)r->code[offset + 2] << 16 | (unsigned)r->code[offset + 3] << 24;
}

static void test_single(void) {
  size_t i;
  printf("single instructions against GNU as:\n");
  for (i = 0; i < sizeof(SINGLE) / sizeof(SINGLE[0]); i++) {
    Arm64AsmResult r;
    char error[256];
    int line = 0;
    if (!arm64_asm_assemble(SINGLE[i].text, NULL, &r, error, sizeof(error), &line)) {
      g_fail++;
      printf("  FAIL %-36s %s\n", SINGLE[i].text, error);
      continue;
    }
    if (r.size != 4 || word_at(&r, 0) != SINGLE[i].word) {
      g_fail++;
      printf("  FAIL %-36s got %08x want %08x\n", SINGLE[i].text,
             r.size == 4 ? word_at(&r, 0) : 0u, SINGLE[i].word);
    } else {
      g_pass++;
    }
    arm64_asm_result_destroy(&r);
  }
}

typedef struct {
  size_t offset;
  Arm64AsmFixupKind kind;
  const char *symbol;
  long long addend;
  int shift;
} ExpectedFixup;

static void test_block(void) {
  static const ExpectedFixup expected[] = {
      {0x24, ARM64_ASM_FIXUP_CALL26, "external_fn", 0, 0},
      {0x28, ARM64_ASM_FIXUP_JUMP26, "external_fn", 0, 0},
      {0x2c, ARM64_ASM_FIXUP_PAGE21, "some_global", 0, 0},
      {0x30, ARM64_ASM_FIXUP_ADD_LO12, "some_global", 0, 0},
      {0x34, ARM64_ASM_FIXUP_LDST_LO12, "some_global", 0, 3},
      {0x38, ARM64_ASM_FIXUP_LDST_LO12, "other", 4, 2},
      {0x3c, ARM64_ASM_FIXUP_LDST_LO12, "other", 1, 0},
      {0x40, ARM64_ASM_FIXUP_LDST_LO12, "vec", 0, 4},
      {0x50, ARM64_ASM_FIXUP_ABS64, "external_fn", 16, 0},
      {0x70, ARM64_ASM_FIXUP_ABS64, NULL, 0x48, 0},
  };
  Arm64AsmResult r;
  char error[256];
  char hex[1024];
  int line = 0;
  size_t i;
  printf("a block with labels, data and relocations against GNU as:\n");
  if (!arm64_asm_assemble(BLOCK, NULL, &r, error, sizeof(error), &line)) {
    g_fail++;
    printf("  FAIL block line %d: %s\n", line, error);
    return;
  }
  for (i = 0; i < r.size && i * 2 + 2 < sizeof(hex); i++) {
    snprintf(hex + i * 2, 3, "%02x", r.code[i]);
  }
  hex[r.size * 2] = '\0';
  check(strcmp(hex, BLOCK_BYTES) == 0, "block bytes");
  check(r.fixup_count == sizeof(expected) / sizeof(expected[0]), "block relocation count");
  for (i = 0; i < r.fixup_count && i < sizeof(expected) / sizeof(expected[0]); i++) {
    const Arm64AsmFixup *f = &r.fixups[i];
    int same = f->offset == expected[i].offset && f->kind == expected[i].kind &&
               f->addend == expected[i].addend &&
               (f->kind != ARM64_ASM_FIXUP_LDST_LO12 || f->ldst_shift == expected[i].shift) &&
               ((!f->symbol && !expected[i].symbol) ||
                (f->symbol && expected[i].symbol && strcmp(f->symbol, expected[i].symbol) == 0));
    char what[64];
    snprintf(what, sizeof(what), "block relocation %zu", i);
    check(same, what);
  }
  arm64_asm_result_destroy(&r);
}

static int resolve(void *context, const char *name, Arm64AsmBinding *out,
                   char *error, size_t error_size) {
  (void)context;
  if (strcmp(name, "a") == 0) {
    out->kind = ARM64_ASM_BINDING_STACK;
    out->base = 29;
    out->offset = -16;
    out->bytes = 8;
    return 1;
  }
  if (strcmp(name, "far") == 0) {
    out->kind = ARM64_ASM_BINDING_STACK;
    out->base = 29;
    out->offset = -8192;
    out->bytes = 8;
    return 1;
  }
  if (strcmp(name, "g") == 0) {
    out->kind = ARM64_ASM_BINDING_SYMBOL;
    out->bytes = 4;
    out->symbol = malloc(2);
    strcpy(out->symbol, "g");
    return 1;
  }
  snprintf(error, error_size, "`{%s}` names nothing", name);
  return 0;
}

static void test_bindings(void) {
  static const unsigned want[] = {0xf85f03a0u, 0x90000010u, 0x91000210u,
                                  0xb9000201u, 0xd10043a2u, 0x90000009u,
                                  0x91000129u, 0xb9400129u, 0xd1400bb0u,
                                  0xf9400203u};
  Arm64AsmConfig config = {resolve, NULL};
  Arm64AsmResult r;
  char error[256];
  int line = 0;
  size_t i;
  printf("bindings to a frame slot and a global:\n");
  if (!arm64_asm_assemble("ldr x0, {a}\nstr w1, {g}\nadr x2, {a}\nldr w9, {g}\n"
                          "ldr x3, {far}\n",
                          &config, &r, error, sizeof(error), &line)) {
    g_fail++;
    printf("  FAIL bindings line %d: %s\n", line, error);
    return;
  }
  check(r.size == sizeof(want), "binding expansion size");
  for (i = 0; i * 4 < r.size && i < sizeof(want) / sizeof(want[0]); i++) {
    char what[48];
    snprintf(what, sizeof(what), "binding word %zu", i);
    check(word_at(&r, i * 4) == want[i], what);
  }
  check(r.fixup_count == 4 && r.fixups[0].kind == ARM64_ASM_FIXUP_PAGE21 &&
            r.fixups[1].kind == ARM64_ASM_FIXUP_ADD_LO12 &&
            strcmp(r.fixups[0].symbol, "g") == 0 && r.fixups[0].offset == 4 &&
            r.fixups[2].offset == 20,
        "binding relocations");
  arm64_asm_result_destroy(&r);
}

static void test_refusals(void) {
  static const struct {
    const char *text;
    const char *message;
  } cases[] = {
      {"ldr x0, =5", "literal pool"},
      {"mov x0, #0x123456789", "more than one instruction"},
      {"add x0, x1, #5000", "does not fit"},
      {"b.eq nowhere", "not a label in this block"},
      {"frobnicate x0", "unknown instruction"},
      {"ldr x0, [x1, #-300]", "does not fit"},
      {"lsl x0, x1, #64", "out of range"},
      {"and x0, x1, #3, lsl #2", "not a shift operand"},
      {"ldr x0, {g}", "moves 8 bytes and the binding holds 4"},
      {"mov d0, d1", "fmov"},
      {"x: nop\nx: nop", "defined twice"},
      {"cbz x0, 1f", "no following definition"},
      {"adr x0, outside", "use adrp and add"},
      {"ldrb x0, [x1]", "w register"},
      {"stxr x2, x0, [x1]", "status register is a w register"},
  };
  Arm64AsmConfig config = {resolve, NULL};
  size_t i;
  printf("refusals:\n");
  for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    Arm64AsmResult r;
    char error[256];
    int line = 0;
    int ok = arm64_asm_assemble(cases[i].text, &config, &r, error, sizeof(error), &line);
    if (ok) {
      arm64_asm_result_destroy(&r);
      g_fail++;
      printf("  FAIL `%s` assembled\n", cases[i].text);
    } else if (!strstr(error, cases[i].message)) {
      g_fail++;
      printf("  FAIL `%s`: %s\n", cases[i].text, error);
    } else {
      g_pass++;
    }
  }
}

int main(void) {
  test_single();
  test_block();
  test_bindings();
  test_refusals();
  printf("%d passed, %d failed\n", g_pass, g_fail);
  printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
  return g_fail ? 1 : 0;
}
