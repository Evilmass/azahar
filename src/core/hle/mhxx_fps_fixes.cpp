// Copyright 2026 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include "common/logging/log.h"
#include "core/arm/arm_interface.h"
#include "core/hle/mhxx_fps_fixes.h"
#include "core/memory.h"

namespace Core {

namespace {

constexpr u8 KIND_HUNTER = 1;
constexpr u8 KIND_MONSTER = 2;
constexpr float SWITCH_STEP = 2.0f;
// Guard against tiny floating-point jitter below 2.0f at native 30 FPS.
constexpr float HIGH_FPS_MAX_STEP = 1.99f;
constexpr float HIGH_FPS_MAX_HALF_STEP = 0.995f;
constexpr float C30_FIRE_EPS = 0.01f;
constexpr float STOP_FRAMES = 2.0f;
constexpr float HIT_FLIGHT = 4.0f;
constexpr float EPS = 0.001f;
constexpr float COMBO_WAIT_STEP = 2.0f;
constexpr float BALLISTA_AIM_MAX = 100.0f;
constexpr u32 CPSR_THUMB_BIT = 1u << 5;

bool IsEnvEnabled(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

int PopCount16(u16 x) {
    int count = 0;
    while (x != 0u) {
        x &= static_cast<u16>(x - 1u);
        ++count;
    }
    return count;
}

/// Strictly read-only MemorySystem adapter: checks every page in [addr, addr + size).
class CitraReadOnlyMemoryView final : public MhxxFpsFixes::ReadOnlyMemoryView {
public:
    explicit CitraReadOnlyMemoryView(Memory::MemorySystem& memory_) : memory(memory_) {}

    bool IsReadable(VAddr addr, std::size_t size) const override {
        if (size == 0u) {
            return true;
        }
        const u64 end64 = static_cast<u64>(addr) + static_cast<u64>(size) - 1ull;
        if (end64 > 0xFFFFFFFFull) {
            return false;
        }
        const VAddr first_page = addr & ~Memory::CITRA_PAGE_MASK;
        const VAddr last_page = static_cast<VAddr>(end64) & ~Memory::CITRA_PAGE_MASK;
        for (VAddr page = first_page;; page += Memory::CITRA_PAGE_SIZE) {
            if (memory.GetPointer(page) == nullptr) {
                return false;
            }
            if (page == last_page) {
                break;
            }
        }
        return true;
    }

    u8 Read8(VAddr addr) const override {
        return memory.Read8(addr);
    }

    u16 Read16(VAddr addr) const override {
        return memory.Read16(addr);
    }

    u32 Read32(VAddr addr) const override {
        return memory.Read32(addr);
    }

private:
    Memory::MemorySystem& memory;
};

enum class CroHookKind : u8 {
    EmjumpPos,
    EmjumpVel,
    EmjumpAcc,
    EmjumpLaunch,
    EmturnDiv,
    EmturnPerUpdate,
    EmtimerSub,
};

struct CroHookSpec {
    std::string_view module_name;
    u32 offset;
    u32 orig_word;
    CroHookKind kind;
    u8 base_reg; // Status ptr (emjump) or monster ptr (emturn/emtimer)
    u8 dst_sreg; // Output VFP s-reg written before game's own vstr / consumer
    u8 lhs_sreg; // LHS VFP s-reg (emturn/emtimer)
    u8 rhs_sreg; // RHS VFP s-reg (emturn/emtimer)
    s8 axis;     // 0=x, 1=y, 2=z (emjump)
    float jerk;  // -0.2f or 0.0f (emjump)
};

// Verified 3DS MHXX JP v1.4.0 CRO mid-function hook table (32 specs across 6 monster CROs).
// All 27 emjump specs hook the arithmetic producer instruction immediately preceding the game's
// vstr so SVCs only update VFP registers and the game's own vstr writes guest memory.
// Plus roEm010 / roEm069 base addresses tracked for code.bin FN_GROUND / FN_MOVE LR checks.
constexpr std::array<CroHookSpec, MhxxFpsFixes::CRO_SPEC_COUNT> CRO_HOOK_SPECS{{
    // Uroktor (roEms040) 7:44 ground launch: vmul.f32 s0, s0, s1 -> +0x1400 vstr s0, [r0, #0x14]
    {"roEms040", 0x13FCu, 0xEE200A20u, CroHookKind::EmjumpLaunch, 0, 0, 0, 1, 1, 0.0f},

    // Arzuros / Lagombi / Volvidon (roEm060) Block 1: Volvidon body press rising
    {"roEm060", 0x9D18u, 0xEE300A20u, CroHookKind::EmjumpPos, 2, 0, 0, 0, 0, 0.0f},
    {"roEm060", 0x9D2Cu, 0xEE300A20u, CroHookKind::EmjumpPos, 0, 0, 0, 0, 1, -0.2f},
    {"roEm060", 0x9D40u, 0xEE300A20u, CroHookKind::EmjumpPos, 0, 0, 0, 0, 2, 0.0f},
    {"roEm060", 0x9D54u, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 0, 0.0f},
    {"roEm060", 0x9D68u, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 1, -0.2f},
    {"roEm060", 0x9D7Cu, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 2, 0.0f},
    {"roEm060", 0x9D8Cu, 0xEE300A28u, CroHookKind::EmjumpAcc, 0, 0, 0, 0, 1, -0.2f},

    // roEm060 Block 2: Volvidon body press falling
    {"roEm060", 0x9E0Cu, 0xEE300A20u, CroHookKind::EmjumpPos, 2, 0, 0, 0, 0, 0.0f},
    {"roEm060", 0x9E20u, 0xEE300A20u, CroHookKind::EmjumpPos, 0, 0, 0, 0, 1, -0.2f},
    {"roEm060", 0x9E34u, 0xEE300A20u, CroHookKind::EmjumpPos, 0, 0, 0, 0, 2, 0.0f},
    {"roEm060", 0x9E48u, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 0, 0.0f},
    {"roEm060", 0x9E5Cu, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 1, -0.2f},
    {"roEm060", 0x9E70u, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 2, 0.0f},
    {"roEm060", 0x9E80u, 0xEE300A28u, CroHookKind::EmjumpAcc, 0, 0, 0, 0, 1, -0.2f},

    // roEm060 Block 3: Bear hop 1 (vertical; dst_sreg = s1)
    {"roEm060", 0x9F6Cu, 0xEE700A81u, CroHookKind::EmjumpPos, 2, 1, 0, 0, 1, -0.2f},
    {"roEm060", 0x9F80u, 0xEE700A81u, CroHookKind::EmjumpVel, 0, 1, 0, 0, 1, -0.2f},
    {"roEm060", 0x9F90u, 0xEE700AA8u, CroHookKind::EmjumpAcc, 0, 1, 0, 0, 1, -0.2f},

    // roEm060 Block 4: Bear hop 2 (vertical)
    {"roEm060", 0x9FD8u, 0xEE300A20u, CroHookKind::EmjumpPos, 2, 0, 0, 0, 1, -0.2f},
    {"roEm060", 0x9FECu, 0xEE300A20u, CroHookKind::EmjumpVel, 0, 0, 0, 0, 1, -0.2f},
    {"roEm060", 0x9FFCu, 0xEE300A28u, CroHookKind::EmjumpAcc, 0, 0, 0, 0, 1, -0.2f},

    // Zinogre (roEm057) jump (no jerk, status ptr in r1; +0x60C4 only writes s1 before +0x60C8 vstr)
    {"roEm057", 0x606Cu, 0xEE300A20u, CroHookKind::EmjumpPos, 1, 0, 0, 0, 0, 0.0f},
    {"roEm057", 0x607Cu, 0xEE300A20u, CroHookKind::EmjumpPos, 1, 0, 0, 0, 1, 0.0f},
    {"roEm057", 0x608Cu, 0xEE300A20u, CroHookKind::EmjumpPos, 1, 0, 0, 0, 2, 0.0f},
    {"roEm057", 0x60A0u, 0xEE300A20u, CroHookKind::EmjumpVel, 1, 0, 0, 0, 0, 0.0f},
    {"roEm057", 0x60B0u, 0xEE300A20u, CroHookKind::EmjumpVel, 1, 0, 0, 0, 1, 0.0f},
    {"roEm057", 0x60C0u, 0xEE300A20u, CroHookKind::EmjumpVel, 1, 0, 0, 0, 2, 0.0f},

    // Duramboros (roEm055) 7:32 step-div turn: vdiv.f32 s1, s2, s0 (en = r4)
    {"roEm055", 0x4210u, 0xEEC10A00u, CroHookKind::EmturnDiv, 4, 1, 2, 0, 0, 0.0f},

    // Akantor (roEm033) 7:0 / 7:36 quarter turn: vdiv.f32 s2, s1, s0 (en = r4)
    {"roEm033", 0x2A20u, 0xEE801A80u, CroHookKind::EmturnPerUpdate, 4, 2, 1, 0, 0, 0.0f},

    // Duramboros (roEm055) 20-wait timer: vsub.f32 s1, s1, s2 (en = r4)
    {"roEm055", 0x9F34u, 0xEE700AC1u, CroHookKind::EmtimerSub, 4, 1, 1, 2, 0, 0.0f},

    // Duramboros (roEm055) 90-wait timer: vsub.f32 s0, s0, s1 (en = r5; r4 = r5 + 0x1000)
    {"roEm055", 0xB648u, 0xEE300A60u, CroHookKind::EmtimerSub, 5, 0, 0, 1, 0, 0.0f},

    // roEms004 staggered motion-resume delay: vsub.f32 s3, s2, s1 (en = r4)
    {"roEms004", 0x0E58u, 0xEE711A60u, CroHookKind::EmtimerSub, 4, 3, 2, 1, 0, 0.0f},
}};

using SigList = std::vector<MhxxFpsFixes::CodeSignature>;

const SigList& AtkStepSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_ATK_UPDATE, MhxxFpsFixes::ORIG_ATK_WORD0},
        {MhxxFpsFixes::FN_ATK_ENTER, MhxxFpsFixes::ORIG_ATK_WORD1},
        {MhxxFpsFixes::FN_ATK_LOAD_DELAY, MhxxFpsFixes::ORIG_ATK_LOAD_DELAY},
        {MhxxFpsFixes::FN_ATK_LOAD_OPEN_A, MhxxFpsFixes::ORIG_ATK_LOAD_OPEN_A},
        {MhxxFpsFixes::FN_ATK_LOAD_OPEN_B, MhxxFpsFixes::ORIG_ATK_LOAD_OPEN_B},
        {MhxxFpsFixes::FN_ATK_EXIT_0, MhxxFpsFixes::ORIG_ATK_POP},
        {MhxxFpsFixes::FN_ATK_EXIT_1, MhxxFpsFixes::ORIG_ATK_POP},
        {MhxxFpsFixes::FN_ATK_EXIT_2, MhxxFpsFixes::ORIG_ATK_POP},
        {MhxxFpsFixes::FN_ATK_EXIT_3, MhxxFpsFixes::ORIG_ATK_POP},
    };
    return sigs;
}

const SigList& PushStepSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_SPUSH_UPDATE, MhxxFpsFixes::ORIG_SPUSH_WORD0},
        {MhxxFpsFixes::FN_SPUSH_MID, MhxxFpsFixes::ORIG_SPUSH_MID_WORD},
        {MhxxFpsFixes::FN_SPUSH_EPILOGUE, MhxxFpsFixes::ORIG_SPUSH_POP_WORD},
    };
    return sigs;
}

const SigList& PosLockSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_POSLOCK_LOAD, MhxxFpsFixes::ORIG_POSLOCK_WORD0},
        {MhxxFpsFixes::FN_POSLOCK_LOAD + 4u, MhxxFpsFixes::ORIG_POSLOCK_WORD1},
        {MhxxFpsFixes::FN_POSLOCK_LOAD + 8u, MhxxFpsFixes::ORIG_POSLOCK_WORD2},
        {MhxxFpsFixes::FN_POSLOCK_LOAD + 12u, MhxxFpsFixes::ORIG_POSLOCK_WORD3},
    };
    return sigs;
}

const SigList& ShellStepSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_W04_HIT, MhxxFpsFixes::ORIG_W04_HIT_WORD},
        {MhxxFpsFixes::FN_W04_AGE, MhxxFpsFixes::ORIG_W04_AGE_WORD},
        {MhxxFpsFixes::FN_W04_CRIT_AGE, MhxxFpsFixes::ORIG_W04_CRIT_AGE_WORD},
        {MhxxFpsFixes::FN_W10_HIT_PIERCE, MhxxFpsFixes::ORIG_W10_HIT_PIERCE_WORD},
        {MhxxFpsFixes::FN_W10_HIT_HEAVY, MhxxFpsFixes::ORIG_W10_HIT_HEAVY_WORD},
        {MhxxFpsFixes::FN_W10_AGE, MhxxFpsFixes::ORIG_W10_AGE_WORD},
        {MhxxFpsFixes::FN_W10_REARM_HEAVY, MhxxFpsFixes::ORIG_W10_REARM_WORD},
        {MhxxFpsFixes::FN_W10_REARM_PIERCE, MhxxFpsFixes::ORIG_W10_REARM_WORD},
        {MhxxFpsFixes::FN_W10_SLOWDOWN, MhxxFpsFixes::ORIG_W10_SLOWDOWN_WORD},
        {MhxxFpsFixes::FN_W10_CRIT_AGE, MhxxFpsFixes::ORIG_W10_CRIT_AGE_WORD},
        {MhxxFpsFixes::FN_SHELL_MOVE_1, MhxxFpsFixes::ORIG_SHELL_MOVE_1_WORD},
        {MhxxFpsFixes::FN_SHELL_MOVE_2, MhxxFpsFixes::ORIG_SHELL_MOVE_2_WORD},
    };
    return sigs;
}

const SigList& CombowinPadSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_COMBOWIN_PAD_CMP, MhxxFpsFixes::ORIG_COMBOWIN_PAD_CMP_WORD},
        {MhxxFpsFixes::FN_COMBOWIN_PAD_CMP + 4u, MhxxFpsFixes::ORIG_COMBOWIN_PAD_BEQ_WORD},
        {MhxxFpsFixes::FN_COMBOWIN_PAD_STORE, MhxxFpsFixes::ORIG_COMBOWIN_PAD_STORE_W0},
        {MhxxFpsFixes::FN_COMBOWIN_PAD_STORE + 4u, MhxxFpsFixes::ORIG_COMBOWIN_PAD_STORE_W1},
    };
    return sigs;
}

const SigList& CombowinSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_COMBOWIN_BEGIN, MhxxFpsFixes::ORIG_COMBOWIN_BEGIN_WORD},
        {MhxxFpsFixes::FN_COMBOWIN_TICK, MhxxFpsFixes::ORIG_COMBOWIN_TICK_WORD},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_0, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_H_R0},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_1, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_H_R0},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_2, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_H_R2},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_3, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_B_R0},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_4, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_B_R0},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_5, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_H_R0},
        {MhxxFpsFixes::FN_COMBOWIN_LOAD_6, MhxxFpsFixes::ORIG_COMBOWIN_LOAD_H_R0},
        {MhxxFpsFixes::FN_COMBOWIN_END, MhxxFpsFixes::ORIG_COMBOWIN_END_WORD},
    };
    return sigs;
}

const SigList& StageviewSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_STAGEVIEW_PUSH, MhxxFpsFixes::ORIG_STAGEVIEW_PUSH_WORD},
    };
    return sigs;
}

const SigList& EmstallSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_EMSTALL_1, MhxxFpsFixes::ORIG_EMSTALL_1_WORD},
        {MhxxFpsFixes::FN_EMSTALL_2, MhxxFpsFixes::ORIG_EMSTALL_2_WORD},
        {MhxxFpsFixes::FN_EMSTALL_3, MhxxFpsFixes::ORIG_EMSTALL_3_WORD},
    };
    return sigs;
}

const SigList& HateStepSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_HATE, MhxxFpsFixes::ORIG_HATE_WORD0},
        {MhxxFpsFixes::FN_HATE_ENTER, MhxxFpsFixes::ORIG_HATE_WORD1},
        {MhxxFpsFixes::FN_HATE_STEP_0, MhxxFpsFixes::ORIG_HATE_STEP_WORD},
        {MhxxFpsFixes::FN_HATE_STEP_1, MhxxFpsFixes::ORIG_HATE_STEP_WORD},
        {MhxxFpsFixes::FN_HATE_STEP_2, MhxxFpsFixes::ORIG_HATE_STEP_WORD},
        {MhxxFpsFixes::FN_HATE_EPILOGUE, MhxxFpsFixes::ORIG_HATE_POP_WORD},
    };
    return sigs;
}

const SigList& NoticeStepSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_NOTICE, MhxxFpsFixes::ORIG_NOTICE_WORD0},
        {MhxxFpsFixes::FN_NOTICE_ENTER, MhxxFpsFixes::ORIG_NOTICE_WORD1},
        {MhxxFpsFixes::FN_NOTICE_STEP_0, MhxxFpsFixes::ORIG_NOTICE_STEP_WORD},
        {MhxxFpsFixes::FN_NOTICE_STEP_1, MhxxFpsFixes::ORIG_NOTICE_STEP_WORD},
        {MhxxFpsFixes::FN_NOTICE_EPILOGUE, MhxxFpsFixes::ORIG_NOTICE_POP_WORD},
    };
    return sigs;
}

const SigList& EmjumpCodeSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_GROUND, MhxxFpsFixes::ORIG_GROUND_WORD0},
        {MhxxFpsFixes::FN_GROUND + 4u, MhxxFpsFixes::ORIG_GROUND_WORD1},
        {MhxxFpsFixes::FN_GROUND_CLAMP, MhxxFpsFixes::ORIG_GROUND_CLAMP_WORD},
        {MhxxFpsFixes::FN_GROUND_CLAMP + 4u, MhxxFpsFixes::ORIG_GROUND_VSTR_WORD},
        {MhxxFpsFixes::FN_MOVE, MhxxFpsFixes::ORIG_MOVE_WORD0},
        {MhxxFpsFixes::FN_MOVE + 4u, MhxxFpsFixes::ORIG_MOVE_WORD1},
        {MhxxFpsFixes::FN_MOVE_ENTER, MhxxFpsFixes::ORIG_MOVE_ENTER_WORD},
        {MhxxFpsFixes::FN_MOVE_ACC_SCALE, MhxxFpsFixes::ORIG_MOVE_ACC_WORD},
        {MhxxFpsFixes::FN_MOVE_VEL_STEP, MhxxFpsFixes::ORIG_MOVE_VEL_WORD},
    };
    return sigs;
}

const SigList& MashRateSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_MASH, MhxxFpsFixes::ORIG_MASH_WORD0},
        {MhxxFpsFixes::FN_MASH + 4u, MhxxFpsFixes::ORIG_MASH_WORD1},
    };
    return sigs;
}

const SigList& BuffcycleSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_BUFFCYCLE_RELOAD, MhxxFpsFixes::ORIG_BUFFCYCLE_RELOAD_WORD},
        {MhxxFpsFixes::FN_BUFFCYCLE_TICK_0, MhxxFpsFixes::ORIG_BUFFCYCLE_TICK_WORD},
        {MhxxFpsFixes::FN_BUFFCYCLE_TICK_1, MhxxFpsFixes::ORIG_BUFFCYCLE_TICK_WORD},
    };
    return sigs;
}

const SigList& BallistaSignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_BALLISTA_ADD, MhxxFpsFixes::ORIG_BALLISTA_ADD_WORD},
    };
    return sigs;
}

const SigList& PlcarrySignatures() {
    static const SigList sigs{
        {MhxxFpsFixes::FN_PLCARRY_1, MhxxFpsFixes::ORIG_PLCARRY_1_WORD},
        {MhxxFpsFixes::FN_PLCARRY_2, MhxxFpsFixes::ORIG_PLCARRY_2_WORD},
    };
    return sigs;
}

bool VerifySignatures(const SigList& sigs, const MhxxFpsFixes::ReadOnlyMemoryView& memory) {
    for (const auto& sig : sigs) {
        if (!memory.IsReadable(sig.addr, sizeof(u32)) || memory.Read32(sig.addr) != sig.word) {
            return false;
        }
    }
    return true;
}

} // namespace

const std::vector<MhxxFpsFixes::CodeSignature>& MhxxFpsFixes::GetCodeSignatures() {
    static const std::vector<CodeSignature> all_sigs = [] {
        std::vector<CodeSignature> out;
        const std::array<const SigList*, 15> groups{{
            &AtkStepSignatures(),
            &PushStepSignatures(),
            &PosLockSignatures(),
            &ShellStepSignatures(),
            &CombowinPadSignatures(),
            &CombowinSignatures(),
            &StageviewSignatures(),
            &EmstallSignatures(),
            &HateStepSignatures(),
            &NoticeStepSignatures(),
            &EmjumpCodeSignatures(),
            &MashRateSignatures(),
            &BuffcycleSignatures(),
            &BallistaSignatures(),
            &PlcarrySignatures(),
        }};
        for (const SigList* grp : groups) {
            out.insert(out.end(), grp->begin(), grp->end());
        }
        return out;
    }();
    return all_sigs;
}

const std::vector<MhxxFpsFixes::CodeSignature>& MhxxFpsFixes::GetLimiterSignatures() {
    static const std::vector<CodeSignature> sigs{
        {FN_LIMITER_CMP, ORIG_LIMITER_WORD0},
        {FN_LIMITER_CMP + 4u, ORIG_LIMITER_WORD1},
        {FN_LIMITER_SLEEP_CALL, ORIG_LIMITER_SLEEP_WORD},
    };
    return sigs;
}

MhxxFpsFixes::MhxxFpsFixes() {
    atkstep_enabled = !IsEnvEnabled("MHXX_NO_ATKSTEP");
    atkstep_grid = IsEnvEnabled("MHXX_ATKSTEP_GRID");
    pushstep_enabled = !IsEnvEnabled("MHXX_NO_PUSHSTEP");
    poslock_enabled = !IsEnvEnabled("MHXX_NO_POSLOCK");
    shellstep_enabled = !IsEnvEnabled("MHXX_NO_SHELLSTEP");
    limiter_sleep_enabled = !IsEnvEnabled("MHXX_NO_LIMITER_SLEEP");
    combowin_enabled = !IsEnvEnabled("MHXX_NO_COMBOWIN");
    combowin_pad_enabled = !IsEnvEnabled("MHXX_NO_COMBOWIN_PAD");
    combowin_strict = IsEnvEnabled("MHXX_STRICT_COMBO");
    stageview_enabled = !IsEnvEnabled("MHXX_NO_STAGEVIEW");
    emstall_enabled = !IsEnvEnabled("MHXX_NO_EMSTALL");
    emjump_enabled = !IsEnvEnabled("MHXX_NO_EMJUMP");
    emturn_enabled = !IsEnvEnabled("MHXX_NO_EMTURN");
    emtimer_enabled = !IsEnvEnabled("MHXX_NO_EMTIMER");
    hatestep_enabled = !IsEnvEnabled("MHXX_NO_HATESTEP");
    noticestep_enabled = !IsEnvEnabled("MHXX_NO_NOTICESTEP");
    mashrate_enabled = !IsEnvEnabled("MHXX_NO_MASHRATE");
    buffcycle_enabled = !IsEnvEnabled("MHXX_NO_BUFFCYCLE");
    ballista_enabled = !IsEnvEnabled("MHXX_NO_BALLISTA");
    plcarry_enabled = !IsEnvEnabled("MHXX_NO_PLCARRY");
}

void MhxxFpsFixes::ClearState() {
    frame_counter = 1;
    seen_atk.fill({});
    seen_atk_next = 0;
    push_accum = 0.0f;

    combo_pad_last_pl = 0;
    combo_pad_last_real = 0;
    combo_pad_last_shown = 0;
    combo_pad_held_back = 0;
    combo_pad_waited = 0.0f;
    combo_pad_stop = 0;

    combo_last_pl = 0;
    combo_last_held = 0;
    combo_waiting = 0;
    combo_last_multi = 0;
    combo_leftover = 0;
    combo_waited = 0.0f;
    combo_stop = false;
    combo_active_pl = 0;
    combo_masked_word = 0;

    hate_slots.fill({});
    notice_slots.fill({});
    active_hate_en = 0;
    active_notice_en = 0;

    hop_slots.fill({});
    active_plesioth_hop = {};
    seltas_lift_st = 0;
    seltas_lift_step = 0.0f;

    turn_carry.fill({});
    turn_carry_next = 0;
    mash_slots.fill({});
    ballista_carry.fill({});
    ballista_carry_next = 0;

    held_shells.fill({});
    last_shells.fill({});
    arrows.fill({});
    arrow_factor = 1.0f;
    active_shell_move = {};
    w10_rearm_pending = {};
    w10_slowdown_pending = {};
}

void MhxxFpsFixes::RecomputeActiveFlag() {
    active = atkstep_group_active || pushstep_group_active || poslock_group_active ||
             shellstep_group_active || combowin_pad_group_active || combowin_group_active ||
             stageview_group_active || emstall_group_active || hatestep_group_active ||
             noticestep_group_active || emjump_code_group_active || mashrate_group_active ||
             buffcycle_group_active || ballista_group_active || plcarry_group_active;
}

bool MhxxFpsFixes::ClearCroHooks() {
    const bool had_any =
        !active_cro_hooks.empty() || cro_roEm010_base != 0u || cro_roEm069_base != 0u;
    active_cro_hooks.clear();
    cro_hook_vaddr.fill(0u);
    cro_min_vaddr = 0u;
    cro_max_vaddr = 0u;
    cro_roEm010_base = 0u;
    cro_roEm069_base = 0u;
    return had_any;
}

void MhxxFpsFixes::RecomputeCroRange() {
    if (active_cro_hooks.empty()) {
        cro_min_vaddr = 0u;
        cro_max_vaddr = 0u;
        return;
    }
    VAddr lo = active_cro_hooks[0].vaddr;
    VAddr hi = active_cro_hooks[0].vaddr;
    for (const auto& hook : active_cro_hooks) {
        lo = std::min(lo, hook.vaddr);
        hi = std::max(hi, hook.vaddr);
    }
    cro_min_vaddr = lo;
    cro_max_vaddr = hi;
}

void MhxxFpsFixes::Reset() {
    active = false;
    limiter_sleep_active = false;
    atkstep_group_active = false;
    pushstep_group_active = false;
    poslock_group_active = false;
    shellstep_group_active = false;
    combowin_pad_group_active = false;
    combowin_group_active = false;
    stageview_group_active = false;
    emstall_group_active = false;
    hatestep_group_active = false;
    noticestep_group_active = false;
    emjump_code_group_active = false;
    mashrate_group_active = false;
    buffcycle_group_active = false;
    ballista_group_active = false;
    plcarry_group_active = false;
    ClearCroHooks();
    ClearState();
}

void MhxxFpsFixes::OnFrame() {
    ++frame_counter;
}

void MhxxFpsFixes::OnGameLoaded(u64 title_id, Memory::MemorySystem& memory) {
    CitraReadOnlyMemoryView view{memory};
    OnGameLoaded(title_id, view);
}

void MhxxFpsFixes::OnGameLoaded(u64 title_id, const ReadOnlyMemoryView& memory) {
    Reset();
    if (title_id != MHXX_JP_TITLE_ID) {
        return;
    }

    const bool no_all = IsEnvEnabled("MHXX_NO_FPS_FIXES");
    limiter_sleep_active = VerifySignatures(GetLimiterSignatures(), memory);

    if (!no_all) {
        struct GroupEntry {
            const char* name;
            const SigList& sigs;
            bool& flag;
        };
        const std::array<GroupEntry, 15> groups{{
            {"atkstep", AtkStepSignatures(), atkstep_group_active},
            {"pushstep", PushStepSignatures(), pushstep_group_active},
            {"poslock", PosLockSignatures(), poslock_group_active},
            {"shellstep", ShellStepSignatures(), shellstep_group_active},
            {"combowin_pad", CombowinPadSignatures(), combowin_pad_group_active},
            {"combowin", CombowinSignatures(), combowin_group_active},
            {"stageview", StageviewSignatures(), stageview_group_active},
            {"emstall", EmstallSignatures(), emstall_group_active},
            {"hatestep", HateStepSignatures(), hatestep_group_active},
            {"noticestep", NoticeStepSignatures(), noticestep_group_active},
            {"emjump_code", EmjumpCodeSignatures(), emjump_code_group_active},
            {"mashrate", MashRateSignatures(), mashrate_group_active},
            {"buffcycle", BuffcycleSignatures(), buffcycle_group_active},
            {"ballista", BallistaSignatures(), ballista_group_active},
            {"plcarry", PlcarrySignatures(), plcarry_group_active},
        }};
        int matched_groups = 0;
        for (const auto& grp : groups) {
            grp.flag = VerifySignatures(grp.sigs, memory);
            if (grp.flag) {
                ++matched_groups;
            } else {
                LOG_WARNING(Core,
                            "MhxxFpsFixes: group '{}' signature mismatch; keeping group disabled",
                            grp.name);
            }
        }
        RecomputeActiveFlag();
        if (active) {
            LOG_INFO(Core,
                     "MhxxFpsFixes: activated {}/15 read-only gameplay groups for MHXX JP v1.4.0 "
                     "(atkstep={}, pushstep={}, poslock={}, shellstep={}, combowin={}, "
                     "limiter_sleep={})",
                     matched_groups, IsAtkStepEnabled(), IsPushStepEnabled(), IsPosLockEnabled(),
                     IsShellStepEnabled(), combowin_group_active && combowin_enabled,
                     IsLimiterSleepEnabled());
        }
    } else {
        LOG_INFO(Core,
                 "MhxxFpsFixes: gameplay fixes disabled via MHXX_NO_FPS_FIXES (limiter_sleep={})",
                 IsLimiterSleepEnabled());
    }
}

void MhxxFpsFixes::OnCroLoaded(std::string_view module_name, VAddr base_vaddr,
                               Memory::MemorySystem& memory) {
    CitraReadOnlyMemoryView view{memory};
    OnCroLoaded(module_name, base_vaddr, view);
}

void MhxxFpsFixes::OnCroLoaded(std::string_view module_name, VAddr base_vaddr,
                               const ReadOnlyMemoryView& memory) {
    if (!active || base_vaddr == 0u) {
        return;
    }

    // Replace any stale hooks previously mapped at this base.
    OnCroUnloaded(base_vaddr);

    if (module_name == "roEm010") {
        const VAddr check = base_vaddr + RO_EM010_BL_HOP_OFF;
        if (memory.IsReadable(check, sizeof(u32)) && memory.Read32(check) == RO_EM010_ORIG_BL) {
            cro_roEm010_base = base_vaddr;
            LOG_INFO(Core, "MhxxFpsFixes: registered CRO roEm010 base=0x{:08X} (Plesioth hop)",
                     base_vaddr);
        }
        return;
    }
    if (module_name == "roEm069") {
        const VAddr check = base_vaddr + RO_EM069_BL_LIFT_OFF;
        if (memory.IsReadable(check, sizeof(u32)) && memory.Read32(check) == RO_EM069_ORIG_BL) {
            cro_roEm069_base = base_vaddr;
            LOG_INFO(Core,
                     "MhxxFpsFixes: registered CRO roEm069 base=0x{:08X} (Seltas Queen lift)",
                     base_vaddr);
        }
        return;
    }

    // Collect and verify all hook specs belonging to this CRO module.
    std::vector<ActiveCroHook> pending;
    for (u32 i = 0; i < static_cast<u32>(CRO_SPEC_COUNT); ++i) {
        const auto& spec = CRO_HOOK_SPECS[i];
        if (spec.module_name != module_name) {
            continue;
        }
        const VAddr vaddr = base_vaddr + spec.offset;
        if (!memory.IsReadable(vaddr, sizeof(u32))) {
            LOG_WARNING(Core,
                        "MhxxFpsFixes: CRO {} +0x{:X} unreadable at 0x{:08X}; skipping CRO hooks",
                        module_name, spec.offset, vaddr);
            return;
        }
        const u32 actual = memory.Read32(vaddr);
        if (actual != spec.orig_word) {
            LOG_WARNING(Core,
                        "MhxxFpsFixes: CRO {} +0x{:X} word mismatch (got 0x{:08X}, expected "
                        "0x{:08X}); skipping CRO hooks",
                        module_name, spec.offset, actual, spec.orig_word);
            return;
        }
        pending.push_back(ActiveCroHook{vaddr, base_vaddr, i});
    }
    if (pending.empty()) {
        return;
    }

    for (const auto& hook : pending) {
        active_cro_hooks.push_back(hook);
        cro_hook_vaddr[hook.spec_index] = hook.vaddr;
    }
    RecomputeCroRange();
    LOG_INFO(Core, "MhxxFpsFixes: registered {} read-only virtual hooks for CRO {} at 0x{:08X}",
             pending.size(), module_name, base_vaddr);
}

void MhxxFpsFixes::OnCroUnloaded(VAddr base_vaddr) {
    if (base_vaddr == 0u) {
        return;
    }
    if (cro_roEm010_base == base_vaddr) {
        cro_roEm010_base = 0u;
        active_plesioth_hop = {};
    }
    if (cro_roEm069_base == base_vaddr) {
        cro_roEm069_base = 0u;
        seltas_lift_st = 0u;
        seltas_lift_step = 0.0f;
    }
    bool removed = false;
    auto it = active_cro_hooks.begin();
    while (it != active_cro_hooks.end()) {
        if (it->cro_base == base_vaddr) {
            if (it->spec_index < CRO_SPEC_COUNT) {
                cro_hook_vaddr[it->spec_index] = 0u;
            }
            it = active_cro_hooks.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) {
        RecomputeCroRange();
    }
}

bool MhxxFpsFixes::CheckGuestCodeModified(Memory::MemorySystem& memory) {
    if (!active && !limiter_sleep_active) {
        return false;
    }
    CitraReadOnlyMemoryView view{memory};
    return CheckGuestCodeModified(view);
}

bool MhxxFpsFixes::CheckGuestCodeModified(const ReadOnlyMemoryView& memory) {
    bool changed = false;
    if (limiter_sleep_active && !VerifySignatures(GetLimiterSignatures(), memory)) {
        LOG_INFO(Core, "MhxxFpsFixes: limiter code patched by guest; disabling limiter_sleep");
        limiter_sleep_active = false;
        changed = true;
    }
    if (active) {
        struct GroupCheck {
            const char* name;
            const SigList& sigs;
            bool& flag;
        };
        const std::array<GroupCheck, 15> groups{{
            {"atkstep", AtkStepSignatures(), atkstep_group_active},
            {"pushstep", PushStepSignatures(), pushstep_group_active},
            {"poslock", PosLockSignatures(), poslock_group_active},
            {"shellstep", ShellStepSignatures(), shellstep_group_active},
            {"combowin_pad", CombowinPadSignatures(), combowin_pad_group_active},
            {"combowin", CombowinSignatures(), combowin_group_active},
            {"stageview", StageviewSignatures(), stageview_group_active},
            {"emstall", EmstallSignatures(), emstall_group_active},
            {"hatestep", HateStepSignatures(), hatestep_group_active},
            {"noticestep", NoticeStepSignatures(), noticestep_group_active},
            {"emjump_code", EmjumpCodeSignatures(), emjump_code_group_active},
            {"mashrate", MashRateSignatures(), mashrate_group_active},
            {"buffcycle", BuffcycleSignatures(), buffcycle_group_active},
            {"ballista", BallistaSignatures(), ballista_group_active},
            {"plcarry", PlcarrySignatures(), plcarry_group_active},
        }};
        for (const auto& grp : groups) {
            if (grp.flag && !VerifySignatures(grp.sigs, memory)) {
                LOG_INFO(Core,
                         "MhxxFpsFixes: guest modified code in group '{}'; deactivating group",
                         grp.name);
                grp.flag = false;
                changed = true;
            }
        }
        // Also check active CRO hooks against guest patching.
        auto it = active_cro_hooks.begin();
        bool cro_removed = false;
        while (it != active_cro_hooks.end()) {
            const auto& spec = CRO_HOOK_SPECS[it->spec_index];
            if (!memory.IsReadable(it->vaddr, sizeof(u32)) ||
                memory.Read32(it->vaddr) != spec.orig_word) {
                LOG_INFO(Core, "MhxxFpsFixes: guest modified CRO hook at 0x{:08X}; removing hook",
                         it->vaddr);
                cro_hook_vaddr[it->spec_index] = 0u;
                it = active_cro_hooks.erase(it);
                cro_removed = true;
                changed = true;
            } else {
                ++it;
            }
        }
        if (cro_removed) {
            RecomputeCroRange();
        }
        RecomputeActiveFlag();
        if (!active) {
            ClearCroHooks();
            ClearState();
        }
    }
    return changed;
}

// -----------------------------------------------------------------------------
// Frame limiter precise sleep & ARM flag emulation helpers
// -----------------------------------------------------------------------------

u32 MhxxFpsFixes::ComputeArmCmpCpsr(u32 lhs, u32 rhs, u32 old_cpsr) {
    const u32 res = lhs - rhs;
    const u32 n = (res >> 31) & 1u;
    const u32 z = (res == 0u) ? 1u : 0u;
    const u32 c = (lhs >= rhs) ? 1u : 0u;
    const u32 v = (((lhs ^ rhs) & (lhs ^ res)) >> 31) & 1u;
    return (old_cpsr & 0x0FFFFFFFu) | (n << 31) | (z << 30) | (c << 29) | (v << 28);
}

u32 MhxxFpsFixes::ComputeVfpCompareCpsr(float lhs, float rhs, u32 old_cpsr, bool& out_ls_true) {
    u32 nzcv = 0u;
    if (std::isnan(lhs) || std::isnan(rhs)) {
        nzcv = 0x30000000u; // N=0, Z=0, C=1, V=1 (unordered)
        out_ls_true = false;
    } else if (lhs == rhs) {
        nzcv = 0x60000000u; // N=0, Z=1, C=1, V=0
        out_ls_true = true;
    } else if (lhs < rhs) {
        nzcv = 0x80000000u; // N=1, Z=0, C=0, V=0
        out_ls_true = true;
    } else {
        nzcv = 0x20000000u; // N=0, Z=0, C=1, V=0
        out_ls_true = false;
    }
    return (old_cpsr & 0x0FFFFFFFu) | nzcv;
}

std::optional<s64> MhxxFpsFixes::ComputeLimiterSleepNs(float remaining_ms) {
    if (!std::isfinite(remaining_ms) || remaining_ms <= 0.0f ||
        remaining_ms > LIMITER_MAX_SLEEP_MS) {
        return std::nullopt;
    }
    const s64 remaining_ns = static_cast<s64>(static_cast<double>(remaining_ms) * 1'000'000.0);
    const s64 sleep_ns = remaining_ns - LIMITER_SPIN_MARGIN_NS;
    if (sleep_ns < LIMITER_MIN_SLEEP_NS) {
        return std::nullopt;
    }
    return sleep_ns;
}

void MhxxFpsFixes::ApplyLimiterSleep(u32 r0_bits, u32 cpsr, u32& out_r0, u32& out_r1, u32& out_cpsr,
                                     VAddr& out_pc) const {
    if (!limiter_sleep_enabled) {
        out_r0 = r0_bits;
        out_cpsr = ComputeArmCmpCpsr(r0_bits, 0x40000000u, cpsr);
        out_pc = FN_LIMITER_CMP + 4u;
        return;
    }
    float remaining_ms = 0.0f;
    std::memcpy(&remaining_ms, &r0_bits, sizeof(float));
    if (!std::isfinite(remaining_ms) || remaining_ms > LIMITER_MAX_SLEEP_MS) {
        out_r0 = r0_bits;
        out_cpsr = ComputeArmCmpCpsr(r0_bits, 0x40000000u, cpsr);
        out_pc = FN_LIMITER_CMP + 4u;
        return;
    }
    const auto sleep_ns = ComputeLimiterSleepNs(remaining_ms);
    if (sleep_ns.has_value()) {
        const u64 ns = static_cast<u64>(*sleep_ns);
        out_r0 = static_cast<u32>(ns & 0xFFFFFFFFu);
        out_r1 = static_cast<u32>(ns >> 32);
        out_cpsr = cpsr;
        out_pc = FN_LIMITER_SLEEP_CALL;
    } else {
        out_r0 = r0_bits;
        out_cpsr = cpsr;
        out_pc = FN_LIMITER_SPIN_CHECK;
    }
}

// -----------------------------------------------------------------------------
// Virtual code-fetch interception (MemoryReadCode) — ZERO virtual trampolines
// -----------------------------------------------------------------------------

std::optional<u32> MhxxFpsFixes::ReadCode(VAddr vaddr) const {
    if ((!active && !limiter_sleep_active) || vaddr < 0x00100000u) {
        return std::nullopt;
    }
    if (vaddr == FN_LIMITER_CMP && limiter_sleep_active && limiter_sleep_enabled) {
        return MakeArmSvc(SVC_LIMITER_SLEEP);
    }
    if (!active) {
        return std::nullopt;
    }

    // Fast reject for code.bin hook addresses (all lie in [0x001E31F4, 0x00A5CFFC]).
    if (vaddr >= FN_SHELL_MOVE_1 && vaddr <= FN_MASH) {
        switch (vaddr) {
        // Issue #23 core: atkstep
        case FN_ATK_ENTER:
            if (atkstep_group_active && atkstep_enabled) {
                return MakeArmSvc(SVC_ATK_ENTER);
            }
            break;
        case FN_ATK_LOAD_DELAY:
            if (atkstep_group_active && atkstep_enabled) {
                return MakeArmSvc(SVC_ATK_LOAD_DELAY);
            }
            break;
        case FN_ATK_LOAD_OPEN_A:
            if (atkstep_group_active && atkstep_enabled) {
                return MakeArmSvc(SVC_ATK_LOAD_OPEN_A);
            }
            break;
        case FN_ATK_LOAD_OPEN_B:
            if (atkstep_group_active && atkstep_enabled) {
                return MakeArmSvc(SVC_ATK_LOAD_OPEN_B);
            }
            break;
        case FN_ATK_EXIT_0:
        case FN_ATK_EXIT_1:
        case FN_ATK_EXIT_2:
        case FN_ATK_EXIT_3:
            if (atkstep_group_active && atkstep_enabled) {
                return MakeArmSvc(SVC_ATK_EXIT);
            }
            break;

        // Issue #23 core: pushstep
        case FN_SPUSH_MID:
            if (pushstep_group_active && pushstep_enabled) {
                return MakeArmSvc(SVC_PUSH_MID);
            }
            break;

        // Issue #23 core: poslock
        case FN_POSLOCK_LOAD:
            if (poslock_group_active && poslock_enabled) {
                return MakeArmSvc(SVC_POSLOCK);
            }
            break;

        // Issue #23 core: shellstep (W04 + W10 + shared move helpers)
        case FN_W04_HIT:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W04_HIT);
            }
            break;
        case FN_W04_AGE:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W04_AGE);
            }
            break;
        case FN_W04_CRIT_AGE:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W04_CRIT_AGE);
            }
            break;
        case FN_W10_HIT_PIERCE:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_HIT_PIERCE);
            }
            break;
        case FN_W10_HIT_HEAVY:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_HIT_HEAVY);
            }
            break;
        case FN_W10_AGE:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_AGE);
            }
            break;
        case FN_W10_REARM_HEAVY:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_REARM_HEAVY);
            }
            break;
        case FN_W10_REARM_PIERCE:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_REARM_PIERCE);
            }
            break;
        case FN_W10_SLOWDOWN:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_SLOWDOWN);
            }
            break;
        case FN_W10_CRIT_AGE:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_W10_CRIT_AGE);
            }
            break;
        case FN_SHELL_MOVE_1:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_SHELL_MOVE_1);
            }
            break;
        case FN_SHELL_MOVE_2:
            if (shellstep_group_active && shellstep_enabled) {
                return MakeArmSvc(SVC_SHELL_MOVE_2);
            }
            break;

        // P0: combowin_pad, combowin, stageview
        case FN_COMBOWIN_PAD_CMP:
            if (combowin_pad_group_active && combowin_pad_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_PAD);
            }
            break;
        case FN_COMBOWIN_BEGIN:
            if (combowin_group_active && (combowin_enabled || combowin_pad_enabled)) {
                return MakeArmSvc(SVC_COMBOWIN_BEGIN);
            }
            break;
        case FN_COMBOWIN_TICK:
            if (combowin_group_active && (combowin_enabled || combowin_pad_enabled)) {
                return MakeArmSvc(SVC_COMBOWIN_TICK);
            }
            break;
        case FN_COMBOWIN_LOAD_0:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_0);
            }
            break;
        case FN_COMBOWIN_LOAD_1:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_1);
            }
            break;
        case FN_COMBOWIN_LOAD_2:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_2);
            }
            break;
        case FN_COMBOWIN_LOAD_3:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_3);
            }
            break;
        case FN_COMBOWIN_LOAD_4:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_4);
            }
            break;
        case FN_COMBOWIN_LOAD_5:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_5);
            }
            break;
        case FN_COMBOWIN_LOAD_6:
            if (combowin_group_active && combowin_enabled) {
                return MakeArmSvc(SVC_COMBOWIN_LOAD_6);
            }
            break;
        case FN_COMBOWIN_END:
            if (combowin_group_active && (combowin_enabled || combowin_pad_enabled)) {
                return MakeArmSvc(SVC_COMBOWIN_END);
            }
            break;
        case FN_STAGEVIEW_PUSH:
            if (stageview_group_active && stageview_enabled) {
                return MakeArmSvc(SVC_STAGEVIEW_PUSH);
            }
            break;

        // P1: emstall, hatestep, noticestep, emjump (code.bin)
        case FN_EMSTALL_1:
            if (emstall_group_active && emstall_enabled) {
                return MakeArmSvc(SVC_EMSTALL_1);
            }
            break;
        case FN_EMSTALL_2:
            if (emstall_group_active && emstall_enabled) {
                return MakeArmSvc(SVC_EMSTALL_2);
            }
            break;
        case FN_EMSTALL_3:
            if (emstall_group_active && emstall_enabled) {
                return MakeArmSvc(SVC_EMSTALL_3);
            }
            break;
        case FN_HATE_ENTER:
            if (hatestep_group_active && hatestep_enabled) {
                return MakeArmSvc(SVC_HATE_ENTER);
            }
            break;
        case FN_HATE_STEP_0:
            if (hatestep_group_active && hatestep_enabled) {
                return MakeArmSvc(SVC_HATE_STEP_0);
            }
            break;
        case FN_HATE_STEP_1:
            if (hatestep_group_active && hatestep_enabled) {
                return MakeArmSvc(SVC_HATE_STEP_1);
            }
            break;
        case FN_HATE_STEP_2:
            if (hatestep_group_active && hatestep_enabled) {
                return MakeArmSvc(SVC_HATE_STEP_2);
            }
            break;
        case FN_NOTICE_ENTER:
            if (noticestep_group_active && noticestep_enabled) {
                return MakeArmSvc(SVC_NOTICE_ENTER);
            }
            break;
        case FN_NOTICE_STEP_0:
            if (noticestep_group_active && noticestep_enabled) {
                return MakeArmSvc(SVC_NOTICE_STEP_0);
            }
            break;
        case FN_NOTICE_STEP_1:
            if (noticestep_group_active && noticestep_enabled) {
                return MakeArmSvc(SVC_NOTICE_STEP_1);
            }
            break;
        case FN_GROUND:
            if (emjump_code_group_active && emjump_enabled) {
                return MakeArmSvc(SVC_GROUND_ENTER);
            }
            break;
        case FN_GROUND_CLAMP:
            if (emjump_code_group_active && emjump_enabled) {
                return MakeArmSvc(SVC_GROUND_CLAMP);
            }
            break;
        case FN_MOVE_ENTER:
            if (emjump_code_group_active && emjump_enabled) {
                return MakeArmSvc(SVC_MOVE_ENTER);
            }
            break;
        case FN_MOVE_ACC_SCALE:
            if (emjump_code_group_active && emjump_enabled) {
                return MakeArmSvc(SVC_MOVE_ACC_SCALE);
            }
            break;
        case FN_MOVE_VEL_STEP:
            if (emjump_code_group_active && emjump_enabled) {
                return MakeArmSvc(SVC_MOVE_VEL_STEP);
            }
            break;

        // P2: mashrate, buffcycle, ballista, plcarry
        case FN_MASH:
            if (mashrate_group_active && mashrate_enabled) {
                return MakeArmSvc(SVC_MASH);
            }
            break;
        case FN_BUFFCYCLE_RELOAD:
            if (buffcycle_group_active && buffcycle_enabled) {
                return MakeArmSvc(SVC_BUFFCYCLE_RELOAD);
            }
            break;
        case FN_BUFFCYCLE_TICK_0:
            if (buffcycle_group_active && buffcycle_enabled) {
                return MakeArmSvc(SVC_BUFFCYCLE_TICK_0);
            }
            break;
        case FN_BUFFCYCLE_TICK_1:
            if (buffcycle_group_active && buffcycle_enabled) {
                return MakeArmSvc(SVC_BUFFCYCLE_TICK_1);
            }
            break;
        case FN_BALLISTA_ADD:
            if (ballista_group_active && ballista_enabled) {
                return MakeArmSvc(SVC_BALLISTA_ADD);
            }
            break;
        case FN_PLCARRY_1:
            if (plcarry_group_active && plcarry_enabled) {
                return MakeArmSvc(SVC_PLCARRY_1);
            }
            break;
        case FN_PLCARRY_2:
            if (plcarry_group_active && plcarry_enabled) {
                return MakeArmSvc(SVC_PLCARRY_2);
            }
            break;
        default:
            break;
        }
    }

    // Dynamic CRO hooks (only scanned when vaddr falls inside loaded CRO hook bounds).
    if (!active_cro_hooks.empty() && vaddr >= cro_min_vaddr && vaddr <= cro_max_vaddr) {
        for (const auto& hook : active_cro_hooks) {
            if (hook.vaddr == vaddr) {
                return MakeArmSvc(SVC_CRO_BASE + hook.spec_index);
            }
        }
    }

    return std::nullopt;
}

// -----------------------------------------------------------------------------
// Low-level read-only memory & VFP helpers
// -----------------------------------------------------------------------------

float MhxxFpsFixes::ReadF32(const ReadOnlyMemoryView& mem, VAddr addr) {
    const u32 bits = mem.Read32(addr);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(float));
    return value;
}

float MhxxFpsFixes::GetFloatReg(const ARM_Interface& cpu, int index) {
    const u32 bits = cpu.GetVFPReg(index);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(float));
    return value;
}

void MhxxFpsFixes::SetFloatReg(ARM_Interface& cpu, int index, float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof(u32));
    cpu.SetVFPReg(index, bits);
}

float MhxxFpsFixes::ReadSystemStep(const ReadOnlyMemoryView& mem) const {
    if (!mem.IsReadable(G_SYS, sizeof(u32))) {
        return SWITCH_STEP;
    }
    const u32 sys = mem.Read32(G_SYS);
    if (sys == 0u || !mem.IsReadable(sys + SYS_STEP, sizeof(float))) {
        return SWITCH_STEP;
    }
    return ReadF32(mem, sys + SYS_STEP);
}

// -----------------------------------------------------------------------------
// Pure math helpers: Attack window (all 4 upstream commits) & Position hold
// -----------------------------------------------------------------------------

MhxxFpsFixes::AttackWindow MhxxFpsFixes::ComputeAttackWindow(AttackWindow w, float step,
                                                             float speed, float motion_frame,
                                                             bool is_hunter_weapon,
                                                             bool is_monster_attack,
                                                             bool force_grid) {
    if ((!is_hunter_weapon && !is_monster_attack) || !std::isfinite(step) || step <= 0.0f ||
        step >= HIGH_FPS_MAX_STEP || !std::isfinite(speed) || speed <= 0.0f ||
        !std::isfinite(w.delay) || !std::isfinite(w.open) || w.open <= 0.0f ||
        (is_hunter_weapon && !std::isfinite(motion_frame))) {
        return w;
    }

    const float grid = SWITCH_STEP * speed;
    if (!std::isfinite(grid) || grid <= 0.01f) {
        return w;
    }

    const float d0 = std::max(w.delay, 0.0f);
    const float end = d0 + w.open;
    if (!std::isfinite(end)) {
        return w;
    }

    const float extra = (SWITCH_STEP - step) * speed;
    const float half_update = 0.5f * step * speed;
    const bool along_motion = is_hunter_weapon && motion_frame > step * speed + EPS;
    const auto grid_end = [grid](float x) { return grid * std::ceil(x / grid - EPS); };

    // Branch 1 (commit 12a9d8a — Great Sword charged slash / delayed hunter weapon window):
    if (is_hunter_weapon && !along_motion && d0 > grid + EPS) {
        const float first = grid_end(d0) - extra - half_update;
        const float last = grid_end(end) - extra - half_update;
        return {first, std::max(last - first, EPS)};
    }

    // Branch 2 (commit 2a411a9 — Valor LS Spirit Reckoning / mid-motion hunter weapon attack):
    if (along_motion && !force_grid) {
        if (d0 > extra) {
            return {d0 - extra, w.open};
        }
        return {0.0f, std::max(w.open - (extra - d0), EPS)};
    }

    // Branch 3 (commits b109b1b & fb4ce81 — Critical Juncture counter & Hellblade tail slam):
    const float first = grid * std::max(1.0f, std::ceil(d0 / grid - EPS)) - half_update;
    if (first > d0 + EPS && first < end) {
        w.delay = first;
        w.open = end - first;
    }
    if (is_monster_attack) {
        const float last = grid_end(end);
        if (last > end + EPS) {
            w.open += last - end;
        }
    }
    return w;
}

float MhxxFpsFixes::ComputePositionHold(float system_step, float entity_step) {
    if (std::isfinite(system_step) && std::isfinite(entity_step) && system_step > 0.0f &&
        system_step < 1.0f && entity_step > 0.0f && entity_step < 1.0f) {
        return entity_step;
    }
    return 1.0f;
}

// -----------------------------------------------------------------------------
// Issue #23 core: atkstep (strictly read-only, register-staged)
// -----------------------------------------------------------------------------

bool MhxxFpsFixes::ApplyAtkPre(u32 at, const ReadOnlyMemoryView& mem) {
    if (!atkstep_enabled || at == 0u || !mem.IsReadable(at + AT_ALIVE, 1u) ||
        !mem.IsReadable(at + AT_OWNER, sizeof(u32)) || !mem.IsReadable(at + AT_VIA, 1u) ||
        !mem.IsReadable(at + AT_FLAGS, 1u) || !mem.IsReadable(at + AT_DELAY, 2u * sizeof(float)) ||
        !mem.IsReadable(at + AT_KIND, 1u)) {
        return false;
    }

    if (mem.Read8(at + AT_ALIVE) == 0u) {
        return false;
    }

    const float d = ReadF32(mem, at + AT_DELAY);
    const float o = ReadF32(mem, at + AT_OPEN);

    int k = 0;
    while (k < ATK_SLOTS && seen_atk[k].at != at) {
        ++k;
    }
    const bool fresh =
        (k == ATK_SLOTS) || (d > seen_atk[k].delay + EPS) ||
        (!(d > 0.0f) && o > seen_atk[k].open + EPS);
    if (k == ATK_SLOTS) {
        k = static_cast<int>(seen_atk_next++ & static_cast<u32>(ATK_SLOTS - 1));
        seen_atk[k] = {};
        seen_atk[k].at = at;
    }
    if (!fresh) {
        return false;
    }

    seen_atk[k].delay = d;
    seen_atk[k].open = o;
    seen_atk[k].has_pending_delay = false;
    seen_atk[k].has_pending_open = false;
    seen_atk[k].orig_delay_was_pos = false;

    const u8 kind = mem.Read8(at + AT_KIND);
    if (kind != KIND_HUNTER && kind != KIND_MONSTER) {
        return false;
    }
    const float step = ReadSystemStep(mem);
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP) || !(o > 0.0f)) {
        return false;
    }

    const u32 owner = mem.Read32(at + AT_OWNER);
    const u8 via = mem.Read8(at + AT_VIA);
    const bool is_hunter_weapon = (kind == KIND_HUNTER) && (via == 0u);
    const bool is_monster_attack = (kind == KIND_MONSTER);

    float speed = 1.0f;
    if ((mem.Read8(at + AT_FLAGS) & 0x02u) != 0u && owner != 0u &&
        mem.IsReadable(owner + OWN_SPEED, sizeof(float))) {
        speed = ReadF32(mem, owner + OWN_SPEED);
    }
    float motion_frame = 0.0f;
    if (is_hunter_weapon && owner != 0u && mem.IsReadable(owner + OWN_MFRAME, sizeof(float))) {
        motion_frame = ReadF32(mem, owner + OWN_MFRAME);
    }

    const AttackWindow adjusted = ComputeAttackWindow({d, o}, step, speed, motion_frame,
                                                      is_hunter_weapon, is_monster_attack,
                                                      atkstep_grid);
    if (adjusted.delay == d && adjusted.open == o) {
        return false;
    }

    seen_atk[k].pending_delay = adjusted.delay;
    seen_atk[k].pending_open = adjusted.open;
    seen_atk[k].has_pending_delay = true;
    seen_atk[k].has_pending_open = true;
    seen_atk[k].orig_delay_was_pos = (d > 0.0f);
    return true;
}

void MhxxFpsFixes::ResolveAtkDelayLoad(u32 at, const ReadOnlyMemoryView& mem, float& out_delay,
                                       bool& out_force_zero_crossing) {
    out_force_zero_crossing = false;
    out_delay = (at != 0u && mem.IsReadable(at + AT_DELAY, sizeof(float)))
                    ? ReadF32(mem, at + AT_DELAY)
                    : 0.0f;
    if (at == 0u) {
        return;
    }
    for (int k = 0; k < ATK_SLOTS; ++k) {
        if (seen_atk[k].at == at) {
            if (seen_atk[k].has_pending_delay) {
                const float d_adj = seen_atk[k].pending_delay;
                const bool was_pos = seen_atk[k].orig_delay_was_pos;
                seen_atk[k].has_pending_delay = false;
                seen_atk[k].orig_delay_was_pos = false;
                out_delay = d_adj;
                if (was_pos && d_adj <= 0.0f) {
                    // Guest AT_DELAY is still > 0; jump to 0x0099C0FC with s0=0, s1=0 so the
                    // game's own vstrs write AT_DELAY=0.0f and AT_OPEN=pending_open-delta.
                    out_force_zero_crossing = true;
                }
            }
            return;
        }
    }
}

float MhxxFpsFixes::ResolveAtkOpenLoad(u32 at, const ReadOnlyMemoryView& mem) {
    if (at != 0u) {
        for (int k = 0; k < ATK_SLOTS; ++k) {
            if (seen_atk[k].at == at) {
                if (seen_atk[k].has_pending_open) {
                    seen_atk[k].has_pending_open = false;
                    return seen_atk[k].pending_open;
                }
                break;
            }
        }
    }
    return (at != 0u && mem.IsReadable(at + AT_OPEN, sizeof(float))) ? ReadF32(mem, at + AT_OPEN)
                                                                     : 0.0f;
}

void MhxxFpsFixes::ApplyAtkPost(u32 at, const ReadOnlyMemoryView& mem) {
    if (at == 0u || !mem.IsReadable(at + AT_ALIVE, 1u) ||
        !mem.IsReadable(at + AT_DELAY, 2u * sizeof(float))) {
        return;
    }
    for (int k = 0; k < ATK_SLOTS; ++k) {
        if (seen_atk[k].at == at) {
            if (mem.Read8(at + AT_ALIVE) == 0u) {
                seen_atk[k] = {};
            } else {
                seen_atk[k].delay = ReadF32(mem, at + AT_DELAY);
                seen_atk[k].open = ReadF32(mem, at + AT_OPEN);
            }
            return;
        }
    }
}

// -----------------------------------------------------------------------------
// Issue #23 core: pushstep (upstream 30 Hz sHitPush sampler, zero-trampoline)
// -----------------------------------------------------------------------------

bool MhxxFpsFixes::ShouldRunPushPass(const ReadOnlyMemoryView& mem) {
    if (!pushstep_enabled) {
        return true;
    }
    const float step = ReadSystemStep(mem);
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        push_accum = 0.0f;
        return true;
    }
    push_accum += step;
    if (push_accum < SWITCH_STEP - EPS) {
        return false;
    }
    push_accum = (push_accum >= 2.0f * SWITCH_STEP) ? 0.0f
                                                    : std::max(0.0f, push_accum - SWITCH_STEP);
    return true;
}

// -----------------------------------------------------------------------------
// Issue #23 core: poslock (Khezu wall-cling root-motion hold above 60 FPS)
// -----------------------------------------------------------------------------

float MhxxFpsFixes::ApplyPosLock(u32 en, const ReadOnlyMemoryView& mem) const {
    if (!poslock_enabled || en == 0u || !mem.IsReadable(en + ENT_STEP, sizeof(float))) {
        return 1.0f;
    }
    const float sys_step = ReadSystemStep(mem);
    const float ent_step = ReadF32(mem, en + ENT_STEP);
    return ComputePositionHold(sys_step, ent_step);
}

// -----------------------------------------------------------------------------
// P0: combowin_pad (#557), combowin & stageview (strictly read-only)
// -----------------------------------------------------------------------------

void MhxxFpsFixes::ApplyCombowinPad(u32 pl, u32& io_held32, u32& io_rel32, u32& io_new32,
                                    const ReadOnlyMemoryView& mem) {
    if (!combowin_pad_enabled || combowin_strict || pl == 0u ||
        !mem.IsReadable(pl + PL_LOCAL, 1u) || !mem.IsReadable(pl + PL_FLAGS, sizeof(u32))) {
        return;
    }
    if ((mem.Read8(pl + PL_LOCAL) & 1u) == 0u) {
        return;
    }

    const u16 held = static_cast<u16>(io_held32 & 0xFFFFu);
    const float step = ReadSystemStep(mem);
    if (pl != combo_pad_last_pl || !(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        combo_pad_last_pl = pl;
        combo_pad_last_real = held;
        combo_pad_last_shown = held;
        combo_pad_held_back = 0u;
        combo_pad_waited = 0.0f;
        combo_pad_stop = 0u;
        return;
    }

    constexpr u16 mod = PAD_R;
    constexpr u16 pair = mod | PAD_FACE; // 0x1F0

    const u16 real_new = static_cast<u16>(held & ~combo_pad_last_real);
    const u16 was_shown = combo_pad_last_shown;
    u16 shown = held;
    combo_pad_stop = 0u;

    if (combo_pad_held_back != 0u) {
        combo_pad_waited += step;
        const u16 both = static_cast<u16>(held & pair);
        const bool paired = (both & mod) != 0u && (both & PAD_FACE) != 0u;
        const bool released = (combo_pad_held_back & ~held) != 0u;
        const bool other = (real_new & ~combo_pad_held_back) != 0u;
        if (paired || released || other || combo_pad_waited >= COMBO_WAIT_STEP) {
            combo_pad_held_back = 0u;
            combo_pad_waited = 0.0f;
        } else {
            shown = static_cast<u16>(held & ~combo_pad_held_back);
            combo_pad_stop = pl;
        }
    } else if ((real_new & pair) != 0u && (real_new & ~pair) == 0u &&
               (held & ~pair) == (combo_pad_last_real & ~pair)) {
        const u32 flags = mem.Read32(pl + PL_FLAGS);
        const bool window = (flags & 1u) != 0u;
        const u16 saved = window ? static_cast<u16>((flags >> 13u) & 0x0FFFu) : 0u;
        const u16 now = static_cast<u16>((held | saved) & pair);
        const bool one_side = ((now & mod) != 0u) != ((now & PAD_FACE) != 0u);
        if (one_side && (combo_pad_last_real & pair) == 0u) {
            combo_pad_held_back = static_cast<u16>(real_new & pair);
            combo_pad_waited = step;
            shown = static_cast<u16>(held & ~combo_pad_held_back);
            combo_pad_stop = pl;
        }
    }

    if (shown != held || was_shown != combo_pad_last_real) {
        const u16 new_lo = static_cast<u16>(shown & ~was_shown);
        const u16 rel_lo = static_cast<u16>(was_shown & ~shown);
        io_held32 = (io_held32 & 0xFFFF0000u) | shown;
        io_new32 = (io_new32 & 0xFFFF0000u) | new_lo;
        io_rel32 = (io_rel32 & 0xFFFF0000u) | rel_lo;
    }
    combo_pad_last_real = held;
    combo_pad_last_shown = shown;
}

void MhxxFpsFixes::ApplyCombowinBegin(u32 pl, const ReadOnlyMemoryView& mem) {
    combo_active_pl = 0u;
    combo_stop = (combo_pad_stop == pl && pl != 0u);
    if (!combowin_enabled || pl == 0u || !mem.IsReadable(pl + PL_LOCAL, 1u) ||
        !mem.IsReadable(pl + PL_HELD, sizeof(u16)) || !mem.IsReadable(pl + PL_NEW, sizeof(u16)) ||
        !mem.IsReadable(pl + PL_FLAGS, sizeof(u32))) {
        return;
    }
    if ((mem.Read8(pl + PL_LOCAL) & 1u) == 0u) {
        return;
    }

    const float step = ReadSystemStep(mem);
    const u16 held = mem.Read16(pl + PL_HELD);
    if (pl != combo_last_pl || combowin_strict || !(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        combo_last_pl = pl;
        combo_last_held = held;
        combo_waiting = 0u;
        combo_waited = 0.0f;
        combo_last_multi = 0u;
        combo_leftover = 0u;
        return;
    }

    // On 3DS, sMhPad already maps R/ZR before writing player inputs, so modifier is fixed PAD_R.
    constexpr u16 mod = PAD_R;
    constexpr u16 attack = mod | PAD_FACE; // 0x1F0
    constexpr u16 three = mod | PAD_XA;    // 0x160

    const u16 word = mem.Read16(pl + PL_NEW);
    const u32 flags = mem.Read32(pl + PL_FLAGS);
    const u16 real = static_cast<u16>(word & ~combo_last_held);
    combo_last_held = held;

    const bool window = (flags & 1u) != 0u;
    const u16 saved = window ? static_cast<u16>((flags >> 13u) & 0x0FFFu) : 0u;
    u16 press = static_cast<u16>(word & attack & (real | static_cast<u16>(~mod)));
    if (window) {
        press &= real;
    }
    if ((combo_last_multi & ~held) != 0u) {
        combo_leftover |= static_cast<u16>(combo_last_multi & held);
        combo_last_multi = 0u;
    }
    combo_leftover &= held;
    press &= static_cast<u16>(real | static_cast<u16>(~combo_leftover));

    if (combo_waiting != 0u) {
        combo_waiting |= static_cast<u16>(real & three);
        combo_waited += step;
        const bool got_all_three = ((held | saved | combo_waiting) & three) == three;
        const bool other_attack = (real & attack & ~three) != 0u;
        const bool released = (combo_waiting & ~held) != 0u;
        if (got_all_three || other_attack || released || combo_waited >= COMBO_WAIT_STEP) {
            press |= combo_waiting;
            combo_waiting = 0u;
            combo_waited = 0.0f;
        } else {
            press = 0u;
            combo_stop = true;
        }
    } else {
        const u16 got = static_cast<u16>((saved | press) & three);
        // When combowin_pad is active, pairs with R already waited there; only X+A waits here.
        const bool allow_wait = !combowin_pad_enabled || (got & mod) == 0u;
        if (PopCount16(got) == 2 && allow_wait && (press & three & real) != 0u &&
            (press & ~three) == 0u && (three & ~got & held) == 0u) {
            combo_waiting = press;
            press = 0u;
            combo_stop = true;
        }
    }

    if (press != 0u && PopCount16(static_cast<u16>((saved | press) & attack)) >= 2) {
        combo_last_multi = static_cast<u16>((saved | press) & attack);
    }

    // Stage masked PL_NEW in host state; the 7 hooked loads inside 0x0025C008 read this value.
    combo_active_pl = pl;
    combo_masked_word = static_cast<u16>((word & ~attack) | press);
}

u32 MhxxFpsFixes::ResolveCombowinNewWord(u32 pl, u32 pad_addr, bool is_byte,
                                         const ReadOnlyMemoryView& mem) const {
    if (combo_active_pl != 0u && combo_active_pl == pl) {
        return is_byte ? static_cast<u32>(combo_masked_word & 0xFFu)
                       : static_cast<u32>(combo_masked_word);
    }
    const VAddr addr = pad_addr + 4u;
    if (is_byte) {
        return mem.IsReadable(addr, 1u) ? static_cast<u32>(mem.Read8(addr)) : 0u;
    }
    return mem.IsReadable(addr, sizeof(u16)) ? static_cast<u32>(mem.Read16(addr)) : 0u;
}

float MhxxFpsFixes::ComputeCombowinTick(const ReadOnlyMemoryView& mem) const {
    if (combo_stop) {
        return 0.0f;
    }
    if (!combowin_enabled || combowin_strict) {
        return 1.0f;
    }
    const float s = ReadSystemStep(mem) * 0.5f;
    return (s > 0.0f && s < HIGH_FPS_MAX_HALF_STEP) ? s : 1.0f;
}

void MhxxFpsFixes::ApplyCombowinEnd(u32 pl) {
    if (combo_active_pl == pl) {
        combo_active_pl = 0u;
    }
    combo_stop = false;
}

bool MhxxFpsFixes::ShouldSkipStageviewPush(u32 state_addr, const ReadOnlyMemoryView& mem) const {
    if (!stageview_enabled || state_addr == 0u || !mem.IsReadable(state_addr, sizeof(u16))) {
        return false;
    }
    return static_cast<s16>(mem.Read16(state_addr)) == 10;
}

// -----------------------------------------------------------------------------
// P1: emstall, hatestep, noticestep, emjump, emturn, emtimer (strictly read-only)
// -----------------------------------------------------------------------------

float MhxxFpsFixes::ComputeEmstallScale(u32 en, const ReadOnlyMemoryView& mem) const {
    if (!emstall_enabled || en == 0u || !mem.IsReadable(en + ENT_STEP, sizeof(float))) {
        return 1.0f;
    }
    const float step = ReadF32(mem, en + ENT_STEP);
    return step > 0.0f ? step * 0.5f : 1.0f;
}

MhxxFpsFixes::HateStepAction MhxxFpsFixes::ApplyHateStepPre(u32 en, bool is_notice,
                                                            const ReadOnlyMemoryView& mem,
                                                            float& out_step) {
    out_step = SWITCH_STEP;
    const bool enabled = is_notice ? noticestep_enabled : hatestep_enabled;
    if (!enabled || en == 0u || !mem.IsReadable(en + ENT_STEP, sizeof(float))) {
        return HateStepAction::Bypass;
    }

    if (is_notice && mem.IsReadable(en + EN_STATUS, sizeof(u32))) {
        const u32 st = mem.Read32(en + EN_STATUS);
        if (st != 0u && mem.IsReadable(st + ST_NOTICE_RESET, 1u) &&
            mem.Read8(st + ST_NOTICE_RESET) != 0u) {
            return HateStepAction::Bypass;
        }
    }

    const float step = ReadF32(mem, en + ENT_STEP);
    out_step = step;
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        return HateStepAction::Bypass;
    }

    auto& tab = is_notice ? notice_slots : hate_slots;
    int s = 0;
    int oldest = 0;
    while (s < HATE_SLOTS && tab[s].en != en) {
        if (tab[s].seen < tab[oldest].seen) {
            oldest = s;
        }
        ++s;
    }
    if (s == HATE_SLOTS) {
        s = oldest;
        tab[s].en = en;
        tab[s].t = SWITCH_STEP - step;
    }
    tab[s].seen = frame_counter;
    tab[s].t += step;
    if (tab[s].t < SWITCH_STEP) {
        return HateStepAction::Skip;
    }
    tab[s].t = std::fmod(tab[s].t, SWITCH_STEP);
    return HateStepAction::RunWith2;
}

float MhxxFpsFixes::EmjumpStepS(const ReadOnlyMemoryView& mem) const {
    if (!emjump_enabled) {
        return 1.0f;
    }
    const float s = ReadSystemStep(mem) * 0.5f;
    return (s > 0.0f && s < HIGH_FPS_MAX_HALF_STEP) ? s : 1.0f;
}

float MhxxFpsFixes::ComputeEmjumpPos(u32 status_base, int axis, float jerk,
                                     const ReadOnlyMemoryView& mem) const {
    if (status_base == 0u) {
        return 0.0f;
    }
    const u32 b = status_base + 4u * static_cast<u32>(axis);
    if (!mem.IsReadable(b + ST_POS, sizeof(float)) || !mem.IsReadable(b + ST_VEL, sizeof(float)) ||
        !mem.IsReadable(b + ST_ACC, sizeof(float))) {
        return 0.0f;
    }
    const float s = EmjumpStepS(mem);
    const float c2 = s * (s - 1.0f) * 0.5f;
    const float c3 = c2 * (s - 2.0f) / 3.0f;
    return ReadF32(mem, b + ST_POS) + s * ReadF32(mem, b + ST_VEL) +
           c2 * ReadF32(mem, b + ST_ACC) + c3 * jerk;
}

float MhxxFpsFixes::ComputeEmjumpVel(u32 status_base, int axis, float jerk,
                                     const ReadOnlyMemoryView& mem) const {
    if (status_base == 0u) {
        return 0.0f;
    }
    const u32 b = status_base + 4u * static_cast<u32>(axis);
    if (!mem.IsReadable(b + ST_VEL, sizeof(float)) || !mem.IsReadable(b + ST_ACC, sizeof(float))) {
        return 0.0f;
    }
    const float s = EmjumpStepS(mem);
    return ReadF32(mem, b + ST_VEL) + s * ReadF32(mem, b + ST_ACC) +
           s * (s - 1.0f) * 0.5f * jerk;
}

float MhxxFpsFixes::ComputeEmjumpAcc(u32 status_base, int axis, float jerk,
                                     const ReadOnlyMemoryView& mem) const {
    if (status_base == 0u) {
        return 0.0f;
    }
    const u32 b = status_base + 4u * static_cast<u32>(axis);
    if (!mem.IsReadable(b + ST_ACC, sizeof(float))) {
        return 0.0f;
    }
    return ReadF32(mem, b + ST_ACC) + EmjumpStepS(mem) * jerk;
}

float MhxxFpsFixes::ComputeEmjumpLaunch(u32 status_base, u32 en, float v_in,
                                        const ReadOnlyMemoryView& mem) const {
    float v = v_in;
    if (emjump_enabled && status_base != 0u && en != 0u &&
        mem.IsReadable(en + ENT_STEP, sizeof(float)) &&
        mem.IsReadable(status_base + ST_ACC + 4u, sizeof(float))) {
        const float t = ReadF32(mem, en + ENT_STEP);
        const float a = ReadF32(mem, status_base + ST_ACC + 4u);
        if (t > 0.0f && t < HIGH_FPS_MAX_STEP) {
            v = (2.0f * v + 2.0f * a - 0.5f * t * t * a) / t;
        }
    }
    return v;
}

MhxxFpsFixes::ActiveHop MhxxFpsFixes::ApplyPlesiothHopPre(u32 en, const ReadOnlyMemoryView& mem) {
    ActiveHop hop{};
    if (en == 0u || !mem.IsReadable(en + EN_STATUS, sizeof(u32)) ||
        !mem.IsReadable(en + ENT_STEP, sizeof(float))) {
        return hop;
    }
    const u32 st = mem.Read32(en + EN_STATUS);
    if (st == 0u || !mem.IsReadable(st + ST_VEL + 4u, sizeof(float)) ||
        !mem.IsReadable(st + ST_ACC + 4u, sizeof(float)) ||
        !mem.IsReadable(st + ST_POS + 4u, sizeof(float))) {
        return hop;
    }

    const float step = ReadF32(mem, en + ENT_STEP);
    const float v = ReadF32(mem, st + ST_VEL + 4u);
    const float a = ReadF32(mem, st + ST_ACC + 4u);
    const float y0 = ReadF32(mem, st + ST_POS + 4u);

    int k = 0;
    while (k < HOP_SLOTS - 1 && hop_slots[k].st != 0u && hop_slots[k].st != st) {
        ++k;
    }
    const bool cont = hop_slots[k].st == st &&
                      std::fabs(v - (hop_slots[k].v + a * step)) <=
                          EPS + 0.01f * std::fabs(a * step);
    const float t = cont ? (hop_slots[k].t + step) : step;
    hop_slots[k].st = st;
    hop_slots[k].t = t;
    hop_slots[k].v = v;

    hop.st = st;
    hop.step = step;
    hop.t = t;
    hop.v = v;
    hop.a = a;
    hop.y0 = y0;
    return hop;
}

float MhxxFpsFixes::ComputePlesiothHopClampY(const ActiveHop& hop, float ground_y) {
    if (hop.st == 0u || !(hop.step > 0.0f && hop.step < HIGH_FPS_MAX_STEP) ||
        hop.t >= SWITCH_STEP - C30_FIRE_EPS || !(hop.v > 0.0f)) {
        return ground_y;
    }
    const float left = SWITCH_STEP - hop.t;
    const float rise = hop.v * left + 0.5f * hop.a * left * left;
    if (!(rise > 0.0f)) {
        return ground_y;
    }
    return (hop.y0 + rise <= ground_y) ? (ground_y - rise) : hop.y0;
}

float MhxxFpsFixes::EmturnCarryFor(u32 en, float add, bool keep) {
    int s = 0;
    while (s < TURN_SLOTS && turn_carry[s].en != en) {
        ++s;
    }
    if (s == TURN_SLOTS) {
        if (!keep) {
            return add;
        }
        s = static_cast<int>(turn_carry_next++ & static_cast<u32>(TURN_SLOTS - 1));
        turn_carry[s].en = en;
        turn_carry[s].frac = 0.0f;
    }
    const float v = add + turn_carry[s].frac;
    turn_carry[s].frac = keep ? (v - std::trunc(v)) : 0.0f;
    return v;
}

float MhxxFpsFixes::ComputeEmturnDiv(u32 en, float a, float b, float half_step) {
    const float q = a / b;
    if (!emturn_enabled || !(half_step > 0.0f && half_step < HIGH_FPS_MAX_HALF_STEP)) {
        return EmturnCarryFor(en, q, false);
    }
    return EmturnCarryFor(en, q * half_step * half_step, true);
}

float MhxxFpsFixes::ComputeEmturnPerUpdate(u32 en, float a, float b,
                                           const ReadOnlyMemoryView& mem) {
    const float q = a / b;
    const float half_step = (en != 0u && mem.IsReadable(en + ENT_STEP, sizeof(float)))
                                ? ReadF32(mem, en + ENT_STEP) * 0.5f
                                : 1.0f;
    if (!emturn_enabled || !(half_step > 0.0f && half_step < HIGH_FPS_MAX_HALF_STEP)) {
        return EmturnCarryFor(en, q, false);
    }
    return EmturnCarryFor(en, q * half_step, true);
}

float MhxxFpsFixes::ComputeEmtimerSub(u32 en, float lhs, float rhs,
                                      const ReadOnlyMemoryView& mem) const {
    if (!emtimer_enabled || en == 0u || !mem.IsReadable(en + ENT_STEP, sizeof(float))) {
        return lhs - rhs;
    }
    const float step = ReadF32(mem, en + ENT_STEP);
    const float dec = (step > 0.0f && step < HIGH_FPS_MAX_STEP) ? (step * 0.5f) : rhs;
    return lhs - dec;
}

// -----------------------------------------------------------------------------
// P2: mashrate, buffcycle, ballista, plcarry (strictly read-only)
// -----------------------------------------------------------------------------

u32 MhxxFpsFixes::ApplyMashRate(u32 pl, const ReadOnlyMemoryView& mem) {
    if (pl == 0u || !mem.IsReadable(pl + ENT_STEP, sizeof(float)) ||
        !mem.IsReadable(pl + PL_LOCAL, 1u) || !mem.IsReadable(pl + PL_NEW, sizeof(u16)) ||
        !mem.IsReadable(pl + PL_STATE, 3u * sizeof(u32))) {
        return 0u;
    }

    const float step = ReadF32(mem, pl + ENT_STEP);
    if (!mashrate_enabled || !(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        if ((mem.Read8(pl + PL_LOCAL) & 1u) == 0u) {
            return 0u;
        }
        const bool btn = (mem.Read16(pl + PL_NEW) & 0x05F0u) != 0u;
        const bool stk = (mem.Read32(pl + PL_STATE_NEW) & 0x00FF0000u) != 0u;
        return (btn || stk) ? 1u : 0u;
    }

    int s = 0;
    while (s < MASH_SLOTS - 1 && mash_slots[s].pl != 0u && mash_slots[s].pl != pl) {
        ++s;
    }
    if (mash_slots[s].pl != pl || frame_counter - mash_slots[s].update > 1u) {
        const u32 cur_state = mem.Read32(pl + PL_STATE);
        const u32 cur_rel = mem.Read32(pl + PL_STATE_REL);
        const u32 cur_new = mem.Read32(pl + PL_STATE_NEW);
        // Reconstruct previous-update state from 3DS (cur, released, newly-pressed):
        const u32 prev_state = (cur_state & ~cur_new) | cur_rel;
        mash_slots[s].pl = pl;
        mash_slots[s].state = prev_state & MASH_BITS;
        mash_slots[s].t = 0.0f;
        mash_slots[s].got = false;
    }

    if (mash_slots[s].update != frame_counter) {
        mash_slots[s].update = frame_counter;
        mash_slots[s].t += step;
        if (mash_slots[s].t < SWITCH_STEP - EPS) {
            mash_slots[s].got = false;
        } else {
            const u32 state = mem.Read32(pl + PL_STATE) & MASH_BITS;
            const bool local = (mem.Read8(pl + PL_LOCAL) & 1u) != 0u;
            mash_slots[s].got = local && ((state & ~mash_slots[s].state) != 0u);
            mash_slots[s].state = state;
            mash_slots[s].t = std::fmod(mash_slots[s].t, SWITCH_STEP);
        }
    }
    return mash_slots[s].got ? 1u : 0u;
}

u32 MhxxFpsFixes::ComputeBuffcycleReload() const {
    return buffcycle_enabled ? (20u * BUFFCYCLE_UNIT) : 20u;
}

u32 MhxxFpsFixes::ComputeBuffcycleTick(const ReadOnlyMemoryView& mem) const {
    if (!buffcycle_enabled) {
        return 1u;
    }
    const float step = ReadSystemStep(mem);
    const float scale = (step > 0.0f && step < HIGH_FPS_MAX_STEP) ? (step * 0.5f) : 1.0f;
    const u32 dec = static_cast<u32>(std::lround(static_cast<double>(BUFFCYCLE_UNIT) * scale));
    return dec > 0u ? dec : 1u;
}

float* MhxxFpsFixes::BallistaCarryOf(u32 pl, bool make) {
    for (int i = 0; i < BALLISTA_SLOTS; ++i) {
        if (ballista_carry[i].pl == pl) {
            return &ballista_carry[i].frac;
        }
    }
    if (!make) {
        return nullptr;
    }
    const int i = static_cast<int>(ballista_carry_next++ & static_cast<u32>(BALLISTA_SLOTS - 1));
    ballista_carry[i].pl = pl;
    ballista_carry[i].frac = 0.0f;
    return &ballista_carry[i].frac;
}

float MhxxFpsFixes::ComputeBallistaAimAdd(u32 pl, float aim, float add,
                                          const ReadOnlyMemoryView& mem) {
    const float step = (pl != 0u && mem.IsReadable(pl + ENT_STEP, sizeof(float)))
                           ? ReadF32(mem, pl + ENT_STEP)
                           : SWITCH_STEP;
    if (!ballista_enabled || !(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        if (float* c = BallistaCarryOf(pl, false)) {
            *c = 0.0f;
        }
        return aim + add;
    }
    float* c = BallistaCarryOf(pl, true);
    const float v = add * step * 0.5f + *c;
    const float out = aim + v;
    *c = (out > -BALLISTA_AIM_MAX && out < BALLISTA_AIM_MAX) ? (v - std::trunc(v)) : 0.0f;
    return out;
}

float MhxxFpsFixes::ComputePlcarryPush(u32 pl, const ReadOnlyMemoryView& mem) const {
    if (!plcarry_enabled || pl == 0u || !mem.IsReadable(pl + ENT_STEP, sizeof(float))) {
        return 2.5f;
    }
    const float step = ReadF32(mem, pl + ENT_STEP);
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        return 2.5f;
    }
    return 2.5f * step * 0.5f;
}

// -----------------------------------------------------------------------------
// Issue #23 core: Shellstep (W04/W10) — strictly read-only, register-staged
// -----------------------------------------------------------------------------

int MhxxFpsFixes::HeldSlot(u32 shell) const {
    for (int i = 0; i < MAX_HELD; ++i) {
        if (held_shells[i].shell == shell) {
            return i;
        }
    }
    return -1;
}

int MhxxFpsFixes::LastSlot(u32 shell) const {
    for (int i = 0; i < MAX_HELD; ++i) {
        if (last_shells[i].shell == shell) {
            return i;
        }
    }
    return -1;
}

int MhxxFpsFixes::ArrowSlot(u32 shell) const {
    for (int i = 0; i < MAX_HELD; ++i) {
        if (arrows[i].shell == shell) {
            return i;
        }
    }
    return -1;
}

void MhxxFpsFixes::ApplyW04Hit(u32 shell, const ReadOnlyMemoryView& mem) {
    if (!shellstep_enabled || shell == 0u || !mem.IsReadable(shell + SH_STEP, sizeof(float)) ||
        !mem.IsReadable(shell + SH_AGE, sizeof(float))) {
        return;
    }
    const float step = ReadF32(mem, shell + SH_STEP);
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        return;
    }
    int l = LastSlot(shell);
    if (l < 0) {
        l = LastSlot(0u);
    }
    if (l < 0) {
        l = 0;
    }
    last_shells[l].shell = shell;
    last_shells[l].age = ReadF32(mem, shell + SH_AGE);

    int k = HeldSlot(shell);
    if (k < 0) {
        k = HeldSlot(0u);
    }
    if (k < 0) {
        k = 0;
    }
    held_shells[k].shell = shell;
    held_shells[k].left = STOP_FRAMES - step;
}

float MhxxFpsFixes::ComputeW04AgeScale(u32 shell, const ReadOnlyMemoryView& mem) {
    if (active_shell_move.shell == shell) {
        active_shell_move = {};
    }
    if (!shellstep_enabled || shell == 0u || !mem.IsReadable(shell + SH_STEP, sizeof(float)) ||
        !mem.IsReadable(shell + SH_AGE, sizeof(float))) {
        return 1.0f;
    }

    const float step = ReadF32(mem, shell + SH_STEP);
    const float age0 = ReadF32(mem, shell + SH_AGE);

    int l = LastSlot(shell);
    if (l >= 0 && !(age0 >= last_shells[l].age && age0 < last_shells[l].age + HIT_FLIGHT)) {
        last_shells[l].shell = 0u;
        l = -1;
    }

    float keep = 1.0f;
    const int k = HeldSlot(shell);
    if (k >= 0) {
        const float hold = step > 0.0f ? std::fmin(held_shells[k].left, step) : 0.0f;
        keep = step > 0.0f ? 1.0f - hold / step : 1.0f;
        held_shells[k].left -= hold;
        if (!(held_shells[k].left > 0.0f)) {
            held_shells[k].shell = 0u;
        }
        active_shell_move.shell = shell;
        active_shell_move.keep = keep;
        active_shell_move.over_dt = 0.0f;
    }

    const float due = (l >= 0) ? (last_shells[l].age + HIT_FLIGHT) : 0.0f;
    const float end = age0 + step;
    float end30 = end;
    if (step > 0.0f && step < HIGH_FPS_MAX_STEP && due > 0.0f && age0 < due - EPS && end > due) {
        end30 = due;
    }

    if (!(step > 0.0f)) {
        return 1.0f;
    }
    return ((end30 - age0) * keep) / step;
}

float MhxxFpsFixes::ComputeShellCritAge(u32 shell, const ReadOnlyMemoryView& mem) const {
    if (shell == 0u || !mem.IsReadable(shell + SH_AGE, sizeof(float))) {
        return 0.0f;
    }
    const float age = ReadF32(mem, shell + SH_AGE);
    if (!shellstep_enabled || !mem.IsReadable(shell + SH_STEP, sizeof(float))) {
        return age;
    }
    const float step = ReadF32(mem, shell + SH_STEP);
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        return age;
    }
    const float steps30 = std::fmax(1.0f, std::ceil((age - 0.05f) / SWITCH_STEP));
    return SWITCH_STEP * steps30 + EPS;
}

void MhxxFpsFixes::ApplyW10Hit(u32 shell, const ReadOnlyMemoryView& mem) {
    if (!shellstep_enabled || shell == 0u || !mem.IsReadable(shell + SH_STEP, sizeof(float)) ||
        !mem.IsReadable(shell + AR_SLOW, sizeof(float))) {
        return;
    }
    const float step = ReadF32(mem, shell + SH_STEP);
    const float timer_init = ReadF32(mem, shell + AR_SLOW);
    // At 0x0050AC74/0x0050ADC8, AR_SLOW was just initialized before 0x0050AEB0 decrements it by
    // step on the hit update, so timer_init == timer_after_update + step.
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP) || !(timer_init > step + EPS)) {
        return;
    }
    const float from = SWITCH_STEP * std::ceil((timer_init - SWITCH_STEP) / SWITCH_STEP - EPS);
    int k = ArrowSlot(shell);
    if (k < 0) {
        k = ArrowSlot(0u);
    }
    if (k < 0) {
        k = 0;
    }
    arrows[k].shell = shell;
    arrows[k].since = step;
    arrows[k].slow_from = from > 0.0f ? from : 0.0f;
    arrows[k].hit_at = arrows[k].slow_from + SWITCH_STEP;
    arrows[k].after = 0.0f;
    arrows[k].after_slowed = 0.0f;
    arrows[k].slowed = false;

    if (active_shell_move.shell == shell) {
        active_shell_move = {};
    }
    if (w10_rearm_pending.shell == shell) {
        w10_rearm_pending = {};
    }
    if (w10_slowdown_pending.shell == shell) {
        w10_slowdown_pending = {};
    }
}

float MhxxFpsFixes::ComputeW10AgeScale(u32 shell, const ReadOnlyMemoryView& mem) {
    if (active_shell_move.shell == shell) {
        active_shell_move = {};
    }
    if (w10_rearm_pending.shell == shell) {
        w10_rearm_pending = {};
    }
    if (w10_slowdown_pending.shell == shell) {
        w10_slowdown_pending = {};
    }

    if (!shellstep_enabled || shell == 0u || !mem.IsReadable(shell + SH_STEP, sizeof(float)) ||
        !mem.IsReadable(shell + SH_AGE, sizeof(float)) ||
        !mem.IsReadable(shell + AR_SLOW, sizeof(float))) {
        return 1.0f;
    }

    const float step = ReadF32(mem, shell + SH_STEP);
    const float age0 = ReadF32(mem, shell + SH_AGE);
    const int k = ArrowSlot(shell);

    const float due = (k >= 0) ? (age0 + arrows[k].hit_at - arrows[k].since) : 0.0f;
    const float end = age0 + step;
    float end30 = end;
    if (step > 0.0f && step < HIGH_FPS_MAX_STEP && due > 0.0f && age0 < due - EPS && end > due) {
        end30 = due;
    }

    if (k >= 0 && step > 0.0f) {
        const float timer0 = ReadF32(mem, shell + AR_SLOW);
        const float t0 = arrows[k].since;
        const float t1 = t0 + step;
        arrows[k].since = t1;

        const float slow = std::clamp(
            std::fmin(t1, arrows[k].hit_at) - std::fmax(t0, arrows[k].slow_from), 0.0f, step);
        const float wait = std::clamp(t1 - std::fmax(t0, arrows[k].hit_at), 0.0f, step);

        float keep = 1.0f;
        const bool expires_now = (timer0 > 0.0f) && !((timer0 - step) > 0.0f);

        if (!arrows[k].slowed && expires_now) {
            w10_rearm_pending = {shell, step};
            w10_slowdown_pending = {shell, arrows[k].after, arrows[k].after_slowed};
            arrows[k].slowed = true;
        } else if (!arrows[k].slowed && !(timer0 > 0.0f)) {
            arrows[k].shell = 0u;
        } else if (!arrows[k].slowed && slow > 0.0f) {
            keep -= slow * (1.0f - arrow_factor) / step;
            arrows[k].after += slow;
            arrows[k].after_slowed += slow * arrow_factor;
        }

        if (arrows[k].shell != 0u) {
            keep = std::fmax(0.0f, keep - wait / step);
            active_shell_move.shell = shell;
            active_shell_move.keep = keep;
            active_shell_move.over_dt = 0.0f;
            if (t1 >= arrows[k].hit_at - EPS) {
                arrows[k].shell = 0u;
            }
        }
    }

    if (!(step > 0.0f)) {
        return 1.0f;
    }
    return (end30 - age0) / step;
}

float MhxxFpsFixes::ComputeW10RearmWait(u32 shell, float default_wait,
                                        const ReadOnlyMemoryView& mem) {
    if (!shellstep_enabled || shell == 0u || w10_rearm_pending.shell != shell) {
        return default_wait;
    }
    const float step = w10_rearm_pending.step > 0.0f
                           ? w10_rearm_pending.step
                           : (mem.IsReadable(shell + SH_STEP, sizeof(float))
                                  ? ReadF32(mem, shell + SH_STEP)
                                  : SWITCH_STEP);
    w10_rearm_pending = {};
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP) || !(default_wait > 0.0f)) {
        return default_wait;
    }
    return std::fmax(0.0f, default_wait - (SWITCH_STEP - step));
}

void MhxxFpsFixes::ObserveW10Slowdown(u32 shell, float factor) {
    if (!shellstep_enabled || shell == 0u || w10_slowdown_pending.shell != shell) {
        return;
    }
    const float over = w10_slowdown_pending.after_slowed - factor * w10_slowdown_pending.after;
    w10_slowdown_pending = {};
    if (factor > 0.0f && factor < 1.0f) {
        arrow_factor = factor;
    }
    if (factor > 0.0f) {
        if (active_shell_move.shell != shell) {
            active_shell_move.shell = shell;
            active_shell_move.keep = 1.0f;
            active_shell_move.over_dt = 0.0f;
        }
        // Because AR_VEL is scaled by `factor` (v_new = factor * v0), subtracting `over / factor`
        // from the movement dt produces `v_new * (dt * keep - over / factor) = v_new * dt * keep -
        // v0 * over`, matching upstream's exact position correction without writing guest RAM.
        active_shell_move.over_dt += over / factor;
    }
}

float MhxxFpsFixes::ConsumeShellMoveStep(u32 shell, float base_dt) {
    if (shell == 0u || active_shell_move.shell != shell) {
        return base_dt;
    }
    const float keep = active_shell_move.keep;
    const float over_dt = active_shell_move.over_dt;
    active_shell_move = {};
    return base_dt * keep - over_dt;
}

// -----------------------------------------------------------------------------
// Private SVC dispatcher (strictly read-only, zero guest stack writes, zero trampolines)
// -----------------------------------------------------------------------------

bool MhxxFpsFixes::HandleSvc(u32 swi, ARM_Interface& cpu, Memory::MemorySystem& memory) {
    if ((!active && !limiter_sleep_active) || swi < SVC_FIRST ||
        swi >= SVC_CRO_BASE + static_cast<u32>(CRO_SPEC_COUNT)) {
        return false;
    }
    CitraReadOnlyMemoryView mem{memory};
    return HandleSvc(swi, cpu, mem);
}

bool MhxxFpsFixes::HandleSvc(u32 swi, ARM_Interface& cpu, const ReadOnlyMemoryView& mem) {
    if ((!active && !limiter_sleep_active) || swi < SVC_FIRST ||
        swi >= SVC_CRO_BASE + static_cast<u32>(CRO_SPEC_COUNT)) {
        return false;
    }
    if (swi == SVC_LIMITER_SLEEP) {
        u32 r0 = cpu.GetReg(0);
        u32 r1 = cpu.GetReg(1);
        u32 cpsr = cpu.GetCPSR();
        VAddr next_pc = FN_LIMITER_CMP + 4u;
        if (limiter_sleep_active) {
            ApplyLimiterSleep(r0, cpsr, r0, r1, cpsr, next_pc);
        } else {
            cpsr = ComputeArmCmpCpsr(r0, 0x40000000u, cpsr);
        }
        cpu.SetReg(0, r0);
        cpu.SetReg(1, r1);
        cpu.SetCPSR(cpsr);
        cpu.SetPC(next_pc);
        return true;
    }
    if (!active) {
        return false;
    }

    auto return_to_addr = [](ARM_Interface& target, VAddr addr) {
        if ((addr & 1u) != 0u) {
            target.SetCPSR(target.GetCPSR() | CPSR_THUMB_BIT);
            target.SetPC(addr & ~1u);
        } else {
            target.SetCPSR(target.GetCPSR() & ~CPSR_THUMB_BIT);
            target.SetPC(addr & ~3u);
        }
    };

    switch (swi) {
    // -------------------------------------------------------------------------
    // Issue #23 core: atkstep (register-only, zero guest writes, zero trampolines)
    // -------------------------------------------------------------------------
    case SVC_ATK_ENTER: {
        const u32 at = cpu.GetReg(0);
        ApplyAtkPre(at, mem);
        cpu.SetReg(4, at); // Emulate `mov r4, r0`
        cpu.SetPC(FN_ATK_ENTER + 4u);
        return true;
    }
    case SVC_ATK_LOAD_DELAY: {
        float delay = 0.0f;
        bool force_zero_crossing = false;
        ResolveAtkDelayLoad(cpu.GetReg(4), mem, delay, force_zero_crossing);
        if (force_zero_crossing) {
            SetFloatReg(cpu, 0, 0.0f);
            SetFloatReg(cpu, 1, 0.0f);
            cpu.SetPC(FN_ATK_DELAY_SUB);
        } else {
            SetFloatReg(cpu, 0, delay);
            cpu.SetPC(FN_ATK_LOAD_DELAY + 4u);
        }
        return true;
    }
    case SVC_ATK_LOAD_OPEN_A: {
        SetFloatReg(cpu, 0, ResolveAtkOpenLoad(cpu.GetReg(4), mem));
        cpu.SetPC(FN_ATK_LOAD_OPEN_A + 4u);
        return true;
    }
    case SVC_ATK_LOAD_OPEN_B: {
        SetFloatReg(cpu, 2, ResolveAtkOpenLoad(cpu.GetReg(4), mem));
        cpu.SetPC(FN_ATK_LOAD_OPEN_B + 4u);
        return true;
    }
    case SVC_ATK_EXIT: {
        const u32 at = cpu.GetReg(4);
        ApplyAtkPost(at, mem);
        // Emulate `pop {r4, r5, r6, r7, r8, pc}` cleanly using read-only stack access.
        const VAddr sp = cpu.GetReg(13);
        if (mem.IsReadable(sp, 24u)) {
            cpu.SetReg(4, mem.Read32(sp + 0u));
            cpu.SetReg(5, mem.Read32(sp + 4u));
            cpu.SetReg(6, mem.Read32(sp + 8u));
            cpu.SetReg(7, mem.Read32(sp + 12u));
            cpu.SetReg(8, mem.Read32(sp + 16u));
            const VAddr ret_pc = mem.Read32(sp + 20u);
            cpu.SetReg(13, sp + 24u);
            return_to_addr(cpu, ret_pc);
        } else {
            return_to_addr(cpu, cpu.GetReg(14));
        }
        return true;
    }

    // -------------------------------------------------------------------------
    // Issue #23 core: pushstep (zero-trampoline mid-function hook)
    // -------------------------------------------------------------------------
    case SVC_PUSH_MID: {
        if (ShouldRunPushPass(mem)) {
            cpu.SetReg(0, cpu.GetReg(4)); // Emulate `mov r0, r4`
            cpu.SetPC(FN_SPUSH_MID + 4u);
        } else {
            cpu.SetPC(FN_SPUSH_EPILOGUE); // Skip push pass; unwind via real epilogue
        }
        return true;
    }

    // -------------------------------------------------------------------------
    // Issue #23 core: poslock (zero-trampoline register hook)
    // -------------------------------------------------------------------------
    case SVC_POSLOCK: {
        SetFloatReg(cpu, 0, ApplyPosLock(cpu.GetReg(0), mem));
        cpu.SetPC(FN_POSLOCK_LOAD + 4u);
        return true;
    }

    // -------------------------------------------------------------------------
    // Issue #23 core: shellstep W04 & W10 (strictly read-only, zero trampolines)
    // -------------------------------------------------------------------------
    case SVC_W04_HIT: {
        ApplyW04Hit(cpu.GetReg(4), mem);
        cpu.SetReg(1, cpu.GetReg(1) + 1u); // Emulate `add r1, r1, #1`
        cpu.SetPC(FN_W04_HIT + 4u);
        return true;
    }
    case SVC_W04_AGE: {
        const float scale = ComputeW04AgeScale(cpu.GetReg(4), mem);
        SetFloatReg(cpu, 0, GetFloatReg(cpu, 16) * scale);
        cpu.SetPC(FN_W04_AGE + 4u);
        return true;
    }
    case SVC_W04_CRIT_AGE: {
        SetFloatReg(cpu, 1, ComputeShellCritAge(cpu.GetReg(4), mem));
        cpu.SetPC(FN_W04_CRIT_AGE + 4u);
        return true;
    }
    case SVC_W10_HIT_PIERCE: {
        ApplyW10Hit(cpu.GetReg(4), mem);
        cpu.SetReg(1, 0u); // Emulate `mov r1, #0`
        cpu.SetPC(FN_W10_HIT_PIERCE + 4u);
        return true;
    }
    case SVC_W10_HIT_HEAVY: {
        ApplyW10Hit(cpu.GetReg(4), mem);
        const VAddr addr = cpu.GetReg(5) + 0x270u;
        if (mem.IsReadable(addr, sizeof(u32))) {
            cpu.SetReg(0, mem.Read32(addr)); // Emulate `ldr r0, [r5, #0x270]`
        }
        cpu.SetPC(FN_W10_HIT_HEAVY + 4u);
        return true;
    }
    case SVC_W10_AGE: {
        const float scale = ComputeW10AgeScale(cpu.GetReg(4), mem);
        SetFloatReg(cpu, 0, GetFloatReg(cpu, 17) * scale);
        cpu.SetPC(FN_W10_AGE + 4u);
        return true;
    }
    case SVC_W10_REARM_HEAVY: {
        const float wait = ComputeW10RearmWait(cpu.GetReg(4), GetFloatReg(cpu, 17), mem);
        SetFloatReg(cpu, 0, wait);
        cpu.SetPC(FN_W10_REARM_HEAVY + 4u);
        return true;
    }
    case SVC_W10_REARM_PIERCE: {
        const float wait = ComputeW10RearmWait(cpu.GetReg(4), GetFloatReg(cpu, 17), mem);
        SetFloatReg(cpu, 0, wait);
        cpu.SetPC(FN_W10_REARM_PIERCE + 4u);
        return true;
    }
    case SVC_W10_SLOWDOWN: {
        const VAddr literal_addr = FN_W10_SLOWDOWN + 8u + 0x54u; // 0x0050B2E0 (0.7f)
        const float factor =
            mem.IsReadable(literal_addr, sizeof(float)) ? ReadF32(mem, literal_addr) : 0.7f;
        ObserveW10Slowdown(cpu.GetReg(4), factor);
        SetFloatReg(cpu, 0, factor);
        cpu.SetPC(FN_W10_SLOWDOWN + 4u);
        return true;
    }
    case SVC_W10_CRIT_AGE: {
        SetFloatReg(cpu, 0, ComputeShellCritAge(cpu.GetReg(7), mem));
        cpu.SetPC(FN_W10_CRIT_AGE + 4u);
        return true;
    }
    case SVC_SHELL_MOVE_1: {
        const u32 shell = cpu.GetReg(0);
        const float base_dt =
            (shell != 0u && mem.IsReadable(shell + SH_STEP, sizeof(float)))
                ? ReadF32(mem, shell + SH_STEP)
                : 0.0f;
        SetFloatReg(cpu, 0, ConsumeShellMoveStep(shell, base_dt));
        cpu.SetPC(FN_SHELL_MOVE_1 + 4u);
        return true;
    }
    case SVC_SHELL_MOVE_2: {
        const u32 shell = cpu.GetReg(4);
        const float base_dt = GetFloatReg(cpu, 16) * GetFloatReg(cpu, 0);
        SetFloatReg(cpu, 0, ConsumeShellMoveStep(shell, base_dt));
        cpu.SetPC(FN_SHELL_MOVE_2 + 4u);
        return true;
    }

    // -------------------------------------------------------------------------
    // P0: combowin_pad, combowin & stageview
    // -------------------------------------------------------------------------
    case SVC_COMBOWIN_PAD: {
        u32 held32 = cpu.GetReg(9);
        u32 rel32 = cpu.GetReg(8);
        u32 new32 = cpu.GetReg(7);
        // Emulate `cmp r0, #0; beq 0x319F50; bic sb/r8/r7, #0x80`
        if (cpu.GetReg(0) != 0u) {
            held32 &= ~0x80u;
            rel32 &= ~0x80u;
            new32 &= ~0x80u;
        }
        ApplyCombowinPad(cpu.GetReg(5), held32, rel32, new32, mem);
        cpu.SetReg(9, held32);
        cpu.SetReg(8, rel32);
        cpu.SetReg(7, new32);
        cpu.SetPC(FN_COMBOWIN_PAD_STORE);
        return true;
    }
    case SVC_COMBOWIN_BEGIN: {
        ApplyCombowinBegin(cpu.GetReg(5), mem);
        const VAddr addr = cpu.GetReg(4) + 0x50u;
        if (mem.IsReadable(addr, sizeof(u32))) {
            cpu.SetReg(1, mem.Read32(addr)); // Emulate `ldr r1, [r4, #0x50]`
        }
        cpu.SetPC(FN_COMBOWIN_BEGIN + 4u);
        return true;
    }
    case SVC_COMBOWIN_TICK: {
        SetFloatReg(cpu, 1, ComputeCombowinTick(mem));
        cpu.SetPC(FN_COMBOWIN_TICK + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_0: {
        cpu.SetReg(0, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), false, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_0 + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_1: {
        cpu.SetReg(0, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), false, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_1 + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_2: {
        cpu.SetReg(2, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), false, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_2 + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_3: {
        cpu.SetReg(0, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), true, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_3 + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_4: {
        cpu.SetReg(0, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), true, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_4 + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_5: {
        cpu.SetReg(0, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), false, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_5 + 4u);
        return true;
    }
    case SVC_COMBOWIN_LOAD_6: {
        cpu.SetReg(0, ResolveCombowinNewWord(cpu.GetReg(5), cpu.GetReg(4), false, mem));
        cpu.SetPC(FN_COMBOWIN_LOAD_6 + 4u);
        return true;
    }
    case SVC_COMBOWIN_END: {
        ApplyCombowinEnd(cpu.GetReg(5));
        const VAddr addr = cpu.GetReg(4);
        if (mem.IsReadable(addr, 1u)) {
            cpu.SetReg(0, mem.Read8(addr)); // Emulate `ldrb r0, [r4]`
        }
        cpu.SetPC(FN_COMBOWIN_END + 4u);
        return true;
    }
    case SVC_STAGEVIEW_PUSH: {
        if (ShouldSkipStageviewPush(cpu.GetReg(5), mem)) {
            cpu.SetPC(FN_STAGEVIEW_SKIP_TARGET);
        } else {
            const VAddr addr = cpu.GetReg(4);
            if (mem.IsReadable(addr, sizeof(u32))) {
                cpu.SetReg(0, mem.Read32(addr)); // Emulate `ldr r0, [r4]`
            }
            cpu.SetPC(FN_STAGEVIEW_PUSH + 4u);
        }
        return true;
    }

    // -------------------------------------------------------------------------
    // P1: emstall, hatestep, noticestep, emjump (code.bin)
    // -------------------------------------------------------------------------
    case SVC_EMSTALL_1: {
        const float scale = ComputeEmstallScale(cpu.GetReg(4), mem);
        SetFloatReg(cpu, 1, GetFloatReg(cpu, 1) + GetFloatReg(cpu, 16) * GetFloatReg(cpu, 0) * scale);
        cpu.SetPC(FN_EMSTALL_1 + 4u);
        return true;
    }
    case SVC_EMSTALL_2: {
        const float scale = ComputeEmstallScale(cpu.GetReg(4), mem);
        SetFloatReg(cpu, 0, GetFloatReg(cpu, 0) + GetFloatReg(cpu, 16) * scale);
        cpu.SetPC(FN_EMSTALL_2 + 4u);
        return true;
    }
    case SVC_EMSTALL_3: {
        const float scale = ComputeEmstallScale(cpu.GetReg(4), mem);
        SetFloatReg(cpu, 0, GetFloatReg(cpu, 0) + GetFloatReg(cpu, 16) * scale);
        cpu.SetPC(FN_EMSTALL_3 + 4u);
        return true;
    }
    case SVC_HATE_ENTER: {
        const u32 en = cpu.GetReg(0);
        float step = SWITCH_STEP;
        const HateStepAction act = ApplyHateStepPre(en, false, mem, step);
        if (act == HateStepAction::Skip) {
            active_hate_en = 0u;
            // Unwinds `0x008F1544: push {r4-fp, lr}` directly via real epilogue `pop {r4-fp, pc}`.
            cpu.SetPC(FN_HATE_EPILOGUE);
        } else {
            active_hate_en = (act == HateStepAction::RunWith2) ? en : 0u;
            cpu.SetReg(4, en); // Emulate `mov r4, r0`
            cpu.SetPC(FN_HATE_ENTER + 4u);
        }
        return true;
    }
    case SVC_HATE_STEP_0:
    case SVC_HATE_STEP_1:
    case SVC_HATE_STEP_2: {
        const u32 en = cpu.GetReg(4);
        const float val = (active_hate_en != 0u && active_hate_en == en)
                              ? SWITCH_STEP
                              : ((en != 0u && mem.IsReadable(en + ENT_STEP, sizeof(float)))
                                     ? ReadF32(mem, en + ENT_STEP)
                                     : SWITCH_STEP);
        SetFloatReg(cpu, 1, val);
        const VAddr next = (swi == SVC_HATE_STEP_0)
                               ? (FN_HATE_STEP_0 + 4u)
                               : ((swi == SVC_HATE_STEP_1) ? (FN_HATE_STEP_1 + 4u)
                                                           : (FN_HATE_STEP_2 + 4u));
        cpu.SetPC(next);
        return true;
    }
    case SVC_NOTICE_ENTER: {
        const u32 en = cpu.GetReg(0);
        float step = SWITCH_STEP;
        const HateStepAction act = ApplyHateStepPre(en, true, mem, step);
        if (act == HateStepAction::Skip) {
            active_notice_en = 0u;
            // Unwinds `0x008ADA98: push {r4-fp, lr}` directly via real epilogue `pop {r4-fp, pc}`.
            cpu.SetPC(FN_NOTICE_EPILOGUE);
        } else {
            active_notice_en = (act == HateStepAction::RunWith2) ? en : 0u;
            cpu.SetReg(6, en + 0x1000u); // Emulate `add r6, r0, #0x1000`
            cpu.SetPC(FN_NOTICE_ENTER + 4u);
        }
        return true;
    }
    case SVC_NOTICE_STEP_0:
    case SVC_NOTICE_STEP_1: {
        const u32 en = cpu.GetReg(7);
        const float val = (active_notice_en != 0u && active_notice_en == en)
                              ? SWITCH_STEP
                              : ((en != 0u && mem.IsReadable(en + ENT_STEP, sizeof(float)))
                                     ? ReadF32(mem, en + ENT_STEP)
                                     : SWITCH_STEP);
        SetFloatReg(cpu, 1, val);
        cpu.SetPC((swi == SVC_NOTICE_STEP_0) ? (FN_NOTICE_STEP_0 + 4u) : (FN_NOTICE_STEP_1 + 4u));
        return true;
    }
    case SVC_GROUND_ENTER: {
        const u32 en = cpu.GetReg(0);
        const VAddr lr = cpu.GetReg(14);
        if (emjump_enabled && cro_roEm010_base != 0u &&
            lr == cro_roEm010_base + RO_EM010_LR_HOP_MOVE) {
            active_plesioth_hop = ApplyPlesiothHopPre(en, mem);
        } else {
            active_plesioth_hop = {};
        }
        cpu.SetReg(0, en + 0x1000u); // Emulate `add r0, r0, #0x1000`
        cpu.SetPC(FN_GROUND + 4u);
        return true;
    }
    case SVC_GROUND_CLAMP: {
        const float s0 = GetFloatReg(cpu, 0);
        const float s1 = GetFloatReg(cpu, 1);
        bool ls_true = false;
        cpu.SetCPSR(ComputeVfpCompareCpsr(s0, s1, cpu.GetCPSR(), ls_true));
        if (ls_true && active_plesioth_hop.st != 0u && active_plesioth_hop.st == cpu.GetReg(0)) {
            SetFloatReg(cpu, 1, ComputePlesiothHopClampY(active_plesioth_hop, s1));
        }
        active_plesioth_hop = {};
        cpu.SetPC(FN_GROUND_CLAMP + 4u);
        return true;
    }
    case SVC_MOVE_ENTER: {
        const VAddr st_ptr_addr = cpu.GetReg(3) + 0xA8u;
        const u32 st = mem.IsReadable(st_ptr_addr, sizeof(u32)) ? mem.Read32(st_ptr_addr) : 0u;
        cpu.SetReg(1, st); // Emulate `ldr r1, [r3, #0xa8]`
        const VAddr lr = cpu.GetReg(14);
        const float t = GetFloatReg(cpu, 7);
        if (emjump_enabled && cro_roEm069_base != 0u &&
            lr == cro_roEm069_base + RO_EM069_LR_LIFT_MOVE && st != 0u && t > 0.0f &&
            t < HIGH_FPS_MAX_STEP) {
            seltas_lift_st = st;
            seltas_lift_step = t;
        } else {
            seltas_lift_st = 0u;
            seltas_lift_step = 0.0f;
        }
        cpu.SetPC(FN_MOVE_ENTER + 4u);
        return true;
    }
    case SVC_MOVE_ACC_SCALE: {
        float s1 = GetFloatReg(cpu, 1) * GetFloatReg(cpu, 2);
        if (seltas_lift_st != 0u && seltas_lift_st == cpu.GetReg(0) && seltas_lift_step > 0.0f) {
            s1 *= SWITCH_STEP / seltas_lift_step;
        }
        SetFloatReg(cpu, 1, s1);
        cpu.SetPC(FN_MOVE_ACC_SCALE + 4u);
        return true;
    }
    case SVC_MOVE_VEL_STEP: {
        const VAddr st_ptr_addr = cpu.GetReg(3) + 0xA8u;
        const u32 st = mem.IsReadable(st_ptr_addr, sizeof(u32)) ? mem.Read32(st_ptr_addr) : 0u;
        cpu.SetReg(0, st); // Emulate `ldr r0, [r3, #0xa8]`
        if (seltas_lift_st != 0u && seltas_lift_st == st) {
            SetFloatReg(cpu, 7, SWITCH_STEP);
            seltas_lift_st = 0u;
            seltas_lift_step = 0.0f;
        }
        cpu.SetPC(FN_MOVE_VEL_STEP + 4u);
        return true;
    }

    // -------------------------------------------------------------------------
    // P2: mashrate, buffcycle, ballista, plcarry
    // -------------------------------------------------------------------------
    case SVC_MASH: {
        cpu.SetReg(0, ApplyMashRate(cpu.GetReg(0), mem));
        return_to_addr(cpu, cpu.GetReg(14));
        return true;
    }
    case SVC_BUFFCYCLE_RELOAD: {
        cpu.SetReg(11, ComputeBuffcycleReload());
        cpu.SetPC(FN_BUFFCYCLE_RELOAD + 4u);
        return true;
    }
    case SVC_BUFFCYCLE_TICK_0: {
        const u32 dec = ComputeBuffcycleTick(mem);
        const u32 val = cpu.GetReg(0);
        cpu.SetReg(0, val > dec ? (val - dec) : 0u);
        cpu.SetPC(FN_BUFFCYCLE_TICK_0 + 4u);
        return true;
    }
    case SVC_BUFFCYCLE_TICK_1: {
        const u32 dec = ComputeBuffcycleTick(mem);
        const u32 val = cpu.GetReg(0);
        cpu.SetReg(0, val > dec ? (val - dec) : 0u);
        cpu.SetPC(FN_BUFFCYCLE_TICK_1 + 4u);
        return true;
    }
    case SVC_BALLISTA_ADD: {
        const float out = ComputeBallistaAimAdd(cpu.GetReg(4), GetFloatReg(cpu, 1),
                                                GetFloatReg(cpu, 0), mem);
        SetFloatReg(cpu, 1, out);
        cpu.SetPC(FN_BALLISTA_ADD + 4u);
        return true;
    }
    case SVC_PLCARRY_1: {
        SetFloatReg(cpu, 17, ComputePlcarryPush(cpu.GetReg(4), mem));
        cpu.SetPC(FN_PLCARRY_1 + 4u);
        return true;
    }
    case SVC_PLCARRY_2: {
        SetFloatReg(cpu, 17, ComputePlcarryPush(cpu.GetReg(4), mem));
        cpu.SetPC(FN_PLCARRY_2 + 4u);
        return true;
    }
    default:
        break;
    }

    // -------------------------------------------------------------------------
    // Dynamic CRO hooks (SVC_CRO_BASE .. SVC_CRO_BASE + CRO_SPEC_COUNT - 1)
    // All 32 CRO hooks only write VFP registers; game's own vstr writes guest RAM.
    // -------------------------------------------------------------------------
    if (swi >= SVC_CRO_BASE && swi < SVC_CRO_BASE + static_cast<u32>(CRO_SPEC_COUNT)) {
        const u32 idx = swi - SVC_CRO_BASE;
        const VAddr hook_vaddr = cro_hook_vaddr[idx];
        if (hook_vaddr == 0u) {
            return false;
        }
        const auto& spec = CRO_HOOK_SPECS[idx];
        switch (spec.kind) {
        case CroHookKind::EmjumpPos:
            SetFloatReg(cpu, spec.dst_sreg,
                        ComputeEmjumpPos(cpu.GetReg(spec.base_reg), spec.axis, spec.jerk, mem));
            break;
        case CroHookKind::EmjumpVel:
            SetFloatReg(cpu, spec.dst_sreg,
                        ComputeEmjumpVel(cpu.GetReg(spec.base_reg), spec.axis, spec.jerk, mem));
            break;
        case CroHookKind::EmjumpAcc:
            SetFloatReg(cpu, spec.dst_sreg,
                        ComputeEmjumpAcc(cpu.GetReg(spec.base_reg), spec.axis, spec.jerk, mem));
            break;
        case CroHookKind::EmjumpLaunch: {
            const float v_in = GetFloatReg(cpu, spec.lhs_sreg) * GetFloatReg(cpu, spec.rhs_sreg);
            SetFloatReg(cpu, spec.dst_sreg,
                        ComputeEmjumpLaunch(cpu.GetReg(spec.base_reg), cpu.GetReg(4), v_in, mem));
            break;
        }
        case CroHookKind::EmturnDiv: {
            const float res = ComputeEmturnDiv(cpu.GetReg(spec.base_reg),
                                               GetFloatReg(cpu, spec.lhs_sreg),
                                               GetFloatReg(cpu, spec.rhs_sreg),
                                               GetFloatReg(cpu, 21));
            SetFloatReg(cpu, spec.dst_sreg, res);
            break;
        }
        case CroHookKind::EmturnPerUpdate: {
            const float res = ComputeEmturnPerUpdate(cpu.GetReg(spec.base_reg),
                                                     GetFloatReg(cpu, spec.lhs_sreg),
                                                     GetFloatReg(cpu, spec.rhs_sreg), mem);
            SetFloatReg(cpu, spec.dst_sreg, res);
            break;
        }
        case CroHookKind::EmtimerSub: {
            const float res = ComputeEmtimerSub(cpu.GetReg(spec.base_reg),
                                                GetFloatReg(cpu, spec.lhs_sreg),
                                                GetFloatReg(cpu, spec.rhs_sreg), mem);
            SetFloatReg(cpu, spec.dst_sreg, res);
            break;
        }
        }
        cpu.SetPC(hook_vaddr + 4u);
        return true;
    }

    return false;
}

} // namespace Core
