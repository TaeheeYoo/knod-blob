// SPDX-License-Identifier: GPL-2.0-or-later
//
// Short names for the register assignment the kernel publishes.  Everything
// numeric comes from the uapi header so the two cannot drift; only spelling
// and the RDNA ISA shims live here.
//
// Names are register numbers rather than operands so they work in range
// syntax: v[KEY] for one, v[KEY:KEY+1] for a pair.

#ifndef COMMON_INC
#define COMMON_INC

#include <linux/knod_blob.h>

// What the engine leaves a program.
#define PARAM		KNOD_BLOB_PRO_PARAM_SREG
#define PKT_OFF		KNOD_BLOB_PRO_OFF_VREG
#define CTX		KNOD_BLOB_PRO_CTX_VREG
#define IDX		KNOD_BLOB_PRO_IDX_VREG
#define DATA		KNOD_BLOB_PRO_DATA_VREG
#define DATA_END	KNOD_BLOB_PRO_DATA_END_VREG
#define PAGE_BASE	KNOD_BLOB_PRO_PAGE_BASE_VREG
#define PAGE_IDX	KNOD_BLOB_PRO_PAGE_IDX_VREG

// BPF registers: r0 carries the verdict, r1 the context, r10 the frame
// pointer.
#define BPF_R0		KNOD_BLOB_BPF_VREG(0)
#define BPF_R1		KNOD_BLOB_BPF_VREG(1)
#define BPF_R10		KNOD_BLOB_BPF_VREG(10)

#define XDP_DROP	1
#define XDP_PASS	2

// The JIT's own scalars.
#define DONE_MASK	KNOD_BLOB_DONE_MASK_SREG
#define INITIAL_EXEC	KNOD_BLOB_INITIAL_EXEC_SREG

#define V_ADD_CI_U32	v_add_co_ci_u32

// GFX10 requires the _nc spelling; GFX11 uses the plain spelling.
#if KNOD_ISA == 10
# define V_SUB_U32	v_sub_nc_u32
#else
# define V_SUB_U32	v_sub_u32
#endif

// The bytes tools/sgpr_wait.py puts between the address s_getpc_b64 returns
// and the add after it.
#if KNOD_ISA >= 12
# define GETPC_TAIL	4
#else
# define GETPC_TAIL	0
#endif

// What every kernel reads where gfx10 and gfx11 put it: the kernarg pointer
// at s[8:9], behind the private segment buffer, dispatch and queue
// pointers, and the workgroup ids at s12 and s13.  gfx12's kernel
// descriptor has the kernarg pointer alone, at s[0:1], and gfx12 hands
// the workgroup ids in ttmp9 (x) and ttmp7's low half (y).
.macro	ENTRY_SGPRS
#if KNOD_ISA >= 12
	s_mov_b64 s[8:9], s[0:1]
	s_mov_b32 s12, ttmp9
	s_and_b32 s13, ttmp7, 0xffff
#endif
.endm

// gfx12 has no s_waitcnt: a counter each, loads, LDS and scalar memory, and
// no buffer_gl*_inv or one-instruction s_barrier.
.macro	WAIT_ALL
#if KNOD_ISA >= 12
	s_wait_loadcnt_dscnt 0
	s_wait_kmcnt 0
#else
	s_waitcnt vmcnt(0) lgkmcnt(0)
#endif
.endm

.macro	WAIT_LGKM
#if KNOD_ISA >= 12
	s_wait_dscnt 0
	s_wait_kmcnt 0
#else
	s_waitcnt lgkmcnt(0)
#endif
.endm

.macro	BARRIER
#if KNOD_ISA >= 12
	s_barrier_signal -1
	s_barrier_wait -1
#else
	s_barrier
#endif
.endm

// What the other waves of the workgroup stored, read past L0 and L1.
.macro	L0_L1_INV
#if KNOD_ISA >= 12
	global_inv scope:SCOPE_DEV
	s_wait_loadcnt 0
#else
	buffer_gl0_inv
	buffer_gl1_inv
#endif
.endm

#endif /* COMMON_INC */
