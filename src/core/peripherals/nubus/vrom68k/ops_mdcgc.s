| SPDX-License-Identifier: MIT
| Copyright (c) pappadf
|
| ops_mdcgc.s
| 8*24 GC ("Dolphin") personality: CPB equates + data/ops macros.
|
| The GC's display hardware is in SUPER slot space (0xs0000000): the frame
| buffer in the card's DRAM, the CRTC and interrupt registers of the memory
| controller, the AC842A RAMDAC.  STANDARD slot space reaches the same frame
| buffer, which is what the 24-bit sResource family declares.  The register
| use is the genuine declaration ROM's (341-0266): PrimaryInit's sense read
| ($1CF6, $243C), the driver's programMode ($3436) and loadCRTCandCLUT
| ($3684), its VBL control ($2FFA, $304A) and its slot interrupt.  The CRTC
| is given only its active area: the rest of its timing is the monitor's.

| --- CPB equates -------------------------------------------------------------
.equ GS_DRHW,          0x001D          | GC DrHW (Display_Video_Apple_MDCGC)
.equ GS_NMODES,        6               | 0x80..0x85 = 1/2/4/8/16/32 bpp; each
                                        | sResource declares those it has
.equ GS_NPAGES,        1               | one framebuffer (mPageCnt); with
                                        | only one page the driver assembles
                                        | no page code at all and needs no
                                        | SetPage op -- see gsvrom_drvr.s
.equ GS_FIRSTDIRECT,   4               | 0x84 and 0x85 are direct RGB
.equ GS_SISTER24,     0x10            | the 24-bit sister of each monitor: $Ax -> $Bx
.equ GS_ALT_BIT,       8               | an encoder's full-frame raster: $A0 -> $A8
.equ GS_MONO_CONFIGS,  0x000A          | configurations 1 and 3 (bits) are
                                        | monochrome monitors
.equ GS_TFB_TAKEOVER,  0               | no System replaces this card's driver
.equ GS_FBOFS_REC,     1               | the FbBase op gives the DRAM; the page
                                        | in it is the record's vpBaseOffset

	.macro	GSDrvrName
	dc.b	26
	.ascii	".Display_Video_Apple_MDCGC"
	.endm

| Super-slot addresses (offsets from 0xs0000000).
.equ GREG_DRAM,        0xC000000       | the card's DRAM: MajorBaseOS
.equ GREG_FB_PAGE,     0x10000         | the page's offset in it ...
.equ GREG_FB_ENCODER,  0x11400         | ... and the NTSC and PAL encoders'
.equ GREG_VIDCOMM,     0xC007300       | VidComm mode-change record in the DRAM:
                                        | +0 go, +4 ack, +8 fb base, +C rowBytes,
                                        | +10 bpp, +14 scanlines, +18 the GC OS's tag
.equ GREG_DRIVE,       0x400002C       | sense-line drives: line 2, then +4, +8
.equ GREG_SENSE,       0x4000044       | sense lines, bit 31: line 2, then +4, +8
.equ GREG_DOORBELL,    0x4000050       | interrupts the Am29000
.equ GREG_CRTC,        0x4400000       | CRTC registers, a longword cell each
.equ GREG_VBLACK,      0x4400048       | clear: the slot VBL is serviced
.equ GREG_SERIAL,      0x4C00000       | W: shifts bit 31 into the CRTC's latch;
                                        | R: bit 31 is the vertical blanking
.equ GREG_CLUTADDR,    0x6C00000       | RAMDAC index
.equ GREG_CLUTDATA,    0x6C00004       | RAMDAC palette data (3 byte writes: R,G,B)
.equ GREG_PCBR,        0x6C00008       | RAMDAC control in bits 31-24; PCBR0 when
                                        | the index is 0
.equ GC_TAG,           0x57593160      | the GC OS's tag at VidComm+0x18

| --- CPB data (EmitCPB <pfx>) ------------------------------------------------
	.macro	EmitCPB pfx
| Top-level video spIDs, 0xA0 | configuration; geometry lives only in the
| generated records.
\pfx&SpidTab:
	dc.w	0x00A0,0x00A1,0x00A2,0x00A3,0x00A4,0x00A5,0x00A6,0x00A7,0x00A8,0x00AC
	dc.w	0                       | terminator
| Raw 3-bit sense -> functional sResource spID (0 = none here).
\pfx&SenseMap:
	dc.b	0xA7                    | 000 21" RGB
	dc.b	0xA1                    | 001 15" Portrait
	dc.b	0xA2                    | 010 12" RGB
	dc.b	0xA3                    | 011 21" two-page monochrome
	dc.b	0xA4                    | 100 NTSC by its plain code
	dc.b	0                       | 101 RGB Portrait: not a monitor of this card
	dc.b	0xA6                    | 110 13" RGB
	dc.b	0                       | 111 extended sense (ExtMap), or nothing
| Extended sense code -> spID, ended by spID 0.
\pfx&ExtMap:
	dc.b	0x2D,0xA5               | 16" RGB
	dc.b	0x14,0xA4               | NTSC encoder
	dc.b	0x00,0xA0               | PAL encoder
	dc.b	0x30,0xA0               | PAL encoder, its other code
	dc.b	0,0
| CRTC active width and height words and the RAMDAC's clock bits, by
| configuration (the spID's low four bits).
\pfx&RasterTab:
	dc.w	0x27E,0x210,0x80        | 0 PAL 640x480
	dc.w	0x09E,0x6CC,0xC0        | 1 15" Portrait
	dc.w	0x1FE,0x300,0x80        | 2 12" RGB
	dc.w	0x11E,0x6CC,0xC0        | 3 21" two-page
	dc.w	0x1FE,0x1B1,0x80        | 4 NTSC 512x384
	dc.w	0x19E,0x4E0,0xA0        | 5 16" RGB
	dc.w	0x27E,0x3C0,0x80        | 6 13" RGB
	dc.w	0x11E,0x6CC,0xC0        | 7 21" RGB
	dc.w	0x2FE,0x240,0x80        | 8 PAL 768x576
	dc.w	0,0,0,0,0,0,0,0,0       | 9-B: none
	dc.w	0x27E,0x1E1,0x80        | C NTSC 640x480
| PCBR0's depth bits per depth code.
\pfx&DepthTab:
	dc.b	0x00,0x08,0x10,0x18,0x1E,0x1C
| 50%-gray fill pattern per depth code (csMode - 0x80).
\pfx&PatTab:
	dc.l	0xAAAAAAAA              | 1 bpp checker
	dc.l	0xCCCCCCCC              | 2 bpp
	dc.l	0xF0F0F0F0              | 4 bpp
	dc.l	0xFF00FF00              | 8 bpp
	dc.l	0x42104210              | 16 bpp: solid 50% gray (direct)
	dc.l	0x00808080              | 32 bpp: solid 50% gray (direct)
	.endm

| SecBases: D7 = the f32BitMode family's device base, the super-slot DRAM;
| D4 = the framebuffer in it: the encoders' page, or everyone else's.
| In D5.L = slot, D3 = the spID.
	.macro	SecBases
	move.l	d5,d0
	swap	d0
	lsl.l	#8,d0                   | slot << 24
	lsl.l	#4,d0                   | slot << 28
	add.l	#GREG_DRAM,d0
	move.l	d0,d7
	add.l	#GREG_FB_ENCODER,d0
	moveq	#3,d1
	and.b	d3,d1
	beq.s	SIPageOk
	sub.l	#GREG_FB_ENCODER-GREG_FB_PAGE,d0
SIPageOk:
	move.l	d0,d4
	.endm

| --- Ops (EmitOps <pfx>) -----------------------------------------------------
	.macro	EmitOps pfx

| HwInit: one-shot hardware bring-up quirks at PrimaryInit time.  The DRAM
| keeps the GC OS's tag over a restart, which stopped the GC OS: take it
| away, so SetDepth does not address one that is gone.
\pfx&HwInit:
	movem.l	d0/a0,-(sp)
	bsr.s	\pfx&Super
	movea.l	d0,a0
	clr.l	GREG_VIDCOMM+0x18(a0)
	movem.l	(sp)+,d0/a0
	rts

| Super: out D0.L = super-slot base (0xs0000000) derived from A4.
\pfx&Super:
	move.l	a4,d0
	lsl.l	#4,d0                   | 0xFs000000 -> 0xs0000000
	rts

| FbBase: out A1 = the DRAM the frame buffer is in (GS_FBOFS_REC).
\pfx&FbBase:
	move.l	d0,-(sp)
	bsr	\pfx&Super
	add.l	#GREG_DRAM,d0
	movea.l	d0,a1
	move.l	(sp)+,d0
	rts

| Serial: shift D1.W's low 12 bits into the CRTC's latch, high bit first,
| and strobe register D0.W (0..15) to take them.  In A0 = super-slot base.
\pfx&Serial:
	movem.l	d0-d2/a1,-(sp)
	lsl.l	#8,d1
	lsl.l	#8,d1
	lsl.l	#4,d1                   | bit 11 -> bit 31
	moveq	#11,d2
\pfx&SerialBit:
	move.l	d1,GREG_SERIAL(a0)
	add.l	d1,d1
	dbf	d2,\pfx&SerialBit
	lea	GREG_CRTC(a0),a1
	lsl.w	#2,d0
	clr.l	(a1,d0.w)
	movem.l	(sp)+,d0-d2/a1
	rts

| CardSync: BOUNDED wait for one full heartbeat cycle (bit 31 of
| the serial cell: 1->0->1).  The real declROM driver's cardSync is an
| UNBOUNDED loop — the known System 6.0.8 hang class;
| this one gives up after 256 reads per edge.
\pfx&CardSync:
	movem.l	d0-d2/a0,-(sp)
	bsr	\pfx&Super
	movea.l	d0,a0
	move.w	#255,d2
\pfx&SyncHigh:                          | wait for bit 31 = 1
	move.l	GREG_SERIAL(a0),d1
	bmi.s	\pfx&SyncFall
	dbf	d2,\pfx&SyncHigh
	bra.s	\pfx&SyncOut            | give up — never hang the boot
\pfx&SyncFall:
	move.w	#255,d2
\pfx&SyncLow:                           | wait for the falling edge
	move.l	GREG_SERIAL(a0),d1
	bpl.s	\pfx&SyncRise
	dbf	d2,\pfx&SyncLow
	bra.s	\pfx&SyncOut
\pfx&SyncRise:
	move.w	#255,d2
\pfx&SyncBack:                          | and the next rising edge
	move.l	GREG_SERIAL(a0),d1
	bmi.s	\pfx&SyncOut
	dbf	d2,\pfx&SyncBack
\pfx&SyncOut:
	movem.l	(sp)+,d0-d2/a0
	rts

| BaseAddr: out D0.L = the csBaseAddr the driver reports (A5 = private
| storage; runs in the CALLER's addressing mode — no hardware access).
| SecondaryInit moves pvBase to the super-slot DRAM when 32-bit QuickDraw,
| which can address it, is there.
\pfx&BaseAddr:
	move.l	pvBase(a5),d0
	add.l	pvFbOffs(a5),d0         | device base + vpBaseOffset
	rts

| ReadSense: out D0.W = functional spID (0 = no monitor of this card's).
| The three sense lines undriven, and for code 7 Apple's extended sense:
| each line driven low in turn, the other two read (lines 1 and 0, 2 and 0,
| 2 and 1).
\pfx&ReadSense:
	movem.l	d1-d3/a0-a1,-(sp)
	bsr	\pfx&Super
	movea.l	d0,a0
	clr.l	GREG_DRIVE(a0)          | release every line
	clr.l	GREG_DRIVE+4(a0)
	clr.l	GREG_DRIVE+8(a0)
	move.l	GREG_SENSE(a0),d0       | line 2 -> bit 31
	add.l	d0,d0                   | -> X
	moveq	#0,d1
	addx.w	d1,d1
	move.l	GREG_SENSE+4(a0),d0     | line 1
	add.l	d0,d0
	addx.w	d1,d1
	move.l	GREG_SENSE+8(a0),d0     | line 0
	add.l	d0,d0
	addx.w	d1,d1                   | D1 = the raw code
	cmp.w	#7,d1
	beq.s	\pfx&SenseExt
	lea	\pfx&SenseMap(pc),a1
	moveq	#0,d0
	move.b	(a1,d1.w),d0
	bra.s	\pfx&SenseDone
\pfx&SenseExt:
	moveq	#0,d1                   | D1 = the extended code
	moveq	#0,d2                   | D2 = the line driven, as a cell offset
\pfx&SenseLine:
	moveq	#-1,d0
	lea	GREG_DRIVE(a0),a1
	move.l	d0,(a1,d2.w)
	moveq	#0,d3                   | D3 = the line read
\pfx&SenseBit:
	cmp.w	d2,d3
	beq.s	\pfx&SenseNext          | not the driven one
	lea	GREG_SENSE(a0),a1
	move.l	(a1,d3.w),d0
	add.l	d0,d0
	addx.w	d1,d1
\pfx&SenseNext:
	addq.w	#4,d3
	cmp.w	#12,d3
	bne.s	\pfx&SenseBit
	lea	GREG_DRIVE(a0),a1
	clr.l	(a1,d2.w)
	addq.w	#4,d2
	cmp.w	#12,d2
	bne.s	\pfx&SenseLine
	lea	\pfx&ExtMap(pc),a1
\pfx&SenseLook:
	move.b	(a1)+,d2
	moveq	#0,d0
	move.b	(a1)+,d0
	beq.s	\pfx&SenseDone          | table end: unknown, or nothing connected
	cmp.b	d1,d2
	bne.s	\pfx&SenseLook
\pfx&SenseDone:
	movem.l	(sp)+,d1-d3/a0-a1
	tst.w	d0
	rts

| SetDepth: in D0.W = depth code 0..5, D1.W = the target mode's vpRowBytes,
| D2.B = the sResource's spID.  With the GC OS running the geometry goes to it
| through the VidComm record and it answers there; the RAMDAC then takes the
| depth and the CRTC the raster either way.
\pfx&SetDepth:
	movem.l	d0-d4/a0-a1,-(sp)
	move.w	d0,d3                   | D3 = depth code
	moveq	#0,d4
	move.w	d1,d4                   | D4 = rowBytes
	bsr	\pfx&Super
	movea.l	d0,a0                   | A0 = super-slot base
	and.w	#15,d2                  | D2 = the configuration
	cmp.l	#GC_TAG,GREG_VIDCOMM+0x18(a0)
	bne.s	\pfx&DepthDirect        | no GC OS
	add.l	#GREG_DRAM+GREG_FB_ENCODER,d0
	moveq	#3,d1
	and.w	d2,d1
	beq.s	\pfx&DepthPage
	sub.l	#GREG_FB_ENCODER-GREG_FB_PAGE,d0
\pfx&DepthPage:
	move.l	d0,GREG_VIDCOMM+0x08(a0)        | frame buffer base
	move.l	d4,GREG_VIDCOMM+0x0C(a0)        | rowBytes
	moveq	#1,d0
	lsl.l	d3,d0
	cmp.w	#32,d0
	bne.s	\pfx&DepthBpp
	moveq	#24,d0                  | the GC OS's name for 32
\pfx&DepthBpp:
	move.l	d0,GREG_VIDCOMM+0x10(a0)        | bpp
	moveq	#0,d0
	move.w	d2,d0
	mulu	#6,d0
	lea	\pfx&RasterTab(pc),a1
	move.w	2(a1,d0.w),d0
	move.l	d0,GREG_VIDCOMM+0x14(a0)        | scan count
	move.l	#0x80000000,GREG_VIDCOMM(a0)    | go
	moveq	#-1,d0
	move.l	d0,GREG_DOORBELL(a0)
	move.w	#255,d1
\pfx&DepthAck:                         | the card clears ack byte 0
	tst.b	GREG_VIDCOMM+0x04(a0)
	dbeq	d1,\pfx&DepthAck
	move.l	d0,GREG_VIDCOMM+0x04(a0)        | release
\pfx&DepthDirect:
	mulu	#6,d2
	lea	\pfx&RasterTab(pc),a1
	adda.w	d2,a1                   | A1 = this configuration's row
	moveq	#0,d0
	lea	\pfx&DepthTab(pc),a0
	move.b	(a0,d3.w),d0
	or.w	4(a1),d0                | PCBR0 = clock bits | depth bits
	swap	d0
	lsl.l	#8,d0
	move.l	d0,d3
	bsr	\pfx&Super
	movea.l	d0,a0
	clr.l	GREG_CLUTADDR(a0)       | index 0: PCBR0
	move.l	d3,GREG_PCBR(a0)
	moveq	#3,d0                   | CRTC register 3: active width
	move.w	(a1),d1
	bsr	\pfx&Serial
	moveq	#9,d0                   | 9: active height
	move.w	2(a1),d1
	bsr	\pfx&Serial
	.ifc	\pfx,DR
	btst	#1,pvFlags+1(a5)
	bne.s	\pfx&DepthNoVBL
	bsr	\pfx&VblEnable
	bra.s	\pfx&DepthRun
\pfx&DepthNoVBL:
	.endif
	bsr	\pfx&VblDisable
\pfx&DepthRun:
	movem.l	(sp)+,d0-d4/a0-a1
	bra	\pfx&CardSync

| ClutWrite: in D0.W = palette index, D1.B/D2.B/D3.B = R/G/B.
\pfx&ClutWrite:
	movem.l	d0/d4/a0,-(sp)
	move.w	d0,d4
	bsr	\pfx&Super
	movea.l	d0,a0
	move.b	d4,GREG_CLUTADDR(a0)
	move.b	d1,GREG_CLUTDATA(a0)
	move.b	d2,GREG_CLUTDATA(a0)
	move.b	d3,GREG_CLUTDATA(a0)
	movem.l	(sp)+,d0/d4/a0
	rts

| VblEnable / VblDisable: CRTC command 1 runs it with its slot interrupt, 3
| without.  VblAck clears the interrupt flag.
\pfx&VblEnable:
	movem.l	d0-d1/a0,-(sp)
	moveq	#1,d1
	bra.s	\pfx&VblCmd
\pfx&VblDisable:
	movem.l	d0-d1/a0,-(sp)
	moveq	#3,d1
\pfx&VblCmd:
	bsr	\pfx&Super
	movea.l	d0,a0
	moveq	#15,d0
	bsr	\pfx&Serial
	movem.l	(sp)+,d0-d1/a0
	rts
\pfx&VblAck:
	movem.l	d0/a0,-(sp)
	bsr	\pfx&Super
	movea.l	d0,a0
	clr.l	GREG_VBLACK(a0)
	movem.l	(sp)+,d0/a0
	rts
	.endm
