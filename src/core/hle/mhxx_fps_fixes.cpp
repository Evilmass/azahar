// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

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
constexpr float STOP_FRAMES = 2.0f;
constexpr float HIT_FLIGHT = 4.0f;
constexpr float EPS = 0.001f;
constexpr u32 CPSR_THUMB_BIT = 1u << 5;

bool IsEnvEnabled(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

class CitraMemoryView final : public MhxxFpsFixes::MemoryView {
public:
    explicit CitraMemoryView(Memory::MemorySystem& memory_) : memory(memory_) {}

    bool IsReadable(VAddr addr) const override {
        return memory.GetPointer(addr) != nullptr;
    }

    u8 Read8(VAddr addr) override {
        return memory.Read8(addr);
    }

    u32 Read32(VAddr addr) override {
        return memory.Read32(addr);
    }

    void Write32(VAddr addr, u32 value) override {
        memory.Write32(addr, value);
    }

private:
    Memory::MemorySystem& memory;
};

} // namespace

MhxxFpsFixes::MhxxFpsFixes() {
    atkstep_enabled = !IsEnvEnabled("CITRA_NO_MHXX_ATKSTEP");
    shellstep_enabled = !IsEnvEnabled("CITRA_NO_MHXX_SHELLSTEP");
}

void MhxxFpsFixes::ClearState() {
    seen_atk.fill({});
    seen_atk_next = 0;
    held_shells.fill({});
    last_shells.fill({});
    arrows.fill({});
    arrow_factor = 1.0f;
    pending_atk.clear();
    pending_w04.clear();
    pending_w10.clear();
}

void MhxxFpsFixes::Reset() {
    active = false;
    ClearState();
}

void MhxxFpsFixes::OnGameLoaded(u64 title_id, Memory::MemorySystem& memory) {
    CitraMemoryView view{memory};
    OnGameLoaded(title_id, view);
}

void MhxxFpsFixes::OnGameLoaded(u64 title_id, MemoryView& memory) {
    Reset();

    if (title_id != MHXX_JP_TITLE_ID) {
        return;
    }

    if (!atkstep_enabled && !shellstep_enabled) {
        LOG_INFO(Core, "MHXX 60fps gameplay fixes disabled via environment variables");
        return;
    }

    const bool readable = memory.IsReadable(FN_ATK_UPDATE) &&
                          memory.IsReadable(FN_ATK_UPDATE + 4u) &&
                          memory.IsReadable(FN_W04_UPDATE) &&
                          memory.IsReadable(FN_W04_UPDATE + 4u) &&
                          memory.IsReadable(FN_W10_UPDATE) &&
                          memory.IsReadable(FN_W10_UPDATE + 4u);
    if (!readable) {
        LOG_WARNING(Core, "MHXX detected (title {:016X}), but code addresses are not mapped",
                    title_id);
        return;
    }

    const u32 atk0 = memory.Read32(FN_ATK_UPDATE);
    const u32 atk1 = memory.Read32(FN_ATK_UPDATE + 4u);
    const u32 w04_0 = memory.Read32(FN_W04_UPDATE);
    const u32 w04_1 = memory.Read32(FN_W04_UPDATE + 4u);
    const u32 w10_0 = memory.Read32(FN_W10_UPDATE);
    const u32 w10_1 = memory.Read32(FN_W10_UPDATE + 4u);

    const bool signature_ok = atk0 == ORIG_ATK_WORD0 && atk1 == ORIG_ATK_WORD1 &&
                              w04_0 == ORIG_W04_WORD0 && w04_1 == ORIG_W04_WORD1 &&
                              w10_0 == ORIG_W10_WORD0 && w10_1 == ORIG_W10_WORD1;
    if (!signature_ok) {
        LOG_WARNING(Core,
                    "MHXX title {:016X} code signature mismatch (expected JP v1.4.0); "
                    "60fps gameplay fixes inactive "
                    "[atk={:08X}/{:08X} w04={:08X}/{:08X} w10={:08X}/{:08X}]",
                    title_id, atk0, atk1, w04_0, w04_1, w10_0, w10_1);
        return;
    }

    active = true;
    LOG_INFO(Core, "MHXX JP v1.4.0 60fps gameplay fixes activated (atkstep={}, shellstep={})",
             atkstep_enabled, shellstep_enabled);
}

void MhxxFpsFixes::CheckGuestCodeModified(Memory::MemorySystem& memory) {
    if (!active) {
        return;
    }
    CitraMemoryView view{memory};
    CheckGuestCodeModified(view);
}

void MhxxFpsFixes::CheckGuestCodeModified(MemoryView& memory) {
    if (!active) {
        return;
    }
    const bool intact = memory.IsReadable(FN_ATK_UPDATE) &&
                        memory.IsReadable(FN_ATK_UPDATE + 4u) &&
                        memory.IsReadable(FN_W04_UPDATE) &&
                        memory.IsReadable(FN_W04_UPDATE + 4u) &&
                        memory.IsReadable(FN_W10_UPDATE) &&
                        memory.IsReadable(FN_W10_UPDATE + 4u) &&
                        memory.Read32(FN_ATK_UPDATE) == ORIG_ATK_WORD0 &&
                        memory.Read32(FN_ATK_UPDATE + 4u) == ORIG_ATK_WORD1 &&
                        memory.Read32(FN_W04_UPDATE) == ORIG_W04_WORD0 &&
                        memory.Read32(FN_W04_UPDATE + 4u) == ORIG_W04_WORD1 &&
                        memory.Read32(FN_W10_UPDATE) == ORIG_W10_WORD0 &&
                        memory.Read32(FN_W10_UPDATE + 4u) == ORIG_W10_WORD1;
    if (!intact) {
        LOG_INFO(Core,
                 "MHXX built-in 60fps hooks deactivated: guest code modified at hook entry "
                 "(yielding to 3GX plugin or external patch)");
        Reset();
    }
}

std::optional<u32> MhxxFpsFixes::ReadCode(VAddr vaddr) const {
    if (!active) {
        return std::nullopt;
    }

    static constexpr u32 BR_ATK = MakeArmBranch(TRAMP_ATK_BR, FN_ATK_UPDATE + 4u);
    static constexpr u32 BR_W04 = MakeArmBranch(TRAMP_W04_BR, FN_W04_UPDATE + 4u);
    static constexpr u32 BR_W10 = MakeArmBranch(TRAMP_W10_BR, FN_W10_UPDATE + 4u);
    static_assert(BR_ATK == 0xEA22AFF5u);
    static_assert(BR_W04 == 0xEA104096u);
    static_assert(BR_W10 == 0xEA106A41u);

    if (vaddr == FN_ATK_UPDATE) {
        if (atkstep_enabled) {
            return MakeArmSvc(SVC_ATK_ENTER);
        }
        return std::nullopt;
    }
    if (vaddr == FN_W04_UPDATE) {
        if (shellstep_enabled) {
            return MakeArmSvc(SVC_W04_ENTER);
        }
        return std::nullopt;
    }
    if (vaddr == FN_W10_UPDATE) {
        if (shellstep_enabled) {
            return MakeArmSvc(SVC_W10_ENTER);
        }
        return std::nullopt;
    }

    if (vaddr < TRAMP_BASE || vaddr >= TRAMP_END) {
        return std::nullopt;
    }

    switch (vaddr) {
    case TRAMP_ATK_EXEC:
        return ORIG_ATK_WORD0;
    case TRAMP_ATK_BR:
        return BR_ATK;
    case TRAMP_ATK_RET:
        return MakeArmSvc(SVC_ATK_EXIT);
    case TRAMP_W04_EXEC:
        return ORIG_W04_WORD0;
    case TRAMP_W04_BR:
        return BR_W04;
    case TRAMP_W04_RET:
        return MakeArmSvc(SVC_W04_EXIT);
    case TRAMP_W10_EXEC:
        return ORIG_W10_WORD0;
    case TRAMP_W10_BR:
        return BR_W10;
    case TRAMP_W10_RET:
        return MakeArmSvc(SVC_W10_EXIT);
    default:
        return std::nullopt;
    }
}

float MhxxFpsFixes::ReadF32(MemoryView& mem, VAddr addr) {
    const u32 bits = mem.Read32(addr);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void MhxxFpsFixes::WriteF32(MemoryView& mem, VAddr addr, float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mem.Write32(addr, bits);
}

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

bool MhxxFpsFixes::ApplyAtkPre(u32 at, MemoryView& mem, int& out_slot) {
    out_slot = ATK_SLOTS;
    if (at == 0u || !mem.IsReadable(at + AT_KIND) || !mem.IsReadable(at + AT_OPEN)) {
        return false;
    }

    const u8 kind = mem.Read8(at + AT_KIND);
    if (kind != KIND_MONSTER && (kind != KIND_HUNTER || mem.Read8(at + AT_VIA) != 0u)) {
        return false;
    }

    const u32 sys = mem.IsReadable(G_SYS) ? mem.Read32(G_SYS) : 0u;
    const float step = (sys != 0u && mem.IsReadable(sys + SYS_STEP)) ? ReadF32(mem, sys + SYS_STEP)
                                                                     : SWITCH_STEP;
    float delay = ReadF32(mem, at + AT_DELAY);
    float open = ReadF32(mem, at + AT_OPEN);

    int k = 0;
    while (k < ATK_SLOTS && seen_atk[k].at != at) {
        ++k;
    }
    out_slot = k;

    const bool start = k == ATK_SLOTS || delay > seen_atk[k].delay + EPS ||
                       (!(delay > 0.0f) && open > seen_atk[k].open + EPS);

    if (start && step > 0.0f && step < HIGH_FPS_MAX_STEP && mem.Read8(at + AT_ALIVE) != 0u &&
        open > 0.0f) {
        const u32 owner = mem.Read32(at + AT_OWNER);
        const bool use_speed =
            (mem.Read8(at + AT_FLAGS) & 2u) != 0u && owner != 0u && mem.IsReadable(owner + OWN_SPEED);
        const float speed = use_speed ? ReadF32(mem, owner + OWN_SPEED) : 1.0f;
        const float grid = SWITCH_STEP * speed;
        const float d0 = delay > 0.0f ? delay : 0.0f;
        const float end = d0 + open;

        if (grid > 0.01f) {
            const float orig_delay = delay;
            const float orig_open = open;

            // Align the first hit test to the 30 FPS 2-frame step grid (half an update early so
            // the nearest high-FPS update takes delay <= 0).
            const float first =
                grid * std::fmax(1.0f, std::ceil(d0 / grid - EPS)) - 0.5f * step * speed;
            if (first > d0 + EPS && first < end) {
                delay = first;
                open = end - first;
            }

            // Extend monster attack windows to the 30 FPS last-test step multiple.
            if (kind == KIND_MONSTER) {
                const float last = grid * std::ceil(end / grid - EPS);
                if (last > end + EPS) {
                    open += last - end;
                }
            }

            if (delay != orig_delay || open != orig_open) {
                WriteF32(mem, at + AT_DELAY, delay);
                WriteF32(mem, at + AT_OPEN, open);
            }
        }
    }

    return true;
}

void MhxxFpsFixes::ApplyAtkPost(u32 at, int slot, MemoryView& mem) {
    if (at == 0u || !mem.IsReadable(at + AT_DELAY) || !mem.IsReadable(at + AT_OPEN)) {
        return;
    }

    int k = slot;
    if (k < 0 || k >= ATK_SLOTS) {
        k = 0;
        while (k < ATK_SLOTS && seen_atk[k].at != at) {
            ++k;
        }
    }
    if (k == ATK_SLOTS) {
        k = static_cast<int>(seen_atk_next++ % static_cast<u32>(ATK_SLOTS));
    }
    seen_atk[k].at = at;
    seen_atk[k].delay = ReadF32(mem, at + AT_DELAY);
    seen_atk[k].open = ReadF32(mem, at + AT_OPEN);
}

MhxxFpsFixes::Grid MhxxFpsFixes::GridBefore(u32 shell, float step, float due, MemoryView& mem) {
    Grid g{};
    if (!mem.IsReadable(shell + SH_AGE)) {
        return g;
    }

    g.age0 = ReadF32(mem, shell + SH_AGE);
    g.end = g.age0 + step;
    g.end30 = g.end;
    if (!(step > 0.0f && step < HIGH_FPS_MAX_STEP)) {
        return g;
    }

    if (due > 0.0f && g.age0 < due - EPS && g.end > due) {
        g.end30 = due;
    }

    // Clamp to >= 1.0 so age0 + off never becomes negative for very small initial steps
    // (3DS uShellPlw04_000 compares age against 240.0f via signed integer cmp).
    const float steps30 = std::fmax(1.0f, std::ceil((g.end30 - 0.05f) / SWITCH_STEP));
    g.off = SWITCH_STEP * steps30 - g.end + EPS;
    WriteF32(mem, shell + SH_AGE, g.age0 + g.off);
    return g;
}

void MhxxFpsFixes::GridAfter(u32 shell, const Grid& g, MemoryView& mem) {
    if (g.off == 0.0f && g.end30 == g.end) {
        return;
    }
    if (!mem.IsReadable(shell + SH_AGE) || !mem.IsReadable(shell + SH_AGE_WAS)) {
        return;
    }

    float age = ReadF32(mem, shell + SH_AGE) - g.off;
    if (age > g.age0 + EPS) {
        age -= g.end - g.end30;
    }
    WriteF32(mem, shell + SH_AGE, age);
    WriteF32(mem, shell + SH_AGE_WAS, ReadF32(mem, shell + SH_AGE_WAS) - g.off);
}

MhxxFpsFixes::PendingW04 MhxxFpsFixes::ApplyW04Pre(u32 shell, MemoryView& mem) {
    PendingW04 state{};
    state.shell = shell;
    state.last_idx = -1;

    if (shell == 0u || !mem.IsReadable(shell + SH_STEP) || !mem.IsReadable(shell + SH_POS + 8u) ||
        !mem.IsReadable(shell + SH_AGE) || !mem.IsReadable(shell + SH_HITS)) {
        return state;
    }

    state.step = ReadF32(mem, shell + SH_STEP);
    state.p0[0] = ReadF32(mem, shell + SH_POS);
    state.p0[1] = ReadF32(mem, shell + SH_POS + 4u);
    state.p0[2] = ReadF32(mem, shell + SH_POS + 8u);
    state.hits = mem.Read8(shell + SH_HITS);

    int l = LastSlot(shell);
    const float cur_age = ReadF32(mem, shell + SH_AGE);
    if (l >= 0 && !(cur_age >= last_shells[l].age && cur_age < last_shells[l].age + HIT_FLIGHT)) {
        last_shells[l].shell = 0;
        l = -1;
    }
    state.last_idx = l;
    state.grid = GridBefore(shell, state.step, l >= 0 ? last_shells[l].age + HIT_FLIGHT : 0.0f, mem);
    return state;
}

void MhxxFpsFixes::ApplyW04Post(const PendingW04& state, MemoryView& mem) {
    const u32 shell = state.shell;
    if (shell == 0u || !mem.IsReadable(shell + SH_POS + 8u) || !mem.IsReadable(shell + SH_AGE) ||
        !mem.IsReadable(shell + SH_AGE_WAS) || !mem.IsReadable(shell + SH_HITS)) {
        return;
    }

    GridAfter(shell, state.grid, mem);

    std::array<float, 3> p{};
    p[0] = ReadF32(mem, shell + SH_POS);
    p[1] = ReadF32(mem, shell + SH_POS + 4u);
    p[2] = ReadF32(mem, shell + SH_POS + 8u);

    int l = state.last_idx;
    if (l >= 0 && last_shells[l].shell != shell) {
        l = LastSlot(shell);
    }
    int k = HeldSlot(shell);

    const u8 hits_after = mem.Read8(shell + SH_HITS);
    if (hits_after != state.hits && state.step > 0.0f && state.step < HIGH_FPS_MAX_STEP) {
        if (l < 0) {
            l = LastSlot(0);
        }
        if (l < 0) {
            l = 0;
        }
        last_shells[l].shell = shell;
        last_shells[l].age = ReadF32(mem, shell + SH_AGE);

        if (k < 0) {
            k = HeldSlot(0);
        }
        if (k < 0) {
            k = 0;
        }
        held_shells[k].shell = shell;
        held_shells[k].left = STOP_FRAMES - state.step;
        return;
    }

    if (k >= 0) {
        const float hold = state.step > 0.0f ? std::fmin(held_shells[k].left, state.step) : 0.0f;
        const float keep = state.step > 0.0f ? 1.0f - hold / state.step : 1.0f;
        held_shells[k].left -= hold;
        if (!(held_shells[k].left > 0.0f)) {
            held_shells[k].shell = 0;
        }
        for (u32 i = 0; i < 3u; ++i) {
            WriteF32(mem, shell + SH_POS + 4u * i, state.p0[i] + (p[i] - state.p0[i]) * keep);
        }
        const float age_was = ReadF32(mem, shell + SH_AGE_WAS);
        const float age_now = ReadF32(mem, shell + SH_AGE);
        WriteF32(mem, shell + SH_AGE, age_was + (age_now - age_was) * keep);
    }
}

MhxxFpsFixes::PendingW10 MhxxFpsFixes::ApplyW10Pre(u32 shell, MemoryView& mem) {
    PendingW10 state{};
    state.shell = shell;

    if (shell == 0u || !mem.IsReadable(shell + SH_STEP) || !mem.IsReadable(shell + SH_POS + 8u) ||
        !mem.IsReadable(shell + AR_VEL + 8u) || !mem.IsReadable(shell + SH_AGE) ||
        !mem.IsReadable(shell + AR_SLOW)) {
        return state;
    }

    state.step = ReadF32(mem, shell + SH_STEP);
    state.timer0 = ReadF32(mem, shell + AR_SLOW);
    for (u32 i = 0; i < 3u; ++i) {
        state.p0[i] = ReadF32(mem, shell + SH_POS + 4u * i);
        state.v0[i] = ReadF32(mem, shell + AR_VEL + 4u * i);
    }

    const int k = ArrowSlot(shell);
    const float due =
        k >= 0 ? ReadF32(mem, shell + SH_AGE) + arrows[k].hit_at - arrows[k].since : 0.0f;
    state.grid = GridBefore(shell, state.step, due, mem);
    return state;
}

void MhxxFpsFixes::ApplyW10Post(const PendingW10& state, MemoryView& mem) {
    const u32 shell = state.shell;
    if (shell == 0u || !mem.IsReadable(shell + SH_POS + 8u) ||
        !mem.IsReadable(shell + AR_VEL + 8u) || !mem.IsReadable(shell + AR_SLOW) ||
        !mem.IsReadable(shell + AR_REARM)) {
        return;
    }

    GridAfter(shell, state.grid, mem);

    const float timer = ReadF32(mem, shell + AR_SLOW);
    int k = ArrowSlot(shell);

    if (state.step > 0.0f && state.step < HIGH_FPS_MAX_STEP && timer > state.timer0 + EPS) {
        const float len = timer + state.step;
        const float from =
            SWITCH_STEP * std::ceil((len - SWITCH_STEP) / SWITCH_STEP - EPS);
        if (k < 0) {
            k = ArrowSlot(0);
        }
        if (k < 0) {
            k = 0;
        }
        arrows[k].shell = shell;
        arrows[k].since = state.step;
        arrows[k].slow_from = from > 0.0f ? from : 0.0f;
        arrows[k].hit_at = arrows[k].slow_from + SWITCH_STEP;
        arrows[k].after = 0.0f;
        arrows[k].after_slowed = 0.0f;
        arrows[k].slowed = false;
    } else if (k >= 0 && state.step > 0.0f) {
        const float t0 = arrows[k].since;
        const float t1 = t0 + state.step;
        arrows[k].since = t1;

        const float slow = std::clamp(
            std::fmin(t1, arrows[k].hit_at) - std::fmax(t0, arrows[k].slow_from), 0.0f,
            state.step);
        const float wait =
            std::clamp(t1 - std::fmax(t0, arrows[k].hit_at), 0.0f, state.step);

        float keep = 1.0f;
        float over = 0.0f;

        if (!arrows[k].slowed && state.timer0 > 0.0f && !(timer > 0.0f)) {
            const float n0 = std::sqrt(state.v0[0] * state.v0[0] + state.v0[1] * state.v0[1] +
                                       state.v0[2] * state.v0[2]);
            const float vx = ReadF32(mem, shell + AR_VEL);
            const float vy = ReadF32(mem, shell + AR_VEL + 4u);
            const float vz = ReadF32(mem, shell + AR_VEL + 8u);
            const float n1 = std::sqrt(vx * vx + vy * vy + vz * vz);
            const float f = n0 > 0.0f ? n1 / n0 : 1.0f;

            over = arrows[k].after_slowed - f * arrows[k].after;
            if (f > 0.0f && f < 1.0f) {
                arrow_factor = f;
            }

            const float wait0 = ReadF32(mem, shell + AR_REARM);
            if (wait0 > 0.0f) {
                WriteF32(mem, shell + AR_REARM, std::fmax(0.0f, wait0 - (SWITCH_STEP - state.step)));
            }
            arrows[k].slowed = true;
        } else if (!arrows[k].slowed && !(timer > 0.0f)) {
            arrows[k].shell = 0;
        } else if (!arrows[k].slowed && slow > 0.0f) {
            keep -= slow * (1.0f - arrow_factor) / state.step;
            arrows[k].after += slow;
            arrows[k].after_slowed += slow * arrow_factor;
        }

        if (arrows[k].shell != 0u) {
            keep -= wait / state.step;
            if (keep < 0.0f) {
                keep = 0.0f;
            }
            for (u32 i = 0; i < 3u; ++i) {
                const float a = ReadF32(mem, shell + SH_POS + 4u * i);
                WriteF32(mem, shell + SH_POS + 4u * i,
                         state.p0[i] + (a - state.p0[i]) * keep - state.v0[i] * over);
            }
            if (t1 >= arrows[k].hit_at - EPS) {
                arrows[k].shell = 0;
            }
        }
    }
}

bool MhxxFpsFixes::HandleSvc(u32 swi, ARM_Interface& cpu, Memory::MemorySystem& memory) {
    if (!active || swi < SVC_ATK_ENTER || swi > SVC_W10_EXIT) {
        return false;
    }

    CitraMemoryView mem{memory};

    auto can_push_frame = [&]() -> bool {
        const VAddr sp_frame = cpu.GetReg(13) - 8u;
        return mem.IsReadable(sp_frame) && mem.IsReadable(sp_frame + 4u);
    };

    auto push_frame = [&](VAddr ret_tramp, u32 obj, VAddr& out_sp_frame) -> bool {
        const VAddr orig_sp = cpu.GetReg(13);
        const VAddr orig_lr = cpu.GetReg(14);
        const VAddr sp_frame = orig_sp - 8u;
        if (!mem.IsReadable(sp_frame) || !mem.IsReadable(sp_frame + 4u)) {
            return false;
        }
        mem.Write32(sp_frame, orig_lr);
        mem.Write32(sp_frame + 4u, obj);
        cpu.SetReg(13, sp_frame);
        cpu.SetReg(14, ret_tramp);
        out_sp_frame = sp_frame;
        return true;
    };

    auto pop_frame = [&](VAddr& out_sp_frame, VAddr& out_orig_lr, u32& out_obj) {
        out_sp_frame = cpu.GetReg(13);
        out_orig_lr = mem.Read32(out_sp_frame);
        out_obj = mem.Read32(out_sp_frame + 4u);
        cpu.SetReg(13, out_sp_frame + 8u);
        cpu.SetReg(14, out_orig_lr);
        if ((out_orig_lr & 1u) != 0u) {
            cpu.SetCPSR(cpu.GetCPSR() | CPSR_THUMB_BIT);
            cpu.SetPC(out_orig_lr & ~1u);
        } else {
            cpu.SetCPSR(cpu.GetCPSR() & ~CPSR_THUMB_BIT);
            cpu.SetPC(out_orig_lr);
        }
    };

    switch (swi) {
    case SVC_ATK_ENTER: {
        const u32 at = cpu.GetReg(0);
        int slot = ATK_SLOTS;
        if (atkstep_enabled && ApplyAtkPre(at, mem, slot)) {
            VAddr sp_frame = 0;
            if (push_frame(TRAMP_ATK_RET, at, sp_frame)) {
                if (pending_atk.size() >= MAX_PENDING) {
                    pending_atk.erase(pending_atk.begin());
                }
                pending_atk.push_back(PendingAtk{sp_frame, at, slot});
            }
        }
        cpu.SetPC(TRAMP_ATK_EXEC);
        return true;
    }
    case SVC_ATK_EXIT: {
        VAddr sp_frame = 0;
        VAddr orig_lr = 0;
        u32 at = 0;
        pop_frame(sp_frame, orig_lr, at);

        int slot = ATK_SLOTS;
        for (auto it = pending_atk.rbegin(); it != pending_atk.rend(); ++it) {
            if (it->sp_frame == sp_frame && it->at == at) {
                slot = it->slot;
                pending_atk.erase(std::next(it).base());
                break;
            }
        }
        if (atkstep_enabled) {
            ApplyAtkPost(at, slot, mem);
        }
        return true;
    }
    case SVC_W04_ENTER: {
        const u32 shell = cpu.GetReg(0);
        if (shellstep_enabled && can_push_frame()) {
            PendingW04 state = ApplyW04Pre(shell, mem);
            VAddr sp_frame = 0;
            if (push_frame(TRAMP_W04_RET, shell, sp_frame)) {
                state.sp_frame = sp_frame;
                if (pending_w04.size() >= MAX_PENDING) {
                    pending_w04.erase(pending_w04.begin());
                }
                pending_w04.push_back(state);
            }
        }
        cpu.SetPC(TRAMP_W04_EXEC);
        return true;
    }
    case SVC_W04_EXIT: {
        VAddr sp_frame = 0;
        VAddr orig_lr = 0;
        u32 shell = 0;
        pop_frame(sp_frame, orig_lr, shell);

        for (auto it = pending_w04.rbegin(); it != pending_w04.rend(); ++it) {
            if (it->sp_frame == sp_frame && it->shell == shell) {
                const PendingW04 state = *it;
                pending_w04.erase(std::next(it).base());
                if (shellstep_enabled) {
                    ApplyW04Post(state, mem);
                }
                break;
            }
        }
        return true;
    }
    case SVC_W10_ENTER: {
        const u32 shell = cpu.GetReg(0);
        if (shellstep_enabled && can_push_frame()) {
            PendingW10 state = ApplyW10Pre(shell, mem);
            VAddr sp_frame = 0;
            if (push_frame(TRAMP_W10_RET, shell, sp_frame)) {
                state.sp_frame = sp_frame;
                if (pending_w10.size() >= MAX_PENDING) {
                    pending_w10.erase(pending_w10.begin());
                }
                pending_w10.push_back(state);
            }
        }
        cpu.SetPC(TRAMP_W10_EXEC);
        return true;
    }
    case SVC_W10_EXIT: {
        VAddr sp_frame = 0;
        VAddr orig_lr = 0;
        u32 shell = 0;
        pop_frame(sp_frame, orig_lr, shell);

        for (auto it = pending_w10.rbegin(); it != pending_w10.rend(); ++it) {
            if (it->sp_frame == sp_frame && it->shell == shell) {
                const PendingW10 state = *it;
                pending_w10.erase(std::next(it).base());
                if (shellstep_enabled) {
                    ApplyW10Post(state, mem);
                }
                break;
            }
        }
        return true;
    }
    default:
        return false;
    }
}

} // namespace Core
