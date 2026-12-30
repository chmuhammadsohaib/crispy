/*
 * Emulation of ARM64 loads and stores the host can't complete
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#if defined(__aarch64__) && defined(__APPLE__)

#include "config.h"

#include <stdarg.h>
#include <string.h>
#include <signal.h>
#include <sys/ucontext.h>

#include "ntstatus.h"
#include "windef.h"
#include "winnt.h"
#include "winternl.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(seh);

/*
 * Two kinds of faults end up here, both only on arm64 macOS:
 *
 * - Loads from KUSER_SHARED_DATA at its Windows address, 0x7ffe0000, when the process can't map the low 4GB
 *   (no cross-architecture-support entitlement) and the shared data lives elsewhere. Wine's own code uses the
 *   real address; this is for other code (programs, DRM, translated x86 code computing the address).
 *
 * - Stores into a writable and executable page that is currently executable (see set_wx_page_access() in
 *   virtual.c) from code in the same host page: making the page writable stops the code from running, so
 *   flipping it can never complete such a store.
 *
 * - Stores into the writable pages of a host page whose write protection is kept exact (virtual.c,
 *   host_page_has_exact_wp), from anywhere: the host page is never made writable for them.
 *
 * The instruction is decoded from the signal context, performed on the memory the caller provides and
 * skipped. Anything not decoded here is left to the normal fault handling, which raises an access violation
 * for a store into an exact host page rather than making its write-protected pages writable.
 *
 * A store exclusive (STXR, STXP) can't be checked against the exclusive monitor from here: it is performed
 * as a compare-and-swap against the value its load exclusive read (see classify_stx and execute_stx). The
 * store fails (status 1) when memory changed meanwhile, and the program's loop tries again, as when the
 * monitor is lost; that is always allowed. What the load exclusive read is found three ways:
 *
 * - STX_CAS: the register it loaded is unchanged, or only added to, subtracted from or XORed with values that
 *   are known (the usual "ldxr w8; add w8, w8, #1; stxr w9, w8"), with no branch in between that could have
 *   skipped one: undone.
 * - STX_REPLAY: straight-line code changed it in place with operations that can't be undone (the
 *   "ldxr w8; orr w8, w8, w1; stxr w9, w8" of an atomic fetch_or whose result is unused): the operations are
 *   replayed on what memory holds now, and if that gives what the registers hold, it is what the load read.
 * - STX_OBSERVE: neither (a branch in between, other instructions, no load exclusive found): the store
 *   exclusive fails once and memory's value is noted; when the program's retry stores at the same place and
 *   memory still holds that value, which is what the retry's load exclusive read then, the store is a
 *   compare-and-swap against it.
 *
 * A compare-and-swap by value succeeds where a real monitor fails after memory changed and changed back
 * (A to B to A) between the load and the store: harmless for atomic counters, flags and C/C++ atomics, not
 * for code relying on the monitor alone (an ABA-prone lock-free stack popped with LDXR/STXR). STX_OBSERVE
 * also stores what the program computed from B if its retry's load fell inside such an A-B-A change: it is
 * the last resort.
 *
 * The undo and the replay follow the code before the store exclusive back to the nearest load exclusive; code
 * that branched into the middle from another one makes them assume a wrong value, the compare-and-swap would
 * fail every time and the program's loop spin forever. So the failures of a thread's store exclusive are
 * counted: after STX_STABLE_FAILURES in a row with memory holding the same value each time, that value is
 * what the load read (memory didn't change between them), and the store is a compare-and-swap against it;
 * after STX_MAX_FAILURES in a row (memory changing meanwhile), it is handled as STX_OBSERVE until it succeeds.
 */

#define KUSER_WINDOWS_ADDRESS 0x7ffe0000
#define KUSER_SIZE            0x1000

enum stx_mode
{
    STX_CAS,      /* compare-and-swap against expected[] */
    STX_REPLAY,   /* replay the instructions between the load exclusive (ldx) and the store on memory's value */
    STX_OBSERVE,  /* fail, then compare-and-swap against the value memory held at that failure */
};

/* consecutive failures of a thread's store exclusive with memory holding the same value each time, after
 * which that value is taken as what the load exclusive read */
#define STX_STABLE_FAILURES 4
/* consecutive failures of a thread's store exclusive after which it is handled as STX_OBSERVE */
#define STX_MAX_FAILURES 64

enum emu_type
{
    EMU_LOAD,   /* LDR, LDP, LDUR, LDAR, LDAPR, LDAPUR, LD1-LD4 (multiple and single structures) */
    EMU_STORE,  /* STR, STP, STUR, STLR, STLUR, ST1-ST4 (multiple and single structures) */
    EMU_STX,    /* STXR, STLXR, STXP, STLXP: compare-and-swap against the load exclusive's value */
    EMU_SWP,    /* SWP */
    EMU_LDOP,   /* LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX, LDUMIN (and their ST aliases) */
    EMU_CAS,    /* CAS */
    EMU_CASP,   /* CASP */
    EMU_ZVA,    /* DC ZVA */
};

struct emu_op
{
    enum emu_type type;
    unsigned int  size;       /* bytes per register */
    unsigned int  pair;       /* two registers (rt, rt2) */
    unsigned int  simd;       /* SIMD&FP registers */
    unsigned int  sext;       /* sign-extend the loaded value to 32 or 64 bits (0: zero-extend) */
    unsigned int  acquire;
    unsigned int  release;
    unsigned int  rt, rt2, rn, rs;
    unsigned int  ldop;       /* LSE operation */
    unsigned int  writeback;  /* write rn back */
    unsigned int  nregs;      /* SIMD multiple structures: registers (size is bytes per register) */
    unsigned int  selem;      /* SIMD multiple structures: elements per structure (1 for LD1/ST1) */
    unsigned int  esize;      /* SIMD multiple and single structures: bytes per element */
    unsigned int  single;     /* SIMD single structure (one lane): selem registers, lane index in lane */
    unsigned int  lane;
    unsigned int  size_field; /* bits 30-31 of the instruction */
    unsigned int  stx_mode;   /* EMU_STX: STX_CAS, STX_REPLAY, STX_OBSERVE */
    ULONG64       expected[2];/* EMU_STX with STX_CAS: what the load exclusive read (rt, rt2) */
    const ULONG  *ldx;        /* EMU_STX with STX_REPLAY: the load exclusive */
    unsigned int  ldx_rt, ldx_rt2; /* EMU_STX with STX_REPLAY: the registers it loaded */
    ULONG64       base;       /* rn when decoded */
    LONG64        offset;     /* added to base for the writeback */
    ULONG64       addr;       /* first byte accessed */
    ULONG64       len;        /* bytes accessed */
};

/* x0-x30, 31 is sp (as the base register; as a data register 31 is xzr, see get_xreg/set_xreg) */
static ULONG64 *gpr_ptr( ucontext_t *uc, unsigned int n )
{
    if (n < 29) return (ULONG64 *)&uc->uc_mcontext->__ss.__x[n];
    if (n == 29) return (ULONG64 *)&uc->uc_mcontext->__ss.__fp;
    if (n == 30) return (ULONG64 *)&uc->uc_mcontext->__ss.__lr;
    return (ULONG64 *)&uc->uc_mcontext->__ss.__sp;
}

static ULONG64 get_xreg( ucontext_t *uc, unsigned int n )
{
    return n == 31 ? 0 : *gpr_ptr( uc, n );
}

static void set_xreg( ucontext_t *uc, unsigned int n, ULONG64 val )
{
    if (n != 31) *gpr_ptr( uc, n ) = val;
}

static void *vreg_ptr( ucontext_t *uc, unsigned int n )
{
    return &uc->uc_mcontext->__ns.__v[n];
}

static inline LONG64 sign_extend( ULONG64 val, unsigned int bits )
{
    return (LONG64)(val << (64 - bits)) >> (64 - bits);
}

static inline unsigned int log2_size( unsigned int size )
{
    return size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : size == 8 ? 3 : 4;
}

/* size, opc and V of the single register load/store classes */
static BOOL decode_ldst_opc( struct emu_op *op, unsigned int size, unsigned int opc, unsigned int v )
{
    if (v)
    {
        if (opc & 2)
        {
            if (size) return FALSE;
            op->size = 16;
        }
        else op->size = 1 << size;
        op->simd = 1;
        op->type = (opc & 1) ? EMU_LOAD : EMU_STORE;
        return TRUE;
    }
    op->size = 1 << size;
    switch (opc)
    {
    case 0: op->type = EMU_STORE; return TRUE;
    case 1: op->type = EMU_LOAD; return TRUE;
    case 2:  /* LDRS* to X (size 3 is PRFM, which doesn't fault) */
        if (size == 3) return FALSE;
        op->type = EMU_LOAD;
        op->sext = 64;
        return TRUE;
    default:  /* LDRS* to W */
        if (size >= 2) return FALSE;
        op->type = EMU_LOAD;
        op->sext = 32;
        return TRUE;
    }
}

/***********************************************************************
 *           decode_insn
 *
 * Decode a load or store and compute the address it accesses from the registers.
 */
static BOOL decode_insn( ucontext_t *uc, ULONG insn, struct emu_op *op )
{
    unsigned int size = insn >> 30, opc = (insn >> 22) & 3, v = (insn >> 26) & 1;

    memset( op, 0, sizeof(*op) );
    op->size_field = size;
    op->rt = insn & 0x1f;
    op->rn = (insn >> 5) & 0x1f;
    op->base = *gpr_ptr( uc, op->rn );

    if ((insn & 0x3b000000) == 0x39000000)  /* load/store register (unsigned immediate) */
    {
        if (!decode_ldst_opc( op, size, opc, v )) return FALSE;
        op->addr = op->base + (((insn >> 10) & 0xfff) << log2_size( op->size ));
    }
    else if ((insn & 0x3b200000) == 0x38000000)  /* unscaled immediate, post-index, unprivileged, pre-index */
    {
        LONG64 imm = sign_extend( (insn >> 12) & 0x1ff, 9 );
        unsigned int mode = (insn >> 10) & 3;

        if (!decode_ldst_opc( op, size, opc, v )) return FALSE;
        if (mode == 2 && v) return FALSE;
        op->addr = op->base + (mode == 1 ? 0 : imm);
        if (mode & 1)
        {
            op->writeback = 1;
            op->offset = imm;
        }
    }
    else if ((insn & 0x3b200c00) == 0x38200800)  /* load/store register (register offset) */
    {
        unsigned int option = (insn >> 13) & 7, shift = (insn >> 12) & 1;
        ULONG64 offset = get_xreg( uc, (insn >> 16) & 0x1f );

        if (!(option & 2)) return FALSE;
        if (!decode_ldst_opc( op, size, opc, v )) return FALSE;
        if (option == 2) offset = (ULONG)offset;                   /* UXTW */
        else if (option == 6) offset = (LONG64)(LONG)offset;       /* SXTW */
        if (shift) offset <<= log2_size( op->size );
        op->addr = op->base + offset;
    }
    else if ((insn & 0x3a000000) == 0x28000000)  /* load/store pair */
    {
        unsigned int mode = (insn >> 23) & 3, load = (insn >> 22) & 1;
        LONG64 imm = sign_extend( (insn >> 15) & 0x7f, 7 );

        op->pair = 1;
        op->rt2 = (insn >> 10) & 0x1f;
        op->type = load ? EMU_LOAD : EMU_STORE;
        if (v)
        {
            if (size == 3) return FALSE;
            op->simd = 1;
            op->size = 4 << size;
        }
        else switch (size)
        {
        case 0: op->size = 4; break;
        case 1:  /* LDPSW (STGP isn't handled) */
            if (!load || !mode) return FALSE;
            op->size = 4;
            op->sext = 64;
            break;
        case 2: op->size = 8; break;
        default: return FALSE;
        }
        imm *= op->size;
        op->addr = op->base + (mode == 1 ? 0 : imm);
        if (mode & 1)
        {
            op->writeback = 1;
            op->offset = imm;
        }
    }
    else if ((insn & 0x3f000000) == 0x08000000)  /* load/store exclusive, load-acquire/store-release, CAS */
    {
        unsigned int o2 = (insn >> 23) & 1, load = (insn >> 22) & 1, o1 = (insn >> 21) & 1, o0 = (insn >> 15) & 1;

        op->rs = (insn >> 16) & 0x1f;
        op->rt2 = (insn >> 10) & 0x1f;
        op->addr = op->base;
        if (o2 && !o1)  /* LDAR, LDLAR, STLR, STLLR */
        {
            op->size = 1 << size;
            op->type = load ? EMU_LOAD : EMU_STORE;
            op->acquire = load;
            op->release = !load;
        }
        else if (!o2 && !o1)  /* STXR, STLXR (load exclusives aren't emulated) */
        {
            if (load) return FALSE;
            op->size = 1 << size;
            op->type = EMU_STX;
            op->release = o0;
        }
        else if (!o2 && (size & 2))  /* STXP, STLXP */
        {
            if (load) return FALSE;
            op->size = (size & 1) ? 8 : 4;
            op->pair = 1;
            op->type = EMU_STX;
            op->release = o0;
        }
        else if (op->rt2 == 31)  /* CAS (o2 = 1), CASP (o2 = 0, size 0x) */
        {
            if (o2)
            {
                op->size = 1 << size;
                op->type = EMU_CAS;
            }
            else
            {
                if ((op->rs & 1) || (op->rt & 1)) return FALSE;
                op->size = (size & 1) ? 8 : 4;
                op->pair = 1;
                op->type = EMU_CASP;
            }
            op->acquire = load;
            op->release = o0;
        }
        else return FALSE;
    }
    else if ((insn & 0x3b200c00) == 0x38200000)  /* atomic memory operations, LDAPR */
    {
        unsigned int o3 = (insn >> 15) & 1, aop = (insn >> 12) & 7;

        if (v) return FALSE;
        op->rs = (insn >> 16) & 0x1f;
        op->size = 1 << size;
        op->addr = op->base;
        op->acquire = (insn >> 23) & 1;
        op->release = (insn >> 22) & 1;
        if (o3 && aop == 4 && op->acquire && !op->release && op->rs == 31) op->type = EMU_LOAD;  /* LDAPR */
        else if (!o3)
        {
            op->type = EMU_LDOP;
            op->ldop = aop;
        }
        else if (!aop) op->type = EMU_SWP;
        else return FALSE;
    }
    else if ((insn & 0x3f200c00) == 0x19000000)  /* LDAPUR, LDAPURS, STLUR (LRCPC2) */
    {
        op->addr = op->base + sign_extend( (insn >> 12) & 0x1ff, 9 );
        if (!decode_ldst_opc( op, size, opc, 0 )) return FALSE;
        op->acquire = (op->type == EMU_LOAD);
        op->release = (op->type == EMU_STORE);
    }
    else if ((insn & 0x3f200c00) == 0x1d000800)  /* LDAPUR, STLUR, SIMD&FP (LRCPC3) */
    {
        op->addr = op->base + sign_extend( (insn >> 12) & 0x1ff, 9 );
        if (!decode_ldst_opc( op, size, opc, 1 )) return FALSE;
        op->acquire = (op->type == EMU_LOAD);
        op->release = (op->type == EMU_STORE);
    }
    else if ((insn & 0xbfbf0000) == 0x0c000000 || (insn & 0xbfa00000) == 0x0c800000)  /* LD1-4, ST1-4 (multiple) */
    {
        unsigned int rm = (insn >> 16) & 0x1f, q = (insn >> 30) & 1;

        switch ((insn >> 12) & 0xf)
        {
        case 0x0: op->nregs = 4; op->selem = 4; break;  /* LD4, ST4 */
        case 0x2: op->nregs = 4; op->selem = 1; break;  /* LD1, ST1, four registers */
        case 0x4: op->nregs = 3; op->selem = 3; break;  /* LD3, ST3 */
        case 0x6: op->nregs = 3; op->selem = 1; break;  /* LD1, ST1, three registers */
        case 0x7: op->nregs = 1; op->selem = 1; break;  /* LD1, ST1, one register */
        case 0x8: op->nregs = 2; op->selem = 2; break;  /* LD2, ST2 */
        case 0xa: op->nregs = 2; op->selem = 1; break;  /* LD1, ST1, two registers */
        default: return FALSE;
        }
        op->esize = 1 << ((insn >> 10) & 3);
        if (op->selem > 1 && op->esize == 8 && !q) return FALSE;  /* reserved */
        op->simd = 1;
        op->size = q ? 16 : 8;
        op->type = (insn & 0x00400000) ? EMU_LOAD : EMU_STORE;
        op->addr = op->base;
        op->len = op->size * op->nregs;
        if (insn & 0x00800000)  /* post-index */
        {
            op->writeback = 1;
            op->offset = (rm == 31) ? op->len : get_xreg( uc, rm );
        }
        return TRUE;
    }
    else if ((insn & 0xbf9f0000) == 0x0d000000 || (insn & 0xbf800000) == 0x0d800000)  /* LD1-4, ST1-4 (one lane) */
    {
        unsigned int rm = (insn >> 16) & 0x1f, q = (insn >> 30) & 1, s = (insn >> 12) & 1;
        unsigned int opcode = (insn >> 13) & 7, sz = (insn >> 10) & 3;

        op->selem = (((opcode & 1) << 1) | ((insn >> 21) & 1)) + 1;
        switch (opcode >> 1)
        {
        case 0: op->esize = 1; op->lane = (q << 3) | (s << 2) | sz; break;
        case 1:
            if (sz & 1) return FALSE;
            op->esize = 2; op->lane = (q << 2) | (s << 1) | (sz >> 1);
            break;
        case 2:
            if (!(sz & 1)) { op->esize = 4; op->lane = (q << 1) | s; }
            else if (sz == 1 && !s) { op->esize = 8; op->lane = q; }
            else return FALSE;
            break;
        default: return FALSE;  /* LD1R-LD4R (load and replicate) */
        }
        op->single = 1;
        op->simd = 1;
        op->type = (insn & 0x00400000) ? EMU_LOAD : EMU_STORE;
        op->addr = op->base;
        op->len = op->esize * op->selem;
        if (insn & 0x00800000)  /* post-index */
        {
            op->writeback = 1;
            op->offset = (rm == 31) ? op->len : get_xreg( uc, rm );
        }
        return TRUE;
    }
    else if ((insn & 0xffffffe0) == 0xd50b7420)  /* DC ZVA */
    {
        ULONG64 dczid;

        __asm__ __volatile__( "mrs %0, dczid_el0" : "=r" (dczid) );
        if (dczid & 0x10) return FALSE;  /* prohibited */
        op->type = EMU_ZVA;
        op->len = 4 << (dczid & 0xf);
        op->addr = get_xreg( uc, op->rt ) & ~(op->len - 1);
        return TRUE;
    }
    else return FALSE;

    op->len = op->size << op->pair;
    return TRUE;
}

static ULONG64 read_mem( const void *p, unsigned int size )
{
    ULONG64 val = 0;

    if (!((ULONG_PTR)p & (size - 1))) switch (size)
    {
    case 1: return __atomic_load_n( (const BYTE *)p, __ATOMIC_RELAXED );
    case 2: return __atomic_load_n( (const USHORT *)p, __ATOMIC_RELAXED );
    case 4: return __atomic_load_n( (const ULONG *)p, __ATOMIC_RELAXED );
    case 8: return __atomic_load_n( (const ULONG64 *)p, __ATOMIC_RELAXED );
    }
    memcpy( &val, p, size );
    return val;
}

static void write_mem( void *p, ULONG64 val, unsigned int size )
{
    if (!((ULONG_PTR)p & (size - 1))) switch (size)
    {
    case 1: __atomic_store_n( (BYTE *)p, val, __ATOMIC_RELAXED ); return;
    case 2: __atomic_store_n( (USHORT *)p, val, __ATOMIC_RELAXED ); return;
    case 4: __atomic_store_n( (ULONG *)p, val, __ATOMIC_RELAXED ); return;
    case 8: __atomic_store_n( (ULONG64 *)p, val, __ATOMIC_RELAXED ); return;
    }
    memcpy( p, &val, size );
}

/* expr runs with ptr pointing to an unsigned integer of the access size, type and stype its types */
#define ATOMIC_SWITCH(size, p, expr) \
    switch (size) \
    { \
    case 1: { BYTE *ptr = (void *)(p); typedef BYTE type; typedef signed char stype; expr; (void)sizeof(stype); break; } \
    case 2: { USHORT *ptr = (void *)(p); typedef USHORT type; typedef SHORT stype; expr; (void)sizeof(stype); break; } \
    case 4: { ULONG *ptr = (void *)(p); typedef ULONG type; typedef LONG stype; expr; (void)sizeof(stype); break; } \
    default: { ULONG64 *ptr = (void *)(p); typedef ULONG64 type; typedef LONG64 stype; expr; (void)sizeof(stype); break; } \
    }

/* LSE LD<op>: returns the old value */
static ULONG64 atomic_ldop( void *p, unsigned int size, unsigned int ldop, ULONG64 val )
{
    ULONG64 old = 0;

    ATOMIC_SWITCH( size, p,
        switch (ldop)
        {
        case 0: old = __atomic_fetch_add( ptr, (type)val, __ATOMIC_SEQ_CST ); break;
        case 1: old = __atomic_fetch_and( ptr, (type)~val, __ATOMIC_SEQ_CST ); break;
        case 2: old = __atomic_fetch_xor( ptr, (type)val, __ATOMIC_SEQ_CST ); break;
        case 3: old = __atomic_fetch_or( ptr, (type)val, __ATOMIC_SEQ_CST ); break;
        default:
        {
            type cur = __atomic_load_n( ptr, __ATOMIC_RELAXED );
            type new;
            do
            {
                switch (ldop)
                {
                case 4: new = ((stype)cur > (stype)val) ? cur : (type)val; break;  /* SMAX */
                case 5: new = ((stype)cur < (stype)val) ? cur : (type)val; break;  /* SMIN */
                case 6: new = (cur > (type)val) ? cur : (type)val; break;          /* UMAX */
                default: new = (cur < (type)val) ? cur : (type)val; break;         /* UMIN */
                }
            } while (!__atomic_compare_exchange_n( ptr, &cur, new, TRUE, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED ));
            old = cur;
        }
        } )
    return old;
}

/* LD1-LD4, ST1-ST4 (multiple structures) */
static void execute_multiple( ucontext_t *uc, const struct emu_op *op, char *mem )
{
    unsigned int r, e, elems = op->size / op->esize;

    if (op->type == EMU_LOAD)
        for (r = 0; r < op->nregs; r++) memset( vreg_ptr( uc, (op->rt + r) % 32 ), 0, 16 );
    for (e = 0; e < elems; e++)
    {
        for (r = 0; r < op->nregs; r++)
        {
            /* LD1/ST1: each register is consecutive in memory; LDn/STn: element e of each register in turn */
            char *v = (char *)vreg_ptr( uc, (op->rt + r) % 32 ) + e * op->esize;
            char *m = mem + (op->selem == 1 ? r * op->size + e * op->esize : (e * op->nregs + r) * op->esize);

            if (op->type == EMU_LOAD) memcpy( v, m, op->esize );
            else memcpy( m, v, op->esize );
        }
    }
}

/* LD1-LD4, ST1-ST4 (single structure): one lane of selem consecutive registers */
static void execute_single( ucontext_t *uc, const struct emu_op *op, char *mem )
{
    unsigned int r;

    for (r = 0; r < op->selem; r++)
    {
        char *v = (char *)vreg_ptr( uc, (op->rt + r) % 32 ) + op->lane * op->esize;
        if (op->type == EMU_LOAD) memcpy( v, mem + r * op->esize, op->esize );
        else memcpy( mem + r * op->esize, v, op->esize );
    }
}

/* the second operand of a shifted register data-processing instruction (ror only for logical ones) */
static ULONG64 replay_shifted( ULONG64 val, ULONG insn )
{
    unsigned int sf = insn >> 31, amount = (insn >> 10) & 0x3f, bits = sf ? 64 : 32;

    if (!sf) val = (ULONG)val;
    if (!amount) return val;
    switch ((insn >> 22) & 3)
    {
    case 0: val <<= amount; break;
    case 1: val >>= amount; break;
    case 2: val = sf ? (ULONG64)((LONG64)val >> amount) : (ULONG)((LONG)val >> amount); break;
    default: val = (val >> amount) | (val << (bits - amount)); break;
    }
    return sf ? val : (ULONG)val;
}

/* the immediate of a logical (immediate) instruction (DecodeBitMasks); FALSE if reserved */
static BOOL decode_bitmask( ULONG insn, ULONG64 *mask )
{
    unsigned int sf = insn >> 31, n = (insn >> 22) & 1, immr = (insn >> 16) & 0x3f, imms = (insn >> 10) & 0x3f;
    unsigned int bits = (n << 6) | (~imms & 0x3f), len, size, s, r;
    ULONG64 elem;

    if (!bits || (!sf && n)) return FALSE;
    len = 31 - __builtin_clz( bits );
    if (len < 1) return FALSE;
    size = 1 << len;
    s = imms & (size - 1);
    r = immr & (size - 1);
    if (s == size - 1) return FALSE;
    elem = (1ull << (s + 1)) - 1;
    if (r) elem = (elem >> r) | (elem << (size - r));
    if (size < 64) elem &= (1ull << size) - 1;
    for (; size < 64; size *= 2) elem |= elem << size;
    *mask = sf ? elem : (ULONG)elem;
    return TRUE;
}

/***********************************************************************
 *           replay_ldx
 *
 * Replay the instructions between a load exclusive and its store exclusive on what the load read (vals[]:
 * rt, rt2 of the load): they must all be straight-line integer operations that write only those registers
 * (ADD, SUB, AND, ORR, EOR, BIC, ORN, EON, MOVZ, MOVN, MOVK; no flags set), or hints and barriers. Other
 * registers they read are unchanged since. FALSE if one isn't.
 */
static BOOL replay_ldx( ucontext_t *uc, const struct emu_op *op, ULONG64 vals[2] )
{
    const ULONG *p, *pc = (const ULONG *)uc->uc_mcontext->__ss.__pc;

    for (p = op->ldx + 1; p < pc; p++)
    {
        ULONG insn = *p;
        unsigned int sf = insn >> 31, rd = insn & 0x1f, rn = (insn >> 5) & 0x1f, rm = (insn >> 16) & 0x1f, i;
        ULONG64 a, b, res, imm;

#define REPLAY_REG(n, sp) ((n) == op->ldx_rt ? vals[0] : op->pair && (n) == op->ldx_rt2 ? vals[1] : \
                           (n) == 31 ? ((sp) ? *gpr_ptr( uc, 31 ) : 0) : get_xreg( uc, n ))
        if ((insn & 0xfffff01f) == 0xd503201f) continue;  /* NOP, YIELD and other hints */
        if ((insn & 0xfffff09f) == 0xd503309f) continue;  /* DSB, DMB, ISB */
        if (rd == 31) return FALSE;
        if (rd == op->ldx_rt) i = 0;
        else if (op->pair && rd == op->ldx_rt2) i = 1;
        else return FALSE;

        if ((insn & 0x3f800000) == 0x11000000)  /* ADD, SUB (immediate), no flags */
        {
            imm = (ULONG64)((insn >> 10) & 0xfff) << ((insn & 0x00400000) ? 12 : 0);
            a = REPLAY_REG( rn, TRUE );
            res = (insn & 0x40000000) ? a - imm : a + imm;
        }
        else if ((insn & 0x3f200000) == 0x0b000000 && ((insn >> 22) & 3) != 3)  /* ADD, SUB (shifted), no flags */
        {
            a = REPLAY_REG( rn, FALSE );
            b = replay_shifted( REPLAY_REG( rm, FALSE ), insn );
            res = (insn & 0x40000000) ? a - b : a + b;
        }
        else if ((insn & 0x1f000000) == 0x0a000000 && ((insn >> 29) & 3) != 3)  /* AND, ORR, EOR, BIC, ORN, EON */
        {
            a = REPLAY_REG( rn, FALSE );
            b = replay_shifted( REPLAY_REG( rm, FALSE ), insn );
            if (insn & 0x00200000) b = ~b;
            switch ((insn >> 29) & 3)
            {
            case 0: res = a & b; break;
            case 1: res = a | b; break;
            default: res = a ^ b; break;
            }
        }
        else if ((insn & 0x1f800000) == 0x12000000 && ((insn >> 29) & 3) != 3)  /* AND, ORR, EOR (immediate) */
        {
            if (!decode_bitmask( insn, &imm )) return FALSE;
            a = REPLAY_REG( rn, FALSE );
            switch ((insn >> 29) & 3)
            {
            case 0: res = a & imm; break;
            case 1: res = a | imm; break;
            default: res = a ^ imm; break;
            }
        }
        else if ((insn & 0x1f800000) == 0x12800000 && ((insn >> 29) & 3) != 1)  /* MOVN, MOVZ, MOVK */
        {
            unsigned int shift = ((insn >> 21) & 3) * 16;
            if (!sf && shift >= 32) return FALSE;
            imm = (ULONG64)((insn >> 5) & 0xffff) << shift;
            switch ((insn >> 29) & 3)
            {
            case 0: res = ~imm; break;
            case 2: res = imm; break;
            default: res = (vals[i] & ~(0xffffull << shift)) | imm; break;
            }
        }
        else return FALSE;
#undef REPLAY_REG
        vals[i] = sf ? res : (ULONG)res;
    }
    return TRUE;
}

/* what memory holds where a store exclusive stores, as its load exclusive would have loaded it (not
 * atomically: a torn value only makes the compare-and-swap fail) */
static void read_stx_mem( const struct emu_op *op, const char *mem, ULONG64 vals[2] )
{
    vals[0] = read_mem( mem, op->size );
    vals[1] = op->pair ? read_mem( mem + op->size, op->size ) : 0;
}

/* compare-and-swap of a store exclusive's memory (one or two registers); on failure, actual[] gets what
 * memory holds */
static BOOL stx_cas( const struct emu_op *op, char *mem, const ULONG64 expected[2], const ULONG64 val[2],
                     ULONG64 actual[2] )
{
    BOOL ret = FALSE;

    actual[1] = 0;
    if (!op->pair)
    {
        ATOMIC_SWITCH( op->size, mem,
            type cmp = (type)expected[0];
            ret = __atomic_compare_exchange_n( ptr, &cmp, (type)val[0], FALSE, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
            actual[0] = cmp )
    }
    else if (op->size == 4)
    {
        ULONG64 cmp = (ULONG)expected[0] | expected[1] << 32;
        ret = __atomic_compare_exchange_n( (ULONG64 *)mem, &cmp, (ULONG)val[0] | val[1] << 32, FALSE,
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
        actual[0] = (ULONG)cmp;
        actual[1] = cmp >> 32;
    }
    else
    {
        unsigned __int128 cmp = expected[0] | (unsigned __int128)expected[1] << 64;
        ret = __atomic_compare_exchange_n( (unsigned __int128 *)mem, &cmp, val[0] | (unsigned __int128)val[1] << 64,
                                           FALSE, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
        actual[0] = (ULONG64)cmp;
        actual[1] = (ULONG64)(cmp >> 64);
    }
    return ret;
}

/* what a thread's last store exclusive that failed saw in memory (STX_OBSERVE), by thread; only used with
 * virtual_mutex held (virtual_emulate_wx_store) */
static struct stx_record
{
    ULONG_PTR    thread;
    ULONG64      pc, addr;
    ULONG64      seen[2];
    BOOL         valid;
    unsigned int stable;   /* consecutive failures with memory holding seen[] each time */
    unsigned int failures; /* consecutive failures */
    BOOL         observe;  /* handled as STX_OBSERVE until it succeeds */
} stx_records[64];

static struct stx_record *get_stx_record( ULONG64 pc, ULONG64 addr )
{
    ULONG_PTR thread = (ULONG_PTR)pthread_self();
    struct stx_record *rec = &stx_records[(thread * 0x9e3779b97f4a7c15ull) >> 58];

    if (rec->thread != thread || rec->pc != pc || rec->addr != addr)
    {
        memset( rec, 0, sizeof(*rec) );
        rec->thread = thread;
        rec->pc = pc;
        rec->addr = addr;
    }
    return rec;
}

/* a store exclusive failed with memory holding cur[]: note it (see the comment at the top) */
static void stx_failed( const struct emu_op *op, struct stx_record *rec, const ULONG64 cur[2] )
{
    if (rec->valid && rec->seen[0] == cur[0] && rec->seen[1] == cur[1]) rec->stable++;
    else rec->stable = 1;
    rec->seen[0] = cur[0];
    rec->seen[1] = cur[1];
    rec->valid = TRUE;
    if (++rec->failures >= STX_MAX_FAILURES && !rec->observe)
    {
        static BOOL warned;
        if (!warned++) WARN( "store exclusive at %p failed %u times in a row, observing memory instead\n",
                             (void *)rec->pc, rec->failures );
        rec->observe = TRUE;
    }
}

/* STXR, STXP: a compare-and-swap against what the load exclusive read (see the comment at the top); returns
 * the status (0: stored) */
static ULONG64 execute_stx( ucontext_t *uc, const struct emu_op *op, char *mem )
{
    struct stx_record *rec = get_stx_record( uc->uc_mcontext->__ss.__pc, op->addr );
    enum stx_mode mode = rec->observe ? STX_OBSERVE : op->stx_mode;
    ULONG64 val[2], expected[2], cur[2];

    val[0] = get_xreg( uc, op->rt );
    val[1] = op->pair ? get_xreg( uc, op->rt2 ) : 0;
    switch (mode)
    {
    case STX_CAS:
        expected[0] = op->expected[0];
        expected[1] = op->expected[1];
        break;
    case STX_REPLAY:
        read_stx_mem( op, mem, cur );
        expected[0] = cur[0];
        expected[1] = cur[1];
        if (replay_ldx( uc, op, cur ) && cur[0] == get_xreg( uc, op->ldx_rt ) &&
            (!op->pair || cur[1] == get_xreg( uc, op->ldx_rt2 )))
            break;
        /* the program computed its registers from another value: memory changed since its load, or the
         * replay doesn't follow the path it took */
        cur[0] = expected[0];
        cur[1] = expected[1];
        goto failed;
    default:  /* STX_OBSERVE */
        read_stx_mem( op, mem, cur );
        if (!rec->valid || rec->seen[0] != cur[0] || rec->seen[1] != cur[1])
        {
            static BOOL warned;
            if (!warned++) WARN( "store exclusive at %p: what its load exclusive read is unknown, failing it once\n",
                                 (void *)uc->uc_mcontext->__ss.__pc );
            goto failed;
        }
        expected[0] = cur[0];
        expected[1] = cur[1];
        break;
    }
    if (stx_cas( op, mem, expected, val, cur )) goto stored;

failed:
    stx_failed( op, rec, cur );
    if (mode == STX_OBSERVE || rec->stable < STX_STABLE_FAILURES) return 1;
    /* memory held cur at each of the last failures, so the program's last load read it: the assumed value
     * is wrong */
    {
        static BOOL warned;
        if (!warned++) WARN( "store exclusive at %p failed %u times with memory unchanged, taking its value\n",
                             (void *)rec->pc, rec->stable );
    }
    expected[0] = cur[0];
    expected[1] = cur[1];
    if (!stx_cas( op, mem, expected, val, cur ))
    {
        stx_failed( op, rec, cur );
        return 1;
    }
stored:
    memset( rec, 0, sizeof(*rec) );
    return 0;
}

/***********************************************************************
 *           execute_op
 *
 * Perform a decoded instruction on the memory at mem (where op->addr is, or where its contents are), update
 * the registers and skip the instruction.
 */
static void execute_op( ucontext_t *uc, const struct emu_op *op, char *mem )
{
    unsigned int i;

    if (op->release) __atomic_thread_fence( __ATOMIC_RELEASE );

    if (op->nregs) execute_multiple( uc, op, mem );
    else if (op->single) execute_single( uc, op, mem );
    else switch (op->type)
    {
    case EMU_LOAD:
        for (i = 0; i <= op->pair; i++)
        {
            unsigned int reg = i ? op->rt2 : op->rt;
            char *p = mem + i * op->size;

            if (op->simd)
            {
                char *v = vreg_ptr( uc, reg );
                memset( v, 0, 16 );
                memcpy( v, p, op->size );
            }
            else
            {
                ULONG64 val = read_mem( p, op->size );
                if (op->sext == 64) val = sign_extend( val, op->size * 8 );
                else if (op->sext == 32) val = (ULONG)sign_extend( val, op->size * 8 );
                set_xreg( uc, reg, val );
            }
        }
        break;

    case EMU_STORE:
        for (i = 0; i <= op->pair; i++)
        {
            unsigned int reg = i ? op->rt2 : op->rt;
            char *p = mem + i * op->size;

            if (op->simd) memcpy( p, vreg_ptr( uc, reg ), op->size );
            else write_mem( p, get_xreg( uc, reg ), op->size );
        }
        break;

    case EMU_STX:
        set_xreg( uc, op->rs, execute_stx( uc, op, mem ));
        break;

    case EMU_SWP:
    {
        ULONG64 val = get_xreg( uc, op->rs ), old = 0;
        ATOMIC_SWITCH( op->size, mem, old = __atomic_exchange_n( ptr, (type)val, __ATOMIC_SEQ_CST ) )
        set_xreg( uc, op->rt, old );
        break;
    }

    case EMU_LDOP:
        set_xreg( uc, op->rt, atomic_ldop( mem, op->size, op->ldop, get_xreg( uc, op->rs ) ));
        break;

    case EMU_CAS:
    {
        ULONG64 old = 0, cmp = get_xreg( uc, op->rs ), val = get_xreg( uc, op->rt );
        ATOMIC_SWITCH( op->size, mem,
            type expected = (type)cmp;
            __atomic_compare_exchange_n( ptr, &expected, (type)val, FALSE, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
            old = expected )
        set_xreg( uc, op->rs, old );
        break;
    }

    case EMU_CASP:
        if (op->size == 4)
        {
            ULONG64 expected = (ULONG)get_xreg( uc, op->rs ) | get_xreg( uc, op->rs + 1 ) << 32;
            ULONG64 val = (ULONG)get_xreg( uc, op->rt ) | get_xreg( uc, op->rt + 1 ) << 32;
            __atomic_compare_exchange_n( (ULONG64 *)mem, &expected, val, FALSE, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
            set_xreg( uc, op->rs, (ULONG)expected );
            set_xreg( uc, op->rs + 1, expected >> 32 );
        }
        else
        {
            unsigned __int128 expected = get_xreg( uc, op->rs ) | (unsigned __int128)get_xreg( uc, op->rs + 1 ) << 64;
            unsigned __int128 val = get_xreg( uc, op->rt ) | (unsigned __int128)get_xreg( uc, op->rt + 1 ) << 64;
            __atomic_compare_exchange_n( (unsigned __int128 *)mem, &expected, val, FALSE,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
            set_xreg( uc, op->rs, (ULONG64)expected );
            set_xreg( uc, op->rs + 1, (ULONG64)(expected >> 64) );
        }
        break;

    case EMU_ZVA:
        memset( mem, 0, op->len );
        break;
    }

    if (op->acquire) __atomic_thread_fence( __ATOMIC_ACQUIRE );
    if (op->writeback) *gpr_ptr( uc, op->rn ) = op->base + op->offset;
    uc->uc_mcontext->__ss.__pc += 4;
}

static BOOL get_insn( ucontext_t *uc, ULONG *insn )
{
    ULONG64 pc = uc->uc_mcontext->__ss.__pc;

    if (uc->uc_mcontext->__ss.__cpsr & 0x10) return FALSE;  /* not in AArch64 state */
    if (pc & 3) return FALSE;
    *insn = *(const ULONG *)pc;
    return TRUE;
}

/***********************************************************************
 *           emulate_user_shared_data_load
 *
 * Emulate a load from KUSER_SHARED_DATA at 0x7ffe0000 when it had to be mapped elsewhere.
 * Called first thing in the SIGSEGV handler: takes no locks, so it works for any code.
 */
BOOL emulate_user_shared_data_load( ucontext_t *uc )
{
    static ULONG last_unsupported;
    ULONG64 far = uc->uc_mcontext->__es.__far;
    struct emu_op op;
    ULONG insn;

    if (user_shared_data == (void *)KUSER_WINDOWS_ADDRESS) return FALSE;
    if (far - KUSER_WINDOWS_ADDRESS >= KUSER_SIZE) return FALSE;
    if (!get_insn( uc, &insn )) return FALSE;
    if (!decode_insn( uc, insn, &op ) || op.type != EMU_LOAD ||
        op.addr - KUSER_WINDOWS_ADDRESS >= KUSER_SIZE || op.addr + op.len > KUSER_WINDOWS_ADDRESS + KUSER_SIZE)
    {
        if (insn != last_unsupported)
            FIXME( "access to %p at pc %p, instruction %08x not emulated\n",
                   (void *)far, (void *)uc->uc_mcontext->__ss.__pc, (UINT)insn );
        last_unsupported = insn;
        return FALSE;
    }
    execute_op( uc, &op, (char *)user_shared_data + (op.addr - KUSER_WINDOWS_ADDRESS) );
    return TRUE;
}

/***********************************************************************
 *           emulate_wx_store
 *
 * Emulate a store into a writable and executable page that is currently executable, by code in the same
 * host page, or into a writable page of a host page whose write protection is kept exact, through a writable
 * alias of the host page (virtual_emulate_wx_store does that): the page itself is never writable meanwhile.
 */
struct wx_store_args
{
    ucontext_t   *uc;
    struct emu_op op;
};

static void wx_store_callback( void *arg, void *mem )
{
    struct wx_store_args *args = arg;
    execute_op( args->uc, &args->op, mem );
}

/* whether an instruction may write register r (conservatively: any instruction naming it as destination,
 * as a load pair's second register or as a written-back base, and BL/BLR for x30; not branches and hints) */
static BOOL insn_may_write_reg( ULONG insn, unsigned int r )
{
    if ((insn & 0xff000010) == 0x54000000) return FALSE;  /* B.cond */
    if ((insn & 0x7c000000) == 0x34000000) return FALSE;  /* CBZ, CBNZ, TBZ, TBNZ */
    if ((insn & 0xfc000000) == 0x14000000) return FALSE;  /* B */
    if ((insn & 0xfffff01f) == 0xd503201f) return FALSE;  /* NOP, YIELD and other hints */
    if ((insn & 0xfffff09f) == 0xd503309f) return FALSE;  /* DSB, DMB, ISB */
    if ((insn & 0x1f) == r) return TRUE;
    if ((insn & 0x0a000000) == 0x08000000)  /* loads and stores */
    {
        if (((insn >> 5) & 0x1f) == r || ((insn >> 10) & 0x1f) == r) return TRUE;
    }
    if (r == 30 && ((insn & 0xfc000000) == 0x94000000 || (insn & 0xfffffc1f) == 0xd63f0000)) return TRUE;
    return FALSE;
}

static BOOL is_branch( ULONG insn )
{
    return (insn & 0x7c000000) == 0x14000000 ||  /* B, BL */
           (insn & 0xff000010) == 0x54000000 ||  /* B.cond */
           (insn & 0x7c000000) == 0x34000000 ||  /* CBZ, CBNZ, TBZ, TBNZ */
           (insn & 0xfe000000) == 0xd6000000;    /* BR, BLR, RET and the like */
}

static BOOL is_exclusive( ULONG insn )
{
    if ((insn & 0x3f000000) != 0x08000000 || (insn & 0x00800000)) return FALSE;  /* o2 set: LDAR, STLR, CAS */
    if (!(insn & 0x00200000)) return TRUE;  /* LDXR, STXR */
    return (insn & 0x80000000) != 0;        /* LDXP, STXP (CASP has size 0x) */
}

static ULONG64 shifted_operand( ucontext_t *uc, ULONG insn )
{
    unsigned int sf = insn >> 31, amount = (insn >> 10) & 0x3f;
    ULONG64 val = get_xreg( uc, (insn >> 16) & 0x1f );

    if (!sf) val = (ULONG)val;
    switch ((insn >> 22) & 3)
    {
    case 0: val <<= amount; break;
    case 1: val >>= amount; break;
    case 2: val = sf ? (ULONG64)((LONG64)val >> amount) : (ULONG)((LONG)val >> amount); break;
    default: return val;  /* ROR (logical only) isn't undone */
    }
    return sf ? val : (ULONG)val;
}

/* undo an instruction that changed rt (rt = rt + x, rt - x, rt ^ x) on value; FALSE if it isn't one */
static BOOL undo_insn( ucontext_t *uc, ULONG insn, unsigned int rt, unsigned int size, ULONG64 *value )
{
    unsigned int sf = insn >> 31, rd = insn & 0x1f, rn = (insn >> 5) & 0x1f;

    if (rd != rt || rn != rt) return FALSE;
    if (!sf && size > 4) return FALSE;  /* a 32-bit operation dropped the upper half */
    if ((insn & 0x1f800000) == 0x11000000)  /* ADD, ADDS, SUB, SUBS (immediate) */
    {
        ULONG64 imm = (ULONG64)((insn >> 10) & 0xfff) << ((insn & 0x00400000) ? 12 : 0);
        *value = (insn & 0x40000000) ? *value + imm : *value - imm;
        return TRUE;
    }
    if ((insn & 0x1f200000) == 0x0b000000 && ((insn >> 22) & 3) != 3)  /* ADD, SUB (shifted register) */
    {
        if (((insn >> 16) & 0x1f) == rt) return FALSE;
        *value = (insn & 0x40000000) ? *value + shifted_operand( uc, insn ) : *value - shifted_operand( uc, insn );
        return TRUE;
    }
    if ((insn & 0x7f200000) == 0x4a000000 && ((insn >> 22) & 3) != 3)  /* EOR (shifted register) */
    {
        if (((insn >> 16) & 0x1f) == rt) return FALSE;
        *value ^= shifted_operand( uc, insn );
        return TRUE;
    }
    return FALSE;
}

/***********************************************************************
 *           classify_stx
 *
 * Find the load exclusive a store exclusive goes with and how to know what it read (op->stx_mode, see the
 * comment at the top): the last one before it in the same host page, within 16 instructions, with the same
 * base register, size and pairness, with nothing in between that may change the base, and no other exclusive
 * or CLREX. STX_CAS when the registers it loaded are unchanged, or only added to, subtracted from or XORed with
 * immediates or registers that are unchanged since: that is undone to get the value read (expected[]).
 * STX_REPLAY when the instructions in between can be replayed (replay_ldx), else STX_OBSERVE.
 */
static void classify_stx( ucontext_t *uc, struct emu_op *op, UINT_PTR host_page_mask )
{
    const ULONG *pc = (const ULONG *)uc->uc_mcontext->__ss.__pc;
    const ULONG *start = (const ULONG *)((UINT_PTR)pc & ~host_page_mask), *p, *q, *r;

    op->stx_mode = STX_OBSERVE;
    for (p = pc - 1; p >= start && p >= pc - 16; p--)
    {
        ULONG insn = *p;
        unsigned int rt = insn & 0x1f, rt2 = (insn >> 10) & 0x1f, rn = (insn >> 5) & 0x1f;
        unsigned int pair = (insn >> 21) & 1;
        ULONG64 value[2];
        unsigned int i;
        BOOL undone = TRUE, changed = FALSE, branch = FALSE;

        if ((insn & 0xfffff0ff) == 0xd503305f) return;  /* CLREX */
        if (!is_exclusive( insn )) continue;
        if (!(insn & 0x00400000)) return;  /* another store exclusive */
        if (rn != op->rn || pair != op->pair || (insn >> 30) != op->size_field) return;
        if (pair && rt == rt2) return;
        for (q = pc - 1; q > p; q--)
        {
            if (insn_may_write_reg( *q, rn )) return;
            if (is_branch( *q )) branch = TRUE;
        }

        value[0] = get_xreg( uc, rt );
        value[1] = pair ? get_xreg( uc, rt2 ) : 0;
        for (q = pc - 1; q > p && undone; q--)  /* backwards, undoing changes to rt (and rt2) */
        {
            for (i = 0; i <= pair && undone; i++)
            {
                unsigned int reg = i ? rt2 : rt;
                if (!insn_may_write_reg( *q, reg )) continue;
                changed = TRUE;
                if (!undo_insn( uc, *q, reg, op->size, &value[i] )) undone = FALSE;
                /* a register operand must hold what it held then */
                else if ((*q & 0x1f800000) != 0x11000000)
                    for (r = q + 1; r < pc; r++) if (insn_may_write_reg( *r, (*q >> 16) & 0x1f )) undone = FALSE;
            }
        }
        /* a branch in between may have skipped a change that was undone (replay_ldx doesn't take branches) */
        if (undone && (!changed || !branch))
        {
            op->stx_mode = STX_CAS;
            op->expected[0] = value[0];
            op->expected[1] = value[1];
            return;
        }
        op->ldx = p;
        op->ldx_rt = rt;
        op->ldx_rt2 = rt2;
        if (replay_ldx( uc, op, value )) op->stx_mode = STX_REPLAY;  /* replayable (the values don't matter) */
        return;
    }
}

BOOL emulate_wx_store( ucontext_t *uc )
{
    ULONG64 far = uc->uc_mcontext->__es.__far;
    UINT_PTR host_page_mask = get_host_page_size() - 1;
    struct wx_store_args args = { .uc = uc };
    BOOL code_in_page = (far & ~host_page_mask) == (uc->uc_mcontext->__ss.__pc & ~host_page_mask);
    ULONG insn;

    /* stores from elsewhere only for exact write protection within host pages (virtual.c) */
    if (!code_in_page && !virtual_exact_wp_enabled()) return FALSE;
    if (!get_insn( uc, &insn )) return FALSE;
    if (!decode_insn( uc, insn, &args.op ) || args.op.type == EMU_LOAD || !args.op.len) return FALSE;
    if (far - args.op.addr >= args.op.len) return FALSE;
    if (((args.op.addr + args.op.len - 1) & ~host_page_mask) != (args.op.addr & ~host_page_mask))
    {
        /* a plain store across two host pages (atomic ones can't be: they're aligned) */
        if (args.op.type != EMU_STORE) return FALSE;
        return virtual_emulate_split_store( (void *)args.op.addr, args.op.len, wx_store_callback, &args );
    }
    if (args.op.type == EMU_STX) classify_stx( uc, &args.op, host_page_mask );
    return virtual_emulate_wx_store( (void *)args.op.addr, args.op.len, code_in_page, wx_store_callback, &args );
}

/***********************************************************************
 *           get_store_fault_addr
 *
 * The address to report for a fault at addr that emulate_wx_store didn't handle (virtual_store_fault_addr).
 */
void *get_store_fault_addr( ucontext_t *uc, void *addr )
{
    struct emu_op op;
    ULONG insn;

    if (!virtual_exact_wp_enabled() || !get_insn( uc, &insn )) return addr;
    if (!decode_insn( uc, insn, &op ) || op.type == EMU_LOAD || !op.len) return addr;
    if ((ULONG64)addr - op.addr >= op.len) return addr;
    return virtual_store_fault_addr( (void *)op.addr, op.len, addr );
}

#endif /* __aarch64__ && __APPLE__ */
