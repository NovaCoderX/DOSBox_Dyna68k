/*
 *  Copyright (C) 2002-2010  The DOSBox Team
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

/* $Id: core_dynrec.cpp,v 1.15 2009-08-02 16:52:33 c2woody Exp $ */

#include "dosbox.h"

#if (C_DYNREC)

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>

#if defined (WIN32)
#include <windows.h>
#include <winbase.h>
#endif

#if (C_HAVE_MPROTECT)
#include <sys/mman.h>

#include <limits.h>
#ifndef PAGESIZE
#define PAGESIZE 4096
#endif
#endif /* C_HAVE_MPROTECT */

#include "callback.h"
#include "regs.h"
#include "mem.h"
#include "cpu.h"
#include "debug.h"
#include "paging.h"
#include "inout.h"
#include "lazyflags.h"
#include "pic.h"
#include "timelog.h"

#define CACHE_MAXSIZE	(4096*2)
// the code cache's size: dosbox.conf's dynrec_cache (in MB, 8 by default),
// set before the cache is first started (CPU_Core_Dynrec_Cache_SetSize())
static Bitu cache_total=1024*1024*8;
#define CACHE_TOTAL		cache_total
#define CACHE_PAGES		(512)
// the block records: one for every 128 bytes of the code cache, where the
// 68k backend's blocks average 180 bytes and up (corebench's speed programs),
// 300 to 2,000 in straight-line code (64 bytes each, a record: 4 MB of them
// for 8 MB of cache, where stock had 128 K, 8 MB). Short of records, a block
// keeps the rest of the cache after it rather than split it off (cache.h)
#define CACHE_BLOCKS	(cache_total/128)
#define CACHE_ALIGN		(16)
#define DYN_HASH_SHIFT	(4)
#define DYN_PAGE_HASH	(4096>>DYN_HASH_SHIFT)
#define DYN_LINKS		(16)


//#define DYN_LOG 1 //Turn Logging on.


#if C_FPU
#define CPU_FPU 1                                               //Enable FPU escape instructions
#endif


// the emulated x86 registers
#define DRC_REG_EAX 0
#define DRC_REG_ECX 1
#define DRC_REG_EDX 2
#define DRC_REG_EBX 3
#define DRC_REG_ESP 4
#define DRC_REG_EBP 5
#define DRC_REG_ESI 6
#define DRC_REG_EDI 7

// the emulated x86 segment registers
#define DRC_SEG_ES 0
#define DRC_SEG_CS 1
#define DRC_SEG_SS 2
#define DRC_SEG_DS 3
#define DRC_SEG_FS 4
#define DRC_SEG_GS 5


// access to a general register
#define DRCD_REG_VAL(reg) (&cpu_regs.regs[reg].dword)
// access to a segment register
#define DRCD_SEG_VAL(seg) (&Segs.val[seg])
// access to the physical value of a segment register/selector
#define DRCD_SEG_PHYS(seg) (&Segs.phys[seg])

// access to an 8bit general register
#define DRCD_REG_BYTE(reg,idx) (&cpu_regs.regs[reg].byte[idx?BH_INDEX:BL_INDEX])
// access to  16/32bit general registers
#define DRCD_REG_WORD(reg,dwrd) ((dwrd)?((void*)(&cpu_regs.regs[reg].dword[DW_INDEX])):((void*)(&cpu_regs.regs[reg].word[W_INDEX])))
// access to eip (dwrd) or ip: on a big-endian host ip is not at eip's address
#define DRCD_EIP(dwrd) ((dwrd)?((void*)(&reg_eip)):((void*)(&reg_ip)))


enum BlockReturn {
	BR_Normal=0,
	BR_Cycles,
	BR_Link1,BR_Link2,
	BR_Opcode,
#if (C_DEBUG)
	BR_OpcodeFull,
#endif
	BR_Iret,
	BR_CallBack,
	BR_SMCBlock
};

#if (C_DYNREC_FALLBACK_COUNT)
// the instructions left to the normal core, counted by what each was: its
// opcode (0x100+op for 0F op), or one of these (C_DYNREC_FALLBACK_COUNT)
#define DYN_FALLBACK_SMC	0x200	// an instruction its program rewrites a lot
#define DYN_FALLBACK_SELF	0x201	// a block that wrote into itself
#define DYN_FALLBACK_KEYS	0x202
static Bit32u dyn_fallback_key;			// stored by the block as it ends
static Bit32u dyn_fallbacks[DYN_FALLBACK_KEYS];
#endif

// how the code cache is used, for the log as DOSBox quits (and corebench's
// driver): to choose its sizes (CACHE_TOTAL, CACHE_BLOCKS, CACHE_PAGES) by
// what games use, and to see how often blocks are flushed
struct DynCacheStats {
	Bit32u blocks;			// blocks translated (and each flushed once, as it was closed)
	Bit32u code;			// bytes of host code they took
	Bit32u x86;				// bytes of x86 code they translated
	Bit32u wraps;			// times the cache was full and started again from its start
	Bit32u overwritten;		// blocks thrown out to make room, still in use
	Bit32u pages;			// the most code pages in use at once (of CACHE_PAGES)
	Bit32u pages_freed;		// code pages let go for want of a free one
	Bit32u records_low;		// the fewest block records ever free (of CACHE_BLOCKS)
	Bit32u unsplit;			// blocks closed whole, no record free for the rest
	Bit32u unflushed;		// blocks not flushed as they were closed, in fresh memory (amiga_cpu=pistorm)
	Bit32u resets;			// times the full cache was emptied and flushed whole (amiga_cpu=pistorm)
	// writes into code pages, through their handlers (cache.h)
	Bit32u cp_writes;		// all of them
	Bit32u cp_same;			// the value already there: nothing to do
	Bit32u cp_code;			// into bytes of translated code
	Bit32u cp_blocks;		// blocks thrown away by them
	Bit32u cp_current;		// of those, the block running (it stops at once)
	Bit32u cp_released;		// code pages let go, no blocks left and enough writes beside
};
DynCacheStats dyn_cache_stats;

// the machine it runs on (dosbox.conf's amiga_cpu): on a real 68060 every
// block is flushed as it is closed (cache_block_closing()), its data cache
// pushed out and its instruction cache's lines of it thrown away. On a
// PiStorm Emu68 throws away all it has translated at any instruction cache
// flush, whatever the range, and has no data cache to push: so a block in
// cache memory no block has used since the cache was last flushed whole,
// which Emu68 can't have translated, is not flushed (cache_block_flush(),
// cache.h); one in memory used before is
#ifdef DYNREC_PISTORM
static bool dyn_flush_every_block=false;	// a test build (corebench's DYNREC_FLAGS)
#else
static bool dyn_flush_every_block=true;
#endif
static Bitu dyn_cache_ticks;			// PIC_Ticks as the cache started
// On a PiStorm, the cache full: once it starts again from its start, every
// block would be written into memory used before, and each one's flush would
// make Emu68 throw away all it has translated. So the cache is emptied instead,
// all of it, and flushed whole once (dyn_cache_reset()), all fresh again: set
// as the cache wraps (cache_closeblock(), cache.h), done at the run loop's top,
// where no block is being written or run
static bool dyn_cache_reset_due;

// identificator to signal self-modification of the currently executed block
#define SMC_CURRENT_BLOCK	0xffff


static void IllegalOptionDynrec(const char* msg) {
	E_Exit("DynrecCore: illegal option in %s",msg);
}

static struct {
	BlockReturn (*runcode)(Bit8u*);		// points to code that can start a block
	Bitu callback;				// the occurred callback
	Bitu readdata;				// spare space used when reading from memory
	Bit32u protected_regs[8];	// space to save/restore register values
} core_dynrec;


#include "core_dynrec/cache.h"

#define X86			0x01
#define X86_64		0x02
#define MIPSEL		0x03
#define ARMV4LE		0x04
#define POWERPC		0x04
#define M68K		0x05

#if C_TARGETCPU == X86_64
#include "core_dynrec/risc_x64.h"
#elif C_TARGETCPU == X86
#include "core_dynrec/risc_x86.h"
#elif C_TARGETCPU == MIPSEL
#include "core_dynrec/risc_mipsel32.h"
#elif C_TARGETCPU == ARMV4LE
#include "core_dynrec/risc_armv4le.h"
#elif C_TARGETCPU == POWERPC
#include "core_dynrec/risc_ppc.h"
#elif C_TARGETCPU == M68K
#include "core_dynrec/risc_m68k.h"
#endif

#include "core_dynrec/decoder.h"

CacheBlockDynRec * LinkBlocks(BlockReturn ret) {
	CacheBlockDynRec * block=NULL;
	// the last instruction was a control flow modifying instruction
	Bitu temp_ip=SegPhys(cs)+reg_eip;
	CodePageHandlerDynRec * temp_handler=(CodePageHandlerDynRec *)get_tlb_readhandler(temp_ip);
	if (temp_handler->flags & PFLAG_HASCODE) {
		// see if the target is an already translated block
		block=temp_handler->FindCacheBlock(temp_ip & 4095);
		if (!block) return NULL;

		// found it, link the current block to 
		cache.block.running->LinkTo(ret==BR_Link2,block);
		return block;
	}
	return NULL;
}

// every code page let go, its blocks cleared and its page handler put back,
// and the blocks written from the cache's start again; on a PiStorm one flush
// (a whole one on Emu68) makes all of it fresh
static void dyn_cache_reset(void) {
	dyn_cache_reset_due=false;
	// the TLB cleared once, not once a page
	while (cache.used_pages) cache.used_pages->ClearRelease(false);
	PAGING_ClearTLB();
	cache.block.active=cache.block.first;
	if (!dyn_flush_every_block) {
		cache_block_closing(cache_code_link_blocks,CACHE_TOTAL+PAGESIZE_TEMP);
		cache_fresh=cache_code;
	}
}

/*
	The core tries to find the block that should be executed next.
	If such a block is found, it is run, otherwise the instruction
	stream starting at ip_point is translated (see decoder.h) and
	makes up a new code block that will be run.
	When control is returned to CPU_Core_Dynrec_Run (which might
	be right after the block is run, or somewhen long after that
	due to the direct cacheblock linking) the returncode decides
	the next action. This might be continuing the translation and
	execution process, or returning from the core etc.
*/

Bits CPU_Core_Dynrec_Run(void) {
	for (;;) {
		// on a PiStorm, the cache full: emptied, before any page is looked up
		if (GCC_UNLIKELY(dyn_cache_reset_due)) {
			TIMELOG_SCOPE(TL_TRANSLATE);
			dyn_cache_stats.resets++;
			dyn_cache_reset();
		}
		// Determine the linear address of CS:EIP
		PhysPt ip_point=SegPhys(cs)+reg_eip;
		#if C_HEAVY_DEBUG
			if (DEBUG_HeavyIsBreakpoint()) return debugCallback;
		#endif

		CodePageHandlerDynRec * chandler=0;
		// see if the current page is present and contains code
		if (GCC_UNLIKELY(MakeCodePage(ip_point,chandler))) {
			// page not present, throw the exception
			CPU_Exception(cpu.exception.which,cpu.exception.error);
			continue;
		}

		// page doesn't contain code or is special
		if (GCC_UNLIKELY(!chandler)) { TIMELOG_SCOPE(TL_FALLBACK); return CPU_Core_Normal_Run(); }

		// find correct Dynamic Block to run
		CacheBlockDynRec * block=chandler->FindCacheBlock(ip_point&4095);
		if (!block) {
			// no block found, thus translate the instruction stream
			// unless the instruction is known to be modified
			if (!chandler->invalidation_map || (chandler->invalidation_map[ip_point&4095]<4)) {
				// translate up to 32 instructions
				TIMELOG_SCOPE(TL_TRANSLATE);
				block=CreateCacheBlock(chandler,ip_point,32);
			} else {
				// let the normal core handle this instruction to avoid zero-sized blocks
				Bitu old_cycles=CPU_Cycles;
				CPU_Cycles=1;
				Bits nc_retcode;
				{ TIMELOG_SCOPE(TL_FALLBACK); nc_retcode=CPU_Core_Normal_Run(); }
				if (!nc_retcode) {
					CPU_Cycles=old_cycles-1;
					continue;
				}
				CPU_CycleLeft+=old_cycles;
				return nc_retcode; 
			}
		}

run_block:
		cache.block.running=0;
		// now we're ready to run the dynamic code block
//		BlockReturn ret=((BlockReturn (*)(void))(block->cache.start))();
		BlockReturn ret=core_dynrec.runcode(block->cache.start);

		switch (ret) {
		case BR_Iret:
#if C_HEAVY_DEBUG
			if (DEBUG_HeavyIsBreakpoint()) return debugCallback;
#endif
			if (!GETFLAG(TF)) {
				if (GETFLAG(IF) && PIC_IRQCheck) return CBRET_NONE;
				break;
			}
			// trapflag is set, switch to the trap-aware decoder
			cpudecoder=CPU_Core_Dynrec_Trap_Run;
			return CBRET_NONE;

		case BR_Normal:
			// the block was exited due to a non-predictable control flow
			// modifying instruction (like ret) or some nontrivial cpu state
			// changing instruction (for example switch to/from pmode),
			// or the maximal number of instructions to translate was reached
#if C_HEAVY_DEBUG
			if (DEBUG_HeavyIsBreakpoint()) return debugCallback;
#endif
			break;

		case BR_Cycles:
			// cycles went negative, return from the core to handle
			// external events, schedule the pic...
#if C_HEAVY_DEBUG			
			if (DEBUG_HeavyIsBreakpoint()) return debugCallback;
#endif
			return CBRET_NONE;

		case BR_CallBack:
			// the callback code is executed in dosbox.conf, return the callback number
			FillFlags();
			return core_dynrec.callback;

		case BR_SMCBlock:
//			LOG_MSG("selfmodification of running block at %x:%x",SegValue(cs),reg_eip);
			cpu.exception.which=0;
#if (C_DYNREC_FALLBACK_COUNT)
			dyn_fallback_key=DYN_FALLBACK_SELF;
#endif
			// fallthrough, let the normal core handle the block-modifying instruction
		case BR_Opcode:
			// some instruction has been encountered that could not be translated
			// (thus it is not part of the code block), the normal core will
			// handle this instruction
#if (C_DYNREC_FALLBACK_COUNT)
			if (dyn_fallback_key<DYN_FALLBACK_KEYS) dyn_fallbacks[dyn_fallback_key]++;
#endif
			CPU_CycleLeft+=CPU_Cycles;
			CPU_Cycles=1;
			{ TIMELOG_SCOPE(TL_FALLBACK); return CPU_Core_Normal_Run(); }

#if (C_DEBUG)
		case BR_OpcodeFull:
			CPU_CycleLeft+=CPU_Cycles;
			CPU_Cycles=1;
			return CPU_Core_Full_Run();
#endif

		case BR_Link1:
		case BR_Link2:
			block=LinkBlocks(ret);
			if (block) goto run_block;
			break;

		default:
			E_Exit("Invalid return code %d", ret);
		}
	}
	return CBRET_NONE;
}

Bits CPU_Core_Dynrec_Trap_Run(void) {
	Bits oldCycles = CPU_Cycles;
	CPU_Cycles = 1;
	cpu.trap_skip = false;

	// let the normal core execute the next (only one!) instruction
	Bits ret=CPU_Core_Normal_Run();

	// trap to int1 unless the last instruction deferred this
	// (allows hardware interrupts to be served without interaction)
	if (!cpu.trap_skip) CPU_HW_Interrupt(1);

	CPU_Cycles = oldCycles-1;
	// continue (either the trapflag was clear anyways, or the int1 cleared it)
	cpudecoder = &CPU_Core_Dynrec_Run;

	return ret;
}

void CPU_Core_Dynrec_Init(void) {
}

// the code cache's size in MB (dosbox.conf's dynrec_cache), before it is
// first started: no change after that
void CPU_Core_Dynrec_Cache_SetSize(Bitu mb) {
	if (cache_initialized) return;
	if (mb<1) mb=1;
	if (mb>64) mb=64;
	cache_total=mb*1024*1024;
}

// a real 68060 (true) or a PiStorm (false): dosbox.conf's amiga_cpu, before
// the cache is first started (corebench's driver runs both)
void CPU_Core_Dynrec_Cache_SetFlush(bool every_block) {
	dyn_flush_every_block=every_block;
}

void CPU_Core_Dynrec_Cache_Init(bool enable_cache) {
	bool first=enable_cache && !cache_initialized;
	// Initialize code cache and dynamic blocks
	cache_init(enable_cache);
	if (first) {
		// say what this build translates, so a log tells one stage from another
		dyn_allowed_setup();
		Bitu one=0,two=0;
		for (Bitu i=0;i<0x100;i++) { one+=dyn_allowed[i]; two+=dyn_allowed[0x100+i]; }
		dyn_cache_ticks=PIC_Ticks;
		LOG_MSG("DynrecCore: started, %d KB of code cache; it translates %d of the 256 one-byte opcodes and %d of the 0F ones, the rest run on the normal core",
			(int)(CACHE_TOTAL/1024),(int)one,(int)two);
		LOG_MSG(dyn_flush_every_block ? "DynrecCore: for a real 68060 (amiga_cpu=68060): every block flushed as it is closed"
			: "DynrecCore: for a PiStorm (amiga_cpu=pistorm): a block flushed only in cache memory used before");
	}
}

#if (C_DYNREC_FALLBACK_COUNT)
// what an opcode left to the normal core is, for the log
static const char * dyn_fallback_name(Bitu key) {
	static const struct { Bit16u key; const char * name; } names[]={
		{0x27,"DAA"},{0x2f,"DAS"},{0x37,"AAA"},{0x3f,"AAS"},{0x62,"BOUND"},{0x63,"ARPL"},
		{0x6c,"INSB"},{0x6d,"INSW/D"},{0x6e,"OUTSB"},{0x6f,"OUTSW/D"},
		{0xa6,"CMPSB"},{0xa7,"CMPSW/D"},{0xae,"SCASB"},{0xaf,"SCASW/D"},
		{0xcc,"INT 3"},{0xce,"INTO"},{0xd4,"AAM"},{0xd5,"AAD"},{0xd6,"SALC"},{0xd7,"XLAT"},
		{0xd8,"FPU"},{0xd9,"FPU"},{0xda,"FPU"},{0xdb,"FPU"},{0xdc,"FPU"},{0xdd,"FPU"},{0xde,"FPU"},{0xdf,"FPU"},
		{0xf1,"ICEBP"},{0xf4,"HLT"},
		{0x100,"SLDT/STR/LLDT/LTR/VERR/VERW"},{0x101,"SGDT/SIDT/LGDT/LIDT/SMSW/LMSW/INVLPG"},
		{0x102,"LAR"},{0x103,"LSL"},{0x106,"CLTS"},{0x108,"INVD"},{0x109,"WBINVD"},
		{0x120,"MOV r,CR"},{0x121,"MOV r,DR"},{0x122,"MOV CR,r"},{0x123,"MOV DR,r"},
		{0x124,"MOV r,TR"},{0x126,"MOV TR,r"},{0x131,"RDTSC"},{0x1a2,"CPUID"},
		{0x1a3,"BT"},{0x1ab,"BTS"},{0x1b3,"BTR"},{0x1bb,"BTC"},{0x1ba,"BT/BTS/BTR/BTC imm"},
		{0x1bc,"BSF"},{0x1bd,"BSR"},{0x1b0,"CMPXCHG"},{0x1b1,"CMPXCHG"},{0x1c0,"XADD"},{0x1c1,"XADD"},
		{0x1c8,"BSWAP"},{0x1c9,"BSWAP"},{0x1ca,"BSWAP"},{0x1cb,"BSWAP"},
		{0x1cc,"BSWAP"},{0x1cd,"BSWAP"},{0x1ce,"BSWAP"},{0x1cf,"BSWAP"},
		{DYN_FALLBACK_SMC,"an instruction its program rewrites often"},
		{DYN_FALLBACK_SELF,"a block that wrote into itself"},
	};
	for (Bitu i=0;i<sizeof(names)/sizeof(names[0]);i++) if (names[i].key==key) return names[i].name;
	if (key<0x200 && dyn_allowed[key]) return "translated, but not in this form";
	return "not translated";
}

// the commonest instructions the normal core ran for the recompiling core
static void dyn_fallbacks_log(void) {
	double total=0;
	for (Bitu i=0;i<DYN_FALLBACK_KEYS;i++) total+=dyn_fallbacks[i];
	if (total==0) return;
	LOG_MSG("DynrecCore: %.0f instructions left to the normal core; the commonest:",total);
	for (Bitu n=0;n<20;n++) {
		Bitu best=0;
		for (Bitu i=1;i<DYN_FALLBACK_KEYS;i++) if (dyn_fallbacks[i]>dyn_fallbacks[best]) best=i;
		if (dyn_fallbacks[best]==0) break;
		// the opcode by hand, not sprintf(): corebench's harness build links
		// no printf
		static const char hex[]="0123456789ABCDEF";
		char op[8],*p=op;
		if (best>=0x200) { *p++='-';*p++='-'; }
		else {
			if (best>=0x100) { *p++='0';*p++='F';*p++=' '; }
			*p++=hex[(best>>4)&0xf];*p++=hex[best&0xf];
		}
		*p=0;
		LOG_MSG("  %-6s %10lu  %5.1f%%  %s",op,(unsigned long)dyn_fallbacks[best],
			100.0*dyn_fallbacks[best]/total,dyn_fallback_name(best));
		dyn_fallbacks[best]=0;
	}
	for (Bitu i=0;i<DYN_FALLBACK_KEYS;i++) dyn_fallbacks[i]=0;
}
#endif

// how the code cache was used, as DOSBox quits (dyn_cache_stats)
static void dyn_cache_log(void) {
	const DynCacheStats & st=dyn_cache_stats;
	if (!st.blocks) return;
	double secs=(PIC_Ticks-dyn_cache_ticks)/1000.0;
	LOG_MSG("DynrecCore: code cache of %d KB: %lu blocks translated (%.1f a second of emulated time, over %.0f s), %lu of them flushed as they were closed",
		(int)(CACHE_TOTAL/1024),(unsigned long)st.blocks,secs>0 ? st.blocks/secs : 0.0,secs,(unsigned long)(st.blocks-st.unflushed));
	LOG_MSG("  %lu KB of host code for %lu KB of x86 code (%.1f bytes an x86 byte, %lu a block)",
		(unsigned long)(st.code/1024),(unsigned long)(st.x86/1024),st.x86 ? (double)st.code/st.x86 : 0.0,
		(unsigned long)(st.code/st.blocks));
	LOG_MSG("  the cache full and started again from its start %lu times, %lu blocks still in use thrown out to make room",
		(unsigned long)st.wraps,(unsigned long)st.overwritten);
	if (!dyn_flush_every_block)
		LOG_MSG("  emptied whole and flushed once when full (amiga_cpu=pistorm): %lu times",(unsigned long)st.resets);
	LOG_MSG("  code pages: %lu in use at most of %d, %lu let go for want of a free one",
		(unsigned long)st.pages,(int)CACHE_PAGES,(unsigned long)st.pages_freed);
	LOG_MSG("  writes into code pages: %lu (%.0f a second), %lu of them the value already there, %lu beside the code (the page's data), %lu into translated code",
		(unsigned long)st.cp_writes,secs>0 ? st.cp_writes/secs : 0.0,(unsigned long)st.cp_same,
		(unsigned long)(st.cp_writes-st.cp_same-st.cp_code),(unsigned long)st.cp_code);
	LOG_MSG("    %lu blocks thrown away by them (%.0f a second), %lu of them the block running; %lu code pages let go, their blocks gone",
		(unsigned long)st.cp_blocks,secs>0 ? st.cp_blocks/secs : 0.0,(unsigned long)st.cp_current,(unsigned long)st.cp_released);
	LOG_MSG("  block records: %lu of %lu free at the fewest, %lu blocks kept whole for want of one",
		(unsigned long)st.records_low,(unsigned long)CACHE_BLOCKS,(unsigned long)st.unsplit);
}

void CPU_Core_Dynrec_Cache_Close(void) {
#if (C_DYNREC_FALLBACK_COUNT)
	dyn_fallbacks_log();
#endif
	dyn_cache_log();
	cache_close();
}

// every code page let go, its blocks cleared and its page handler put back:
// for a host (a test driver) that rewrites memory behind the page handlers
void CPU_Core_Dynrec_Cache_Reset(void) {
	if (!cache_initialized) return;
	dyn_cache_reset();
}

#endif
