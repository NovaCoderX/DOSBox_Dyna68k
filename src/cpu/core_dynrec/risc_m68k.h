/*
 *  Copyright (C) 2002-2019  The DOSBox Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/*
	The 68k backend of the recompiling core (Amiga, m68k-amigaos gcc).

	It writes code for any 68020 to 68060, using no instruction the 68060
	traps, and is tuned for the 68060 (see CLAUDE.md). The code cache is
	big-endian like the 68k itself, so cache_addw()/cache_addd() lay down
	opcode words and extension words in the right order as they are.

	Every primitive is written (stage 2). Which opcodes the decoder may
	translate is dyn_allowed_init()'s (decoder.h's table): stage 5's set
	(dyn_allowed_ranges), every other instruction falling back to the normal
	core, or with DYNREC_ALLOW_ALL defined every opcode (a test build:
	corebench's, to try every primitive at once).

	The calling convention is m68k-amigaos gcc's: parameters on the stack,
	pushed last to first, popped by the caller; the result in d0 (a pointer
	too); d0, d1, a0 and a1 may be changed by a call, d2-d7 and a2-a6 are
	kept. Every C helper is called so, the shared code's fastcall helpers
	(DRC_FC) included: a raw call (gen_call_function_raw()) pushes the two
	parameters the decoder left in FC_OP1 and FC_OP2 itself, and a call set
	up for fastcall (gen_call_function_setup(...,true)) pushes them after
	the ones the decoder pushed. A helper that takes fewer ignores the rest.
	A byte or word parameter is pushed as a long, which is where gcc's
	callee reads it, in the long's low bytes.

	a0 is the backend's own scratch register: nothing the decoder keeps is
	in it, and a call may change it anyway; d7 its second, a data register,
	for the swapping loads below.

	A value the x86 wrote into its own code (an immediate or a displacement
	the decoder reads as the translated code runs, since the code there is
	modified) is little-endian: gen_mov_le_word_to_reg() and gen_add_le()
	load it so, swapping its bytes (ror.w #8, and swap, for a long).
*/

#if defined(__AMIGA__) && !defined(HARNESS)
#include <proto/exec.h>
#include <exec/execbase.h>
#endif


// some configuring defines that specify the capabilities of this architecture
// or aspects of the recompiling

// protect FC_ADDR over function calls if necessaray
// (not needed: FC_ADDR is d4, which a call keeps)
// #define DRC_PROTECT_ADDR_REG

// try to use non-flags generating functions if possible
#define DRC_FLAGS_INVALIDATION
// try to replace _simple functions by code (stage 7: gen_fill_function_ptr())
#define DRC_FLAGS_INVALIDATION_DCODE
// work the commonest ops' flags out inline (gen_flags_op_inline()), and a
// condition on them (gen_branchflag_inline())
#define DRC_HAS_INLINE_FLAGS
// the bytes of an inline op's four stores, which an op whose flags are
// overwritten unread branches over (gen_fill_function_ptr())
#define M68K_FLAGS_STORES 28
// INC and DEC inline too (gen_incdec_inline()): their result, the CF they
// keep made real where the lazy flags' type before them is known as the
// block is written, and their lazy flags stored, with no call
#define DRC_HAS_INLINE_INCDEC

// the backend fills in the decoder's table of opcodes allowed (decoder.h)
#define DRC_ALLOWED_TABLE

// type with the same size as a pointer
#define DRC_PTR_SIZE_IM Bit32u

// calling convention modifier
#define DRC_CALL_CONV	/* nothing */
#define DRC_FC			/* nothing */


// register mapping: the HostRegs are the 68k's data registers, their
// numbers the register field of the instructions that use them
enum HostReg {
	HOST_D0=0,
	HOST_D1,
	HOST_D2,
	HOST_D3,
	HOST_D4,
	HOST_D5,
	HOST_D6,
	HOST_D7
};


// register that holds function return values
#define FC_RETOP HOST_D0

// register used for address calculations, if the ABI does not
// state that this register is preserved across function calls
// then define DRC_PROTECT_ADDR_REG above
#define FC_ADDR HOST_D4

// register that holds the first parameter
#define FC_OP1 HOST_D1

// register that holds the second parameter
#define FC_OP2 HOST_D2

// special register that holds the third parameter for _R3 calls (byte accessible)
#define FC_OP3 HOST_D3

// register that holds byte-accessible temporary values
#define FC_TMP_BA1 HOST_D1

// register that holds byte-accessible temporary values
#define FC_TMP_BA2 HOST_D2


// temporary register for LEA
#define TEMP_REG_DRC HOST_D5

// the backend's second scratch register, a data register (a0 is the
// first): nothing the decoder keeps is in it
#define M68K_SCRATCH_D		7

// the callee-saved registers the translated code uses (d2-d5, and d7, the
// scratch), saved and restored by gen_run_code(): the MOVEM register mask
#define M68K_SAVED_REGS_PREDEC	0x3d00		// d2-d5/d7, for movem.l ...,-(sp)
#define M68K_SAVED_REGS_POSTINC	0x00bc		// d2-d5/d7, for movem.l (sp)+,...
#define M68K_SAVED_REGS_BYTES	20


// the opcodes the decoder may translate (decoder.h's table, a byte each,
// dyn_allowed[op] for the one-byte opcodes and [0x100+op] for the 0F ones,
// all 0 as it is handed over); every other instruction falls back to the
// normal core. Each range is a first and a last opcode.
static const Bit16u dyn_allowed_ranges[][2]={
	// stage 3: MOV of every form, the arithmetic and logic ops, INC and DEC,
	// the shifts, TEST, NOT, NEG, MUL and DIV (the F6 and F7 groups, through
	// C helpers), JMP and every Jcc, with the segment overrides
	{0x00,0x05},{0x08,0x0d},{0x10,0x15},{0x18,0x1d},	// ADD OR ADC SBB
	{0x20,0x25},{0x28,0x2d},{0x30,0x35},{0x38,0x3d},	// AND SUB XOR CMP
	{0x26,0x26},{0x2e,0x2e},{0x36,0x36},{0x3e,0x3e},	// ES: CS: SS: DS:
	{0x64,0x65},{0x67,0x67},							// FS: GS:, the address size (corebench's ea32)
	{0x0f,0x0f},{0x180,0x18f},							// 0F, and 0F 80-8F (Jcc near)
	{0x40,0x4f},										// INC DEC r16
	{0x70,0x7f},										// Jcc short
	{0x80,0x83},{0x84,0x85},							// the ALU group with an immediate, TEST
	{0x88,0x8c},{0x8e,0x8e},							// MOV r/m, MOV to and from a segment
	{0xa0,0xa3},{0xa8,0xa9},{0xb0,0xbf},				// MOV moffs, TEST imm, MOV imm
	{0xc0,0xc1},{0xc6,0xc7},{0xd0,0xd3},				// shifts, MOV r/m imm
	{0xe9,0xe9},{0xeb,0xeb},							// JMP near and short
	{0xf6,0xf7},{0xfe,0xff},							// the F6/F7 groups, INC DEC (and FF's others)
	// stage 4: calls and the stack, LOOP, and the operand size prefix, with
	// what corebench's fixed needs besides (CWD and CDQ, SHLD and SHRD)
	{0x66,0x66},										// the operand size
	{0x06,0x07},{0x0e,0x0e},{0x16,0x17},{0x1e,0x1f},	// PUSH and POP ES, CS, SS, DS
	{0x1a0,0x1a1},{0x1a8,0x1a9},						// PUSH and POP FS, GS
	{0x50,0x5f},{0x60,0x61},{0x68,0x68},{0x6a,0x6a},	// PUSH POP r, PUSHA POPA, PUSH imm
	{0x8f,0x8f},{0x9c,0x9d},							// POP r/m, PUSHF POPF
	{0xc2,0xc3},{0xca,0xcb},{0xc8,0xc9},				// RET, RETF, ENTER LEAVE
	{0xe8,0xe8},{0x9a,0x9a},{0xea,0xea},				// CALL near and far, JMP far
	{0xe0,0xe3},										// LOOPNE LOOPE LOOP JCXZ
	{0x98,0x99},{0x1a4,0x1a5},{0x1ac,0x1ad},			// CBW CWD, SHLD SHRD
	// stage 5: the string ops the decoder translates (MOVS, LODS, STOS, each
	// a C helper looping over the repetitions the cycles allow), and the REP
	// prefixes; CMPS, SCAS, INS and OUTS, which it doesn't, fall back as one
	// instruction, their REP and all
	{0xa4,0xa5},{0xaa,0xad},{0xf2,0xf3},
	// stage 6: the rest the decoder translates, but the system ops (0F 00,
	// 01, 20 and 22: protected mode's tables and control registers, run as
	// a program starts) and the FPU's (D8-DF, compiled in only with C_FPU);
	// SETcc turned on (off in 0.74-3) and LAHF added
	{0x69,0x69},{0x6b,0x6b},{0x1af,0x1af},				// IMUL r,r/m,imm and r,r/m
	{0x86,0x87},{0x90,0x97},{0x8d,0x8d},				// XCHG, XCHG AX (and NOP), LEA
	{0x9b,0x9b},{0xf0,0xf0},{0x9e,0x9f},				// WAIT, LOCK, SAHF LAHF
	{0xc4,0xc5},{0x1b4,0x1b5},							// LES LDS, LFS LGS
	{0xcd,0xcd},{0xcf,0xcf},							// INT, IRET
	{0xe4,0xe7},{0xec,0xef},							// IN OUT, by an immediate and by DX
	{0xf5,0xf5},{0xf8,0xfd},							// CMC, CLC STC CLI STI CLD STD
	{0x1b6,0x1b7},{0x1be,0x1bf},{0x190,0x19f},			// MOVZX MOVSX, SETcc
	// stage 6b: what games left to the normal core most (their fallback
	// logs): SCAS and CMPS (C helpers, the whole REP in one call), XLAT, LSS
	{0xa6,0xa7},{0xae,0xaf},{0xd7,0xd7},{0x1b2,0x1b2},	// CMPS, SCAS, XLAT, LSS
	{0x1a3,0x1a3},{0x1ab,0x1ab},{0x1b3,0x1b3},{0x1ba,0x1bb},	// BT, BTS, BTR, BTC (stage 6c)
};

static void dyn_allowed_init(Bit8u * allowed) {
	for (Bitu r=0;r<sizeof(dyn_allowed_ranges)/sizeof(dyn_allowed_ranges[0]);r++)
		for (Bitu op=dyn_allowed_ranges[r][0];op<=dyn_allowed_ranges[r][1];op++) allowed[op]=1;
#if defined(DYNREC_ALLOW_ALL)
	for (Bitu i=0;i<0x200;i++) allowed[i]=1;
#endif
#if defined(DYNREC_DENY)
	// a test build's opcodes turned off again (0x100+op for 0F op), to find
	// the one a fault is in: -DDYNREC_DENY=0xe2,0x1af
	static const Bitu deny[]={DYNREC_DENY};
	for (Bitu i=0;i<sizeof(deny)/sizeof(deny[0]);i++) allowed[deny[i]&0x1ff]=0;
#endif
}


// 68k opcode words used below
#define M68K_ABS_L			0x39	// effective address (xxx).L: mode 7, register 1
#define M68K_MOVE_L_ABS_DN	0x2039	// move.l (xxx).L,Dn  (| Dn<<9)
#define M68K_MOVE_W_ABS_DN	0x3039	// move.w (xxx).L,Dn  (| Dn<<9)
#define M68K_MOVE_L_IMM_DN	0x203c	// move.l #imm,Dn     (| Dn<<9)
#define M68K_MOVEQ			0x7000	// moveq #imm8,Dn     (| Dn<<9 | imm8)
#define M68K_MOVE_L_IMM_ABS	0x23fc	// move.l #imm,(xxx).L
#define M68K_MOVEA_L_ABS_A0	0x2079	// movea.l (xxx).L,a0
#define M68K_MOVEA_L_A0I_A0	0x2050	// movea.l (a0),a0
#define M68K_MOVEA_L_A0D_A0	0x2068	// movea.l d16(a0),a0
#define M68K_MOVEA_L_SPD_A0	0x206f	// movea.l d16(sp),a0
#define M68K_JMP_A0I		0x4ed0	// jmp (a0)
#define M68K_JSR_A0I		0x4e90	// jsr (a0)
#define M68K_MOVEM_L_PREDEC	0x48e7	// movem.l regs,-(sp)
#define M68K_MOVEM_L_POSTINC 0x4cdf	// movem.l (sp)+,regs
#define M68K_RTS			0x4e75	// rts
#define M68K_TST_L_DN		0x4a80	// tst.l Dn           (| Dn)
#define M68K_BLE_W			0x6f00	// ble.w d16
#define M68K_ADDQ			0x5000	// addq.s #1-8,<ea>   (| (n&7)<<9 | size<<6 | ea)
#define M68K_SUBQ			0x5100	// subq.s #1-8,<ea>   (| (n&7)<<9 | size<<6 | ea)
#define M68K_ADDI			0x0600	// addi.s #imm,<ea>   (| size<<6 | ea)
#define M68K_SUBI			0x0400	// subi.s #imm,<ea>   (| size<<6 | ea)
#define M68K_SIZE_W			1
#define M68K_SIZE_L			2
#define M68K_MOVE_L_DN_DN	0x2000	// move.l Ds,Dd       (| Dd<<9 | Ds)
#define M68K_MOVE_W_IMM_DN	0x303c	// move.w #imm,Dn     (| Dn<<9)
#define M68K_MOVE_L_DN_ABS	0x23c0	// move.l Dn,(xxx).L  (| Dn)
#define M68K_MOVE_W_DN_ABS	0x33c0	// move.w Dn,(xxx).L  (| Dn)
#define M68K_MOVE_B_DN_ABS	0x13c0	// move.b Dn,(xxx).L  (| Dn)
#define M68K_MOVE_B_ABS_DN	0x1039	// move.b (xxx).L,Dn  (| Dn<<9)
#define M68K_EXTB_L			0x49c0	// extb.l Dn          (| Dn)
#define M68K_EXT_L			0x48c0	// ext.l Dn           (| Dn)
#define M68K_ANDI_L_DN		0x0280	// andi.l #imm,Dn     (| Dn)
#define M68K_ADDI_L_DN		0x0680	// addi.l #imm,Dn     (| Dn)
#define M68K_SUBI_L_DN		0x0480	// subi.l #imm,Dn     (| Dn)
#define M68K_ADDQ_L_DN		0x5080	// addq.l #1-8,Dn     (| (n&7)<<9 | Dn)
#define M68K_SUBQ_L_DN		0x5180	// subq.l #1-8,Dn     (| (n&7)<<9 | Dn)
#define M68K_ADD_L_ABS_DN	0xd0b9	// add.l (xxx).L,Dn   (| Dn<<9)
#define M68K_ADD_L_DN_DN	0xd080	// add.l Ds,Dd        (| Dd<<9 | Ds)
#define M68K_MOVEA_L_DN_A0	0x2040	// movea.l Dn,a0      (| Dn)
#define M68K_MOVE_L_A0_DN	0x2008	// move.l a0,Dn       (| Dn<<9)
#define M68K_LEA_A0X_A0		0x41f0	// lea d8(a0,Xn),a0   (then the brief extension word)
#define M68K_LSL_L_DN		0xe188	// lsl.l #1-8,Dn      (| (n&7)<<9 | Dn)
#define M68K_JSR_ABS		0x4eb9	// jsr (xxx).L
#define M68K_PUSH_DN		0x2f00	// move.l Dn,-(sp)    (| Dn)
#define M68K_PUSH_IMM		0x2f3c	// move.l #imm,-(sp)
#define M68K_PEA_ABS_W		0x4878	// pea (xxx).W: pushes the word sign-extended
#define M68K_PUSH_ABS		0x2f39	// move.l (xxx).L,-(sp)
#define M68K_ADDQ_L_SP		0x508f	// addq.l #1-8,sp     (| (n&7)<<9)
#define M68K_LEA_SPD_SP		0x4fef	// lea d16(sp),sp
#define M68K_TST_W_DN		0x4a40	// tst.w Dn           (| Dn)
#define M68K_ROR_W_8_DN		0xe058	// ror.w #8,Dn        (| Dn)
#define M68K_SWAP_DN		0x4840	// swap Dn            (| Dn)
#define M68K_TST_B_DN		0x4a00	// tst.b Dn           (| Dn)
#define M68K_BEQ_W			0x6700	// beq.w d16
#define M68K_BNE_W			0x6600	// bne.w d16


// the base of the segment the decoder last loaded or added (from Segs.phys),
// as it is when the block is written: the segment the next memory access
// goes through, nearly always, for gen_mem_fast()'s guess
static Bit32u m68k_seg_base_noted;
static INLINE void m68k_note_seg(void * data) {
	if ((Bit32u)((Bit8u*)data-(Bit8u*)&Segs.phys[0])<sizeof(Segs.phys)) m68k_seg_base_noted=*(Bit32u*)data;
}

// move a full register from reg_src to reg_dst
static void gen_mov_regs(HostReg reg_dst,HostReg reg_src) {
	cache_addw(M68K_MOVE_L_DN_DN|(reg_dst<<9)|reg_src);	// move.l Ds,Dd
}

// move a 32bit (dword==true) or 16bit (dword==false) value from memory into dest_reg
// 16bit moves may destroy the upper 16bit of the destination register
static void gen_mov_word_to_reg(HostReg dest_reg,void* data,bool dword) {
	m68k_note_seg(data);
	cache_addw((dword?M68K_MOVE_L_ABS_DN:M68K_MOVE_W_ABS_DN)|(dest_reg<<9));	// move.l/.w (data).L,Dn
	cache_addd((Bit32u)data);
}

// move a 16bit constant value into dest_reg
// the upper 16bit of the destination register may be destroyed
static void gen_mov_word_to_reg_imm(HostReg dest_reg,Bit16u imm) {
	if (imm<128) cache_addw(M68K_MOVEQ|(dest_reg<<9)|imm);	// moveq #imm,Dn
	else {
		cache_addw(M68K_MOVE_W_IMM_DN|(dest_reg<<9));		// move.w #imm,Dn
		cache_addw(imm);
	}
}

// move a 32bit constant value into dest_reg
static void gen_mov_dword_to_reg_imm(HostReg dest_reg,Bit32u imm) {
	if (((Bit32s)imm>=-128) && ((Bit32s)imm<=127)) {
		cache_addw(M68K_MOVEQ|(dest_reg<<9)|(imm&0xff));	// moveq #imm,Dn
	} else {
		cache_addw(M68K_MOVE_L_IMM_DN|(dest_reg<<9));		// move.l #imm,Dn
		cache_addd(imm);
	}
}

// move 32bit (dword==true) or 16bit (dword==false) of a register into memory
static void gen_mov_word_from_reg(HostReg src_reg,void* dest,bool dword) {
	cache_addw((dword?M68K_MOVE_L_DN_ABS:M68K_MOVE_W_DN_ABS)|src_reg);	// move.l/.w Dn,(dest).L
	cache_addd((Bit32u)dest);
}

// move an 8bit value from memory into dest_reg
// the upper 24bit of the destination register can be destroyed
// this function does not use FC_OP1/FC_OP2 as dest_reg as these
// registers might not be directly byte-accessible on some architectures
static void gen_mov_byte_to_reg_low(HostReg dest_reg,void* data) {
	cache_addw(M68K_MOVE_B_ABS_DN|(dest_reg<<9));	// move.b (data).L,Dn
	cache_addd((Bit32u)data);
}

// move an 8bit value from memory into dest_reg
// the upper 24bit of the destination register can be destroyed
// this function can use FC_OP1/FC_OP2 as dest_reg which are
// not directly byte-accessible on some architectures
static void gen_mov_byte_to_reg_low_canuseword(HostReg dest_reg,void* data) {
	// every data register is byte-accessible, and on a big-endian host a word
	// read would put the byte in the wrong half: a byte it is
	gen_mov_byte_to_reg_low(dest_reg,data);
}

// move an 8bit constant value into dest_reg
// the upper 24bit of the destination register can be destroyed
// this function does not use FC_OP1/FC_OP2 as dest_reg as these
// registers might not be directly byte-accessible on some architectures
static void gen_mov_byte_to_reg_low_imm(HostReg dest_reg,Bit8u imm) {
	cache_addw(M68K_MOVEQ|(dest_reg<<9)|imm);		// moveq #imm,Dn (its low byte imm)
}

// move an 8bit constant value into dest_reg
// the upper 24bit of the destination register can be destroyed
// this function can use FC_OP1/FC_OP2 as dest_reg which are
// not directly byte-accessible on some architectures
static void gen_mov_byte_to_reg_low_imm_canuseword(HostReg dest_reg,Bit8u imm) {
	gen_mov_byte_to_reg_low_imm(dest_reg,imm);
}

// move the lowest 8bit of a register into memory
static void gen_mov_byte_from_reg_low(HostReg src_reg,void* dest) {
	cache_addw(M68K_MOVE_B_DN_ABS|src_reg);		// move.b Dn,(dest).L
	cache_addd((Bit32u)dest);
}



// convert an 8bit word to a 32bit dword
// the register is zero-extended (sign==false) or sign-extended (sign==true)
static void gen_extend_byte(bool sign,HostReg reg) {
	if (sign) cache_addw(M68K_EXTB_L|reg);			// extb.l Dn
	else {
		cache_addw(M68K_ANDI_L_DN|reg);				// andi.l #$ff,Dn
		cache_addd(0xff);
	}
}

// convert a 16bit word to a 32bit dword
// the register is zero-extended (sign==false) or sign-extended (sign==true)
static void gen_extend_word(bool sign,HostReg reg) {
	if (sign) cache_addw(M68K_EXT_L|reg);			// ext.l Dn
	else {
		cache_addw(M68K_ANDI_L_DN|reg);				// andi.l #$ffff,Dn
		cache_addd(0xffff);
	}
}



// swap the bytes of a word (dword==false) or a long in a register, from the
// x86's order to the 68k's
static void gen_swap_bytes(HostReg reg,bool dword) {
	cache_addw(M68K_ROR_W_8_DN|reg);				// ror.w #8,Dn
	if (dword) {
		cache_addw(M68K_SWAP_DN|reg);				// swap Dn
		cache_addw(M68K_ROR_W_8_DN|reg);			// ror.w #8,Dn
	}
}

// move a 32bit (dword==true) or 16bit (dword==false) little-endian value
// from memory (the x86's own code) into dest_reg
// 16bit moves may destroy the upper 16bit of the destination register
static void gen_mov_le_word_to_reg(HostReg dest_reg,void* data,bool dword) {
	gen_mov_word_to_reg(dest_reg,data,dword);
	gen_swap_bytes(dest_reg,dword);
}

// add a 32bit little-endian value from memory (the x86's own code) to a
// full register, through the second scratch register
static void gen_add_le(HostReg reg,void* op) {
	gen_mov_le_word_to_reg((HostReg)M68K_SCRATCH_D,op,true);
	cache_addw(M68K_ADD_L_DN_DN|(reg<<9)|M68K_SCRATCH_D);	// add.l d7,Dn
}

// add a 32bit value from memory to a full register
static void gen_add(HostReg reg,void* op) {
	m68k_note_seg(op);
	cache_addw(M68K_ADD_L_ABS_DN|(reg<<9));		// add.l (op).L,Dn
	cache_addd((Bit32u)op);
}

// add a 32bit constant value to a full register
static void gen_add_imm(HostReg reg,Bit32u imm) {
	Bit32s simm=(Bit32s)imm;
	if (!imm) return;
	if (simm>=1 && simm<=8) cache_addw(M68K_ADDQ_L_DN|((simm&7)<<9)|reg);			// addq.l #imm,Dn
	else if (simm>=-8 && simm<=-1) cache_addw(M68K_SUBQ_L_DN|(((-simm)&7)<<9)|reg);	// subq.l #-imm,Dn
	else {
		cache_addw(M68K_ADDI_L_DN|reg);				// addi.l #imm,Dn
		cache_addd(imm);
	}
}

// and a 32bit constant value with a full register
static void gen_and_imm(HostReg reg,Bit32u imm) {
	if (imm==0xffffffff) return;
	cache_addw(M68K_ANDI_L_DN|reg);					// andi.l #imm,Dn
	cache_addd(imm);
}



// move a 32bit constant value into memory
static void gen_mov_direct_dword(void* dest,Bit32u imm) {
	cache_addw(M68K_MOVE_L_IMM_ABS);	// move.l #imm,(dest).L
	cache_addd(imm);
	cache_addd((Bit32u)dest);
}

// move an address into memory
static void INLINE gen_mov_direct_ptr(void* dest,DRC_PTR_SIZE_IM imm) {
	gen_mov_direct_dword(dest,(Bit32u)imm);
}


// add (sub==false) or subtract (sub==true) a constant to/from a 32bit
// (dword==true) or 16bit (dword==false) value in memory: addq/subq for
// 1 to 8, addi/subi otherwise. The host's flags are not used, so 0 writes
// nothing. For 16bit, dest is the address of the 16bit value itself.
static void gen_addsub_direct(void* dest,Bit32u imm,bool dword,bool sub) {
	Bit16u size=dword?M68K_SIZE_L:M68K_SIZE_W;
	if (!dword) imm&=0xffff;
	if (!imm) return;
	if (imm<=8) {
		cache_addw((sub?M68K_SUBQ:M68K_ADDQ)|((imm&7)<<9)|(size<<6)|M68K_ABS_L);	// addq/subq #imm,(dest).L
	} else {
		cache_addw((sub?M68K_SUBI:M68K_ADDI)|(size<<6)|M68K_ABS_L);			// addi/subi #imm,(dest).L
		if (dword) cache_addd(imm);
		else cache_addw((Bit16u)imm);
	}
	cache_addd((Bit32u)dest);
}

// add an 8bit constant value to a memory value
static void gen_add_direct_byte(void* dest,Bit8s imm) {
	gen_addsub_direct(dest,(Bit32u)(Bit32s)imm,true,false);
}

// add a 32bit (dword==true) or 16bit (dword==false) constant value to a memory value
static void gen_add_direct_word(void* dest,Bit32u imm,bool dword) {
	gen_addsub_direct(dest,imm,dword,false);
}

// subtract an 8bit constant value from a memory value
static void gen_sub_direct_byte(void* dest,Bit8s imm) {
	gen_addsub_direct(dest,(Bit32u)(Bit32s)imm,true,true);
}

// subtract a 32bit (dword==true) or 16bit (dword==false) constant value from a memory value
static void gen_sub_direct_word(void* dest,Bit32u imm,bool dword) {
	gen_addsub_direct(dest,imm,dword,true);
}



// effective address calculation, destination is dest_reg
// scale_reg is scaled by scale (scale_reg*(2^scale)) and
// added to dest_reg, then the immediate value is added
static INLINE void gen_lea(HostReg dest_reg,HostReg scale_reg,Bitu scale,Bits imm) {
	if (!scale) {
		cache_addw(M68K_ADD_L_DN_DN|(dest_reg<<9)|scale_reg);	// add.l Ds,Dd
		gen_add_imm(dest_reg,(Bit32u)imm);
		return;
	}
	bool small=(imm>=-128) && (imm<=127);
	cache_addw(M68K_MOVEA_L_DN_A0|dest_reg);		// movea.l Dd,a0
	cache_addw(M68K_LEA_A0X_A0);					// lea d8(a0,Ds.l*2^scale),a0
	cache_addw((scale_reg<<12)|0x0800|(scale<<9)|(small?(imm&0xff):0));
	cache_addw(M68K_MOVE_L_A0_DN|(dest_reg<<9));	// move.l a0,Dd
	if (!small) gen_add_imm(dest_reg,(Bit32u)imm);
}

// effective address calculation, destination is dest_reg
// dest_reg is scaled by scale (dest_reg*(2^scale)),
// then the immediate value is added
static INLINE void gen_lea(HostReg dest_reg,Bitu scale,Bits imm) {
	if (scale) cache_addw(M68K_LSL_L_DN|((scale&7)<<9)|dest_reg);	// lsl.l #scale,Dn
	gen_add_imm(dest_reg,(Bit32u)imm);
}



// generate a call to a parameterless function
// (a fastcall helper: its two parameters the decoder left in FC_OP1 and
// FC_OP2, pushed here, and popped after)
static void INLINE gen_call_function_raw(void * func) {
	cache_addw(M68K_PUSH_DN|FC_OP2);				// move.l FC_OP2,-(sp)
	cache_addw(M68K_PUSH_DN|FC_OP1);				// move.l FC_OP1,-(sp)
	cache_addw(M68K_JSR_ABS);						// jsr (func).L
	cache_addd((Bit32u)func);
	cache_addw(M68K_ADDQ_L_SP);						// addq.l #8,sp
}

// pop a call's parameters
static void gen_pop_params(Bitu bytes) {
	if (!bytes) return;
	if (bytes<=8) cache_addw(M68K_ADDQ_L_SP|((bytes&7)<<9));	// addq.l #bytes,sp
	else {
		cache_addw(M68K_LEA_SPD_SP);				// lea bytes(sp),sp
		cache_addw((Bit16u)bytes);
	}
}

// generate a call to a function with paramcount parameters
// note: the parameters are loaded in the architecture specific way
// using the gen_load_param_ functions below
// (fastcall: the first two parameters are in FC_OP1 and FC_OP2, the rest
// pushed already, so those two are pushed here)
static Bit32u INLINE gen_call_function_setup(void * func,Bitu paramcount,bool fastcall=false) {
	Bit32u proc_addr=(Bit32u)cache.pos;
	if (fastcall) {
		cache_addw(M68K_PUSH_DN|FC_OP2);			// move.l FC_OP2,-(sp)
		cache_addw(M68K_PUSH_DN|FC_OP1);			// move.l FC_OP1,-(sp)
	}
	cache_addw(M68K_JSR_ABS);						// jsr (func).L
	cache_addd((Bit32u)func);
	gen_pop_params(paramcount*4);
	return proc_addr;
}


// the INCs and DECs written inline in the block being written (their start,
// length and op), for gen_fill_function_ptr(): emptied as each block starts
// (gen_flags_block_start()); one past the last is left to its helper
static struct {
	Bit8u * pos;
	Bit16u len;
	Bit16u op;
} m68k_incdec[64];
static Bitu m68k_incdec_num;

static void gen_flags_block_start(void) {
	m68k_incdec_num=0;
}

#ifdef DRC_FLAGS_INVALIDATION
// called once the flags an instruction sets are known to be overwritten
// before anything reads them: its call to the flags helper, at pos, becomes
// a call to the helper's _simple variant (fct_ptr), or, for the commonest
// ops, the op itself, inline. pos is where the call's code starts: a raw
// call (and a fastcall's setup) pushes FC_OP2 and FC_OP1 before its jsr
static void gen_fill_function_ptr(Bit8u * pos,void* fct_ptr,Bitu flags_type) {
	Bit16u * code=(Bit16u*)pos;
	// an INC or DEC inline (gen_incdec_inline()): what's needed is its
	// result, so its start becomes the op, and a bra.s over the rest
	for (Bitu i=0; i<m68k_incdec_num; i++) {
		if (m68k_incdec[i].pos!=pos) continue;
		code[0]=0x2001;								// move.l d1,d0
		code[1]=m68k_incdec[i].op;					// addq.l/subq.l #1,d0
		code[2]=0x6000|(Bit16u)(m68k_incdec[i].len-6);	// bra.s to its end
		return;
	}
	// an op whose flags were worked out inline (gen_flags_op_inline()):
	// what's needed is its result, and its four stores are branched over
	if (code[0]==0x2001 && (code[2]&0xcff8)==0x03c0) {
		code[2]=0x6000|(M68K_FLAGS_STORES-2);		// bra.s over the stores
		return;
	}
	Bitu jsr=(code[0]==M68K_JSR_ABS) ? 0 : 2;
	if (GCC_UNLIKELY(code[jsr]!=M68K_JSR_ABS)) E_Exit("DynrecCore: no call to fill in");
#ifdef DRC_FLAGS_INVALIDATION_DCODE
	// a raw call, 12 bytes: move.l d2,-(sp); move.l d1,-(sp); jsr (func).L;
	// addq.l #8,sp. Its operands are in FC_OP1 (d1) and FC_OP2 (d2), its
	// result goes to FC_RETOP (d0), and it may change d0, d1, a0 and a1
	if (jsr==2 && code[5]==M68K_ADDQ_L_SP) {
		Bit16u op=0;
		switch (flags_type) {
			case t_ADDb: case t_ADDw: case t_ADDd: op=0xd082; break;	// add.l d2,d0
			case t_ORb:  case t_ORw:  case t_ORd:  op=0x8082; break;	// or.l d2,d0
			case t_ANDb: case t_ANDw: case t_ANDd: op=0xc082; break;	// and.l d2,d0
			case t_SUBb: case t_SUBw: case t_SUBd: op=0x9082; break;	// sub.l d2,d0
			case t_XORb: case t_XORw: case t_XORd: op=0xb580; break;	// eor.l d2,d0
			case t_INCb: case t_INCw: case t_INCd: op=0x5280; break;	// addq.l #1,d0
			case t_DECb: case t_DECw: case t_DECd: op=0x5380; break;	// subq.l #1,d0
			case t_NEGb: case t_NEGw: case t_NEGd: op=0x4480; break;	// neg.l d0
			case t_CMPb: case t_CMPw: case t_CMPd:
			case t_TESTb: case t_TESTw: case t_TESTd: op=1; break;		// nothing
		}
		if (op) {
			// the byte and word ops' results are their low byte or word,
			// which is all that is stored. What's left of the 12 bytes is
			// filled with movea's, which change nothing that is used and,
			// unlike nop, don't stop the 68060's pipelines
			Bitu w=0;
			if (op!=1) {
				code[w++]=0x2001;					// move.l d1,d0
				code[w++]=op;
			}
			while (6-w>=3) {
				code[w++]=0x207c;					// movea.l #0,a0
				code[w++]=0;
				code[w++]=0;
			}
			while (w<6) code[w++]=0x2048;			// movea.l a0,a0
			return;
		}
	}
#endif
	*(Bit32u*)(code+jsr+1)=(Bit32u)fct_ptr;			// fill function pointer
}
#endif


// The commonest ops' flags worked out inline, stage 7 (operators.h's
// DYN_FLAGS_OP): ADD, SUB, CMP, AND, OR, XOR and TEST of every size compute
// their result into FC_RETOP and store the lazy flags as their helpers do
// (lf_var1, lf_var2, lf_res and lflags.type), with no call
// a type's size (0 byte, 1 word, 2 dword) and its kind: 0 ADD, 1 SUB and
// CMP, 2 AND, OR, XOR and TEST (CF and OF clear), 3 INC and DEC; -1 other
static int m68k_flags_kind(Bitu type,Bitu & size) {
	switch (type) {
		case t_ADDb: size=0; return 0;   case t_ADDw: size=1; return 0;   case t_ADDd: size=2; return 0;
		case t_SUBb: case t_CMPb: size=0; return 1;
		case t_SUBw: case t_CMPw: size=1; return 1;
		case t_SUBd: case t_CMPd: size=2; return 1;
		case t_ANDb: case t_ORb: case t_XORb: case t_TESTb: size=0; return 2;
		case t_ANDw: case t_ORw: case t_XORw: case t_TESTw: size=1; return 2;
		case t_ANDd: case t_ORd: case t_XORd: case t_TESTd: size=2; return 2;
		case t_INCb: case t_DECb: size=0; return 3;
		case t_INCw: case t_DECw: size=1; return 3;
		case t_INCd: case t_DECd: size=2; return 3;
	}
	return -1;
}

static void * m68k_lf_addr(int var,Bitu size) {	// 0 var1, 1 var2, 2 res
	switch (var*3+size) {
		case 0: return &lf_var1b; case 1: return &lf_var1w; case 2: return &lf_var1d;
		case 3: return &lf_var2b; case 4: return &lf_var2w; case 5: return &lf_var2d;
		case 6: return &lf_resb;  case 7: return &lf_resw;  default: return &lf_resd;
	}
}

// FC_RETOP = FC_OP1 op FC_OP2, and the lazy flags stored:
//   move.l d1,d0; <op>.l d2,d0; move.<s> d1,(lf_var1).L;
//   move.<s> d2,(lf_var2).L; move.<s> d0,(lf_res).L; move.l #type,(lflags.type).L
// The op on all 32 bits: a byte or word op's result is its low byte or word
static void gen_flags_op_inline(Bitu type) {
	static const Bit16u store[3]={0x13c0,0x33c0,0x23c0};	// move.<s> Dn,(xxx).L
	Bitu size; Bit16u op;
	switch (type) {
		case t_ADDb: case t_ADDw: case t_ADDd: op=0xd082; break;	// add.l d2,d0
		case t_SUBb: case t_SUBw: case t_SUBd:
		case t_CMPb: case t_CMPw: case t_CMPd: op=0x9082; break;	// sub.l d2,d0
		case t_ANDb: case t_ANDw: case t_ANDd:
		case t_TESTb: case t_TESTw: case t_TESTd: op=0xc082; break;	// and.l d2,d0
		case t_ORb: case t_ORw: case t_ORd: op=0x8082; break;		// or.l d2,d0
		default: op=0xb580; break;									// eor.l d2,d0
	}
	m68k_flags_kind(type,size);
	cache_addw(0x2001);										// move.l d1,d0
	cache_addw(op);
	cache_addw(store[size]|FC_OP1);
	cache_addd((Bit32u)m68k_lf_addr(0,size));
	cache_addw(store[size]|FC_OP2);
	cache_addd((Bit32u)m68k_lf_addr(1,size));
	cache_addw(store[size]|FC_RETOP);
	cache_addd((Bit32u)m68k_lf_addr(2,size));
	cache_addw(0x23fc);										// move.l #type,(xxx).L
	cache_addd((Bit32u)type);
	cache_addd((Bit32u)&lflags.type);
}

// a condition (btype, decoder_basic.h's BranchTypes) on the lazy flags an
// instruction just left, their type known (type) as the decoder writes the
// next one: FC_RETOP nonzero if it holds, from the lazy flags with a 68k
// compare and Scc, where the call would switch on the type at run time.
// The 68k's ADD and CMP set C, V, Z and N as x86's ADD and SUB do, and TST
// as AND, OR, XOR and TEST do (C and V clear); INC and DEC keep CF, so only
// ZF and SF are taken from their result. Parity always takes the call
static bool gen_branchflag_inline(Bitu btype,Bitu type) {
	//                            O  NO B  NB Z  NZ BE NBE S  NS  P   NP  L  NL  LE NLE
	static const Bit8s cc[16]={ 9, 8, 5, 4, 7, 6, 3, 2, 11,10, -1, -1, 13,12, 15,14};
	Bitu size;
	int kind=m68k_flags_kind(type,size);
	if (kind<0 || btype>=16 || cc[btype]<0) return false;
	if (kind==3 && btype!=4 && btype!=5 && btype!=8 && btype!=9) return false;
	cache_addw(0x7000);										// moveq #0,d0
	if (kind<2) {
		static const Bit16u load[3]={0x1239,0x3239,0x2239};	// move.<s> (xxx).L,d1
		static const Bit16u add[3]={0xd239,0xd279,0xd2b9};	// add.<s> (xxx).L,d1
		static const Bit16u cmp[3]={0xb239,0xb279,0xb2b9};	// cmp.<s> (xxx).L,d1
		cache_addw(load[size]);
		cache_addd((Bit32u)m68k_lf_addr(0,size));
		cache_addw(kind==0 ? add[size] : cmp[size]);
		cache_addd((Bit32u)m68k_lf_addr(1,size));
	} else {
		static const Bit16u tst[3]={0x4a39,0x4a79,0x4ab9};	// tst.<s> (xxx).L
		cache_addw(tst[size]);
		cache_addd((Bit32u)m68k_lf_addr(2,size));
	}
	cache_addw(0x50c0|(cc[btype]<<8)|FC_RETOP);				// s<cc> d0
	return true;
}

// INC or DEC (type) of FC_OP1 into FC_RETOP inline, the lazy flags' type
// before it known as the block is written (prev, t_UNKNOWN if not). Their
// helpers' LoadCF makes the CF the op before them left real in reg_flags,
// since INC and DEC keep it; here it is done by the type known:
//   INC or DEC before: nothing, CF is real already
//   ADD:  CF = lf_res < lf_var1, SUB and CMP: CF = lf_var1 < lf_var2
//     move.<s> (a).L,d0; cmp.<s> (b).L,d0; scs d0; neg.b d0;
//     andi.b #$fe,(flags+3).L; or.b d0,(flags+3).L
//   AND, OR, XOR and TEST: CF clear, andi.b #$fe,(flags+3).L
//   anything else: a call to load_cf (LoadCF), FC_OP1 kept on the stack
// then the op and its lazy flags:
//   move.l d1,d0; addq.l/subq.l #1,d0; move.<s> d1,(lf_var1).L;
//   move.<s> d0,(lf_res).L; move.l #type,(lflags.type).L
// Whose flags are overwritten unread, its first three words become the op
// and a bra.s to its end (gen_fill_function_ptr()). false if the block has
// as many as the table holds: the caller calls the helper then
static bool gen_incdec_inline(Bitu type,Bitu prev,void * load_cf) {
	if (m68k_incdec_num>=sizeof(m68k_incdec)/sizeof(m68k_incdec[0])) return false;
	static const Bit16u store[3]={0x13c0,0x33c0,0x23c0};	// move.<s> Dn,(xxx).L
	Bitu size,psize;
	m68k_flags_kind(type,size);
	Bit16u op=(type==t_INCb || type==t_INCw || type==t_INCd) ? 0x5280 : 0x5380;
	Bit8u * start=cache.pos;
	Bit32u cf_byte=(Bit32u)&reg_flags+3;		// FLAG_CF is bit 0, big-endian
	int pkind=m68k_flags_kind(prev,psize);
	if (pkind==3) {
		// INC or DEC before: CF is real
	} else if (pkind==0 || pkind==1) {
		static const Bit16u load[3]={0x1039,0x3039,0x2039};	// move.<s> (xxx).L,d0
		static const Bit16u cmp[3]={0xb039,0xb079,0xb0b9};	// cmp.<s> (xxx).L,d0
		// ADD: res, then var1 (C if var1>res); SUB: var1, then var2
		cache_addw(load[psize]);
		cache_addd((Bit32u)m68k_lf_addr(pkind==0 ? 2 : 0,psize));
		cache_addw(cmp[psize]);
		cache_addd((Bit32u)m68k_lf_addr(pkind==0 ? 0 : 1,psize));
		cache_addw(0x55c0);						// scs d0
		cache_addw(0x4400);						// neg.b d0
		cache_addw(0x0239);						// andi.b #$fe,(xxx).L
		cache_addw(0x00fe);
		cache_addd(cf_byte);
		cache_addw(0x8139);						// or.b d0,(xxx).L
		cache_addd(cf_byte);
	} else if (pkind==2) {
		cache_addw(0x0239);						// andi.b #$fe,(xxx).L
		cache_addw(0x00fe);
		cache_addd(cf_byte);
	} else {
		cache_addw(M68K_PUSH_DN|FC_OP1);		// move.l d1,-(sp)
		cache_addw(M68K_JSR_ABS);				// jsr (load_cf).L
		cache_addd((Bit32u)load_cf);
		cache_addw(0x221f);						// move.l (sp)+,d1
	}
	cache_addw(0x2001);							// move.l d1,d0
	cache_addw(op);
	cache_addw(store[size]|FC_OP1);
	cache_addd((Bit32u)m68k_lf_addr(0,size));
	cache_addw(store[size]|FC_RETOP);
	cache_addd((Bit32u)m68k_lf_addr(2,size));
	cache_addw(0x23fc);							// move.l #type,(xxx).L
	cache_addd((Bit32u)type);
	cache_addd((Bit32u)&lflags.type);
	m68k_incdec[m68k_incdec_num].pos=start;
	m68k_incdec[m68k_incdec_num].len=(Bit16u)(cache.pos-start);
	m68k_incdec[m68k_incdec_num].op=op;
	m68k_incdec_num++;
	return true;
}

// load an immediate value as param'th function parameter
static void INLINE gen_load_param_imm(Bitu imm,Bitu param) {
	Bit32s simm=(Bit32s)imm;
	if (simm>=-32768 && simm<=32767) {
		cache_addw(M68K_PEA_ABS_W);					// pea (imm).W
		cache_addw((Bit16u)imm);
	} else {
		cache_addw(M68K_PUSH_IMM);					// move.l #imm,-(sp)
		cache_addd((Bit32u)imm);
	}
}

// load an address as param'th function parameter
static void INLINE gen_load_param_addr(Bitu addr,Bitu param) {
	gen_load_param_imm(addr,param);
}

// load a host-register as param'th function parameter
static void INLINE gen_load_param_reg(Bitu reg,Bitu param) {
	cache_addw(M68K_PUSH_DN|(reg&7));				// move.l Dn,-(sp)
}

// load a value from memory as param'th function parameter
static void INLINE gen_load_param_mem(Bitu mem,Bitu param) {
	cache_addw(M68K_PUSH_ABS);						// move.l (mem).L,-(sp)
	cache_addd((Bit32u)mem);
}



// jump to an address pointed at by ptr, offset is in imm
// (a0 is free: the block's code keeps nothing in it)
static void gen_jmp_ptr(void * ptr,Bits imm=0) {
	cache_addw(M68K_MOVEA_L_ABS_A0);		// movea.l (ptr).L,a0
	cache_addd((Bit32u)ptr);
	if (!imm) {
		cache_addw(M68K_MOVEA_L_A0I_A0);	// movea.l (a0),a0
	} else {
		if ((imm<-32768) || (imm>32767)) E_Exit("DynrecCore (68k): gen_jmp_ptr offset %d",(int)imm);
		cache_addw(M68K_MOVEA_L_A0D_A0);	// movea.l imm(a0),a0
		cache_addw((Bit16u)imm);
	}
	cache_addw(M68K_JMP_A0I);				// jmp (a0)
}


// the short branches are Bcc.W too, a 16-bit displacement filled in later:
// a Bcc.B's displacement of 0 (a branch to the next instruction) would read
// as a word's to follow, and a block is far smaller than 32 KB

// a Bcc.W after the test, its displacement to be filled in: where it is
static Bit32u gen_branch_w(Bit16u bcc) {
	cache_addw(bcc);
	cache_addw(0);
	return ((Bit32u)cache.pos-2);
}

// conditional jump if register is zero (32bit, or the lowest 16bit)
// the destination is set by gen_fill_branch() later
static Bit32u gen_create_branch_on_zero(HostReg reg,bool dword) {
	cache_addw((dword?M68K_TST_L_DN:M68K_TST_W_DN)|reg);	// tst.l/.w Dn
	return gen_branch_w(M68K_BEQ_W);						// beq.w
}

// a register made 0 if it is 0 and 1 if not (SETcc's condition, which the
// condition functions return as any nonzero value), with no branch, as the
// 68060 likes: tst.l Dn, sne Dn (0 or $FF), neg.b Dn (0 or 1). Only the low
// byte is meaningful, which is all SETcc writes.
#define DRC_HAS_GEN_BOOL
static void gen_bool(HostReg reg) {
	cache_addw(M68K_TST_L_DN|reg);		// tst.l Dn
	cache_addw(0x56c0|reg);				// sne Dn
	cache_addw(0x4400|reg);				// neg.b Dn
}

// conditional jump if register is nonzero (32bit, or the lowest 16bit)
// the destination is set by gen_fill_branch() later
static Bit32u gen_create_branch_on_nonzero(HostReg reg,bool dword) {
	cache_addw((dword?M68K_TST_L_DN:M68K_TST_W_DN)|reg);	// tst.l/.w Dn
	return gen_branch_w(M68K_BNE_W);						// bne.w
}

static void gen_fill_branch_long(Bit32u data);

// calculate relative offset and fill it into the location pointed to by data
static void gen_fill_branch(DRC_PTR_SIZE_IM data) {
	gen_fill_branch_long(data);
}

// conditional jump if register is nonzero
// for isdword==true the 32bit of the register are tested
// for isdword==false the lowest 8bit of the register are tested
static Bit32u gen_create_branch_long_nonzero(HostReg reg,bool isdword) {
	cache_addw((isdword?M68K_TST_L_DN:M68K_TST_B_DN)|reg);	// tst.l/.b Dn
	return gen_branch_w(M68K_BNE_W);						// bne.w
}

// compare 32bit-register against zero and jump if value less/equal than zero
// (forward, to the block's end: the 68060 and Emu68 guess a forward branch
// not taken, which is the common case here)
static Bit32u gen_create_branch_long_leqzero(HostReg reg) {
	cache_addw(M68K_TST_L_DN|reg);	// tst.l Dn
	cache_addw(M68K_BLE_W);			// ble.w
	cache_addw(0);					// (filled by gen_fill_branch_long)
	return ((Bit32u)cache.pos-2);
}

// calculate long relative offset and fill it into the location pointed to by data
// (a Bcc.W's displacement is from the extension word, which is where data points;
// a block is far smaller than 32 KB)
static void gen_fill_branch_long(Bit32u data) {
	Bits len=(Bits)((Bit32u)cache.pos-data);
	if ((len<-32768) || (len>32767)) E_Exit("DynrecCore (68k): long branch of %d bytes",(int)len);
	*(Bit16u*)data=(Bit16u)len;
}


// A memory access's fast path inline (stage 7), before the call to the
// mem_*_checked_drc() helper the decoder writes after it (dyn_read_byte()
// and the rest, decoder_basic.h): where the page has a host address in the
// TLB (paging.tlb.read[], .write[]: what added to the linear address gives
// the host's, 0 where the page wants its handler), the x86's memory is read
// or written here, its bytes swapped (it is little-endian), and the call
// jumped over. Anything else takes the call, as before: a page with no host
// address (code pages, whose writes their handler checks for self-modifying
// code, the VGA's, a page not yet mapped, one paging protects) and a word or
// dword across a page's end. size 1, 2 or 4; reg_addr the linear address,
// kept; reg_val the value written, kept, or the register read into. a0 and
// d7 are the backend's scratch, so nothing the decoder keeps is changed:
//   move.l Da,d7; lsr.l #8,d7; movea.l (tlb).L,a0; lsr.l #4,d7
//   move.l (a0,d7.l*4),d7; beq.w slow; movea.l d7,a0
//   [word, dword] move.l Da,d7; andi.w #$fff,d7; cmpi.w #$1000-size,d7; bhi.w slow
//   read:  move.<s> (a0,Da.l),Dv; [ror.w #8,Dv; [swap Dv; ror.w #8,Dv]]
//   write: [move.<s> Dv,d7; ror.w #8,d7; [swap d7; ror.w #8,d7]]; move.<s> Dv/d7,(a0,Da.l)
//   bra.w done
//   slow: (the call the decoder writes)
//   done:
// The page first, so a page with no host address (the VGA's, the commonest
// that takes the call) costs least. Both branches to the call go forward, which a 68060 and Emu68 guess not
// taken, the common case. Returns where done's displacement goes
// (gen_fill_branch(), once the call is written), or 0 if no fast path was
// written: an access through a segment whose base is in the VGA's graphics
// window (A000-AFFF) as the block is written (m68k_seg_base_noted) takes
// the call alone, the page having no host address in mode 13h, EGA's and
// the planar modes (vga_memory.cpp's handlers: only the CGA modes and some
// text modes at B800, and SVGA's LFB mapped, have one). A guess, by the
// segment as it is now: the call is right whatever the page
#define DRC_HAS_INLINE_MEM
static DRC_PTR_SIZE_IM gen_mem_fast(HostReg reg_addr,HostReg reg_val,Bitu size,bool write) {
	if (m68k_seg_base_noted>=0xa0000 && m68k_seg_base_noted<0xb0000) return 0;
	static const Bit16u move[5]={0,0x1000,0x3000,0,0x2000};		// move.b/.w/.l
	const Bitu sd=M68K_SCRATCH_D;
	cache_addw(0x2e00|reg_addr);					// move.l Da,d7
	cache_addw(0xe08f);								// lsr.l #8,d7
	cache_addw(M68K_MOVEA_L_ABS_A0);				// movea.l (tlb).L,a0
	cache_addd((Bit32u)(write ? &paging.tlb.write : &paging.tlb.read));
	cache_addw(0xe88f);								// lsr.l #4,d7
	cache_addw(0x2e30);								// move.l (a0,d7.l*4),d7
	cache_addw(0x7c00);
	Bit32u nohost=gen_branch_w(M68K_BEQ_W);			// beq.w slow
	cache_addw(0x2047);								// movea.l d7,a0
	Bit32u cross=0;
	if (size>1) {
		cache_addw(0x2e00|reg_addr);				// move.l Da,d7
		cache_addw(0x0247);							// andi.w #$fff,d7
		cache_addw(0x0fff);
		cache_addw(0x0c47);							// cmpi.w #$1000-size,d7
		cache_addw((Bit16u)(0x1000-size));
		cross=gen_branch_w(0x6200);					// bhi.w slow
	}
	Bit16u index=(Bit16u)((reg_addr<<12)|0x0800);	// (a0,Da.l)
	if (!write) {
		cache_addw(move[size]|(reg_val<<9)|0x30);	// move.<s> (a0,Da.l),Dv
		cache_addw(index);
		if (size>1) gen_swap_bytes(reg_val,size==4);
	} else if (size==1) {
		cache_addw(0x1180|reg_val);					// move.b Dv,(a0,Da.l)
		cache_addw(index);
	} else {
		cache_addw(move[size]|(sd<<9)|reg_val);		// move.<s> Dv,d7
		gen_swap_bytes((HostReg)sd,size==4);
		cache_addw(move[size]|0x0180|sd);			// move.<s> d7,(a0,Da.l)
		cache_addw(index);
	}
	cache_addw(0x6000);								// bra.w done
	cache_addw(0);
	DRC_PTR_SIZE_IM done=(DRC_PTR_SIZE_IM)cache.pos-2;
	if (cross) gen_fill_branch_long(cross);			// slow:
	gen_fill_branch_long(nohost);
	return done;
}


// the way into translated code: runcode(block start), called from C;
// keeps the callee-saved registers the translated code changes
// (dyn_run_code() adds the rts)
static void gen_run_code(void) {
	cache_addw(M68K_MOVEM_L_PREDEC);		// movem.l d2-d5/d7,-(sp)
	cache_addw(M68K_SAVED_REGS_PREDEC);
	cache_addw(M68K_MOVEA_L_SPD_A0);		// movea.l 4+20(sp),a0  (the block)
	cache_addw(4+M68K_SAVED_REGS_BYTES);
	cache_addw(M68K_JSR_A0I);				// jsr (a0)
	cache_addw(M68K_MOVEM_L_POSTINC);		// movem.l (sp)+,d2-d5/d7
	cache_addw(M68K_SAVED_REGS_POSTINC);
}

// return from a function
static void gen_return_function(void) {
	cache_addw(M68K_RTS);					// rts
}


// a block (or the fixed code cache_init() writes) has been written:
// push it out of the data cache to memory, and throw away what the
// instruction cache held of that memory. A 68060's data cache is copyback,
// and Emu68 learns this way that what it translated there is stale.
static void cache_block_closing(Bit8u* block_start,Bitu block_size) {
#if defined(__AMIGA__) && !defined(HARNESS)
	CacheClearE(block_start,block_size,CACRF_ClearI|CACRF_ClearD);
#elif defined(HARNESS)
	// corebench's harness: a flush, as Emu68 takes it (whole), for its check
	// of stale code
	*(volatile Bit32u *)0x00F00004=(Bit32u)block_start;
#endif
}

static void cache_block_before_close(void) { }
