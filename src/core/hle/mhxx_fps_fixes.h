// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <optional>
#include <vector>
#include "common/common_types.h"

namespace Memory {
class MemorySystem;
}

namespace Core {

class ARM_Interface;

/**
 * High-FPS gameplay fidelity fixes for Monster Hunter XX (3DS, JP v1.4.0, Title ID 0004000000197100),
 * ported from MHGURecomp's atkstep.c and shellstep.c.
 *
 * Uses virtual-only code-fetch interception (MemoryReadCode + private SVC trampolines) so guest
 * memory and .text padding caves (0x00BF2500..0x00BF3000) remain untouched and 100% compatible with
 * existing cheats and savestates.
 */
class MhxxFpsFixes {
public:
    static constexpr u64 MHXX_JP_TITLE_ID = 0x0004000000197100ull;

    // 3DS MHXX v1.4.0 verified virtual addresses (code.bin SHA256 6f66928e...)
    static constexpr VAddr G_SYS = 0x00D4BD4Cu;
    static constexpr VAddr FN_ATK_UPDATE = 0x0099BFDCu; // MhHitAtk::update (vt 0x00CF955C + 0x18)
    static constexpr VAddr FN_W04_UPDATE = 0x00500270u; // uShellPlw04_000::update (vt 0x00CDF2E0 + 0x24)
    static constexpr VAddr FN_W10_UPDATE = 0x0050A92Cu; // uShellPlw10_000::update (vt 0x00CDFF88 + 0x24)

    // Expected original entry words at each hooked function (version guard)
    static constexpr u32 ORIG_ATK_WORD0 = 0xE92D41F0u; // push {r4, r5, r6, r7, r8, lr}
    static constexpr u32 ORIG_ATK_WORD1 = 0xE1A04000u; // mov  r4, r0
    static constexpr u32 ORIG_W04_WORD0 = 0xE92D43F0u; // push {r4, r5, r6, r7, r8, sb, lr}
    static constexpr u32 ORIG_W04_WORD1 = 0xE1A04000u; // mov  r4, r0
    static constexpr u32 ORIG_W10_WORD0 = 0xE92D41F0u; // push {r4, r5, r6, r7, r8, lr}
    static constexpr u32 ORIG_W10_WORD1 = 0xE1A04000u; // mov  r4, r0

    // Unmapped virtual-only trampoline space (< PROCESS_IMAGE_VADDR 0x00100000)
    static constexpr VAddr TRAMP_BASE = 0x000F0000u;
    static constexpr VAddr TRAMP_END = 0x000F0030u;

    static constexpr VAddr TRAMP_ATK_EXEC = TRAMP_BASE + 0x00u;
    static constexpr VAddr TRAMP_ATK_BR = TRAMP_BASE + 0x04u;
    static constexpr VAddr TRAMP_ATK_RET = TRAMP_BASE + 0x08u;

    static constexpr VAddr TRAMP_W04_EXEC = TRAMP_BASE + 0x10u;
    static constexpr VAddr TRAMP_W04_BR = TRAMP_BASE + 0x14u;
    static constexpr VAddr TRAMP_W04_RET = TRAMP_BASE + 0x18u;

    static constexpr VAddr TRAMP_W10_EXEC = TRAMP_BASE + 0x20u;
    static constexpr VAddr TRAMP_W10_BR = TRAMP_BASE + 0x24u;
    static constexpr VAddr TRAMP_W10_RET = TRAMP_BASE + 0x28u;

    // Private SVC immediates intercepted before 3DS kernel SVC dispatch
    static constexpr u32 SVC_ATK_ENTER = 0x00F0u;
    static constexpr u32 SVC_ATK_EXIT = 0x00F1u;
    static constexpr u32 SVC_W04_ENTER = 0x00F2u;
    static constexpr u32 SVC_W04_EXIT = 0x00F3u;
    static constexpr u32 SVC_W10_ENTER = 0x00F4u;
    static constexpr u32 SVC_W10_EXIT = 0x00F5u;

    // Verified 3DS MHXX v1.4.0 struct offsets
    static constexpr u32 SYS_STEP = 0x5Cu;

    // MhHitAtk
    static constexpr u32 AT_ALIVE = 0x05u;
    static constexpr u32 AT_OWNER = 0x0Cu;
    static constexpr u32 AT_VIA = 0x10u;
    static constexpr u32 AT_FLAGS = 0x31u;
    static constexpr u32 AT_DELAY = 0x5Cu;
    static constexpr u32 AT_OPEN = 0x60u;
    static constexpr u32 AT_KIND = 0x6Du;
    static constexpr u32 OWN_SPEED = 0x2A4u;

    // uShellPlw04_000 / uShellPlw10_000
    static constexpr u32 SH_STEP = 0x1Cu;
    static constexpr u32 SH_POS = 0x40u;
    static constexpr u32 SH_AGE = 0xFFCu;
    static constexpr u32 SH_AGE_WAS = 0x1000u;
    static constexpr u32 SH_HITS = 0x1258u;   // u8 on 3DS
    static constexpr u32 AR_VEL = 0xCB8u;     // f32[3]
    static constexpr u32 AR_SLOW = 0x1264u;   // f32
    static constexpr u32 AR_REARM = 0x108Cu;  // f32 (embedded atk0 + 0x5C)

    /// Minimal memory interface to support both MemorySystem and offline unit tests.
    class MemoryView {
    public:
        virtual ~MemoryView() = default;
        virtual bool IsReadable(VAddr addr) const = 0;
        virtual u8 Read8(VAddr addr) = 0;
        virtual u32 Read32(VAddr addr) = 0;
        virtual void Write32(VAddr addr, u32 value) = 0;
    };

    struct Grid {
        float age0{};
        float end{};
        float end30{};
        float off{};
    };

    struct PendingAtk {
        VAddr sp_frame{};
        u32 at{};
        int slot{};
    };

    struct PendingW04 {
        VAddr sp_frame{};
        u32 shell{};
        float step{};
        std::array<float, 3> p0{};
        u8 hits{};
        int last_idx{};
        Grid grid{};
    };

    struct PendingW10 {
        VAddr sp_frame{};
        u32 shell{};
        float step{};
        float timer0{};
        std::array<float, 3> p0{};
        std::array<float, 3> v0{};
        Grid grid{};
    };

    MhxxFpsFixes();
    ~MhxxFpsFixes() = default;

    /// Resets runtime state and activates hooks if the loaded game matches MHXX JP v1.4.0.
    void OnGameLoaded(u64 title_id, Memory::MemorySystem& memory);

    /// Overload for unit tests using a custom MemoryView.
    void OnGameLoaded(u64 title_id, MemoryView& memory);

    /// Deactivates built-in hooks if guest code (e.g. a 3GX plugin) patched any hooked entry.
    void CheckGuestCodeModified(Memory::MemorySystem& memory);
    void CheckGuestCodeModified(MemoryView& memory);

    /// Disables hooks and clears all runtime tracking tables.
    void Reset();

    [[nodiscard]] bool IsActive() const {
        return active;
    }

    [[nodiscard]] bool IsAtkStepEnabled() const {
        return active && atkstep_enabled;
    }

    [[nodiscard]] bool IsShellStepEnabled() const {
        return active && shellstep_enabled;
    }

    /**
     * Virtual instruction fetch hook for Dynarmic/DynCom/FastInterp.
     * Returns an override instruction word for hooked entries and virtual trampolines,
     * or std::nullopt to fall back to normal guest memory fetch.
     */
    [[nodiscard]] std::optional<u32> ReadCode(VAddr vaddr) const;

    /**
     * Handles private hook SVCs (0xF0..0xF5).
     * Returns true if the SVC was consumed by MhxxFpsFixes (caller must not forward to kernel).
     */
    bool HandleSvc(u32 swi, ARM_Interface& cpu, Memory::MemorySystem& memory);

    // Direct entry/exit helpers exposed for deterministic unit testing
    bool ApplyAtkPre(u32 at, MemoryView& mem, int& out_slot);
    void ApplyAtkPost(u32 at, int slot, MemoryView& mem);

    PendingW04 ApplyW04Pre(u32 shell, MemoryView& mem);
    void ApplyW04Post(const PendingW04& state, MemoryView& mem);

    PendingW10 ApplyW10Pre(u32 shell, MemoryView& mem);
    void ApplyW10Post(const PendingW10& state, MemoryView& mem);

private:
    static constexpr u32 MakeArmBranch(VAddr from, VAddr to) {
        const s32 delta = static_cast<s32>(to) - static_cast<s32>(from + 8u);
        return 0xEA000000u | (static_cast<u32>(delta >> 2) & 0x00FFFFFFu);
    }

    static constexpr u32 MakeArmSvc(u32 imm24) {
        return 0xEF000000u | (imm24 & 0x00FFFFFFu);
    }

    void ClearState();
    static float ReadF32(MemoryView& mem, VAddr addr);
    static void WriteF32(MemoryView& mem, VAddr addr, float value);

    Grid GridBefore(u32 shell, float step, float due, MemoryView& mem);
    void GridAfter(u32 shell, const Grid& g, MemoryView& mem);

    int HeldSlot(u32 shell) const;
    int LastSlot(u32 shell) const;
    int ArrowSlot(u32 shell) const;

    bool active{false};
    bool atkstep_enabled{true};
    bool shellstep_enabled{true};

    // atkstep state (mirrors MHGURecomp/runtime/hle/atkstep.c)
    static constexpr int ATK_SLOTS = 256;
    struct SeenAtk {
        u32 at{};
        float delay{};
        float open{};
    };
    std::array<SeenAtk, ATK_SLOTS> seen_atk{};
    u32 seen_atk_next{0};

    // shellstep state (mirrors MHGURecomp/runtime/hle/shellstep.c)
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

    std::array<HeldShell, MAX_HELD> held_shells{};
    std::array<LastShell, MAX_HELD> last_shells{};
    std::array<ArrowState, MAX_HELD> arrows{};
    float arrow_factor{1.0f};

    // Per-call host-side state matched against guest stack frame SP
    static constexpr std::size_t MAX_PENDING = 64;
    std::vector<PendingAtk> pending_atk;
    std::vector<PendingW04> pending_w04;
    std::vector<PendingW10> pending_w10;
};

} // namespace Core
