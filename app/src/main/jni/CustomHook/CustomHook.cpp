/*
 * Custom arm64 inline hook engine.
 *
 * Design goals versus a stock A64-style engine:
 *   - No global RWX trampoline pool. Each hook gets its own private page that
 *     is written while RW and then flipped to RX (W^X).
 *   - The entry patch is a single 4-byte relative B to a nearby veneer when
 *     possible, which is the same shape the linker emits for a long branch.
 *     Only if no page within +/-120 MiB can be mapped does it fall back to an
 *     absolute LDR/BR stub.
 *   - The veneer uses X16, the ABI's intra-procedure-call scratch register, so
 *     no live argument/callee-saved register is touched at function entry.
 *   - No log tag or exported symbol carries the engine name.
 *
 * This is a detection-reduction engine, not an invisibility engine: code that
 * compares .text against the on-disk library will still notice a patch.
 */

#include <inttypes.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <android/log.h>
#include <cstring>
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>

#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

#include "CustomHook.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#if defined(__aarch64__)

#define   A64_MAX_INSTRUCTIONS 5
#define   A64_MAX_REFERENCES   (A64_MAX_INSTRUCTIONS * 2)
#define   A64_NOP              0xd503201fu
#define   A64_JNIEXPORT        __attribute__((visibility("hidden")))
#define   A64_LOGE(...)        ((void)__android_log_print(ANDROID_LOG_ERROR, "core", __VA_ARGS__))
#define   A64_LOGI(...)        ((void)0)
typedef uint32_t *__restrict *__restrict instruction;
struct context {
    struct fix_info {
        uint32_t *bp;
        uint32_t ls; // left-shift counts
        uint32_t ad; // & operand
    };
    struct insns_info {
        union {
            uint64_t insu;
            int64_t ins;
            void *insp;
        };
        fix_info fmap[A64_MAX_REFERENCES];
    };
    int64_t basep;
    int64_t endp;
    insns_info dat[A64_MAX_INSTRUCTIONS];

public:
    inline bool is_in_fixing_range(const int64_t absolute_addr) {
        return absolute_addr >= this->basep && absolute_addr < this->endp;
    }

    inline intptr_t get_ref_ins_index(const int64_t absolute_addr) {
        return static_cast<intptr_t>((absolute_addr - this->basep) / sizeof(uint32_t));
    }

    inline intptr_t get_and_set_current_index(uint32_t *__restrict inp, uint32_t *__restrict outp) {
        intptr_t current_idx = this->get_ref_ins_index(reinterpret_cast<int64_t>(inp));
        this->dat[current_idx].insp = outp;
        return current_idx;
    }

    inline void reset_current_ins(const intptr_t idx, uint32_t *__restrict outp) {
        this->dat[idx].insp = outp;
    }

    void
    insert_fix_map(const intptr_t idx, uint32_t *bp, uint32_t ls = 0u, uint32_t ad = 0xffffffffu) {
        for (auto &f : this->dat[idx].fmap) {
            if (f.bp == NULL) {
                f.bp = bp;
                f.ls = ls;
                f.ad = ad;
                return;
            } //if
        }
        // What? GGing..
    }

    void process_fix_map(const intptr_t idx) {
        for (auto &f : this->dat[idx].fmap) {
            if (f.bp == NULL) break;
            *(f.bp) = *(f.bp) |
                      (((int32_t(this->dat[idx].ins - reinterpret_cast<int64_t>(f.bp)) >> 2)
                              << f.ls) & f.ad);
            f.bp = NULL;
        }
    }
};

//-------------------------------------------------------------------------

static bool __fix_branch_imm(instruction inpp, instruction outpp, context *ctxp) {
    static constexpr uint32_t mbits = 6u;
    static constexpr uint32_t mask = 0xfc000000u; // 0b11111100000000000000000000000000
    static constexpr uint32_t rmask = 0x03ffffffu; // 0b00000011111111111111111111111111
    static constexpr uint32_t op_b = 0x14000000u; // "b"  ADDR_PCREL26
    static constexpr uint32_t op_bl = 0x94000000u; // "bl" ADDR_PCREL26

    const uint32_t ins = *(*inpp);
    const uint32_t opc = ins & mask;
    switch (opc) {
        case op_b:
        case op_bl: {
            intptr_t current_idx = ctxp->get_and_set_current_index(*inpp, *outpp);
            int64_t absolute_addr = reinterpret_cast<int64_t>(*inpp) +
                                    (static_cast<int32_t>(ins << mbits)
                                            >> (mbits - 2u)); // sign-extended
            int64_t new_pc_offset =
                    static_cast<int64_t>(absolute_addr - reinterpret_cast<int64_t>(*outpp))
                            >> 2; // shifted
            bool special_fix_type = ctxp->is_in_fixing_range(absolute_addr);
            // whether the branch should be converted to absolute jump
            if (!special_fix_type && llabs(new_pc_offset) >= (rmask >> 1)) {
                bool b_aligned = (reinterpret_cast<uint64_t>(*outpp + 2) & 7u) == 0u;
                if (opc == op_b) {
                    if (b_aligned != true) {
                        (*outpp)[0] = A64_NOP;
                        ctxp->reset_current_ins(current_idx, ++(*outpp));
                    } //if
                    (*outpp)[0] = 0x58000051u; // LDR X17, #0x8
                    (*outpp)[1] = 0xd61f0220u; // BR X17
                    memcpy(*outpp + 2, &absolute_addr, sizeof(absolute_addr));
                    *outpp += 4;
                } else {
                    if (b_aligned == true) {
                        (*outpp)[0] = A64_NOP;
                        ctxp->reset_current_ins(current_idx, ++(*outpp));
                    } //if
                    (*outpp)[0] = 0x58000071u; // LDR X17, #12
                    (*outpp)[1] = 0x1000009eu; // ADR X30, #16
                    (*outpp)[2] = 0xd61f0220u; // BR X17
                    memcpy(*outpp + 3, &absolute_addr, sizeof(absolute_addr));
                    *outpp += 5;
                } //if
            } else {
                if (special_fix_type) {
                    intptr_t ref_idx = ctxp->get_ref_ins_index(absolute_addr);
                    if (ref_idx <= current_idx) {
                        new_pc_offset = static_cast<int64_t>(ctxp->dat[ref_idx].ins -
                                                             reinterpret_cast<int64_t>(*outpp))
                                >> 2;
                    } else {
                        ctxp->insert_fix_map(ref_idx, *outpp, 0u, rmask);
                        new_pc_offset = 0;
                    } //if
                } //if

                (*outpp)[0] = opc | (new_pc_offset & ~mask);
                ++(*outpp);
            } //if

            ++(*inpp);
            return ctxp->process_fix_map(current_idx), true;
        }
    }
    return false;
}

//-------------------------------------------------------------------------

static bool __fix_cond_comp_test_branch(instruction inpp, instruction outpp, context *ctxp) {
    static constexpr uint32_t lsb = 5u;
    static constexpr uint32_t lmask01 = 0xff00001fu; // 0b11111111000000000000000000011111
    static constexpr uint32_t mask0 = 0xff000010u; // 0b11111111000000000000000000010000
    static constexpr uint32_t op_bc = 0x54000000u; // "b.c"  ADDR_PCREL19
    static constexpr uint32_t mask1 = 0x7f000000u; // 0b01111111000000000000000000000000
    static constexpr uint32_t op_cbz = 0x34000000u; // "cbz"  Rt, ADDR_PCREL19
    static constexpr uint32_t op_cbnz = 0x35000000u; // "cbnz" Rt, ADDR_PCREL19
    static constexpr uint32_t lmask2 = 0xfff8001fu; // 0b11111111111110000000000000011111
    static constexpr uint32_t mask2 = 0x7f000000u; // 0b01111111000000000000000000000000
    static constexpr uint32_t op_tbz = 0x36000000u; // 0b00110110000000000000000000000000 "tbz"  Rt, BIT_NUM, ADDR_PCREL14
    static constexpr uint32_t op_tbnz = 0x37000000u; // 0b00110111000000000000000000000000 "tbnz" Rt, BIT_NUM, ADDR_PCREL14

    const uint32_t ins = *(*inpp);
    uint32_t lmask = lmask01;
    if ((ins & mask0) != op_bc) {
        uint32_t opc = ins & mask1;
        if (opc != op_cbz && opc != op_cbnz) {
            opc = ins & mask2;
            if (opc != op_tbz && opc != op_tbnz) {
                return false;
            } //if
            lmask = lmask2;
        } //if
    } //if

    intptr_t current_idx = ctxp->get_and_set_current_index(*inpp, *outpp);
    // imm19 (b.cond/cbz/cbnz) or imm14 (tbz/tbnz) sits at bit 5 and is signed.
    const uint32_t imm_bits = (lmask == lmask2) ? 14u : 19u;
    const uint32_t imm_raw = (ins >> lsb) & ((1u << imm_bits) - 1u);
    const int64_t imm_sx = static_cast<int64_t>(
            static_cast<int32_t>((imm_raw ^ (1u << (imm_bits - 1u))) - (1u << (imm_bits - 1u))));
    int64_t absolute_addr = reinterpret_cast<int64_t>(*inpp) + (imm_sx * 4ll);
    int64_t new_pc_offset =
            static_cast<int64_t>(absolute_addr - reinterpret_cast<int64_t>(*outpp)) >> 2; // shifted
    bool special_fix_type = ctxp->is_in_fixing_range(absolute_addr);
    if (!special_fix_type && llabs(new_pc_offset) >= (~lmask >> (lsb + 1))) {
        if ((reinterpret_cast<uint64_t>(*outpp + 4) & 7u) != 0u) {
            (*outpp)[0] = A64_NOP;
            ctxp->reset_current_ins(current_idx, ++(*outpp));
        } //if
        (*outpp)[0] = (((8u >> 2u) << lsb) & ~lmask) | (ins & lmask); // B.C #0x8
        (*outpp)[1] = 0x14000005u; // B #0x14
        (*outpp)[2] = 0x58000051u; // LDR X17, #0x8
        (*outpp)[3] = 0xd61f0220u; // BR X17
        memcpy(*outpp + 4, &absolute_addr, sizeof(absolute_addr));
        *outpp += 6;
    } else {
        if (special_fix_type) {
            intptr_t ref_idx = ctxp->get_ref_ins_index(absolute_addr);
            if (ref_idx <= current_idx) {
                new_pc_offset = static_cast<int64_t>(ctxp->dat[ref_idx].ins -
                                                     reinterpret_cast<int64_t>(*outpp)) >> 2;
            } else {
                ctxp->insert_fix_map(ref_idx, *outpp, lsb, ~lmask);
                new_pc_offset = 0;
            } //if
        } //if

        (*outpp)[0] = (static_cast<uint32_t>(new_pc_offset << lsb) & ~lmask) | (ins & lmask);
        ++(*outpp);
    } //if

    ++(*inpp);
    return ctxp->process_fix_map(current_idx), true;
}

//-------------------------------------------------------------------------

// Snapshot of the block that is being relocated. When a load-literal target
// points inside that block, the value must be taken from this snapshot instead
// of from memory, because the entry instruction may already be patched.
static const uint32_t *g_blockBase = nullptr;
static size_t g_blockBytes = 0;
static uint32_t g_blockSnapshot[A64_MAX_INSTRUCTIONS] = {0};

static bool __fix_loadlit(instruction inpp, instruction outpp, context *ctxp) {
    const uint32_t ins = *(*inpp);

    // memory prefetch("prfm"), just skip it
    // http://infocenter.arm.com/help/topic/com.arm.doc.100069_0608_00_en/pge1427897420050.html
    if ((ins & 0xff000000u) == 0xd8000000u) {
        ctxp->process_fix_map(ctxp->get_and_set_current_index(*inpp, *outpp));
        ++(*inpp);
        return true;
    } //if

    static constexpr uint32_t msb = 8u;
    static constexpr uint32_t lsb = 5u;
    static constexpr uint32_t mask_30 = 0x40000000u; // 0b01000000000000000000000000000000
    static constexpr uint32_t mask_31 = 0x80000000u; // 0b10000000000000000000000000000000
    static constexpr uint32_t lmask = 0xff00001fu; // 0b11111111000000000000000000011111
    static constexpr uint32_t mask_ldr = 0xbf000000u; // 0b10111111000000000000000000000000
    static constexpr uint32_t op_ldr = 0x18000000u; // 0b00011000000000000000000000000000 "LDR Wt/Xt, label" | ADDR_PCREL19
    static constexpr uint32_t mask_ldrv = 0x3f000000u; // 0b00111111000000000000000000000000
    static constexpr uint32_t op_ldrv = 0x1c000000u; // 0b00011100000000000000000000000000 "LDR St/Dt/Qt, label" | ADDR_PCREL19
    static constexpr uint32_t mask_ldrsw = 0xff000000u; // 0b11111111000000000000000000000000
    static constexpr uint32_t op_ldrsw = 0x98000000u; // "LDRSW Xt, label" | ADDR_PCREL19 | load register signed word
    // LDR S0, #0 | 0b00011100000000000000000000000000 | 32-bit
    // LDR D0, #0 | 0b01011100000000000000000000000000 | 64-bit
    // LDR Q0, #0 | 0b10011100000000000000000000000000 | 128-bit
    // INVALID    | 0b11011100000000000000000000000000 | may be 256-bit

    uint32_t mask = mask_ldr;
    uintptr_t faligned = (ins & mask_30) ? 7u : 3u;
    if ((ins & mask_ldr) != op_ldr) {
        mask = mask_ldrv;
        if (faligned != 7u)
            faligned = (ins & mask_31) ? 15u : 3u;
        if ((ins & mask_ldrv) != op_ldrv) {
            if ((ins & mask_ldrsw) != op_ldrsw) {
                return false;
            } //if
            mask = mask_ldrsw;
            faligned = 7u;
        } //if
    } //if

    intptr_t current_idx = ctxp->get_and_set_current_index(*inpp, *outpp);
    int64_t absolute_addr = reinterpret_cast<int64_t>(*inpp) +
                            ((static_cast<int32_t>(ins << msb) >> (msb + lsb - 2u)) & ~3);
    int64_t new_pc_offset =
            static_cast<int64_t>(absolute_addr - reinterpret_cast<int64_t>(*outpp)) >> 2; // shifted
    bool special_fix_type = ctxp->is_in_fixing_range(absolute_addr);
    // special_fix_type may encounter issue when there are mixed data and code
    if (special_fix_type || (llabs(new_pc_offset) + (faligned + 1u - 4u) / 4u) >=
                            (~lmask >> (lsb + 1))) { // inaccurate, but it works
        while ((reinterpret_cast<uint64_t>(*outpp + 2) & faligned) != 0u) {
            *(*outpp)++ = A64_NOP;
        }
        ctxp->reset_current_ins(current_idx, *outpp);

        // Note that if memory at absolute_addr is writeable (non-const), we will fail to fetch it.
        // And what's worse, we may unexpectedly overwrite something if special_fix_type is true...
        uint32_t ns = static_cast<uint32_t>((faligned + 1) / sizeof(uint32_t));
        (*outpp)[0] = (((8u >> 2u) << lsb) & ~mask) | (ins & lmask); // LDR #0x8
        (*outpp)[1] = 0x14000001u + ns; // B #0xc
        const int64_t rel = absolute_addr - reinterpret_cast<int64_t>(g_blockBase);
        const void *src = reinterpret_cast<const void *>(absolute_addr);
        if (g_blockBase != nullptr && rel >= 0 &&
            rel + static_cast<int64_t>(faligned + 1) <= static_cast<int64_t>(g_blockBytes)) {
            // Literal lives inside the block we are relocating: take the bytes
            // from the snapshot so a patched entry word cannot corrupt it.
            src = reinterpret_cast<const uint8_t *>(g_blockSnapshot) + rel;
        }
        memcpy(*outpp + 2, src, faligned + 1);
        *outpp += 2 + ns;
    } else {
        faligned >>= 2; // new_pc_offset is shifted and 4-byte aligned
        while ((new_pc_offset & faligned) != 0) {
            *(*outpp)++ = A64_NOP;
            new_pc_offset =
                    static_cast<int64_t>(absolute_addr - reinterpret_cast<int64_t>(*outpp)) >> 2;
        }
        ctxp->reset_current_ins(current_idx, *outpp);

        (*outpp)[0] = (static_cast<uint32_t>(new_pc_offset << lsb) & ~mask) | (ins & lmask);
        ++(*outpp);
    } //if

    ++(*inpp);
    return ctxp->process_fix_map(current_idx), true;
}

//-------------------------------------------------------------------------

// Set when the relocator encounters an in-prologue PC-relative reference it
// cannot safely rewrite. Installation is aborted instead of producing a
// trampoline that could branch into overwritten bytes.
static bool g_fixFailed = false;

static bool __fix_pcreladdr(instruction inpp, instruction outpp, context *ctxp) {
    // Load a PC-relative address into a register
    // http://infocenter.arm.com/help/topic/com.arm.doc.100069_0608_00_en/pge1427897645644.html
    static constexpr uint32_t msb = 8u;
    static constexpr uint32_t lsb = 5u;
    static constexpr uint32_t mask = 0x9f000000u; // 0b10011111000000000000000000000000
    static constexpr uint32_t rmask = 0x0000001fu; // 0b00000000000000000000000000011111
    static constexpr uint32_t op_adr = 0x10000000u; // "adr"  Rd, ADDR_PCREL21
    static constexpr uint32_t op_adrp = 0x90000000u; // "adrp" Rd, ADDR_ADRP

    const uint32_t ins = *(*inpp);
    intptr_t current_idx;
    switch (ins & mask) {
        case op_adr: {
            current_idx = ctxp->get_and_set_current_index(*inpp, *outpp);
            // ADR encodes a 21-bit signed byte offset as immhi[20:2] (bits
            // [23:5]) plus immlo[1:0] (bits [30:29]); Rd is bits [4:0].
            const uint32_t immlo = (ins >> 29) & 3u;
            int64_t immhi = static_cast<int64_t>((ins >> 5) & 0x7FFFFu);
            if (immhi & (1ll << 18)) immhi -= (1ll << 19); // sign-extend 19 bits
            const int64_t absolute_addr = reinterpret_cast<int64_t>(*inpp) +
                                          ((immhi << 2) | static_cast<int64_t>(immlo));
            const bool special_fix_type = ctxp->is_in_fixing_range(absolute_addr);
            const int64_t new_pc_offset =
                    absolute_addr - reinterpret_cast<int64_t>(*outpp);

            if (special_fix_type) {
                // Target is one of the instructions being moved. The split
                // immlo/immhi encoding cannot be expressed by the deferred
                // fix-map math, so refuse instead of corrupting Rd/immlo.
                g_fixFailed = true;
                *(*outpp)++ = ins;
            } else if (new_pc_offset < -(1ll << 20) || new_pc_offset > (1ll << 20) - 1) {
                // Out of ADR range: materialise the absolute address via a
                // literal, exactly like the ADRP path.
                if ((reinterpret_cast<uint64_t>(*outpp + 2) & 7u) != 0u) {
                    (*outpp)[0] = A64_NOP;
                    ctxp->reset_current_ins(current_idx, ++(*outpp));
                } //if

                (*outpp)[0] =
                        0x58000000u | (((8u >> 2u) << lsb) & ~mask) | (ins & rmask); // LDR #0x8
                (*outpp)[1] = 0x14000003u; // B #0xc
                memcpy(*outpp + 2, &absolute_addr, sizeof(absolute_addr));
                *outpp += 4;
            } else {
                // Re-encode the byte offset without disturbing Rd or immlo.
                const uint32_t n_immlo = static_cast<uint32_t>(new_pc_offset) & 3u;
                const uint32_t n_immhi =
                        static_cast<uint32_t>(new_pc_offset >> 2) & 0x7FFFFu;
                (*outpp)[0] = (ins & ~0x60FFFFE0u) |
                              (n_immlo << 29) | (n_immhi << 5);
                ++(*outpp);
            } //if
        }
            break;
        case op_adrp: {
            current_idx = ctxp->get_and_set_current_index(*inpp, *outpp);
            const int64_t lsb_bytes = static_cast<uint32_t>(ins << 1u) >> 30u;
            const int64_t page_delta =
                    ((static_cast<int32_t>(ins << msb) >> (msb + lsb - 2u)) & ~3) | lsb_bytes;
            int64_t absolute_addr = (reinterpret_cast<int64_t>(*inpp) & ~0xfffll) +
                                    (page_delta * 4096ll);
            A64_LOGI("ins = 0x%.8X, pc = %p, abs_addr = %p",
                     ins, *inpp, reinterpret_cast<int64_t *>(absolute_addr));
            if (ctxp->is_in_fixing_range(absolute_addr)) {
                // The page-relative base points into the instruction block we
                // are relocating. Rewriting ADRP correctly would require
                // rewriting the page offset and any consumers, which is not
                // safe in general. Keep the instruction so the output buffer
                // stays well-formed, but flag the hook as unsafe.
                g_fixFailed = true;
                *(*outpp)++ = ins;
            } else {
                if ((reinterpret_cast<uint64_t>(*outpp + 2) & 7u) != 0u) {
                    (*outpp)[0] = A64_NOP;
                    ctxp->reset_current_ins(current_idx, ++(*outpp));
                } //if

                (*outpp)[0] =
                        0x58000000u | (((8u >> 2u) << lsb) & ~mask) | (ins & rmask); // LDR #0x8
                (*outpp)[1] = 0x14000003u; // B #0xc
                memcpy(*outpp + 2, &absolute_addr, sizeof(absolute_addr)); // potential overflow?
                *outpp += 4;
            } //if
        }
            break;
        default:
            return false;
    }

    ctxp->process_fix_map(current_idx);
    ++(*inpp);
    return true;
}

//-------------------------------------------------------------------------
#define __flush_cache(c, n)        __builtin___clear_cache(reinterpret_cast<char *>(c), reinterpret_cast<char *>(c) + n)

static void __fix_instructions(uint32_t *__restrict inp, int32_t count, uint32_t *__restrict outp) {
    g_fixFailed = false;
    context ctx;
    ctx.basep = reinterpret_cast<int64_t>(inp);
    ctx.endp = reinterpret_cast<int64_t>(inp + count);
    memset(ctx.dat, 0, sizeof(ctx.dat));
    static_assert(sizeof(ctx.dat) / sizeof(ctx.dat[0]) == A64_MAX_INSTRUCTIONS,
                  "please use A64_MAX_INSTRUCTIONS!");
#ifndef NDEBUG
    if (count > A64_MAX_INSTRUCTIONS) {
        A64_LOGE("too many fixing instructions!");
    } //if
#endif // NDEBUG

    uint32_t *const outp_base = outp;

    while (--count >= 0) {
        if (__fix_branch_imm(&inp, &outp, &ctx)) continue;
        if (__fix_cond_comp_test_branch(&inp, &outp, &ctx)) continue;
        if (__fix_loadlit(&inp, &outp, &ctx)) continue;
        if (__fix_pcreladdr(&inp, &outp, &ctx)) continue;

        // without PC-relative offset
        ctx.process_fix_map(ctx.get_and_set_current_index(inp, outp));
        *(outp++) = *(inp++);
    }

    static constexpr uint_fast64_t mask = 0x03ffffffu; // 0b00000011111111111111111111111111
    auto callback = reinterpret_cast<int64_t>(inp);
    auto pc_offset = static_cast<int64_t>(callback - reinterpret_cast<int64_t>(outp)) >> 2;
    if (llabs(pc_offset) >= static_cast<int64_t>(mask >> 1)) {
        if ((reinterpret_cast<uint64_t>(outp + 2) & 7u) != 0u) {
            outp[0] = A64_NOP;
            ++outp;
        } //if
        outp[0] = 0x58000051u; // LDR X17, #0x8
        outp[1] = 0xd61f0220u; // BR X17
        *reinterpret_cast<int64_t *>(outp + 2) = callback;
        outp += 4;
    } else {
        outp[0] = 0x14000000u | (pc_offset & mask); // "B" ADDR_PCREL26
        ++outp;
    } //if

    const uintptr_t total = (outp - outp_base) * sizeof(uint32_t);
    __flush_cache(outp_base, total); // necessary
}

//-------------------------------------------------------------------------


//-------------------------------------------------------------------------

//-------------------------------------------------------------------------

namespace {

constexpr uintptr_t kPageSizeFallback = 4096u;
[[maybe_unused]] constexpr uintptr_t kReach = 0x7800000u; // 120 MiB, inside the 26-bit B range
constexpr size_t    kMaxHooks   = 128u;
constexpr uint32_t  kLdrX16Imm8 = 0x58000050u;  // ldr x16, #8
constexpr uint32_t  kBrX16      = 0xD61F0200u;  // br x16
constexpr uint32_t  kBMask      = 0x03FFFFFFu;
constexpr uint32_t  kInstNop    = 0xD503201Fu;
constexpr int       kHardMax    = 5;            // one spare slot for the 20-byte veneer
constexpr uintptr_t kTrampOff   = 128u;         // trampoline offset inside the page

// Runtime page size: Android 15+ devices may use 16 KiB pages, so a hardcoded
// 4 KiB alignment would make mmap/mprotect fail with EINVAL.
inline uintptr_t hostPageSize() {
    static const uintptr_t size = [] {
        const long v = ::sysconf(_SC_PAGESIZE);
        return (v > 0) ? static_cast<uintptr_t>(v) : kPageSizeFallback;
    }();
    return size;
}

struct MapRange {
    uintptr_t start;
    uintptr_t end;
    int prot;
};

// Parse /proc/self/maps. getline() avoids the fixed-buffer split that a long
// path can cause with fgets(); only the numeric prefix and perms are needed.
bool collectMaps(std::vector<MapRange> &out) {
    FILE *maps = ::fopen("/proc/self/maps", "r");
    if (maps == nullptr) return false;

    char *line = nullptr;
    size_t cap = 0;
    while (::getline(&line, &cap, maps) >= 0) {
        unsigned long long a = 0, b = 0;
        char perms[8] = {0};
        if (::sscanf(line, "%llx-%llx %7s", &a, &b, perms) != 3) continue;
        int prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        out.push_back(MapRange{static_cast<uintptr_t>(a),
                               static_cast<uintptr_t>(b), prot});
    }
    ::free(line);
    ::fclose(maps);
    return true;
}

// True when [addr, addr+len) is fully covered by readable mappings.
bool rangeReadable(uintptr_t addr, size_t len) {
    if (len == 0) return true;
    if (addr > UINTPTR_MAX - len) return false;
    const uintptr_t end = addr + len;
    std::vector<MapRange> maps;
    if (!collectMaps(maps)) return false;

    uintptr_t cursor = addr;
    for (const MapRange &m : maps) {
        if (m.end <= cursor) continue;
        if (m.start > cursor) return false;
        if ((m.prot & PROT_READ) == 0) return false;
        cursor = m.end;
        if (cursor >= end) return true;
    }
    return cursor >= end;
}

// Protection of the mapping that contains `page`, or -1 if unknown.
int protectionOfPage(uintptr_t page) {
    std::vector<MapRange> maps;
    if (!collectMaps(maps)) return -1;
    for (const MapRange &m : maps) {
        if (page >= m.start && page < m.end) return m.prot;
    }
    return -1;
}

struct HookRecord {
    uint32_t *target;
    uint32_t saved[kHardMax];
    int count;        // instructions copied into the trampoline
    int patchWords;   // instructions overwritten at the entry (1, 4 or 5)
    void *page;
    void *trampoline;
    // Original protection of every page touched by the entry patch, so an
    // originally-RWX page is not silently downgraded to RX.
    uintptr_t patchPage[2];
    int patchProt[2];
    int patchPageCount;
};

// Function-local statics avoid static-initialisation-order surprises.
std::mutex &hookMutex() {
    static std::mutex m;
    return m;
}

std::vector<HookRecord> &hookTable() {
    static std::vector<HookRecord> table;
    return table;
}

// Trampoline pages are never unmapped after a successful removal: a thread may
// still be executing inside one. Retaining one page per removal is the price
// of a race-free unhook without stop-the-world or RCU machinery.
std::vector<void *> &retiredPages() {
    static std::vector<void *> pages;
    return pages;
}

CHookLogCallback g_logCallback = nullptr;
void *g_logUser = nullptr;

inline void hookLog(const char *message) {
    CHookLogCallback cb = g_logCallback;
    if (cb != nullptr) cb(message, g_logUser);
}

inline void hookLogf(const char *fmt, ...) {
    if (g_logCallback == nullptr) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_logCallback(buf, g_logUser);
}

//-------------------------------------------------------------------------
// Prologue decoding

inline bool isRet(uint32_t i) { return (i & 0xFFFFFC1Fu) == 0xD65F0000u; }
inline bool isBr(uint32_t i)  { return (i & 0xFFFFFC1Fu) == 0xD61F0000u; }
inline bool isB(uint32_t i)   { return (i & 0xFC000000u) == 0x14000000u; }

inline bool isTerminal(uint32_t ins) {
    return isRet(ins) || isBr(ins) || isB(ins);
}

// Number of entry instructions that must be relocated to cover `words` words
// of patch space. The window always includes every overwritten instruction;
// the early-stop heuristics used by a scan-everything relocator would return
// fewer words than the absolute veneer needs on a normal framed prologue.
//
// Returns -1 when a terminal instruction appears before the last word of the
// window: the bytes after it belong to another function (or padding), so
// overwriting them would corrupt unrelated code.
int prologueWindow(const uint32_t *code, int words) {
    for (int i = 0; i < words; ++i) {
        if (i + 1 < words && isTerminal(code[i])) return -1;
    }
    return words;
}

//-------------------------------------------------------------------------
// Page helpers

inline uintptr_t pageDown(uintptr_t v) {
    const uintptr_t ps = hostPageSize();
    return v & ~(ps - 1u);
}
[[maybe_unused]] inline uintptr_t pageUp(uintptr_t v) {
    const uintptr_t ps = hostPageSize();
    return (v + ps - 1u) & ~(ps - 1u);
}

// Pages touched by [addr, addr+len). The entry patch is at most 20 bytes, so
// at most two pages are involved even with 4 KiB pages.
int pagesFor(uint32_t *addr, size_t len, uintptr_t out[2]) {
    const uintptr_t ps = hostPageSize();
    const uintptr_t first = pageDown(reinterpret_cast<uintptr_t>(addr));
    const uintptr_t last = pageDown(reinterpret_cast<uintptr_t>(addr) + len - 1u);
    int n = 0;
    for (uintptr_t p = first; p <= last && n < 2; p += ps) out[n++] = p;
    return n;
}

// Record the protection that each patched page must be returned to.
bool recordPatchPages(uint32_t *target, size_t bytes, HookRecord &rec) {
    uintptr_t pages[2] = {0, 0};
    rec.patchPageCount = pagesFor(target, bytes, pages);
    for (int i = 0; i < rec.patchPageCount; ++i) {
        rec.patchPage[i] = pages[i];
        const int prot = protectionOfPage(pages[i]);
        rec.patchProt[i] = (prot < 0) ? (PROT_READ | PROT_EXEC) : prot;
    }
    return rec.patchPageCount > 0;
}

// mprotect works per page, so a plain RW request would strip X from every other
// function sharing the page and fault any thread running there. Keep X for the
// duration of the patch.
bool makePatchWritable(const HookRecord &rec) {
    const uintptr_t ps = hostPageSize();
    for (int i = 0; i < rec.patchPageCount; ++i) {
        if (::mprotect(reinterpret_cast<void *>(rec.patchPage[i]), ps,
                       PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            for (int j = 0; j < i; ++j) {
                ::mprotect(reinterpret_cast<void *>(rec.patchPage[j]), ps,
                           rec.patchProt[j]);
            }
            return false;
        }
    }
    return true;
}

// Restore each page to the protection it had before the patch. This keeps an
// originally RWX page RWX instead of downgrading it to RX.
void restorePatchPages(const HookRecord &rec) {
    const uintptr_t ps = hostPageSize();
    for (int i = 0; i < rec.patchPageCount; ++i) {
        if (::mprotect(reinterpret_cast<void *>(rec.patchPage[i]), ps,
                       rec.patchProt[i]) != 0) {
            if (::mprotect(reinterpret_cast<void *>(rec.patchPage[i]), ps,
                           PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
                hookLog("warning: could not restore page protection");
            }
        }
    }
}

// Map one private page inside an existing free gap near `near`, so the entry
// patch can stay a single 26-bit B. A plain mmap hint is not enough: the areas
// around a large library are densely mapped, and the kernel answers an
// occupied hint with a placement far outside the branch range. Walk
// /proc/self/maps instead and place the page in a real gap.
[[maybe_unused]] void *mapNear(void *near, size_t size) {
    const uintptr_t ps = hostPageSize();
    const uintptr_t base = pageDown(reinterpret_cast<uintptr_t>(near));
    const uintptr_t lo = (base > kReach) ? pageDown(base - kReach) : ps;
    const uintptr_t hi = (base > UINTPTR_MAX - kReach) ? UINTPTR_MAX : pageUp(base + kReach);
    if (hi <= lo) return MAP_FAILED;

    std::vector<MapRange> maps;
    if (!collectMaps(maps)) return MAP_FAILED;

    std::vector<std::pair<uintptr_t, uintptr_t>> used;
    for (const MapRange &m : maps) {
        if (m.end <= lo || m.start >= hi) continue;
        const uintptr_t s = (m.start < lo) ? lo : m.start;
        const uintptr_t e = (m.end > hi) ? hi : m.end;
        used.emplace_back(s, e);
    }
    used.emplace_back(hi, hi); // sentinel: evaluate the gap after the last entry

    uintptr_t cursor = lo;
    for (const auto &range : used) {
        if (range.first > cursor && range.first - cursor >= size) {
            const uintptr_t hint = pageDown(range.first - size);
            void *p = ::mmap(reinterpret_cast<void *>(hint), size,
                             PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) {
                const uintptr_t got = reinterpret_cast<uintptr_t>(p);
                if (got >= lo && got >= cursor && got + size <= range.first) return p;
                ::munmap(p, size);
            }
        }
        if (range.second > cursor) cursor = range.second;
    }
    return MAP_FAILED;
}

int findHookLocked(void *target) {
    std::vector<HookRecord> &table = hookTable();
    for (size_t i = 0; i < table.size(); ++i) {
        if (table[i].target == target) return static_cast<int>(i);
    }
    return -1;
}

bool writeBranch(uint32_t *at, const void *dest) {
    int64_t off = (static_cast<int64_t>(reinterpret_cast<uintptr_t>(dest))
                   - static_cast<int64_t>(reinterpret_cast<uintptr_t>(at))) >> 2;
    if (llabs(off) > static_cast<int64_t>(kBMask >> 1)) return false;
    uint32_t insn = 0x14000000u | (static_cast<uint32_t>(off) & kBMask);
    __atomic_store_n(at, insn, __ATOMIC_RELEASE);
    return true;
}

// Absolute entry veneer: [nop] ldr x16, #8 ; br x16 ; .quad dest
bool writeAbsoluteStub(uint32_t *at, const void *dest, int words) {
    uint32_t *p = at;
    if (words == 5) {
        __atomic_store_n(p++, kInstNop, __ATOMIC_RELEASE); // align the literal
    }
    __atomic_store_n(p + 0, kLdrX16Imm8, __ATOMIC_RELEASE);
    __atomic_store_n(p + 1, kBrX16, __ATOMIC_RELEASE);
    __atomic_store_n(reinterpret_cast<uint64_t *>(p + 2),
                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dest)),
                     __ATOMIC_RELEASE);
    return true;
}

// Relay stub: ldr x16, #8 ; br x16 ; .quad replace. Never executed before the
// page is published, so the stores only need to be ordered before the fence.
void writeRelayStub(uint32_t *relay, const void *replace) {
    __atomic_store_n(relay + 0, kLdrX16Imm8, __ATOMIC_RELEASE);
    __atomic_store_n(relay + 1, kBrX16, __ATOMIC_RELEASE);
    __atomic_store_n(reinterpret_cast<uint64_t *>(relay + 2),
                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(replace)),
                     __ATOMIC_RELEASE);
}

#if defined(__aarch64__)
__attribute__((noinline)) int hookSelfTestTarget(int x) { return x + 1; }
__attribute__((noinline)) int hookSelfTestReplace(int x) { return x + 100; }

__attribute__((noinline)) int hookSelfTestFramed(int a, int b, int c, int d,
                                                 int e, int f, int g, int h) {
    return a + b + c + d + e + f + g + h;
}

__attribute__((noinline)) int hookSelfTestFramedReplace(int a, int b, int c, int d,
                                                        int e, int f, int g, int h) {
    (void) a; (void) b; (void) c; (void) d;
    (void) e; (void) f; (void) g; (void) h;
    return -1;
}
#endif

} // namespace

extern "C" {

void CHookSetLogger(CHookLogCallback callback, void *user) {
    std::lock_guard<std::mutex> lock(hookMutex());
    g_logCallback = callback;
    g_logUser = user;
}

int CHookFunction(void *symbol, void *replace, void **result) {
    if (result != nullptr) *result = nullptr;
    if (symbol == nullptr || replace == nullptr) return CHOOK_ERR_INVALID;
    if ((reinterpret_cast<uintptr_t>(symbol) & 3u) != 0u) return CHOOK_ERR_INVALID;

    std::lock_guard<std::mutex> lock(hookMutex());
    std::vector<HookRecord> &table = hookTable();

    const int existing = findHookLocked(symbol);
    if (existing >= 0) {
        if (result != nullptr) *result = table[static_cast<size_t>(existing)].trampoline;
        return CHOOK_ERR_ALREADY;
    }
    if (table.size() >= kMaxHooks) return CHOOK_ERR_NOMEM;

    uint32_t *target = static_cast<uint32_t *>(symbol);
    const uintptr_t ps = hostPageSize();

    // Prefer a page a 26-bit B can reach: the entry patch then stays a single
    // aligned 32-bit store, which is atomic on AArch64. Only the first
    // instruction is overwritten in that case, so only it must be relocated.
#if defined(CH_HOOK_FORCE_FAR)
    void *page = MAP_FAILED;
#else
    void *page = mapNear(symbol, ps);
#endif
    const bool nearPage = (page != MAP_FAILED);
    int patchWords = 1;

    if (!nearPage) {
        page = ::mmap(nullptr, ps, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) {
            hookLog("install failed: mmap");
            return CHOOK_ERR_NOMEM;
        }

        // The absolute veneer is 16 or 20 bytes depending on page alignment.
        patchWords = ((reinterpret_cast<uintptr_t>(target) & 7u) == 0u) ? 4 : 5;
    }

    const size_t patchBytes = static_cast<size_t>(patchWords) * sizeof(uint32_t);

    // Read only the words that are overwritten, and verify they are mapped
    // first: a short leaf function at the very end of an executable page must
    // not fault the hook thread on an unmapped guard page.
    if (!rangeReadable(reinterpret_cast<uintptr_t>(target), patchBytes)) {
        ::munmap(page, ps);
        hookLog("install failed: entry window is not readable");
        return CHOOK_ERR_INVALID;
    }

    uint32_t snapshot[kHardMax] = {0};
    for (int i = 0; i < patchWords; ++i) snapshot[i] = target[i];

    // Always relocate the full overwritten window. A normal framed prologue
    // must not make the far path fail just because the frame setup appears
    // early; a terminal instruction before the window end is still rejected.
    const int count = prologueWindow(snapshot, patchWords);
    if (count < 0) {
        ::munmap(page, ps);
        hookLog("install failed: terminal instruction inside the entry window");
        return CHOOK_ERR_PATCH;
    }

    auto *pageBytes = static_cast<uint8_t *>(page);
    uint32_t *relay = reinterpret_cast<uint32_t *>(pageBytes);         // +0
    uint32_t *tramp = reinterpret_cast<uint32_t *>(pageBytes + kTrampOff);

    // Veneer: ldr x16, #8 ; br x16 ; .quad replace
    writeRelayStub(relay, replace);

    // Relocate the copied block and append a jump back to the first
    // instruction past it.
    g_blockBase = target;
    g_blockBytes = static_cast<size_t>(count) * sizeof(uint32_t);
    memcpy(g_blockSnapshot, snapshot, sizeof(uint32_t) * static_cast<size_t>(count));
    __fix_instructions(target, count, tramp);
    g_blockBase = nullptr;
    g_blockBytes = 0;

    if (g_fixFailed) {
        ::munmap(page, ps);
        hookLog("install failed: unsafe prologue relocation");
        return CHOOK_ERR_UNSAFE;
    }
    __flush_cache(pageBytes, ps);

    // Publish the executable trampoline before redirecting the target.
    if (::mprotect(page, ps, PROT_READ | PROT_EXEC) != 0) {
        ::munmap(page, ps);
        hookLog("install failed: mprotect trampoline");
        return CHOOK_ERR_PROTECT;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);

    HookRecord rec{};
    if (!recordPatchPages(target, patchBytes, rec)) {
        ::munmap(page, ps);
        hookLog("install failed: could not record page protection");
        return CHOOK_ERR_PROTECT;
    }
    if (!makePatchWritable(rec)) {
        ::munmap(page, ps);
        hookLog("install failed: mprotect target");
        return CHOOK_ERR_PROTECT;
    }

    const bool patched = nearPage
            ? writeBranch(target, relay)
            : writeAbsoluteStub(target, replace, patchWords);

    __flush_cache(target, patchBytes);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    restorePatchPages(rec);

    if (!patched) {
        ::munmap(page, ps);
        hookLog("install failed: entry patch rejected");
        return CHOOK_ERR_PATCH;
    }

    rec.target = target;
    rec.count = count;
    rec.patchWords = patchWords;
    for (int i = 0; i < patchWords; ++i) rec.saved[i] = snapshot[i];
    rec.page = page;
    rec.trampoline = tramp;
    table.push_back(rec);

    if (result != nullptr) *result = tramp;
    hookLogf("hooked %p -> %p (copied=%d patched=%d)", symbol, replace, count, patchWords);
    return CHOOK_OK;
}

int CHookRemove(void *symbol) {
    if (symbol == nullptr) return CHOOK_ERR_INVALID;

    std::lock_guard<std::mutex> lock(hookMutex());
    std::vector<HookRecord> &table = hookTable();

    const int idx = findHookLocked(symbol);
    if (idx < 0) return CHOOK_ERR_NOT_FOUND;

    HookRecord rec = table[static_cast<size_t>(idx)];
    const size_t patchBytes = static_cast<size_t>(rec.patchWords) * sizeof(uint32_t);

    if (!makePatchWritable(rec)) {
        hookLog("remove failed: mprotect target");
        return CHOOK_ERR_PROTECT;
    }
    for (int i = 0; i < rec.patchWords; ++i) {
        __atomic_store_n(&rec.target[i], rec.saved[i], __ATOMIC_RELEASE);
    }
    __flush_cache(rec.target, patchBytes);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    restorePatchPages(rec);

    // Deliberately not unmapped: in-flight calls may still be executing here.
    retiredPages().push_back(rec.page);
    table.erase(table.begin() + idx);

    hookLogf("unhooked %p", symbol);
    return CHOOK_OK;
}

int CHookSymbol(const char *library, const char *symbolName,
                void *replace, void **result) {
    if (result != nullptr) *result = nullptr;
    if (library == nullptr || symbolName == nullptr || replace == nullptr)
        return CHOOK_ERR_INVALID;

#if defined(__aarch64__)
    // Prefer the already-loaded handle; fall back to loading if necessary.
    void *handle = ::dlopen(library, RTLD_NOW | RTLD_NOLOAD);
    if (handle == nullptr) handle = ::dlopen(library, RTLD_NOW);
    if (handle == nullptr) {
        hookLogf("symbol resolve failed: dlopen %s", library);
        return CHOOK_ERR_SYMBOL;
    }
    // Intentionally keep the handle open so the address stays valid.
    void *address = ::dlsym(handle, symbolName);
    if (address == nullptr) {
        hookLogf("symbol resolve failed: dlsym %s", symbolName);
        return CHOOK_ERR_SYMBOL;
    }
    return CHookFunction(address, replace, result);
#else
    return CHOOK_ERR_UNSUPPORTED;
#endif
}

int CHookSelfTest(void) {
#if defined(__aarch64__)
    int rc;

    // 1) Leaf function: prologue ends in RET after two instructions.
    typedef int (*Fn)(int);
    volatile Fn f1 = &hookSelfTestTarget;
    Fn o1 = nullptr;
    const int before = f1(1);

    rc = CHookFunction(reinterpret_cast<void *>(&hookSelfTestTarget),
                       reinterpret_cast<void *>(&hookSelfTestReplace),
                       reinterpret_cast<void **>(&o1));
    if (rc != CHOOK_OK) return rc;

    const int hooked = f1(1);
    const int viaOrig = (o1 != nullptr) ? o1(1) : -1;
    const int removeRc = CHookRemove(reinterpret_cast<void *>(&hookSelfTestTarget));
    const int restored = f1(1);

    if (before != 2 || hooked != 101 || viaOrig != 2 ||
        removeRc != CHOOK_OK || restored != 2) {
        return CHOOK_ERR_PATCH;
    }

    // 2) Framed function: exercises a framed prologue and the trampoline
    //    jump-back path.
    typedef int (*Fn8)(int, int, int, int, int, int, int, int);
    volatile Fn8 f2 = &hookSelfTestFramed;
    Fn8 o2 = nullptr;
    const int framedBefore = f2(1, 2, 3, 4, 5, 6, 7, 8);

    rc = CHookFunction(reinterpret_cast<void *>(&hookSelfTestFramed),
                       reinterpret_cast<void *>(&hookSelfTestFramedReplace),
                       reinterpret_cast<void **>(&o2));
    if (rc != CHOOK_OK) return rc;

    const int framedHooked = f2(1, 2, 3, 4, 5, 6, 7, 8);
    const int framedOrig = (o2 != nullptr) ? o2(1, 2, 3, 4, 5, 6, 7, 8) : -1;
    const int framedRemove = CHookRemove(reinterpret_cast<void *>(&hookSelfTestFramed));
    const int framedRestored = f2(1, 2, 3, 4, 5, 6, 7, 8);

    if (framedBefore != 36 || framedHooked != -1 || framedOrig != 36 ||
        framedRemove != CHOOK_OK || framedRestored != 36) {
        return CHOOK_ERR_PATCH;
    }
    return CHOOK_OK;
#else
    return CHOOK_ERR_UNSUPPORTED;
#endif
}

} // extern "C"

#else // !defined(__aarch64__)

extern "C" {
void CHookSetLogger(CHookLogCallback callback, void *user) { (void) callback; (void) user; }
int CHookFunction(void *symbol, void *replace, void **result) {
    (void) symbol; (void) replace;
    if (result != nullptr) *result = nullptr;
    return CHOOK_ERR_UNSUPPORTED;
}
int CHookRemove(void *symbol) { (void) symbol; return CHOOK_ERR_UNSUPPORTED; }
int CHookSymbol(const char *library, const char *symbolName, void *replace, void **result) {
    (void) library; (void) symbolName; (void) replace;
    if (result != nullptr) *result = nullptr;
    return CHOOK_ERR_UNSUPPORTED;
}
int CHookSelfTest(void) { return CHOOK_ERR_UNSUPPORTED; }
}

#endif // defined(__aarch64__)
