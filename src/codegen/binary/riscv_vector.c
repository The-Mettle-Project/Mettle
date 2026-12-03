#include "codegen/binary/riscv_vector.h"

#include <stdio.h>
#include <string.h>

static const RiscvVectorRow ROWS[] = {
    {"vadd.vv", RVV_OPIVV, 0x00, "dstm", 0, 0, 0},
    {"vadd.vx", RVV_OPIVX, 0x00, "dsxm", 0, 0, 0},
    {"vadd.vi", RVV_OPIVI, 0x00, "dsim", 0, 0, 0},
    {"vsub.vv", RVV_OPIVV, 0x02, "dstm", 0, 0, 0},
    {"vsub.vx", RVV_OPIVX, 0x02, "dsxm", 0, 0, 0},
    {"vrsub.vx", RVV_OPIVX, 0x03, "dsxm", 0, 0, 0},
    {"vrsub.vi", RVV_OPIVI, 0x03, "dsim", 0, 0, 0},
    {"vminu.vv", RVV_OPIVV, 0x04, "dstm", 0, 0, 0},
    {"vminu.vx", RVV_OPIVX, 0x04, "dsxm", 0, 0, 0},
    {"vmin.vv", RVV_OPIVV, 0x05, "dstm", 0, 0, 0},
    {"vmin.vx", RVV_OPIVX, 0x05, "dsxm", 0, 0, 0},
    {"vmaxu.vv", RVV_OPIVV, 0x06, "dstm", 0, 0, 0},
    {"vmaxu.vx", RVV_OPIVX, 0x06, "dsxm", 0, 0, 0},
    {"vmax.vv", RVV_OPIVV, 0x07, "dstm", 0, 0, 0},
    {"vmax.vx", RVV_OPIVX, 0x07, "dsxm", 0, 0, 0},
    {"vand.vv", RVV_OPIVV, 0x09, "dstm", 0, 0, 0},
    {"vand.vx", RVV_OPIVX, 0x09, "dsxm", 0, 0, 0},
    {"vand.vi", RVV_OPIVI, 0x09, "dsim", 0, 0, 0},
    {"vor.vv", RVV_OPIVV, 0x0a, "dstm", 0, 0, 0},
    {"vor.vx", RVV_OPIVX, 0x0a, "dsxm", 0, 0, 0},
    {"vor.vi", RVV_OPIVI, 0x0a, "dsim", 0, 0, 0},
    {"vxor.vv", RVV_OPIVV, 0x0b, "dstm", 0, 0, 0},
    {"vxor.vx", RVV_OPIVX, 0x0b, "dsxm", 0, 0, 0},
    {"vxor.vi", RVV_OPIVI, 0x0b, "dsim", 0, 0, 0},
    {"vrgather.vv", RVV_OPIVV, 0x0c, "dstm", 0, 0, 0},
    {"vrgather.vx", RVV_OPIVX, 0x0c, "dsxm", 0, 0, 0},
    {"vrgather.vi", RVV_OPIVI, 0x0c, "dsum", 0, 0, 0},
    {"vrgatherei16.vv", RVV_OPIVV, 0x0e, "dstm", 0, 0, 0},
    {"vslideup.vx", RVV_OPIVX, 0x0e, "dsxm", 0, 0, 0},
    {"vslideup.vi", RVV_OPIVI, 0x0e, "dsum", 0, 0, 0},
    {"vslidedown.vx", RVV_OPIVX, 0x0f, "dsxm", 0, 0, 0},
    {"vslidedown.vi", RVV_OPIVI, 0x0f, "dsum", 0, 0, 0},
    {"vadc.vvm", RVV_OPIVV, 0x10, "dst0", 0, 0, 0},
    {"vadc.vxm", RVV_OPIVX, 0x10, "dsx0", 0, 0, 0},
    {"vadc.vim", RVV_OPIVI, 0x10, "dsi0", 0, 0, 0},
    {"vmadc.vvm", RVV_OPIVV, 0x11, "dst0", 0, 0, RVV_MASK_DEST},
    {"vmadc.vxm", RVV_OPIVX, 0x11, "dsx0", 0, 0, RVV_MASK_DEST},
    {"vmadc.vim", RVV_OPIVI, 0x11, "dsi0", 0, 0, RVV_MASK_DEST},
    {"vmadc.vv", RVV_OPIVV, 0x11, "dst", 0, 0, RVV_MASK_DEST},
    {"vmadc.vx", RVV_OPIVX, 0x11, "dsx", 0, 0, RVV_MASK_DEST},
    {"vmadc.vi", RVV_OPIVI, 0x11, "dsi", 0, 0, RVV_MASK_DEST},
    {"vsbc.vvm", RVV_OPIVV, 0x12, "dst0", 0, 0, 0},
    {"vsbc.vxm", RVV_OPIVX, 0x12, "dsx0", 0, 0, 0},
    {"vmsbc.vvm", RVV_OPIVV, 0x13, "dst0", 0, 0, RVV_MASK_DEST},
    {"vmsbc.vxm", RVV_OPIVX, 0x13, "dsx0", 0, 0, RVV_MASK_DEST},
    {"vmsbc.vv", RVV_OPIVV, 0x13, "dst", 0, 0, RVV_MASK_DEST},
    {"vmsbc.vx", RVV_OPIVX, 0x13, "dsx", 0, 0, RVV_MASK_DEST},
    {"vmerge.vvm", RVV_OPIVV, 0x17, "dst0", 0, 0, 0},
    {"vmerge.vxm", RVV_OPIVX, 0x17, "dsx0", 0, 0, 0},
    {"vmerge.vim", RVV_OPIVI, 0x17, "dsi0", 0, 0, 0},
    {"vmv.v.v", RVV_OPIVV, 0x17, "dt", 0, 0, 0},
    {"vmv.v.x", RVV_OPIVX, 0x17, "dx", 0, 0, 0},
    {"vmv.v.i", RVV_OPIVI, 0x17, "di", 0, 0, 0},
    {"vmseq.vv", RVV_OPIVV, 0x18, "dstm", 0, 0, RVV_MASK_DEST},
    {"vmseq.vx", RVV_OPIVX, 0x18, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmseq.vi", RVV_OPIVI, 0x18, "dsim", 0, 0, RVV_MASK_DEST},
    {"vmsne.vv", RVV_OPIVV, 0x19, "dstm", 0, 0, RVV_MASK_DEST},
    {"vmsne.vx", RVV_OPIVX, 0x19, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmsne.vi", RVV_OPIVI, 0x19, "dsim", 0, 0, RVV_MASK_DEST},
    {"vmsltu.vv", RVV_OPIVV, 0x1a, "dstm", 0, 0, RVV_MASK_DEST},
    {"vmsltu.vx", RVV_OPIVX, 0x1a, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmslt.vv", RVV_OPIVV, 0x1b, "dstm", 0, 0, RVV_MASK_DEST},
    {"vmslt.vx", RVV_OPIVX, 0x1b, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmsleu.vv", RVV_OPIVV, 0x1c, "dstm", 0, 0, RVV_MASK_DEST},
    {"vmsleu.vx", RVV_OPIVX, 0x1c, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmsleu.vi", RVV_OPIVI, 0x1c, "dsim", 0, 0, RVV_MASK_DEST},
    {"vmsle.vv", RVV_OPIVV, 0x1d, "dstm", 0, 0, RVV_MASK_DEST},
    {"vmsle.vx", RVV_OPIVX, 0x1d, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmsle.vi", RVV_OPIVI, 0x1d, "dsim", 0, 0, RVV_MASK_DEST},
    {"vmsgtu.vx", RVV_OPIVX, 0x1e, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmsgtu.vi", RVV_OPIVI, 0x1e, "dsim", 0, 0, RVV_MASK_DEST},
    {"vmsgt.vx", RVV_OPIVX, 0x1f, "dsxm", 0, 0, RVV_MASK_DEST},
    {"vmsgt.vi", RVV_OPIVI, 0x1f, "dsim", 0, 0, RVV_MASK_DEST},
    {"vsaddu.vv", RVV_OPIVV, 0x20, "dstm", 0, 0, 0},
    {"vsaddu.vx", RVV_OPIVX, 0x20, "dsxm", 0, 0, 0},
    {"vsaddu.vi", RVV_OPIVI, 0x20, "dsim", 0, 0, 0},
    {"vsadd.vv", RVV_OPIVV, 0x21, "dstm", 0, 0, 0},
    {"vsadd.vx", RVV_OPIVX, 0x21, "dsxm", 0, 0, 0},
    {"vsadd.vi", RVV_OPIVI, 0x21, "dsim", 0, 0, 0},
    {"vssubu.vv", RVV_OPIVV, 0x22, "dstm", 0, 0, 0},
    {"vssubu.vx", RVV_OPIVX, 0x22, "dsxm", 0, 0, 0},
    {"vssub.vv", RVV_OPIVV, 0x23, "dstm", 0, 0, 0},
    {"vssub.vx", RVV_OPIVX, 0x23, "dsxm", 0, 0, 0},
    {"vsll.vv", RVV_OPIVV, 0x25, "dstm", 0, 0, 0},
    {"vsll.vx", RVV_OPIVX, 0x25, "dsxm", 0, 0, 0},
    {"vsll.vi", RVV_OPIVI, 0x25, "dsum", 0, 0, 0},
    {"vsmul.vv", RVV_OPIVV, 0x27, "dstm", 0, 0, 0},
    {"vsmul.vx", RVV_OPIVX, 0x27, "dsxm", 0, 0, 0},
    {"vmv1r.v", RVV_OPIVI, 0x27, "ds", 0, 0, RVV_WHOLE},
    {"vmv2r.v", RVV_OPIVI, 0x27, "ds", 1, 0, RVV_WHOLE},
    {"vmv4r.v", RVV_OPIVI, 0x27, "ds", 3, 0, RVV_WHOLE},
    {"vmv8r.v", RVV_OPIVI, 0x27, "ds", 7, 0, RVV_WHOLE},
    {"vsrl.vv", RVV_OPIVV, 0x28, "dstm", 0, 0, 0},
    {"vsrl.vx", RVV_OPIVX, 0x28, "dsxm", 0, 0, 0},
    {"vsrl.vi", RVV_OPIVI, 0x28, "dsum", 0, 0, 0},
    {"vsra.vv", RVV_OPIVV, 0x29, "dstm", 0, 0, 0},
    {"vsra.vx", RVV_OPIVX, 0x29, "dsxm", 0, 0, 0},
    {"vsra.vi", RVV_OPIVI, 0x29, "dsum", 0, 0, 0},
    {"vssrl.vv", RVV_OPIVV, 0x2a, "dstm", 0, 0, 0},
    {"vssrl.vx", RVV_OPIVX, 0x2a, "dsxm", 0, 0, 0},
    {"vssrl.vi", RVV_OPIVI, 0x2a, "dsum", 0, 0, 0},
    {"vssra.vv", RVV_OPIVV, 0x2b, "dstm", 0, 0, 0},
    {"vssra.vx", RVV_OPIVX, 0x2b, "dsxm", 0, 0, 0},
    {"vssra.vi", RVV_OPIVI, 0x2b, "dsum", 0, 0, 0},
    {"vnsrl.wv", RVV_OPIVV, 0x2c, "dstm", 0, 0, 0},
    {"vnsrl.wx", RVV_OPIVX, 0x2c, "dsxm", 0, 0, 0},
    {"vnsrl.wi", RVV_OPIVI, 0x2c, "dsum", 0, 0, 0},
    {"vnsra.wv", RVV_OPIVV, 0x2d, "dstm", 0, 0, 0},
    {"vnsra.wx", RVV_OPIVX, 0x2d, "dsxm", 0, 0, 0},
    {"vnsra.wi", RVV_OPIVI, 0x2d, "dsum", 0, 0, 0},
    {"vnclipu.wv", RVV_OPIVV, 0x2e, "dstm", 0, 0, 0},
    {"vnclipu.wx", RVV_OPIVX, 0x2e, "dsxm", 0, 0, 0},
    {"vnclipu.wi", RVV_OPIVI, 0x2e, "dsum", 0, 0, 0},
    {"vnclip.wv", RVV_OPIVV, 0x2f, "dstm", 0, 0, 0},
    {"vnclip.wx", RVV_OPIVX, 0x2f, "dsxm", 0, 0, 0},
    {"vnclip.wi", RVV_OPIVI, 0x2f, "dsum", 0, 0, 0},
    {"vwredsumu.vs", RVV_OPIVV, 0x30, "dstm", 0, 0, RVV_REDUCE},
    {"vwredsum.vs", RVV_OPIVV, 0x31, "dstm", 0, 0, RVV_REDUCE},
    {"vredsum.vs", RVV_OPMVV, 0x00, "dstm", 0, 0, RVV_REDUCE},
    {"vredand.vs", RVV_OPMVV, 0x01, "dstm", 0, 0, RVV_REDUCE},
    {"vredor.vs", RVV_OPMVV, 0x02, "dstm", 0, 0, RVV_REDUCE},
    {"vredxor.vs", RVV_OPMVV, 0x03, "dstm", 0, 0, RVV_REDUCE},
    {"vredminu.vs", RVV_OPMVV, 0x04, "dstm", 0, 0, RVV_REDUCE},
    {"vredmin.vs", RVV_OPMVV, 0x05, "dstm", 0, 0, RVV_REDUCE},
    {"vredmaxu.vs", RVV_OPMVV, 0x06, "dstm", 0, 0, RVV_REDUCE},
    {"vredmax.vs", RVV_OPMVV, 0x07, "dstm", 0, 0, RVV_REDUCE},
    {"vaaddu.vv", RVV_OPMVV, 0x08, "dstm", 0, 0, 0},
    {"vaaddu.vx", RVV_OPMVX, 0x08, "dsxm", 0, 0, 0},
    {"vaadd.vv", RVV_OPMVV, 0x09, "dstm", 0, 0, 0},
    {"vaadd.vx", RVV_OPMVX, 0x09, "dsxm", 0, 0, 0},
    {"vasubu.vv", RVV_OPMVV, 0x0a, "dstm", 0, 0, 0},
    {"vasubu.vx", RVV_OPMVX, 0x0a, "dsxm", 0, 0, 0},
    {"vasub.vv", RVV_OPMVV, 0x0b, "dstm", 0, 0, 0},
    {"vasub.vx", RVV_OPMVX, 0x0b, "dsxm", 0, 0, 0},
    {"vslide1up.vx", RVV_OPMVX, 0x0e, "dsxm", 0, 0, 0},
    {"vslide1down.vx", RVV_OPMVX, 0x0f, "dsxm", 0, 0, 0},
    {"vmv.x.s", RVV_OPMVV, 0x10, "Ds", 0, 0, 0},
    {"vcpop.m", RVV_OPMVV, 0x10, "Dsm", 16, 0, 0},
    {"vfirst.m", RVV_OPMVV, 0x10, "Dsm", 17, 0, 0},
    {"vmv.s.x", RVV_OPMVX, 0x10, "dx", 0, 0, 0},
    {"vzext.vf8", RVV_OPMVV, 0x12, "dsm", 2, 0, 0},
    {"vsext.vf8", RVV_OPMVV, 0x12, "dsm", 3, 0, 0},
    {"vzext.vf4", RVV_OPMVV, 0x12, "dsm", 4, 0, 0},
    {"vsext.vf4", RVV_OPMVV, 0x12, "dsm", 5, 0, 0},
    {"vzext.vf2", RVV_OPMVV, 0x12, "dsm", 6, 0, 0},
    {"vsext.vf2", RVV_OPMVV, 0x12, "dsm", 7, 0, 0},
    {"vmsbf.m", RVV_OPMVV, 0x14, "dsm", 1, 0, RVV_MASK_DEST},
    {"vmsof.m", RVV_OPMVV, 0x14, "dsm", 2, 0, RVV_MASK_DEST},
    {"vmsif.m", RVV_OPMVV, 0x14, "dsm", 3, 0, RVV_MASK_DEST},
    {"viota.m", RVV_OPMVV, 0x14, "dsm", 16, 0, 0},
    {"vid.v", RVV_OPMVV, 0x14, "dm", 17, 0, 0},
    {"vcompress.vm", RVV_OPMVV, 0x17, "dst", 0, 0, 0},
    {"vmandn.mm", RVV_OPMVV, 0x18, "dst", 0, 0, RVV_MASK_DEST},
    {"vmand.mm", RVV_OPMVV, 0x19, "dst", 0, 0, RVV_MASK_DEST},
    {"vmor.mm", RVV_OPMVV, 0x1a, "dst", 0, 0, RVV_MASK_DEST},
    {"vmxor.mm", RVV_OPMVV, 0x1b, "dst", 0, 0, RVV_MASK_DEST},
    {"vmorn.mm", RVV_OPMVV, 0x1c, "dst", 0, 0, RVV_MASK_DEST},
    {"vmnand.mm", RVV_OPMVV, 0x1d, "dst", 0, 0, RVV_MASK_DEST},
    {"vmnor.mm", RVV_OPMVV, 0x1e, "dst", 0, 0, RVV_MASK_DEST},
    {"vmxnor.mm", RVV_OPMVV, 0x1f, "dst", 0, 0, RVV_MASK_DEST},
    {"vdivu.vv", RVV_OPMVV, 0x20, "dstm", 0, 0, 0},
    {"vdivu.vx", RVV_OPMVX, 0x20, "dsxm", 0, 0, 0},
    {"vdiv.vv", RVV_OPMVV, 0x21, "dstm", 0, 0, 0},
    {"vdiv.vx", RVV_OPMVX, 0x21, "dsxm", 0, 0, 0},
    {"vremu.vv", RVV_OPMVV, 0x22, "dstm", 0, 0, 0},
    {"vremu.vx", RVV_OPMVX, 0x22, "dsxm", 0, 0, 0},
    {"vrem.vv", RVV_OPMVV, 0x23, "dstm", 0, 0, 0},
    {"vrem.vx", RVV_OPMVX, 0x23, "dsxm", 0, 0, 0},
    {"vmulhu.vv", RVV_OPMVV, 0x24, "dstm", 0, 0, 0},
    {"vmulhu.vx", RVV_OPMVX, 0x24, "dsxm", 0, 0, 0},
    {"vmul.vv", RVV_OPMVV, 0x25, "dstm", 0, 0, 0},
    {"vmul.vx", RVV_OPMVX, 0x25, "dsxm", 0, 0, 0},
    {"vmulhsu.vv", RVV_OPMVV, 0x26, "dstm", 0, 0, 0},
    {"vmulhsu.vx", RVV_OPMVX, 0x26, "dsxm", 0, 0, 0},
    {"vmulh.vv", RVV_OPMVV, 0x27, "dstm", 0, 0, 0},
    {"vmulh.vx", RVV_OPMVX, 0x27, "dsxm", 0, 0, 0},
    {"vmadd.vv", RVV_OPMVV, 0x29, "dtsm", 0, 0, 0},
    {"vmadd.vx", RVV_OPMVX, 0x29, "dxsm", 0, 0, 0},
    {"vnmsub.vv", RVV_OPMVV, 0x2b, "dtsm", 0, 0, 0},
    {"vnmsub.vx", RVV_OPMVX, 0x2b, "dxsm", 0, 0, 0},
    {"vmacc.vv", RVV_OPMVV, 0x2d, "dtsm", 0, 0, 0},
    {"vmacc.vx", RVV_OPMVX, 0x2d, "dxsm", 0, 0, 0},
    {"vnmsac.vv", RVV_OPMVV, 0x2f, "dtsm", 0, 0, 0},
    {"vnmsac.vx", RVV_OPMVX, 0x2f, "dxsm", 0, 0, 0},
    {"vwaddu.vv", RVV_OPMVV, 0x30, "dstm", 0, 0, 0},
    {"vwaddu.vx", RVV_OPMVX, 0x30, "dsxm", 0, 0, 0},
    {"vwadd.vv", RVV_OPMVV, 0x31, "dstm", 0, 0, 0},
    {"vwadd.vx", RVV_OPMVX, 0x31, "dsxm", 0, 0, 0},
    {"vwsubu.vv", RVV_OPMVV, 0x32, "dstm", 0, 0, 0},
    {"vwsubu.vx", RVV_OPMVX, 0x32, "dsxm", 0, 0, 0},
    {"vwsub.vv", RVV_OPMVV, 0x33, "dstm", 0, 0, 0},
    {"vwsub.vx", RVV_OPMVX, 0x33, "dsxm", 0, 0, 0},
    {"vwaddu.wv", RVV_OPMVV, 0x34, "dstm", 0, 0, 0},
    {"vwaddu.wx", RVV_OPMVX, 0x34, "dsxm", 0, 0, 0},
    {"vwadd.wv", RVV_OPMVV, 0x35, "dstm", 0, 0, 0},
    {"vwadd.wx", RVV_OPMVX, 0x35, "dsxm", 0, 0, 0},
    {"vwsubu.wv", RVV_OPMVV, 0x36, "dstm", 0, 0, 0},
    {"vwsubu.wx", RVV_OPMVX, 0x36, "dsxm", 0, 0, 0},
    {"vwsub.wv", RVV_OPMVV, 0x37, "dstm", 0, 0, 0},
    {"vwsub.wx", RVV_OPMVX, 0x37, "dsxm", 0, 0, 0},
    {"vwmulu.vv", RVV_OPMVV, 0x38, "dstm", 0, 0, 0},
    {"vwmulu.vx", RVV_OPMVX, 0x38, "dsxm", 0, 0, 0},
    {"vwmulsu.vv", RVV_OPMVV, 0x3a, "dstm", 0, 0, 0},
    {"vwmulsu.vx", RVV_OPMVX, 0x3a, "dsxm", 0, 0, 0},
    {"vwmul.vv", RVV_OPMVV, 0x3b, "dstm", 0, 0, 0},
    {"vwmul.vx", RVV_OPMVX, 0x3b, "dsxm", 0, 0, 0},
    {"vwmaccu.vv", RVV_OPMVV, 0x3c, "dtsm", 0, 0, 0},
    {"vwmaccu.vx", RVV_OPMVX, 0x3c, "dxsm", 0, 0, 0},
    {"vwmacc.vv", RVV_OPMVV, 0x3d, "dtsm", 0, 0, 0},
    {"vwmacc.vx", RVV_OPMVX, 0x3d, "dxsm", 0, 0, 0},
    {"vwmaccus.vx", RVV_OPMVX, 0x3e, "dxsm", 0, 0, 0},
    {"vwmaccsu.vv", RVV_OPMVV, 0x3f, "dtsm", 0, 0, 0},
    {"vwmaccsu.vx", RVV_OPMVX, 0x3f, "dxsm", 0, 0, 0},
    {"vfadd.vv", RVV_OPFVV, 0x00, "dstm", 0, 0, RVV_FLOAT},
    {"vfadd.vf", RVV_OPFVF, 0x00, "dsfm", 0, 0, RVV_FLOAT},
    {"vfredusum.vs", RVV_OPFVV, 0x01, "dstm", 0, 0, RVV_FLOAT | RVV_REDUCE},
    {"vfsub.vv", RVV_OPFVV, 0x02, "dstm", 0, 0, RVV_FLOAT},
    {"vfsub.vf", RVV_OPFVF, 0x02, "dsfm", 0, 0, RVV_FLOAT},
    {"vfredosum.vs", RVV_OPFVV, 0x03, "dstm", 0, 0, RVV_FLOAT | RVV_REDUCE},
    {"vfmin.vv", RVV_OPFVV, 0x04, "dstm", 0, 0, RVV_FLOAT},
    {"vfmin.vf", RVV_OPFVF, 0x04, "dsfm", 0, 0, RVV_FLOAT},
    {"vfredmin.vs", RVV_OPFVV, 0x05, "dstm", 0, 0, RVV_FLOAT | RVV_REDUCE},
    {"vfmax.vv", RVV_OPFVV, 0x06, "dstm", 0, 0, RVV_FLOAT},
    {"vfmax.vf", RVV_OPFVF, 0x06, "dsfm", 0, 0, RVV_FLOAT},
    {"vfredmax.vs", RVV_OPFVV, 0x07, "dstm", 0, 0, RVV_FLOAT | RVV_REDUCE},
    {"vfsgnj.vv", RVV_OPFVV, 0x08, "dstm", 0, 0, RVV_FLOAT},
    {"vfsgnj.vf", RVV_OPFVF, 0x08, "dsfm", 0, 0, RVV_FLOAT},
    {"vfsgnjn.vv", RVV_OPFVV, 0x09, "dstm", 0, 0, RVV_FLOAT},
    {"vfsgnjn.vf", RVV_OPFVF, 0x09, "dsfm", 0, 0, RVV_FLOAT},
    {"vfsgnjx.vv", RVV_OPFVV, 0x0a, "dstm", 0, 0, RVV_FLOAT},
    {"vfsgnjx.vf", RVV_OPFVF, 0x0a, "dsfm", 0, 0, RVV_FLOAT},
    {"vfslide1up.vf", RVV_OPFVF, 0x0e, "dsfm", 0, 0, RVV_FLOAT},
    {"vfslide1down.vf", RVV_OPFVF, 0x0f, "dsfm", 0, 0, RVV_FLOAT},
    {"vfmv.f.s", RVV_OPFVV, 0x10, "Gs", 0, 0, RVV_FLOAT},
    {"vfmv.s.f", RVV_OPFVF, 0x10, "df", 0, 0, RVV_FLOAT},
    {"vfcvt.xu.f.v", RVV_OPFVV, 0x12, "dsm", 0, 0, RVV_FLOAT},
    {"vfcvt.x.f.v", RVV_OPFVV, 0x12, "dsm", 1, 0, RVV_FLOAT},
    {"vfcvt.f.xu.v", RVV_OPFVV, 0x12, "dsm", 2, 0, RVV_FLOAT},
    {"vfcvt.f.x.v", RVV_OPFVV, 0x12, "dsm", 3, 0, RVV_FLOAT},
    {"vfcvt.rtz.xu.f.v", RVV_OPFVV, 0x12, "dsm", 6, 0, RVV_FLOAT},
    {"vfcvt.rtz.x.f.v", RVV_OPFVV, 0x12, "dsm", 7, 0, RVV_FLOAT},
    {"vfwcvt.xu.f.v", RVV_OPFVV, 0x12, "dsm", 8, 0, RVV_FLOAT},
    {"vfwcvt.x.f.v", RVV_OPFVV, 0x12, "dsm", 9, 0, RVV_FLOAT},
    {"vfwcvt.f.xu.v", RVV_OPFVV, 0x12, "dsm", 10, 0, RVV_FLOAT},
    {"vfwcvt.f.x.v", RVV_OPFVV, 0x12, "dsm", 11, 0, RVV_FLOAT},
    {"vfwcvt.f.f.v", RVV_OPFVV, 0x12, "dsm", 12, 0, RVV_FLOAT},
    {"vfwcvt.rtz.xu.f.v", RVV_OPFVV, 0x12, "dsm", 14, 0, RVV_FLOAT},
    {"vfwcvt.rtz.x.f.v", RVV_OPFVV, 0x12, "dsm", 15, 0, RVV_FLOAT},
    {"vfncvt.xu.f.w", RVV_OPFVV, 0x12, "dsm", 16, 0, RVV_FLOAT},
    {"vfncvt.x.f.w", RVV_OPFVV, 0x12, "dsm", 17, 0, RVV_FLOAT},
    {"vfncvt.f.xu.w", RVV_OPFVV, 0x12, "dsm", 18, 0, RVV_FLOAT},
    {"vfncvt.f.x.w", RVV_OPFVV, 0x12, "dsm", 19, 0, RVV_FLOAT},
    {"vfncvt.f.f.w", RVV_OPFVV, 0x12, "dsm", 20, 0, RVV_FLOAT},
    {"vfncvt.rod.f.f.w", RVV_OPFVV, 0x12, "dsm", 21, 0, RVV_FLOAT},
    {"vfncvt.rtz.xu.f.w", RVV_OPFVV, 0x12, "dsm", 22, 0, RVV_FLOAT},
    {"vfncvt.rtz.x.f.w", RVV_OPFVV, 0x12, "dsm", 23, 0, RVV_FLOAT},
    {"vfsqrt.v", RVV_OPFVV, 0x13, "dsm", 0, 0, RVV_FLOAT},
    {"vfrsqrt7.v", RVV_OPFVV, 0x13, "dsm", 4, 0, RVV_FLOAT},
    {"vfrec7.v", RVV_OPFVV, 0x13, "dsm", 5, 0, RVV_FLOAT},
    {"vfclass.v", RVV_OPFVV, 0x13, "dsm", 16, 0, RVV_FLOAT},
    {"vfmerge.vfm", RVV_OPFVF, 0x17, "dsf0", 0, 0, RVV_FLOAT},
    {"vfmv.v.f", RVV_OPFVF, 0x17, "df", 0, 0, RVV_FLOAT},
    {"vmfeq.vv", RVV_OPFVV, 0x18, "dstm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfeq.vf", RVV_OPFVF, 0x18, "dsfm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfle.vv", RVV_OPFVV, 0x19, "dstm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfle.vf", RVV_OPFVF, 0x19, "dsfm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmflt.vv", RVV_OPFVV, 0x1b, "dstm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmflt.vf", RVV_OPFVF, 0x1b, "dsfm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfne.vv", RVV_OPFVV, 0x1c, "dstm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfne.vf", RVV_OPFVF, 0x1c, "dsfm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfgt.vf", RVV_OPFVF, 0x1d, "dsfm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vmfge.vf", RVV_OPFVF, 0x1f, "dsfm", 0, 0, RVV_FLOAT | RVV_MASK_DEST},
    {"vfdiv.vv", RVV_OPFVV, 0x20, "dstm", 0, 0, RVV_FLOAT},
    {"vfdiv.vf", RVV_OPFVF, 0x20, "dsfm", 0, 0, RVV_FLOAT},
    {"vfrdiv.vf", RVV_OPFVF, 0x21, "dsfm", 0, 0, RVV_FLOAT},
    {"vfmul.vv", RVV_OPFVV, 0x24, "dstm", 0, 0, RVV_FLOAT},
    {"vfmul.vf", RVV_OPFVF, 0x24, "dsfm", 0, 0, RVV_FLOAT},
    {"vfrsub.vf", RVV_OPFVF, 0x27, "dsfm", 0, 0, RVV_FLOAT},
    {"vfmadd.vv", RVV_OPFVV, 0x28, "dtsm", 0, 0, RVV_FLOAT},
    {"vfmadd.vf", RVV_OPFVF, 0x28, "dfsm", 0, 0, RVV_FLOAT},
    {"vfnmadd.vv", RVV_OPFVV, 0x29, "dtsm", 0, 0, RVV_FLOAT},
    {"vfnmadd.vf", RVV_OPFVF, 0x29, "dfsm", 0, 0, RVV_FLOAT},
    {"vfmsub.vv", RVV_OPFVV, 0x2a, "dtsm", 0, 0, RVV_FLOAT},
    {"vfmsub.vf", RVV_OPFVF, 0x2a, "dfsm", 0, 0, RVV_FLOAT},
    {"vfnmsub.vv", RVV_OPFVV, 0x2b, "dtsm", 0, 0, RVV_FLOAT},
    {"vfnmsub.vf", RVV_OPFVF, 0x2b, "dfsm", 0, 0, RVV_FLOAT},
    {"vfmacc.vv", RVV_OPFVV, 0x2c, "dtsm", 0, 0, RVV_FLOAT},
    {"vfmacc.vf", RVV_OPFVF, 0x2c, "dfsm", 0, 0, RVV_FLOAT},
    {"vfnmacc.vv", RVV_OPFVV, 0x2d, "dtsm", 0, 0, RVV_FLOAT},
    {"vfnmacc.vf", RVV_OPFVF, 0x2d, "dfsm", 0, 0, RVV_FLOAT},
    {"vfmsac.vv", RVV_OPFVV, 0x2e, "dtsm", 0, 0, RVV_FLOAT},
    {"vfmsac.vf", RVV_OPFVF, 0x2e, "dfsm", 0, 0, RVV_FLOAT},
    {"vfnmsac.vv", RVV_OPFVV, 0x2f, "dtsm", 0, 0, RVV_FLOAT},
    {"vfnmsac.vf", RVV_OPFVF, 0x2f, "dfsm", 0, 0, RVV_FLOAT},
    {"vfwmacc.vv", RVV_OPFVV, 0x3c, "dtsm", 0, 0, RVV_FLOAT},
    {"vfwmacc.vf", RVV_OPFVF, 0x3c, "dfsm", 0, 0, RVV_FLOAT},
    {"vfwnmacc.vv", RVV_OPFVV, 0x3d, "dtsm", 0, 0, RVV_FLOAT},
    {"vfwnmacc.vf", RVV_OPFVF, 0x3d, "dfsm", 0, 0, RVV_FLOAT},
    {"vfwmsac.vv", RVV_OPFVV, 0x3e, "dtsm", 0, 0, RVV_FLOAT},
    {"vfwmsac.vf", RVV_OPFVF, 0x3e, "dfsm", 0, 0, RVV_FLOAT},
    {"vfwnmsac.vv", RVV_OPFVV, 0x3f, "dtsm", 0, 0, RVV_FLOAT},
    {"vfwnmsac.vf", RVV_OPFVF, 0x3f, "dfsm", 0, 0, RVV_FLOAT},
    {"vfwadd.vv", RVV_OPFVV, 0x30, "dstm", 0, 0, RVV_FLOAT},
    {"vfwadd.vf", RVV_OPFVF, 0x30, "dsfm", 0, 0, RVV_FLOAT},
    {"vfwredusum.vs", RVV_OPFVV, 0x31, "dstm", 0, 0, RVV_FLOAT | RVV_REDUCE},
    {"vfwsub.vv", RVV_OPFVV, 0x32, "dstm", 0, 0, RVV_FLOAT},
    {"vfwsub.vf", RVV_OPFVF, 0x32, "dsfm", 0, 0, RVV_FLOAT},
    {"vfwredosum.vs", RVV_OPFVV, 0x33, "dstm", 0, 0, RVV_FLOAT | RVV_REDUCE},
    {"vfwadd.wv", RVV_OPFVV, 0x34, "dstm", 0, 0, RVV_FLOAT},
    {"vfwadd.wf", RVV_OPFVF, 0x34, "dsfm", 0, 0, RVV_FLOAT},
    {"vfwsub.wv", RVV_OPFVV, 0x36, "dstm", 0, 0, RVV_FLOAT},
    {"vfwsub.wf", RVV_OPFVF, 0x36, "dsfm", 0, 0, RVV_FLOAT},
    {"vfwmul.vv", RVV_OPFVV, 0x38, "dstm", 0, 0, RVV_FLOAT},
    {"vfwmul.vf", RVV_OPFVF, 0x38, "dsfm", 0, 0, RVV_FLOAT},
    {"vsetvli", RVV_OPCFG, 0x00, "Dxk", 0, 0, 0},
    {"vsetivli", RVV_OPCFG, 0x03, "DUK", 0, 0, 0},
    {"vsetvl", RVV_OPCFG, 0x02, "Dxr", 0, 0, 0},
    {"vle@.v", RVV_LOAD, 0x00, "dam", 0, 0, 0},
    {"vle@ff.v", RVV_LOAD, 0x00, "dam", 0, 16, 0},
    {"vlm.v", RVV_LOAD, 0x00, "da", 0, 11, RVV_BYTES},
    {"vlse@.v", RVV_LOAD, 0x02, "darm", 0, 0, 0},
    {"vluxei@.v", RVV_LOAD, 0x01, "dasm", 0, 0, 0},
    {"vloxei@.v", RVV_LOAD, 0x03, "dasm", 0, 0, 0},
    {"vlseg#e@.v", RVV_LOAD, 0x00, "dam", 0, 0, RVV_SEGMENT},
    {"vlseg#e@ff.v", RVV_LOAD, 0x00, "dam", 0, 16, RVV_SEGMENT},
    {"vlsseg#e@.v", RVV_LOAD, 0x02, "darm", 0, 0, RVV_SEGMENT},
    {"vluxseg#ei@.v", RVV_LOAD, 0x01, "dasm", 0, 0, RVV_SEGMENT},
    {"vloxseg#ei@.v", RVV_LOAD, 0x03, "dasm", 0, 0, RVV_SEGMENT},
    {"vl#re@.v", RVV_LOAD, 0x00, "da", 0, 8, RVV_WHOLE},
    {"vse@.v", RVV_STORE, 0x00, "dam", 0, 0, 0},
    {"vsm.v", RVV_STORE, 0x00, "da", 0, 11, RVV_BYTES},
    {"vsse@.v", RVV_STORE, 0x02, "darm", 0, 0, 0},
    {"vsuxei@.v", RVV_STORE, 0x01, "dasm", 0, 0, 0},
    {"vsoxei@.v", RVV_STORE, 0x03, "dasm", 0, 0, 0},
    {"vsseg#e@.v", RVV_STORE, 0x00, "dam", 0, 0, RVV_SEGMENT},
    {"vssseg#e@.v", RVV_STORE, 0x02, "darm", 0, 0, RVV_SEGMENT},
    {"vsuxseg#ei@.v", RVV_STORE, 0x01, "dasm", 0, 0, RVV_SEGMENT},
    {"vsoxseg#ei@.v", RVV_STORE, 0x03, "dasm", 0, 0, RVV_SEGMENT},
    {"vs#r.v", RVV_STORE, 0x00, "da", 0, 8, RVV_WHOLE | RVV_BYTES},

};

#define ROW_COUNT ((int)(sizeof(ROWS) / sizeof(ROWS[0])))

typedef struct {
  int nf;
  int eew;
} RvvShape;

typedef struct {
  const RiscvIsa *isa;
  const char *mnemonic;
  char *error;
  size_t size;
  uint32_t word;
  int vm;
  int used1;
  int used2;
} RvvAsm;

int riscv_vector_row_count(void) { return ROW_COUNT; }

const RiscvVectorRow *riscv_vector_row(int index) {
  return index >= 0 && index < ROW_COUNT ? &ROWS[index] : NULL;
}

static int eew_width(int eew) {
  switch (eew) {
  case 16:
    return 5;
  case 32:
    return 6;
  case 64:
    return 7;
  default:
    return 0;
  }
}

static int width_eew(unsigned width) {
  switch (width) {
  case 0:
    return 8;
  case 5:
    return 16;
  case 6:
    return 32;
  case 7:
    return 64;
  default:
    return -1;
  }
}

static const char *match_eew(const char *p, int *eew) {
  static const char *const texts[] = {"16", "32", "64", "8"};
  static const int values[] = {16, 32, 64, 8};
  int i;
  for (i = 0; i < 4; i++) {
    size_t n = strlen(texts[i]);
    if (strncmp(p, texts[i], n) == 0) {
      *eew = values[i];
      return p + n;
    }
  }
  return NULL;
}

static int nf_ok(const RiscvVectorRow *row, int nf) {
  if (row->flags & RVV_WHOLE) {
    return nf == 1 || nf == 2 || nf == 4 || nf == 8;
  }
  if (row->flags & RVV_SEGMENT) {
    return nf >= 2 && nf <= 8;
  }
  return nf == 1;
}

static int match_name(const RiscvVectorRow *row, const char *name,
                      RvvShape *shape) {
  const char *t = row->name;
  const char *p = name;
  shape->nf = 1;
  shape->eew = 8;
  while (*t) {
    if (*t == '#') {
      if (*p < '1' || *p > '8') {
        return 0;
      }
      shape->nf = *p++ - '0';
    } else if (*t == '@') {
      p = match_eew(p, &shape->eew);
      if (!p) {
        return 0;
      }
    } else if (*t != *p++) {
      return 0;
    }
    t++;
  }
  return *p == '\0' && nf_ok(row, shape->nf);
}

static const RiscvVectorRow *find_row(const char *name, RvvShape *shape) {
  int i;
  for (i = 0; name && i < ROW_COUNT; i++) {
    if (match_name(&ROWS[i], name, shape)) {
      return &ROWS[i];
    }
  }
  return NULL;
}

int riscv_vector_known(const char *mnemonic) {
  RvvShape shape;
  return find_row(mnemonic, &shape) != NULL;
}

static int row_name(const RiscvVectorRow *row, const RvvShape *shape,
                    char *out, size_t size) {
  size_t used = 0;
  const char *t;
  for (t = row->name; *t && used < size; t++) {
    if (*t == '#') {
      used += (size_t)snprintf(out + used, size - used, "%d", shape->nf);
    } else if (*t == '@') {
      used += (size_t)snprintf(out + used, size - used, "%d", shape->eew);
    } else {
      used += (size_t)snprintf(out + used, size - used, "%c", *t);
    }
  }
  return used < size ? (int)used : -1;
}

static int uses_field1(const RiscvVectorRow *row) {
  return strpbrk(row->operands, "txfiuUa") != NULL;
}

static int uses_field2(const RiscvVectorRow *row) {
  return strpbrk(row->operands, "srkK") != NULL;
}

static int vm_ok(const RiscvVectorRow *row, unsigned vm) {
  if (strchr(row->operands, '0')) {
    return vm == 0;
  }
  return strchr(row->operands, 'm') || vm == 1;
}

static int fail(RvvAsm *a, const char *message, const char *text) {
  if (a->error && a->size) {
    snprintf(a->error, a->size, "`%s`: %s%s%s%s", a->mnemonic, message,
             text ? " (`" : "", text ? text : "", text ? "`)" : "");
  }
  return 0;
}

static int vector_reg(const char *text) {
  int value = 0;
  const char *p = text + 1;
  if (text[0] != 'v' || *p < '0' || *p > '9' || (p[0] == '0' && p[1])) {
    return -1;
  }
  while (*p >= '0' && *p <= '9' && value < 32) {
    value = value * 10 + (*p++ - '0');
  }
  return *p == '\0' && value < 32 ? value : -1;
}

static int digit_value(char c, int base) {
  int v = -1;
  if (c >= '0' && c <= '9') {
    v = c - '0';
  } else if (c >= 'a' && c <= 'f') {
    v = c - 'a' + 10;
  } else if (c >= 'A' && c <= 'F') {
    v = c - 'A' + 10;
  }
  return v < base ? v : -1;
}

static int parse_number(const char *text, long *out) {
  int negative = *text == '-';
  int base = 10;
  long value = 0;
  const char *p = text + (negative || *text == '+');
  if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
    base = 16;
    p += 2;
  }
  if (!*p) {
    return 0;
  }
  for (; *p; p++) {
    int d = digit_value(*p, base);
    if (d < 0 || value > 1000000) {
      return 0;
    }
    value = value * base + d;
  }
  *out = negative ? -value : value;
  return 1;
}

static int scalar_reg(RvvAsm *a, const char *text, int *out) {
  *out = riscv_reg_from_name(text);
  if (*out < 0) {
    return fail(a, "not an integer register", text);
  }
  if (*out >= RISCV_E_REG_COUNT && a->isa &&
      (a->isa->extensions & RISCV_EXT_E)) {
    return fail(a, "RV32E has only x0 to x15", text);
  }
  return 1;
}

static int put_vreg(RvvAsm *a, const char *text, int at) {
  int r = vector_reg(text);
  if (r < 0) {
    return fail(a, "not a vector register", text);
  }
  a->word |= (uint32_t)r << at;
  return 1;
}

static int put_xreg(RvvAsm *a, const char *text, int at) {
  int r;
  if (!scalar_reg(a, text, &r)) {
    return 0;
  }
  a->word |= (uint32_t)r << at;
  return 1;
}

static int put_freg(RvvAsm *a, const char *text, int at) {
  int r = riscv_freg_from_name(text);
  if (r < 0) {
    return fail(a, "not a floating-point register", text);
  }
  a->word |= (uint32_t)r << at;
  return 1;
}

static int put_imm(RvvAsm *a, const char *text, long lo, long hi) {
  long v;
  if (!parse_number(text, &v)) {
    return fail(a, "not a constant", text);
  }
  if (v < lo || v > hi) {
    return fail(a, lo < 0 ? "the immediate must lie in -16..15"
                          : "the immediate must lie in 0..31",
                text);
  }
  a->word |= ((uint32_t)v & 31u) << 15;
  return 1;
}

static int put_address(RvvAsm *a, const char *text) {
  char reg[16];
  size_t n;
  if (text[0] == '0' && text[1] == '(') {
    text++;
  }
  n = strlen(text);
  if (text[0] != '(' || n < 3 || n - 2 >= sizeof(reg) || text[n - 1] != ')') {
    return fail(a, "the address must be written (rs1)", text);
  }
  memcpy(reg, text + 1, n - 2);
  reg[n - 2] = '\0';
  return put_xreg(a, reg, 15);
}

static int put_operand(RvvAsm *a, char kind, const char *text) {
  switch (kind) {
  case 'd':
    return put_vreg(a, text, 7);
  case 'D':
    return put_xreg(a, text, 7);
  case 'G':
    return put_freg(a, text, 7);
  case 's':
    return put_vreg(a, text, 20);
  case 't':
    return put_vreg(a, text, 15);
  case 'x':
    return put_xreg(a, text, 15);
  case 'f':
    return put_freg(a, text, 15);
  case 'r':
    return put_xreg(a, text, 20);
  case 'i':
    return put_imm(a, text, -16, 15);
  case 'u':
  case 'U':
    return put_imm(a, text, 0, 31);
  case 'a':
    return put_address(a, text);
  default:
    a->vm = 0;
    return strcmp(text, "v0") == 0 ? 1 : fail(a, "the carry or mask "
                                                 "operand must be v0",
                                              text);
  }
}

static int vtype_word(const char *text, unsigned *bits) {
  static const char *const names[] = {"e8",  "e16", "e32", "e64", "m1",
                                      "m2",  "m4",  "m8",  "mf8", "mf4",
                                      "mf2", "tu",  "ta",  "mu",  "ma"};
  static const unsigned values[] = {0x00, 0x08, 0x10, 0x18, 0x00,
                                    0x01, 0x02, 0x03, 0x05, 0x06,
                                    0x07, 0x00, 0x40, 0x00, 0x80};
  int i;
  for (i = 0; i < 15; i++) {
    if (strcmp(text, names[i]) == 0) {
      *bits = values[i];
      return i < 4 ? 0 : i < 11 ? 1 : i < 13 ? 2 : 3;
    }
  }
  return -1;
}

static int parse_vtype(RvvAsm *a, const char *const *ops, int count,
                       unsigned *out) {
  long raw;
  int i;
  int last = -1;
  *out = 0;
  if (count == 1 && parse_number(ops[0], &raw)) {
    *out = (unsigned)raw;
    return raw >= 0;
  }
  for (i = 0; i < count; i++) {
    unsigned bits;
    int kind = vtype_word(ops[i], &bits);
    if (kind <= last || (i == 0 && kind != 0)) {
      return fail(a, "the vector type must be written e<sew>[,m<lmul>]"
                     "[,ta|tu][,ma|mu]",
                  ops[i]);
    }
    last = kind;
    *out |= bits;
  }
  return 1;
}

static int put_vtype(RvvAsm *a, char kind, const char *const *ops,
                     int count) {
  unsigned vtype;
  unsigned limit = kind == 'k' ? 2047u : 1023u;
  if (!parse_vtype(a, ops, count, &vtype)) {
    return 0;
  }
  if (vtype > limit) {
    return fail(a, "the vector type does not fit the immediate", NULL);
  }
  a->word |= vtype << 20;
  return 1;
}

static int operand_counts(const RiscvVectorRow *row, int *need,
                          int *optional) {
  const char *p;
  *need = 0;
  *optional = 0;
  for (p = row->operands; *p; p++) {
    if (*p == 'm') {
      (*optional)++;
    } else if (*p == 'k' || *p == 'K') {
      (*need)++;
      *optional += 3;
    } else {
      (*need)++;
    }
  }
  return *need;
}

static int parse_operands(RvvAsm *a, const RiscvVectorRow *row,
                          const char *const *ops, int count) {
  const char *p;
  int need;
  int optional;
  int i = 0;
  operand_counts(row, &need, &optional);
  if (count < need || count > need + optional) {
    return fail(a, "the operand count is wrong for this instruction", NULL);
  }
  for (p = row->operands; *p; p++) {
    if (*p == 'm') {
      if (i < count && strcmp(ops[i], "v0.t") != 0) {
        return fail(a, "the mask operand must be v0.t", ops[i]);
      }
      a->vm = i < count ? 0 : 1;
      i++;
      continue;
    }
    if (*p == 'k' || *p == 'K') {
      return put_vtype(a, *p, ops + i, count - i);
    }
    if (i >= count) {
      return fail(a, "an operand is missing", NULL);
    }
    if (!put_operand(a, *p, ops[i++])) {
      return 0;
    }
  }
  return 1;
}

static uint32_t base_word(const RiscvVectorRow *row, const RvvShape *shape) {
  if (row->category == RVV_LOAD || row->category == RVV_STORE) {
    uint32_t w = row->category == RVV_LOAD ? 0x07u : 0x27u;
    w |= (uint32_t)(shape->nf - 1) << 29;
    w |= (uint32_t)row->funct6 << 26;
    if (!(row->flags & RVV_BYTES)) {
      w |= (uint32_t)eew_width(shape->eew) << 12;
    }
    return w;
  }
  if (row->category == RVV_OPCFG) {
    return 0x57u | (7u << 12) | ((uint32_t)row->funct6 << 30);
  }
  return 0x57u | ((uint32_t)row->category << 12) |
         ((uint32_t)row->funct6 << 26);
}

static int isa_allows(RvvAsm *a, const RiscvVectorRow *row,
                      const RvvShape *shape) {
  RiscvExtSet ext = a->isa ? a->isa->extensions : ~(RiscvExtSet)0;
  if (!(ext & RISCV_EXT_ZVE32X)) {
    return fail(a, "this is a vector instruction, and the image's ISA has "
                   "no vector unit; add v or a zve* extension to --isa",
                NULL);
  }
  if ((row->flags & RVV_FLOAT) && !(ext & RISCV_EXT_ZVE32F)) {
    return fail(a, "this is a floating-point vector instruction, which "
                   "needs zve32f, zve64f, zve64d or v",
                NULL);
  }
  if (strchr(row->name, '@') && shape->eew == 64 &&
      !(ext & RISCV_EXT_ZVE64X)) {
    return fail(a, "64-bit elements need zve64x, zve64f, zve64d or v",
                NULL);
  }
  return 1;
}

static int masked_v0(const RiscvVectorRow *row, uint32_t word) {
  if (((word >> 7) & 31u) != 0 || ((word >> 25) & 1u) != 0 ||
      row->category == RVV_STORE || row->category == RVV_OPCFG) {
    return 0;
  }
  if (row->flags & (RVV_MASK_DEST | RVV_REDUCE)) {
    return 0;
  }
  return row->operands[0] == 'd';
}

static int whole_aligned(const RiscvVectorRow *row, uint32_t word, int nf) {
  unsigned group;
  if (!(row->flags & RVV_WHOLE)) {
    return 1;
  }
  group = row->category == RVV_OPIVI ? row->sub1 + 1u : (unsigned)nf;
  if (((word >> 7) & 31u) % group != 0) {
    return 0;
  }
  return row->category != RVV_OPIVI || ((word >> 20) & 31u) % group == 0;
}

static void finish_fields(RvvAsm *a, const RiscvVectorRow *row) {
  if (row->category == RVV_OPCFG) {
    return;
  }
  if (!uses_field1(row)) {
    a->word |= (uint32_t)row->sub1 << 15;
  }
  if (!uses_field2(row)) {
    a->word |= (uint32_t)row->sub2 << 20;
  }
  a->word |= (uint32_t)(a->vm & 1) << 25;
}

int riscv_vector_assemble(const RiscvIsa *isa, const char *mnemonic,
                          const char *const *operands, int count,
                          uint32_t *word, char *error, size_t size) {
  RvvShape shape;
  RvvAsm a;
  const RiscvVectorRow *row = find_row(mnemonic, &shape);
  memset(&a, 0, sizeof(a));
  a.isa = isa;
  a.mnemonic = mnemonic ? mnemonic : "";
  a.error = error;
  a.size = size;
  a.vm = 1;
  if (!row) {
    return fail(&a, "not a vector instruction", NULL);
  }
  if (!isa_allows(&a, row, &shape)) {
    return 0;
  }
  a.word = base_word(row, &shape);
  if (!parse_operands(&a, row, operands, count)) {
    return 0;
  }
  finish_fields(&a, row);
  if (masked_v0(row, a.word)) {
    return fail(&a, "a masked instruction may not write v0", NULL);
  }
  if (!whole_aligned(row, a.word, shape.nf)) {
    return fail(&a, "a whole-register group must start at a register "
                    "number that is a multiple of its size",
                NULL);
  }
  *word = a.word;
  return 1;
}

static const RiscvVectorRow *cfg_row(uint32_t word) {
  unsigned marker;
  int i;
  if (!(word >> 31)) {
    marker = 0;
  } else if ((word >> 30) == 3u) {
    marker = 3;
  } else if (((word >> 25) & 0x3fu) == 0) {
    marker = 2;
  } else {
    return NULL;
  }
  for (i = 0; i < ROW_COUNT; i++) {
    if (ROWS[i].category == RVV_OPCFG && ROWS[i].funct6 == marker) {
      return &ROWS[i];
    }
  }
  return NULL;
}

static int fixed_fields_ok(const RiscvVectorRow *row, uint32_t word) {
  if (!uses_field1(row) && ((word >> 15) & 31u) != row->sub1) {
    return 0;
  }
  if (!uses_field2(row) && ((word >> 20) & 31u) != row->sub2) {
    return 0;
  }
  return vm_ok(row, (word >> 25) & 1u);
}

static const RiscvVectorRow *arith_row(uint32_t word) {
  unsigned category = (word >> 12) & 7u;
  unsigned funct6 = word >> 26;
  int i;
  for (i = 0; i < ROW_COUNT; i++) {
    const RiscvVectorRow *row = &ROWS[i];
    if (row->category == category && row->funct6 == funct6 &&
        fixed_fields_ok(row, word)) {
      return row;
    }
  }
  return NULL;
}

static int mem_row_fits(const RiscvVectorRow *row, uint32_t word,
                        const RvvShape *shape) {
  unsigned mop = (word >> 26) & 3u;
  if (row->funct6 != mop || !nf_ok(row, shape->nf)) {
    return 0;
  }
  if (mop == 0 && ((word >> 20) & 31u) != row->sub2) {
    return 0;
  }
  if ((row->flags & RVV_BYTES) && ((word >> 12) & 7u) != 0) {
    return 0;
  }
  return vm_ok(row, (word >> 25) & 1u);
}

static const RiscvVectorRow *mem_row(uint32_t word, RvvShape *shape) {
  unsigned category = (word & 0x7fu) == 0x07u ? RVV_LOAD : RVV_STORE;
  int i;
  shape->eew = width_eew((word >> 12) & 7u);
  shape->nf = (int)(word >> 29) + 1;
  if (shape->eew < 0 || ((word >> 28) & 1u)) {
    return NULL;
  }
  for (i = 0; i < ROW_COUNT; i++) {
    if (ROWS[i].category == category && mem_row_fits(&ROWS[i], word, shape)) {
      return &ROWS[i];
    }
  }
  return NULL;
}

static const RiscvVectorRow *decode_row(uint32_t word, RvvShape *shape) {
  unsigned opcode = word & 0x7fu;
  shape->nf = 1;
  shape->eew = 8;
  if (opcode == 0x57u) {
    return ((word >> 12) & 7u) == 7u ? cfg_row(word) : arith_row(word);
  }
  if (opcode == 0x07u || opcode == 0x27u) {
    return mem_row(word, shape);
  }
  return NULL;
}

int riscv_vector_vtype_text(unsigned vtype, char *buffer, size_t size) {
  static const char *const lmul[] = {"m1",  "m2",  "m4",  "m8",
                                     NULL,  "mf8", "mf4", "mf2"};
  unsigned sew = (vtype >> 3) & 7u;
  if ((vtype >> 8) || sew > 3 || !lmul[vtype & 7u]) {
    return snprintf(buffer, size, "%u", vtype);
  }
  return snprintf(buffer, size, "e%u,%s,%s,%s", 8u << sew, lmul[vtype & 7u],
                  (vtype & 0x40u) ? "ta" : "tu",
                  (vtype & 0x80u) ? "ma" : "mu");
}

static int operand_text(char kind, uint32_t word, char *out, size_t size) {
  unsigned f7 = (word >> 7) & 31u;
  unsigned f15 = (word >> 15) & 31u;
  unsigned f20 = (word >> 20) & 31u;
  switch (kind) {
  case 'd':
    return snprintf(out, size, "v%u", f7);
  case 'D':
    return snprintf(out, size, "%s", riscv_reg_name((int)f7));
  case 'G':
    return snprintf(out, size, "%s", riscv_freg_name((int)f7));
  case 's':
    return snprintf(out, size, "v%u", f20);
  case 't':
    return snprintf(out, size, "v%u", f15);
  case 'x':
    return snprintf(out, size, "%s", riscv_reg_name((int)f15));
  case 'f':
    return snprintf(out, size, "%s", riscv_freg_name((int)f15));
  case 'r':
    return snprintf(out, size, "%s", riscv_reg_name((int)f20));
  case 'i':
    return snprintf(out, size, "%d", (int)f15 - (f15 & 16u ? 32 : 0));
  case 'u':
  case 'U':
    return snprintf(out, size, "%u", f15);
  case 'a':
    return snprintf(out, size, "(%s)", riscv_reg_name((int)f15));
  case 'k':
    return riscv_vector_vtype_text((word >> 20) & 0x7ffu, out, size);
  case 'K':
    return riscv_vector_vtype_text((word >> 20) & 0x3ffu, out, size);
  default:
    return snprintf(out, size, "v0");
  }
}

static int print_row(const RiscvVectorRow *row, const RvvShape *shape,
                     uint32_t word, char *buffer, size_t size) {
  char piece[48];
  const char *p;
  int used = row_name(row, shape, buffer, size);
  int first = 1;
  for (p = row->operands; used >= 0 && *p; p++) {
    if (*p == 'm' && ((word >> 25) & 1u)) {
      continue;
    }
    if (*p == 'm') {
      snprintf(piece, sizeof(piece), "v0.t");
    } else {
      operand_text(*p, word, piece, sizeof(piece));
    }
    used += snprintf(buffer + used, size - (size_t)used, "%s%s",
                     first ? " " : ",", piece);
    first = 0;
    if ((size_t)used >= size) {
      return -1;
    }
  }
  return used;
}

static int decoded_allowed(const RiscvIsa *isa, const RiscvVectorRow *row,
                           const RvvShape *shape) {
  RvvAsm a;
  memset(&a, 0, sizeof(a));
  a.isa = isa;
  a.mnemonic = row->name;
  return isa_allows(&a, row, shape);
}

int riscv_vector_format(const RiscvIsa *isa, uint32_t word, char *buffer,
                        size_t size) {
  RvvShape shape;
  const RiscvVectorRow *row;
  if (!buffer || !size) {
    return -1;
  }
  row = decode_row(word, &shape);
  if (!row || !whole_aligned(row, word, shape.nf) ||
      (isa && !decoded_allowed(isa, row, &shape))) {
    return -1;
  }
  return print_row(row, &shape, word, buffer, size);
}
