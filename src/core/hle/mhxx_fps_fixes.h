// Copyright 2026 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>
#include "common/common_types.h"

namespace Memory {
class MemorySystem;
}

namespace Core {

class ARM_Interface;

/**
 * High-FPS gameplay fidelity fixes for Monster Hunter XX (3DS, JP v1.4.0, Title ID 0004000000197100),
 * implementing the complete MHGURecomp issue #23 and P0/P1/P2 high-FPS fix suite:
 *   - Issue #23 core:
 *     * atkstep: complete 4-commit upstream attack window compensation (Hellblade tail slam,
 *       Critical Juncture counter, Valor LS Spirit Reckoning mid-motion pose lag, Great Sword
 *       charged slash delayed-window pose lag).
 *     * pushstep: upstream 30 Hz sHitPush body-push sampler (Boltreaver Astalos 7:160 & rolling
 *       displacement).
 *     * poslock: Khezu wall-cling root-motion hold fix above 60 FPS (issue #571 / commit 99ad409).
 *     * shellstep: W04 pierce bowgun 2-frame hit-stop + age pause + critical-distance grid,
 *       W10 bow pierce arrow slow-down timing + rearm wait + critical-distance grid.
 *   - P0: combowin (2-button, 3-button R+X+A, and #557 Charge Blade R+X combowin_pad),
 *         stageview (cut-in camera stack guard).
 *   - P1: emstall, emjump (code.bin + roEms040/roEm060/roEm057/roEm010/roEm069),
 *         emturn (roEm055/roEm033), emtimer (roEm055/roEms004), hatestep, noticestep.
 *   - P2: mashrate, buffcycle, ballista, plcarry.
 *   - Decoupled limiter_sleep: precise frame pacing sleep independently guarded from gameplay hooks.
 *
 * Strictly read-only & zero-trampoline architecture:
 *   - Uses virtual-only code-fetch interception (MemoryReadCode + private SVCs).
 *   - Never writes guest memory, guest stack, CRO images, or .text caves (0x00BF2500..0x00BF3000).
 *   - Never executes or stores return addresses in unmapped virtual trampoline ranges (0x000F0000+).
 *   - SVCs only read guest memory via ReadOnlyMemoryView and update CPU/VFP registers; the game's
 *     own store instructions execute at their original guest addresses.
 *   - 100% savestate-compatible with vanilla Citra 2104 (zero Boost serialize() layout changes).
 */
class MhxxFpsFixes {
public:
    static constexpr u64 MHXX_JP_TITLE_ID = 0x0004000000197100ull;

    // -------------------------------------------------------------------------
    // 3DS MHXX JP v1.4.0 verified virtual addresses (code.bin SHA256 6f66928e...)
    // -------------------------------------------------------------------------
    static constexpr VAddr G_SYS = 0x00D4BD4Cu;

    // Issue #23 core: atkstep (register-only entry + 3 vldr hooks + 4 epilogues)
    static constexpr VAddr FN_ATK_UPDATE = 0x0099BFDCu;      // push {r4-r8, lr}
    static constexpr VAddr FN_ATK_ENTER = 0x0099BFE0u;       // mov r4, r0
    static constexpr VAddr FN_ATK_LOAD_DELAY = 0x0099C070u;  // vldr s0, [r4, #0x5c]
    static constexpr VAddr FN_ATK_LOAD_OPEN_A = 0x0099C084u; // vldr s0, [r4, #0x60]
    static constexpr VAddr FN_ATK_DELAY_SUB = 0x0099C0FCu;   // vsub.f32 s0, s0, s2
    static constexpr VAddr FN_ATK_LOAD_OPEN_B = 0x0099C110u; // vldr s2, [r4, #0x60]
    static constexpr VAddr FN_ATK_EXIT_0 = 0x0099C040u;      // pop {r4-r8, pc}
    static constexpr VAddr FN_ATK_EXIT_1 = 0x0099C0CCu;      // pop {r4-r8, pc}
    static constexpr VAddr FN_ATK_EXIT_2 = 0x0099C0F8u;      // pop {r4-r8, pc}
    static constexpr VAddr FN_ATK_EXIT_3 = 0x0099C120u;      // pop {r4-r8, pc}

    // Issue #23 core: pushstep
    static constexpr VAddr FN_SPUSH_UPDATE = 0x009C9E00u;   // push {r3-fp, lr}
    static constexpr VAddr FN_SPUSH_MID = 0x009C9E0Cu;      // mov r0, r4 (after sHitPush::clear)
    static constexpr VAddr FN_SPUSH_EPILOGUE = 0x009C9F38u; // pop {r3-fp, pc}

    // Issue #23 core: poslock (Khezu wall-cling hold above 60 FPS)
    static constexpr VAddr FN_POSLOCK_LOAD = 0x008B5800u; // vldr s0, [pc, #8] (1.0f -> [en+0x1020])

    // Issue #23 core: shellstep (W04 bowgun pierce + W10 bow pierce + shared move helpers)
    static constexpr VAddr FN_W04_HIT = 0x004FF634u;          // add r1, r1, #1 (SH_HITS++)
    static constexpr VAddr FN_W04_AGE = 0x0050035Cu;          // vmov.f32 s0, s16 (before bl 0xA56EF8)
    static constexpr VAddr FN_W04_CRIT_AGE = 0x005033C4u;     // vldr s1, [r0, #0x3fc]
    static constexpr VAddr FN_W10_HIT_PIERCE = 0x0050AC74u;   // mov r1, #0 (after AR_SLOW write)
    static constexpr VAddr FN_W10_HIT_HEAVY = 0x0050ADC8u;    // ldr r0, [r5, #0x270] (after AR_SLOW)
    static constexpr VAddr FN_W10_AGE = 0x0050A9BCu;          // vmov.f32 s0, s17 (before bl 0xA56EF8)
    static constexpr VAddr FN_W10_REARM_HEAVY = 0x0050B068u;  // vmov.f32 s0, s17 (1.0f -> AR_REARM)
    static constexpr VAddr FN_W10_REARM_PIERCE = 0x0050B1D8u; // vmov.f32 s0, s17 (1.0f -> AR_REARM)
    static constexpr VAddr FN_W10_SLOWDOWN = 0x0050B284u;     // vldr s0, [pc, #0x54] (0.7f)
    static constexpr VAddr FN_W10_CRIT_AGE = 0x00509074u;     // vldr s0, [sl, #0x3fc]
    static constexpr VAddr FN_SHELL_MOVE_1 = 0x001E31F4u;     // vldr s0, [r0, #0x1c]
    static constexpr VAddr FN_SHELL_MOVE_2 = 0x001E3B50u;     // vmul.f32 s0, s16, s0

    // Frame limiter precise sleep
    static constexpr VAddr FN_LIMITER_CMP = 0x0088E5A0u;        // cmp r0, #0x40000000
    static constexpr VAddr FN_LIMITER_SLEEP_CALL = 0x0088E5CCu; // bl #0x12ddbc (svcSleepThread)
    static constexpr VAddr FN_LIMITER_SPIN_CHECK = 0x0088E5D0u; // vldr s0, [r6, #0x5c]

    // P0: combowin_pad (in 0x00319E50), combowin (in 0x0025C008), stageview (in 0x003D7F40)
    static constexpr VAddr FN_COMBOWIN_PAD_CMP = 0x00319F3Cu;   // cmp r0, #0
    static constexpr VAddr FN_COMBOWIN_PAD_STORE = 0x00319F50u; // str r8, [r4, #0xc]
    static constexpr VAddr FN_COMBOWIN_BEGIN = 0x0025C020u;     // ldr r1, [r4, #0x50]
    static constexpr VAddr FN_COMBOWIN_TICK = 0x0025C03Cu;      // vldr s1, [pc, #0x2e0] (1.0f)
    static constexpr VAddr FN_COMBOWIN_LOAD_0 = 0x0025C04Cu;    // ldrh r0, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_LOAD_1 = 0x0025C068u;    // ldrh r0, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_LOAD_2 = 0x0025C0D4u;    // ldrh r2, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_LOAD_3 = 0x0025C12Cu;    // ldrb r0, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_LOAD_4 = 0x0025C13Cu;    // ldrb r0, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_LOAD_5 = 0x0025C154u;    // ldrh r0, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_LOAD_6 = 0x0025C170u;    // ldrh r0, [r4, #4]
    static constexpr VAddr FN_COMBOWIN_END = 0x0025C214u;       // ldrb r0, [r4]
    static constexpr VAddr FN_STAGEVIEW_PUSH = 0x003D7FE4u;     // ldr r0, [r4]
    static constexpr VAddr FN_STAGEVIEW_SKIP_TARGET = 0x003D811Cu;

    // P1: emstall, hatestep, noticestep, emjump (code.bin)
    static constexpr VAddr FN_EMSTALL_1 = 0x008AD090u; // vmla.f32 s1, s16, s0
    static constexpr VAddr FN_EMSTALL_2 = 0x008AD0A0u; // vadd.f32 s0, s0, s16
    static constexpr VAddr FN_EMSTALL_3 = 0x008AD220u; // vadd.f32 s0, s0, s16

    static constexpr VAddr FN_HATE = 0x008F1544u;          // push {r4-fp, lr}
    static constexpr VAddr FN_HATE_ENTER = 0x008F1548u;    // mov r4, r0
    static constexpr VAddr FN_HATE_STEP_0 = 0x008F17D8u;   // vldr s1, [r4, #0x1c]
    static constexpr VAddr FN_HATE_STEP_1 = 0x008F18D8u;   // vldr s1, [r4, #0x1c]
    static constexpr VAddr FN_HATE_STEP_2 = 0x008F1A10u;   // vldr s1, [r4, #0x1c]
    static constexpr VAddr FN_HATE_EPILOGUE = 0x008F1A74u; // pop {r4-fp, pc}

    static constexpr VAddr FN_NOTICE = 0x008ADA98u;          // push {r4-fp, lr}
    static constexpr VAddr FN_NOTICE_ENTER = 0x008ADA9Cu;    // add r6, r0, #0x1000
    static constexpr VAddr FN_NOTICE_STEP_0 = 0x008ADE10u;   // vldr s1, [r7, #0x1c]
    static constexpr VAddr FN_NOTICE_STEP_1 = 0x008ADFB0u;   // vldr s1, [r7, #0x1c]
    static constexpr VAddr FN_NOTICE_EPILOGUE = 0x008AE01Cu; // pop {r4-fp, pc}

    static constexpr VAddr FN_GROUND = 0x008BB8ACu;         // add r0, r0, #0x1000
    static constexpr VAddr FN_GROUND_CLAMP = 0x008BB8DCu;   // vmrs apsr_nzcv, fpscr
    static constexpr VAddr FN_MOVE = 0x008AE2B0u;           // add r3, r0, #0x1000
    static constexpr VAddr FN_MOVE_ENTER = 0x008AE2BCu;     // ldr r1, [r3, #0xa8]
    static constexpr VAddr FN_MOVE_ACC_SCALE = 0x008AE890u; // vmul.f32 s1, s1, s2
    static constexpr VAddr FN_MOVE_VEL_STEP = 0x008AE2D0u;  // ldr r0, [r3, #0xa8]

    // P2: mashrate, buffcycle, ballista, plcarry
    static constexpr VAddr FN_MASH = 0x00A5CFFCu;             // local player mash check leaf
    static constexpr VAddr FN_BUFFCYCLE_RELOAD = 0x004E22F4u; // mov fp, #0x14
    static constexpr VAddr FN_BUFFCYCLE_TICK_0 = 0x004E230Cu; // sub r0, r0, #1 (slot 0)
    static constexpr VAddr FN_BUFFCYCLE_TICK_1 = 0x004E23A0u; // sub r0, r0, #1 (slot 1)
    static constexpr VAddr FN_BALLISTA_ADD = 0x0032A884u;     // vadd.f32 s1, s1, s0
    static constexpr VAddr FN_PLCARRY_1 = 0x002DEAA0u;        // vldr s17, [pc, #0x164] (2.5f)
    static constexpr VAddr FN_PLCARRY_2 = 0x005A1A64u;        // vldr s17, [pc, #0x134] (2.5f)

    // CRO caller LR offsets for code.bin emjump hooks
    static constexpr u32 RO_EM010_BL_HOP_OFF = 0xAFCCu;
    static constexpr u32 RO_EM010_ORIG_BL = 0xEBFFD590u;
    static constexpr u32 RO_EM010_LR_HOP_MOVE = 0xAFD0u; // Plesioth 6:14 hop move return addr
    static constexpr u32 RO_EM069_BL_LIFT_OFF = 0x6ED4u;
    static constexpr u32 RO_EM069_ORIG_BL = 0xEBFFE542u;
    static constexpr u32 RO_EM069_LR_LIFT_MOVE = 0x6ED8u; // Seltas Queen 7:58 lift return addr

    // -------------------------------------------------------------------------
    // Expected original instruction words at each hooked site (version guard)
    // -------------------------------------------------------------------------
    static constexpr u32 ORIG_ATK_WORD0 = 0xE92D41F0u;       // push {r4, r5, r6, r7, r8, lr}
    static constexpr u32 ORIG_ATK_WORD1 = 0xE1A04000u;       // mov  r4, r0
    static constexpr u32 ORIG_ATK_LOAD_DELAY = 0xED940A17u;  // vldr s0, [r4, #0x5c]
    static constexpr u32 ORIG_ATK_LOAD_OPEN_A = 0xED940A18u; // vldr s0, [r4, #0x60]
    static constexpr u32 ORIG_ATK_LOAD_OPEN_B = 0xED941A18u; // vldr s2, [r4, #0x60]
    static constexpr u32 ORIG_ATK_POP = 0xE8BD81F0u;         // pop  {r4, r5, r6, r7, r8, pc}

    static constexpr u32 ORIG_SPUSH_WORD0 = 0xE92D4FF8u;    // push {r3-fp, lr}
    static constexpr u32 ORIG_SPUSH_MID_WORD = 0xE1A00004u; // mov  r0, r4
    static constexpr u32 ORIG_SPUSH_POP_WORD = 0xE8BD8FF8u; // pop  {r3-fp, pc}

    static constexpr u32 ORIG_POSLOCK_WORD0 = 0xED9F0A02u; // vldr s0, [pc, #8]
    static constexpr u32 ORIG_POSLOCK_WORD1 = 0xE2800A01u; // add  r0, r0, #0x1000
    static constexpr u32 ORIG_POSLOCK_WORD2 = 0xED800A08u; // vstr s0, [r0, #0x20]
    static constexpr u32 ORIG_POSLOCK_WORD3 = 0xE12FFF1Eu; // bx   lr

    static constexpr u32 ORIG_W04_HIT_WORD = 0xE2811001u;        // add  r1, r1, #1
    static constexpr u32 ORIG_W04_AGE_WORD = 0xEEB00A48u;        // vmov.f32 s0, s16
    static constexpr u32 ORIG_W04_CRIT_AGE_WORD = 0xEDD00AFFu;   // vldr s1, [r0, #0x3fc]
    static constexpr u32 ORIG_W10_HIT_PIERCE_WORD = 0xE3A01000u; // mov  r1, #0
    static constexpr u32 ORIG_W10_HIT_HEAVY_WORD = 0xE5950270u;  // ldr  r0, [r5, #0x270]
    static constexpr u32 ORIG_W10_AGE_WORD = 0xEEB00A68u;        // vmov.f32 s0, s17
    static constexpr u32 ORIG_W10_REARM_WORD = 0xEEB00A68u;      // vmov.f32 s0, s17
    static constexpr u32 ORIG_W10_SLOWDOWN_WORD = 0xED9F0A15u;   // vldr s0, [pc, #0x54]
    static constexpr u32 ORIG_W10_CRIT_AGE_WORD = 0xED9A0AFFu;   // vldr s0, [sl, #0x3fc]
    static constexpr u32 ORIG_SHELL_MOVE_1_WORD = 0xED900A07u;   // vldr s0, [r0, #0x1c]
    static constexpr u32 ORIG_SHELL_MOVE_2_WORD = 0xEE280A00u;   // vmul.f32 s0, s16, s0

    static constexpr u32 ORIG_LIMITER_WORD0 = 0xE3500101u;      // cmp  r0, #0x40000000
    static constexpr u32 ORIG_LIMITER_WORD1 = 0xBA000009u;      // blt  #0x88e5d0
    static constexpr u32 ORIG_LIMITER_SLEEP_WORD = 0xEBE27DFAu; // bl   #0x12ddbc

    static constexpr u32 ORIG_COMBOWIN_PAD_CMP_WORD = 0xE3500000u; // cmp  r0, #0
    static constexpr u32 ORIG_COMBOWIN_PAD_BEQ_WORD = 0x0A000002u; // beq  #0x319f50
    static constexpr u32 ORIG_COMBOWIN_PAD_STORE_W0 = 0xE584800Cu; // str  r8, [r4, #0xc]
    static constexpr u32 ORIG_COMBOWIN_PAD_STORE_W1 = 0xE5849008u; // str  sb, [r4, #8]
    static constexpr u32 ORIG_COMBOWIN_BEGIN_WORD = 0xE5941050u;   // ldr  r1, [r4, #0x50]
    static constexpr u32 ORIG_COMBOWIN_TICK_WORD = 0xEDDF0AB8u;    // vldr s1, [pc, #0x2e0]
    static constexpr u32 ORIG_COMBOWIN_LOAD_H_R0 = 0xE1D400B4u;    // ldrh r0, [r4, #4]
    static constexpr u32 ORIG_COMBOWIN_LOAD_H_R2 = 0xE1D420B4u;    // ldrh r2, [r4, #4]
    static constexpr u32 ORIG_COMBOWIN_LOAD_B_R0 = 0xE5D40004u;    // ldrb r0, [r4, #4]
    static constexpr u32 ORIG_COMBOWIN_END_WORD = 0xE5D40000u;     // ldrb r0, [r4]
    static constexpr u32 ORIG_STAGEVIEW_PUSH_WORD = 0xE5940000u;   // ldr  r0, [r4]

    static constexpr u32 ORIG_EMSTALL_1_WORD = 0xEE480A00u; // vmla.f32 s1, s16, s0
    static constexpr u32 ORIG_EMSTALL_2_WORD = 0xEE300A08u; // vadd.f32 s0, s0, s16
    static constexpr u32 ORIG_EMSTALL_3_WORD = 0xEE300A08u; // vadd.f32 s0, s0, s16

    static constexpr u32 ORIG_HATE_WORD0 = 0xE92D4FF0u;       // push {r4-fp, lr}
    static constexpr u32 ORIG_HATE_WORD1 = 0xE1A04000u;       // mov  r4, r0
    static constexpr u32 ORIG_HATE_STEP_WORD = 0xEDD40A07u;   // vldr s1, [r4, #0x1c]
    static constexpr u32 ORIG_HATE_POP_WORD = 0xE8BD8FF0u;    // pop  {r4-fp, pc}
    static constexpr u32 ORIG_NOTICE_WORD0 = 0xE92D4FF0u;     // push {r4-fp, lr}
    static constexpr u32 ORIG_NOTICE_WORD1 = 0xE2806A01u;     // add  r6, r0, #0x1000
    static constexpr u32 ORIG_NOTICE_STEP_WORD = 0xEDD70A07u; // vldr s1, [r7, #0x1c]
    static constexpr u32 ORIG_NOTICE_POP_WORD = 0xE8BD8FF0u;  // pop  {r4-fp, pc}

    static constexpr u32 ORIG_GROUND_WORD0 = 0xE2800A01u;      // add  r0, r0, #0x1000
    static constexpr u32 ORIG_GROUND_WORD1 = 0xE59000A8u;      // ldr  r0, [r0, #0xa8]
    static constexpr u32 ORIG_GROUND_CLAMP_WORD = 0xEEF1FA10u; // vmrs apsr_nzcv, fpscr
    static constexpr u32 ORIG_GROUND_VSTR_WORD = 0x9DC00A11u;  // vstrls s1, [r0, #0x44]
    static constexpr u32 ORIG_MOVE_WORD0 = 0xE2803A01u;        // add  r3, r0, #0x1000
    static constexpr u32 ORIG_MOVE_WORD1 = 0xE52DE004u;        // str  lr, [sp, #-4]!
    static constexpr u32 ORIG_MOVE_ENTER_WORD = 0xE59310A8u;   // ldr  r1, [r3, #0xa8]
    static constexpr u32 ORIG_MOVE_ACC_WORD = 0xEE600A81u;     // vmul.f32 s1, s1, s2
    static constexpr u32 ORIG_MOVE_VEL_WORD = 0xE59300A8u;     // ldr  r0, [r3, #0xa8]

    static constexpr u32 ORIG_MASH_WORD0 = 0xE2800A01u;            // add  r0, r0, #0x1000
    static constexpr u32 ORIG_MASH_WORD1 = 0xE5D0104Cu;            // ldrb r1, [r0, #0x4c]
    static constexpr u32 ORIG_BUFFCYCLE_RELOAD_WORD = 0xE3A0B014u; // mov  fp, #0x14
    static constexpr u32 ORIG_BUFFCYCLE_TICK_WORD = 0xE2400001u;   // sub  r0, r0, #1
    static constexpr u32 ORIG_BALLISTA_ADD_WORD = 0xEE700A80u;     // vadd.f32 s1, s1, s0
    static constexpr u32 ORIG_PLCARRY_1_WORD = 0xEDDF8A59u;        // vldr s17, [pc, #0x164]
    static constexpr u32 ORIG_PLCARRY_2_WORD = 0xEDDF8A4Du;        // vldr s17, [pc, #0x134]

    // -------------------------------------------------------------------------
    // Private SVC immediates intercepted before 3DS kernel SVC dispatch.
    // Every distinct hook address has its own SVC immediate so HandleSvc always
    // sets the exact next PC without depending on JIT/interpreter PC conventions.
    // -------------------------------------------------------------------------
    static constexpr u32 SVC_FIRST = 0x00F0u;

    // Issue #23 core
    static constexpr u32 SVC_ATK_ENTER = 0x00F0u;
    static constexpr u32 SVC_ATK_LOAD_DELAY = 0x00F1u;
    static constexpr u32 SVC_ATK_LOAD_OPEN_A = 0x00F2u;
    static constexpr u32 SVC_ATK_LOAD_OPEN_B = 0x00F3u;
    static constexpr u32 SVC_ATK_EXIT = 0x00F4u;
    static constexpr u32 SVC_PUSH_MID = 0x00F5u;
    static constexpr u32 SVC_POSLOCK = 0x00F6u;

    // Shellstep (W04 + W10 + shared move helpers)
    static constexpr u32 SVC_W04_HIT = 0x00F7u;
    static constexpr u32 SVC_W04_AGE = 0x00F8u;
    static constexpr u32 SVC_W04_CRIT_AGE = 0x00F9u;
    static constexpr u32 SVC_W10_HIT_PIERCE = 0x00FAu;
    static constexpr u32 SVC_W10_HIT_HEAVY = 0x00FBu;
    static constexpr u32 SVC_W10_AGE = 0x00FCu;
    static constexpr u32 SVC_W10_REARM_HEAVY = 0x00FDu;
    static constexpr u32 SVC_W10_REARM_PIERCE = 0x00FEu;
    static constexpr u32 SVC_W10_SLOWDOWN = 0x00FFu;
    static constexpr u32 SVC_W10_CRIT_AGE = 0x0100u;
    static constexpr u32 SVC_SHELL_MOVE_1 = 0x0101u;
    static constexpr u32 SVC_SHELL_MOVE_2 = 0x0102u;

    // Frame limiter precise sleep
    static constexpr u32 SVC_LIMITER_SLEEP = 0x0103u;

    // P0: combowin_pad, combowin, stageview
    static constexpr u32 SVC_COMBOWIN_PAD = 0x0104u;
    static constexpr u32 SVC_COMBOWIN_BEGIN = 0x0105u;
    static constexpr u32 SVC_COMBOWIN_TICK = 0x0106u;
    static constexpr u32 SVC_COMBOWIN_LOAD_0 = 0x0107u;
    static constexpr u32 SVC_COMBOWIN_LOAD_1 = 0x0108u;
    static constexpr u32 SVC_COMBOWIN_LOAD_2 = 0x0109u;
    static constexpr u32 SVC_COMBOWIN_LOAD_3 = 0x010Au;
    static constexpr u32 SVC_COMBOWIN_LOAD_4 = 0x010Bu;
    static constexpr u32 SVC_COMBOWIN_LOAD_5 = 0x010Cu;
    static constexpr u32 SVC_COMBOWIN_LOAD_6 = 0x010Du;
    static constexpr u32 SVC_COMBOWIN_END = 0x010Eu;
    static constexpr u32 SVC_STAGEVIEW_PUSH = 0x010Fu;

    // P1: emstall, hatestep, noticestep, emjump (code.bin)
    static constexpr u32 SVC_EMSTALL_1 = 0x0110u;
    static constexpr u32 SVC_EMSTALL_2 = 0x0111u;
    static constexpr u32 SVC_EMSTALL_3 = 0x0112u;
    static constexpr u32 SVC_HATE_ENTER = 0x0113u;
    static constexpr u32 SVC_HATE_STEP_0 = 0x0114u;
    static constexpr u32 SVC_HATE_STEP_1 = 0x0115u;
    static constexpr u32 SVC_HATE_STEP_2 = 0x0116u;
    static constexpr u32 SVC_NOTICE_ENTER = 0x0117u;
    static constexpr u32 SVC_NOTICE_STEP_0 = 0x0118u;
    static constexpr u32 SVC_NOTICE_STEP_1 = 0x0119u;
    static constexpr u32 SVC_GROUND_ENTER = 0x011Au;
    static constexpr u32 SVC_GROUND_CLAMP = 0x011Bu;
    static constexpr u32 SVC_MOVE_ENTER = 0x011Cu;
    static constexpr u32 SVC_MOVE_ACC_SCALE = 0x011Du;
    static constexpr u32 SVC_MOVE_VEL_STEP = 0x011Eu;

    // P2: mashrate, buffcycle, ballista, plcarry
    static constexpr u32 SVC_MASH = 0x011Fu;
    static constexpr u32 SVC_BUFFCYCLE_RELOAD = 0x0120u;
    static constexpr u32 SVC_BUFFCYCLE_TICK_0 = 0x0121u;
    static constexpr u32 SVC_BUFFCYCLE_TICK_1 = 0x0122u;
    static constexpr u32 SVC_BALLISTA_ADD = 0x0123u;
    static constexpr u32 SVC_PLCARRY_1 = 0x0124u;
    static constexpr u32 SVC_PLCARRY_2 = 0x0125u;

    static constexpr u32 SVC_CRO_BASE = 0x0140u;
    static constexpr std::size_t CRO_SPEC_COUNT = 32;

    // Frame limiter precise-sleep tuning (Citra wakes svcSleepThread at exact CoreTiming ticks)
    static constexpr float LIMITER_MAX_SLEEP_MS = 200.0f;
    static constexpr s64 LIMITER_SPIN_MARGIN_NS = 5'000;
    static constexpr s64 LIMITER_MIN_SLEEP_NS = 10'000;

    // -------------------------------------------------------------------------
    // Verified 3DS MHXX JP v1.4.0 struct offsets
    // -------------------------------------------------------------------------
    static constexpr u32 SYS_STEP = 0x5Cu;

    // Common entity fields (uPlayer / uEnemy / uOtomo / uShell)
    static constexpr u32 ENT_STEP = 0x1Cu;
    static constexpr u32 OWN_MFRAME = 0x298u;
    static constexpr u32 OWN_SPEED = 0x2A4u;

    // MhHitAtk
    static constexpr u32 AT_ALIVE = 0x05u;
    static constexpr u32 AT_OWNER = 0x0Cu;
    static constexpr u32 AT_VIA = 0x10u;
    static constexpr u32 AT_FLAGS = 0x31u;
    static constexpr u32 AT_DELAY = 0x5Cu;
    static constexpr u32 AT_OPEN = 0x60u;
    static constexpr u32 AT_KIND = 0x6Du;

    // uPlayer input fields
    static constexpr u32 PL_LOCAL = 0x104Cu;     // uPlayer: bit 0 = local player
    static constexpr u32 PL_HELD = 0x1074u;      // uPlayer: u16 held buttons
    static constexpr u32 PL_REL = 0x1076u;       // uPlayer: u16 released buttons
    static constexpr u32 PL_NEW = 0x1078u;       // uPlayer: u16 newly pressed buttons
    static constexpr u32 PL_STATE = 0x107Cu;     // uPlayer: u32 held buttons + stick dirs
    static constexpr u32 PL_STATE_REL = 0x1080u; // uPlayer: u32 released buttons + stick dirs
    static constexpr u32 PL_STATE_NEW = 0x1084u; // uPlayer: u32 newly pressed buttons + stick dirs
    static constexpr u32 PL_FLAGS = 0x10C4u;     // uPlayer: combo window flags
    static constexpr u32 PL_COMBO_CD = 0x10C8u;  // uPlayer: f32 combo window countdown

    // uEnemy fields
    static constexpr u32 EN_HOLD = 0x1020u;        // uEnemy: f32 root-motion position hold timer
    static constexpr u32 EN_STATUS = 0x10A8u;      // uEnemy -> status block ptr
    static constexpr u32 ST_VEL = 0x10u;           // status: vec3 velocity (+0x14 = y)
    static constexpr u32 ST_ACC = 0x20u;           // status: vec3 accel (+0x24 = y)
    static constexpr u32 ST_POS = 0x40u;           // status: vec3 position (+0x44 = y)
    static constexpr u32 ST_NOTICE_RESET = 0x2BCu; // status: u8 noticing meter reset flag

    // uShellPlw04_000 / uShellPlw10_000
    static constexpr u32 SH_STEP = 0x1Cu;
    static constexpr u32 SH_POS = 0x40u;
    static constexpr u32 SH_AGE = 0xFFCu;
    static constexpr u32 SH_AGE_WAS = 0x1000u;
    static constexpr u32 SH_HITS = 0x1258u;  // u8 on 3DS
    static constexpr u32 AR_VEL = 0xCB8u;    // f32[3]
    static constexpr u32 AR_SLOW = 0x1264u;  // f32
    static constexpr u32 AR_REARM = 0x108Cu; // f32 (embedded atk0 + 0x5C)

    // Pad & mash bit masks (3DS MHXX)
    static constexpr u16 PAD_R = 0x0040u;
    static constexpr u16 PAD_FACE = 0x01B0u;
    static constexpr u16 PAD_XA = 0x0120u;
    static constexpr u32 MASH_BITS = 0x00FF05F0u;
    static constexpr u32 BUFFCYCLE_UNIT = 65536u;

    struct CodeSignature {
        VAddr addr;
        u32 word;
    };

    struct AttackWindow {
        float delay{};
        float open{};
    };

    /// Strictly read-only guest memory interface for production hooks and unit tests.
    /// Zero Write* methods exist: SVCs must never mutate guest RAM or stack directly.
    class ReadOnlyMemoryView {
    public:
        virtual ~ReadOnlyMemoryView() = default;
        virtual bool IsReadable(VAddr addr, std::size_t size) const = 0;
        virtual u8 Read8(VAddr addr) const = 0;
        virtual u16 Read16(VAddr addr) const = 0;
        virtual u32 Read32(VAddr addr) const = 0;
    };

    enum class HateStepAction : u8 {
        Bypass = 0,
        Skip,
        RunWith2,
    };

    struct ActiveHop {
        u32 st{};
        float step{};
        float t{};
        float v{};
        float a{};
        float y0{};
    };

    MhxxFpsFixes();
    ~MhxxFpsFixes() = default;

    /// Returns the union of all verified gameplay code.bin signature words for MHXX JP v1.4.0.
    static const std::vector<CodeSignature>& GetCodeSignatures();

    /// Returns the decoupled frame-limiter signature words for MHXX JP v1.4.0.
    static const std::vector<CodeSignature>& GetLimiterSignatures();

    /// Resets runtime state and activates each matching feature group for MHXX JP v1.4.0.
    void OnGameLoaded(u64 title_id, Memory::MemorySystem& memory);
    void OnGameLoaded(u64 title_id, const ReadOnlyMemoryView& memory);

    /// Registers virtual CRO hooks when LDR::RO loads a known MHXX monster module.
    void OnCroLoaded(std::string_view module_name, VAddr base_vaddr, Memory::MemorySystem& memory);
    void OnCroLoaded(std::string_view module_name, VAddr base_vaddr,
                     const ReadOnlyMemoryView& memory);

    /// Removes virtual CRO hooks when LDR::RO unloads a CRO module.
    void OnCroUnloaded(VAddr base_vaddr);

    /// Clears all dynamic CRO hooks (called on LDR::RO Shutdown / Reset).
    /// Returns true if any active CRO hook or base tracking was cleared.
    bool ClearCroHooks();

    /// Increments the emulated frame counter (called once per top-screen swap).
    void OnFrame();

    /// Deactivates any hook group whose guest code was modified (e.g. by a 3GX plugin).
    /// Returns true if any active hook state changed (caller should invalidate all CPU caches).
    bool CheckGuestCodeModified(Memory::MemorySystem& memory);
    bool CheckGuestCodeModified(const ReadOnlyMemoryView& memory);

    /// Disables hooks and clears all runtime tracking tables.
    void Reset();

    [[nodiscard]] bool IsActive() const {
        return active || limiter_sleep_active;
    }

    [[nodiscard]] bool IsGameplayActive() const {
        return active;
    }

    [[nodiscard]] bool IsAtkStepEnabled() const {
        return atkstep_group_active && atkstep_enabled;
    }

    [[nodiscard]] bool IsPushStepEnabled() const {
        return pushstep_group_active && pushstep_enabled;
    }

    [[nodiscard]] bool IsPosLockEnabled() const {
        return poslock_group_active && poslock_enabled;
    }

    [[nodiscard]] bool IsShellStepEnabled() const {
        return shellstep_group_active && shellstep_enabled;
    }

    [[nodiscard]] bool IsLimiterSleepEnabled() const {
        return limiter_sleep_active && limiter_sleep_enabled;
    }

    [[nodiscard]] std::size_t ActiveCroHookCount() const {
        return active_cro_hooks.size();
    }

    [[nodiscard]] VAddr GetLoadedRoEm010Base() const {
        return cro_roEm010_base;
    }

    [[nodiscard]] VAddr GetLoadedRoEm069Base() const {
        return cro_roEm069_base;
    }

    [[nodiscard]] static std::optional<s64> ComputeLimiterSleepNs(float remaining_ms);
    void ApplyLimiterSleep(u32 r0_bits, u32 cpsr, u32& out_r0, u32& out_r1, u32& out_cpsr,
                           VAddr& out_pc) const;

    /**
     * Virtual instruction fetch hook for Dynarmic/DynCom.
     * Returns an override SVC instruction word for hooked code.bin/CRO sites,
     * or std::nullopt to fall back to normal guest memory fetch.
     * Never maps or returns instructions for unmapped virtual ranges (< 0x00100000).
     */
    [[nodiscard]] std::optional<u32> ReadCode(VAddr vaddr) const;

    /**
     * Handles private hook SVCs (0x00F0..0x017F).
     * Returns true if the SVC was consumed by MhxxFpsFixes (caller must not forward to kernel).
     */
    bool HandleSvc(u32 swi, ARM_Interface& cpu, Memory::MemorySystem& memory);
    bool HandleSvc(u32 swi, ARM_Interface& cpu, const ReadOnlyMemoryView& mem);

    // -------------------------------------------------------------------------
    // Pure math helpers & register-only hook logic exposed for deterministic tests
    // -------------------------------------------------------------------------
    [[nodiscard]] static AttackWindow ComputeAttackWindow(AttackWindow w, float step, float speed,
                                                          float motion_frame, bool is_hunter_weapon,
                                                          bool is_monster_attack,
                                                          bool force_grid = false);
    [[nodiscard]] static float ComputePositionHold(float system_step, float entity_step);

    // Issue #23 core: atkstep, pushstep, poslock, shellstep (all strictly read-only)
    bool ApplyAtkPre(u32 at, const ReadOnlyMemoryView& mem);
    void ResolveAtkDelayLoad(u32 at, const ReadOnlyMemoryView& mem, float& out_delay,
                             bool& out_force_zero_crossing);
    [[nodiscard]] float ResolveAtkOpenLoad(u32 at, const ReadOnlyMemoryView& mem);
    void ApplyAtkPost(u32 at, const ReadOnlyMemoryView& mem);
    void SetAtkStepGridForTesting(bool grid) {
        atkstep_grid = grid;
    }

    [[nodiscard]] bool ShouldRunPushPass(const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ApplyPosLock(u32 en, const ReadOnlyMemoryView& mem) const;

    void ApplyW04Hit(u32 shell, const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ComputeW04AgeScale(u32 shell, const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ComputeShellCritAge(u32 shell, const ReadOnlyMemoryView& mem) const;
    void ApplyW10Hit(u32 shell, const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ComputeW10AgeScale(u32 shell, const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ComputeW10RearmWait(u32 shell, float default_wait,
                                            const ReadOnlyMemoryView& mem);
    void ObserveW10Slowdown(u32 shell, float factor);
    [[nodiscard]] float ConsumeShellMoveStep(u32 shell, float base_dt);

    // P0: combowin_pad, combowin & stageview
    void ApplyCombowinPad(u32 pl, u32& io_held32, u32& io_rel32, u32& io_new32,
                          const ReadOnlyMemoryView& mem);
    void ApplyCombowinBegin(u32 pl, const ReadOnlyMemoryView& mem);
    [[nodiscard]] u32 ResolveCombowinNewWord(u32 pl, u32 pad_addr, bool is_byte,
                                             const ReadOnlyMemoryView& mem) const;
    [[nodiscard]] float ComputeCombowinTick(const ReadOnlyMemoryView& mem) const;
    void ApplyCombowinEnd(u32 pl);
    void SetCombowinStrictForTesting(bool strict) {
        combowin_strict = strict;
    }
    void SetCombowinPadEnabledForTesting(bool enabled) {
        combowin_pad_enabled = enabled;
    }
    [[nodiscard]] bool ShouldSkipStageviewPush(u32 state_addr, const ReadOnlyMemoryView& mem) const;

    // P1: emstall, hatestep, emjump, emturn, emtimer
    [[nodiscard]] float ComputeEmstallScale(u32 en, const ReadOnlyMemoryView& mem) const;
    HateStepAction ApplyHateStepPre(u32 en, bool is_notice, const ReadOnlyMemoryView& mem,
                                    float& out_step);
    [[nodiscard]] float ComputeEmjumpPos(u32 status_base, int axis, float jerk,
                                         const ReadOnlyMemoryView& mem) const;
    [[nodiscard]] float ComputeEmjumpVel(u32 status_base, int axis, float jerk,
                                         const ReadOnlyMemoryView& mem) const;
    [[nodiscard]] float ComputeEmjumpAcc(u32 status_base, int axis, float jerk,
                                         const ReadOnlyMemoryView& mem) const;
    [[nodiscard]] float ComputeEmjumpLaunch(u32 status_base, u32 en, float v_in,
                                            const ReadOnlyMemoryView& mem) const;
    ActiveHop ApplyPlesiothHopPre(u32 en, const ReadOnlyMemoryView& mem);
    [[nodiscard]] static float ComputePlesiothHopClampY(const ActiveHop& hop, float ground_y);
    float ComputeEmturnDiv(u32 en, float a, float b, float half_step);
    float ComputeEmturnPerUpdate(u32 en, float a, float b, const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ComputeEmtimerSub(u32 en, float lhs, float rhs,
                                          const ReadOnlyMemoryView& mem) const;

    // P2: mashrate, buffcycle, ballista, plcarry
    u32 ApplyMashRate(u32 pl, const ReadOnlyMemoryView& mem);
    [[nodiscard]] u32 ComputeBuffcycleReload() const;
    [[nodiscard]] u32 ComputeBuffcycleTick(const ReadOnlyMemoryView& mem) const;
    float ComputeBallistaAimAdd(u32 pl, float aim, float add, const ReadOnlyMemoryView& mem);
    [[nodiscard]] float ComputePlcarryPush(u32 pl, const ReadOnlyMemoryView& mem) const;

private:
    static constexpr u32 MakeArmSvc(u32 imm24) {
        return 0xEF000000u | (imm24 & 0x00FFFFFFu);
    }

    static u32 ComputeArmCmpCpsr(u32 lhs, u32 rhs, u32 old_cpsr);
    static u32 ComputeVfpCompareCpsr(float lhs, float rhs, u32 old_cpsr, bool& out_ls_true);

    struct ActiveCroHook {
        VAddr vaddr{};
        VAddr cro_base{};
        u32 spec_index{};
    };

    void ClearState();
    void RecomputeActiveFlag();
    void RecomputeCroRange();
    [[nodiscard]] float ReadSystemStep(const ReadOnlyMemoryView& mem) const;
    [[nodiscard]] float EmjumpStepS(const ReadOnlyMemoryView& mem) const;
    float EmturnCarryFor(u32 en, float add, bool keep);
    float* BallistaCarryOf(u32 pl, bool make);

    static float ReadF32(const ReadOnlyMemoryView& mem, VAddr addr);
    static float GetFloatReg(const ARM_Interface& cpu, int index);
    static void SetFloatReg(ARM_Interface& cpu, int index, float value);

    int HeldSlot(u32 shell) const;
    int LastSlot(u32 shell) const;
    int ArrowSlot(u32 shell) const;

    // Aggregate active flags
    bool active{false};
    bool limiter_sleep_active{false};

    // Per-group signature verification status (independent per module)
    bool atkstep_group_active{false};
    bool pushstep_group_active{false};
    bool poslock_group_active{false};
    bool shellstep_group_active{false};
    bool combowin_pad_group_active{false};
    bool combowin_group_active{false};
    bool stageview_group_active{false};
    bool emstall_group_active{false};
    bool hatestep_group_active{false};
    bool noticestep_group_active{false};
    bool emjump_code_group_active{false};
    bool mashrate_group_active{false};
    bool buffcycle_group_active{false};
    bool ballista_group_active{false};
    bool plcarry_group_active{false};

    // Feature toggles (all enabled by default when MHXX JP v1.4.0 matches)
    bool atkstep_enabled{true};
    bool atkstep_grid{false};
    bool pushstep_enabled{true};
    bool poslock_enabled{true};
    bool shellstep_enabled{true};
    bool limiter_sleep_enabled{true};
    bool combowin_enabled{true};
    bool combowin_pad_enabled{true};
    bool combowin_strict{false};
    bool stageview_enabled{true};
    bool emstall_enabled{true};
    bool emjump_enabled{true};
    bool emturn_enabled{true};
    bool emtimer_enabled{true};
    bool hatestep_enabled{true};
    bool noticestep_enabled{true};
    bool mashrate_enabled{true};
    bool buffcycle_enabled{true};
    bool ballista_enabled{true};
    bool plcarry_enabled{true};

    // Emulated frame counter (starts at 1 so frame_counter - 1 never underflows)
    u64 frame_counter{1};

    // Dynamic CRO hook table
    std::vector<ActiveCroHook> active_cro_hooks;
    std::array<VAddr, CRO_SPEC_COUNT> cro_hook_vaddr{};
    VAddr cro_min_vaddr{0};
    VAddr cro_max_vaddr{0};
    VAddr cro_roEm010_base{0};
    VAddr cro_roEm069_base{0};

    // Upstream atkstep state (256-slot table, including register-staged delay/open overrides)
    static constexpr int ATK_SLOTS = 256;
    struct SeenAtk {
        u32 at{};
        float delay{};
        float open{};
        float pending_delay{};
        float pending_open{};
        bool has_pending_delay{};
        bool has_pending_open{};
        bool orig_delay_was_pos{};
    };
    std::array<SeenAtk, ATK_SLOTS> seen_atk{};
    u32 seen_atk_next{0};

    // Upstream pushstep state (step accumulator, matches upstream pushstep.c)
    float push_accum{0.0f};

    // Combowin_pad (#557) & combowin state (register-staged masked PL_NEW word)
    u32 combo_pad_last_pl{0};
    u16 combo_pad_last_real{0};
    u16 combo_pad_last_shown{0};
    u16 combo_pad_held_back{0};
    float combo_pad_waited{0.0f};
    u32 combo_pad_stop{0};

    u32 combo_last_pl{0};
    u16 combo_last_held{0};
    u16 combo_waiting{0};
    u16 combo_last_multi{0};
    u16 combo_leftover{0};
    float combo_waited{0.0f};
    bool combo_stop{false};
    u32 combo_active_pl{0};
    u16 combo_masked_word{0};

    // Hatestep / noticestep state
    static constexpr int HATE_SLOTS = 32;
    struct HateSlot {
        u32 en{};
        u64 seen{};
        float t{};
    };
    std::array<HateSlot, HATE_SLOTS> hate_slots{};
    std::array<HateSlot, HATE_SLOTS> notice_slots{};
    u32 active_hate_en{0};
    u32 active_notice_en{0};

    // Emjump Plesioth hop & Seltas Queen lift state (register-staged, zero guest writes)
    static constexpr int HOP_SLOTS = 4;
    struct HopSlot {
        u32 st{};
        float t{};
        float v{};
    };
    std::array<HopSlot, HOP_SLOTS> hop_slots{};
    ActiveHop active_plesioth_hop{};
    u32 seltas_lift_st{0};
    float seltas_lift_step{0.0f};

    // Emturn fractional carry state
    static constexpr int TURN_SLOTS = 8;
    struct TurnCarry {
        u32 en{};
        float frac{};
    };
    std::array<TurnCarry, TURN_SLOTS> turn_carry{};
    u32 turn_carry_next{0};

    // Mashrate state
    static constexpr int MASH_SLOTS = 4;
    struct MashSlot {
        u32 pl{};
        u32 state{};
        u64 update{};
        float t{};
        bool got{};
    };
    std::array<MashSlot, MASH_SLOTS> mash_slots{};

    // Ballista fractional carry state
    static constexpr int BALLISTA_SLOTS = 4;
    struct BallistaCarry {
        u32 pl{};
        float frac{};
    };
    std::array<BallistaCarry, BALLISTA_SLOTS> ballista_carry{};
    u32 ballista_carry_next{0};

    // Shellstep state (W04/W10, register-staged movement/rearm/slowdown overrides)
    static constexpr int MAX_HELD = 16;
    struct HeldShell {
        u32 shell{};
        float left{};
    };
    struct LastShell {
        u32 shell{};
        float age{};
    };
    struct ArrowState {
        u32 shell{};
        float since{};
        float slow_from{};
        float hit_at{};
        float after{};
        float after_slowed{};
        bool slowed{};
    };
    struct ActiveShellMove {
        u32 shell{};
        float keep{1.0f};
        float over_dt{0.0f};
    };
    struct PendingW10Rearm {
        u32 shell{};
        float step{};
    };
    struct PendingW10Slowdown {
        u32 shell{};
        float after{};
        float after_slowed{};
    };
    std::array<HeldShell, MAX_HELD> held_shells{};
    std::array<LastShell, MAX_HELD> last_shells{};
    std::array<ArrowState, MAX_HELD> arrows{};
    float arrow_factor{1.0f};
    ActiveShellMove active_shell_move{};
    PendingW10Rearm w10_rearm_pending{};
    PendingW10Slowdown w10_slowdown_pending{};
};

} // namespace Core
