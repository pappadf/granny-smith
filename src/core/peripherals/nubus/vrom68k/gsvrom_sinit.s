| SPDX-License-Identifier: MIT
| Copyright (c) pappadf
|
| gsvrom_sinit.s
| SecondaryInit — family swap (declaration-rom.md sec. 9).  Runs under Slot
| Manager v1+ with the Toolbox alive.  When 32-bit QuickDraw is present and
| the boot runs the monitor's 24-bit sResource (spID | GS_SISTER24), swap
| that for its f32BitMode sister, whose framebuffer is in super-slot space,
| and — if this card drives the boot screen — re-point the live GDevice
| PixMap, the DCE dCtlDevBase, the driver's cached base, and ScrnBase.
|
| Only assembled for the personality whose framebuffer has a super-slot
| address (the GC); split out of gsvrom_init.s so it builds as its own
| fragment (frag_<p>_sinit.bin) the declrom builder splices independently.

	sExecBegin GSSInit,2

GSSecondaryInit:
	movem.l	d1-d7/a0-a6,-(sp)
	movea.l	a0,a2                   | A2 = seBlock
	moveq	#0,d5
	move.b	seSlot(a2),d5

	| 32-bit QuickDraw present?  (gestaltQuickdrawVersion >= 0x0200)
	move.l	#0x71642020,d0          | 'qd  '
	dc.w	_Gestalt
	tst.w	d0
	bne	SIDone                  | no Gestalt answer — stay 24-bit
	move.l	a0,d0                   | response
	cmp.l	#0x0200,d0
	blo	SIDone                  | classic QD only — stay 24-bit

	suba.w	#spBlockSize+8,sp
	lea	8(sp),a3                | A3 = spBlock, SP = 8-byte sPRAMRec buffer
	move.b	d5,spSlot(a3)
	clr.b	spExtDev(a3)

	| D3 = the monitor's f32BitMode spID, which PrimaryInit left in slot PRAM
	move.l	sp,spResult(a3)
	movea.l	a3,a0
	moveq	#sReadPRAMRec,d0
	dc.w	_SlotManager
	moveq	#0,d3
	move.b	3(sp),d3

	| D6 = our driver's refNum (negative iff open), read from the 24-bit
	| sister's SRT record before that record goes away: the Start
	| Manager stored it there when it opened the driver.  No such
	| record: the f32BitMode family booted, and there is nothing to swap.
	bset	#4,d3                   | GS_SISTER24
	move.b	d3,spID(a3)
	movea.l	a3,a0
	moveq	#sRsrcInfo,d0
	dc.w	_SlotManager
	bne	SIPopDone
	move.w	spRefNum(a3),d6
	move.b	d5,spSlot(a3)
	move.b	d3,spID(a3)
	clr.b	spExtDev(a3)
	movea.l	a3,a0
	moveq	#sDeleteSRTRec,d0
	dc.w	_SlotManager
	bclr	#4,d3

	| the f32BitMode record in its place, carrying the refNum, enabled; and
	| the alternate raster of a monitor that has one, disabled, for Monitors
	moveq	#0,d4                   | spParamData: 0 = enabled
	bsr	SIInsert
	moveq	#3,d0
	and.b	d3,d0
	bne.s	SINoAlt
	eor.b	#GS_ALT_BIT,d3
	move.w	d6,-(sp)
	clr.w	d6                      | no driver is open on it
	moveq	#1,d4                   | disabled
	bsr	SIInsert
	move.w	(sp)+,d6
	eor.b	#GS_ALT_BIT,d3
SINoAlt:
	adda.w	#spBlockSize+8,sp

	| D7 = the new device base, the super-slot DRAM; D4 = the framebuffer in
	| it: the encoders' page, or everyone else's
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

	| patch the DCE + the driver's cached base
	tst.w	d6
	bge.s	SIScreen                | not open — nothing to patch
	move.w	d6,d0
	not.w	d0                      | unit = -refNum-1
	lsl.w	#2,d0
	movea.l	UTableBase,a0
	movea.l	(a0,d0.w),a0            | DCE handle
	move.l	(a0),d0
	dc.w	_StripAddress
	movea.l	d0,a1                   | DCE
	move.l	d7,dCtlDevBase(a1)
	move.b	d3,dCtlSlotId(a1)       | the driver's records are the new sister's
	move.l	dCtlStorage(a1),d0
	beq.s	SIScreen
	movea.l	d0,a0
	move.l	(a0),d0
	dc.w	_StripAddress
	movea.l	d0,a0
	move.l	d7,pvBase(a0)
	move.w	d3,pvSpID(a0)

SIScreen:
	| boot screen?  Tested, as the original card ROMs test it, on the first
	| GDevice in the device list (DeviceList, not MainDevice): its gdRefNum
	| names its driving driver.
	movea.l	DeviceList,a0
	move.l	a0,d0
	beq.s	SIDone
	move.l	(a0),d0
	dc.w	_StripAddress
	movea.l	d0,a1                   | GDevice
	cmp.w	gdRefNum(a1),d6
	bne.s	SIDone
	movea.l	gdPMap(a1),a0           | PixMap handle
	move.l	(a0),d0
	dc.w	_StripAddress
	movea.l	d0,a1
	move.l	d4,pmBaseAddr(a1)
	move.l	d4,ScrnBase

	bra.s	SIDone

| Insert the SRT record of spID D3, with refNum D6 and state D4.
|
| sInsertSRTRec takes spRefNum and spIOReserved as INPUTS (they
| become the new record's fields — the genuine GC ROM hands over the
| refNum exactly like this), and spsPointer must be clear.  Left
| uninitialised, spRefNum would be whatever the stack held as the record's
| refNum, and the DCE patch above would dereference that unit table entry —
| a wild pointer.
SIInsert:
	move.b	d5,spSlot(a3)
	move.b	d3,spID(a3)
	clr.b	spExtDev(a3)
	clr.l	spsPointer(a3)
	move.l	d4,spParamData(a3)
	clr.w	spIOReserved(a3)
	move.w	d6,spRefNum(a3)
	movea.l	a3,a0
	moveq	#sInsertSRTRec,d0
	dc.w	_SlotManager
	rts

SIPopDone:
	adda.w	#spBlockSize+8,sp
SIDone:
	clr.w	seStatus(a2)            | success
	movem.l	(sp)+,d1-d7/a0-a6
	rts

	sExecEnd GSSInit
