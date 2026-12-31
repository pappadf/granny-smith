| SPDX-License-Identifier: MIT
| Copyright (c) pappadf
|
| ops_toby.s
| Macintosh II Video Card ("Toby") personality: CPB equates + data/ops
| macros.  Register model per mac_ii_video_card.h: the TFB's registers one
| byte per long word, the Bt453 RAMDAC, the VBL interrupt control -- all
| behind the card's INVERTED data bus, so every value meant for a register
| is written complemented (VRAM is not: the two inversions cancel).  One
| fixed 640 x 480 raster with a 1024-pixel line at every depth; no sense
| lines (one monitor).

| --- CPB equates -------------------------------------------------------------
.equ GS_DRHW,          0x0001          | TFB DrHW (Display_Video_Apple_TFB)
.equ GS_FB_OFFSET,     0x20            | framebuffer offset in VRAM: vpBaseOffset,
                                        | as in Apple's ROM (the page base the
                                        | TFB scans from, 8 long words)
.equ GS_NMODES,        4               | mode-list entries 0x80..0x83 (1/2/4/8 bpp)
.equ GS_NPAGES,        1               | one framebuffer declared (mPageCnt)
.equ GS_FIRSTDIRECT,   8               | no direct-RGB depth codes on this card
.equ GS_SISTER24,     0               | no f32BitMode family, so no 24-bit sister
.equ GS_ALT_BIT,       0               | no monitor with an alternate raster
.equ GS_MONO_CONFIGS,  0               | no monitor the driver grays by itself
.equ GS_TFB_TAKEOVER,  1               | ROMs and System 7 replace this card's driver
.equ GS_FBOFS_REC,     0               | the FbBase op gives the page itself

	.macro	GSDrvrName
	dc.b	24
	.ascii	".Display_Video_Apple_TFB"
	.endm

| Register addresses from the 0xFs000000 slot base.  A TFB register is the
| byte on lane 3 of its long word; the RAMDAC's are on lane 0.
.equ TREG_BASEHI,      0x8000B         | TFB register 2: page base (long words), high
.equ TREG_BASELO,      0x8000F         | TFB register 3: page base, low
.equ TREG_MODE,        0x8003F         | TFB register 15: depth in bits 5-4
.equ TREG_CLUTDATA,    0x90018         | Bt453 palette data (R, G, B)
.equ TREG_CLUTADDR,    0x9001C         | Bt453 palette address
.equ TREG_CLRVINT,     0xA0003         | write: clear the VBL interrupt and enable it
.equ TREG_DISVINT,     0xA0007         | write: disable the VBL interrupt

| --- CPB data (EmitCPB <pfx>) ------------------------------------------------
	.macro	EmitCPB pfx
| Top-level video spID (sRsrcVideo8, the one Apple's ROM keeps for a card
| with the 8-bit expansion kit); geometry lives only in the generated
| records.
\pfx&SpidTab:
	dc.w	0x0080
	dc.w	0                       | terminator
| 50%-gray fill pattern per depth code (csMode - 0x80).
\pfx&PatTab:
	dc.l	0xAAAAAAAA              | 1 bpp checker
	dc.l	0xCCCCCCCC              | 2 bpp
	dc.l	0xF0F0F0F0              | 4 bpp
	dc.l	0xFF00FF00              | 8 bpp
	.endm

| --- Ops (EmitOps <pfx>) -----------------------------------------------------
	.macro	EmitOps pfx

| HwInit: the Bt453 comes up black, so load the two colours the 1 bpp boot
| gray uses: pixel 0 white, pixel 1 black.  At 1 bpp pixel p reaches the
| RAMDAC at address (~p & 1) << 7, and the bus complements address and data.
\pfx&HwInit:
	move.b	#0x7F,TREG_CLUTADDR(a4) | chip address $80: pixel 0
	clr.b	TREG_CLUTDATA(a4)       | R, G, B = $FF
	clr.b	TREG_CLUTDATA(a4)
	clr.b	TREG_CLUTDATA(a4)
	st	TREG_CLUTADDR(a4)       | chip address $00: pixel 1
	st	TREG_CLUTDATA(a4)       | R, G, B = $00
	st	TREG_CLUTDATA(a4)
	st	TREG_CLUTDATA(a4)
	rts

| FbBase: out A1 = framebuffer base address (in from A4 = slot base).
\pfx&FbBase:
	lea	GS_FB_OFFSET(a4),a1
	rts

| BaseAddr: out D0.L = the csBaseAddr the driver reports (A5 = private
| storage; runs in the CALLER's addressing mode -- no hardware access).
\pfx&BaseAddr:
	move.l	pvBase(a5),d0
	add.l	#GS_FB_OFFSET,d0        | device base + vpBaseOffset
	rts

| ReadSense: the card has no sense lines; its one monitor is always there.
\pfx&ReadSense:
	move.w	#0x80,d0
	rts

| SetDepth: in D0.W = depth code 0..3 (1<<code bpp), D1.W = row bytes
| (unused: the TFB's line is 1024 pixels at every depth).  Programs the
| depth and the page base, which also ends the power-on blank.
\pfx&SetDepth:
	move.l	d0,-(sp)
	lsl.b	#4,d0
	not.b	d0
	move.b	d0,TREG_MODE(a4)        | depth in bits 5-4, complemented
	st	TREG_BASEHI(a4)         | page base high = 0
	move.b	#~(GS_FB_OFFSET/4),TREG_BASELO(a4) | low = 8 long words
	move.l	(sp)+,d0
	rts

| ClutWrite: in D0.W = palette index, D1.B/D2.B/D3.B = R/G/B (A5 = private
| storage, for the depth).  At d bpp pixel value i reaches the Bt453 at
| (~i) in the top d bits with zeros below; through the inverted bus that is
| the index shifted into the top d bits with ones below, and each colour
| component complemented.
\pfx&ClutWrite:
	movem.l	d0-d5,-(sp)
	move.w	pvMode(a5),d4
	sub.w	#0x80,d4                | depth code
	moveq	#1,d5
	lsl.w	d4,d5                   | d = bits per pixel
	moveq	#8,d4
	sub.w	d5,d4                   | s = 8 - d
	and.w	#0xFF,d0
	lsl.w	#8,d0
	st	d0                      | index in the high byte, ones below
	lsl.w	d4,d0
	lsr.w	#8,d0                   | (index << s) | ((1 << s) - 1)
	move.b	d0,TREG_CLUTADDR(a4)
	not.b	d1
	move.b	d1,TREG_CLUTDATA(a4)
	not.b	d2
	move.b	d2,TREG_CLUTDATA(a4)
	not.b	d3
	move.b	d3,TREG_CLUTDATA(a4)
	movem.l	(sp)+,d0-d5
	rts

| VblEnable / VblAck: ClrVInt clears the pending interrupt and enables the
| next.  VblDisable: DisableVInt masks it.  Any value will do.
\pfx&VblEnable:
	st	TREG_CLRVINT(a4)
	rts
\pfx&VblDisable:
	st	TREG_DISVINT(a4)
	rts
\pfx&VblAck:
	st	TREG_CLRVINT(a4)
	rts
	.endm
