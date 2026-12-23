// The 3D engine's vertices on the PSP's vector unit, four at a time (m2e_fast.cpp says what for). The PC test builds the same in C
// out of the assembled code (tools/psp/vec2c.py), so only instructions that tool knows, and none that matters in a delay slot.
.set noreorder
.set noat
.text
.globl mv_points
.ent mv_points
// mv_points(const void *in /* big-endian halfwords x y z, 8 fraction bits, a word's start */, int *out /* camera x y z 16.16,
//           screen x | y << 16 */, int fours, const float *k)
// k: the matrix's rows x, y, z (a b c -), its move (x y z -), then: scale x, - scale y, -, -; four times one less a hair
mv_points:
 lv.q C700,0($7)
 lv.q C710,16($7)
 lv.q C720,32($7)
 lv.q C730,48($7)
 lv.q C600,64($7)
 lv.q C610,80($7)
1:
 lw $8,0($4)
 lw $9,4($4)
 lw $10,8($4)
 lw $11,12($4)
 lw $12,16($4)
 lw $13,20($4)
 wsbh $8,$8
 wsbh $9,$9
 wsbh $10,$10
 wsbh $11,$11
 wsbh $12,$12
 wsbh $13,$13
 mtv $8,S300
 mtv $9,S301
 srl $14,$9,16
 ins $14,$10,16,16
 srl $15,$10,16
 mtv $14,S310
 mtv $15,S311
 mtv $11,S320
 mtv $12,S321
 srl $24,$12,16
 ins $24,$13,16,16
 srl $25,$13,16
 mtv $24,S330
 mtv $25,S331
 vs2i.p C000,C300
 vs2i.p C010,C310
 vs2i.p C020,C320
 vs2i.p C030,C330
 vi2f.t C000,C000,24
 vi2f.t C010,C010,24
 vi2f.t C020,C020,24
 vi2f.t C030,C030,24
 addiu $6,$6,-1
 addiu $4,$4,24
 vdot.t S100,C700,C000
 vdot.t S101,C710,C000
 vdot.t S102,C720,C000
 vdot.t S110,C700,C010
 vdot.t S111,C710,C010
 vdot.t S112,C720,C010
 vdot.t S120,C700,C020
 vdot.t S121,C710,C020
 vdot.t S122,C720,C020
 vdot.t S130,C700,C030
 vdot.t S131,C710,C030
 vdot.t S132,C720,C030
 vadd.t C100,C100,C730
 vadd.t C110,C110,C730
 vadd.t C120,C120,C730
 vadd.t C130,C130,C730
 vrcp.q C200,R102
 vf2iz.t C500,C100,16
 vf2iz.t C510,C110,16
 vf2iz.t C520,C120,16
 vf2iz.t C530,C130,16
 vscl.q C210,C200,S600
 vscl.q C220,C200,S601
 vmul.q R400,R100,C210
 vmul.q R401,R101,C220
 vadd.q R401,R401,C610
 vf2id.q R400,R400,16
 vf2id.q R401,R401,16
 vi2s.p S503,C400
 vi2s.p S513,C410
 vi2s.p S523,C420
 vi2s.p S533,C430
 sv.q C500,0($5)
 sv.q C510,16($5)
 sv.q C520,32($5)
 sv.q C530,48($5)
 bne $6,$0,1b
 addiu $5,$5,64
 jr $31
 nop
.end mv_points

// ---- The lamps' light (gfx/lights.h: light_at and light_word, in the car's space) -------------------------------------------
// k, sixteen floats a line (lights_vec.h):
//    0  C500 .. C530   the beams: how they widen, the lamps' place, the way, the cut above, reach, rise; what spills to the sides
//   16  C600 .. C620   the spill's reach, the most that counts; the tail lamps' red; where each begins (C630 is free)
//   32  C700 .. C730   the strengths of beams and red; the hour's colour, the beams', the red's, a corner's four bytes each
//   48  the camera's space to the car's (three rows with their moves: height above the ground, way before the nose)
//   64  mv_glow_rows: 0 1 2 3, then the moves x y z and the least 1/z
//   72  mv_glow_points: the limits of `beyond` and its bits (lights_vec.h)
.macro GLOW_NUMBERS
 lv.q C500,0($7)
 lv.q C510,16($7)
 lv.q C520,32($7)
 lv.q C530,48($7)
 lv.q C600,64($7)
 lv.q C610,80($7)
 lv.q C620,96($7)
 lv.q C700,128($7)
 lv.q C710,144($7)
 lv.q C720,160($7)
 lv.q C730,176($7)
.endm
// Four points: x in C300, height in C310, the way before the nose in C330; the beams' light to C100, the red to C110. Uses C120, C130,
// C320, C430.
.macro GLOW_LIGHT
 // the beams: d in C330, x in C300, height in C310
 vscl.q C120,C330,S501
 vadd.q C130,C300,C500[z,z,z,z]
 vsub.q C430,C300,C500[z,z,z,z]
 vadd.q C120,C120,C500[x,x,x,x]
 vrcp.q C120,C120
 vmul.q C130,C130,C120
 vmul.q C430,C430,C120
 vmul.q C130,C130,C130
 vmul.q C430,C430,C430
 vocp.q C130,C130
 vocp.q C430,C430
 vsat0.q C130,C130
 vsat0.q C430,C430
 vmul.q C130,C130,C130
 vmul.q C430,C430,C430
 vscl.q C120,C330,S523
 vadd.q C130,C130,C430
 vscl.q C430,C330,S521
 vadd.q C120,C120,C520[z,z,z,z]
 vadd.q C430,C430,C520[x,x,x,x]
 vsat0.q C120,C120
 vsat0.q C430,C430
 vmul.q C130,C130,C120
 vscl.q C120,C330,S510
 vmul.q C130,C130,C430
 vscl.q C430,C330,S513
 vadd.q C320,C310,C510[y,y,y,y]
 vmul.q C120,C120,C120
 vadd.q C430,C430,C510[z,z,z,z]
 vmax.q C320,C320,C320[0,0,0,0]
 vscl.q C130,C130,S503
 vrcp.q C430,C430
 vadd.q C120,C120,C120[1,1,1,1]
 vmul.q C320,C320,C430
 vmul.q C320,C320,C320
 vadd.q C320,C320,C320[1,1,1,1]
 vmul.q C120,C120,C320
 vrcp.q C120,C120
 vscl.q C430,C330,S531
 vscl.q C320,C330,S602
 vmul.q C130,C130,C120
 // what spills to the sides
 vadd.q C430,C430,C530[x,x,x,x]
 vocp.q C320,C320
 vrcp.q C430,C430
 vscl.q C120,C330,S601
 vsat0.q C320,C320
 vmul.q C430,C430,C300
 vadd.q C120,C120,C600[x,x,x,x]
 vmul.q C430,C430,C430
 vsat0.q C120,C120
 vocp.q C430,C430
 vmul.q C320,C320,C120
 vsat0.q C430,C430
 vsub.q C120,C310,C530[w,w,w,w]
 vmul.q C430,C430,C430
 vmax.q C120,C120,C120[0,0,0,0]
 vmul.q C430,C430,C320
 vadd.q C120,C120,C120[1,1,1,1]
 vrcp.q C120,C120
 vscl.q C430,C430,S532
 vsge.q C320,C330,C620[y,y,y,y]
 vmul.q C430,C430,C120
 vadd.q C130,C130,C430
 vmul.q C130,C130,C320
 vscl.q C100,C130,S700
 vsub.q C320,C610[x,x,x,x],C330
 // the tail lamps' red: the way behind the car in C320
 vscl.q C120,C320,S612
 vscl.q C430,C320,S613
 vadd.q C120,C120,C610[y,y,y,y]
 vocp.q C430,C430
 vrcp.q C120,C120
 vsat0.q C430,C430
 vmul.q C120,C120,C300
 vmul.q C430,C430,C430
 vmul.q C120,C120,C120
 vmax.q C310,C310,C310[0,0,0,0]
 vocp.q C120,C120
 vsub.q C310,C620[x,x,x,x],C310
 vsat0.q C120,C120
 vmax.q C310,C310,C310[0,0,0,0]
 vmul.q C120,C120,C430
 vsge.q C430,C320,C620[z,z,z,z]
 vmul.q C120,C120,C310
 vmul.q C120,C120,C430
 vscl.q C110,C120,S701
.endm
// The colours of C100 and C110 to C400, a word each. Uses C120, C130, C300 .. C330, C410 .. C430.
.macro GLOW_COLOUR
 vadd.q C120,C100,C110
 vmin.q C120,C120,C600[w,w,w,w]
 vscl.q C120,C120,S623
 vocp.q C120,C120
 vmul.q C100,C100,C120
 vmul.q C110,C110,C120
 vscl.q C300,C720,S100
 vscl.q C310,C730,S110
 vscl.q C320,C720,S101
 vscl.q C330,C730,S111
 vadd.q C300,C300,C310
 vadd.q C320,C320,C330
 vadd.q C300,C300,C710
 vadd.q C320,C320,C710
 vscl.q C310,C720,S102
 vscl.q C330,C730,S112
 vscl.q C130,C720,S103
 vscl.q C430,C730,S113
 vadd.q C310,C310,C330
 vadd.q C130,C130,C430
 vadd.q C310,C310,C710
 vadd.q C130,C130,C710
 vf2iz.q C300,C300,23
 vf2iz.q C320,C320,23
 vf2iz.q C310,C310,23
 vf2iz.q C130,C130,23
 vi2uc.q S400,C300
 vi2uc.q S401,C320
 vi2uc.q S402,C310
 vi2uc.q S403,C130
.endm

.globl mv_glow_rows
.ent mv_glow_rows
// mv_glow_rows(const float *in, uint32_t *out, int fours, const float *k): the light at points of the screen, four in a row at a time.
// in, for each four: the first's x y z (car's axes, over its depth) and 1/depth; what the next has more
mv_glow_rows:
 GLOW_NUMBERS
 lv.q C200,256($7)
 lv.q C210,272($7)
1:
 lv.q C000,0($4)
 lv.q C010,16($4)
 vscl.q C300,C200,S010
 vscl.q C310,C200,S011
 vscl.q C330,C200,S012
 vscl.q C320,C200,S013
 vadd.q C300,C300,C000[x,x,x,x]
 vadd.q C310,C310,C000[y,y,y,y]
 vadd.q C330,C330,C000[z,z,z,z]
 vadd.q C320,C320,C000[w,w,w,w]
 addiu $4,$4,32
 vmax.q C320,C320,C210[w,w,w,w]
 vrcp.q C320,C320
 vmul.q C300,C300,C320
 vmul.q C310,C310,C320
 vmul.q C330,C330,C320
 vadd.q C300,C300,C210[x,x,x,x]
 vadd.q C310,C310,C210[y,y,y,y]
 vadd.q C330,C330,C210[z,z,z,z]
 GLOW_LIGHT
 GLOW_COLOUR
 addiu $6,$6,-1
 sv.q C400,0($5)
 bne $6,$0,1b
 addiu $5,$5,16
 jr $31
 nop
.end mv_glow_rows

.globl mv_glow_points
.ent mv_glow_points
// mv_glow_points(const Vert *in, uint32_t *out, int fours, const float *k): the light at the engine's points (camera, 16.16); for each
// four their colours, then for each where it lies about the light (Inverse::beyond), with one bit more if it gets some.
mv_glow_points:
 GLOW_NUMBERS
 lv.q C200,192($7)
 lv.q C210,208($7)
 lv.q C220,224($7)
1:
 lv.q C000,0($4)
 lv.q C010,16($4)
 lv.q C020,32($4)
 lv.q C030,48($4)
 vi2f.q C100,R000,16
 vi2f.q C110,R001,16
 vi2f.q C120,R002,16
 vscl.q C300,C100,S200
 vscl.q C130,C110,S201
 vscl.q C310,C100,S210
 vscl.q C430,C110,S211
 vscl.q C330,C100,S220
 vscl.q C320,C110,S221
 vadd.q C300,C300,C130
 vscl.q C130,C120,S202
 vadd.q C310,C310,C430
 vscl.q C430,C120,S212
 vadd.q C330,C330,C320
 vscl.q C320,C120,S222
 vadd.q C300,C300,C130
 vadd.q C310,C310,C430
 vadd.q C330,C330,C320
 vadd.q C300,C300,C200[w,w,w,w]
 vadd.q C310,C310,C210[w,w,w,w]
 vadd.q C330,C330,C220[w,w,w,w]
 // where they lie: the limits in C000, C010, the bits in C020, C030
 lv.q C000,288($7)
 lv.q C010,304($7)
 lv.q C020,320($7)
 lv.q C030,336($7)
 vscl.q C130,C330,S531
 vslt.q C400,C330,C000[x,x,x,x]
 vadd.q C130,C130,C530[x,x,x,x]
 vslt.q C410,C000[y,y,y,y],C330
 vscl.q C400,C400,S020
 vslt.q C420,C130,C300
 vscl.q C410,C410,S021
 vadd.q C430,C300,C130
 vscl.q C420,C420,S022
 vadd.q C400,C400,C410
 vslt.q C430,C430,C430[0,0,0,0]
 vadd.q C400,C400,C420
 vscl.q C430,C430,S023
 vsub.q C320,C610[x,x,x,x],C330
 vadd.q C400,C400,C430
 vslt.q C410,C320,C010[x,x,x,x]
 vslt.q C420,C010[y,y,y,y],C320
 vscl.q C410,C410,S030
 vscl.q C420,C420,S031
 vslt.q C430,C000[z,z,z,z],C300
 vadd.q C400,C400,C410
 vslt.q C130,C300,C000[w,w,w,w]
 vscl.q C430,C430,S032
 vadd.q C400,C400,C420
 vscl.q C130,C130,S033
 vslt.q C120,C010[z,z,z,z],C310
 vadd.q C400,C400,C430
 vadd.q C410,C120,C120
 vadd.q C400,C400,C130
 vscl.q C410,C410,S033
 vadd.q C400,C400,C010[w,w,w,w]
 vadd.q C420,C400,C410
 addiu $4,$4,64
 GLOW_LIGHT
 vadd.q C120,C100,C110
 vsge.q C120,C120,C700[w,w,w,w]
 vscl.q C120,C120,S702
 vadd.q C420,C420,C120
 vf2iz.q C420,C420,0
 sv.q C420,16($5)
 GLOW_COLOUR
 addiu $6,$6,-1
 sv.q C400,0($5)
 bne $6,$0,1b
 addiu $5,$5,32
 jr $31
 nop
.end mv_glow_points
