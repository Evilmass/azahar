// Copyright 2026 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include "common/arch.h"
#include "common/memory_ref.h"
#include "core/arm/arm_interface.h"
#include "core/arm/dyncom/arm_dyncom.h"
#include "core/arm/exclusive_monitor.h"
#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
#include "core/arm/dynarmic/arm_dynarmic.h"
#endif
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/mhxx_fps_fixes.h"
#include "core/memory.h"

namespace {

using Core::MhxxFpsFixes;

constexpr VAddr TEST_SYS_ADDR = 0x08001000u;
constexpr VAddr TEST_EN_ADDR = 0x08002000u;
constexpr VAddr TEST_RET_ADDR = 0x08004000u;

u32 FloatBits(float value) {
    u32 bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

void MapMhxxTestMemory(Memory::MemorySystem& memory,
                       const std::shared_ptr<Memory::PageTable>& page_table,
                       std::unordered_map<VAddr, std::shared_ptr<BufferMem>>& backing_pages) {
    auto map_page = [&](VAddr vaddr) {
        const VAddr page = vaddr & ~Memory::CITRA_PAGE_MASK;
        if (backing_pages.find(page) != backing_pages.end()) {
            return;
        }
        auto buf = std::make_shared<BufferMem>(Memory::CITRA_PAGE_SIZE);
        backing_pages[page] = buf;
        const std::size_t idx = page >> Memory::CITRA_PAGE_BITS;
        page_table->pointers[idx] = MemoryRef(buf);
        page_table->attributes[idx] = Memory::PageType::Memory;
    };

    for (const auto& sig : MhxxFpsFixes::GetCodeSignatures()) {
        map_page(sig.addr);
    }
    for (const auto& sig : MhxxFpsFixes::GetLimiterSignatures()) {
        map_page(sig.addr);
    }
    map_page(MhxxFpsFixes::G_SYS);
    map_page(TEST_SYS_ADDR);
    map_page(TEST_EN_ADDR);
    map_page(TEST_EN_ADDR + MhxxFpsFixes::EN_HOLD);
    map_page(TEST_RET_ADDR);

    memory.SetCurrentPageTable(page_table);
    for (const auto& sig : MhxxFpsFixes::GetCodeSignatures()) {
        memory.Write32(sig.addr, sig.word);
    }
    for (const auto& sig : MhxxFpsFixes::GetLimiterSignatures()) {
        memory.Write32(sig.addr, sig.word);
    }
    // Write 1.0f literal at FN_POSLOCK_LOAD + 8 + 8 and `nop` at TEST_RET_ADDR.
    memory.Write32(MhxxFpsFixes::FN_POSLOCK_LOAD + 16u, FloatBits(1.0f));
    memory.Write32(TEST_RET_ADDR, 0xE320F000u);

    // Configure 240 FPS (step = 0.25f) and initial EN_HOLD = 99.0f.
    memory.Write32(MhxxFpsFixes::G_SYS, TEST_SYS_ADDR);
    memory.Write32(TEST_SYS_ADDR + MhxxFpsFixes::SYS_STEP, FloatBits(0.25f));
    memory.Write32(TEST_EN_ADDR + MhxxFpsFixes::ENT_STEP, FloatBits(0.25f));
    memory.Write32(TEST_EN_ADDR + MhxxFpsFixes::EN_HOLD, FloatBits(99.0f));
}

/// Strictly read-only view implementing MhxxFpsFixes::ReadOnlyMemoryView.
/// Production code only ever sees this const interface (zero Write* methods exist on the base).
/// Test code uses the non-virtual TestWrite* helpers to simulate the game's own store instructions.
class MockMemoryView final : public MhxxFpsFixes::ReadOnlyMemoryView {
public:
    void MapRange(VAddr base, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i) {
            bytes.emplace(base + static_cast<VAddr>(i), 0u);
        }
    }

    bool IsReadable(VAddr addr, std::size_t size) const override {
        if (size == 0u) {
            return true;
        }
        if (static_cast<u64>(addr) + static_cast<u64>(size) - 1ull > 0xFFFFFFFFull) {
            return false;
        }
        for (std::size_t i = 0; i < size; ++i) {
            if (bytes.find(addr + static_cast<VAddr>(i)) == bytes.end()) {
                return false;
            }
        }
        return true;
    }

    u8 Read8(VAddr addr) const override {
        const auto it = bytes.find(addr);
        return it != bytes.end() ? it->second : 0u;
    }

    u16 Read16(VAddr addr) const override {
        return static_cast<u16>(Read8(addr)) | (static_cast<u16>(Read8(addr + 1u)) << 8u);
    }

    u32 Read32(VAddr addr) const override {
        return static_cast<u32>(Read8(addr)) | (static_cast<u32>(Read8(addr + 1u)) << 8u) |
               (static_cast<u32>(Read8(addr + 2u)) << 16u) |
               (static_cast<u32>(Read8(addr + 3u)) << 24u);
    }

    float ReadF32(VAddr addr) const {
        const u32 bits = Read32(addr);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    // Test-only mutators (simulating guest code stores, never callable through ReadOnlyMemoryView).
    void Write8(VAddr addr, u8 value) {
        bytes[addr] = value;
    }

    void Write16(VAddr addr, u16 value) {
        Write8(addr, static_cast<u8>(value & 0xFFu));
        Write8(addr + 1u, static_cast<u8>((value >> 8u) & 0xFFu));
    }

    void Write32(VAddr addr, u32 value) {
        Write8(addr, static_cast<u8>(value & 0xFFu));
        Write8(addr + 1u, static_cast<u8>((value >> 8u) & 0xFFu));
        Write8(addr + 2u, static_cast<u8>((value >> 16u) & 0xFFu));
        Write8(addr + 3u, static_cast<u8>((value >> 24u) & 0xFFu));
    }

    void WriteF32(VAddr addr, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        Write32(addr, bits);
    }

private:
    std::unordered_map<VAddr, u8> bytes;
};

class MockArmCpu final : public Core::ARM_Interface {
public:
    MockArmCpu() : Core::ARM_Interface(0, nullptr) {}

    void Run() override {}
    void Step() override {}
    void SetPC(u32 pc) override {
        regs[15] = pc;
    }
    u32 GetPC() const override {
        return regs[15];
    }
    u32 GetReg(int index) const override {
        return regs[static_cast<std::size_t>(index)];
    }
    void SetReg(int index, u32 value) override {
        regs[static_cast<std::size_t>(index)] = value;
    }
    u32 GetVFPReg(int index) const override {
        return vfp[static_cast<std::size_t>(index)];
    }
    void SetVFPReg(int index, u32 value) override {
        vfp[static_cast<std::size_t>(index)] = value;
    }
    u32 GetVFPSystemReg(VFPSystemRegister) const override {
        return 0;
    }
    void SetVFPSystemReg(VFPSystemRegister, u32) override {}
    u32 GetCPSR() const override {
        return cpsr;
    }
    void SetCPSR(u32 value) override {
        cpsr = value;
    }
    u32 GetCP15Register(CP15Register) const override {
        return 0;
    }
    void SetCP15Register(CP15Register, u32) override {}
    void SaveContext(ThreadContext&) override {}
    void LoadContext(const ThreadContext&) override {}
    void PrepareReschedule() override {}
    void ClearInstructionCache() override {}
    void InvalidateCacheRange(u32, std::size_t) override {}
    void ClearExclusiveState() override {}
    void SetPageTable(const std::shared_ptr<Memory::PageTable>&) override {}
    bool HasSingleInstructionBreakAccuracy() override {
        return true;
    }

protected:
    std::shared_ptr<Memory::PageTable> GetPageTable() const override {
        return nullptr;
    }

public:

    void SetFloatReg(int index, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        SetVFPReg(index, bits);
    }

    float GetFloatReg(int index) const {
        const u32 bits = GetVFPReg(index);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

private:
    std::array<u32, 16> regs{};
    std::array<u32, 64> vfp{};
    u32 cpsr{0};
};

void PopulateMhxxSignatures(MockMemoryView& mem, bool include_limiter = true) {
    for (const auto& sig : MhxxFpsFixes::GetCodeSignatures()) {
        mem.Write32(sig.addr, sig.word);
    }
    if (include_limiter) {
        for (const auto& sig : MhxxFpsFixes::GetLimiterSignatures()) {
            mem.Write32(sig.addr, sig.word);
        }
    }
}

constexpr VAddr TEST_SYS_OBJ = 0x08001000u;

void SetupSystemStep(MockMemoryView& mem, float step) {
    mem.Write32(MhxxFpsFixes::G_SYS, TEST_SYS_OBJ);
    mem.WriteF32(TEST_SYS_OBJ + MhxxFpsFixes::SYS_STEP, step);
}

} // namespace

TEST_CASE("MhxxFpsFixes[ZeroTrampolineAndPerGroupSignatureIsolation]", "[core][mhxx]") {
    MockMemoryView mem;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);

    // Non-MHXX title must stay inactive.
    fixes.OnGameLoaded(0x0004000000126300ull, mem);
    REQUIRE_FALSE(fixes.IsActive());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_ENTER).has_value());

    // Valid MHXX JP v1.4.0 activates gameplay + limiter hooks without modifying guest code bytes.
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);
    REQUIRE(fixes.IsGameplayActive());
    REQUIRE(fixes.IsAtkStepEnabled());
    REQUIRE(fixes.IsPushStepEnabled());
    REQUIRE(fixes.IsPosLockEnabled());
    REQUIRE(fixes.IsShellStepEnabled());
    REQUIRE(fixes.IsLimiterSleepEnabled());

    // Unmapped virtual trampoline range (0x000F0000+) must NEVER be served.
    for (VAddr v = 0x000F0000u; v < 0x000F0100u; v += 4u) {
        REQUIRE_FALSE(fixes.ReadCode(v).has_value());
    }

    // Core sites must return SVCs via virtual code fetch.
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_ENTER).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_LOAD_DELAY).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_LOAD_OPEN_A).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_LOAD_OPEN_B).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_SPUSH_MID).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_POSLOCK_LOAD).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_W04_HIT).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_W04_AGE).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_W04_CRIT_AGE).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_SHELL_MOVE_1).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_SHELL_MOVE_2).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_COMBOWIN_PAD_CMP).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_HATE_ENTER).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_NOTICE_ENTER).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_GROUND).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_MOVE_ENTER).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_LIMITER_CMP).has_value());

    // Unmodified guest memory must report false from CheckGuestCodeModified.
    REQUIRE_FALSE(fixes.CheckGuestCodeModified(mem));

    // Patching limiter disables ONLY limiter_sleep and signals cache invalidation.
    mem.Write32(MhxxFpsFixes::FN_LIMITER_CMP, 0xE320F000u);
    REQUIRE(fixes.CheckGuestCodeModified(mem));
    REQUIRE(fixes.IsGameplayActive());
    REQUIRE_FALSE(fixes.IsLimiterSleepEnabled());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_LIMITER_CMP).has_value());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_ENTER).has_value());

    // Patching poslock disables ONLY poslock; atkstep/pushstep/shellstep remain active!
    mem.Write32(MhxxFpsFixes::FN_POSLOCK_LOAD, 0xEA000000u);
    REQUIRE(fixes.CheckGuestCodeModified(mem));
    REQUIRE_FALSE(fixes.IsPosLockEnabled());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_POSLOCK_LOAD).has_value());
    REQUIRE(fixes.IsAtkStepEnabled());
    REQUIRE(fixes.IsPushStepEnabled());
    REQUIRE(fixes.IsShellStepEnabled());
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_ENTER).has_value());

    // Reloading with poslock mismatched still activates all other groups cleanly.
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);
    REQUIRE_FALSE(fixes.IsPosLockEnabled());
    REQUIRE(fixes.IsAtkStepEnabled());
    REQUIRE(fixes.IsShellStepEnabled());
}

TEST_CASE("MhxxFpsFixes[AtkStepAllFourUpstreamCommits]", "[core][mhxx]") {
    // 1. Great Sword charged slash (commit 12a9d8a): (38, 10), speed=1, motion start (mframe=0).
    {
        const auto w30 =
            MhxxFpsFixes::ComputeAttackWindow({38.0f, 10.0f}, 2.0f, 1.0f, 0.0f, true, false);
        REQUIRE(w30.delay == Catch::Approx(38.0f));
        REQUIRE(w30.open == Catch::Approx(10.0f));

        const auto w60 =
            MhxxFpsFixes::ComputeAttackWindow({38.0f, 10.0f}, 1.0f, 1.0f, 0.0f, true, false);
        REQUIRE(w60.delay == Catch::Approx(36.5f));
        REQUIRE(w60.open == Catch::Approx(10.0f));

        const auto w240 =
            MhxxFpsFixes::ComputeAttackWindow({38.0f, 10.0f}, 0.25f, 1.0f, 0.0f, true, false);
        REQUIRE(w240.delay == Catch::Approx(36.125f));
        REQUIRE(w240.open == Catch::Approx(10.0f));
    }

    // 2. Valor Long Sword Spirit Reckoning (commit 2a411a9): mid-motion (mframe=84.6).
    {
        const auto w60 =
            MhxxFpsFixes::ComputeAttackWindow({0.0f, 10.0f}, 1.0f, 1.0f, 84.6f, true, false);
        REQUIRE(w60.delay == Catch::Approx(0.0f));
        REQUIRE(w60.open == Catch::Approx(9.0f));

        const auto w240 =
            MhxxFpsFixes::ComputeAttackWindow({0.0f, 10.0f}, 0.25f, 1.0f, 84.6f, true, false);
        REQUIRE(w240.delay == Catch::Approx(0.0f));
        REQUIRE(w240.open == Catch::Approx(8.25f));

        const auto w_delayed =
            MhxxFpsFixes::ComputeAttackWindow({3.0f, 10.0f}, 1.0f, 1.0f, 50.0f, true, false);
        REQUIRE(w_delayed.delay == Catch::Approx(2.0f));
        REQUIRE(w_delayed.open == Catch::Approx(10.0f));
    }

    // 3. Critical Juncture counter (commit b109b1b): motion start (mframe=1.0), 0 delay, window 15.
    {
        const auto w60 =
            MhxxFpsFixes::ComputeAttackWindow({0.0f, 15.0f}, 1.0f, 1.0f, 1.0f, true, false);
        REQUIRE(w60.delay == Catch::Approx(1.5f));
        REQUIRE(w60.open == Catch::Approx(13.5f));
    }

    // 4. Hellblade Glavenus black-tail tail slam (commit fb4ce81): monster attack end extension.
    {
        const auto w60 =
            MhxxFpsFixes::ComputeAttackWindow({10.0f, 5.0f}, 1.0f, 1.0f, 0.0f, false, true);
        REQUIRE(w60.delay == Catch::Approx(10.0f));
        REQUIRE(w60.open == Catch::Approx(6.0f));
    }

    // 5. force_grid matches upstream MHGU_ATKSTEP_GRID=1.
    {
        const auto w_grid =
            MhxxFpsFixes::ComputeAttackWindow({0.0f, 10.0f}, 1.0f, 1.0f, 84.6f, true, false, true);
        REQUIRE(w_grid.delay == Catch::Approx(1.5f));
        REQUIRE(w_grid.open == Catch::Approx(8.5f));
    }
}

TEST_CASE("MhxxFpsFixes[AtkStepReadOnlyRegisterPipeline]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    constexpr VAddr OWNER = 0x08100000u;
    constexpr VAddr ATK = 0x08102000u;
    constexpr VAddr SP = 0x0FFF0000u;
    constexpr VAddr CALLER_LR = 0x00A11234u;

    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_MFRAME, 0.0f);
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_SPEED, 1.0f);
    mem.Write8(ATK + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write32(ATK + MhxxFpsFixes::AT_OWNER, OWNER);
    mem.Write32(ATK + MhxxFpsFixes::AT_VIA, 0u);
    mem.Write8(ATK + MhxxFpsFixes::AT_FLAGS, 2u);
    mem.WriteF32(ATK + MhxxFpsFixes::AT_DELAY, 38.0f);
    mem.WriteF32(ATK + MhxxFpsFixes::AT_OPEN, 10.0f);
    mem.Write8(ATK + MhxxFpsFixes::AT_KIND, 1u);

    mem.Write32(SP + 0u, 0x11111111u);
    mem.Write32(SP + 4u, 0x22222222u);
    mem.Write32(SP + 8u, 0x33333333u);
    mem.Write32(SP + 12u, 0x44444444u);
    mem.Write32(SP + 16u, 0x55555555u);
    mem.Write32(SP + 20u, CALLER_LR);

    // --- Case A: Great Sword delayed attack (38 -> 36.5, open=10) ---
    cpu.SetReg(0, ATK);
    cpu.SetReg(13, SP);
    cpu.SetReg(14, CALLER_LR);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_ENTER, cpu, mem));
    REQUIRE(cpu.GetReg(4) == ATK);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_ATK_ENTER + 4u);
    // Strictly read-only: guest RAM still has original 38.0f until game's own vstr runs!
    REQUIRE(mem.ReadF32(ATK + MhxxFpsFixes::AT_DELAY) == Catch::Approx(38.0f));

    // Game executes 0x0099C070 (`vldr s0, [r4, #0x5c]` -> SVC_ATK_LOAD_DELAY).
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_DELAY, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(36.5f));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_ATK_LOAD_DELAY + 4u);

    // Game executes `vsub s0, s0, s2` (delta=1.0f) and `vstr s0, [r4, #0x5c]` -> writes 35.5f.
    mem.WriteF32(ATK + MhxxFpsFixes::AT_DELAY, cpu.GetFloatReg(0) - 1.0f);

    // Exit SVC emulates `pop {r4-r8, pc}` cleanly without writing stack.
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_EXIT, cpu, mem));
    REQUIRE(cpu.GetReg(4) == 0x11111111u);
    REQUIRE(cpu.GetReg(13) == SP + 24u);
    REQUIRE(cpu.GetPC() == CALLER_LR);

    // Second update of the same attack must NOT re-trigger window compensation.
    cpu.SetReg(0, ATK);
    cpu.SetReg(13, SP);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_ENTER, cpu, mem));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_DELAY, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(35.5f));

    // --- Case B: Mid-motion Valor LS with small positive delay (d0=0.5 <= extra=1.0) ---
    constexpr VAddr ATK2 = 0x08102200u;
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_MFRAME, 40.0f);
    mem.Write8(ATK2 + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write32(ATK2 + MhxxFpsFixes::AT_OWNER, OWNER);
    mem.Write32(ATK2 + MhxxFpsFixes::AT_VIA, 0u);
    mem.Write8(ATK2 + MhxxFpsFixes::AT_FLAGS, 2u);
    mem.WriteF32(ATK2 + MhxxFpsFixes::AT_DELAY, 0.5f);
    mem.WriteF32(ATK2 + MhxxFpsFixes::AT_OPEN, 10.0f);
    mem.Write8(ATK2 + MhxxFpsFixes::AT_KIND, 1u);

    cpu.SetReg(0, ATK2);
    cpu.SetReg(13, SP);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_ENTER, cpu, mem));
    // Adjusted window is (0.0f, 9.5f); since orig_delay > 0, SVC_ATK_LOAD_DELAY jumps to
    // 0x0099C0FC with s0=0, s1=0 so the game writes AT_DELAY=0.0f and AT_OPEN=9.5f-delta!
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_DELAY, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.0f));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(0.0f));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_ATK_DELAY_SUB);

    // Game runs 0x0099C0FC..0x0099C110 (`vldr s2, [r4, #0x60]` -> SVC_ATK_LOAD_OPEN_B).
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_OPEN_B, cpu, mem));
    REQUIRE(cpu.GetFloatReg(2) == Catch::Approx(9.5f));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_ATK_LOAD_OPEN_B + 4u);
}

TEST_CASE("MhxxFpsFixes[PushStepZeroTrampolineMidFunctionHook]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f); // 60 FPS
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    int ran = 0;
    int skipped = 0;
    for (int i = 0; i < 6; ++i) {
        cpu.SetReg(0, 0u);
        cpu.SetReg(4, 0x08200000u);
        REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_PUSH_MID, cpu, mem));
        if (cpu.GetPC() == MhxxFpsFixes::FN_SPUSH_MID + 4u) {
            REQUIRE(cpu.GetReg(0) == 0x08200000u);
            ++ran;
        } else {
            REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_SPUSH_EPILOGUE);
            ++skipped;
        }
    }
    REQUIRE(ran == 3);
    REQUIRE(skipped == 3);

    // Native 30 FPS (step = 2.0) runs every pass.
    SetupSystemStep(mem, 2.0f);
    for (int i = 0; i < 4; ++i) {
        cpu.SetReg(4, 0x08200000u);
        REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_PUSH_MID, cpu, mem));
        REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_SPUSH_MID + 4u);
    }
}

TEST_CASE("MhxxFpsFixes[PosLockKhezuWallCling]", "[core][mhxx]") {
    REQUIRE(MhxxFpsFixes::ComputePositionHold(2.0f, 2.0f) == Catch::Approx(1.0f));
    REQUIRE(MhxxFpsFixes::ComputePositionHold(1.0f, 1.0f) == Catch::Approx(1.0f));
    REQUIRE(MhxxFpsFixes::ComputePositionHold(0.5f, 0.5f) == Catch::Approx(0.5f));
    REQUIRE(MhxxFpsFixes::ComputePositionHold(0.25f, 0.25f) == Catch::Approx(0.25f));
    REQUIRE(MhxxFpsFixes::ComputePositionHold(0.25f, 0.0f) == Catch::Approx(1.0f));
    REQUIRE(MhxxFpsFixes::ComputePositionHold(std::numeric_limits<float>::quiet_NaN(), 0.25f) ==
            Catch::Approx(1.0f));

    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    constexpr VAddr EN = 0x08300000u;
    SetupSystemStep(mem, 0.25f);
    mem.WriteF32(EN + MhxxFpsFixes::ENT_STEP, 0.25f);

    cpu.SetReg(0, EN);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_POSLOCK, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.25f));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 4u);
}

TEST_CASE("MhxxFpsFixes[LimiterSleepZeroTrampolineAndCpsrFlags]", "[core][mhxx]") {
    REQUIRE_FALSE(MhxxFpsFixes::ComputeLimiterSleepNs(0.0f).has_value());
    REQUIRE_FALSE(MhxxFpsFixes::ComputeLimiterSleepNs(-1.0f).has_value());
    REQUIRE_FALSE(MhxxFpsFixes::ComputeLimiterSleepNs(0.01f).has_value());
    REQUIRE(MhxxFpsFixes::ComputeLimiterSleepNs(1.5f).value() == 1'495'000);
    REQUIRE_FALSE(MhxxFpsFixes::ComputeLimiterSleepNs(500.0f).has_value());

    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    // 1.5 ms -> sleep 1,495,000 ns directly at FN_LIMITER_SLEEP_CALL.
    u32 bits = 0;
    float ms = 1.5f;
    std::memcpy(&bits, &ms, sizeof(bits));
    cpu.SetReg(0, bits);
    cpu.SetCPSR(0x00000010u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_LIMITER_SLEEP, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_SLEEP_CALL);
    const u64 sleep_ns = static_cast<u64>(cpu.GetReg(0)) | (static_cast<u64>(cpu.GetReg(1)) << 32);
    REQUIRE(sleep_ns == 1'495'000ull);

    // 0.01 ms -> skip sleep and spin check at FN_LIMITER_SPIN_CHECK.
    ms = 0.01f;
    std::memcpy(&bits, &ms, sizeof(bits));
    cpu.SetReg(0, bits);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_LIMITER_SLEEP, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_SPIN_CHECK);

    // Out-of-range (>200 ms) -> bypass by emulating `cmp r0, #0x40000000` and jumping to +4.
    ms = 500.0f; // 0x43FA0000 > 0x40000000 -> N=0, Z=0, C=1, V=0
    std::memcpy(&bits, &ms, sizeof(bits));
    cpu.SetReg(0, bits);
    cpu.SetCPSR(0x00000010u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_LIMITER_SLEEP, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_CMP + 4u);
    REQUIRE((cpu.GetCPSR() & 0xF0000000u) == 0x20000000u); // C=1, N=Z=V=0
    REQUIRE((cpu.GetCPSR() & 0x0FFFFFFFu) == 0x00000010u); // Mode bits preserved
}

TEST_CASE("MhxxFpsFixes[CombowinReadOnlyMaskedLoadsAndPadHook]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    constexpr VAddr PL = 0x08400000u;
    constexpr VAddr PAD = PL + 0x1074u; // r4 in 0x0025C008: [r4,#4] == PL_NEW
    mem.Write8(PL + MhxxFpsFixes::PL_LOCAL, 1u);
    mem.Write32(PL + MhxxFpsFixes::PL_FLAGS, 0u);

    // Test SVC_COMBOWIN_PAD: r0 != 0 clears bit 0x80 and jumps to FN_COMBOWIN_PAD_STORE.
    cpu.SetReg(0, 1u);
    cpu.SetReg(5, PL);
    cpu.SetReg(9, 0x80u);
    cpu.SetReg(8, 0x80u);
    cpu.SetReg(7, 0x80u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_PAD, cpu, mem));
    REQUIRE(cpu.GetReg(9) == 0u);
    REQUIRE(cpu.GetReg(8) == 0u);
    REQUIRE(cpu.GetReg(7) == 0u);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_COMBOWIN_PAD_STORE);

    // Prime combowin player tracking with idle state.
    mem.Write16(PL + MhxxFpsFixes::PL_HELD, 0u);
    mem.Write16(PL + MhxxFpsFixes::PL_NEW, 0u);
    mem.Write32(PAD + 0x50u, 0x12345678u);
    cpu.SetReg(4, PAD);
    cpu.SetReg(5, PL);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_BEGIN, cpu, mem));
    REQUIRE(cpu.GetReg(1) == 0x12345678u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_END, cpu, mem));

    // Next update: X+A pressed together (0x0120) -> combowin holds for R+X+A without writing PL_NEW.
    mem.Write16(PL + MhxxFpsFixes::PL_HELD, MhxxFpsFixes::PAD_XA);
    mem.Write16(PL + MhxxFpsFixes::PL_NEW, MhxxFpsFixes::PAD_XA);
    cpu.SetReg(4, PAD);
    cpu.SetReg(5, PL);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_BEGIN, cpu, mem));
    // Guest RAM PL_NEW is untouched!
    REQUIRE(mem.Read16(PL + MhxxFpsFixes::PL_NEW) == MhxxFpsFixes::PAD_XA);
    // Hooked loads inside 0x0025C008 see the masked word (0x0000)!
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_LOAD_0, cpu, mem));
    REQUIRE(cpu.GetReg(0) == 0u);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_COMBOWIN_LOAD_0 + 4u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_LOAD_2, cpu, mem));
    REQUIRE(cpu.GetReg(2) == 0u);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_COMBOWIN_LOAD_2 + 4u);
    // Tick returns 0.0f while combo_stop is active.
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_TICK, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(0.0f));
    // End clears active state; subsequent reads see raw guest PL_NEW again.
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_END, cpu, mem));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_COMBOWIN_LOAD_0, cpu, mem));
    REQUIRE(cpu.GetReg(0) == MhxxFpsFixes::PAD_XA);
}

TEST_CASE("MhxxFpsFixes[HateStepAndNoticeStepReadOnly]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    constexpr VAddr EN = 0x08500000u;
    constexpr VAddr ST = 0x08502000u;
    mem.WriteF32(EN + MhxxFpsFixes::ENT_STEP, 1.0f);
    mem.Write32(EN + MhxxFpsFixes::EN_STATUS, ST);
    mem.Write8(ST + MhxxFpsFixes::ST_NOTICE_RESET, 0u);

    // First hatestep call at 60 FPS -> RunWith2; ENT_STEP in guest RAM stays 1.0f, but vldr hooks
    // supply 2.0f into s1!
    cpu.SetReg(0, EN);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_HATE_ENTER, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_HATE_ENTER + 4u);
    REQUIRE(cpu.GetReg(4) == EN);
    REQUIRE(mem.ReadF32(EN + MhxxFpsFixes::ENT_STEP) == Catch::Approx(1.0f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_HATE_STEP_0, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(2.0f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_HATE_STEP_2, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(2.0f));

    // Second hatestep call -> Skip jumps straight to real epilogue 0x008F1A74.
    cpu.SetReg(0, EN);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_HATE_ENTER, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_HATE_EPILOGUE);

    // Notice step: RunWith2 on first call, Skip to 0x008AE01C on second call.
    cpu.SetReg(0, EN);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_NOTICE_ENTER, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_NOTICE_ENTER + 4u);
    REQUIRE(cpu.GetReg(6) == EN + 0x1000u);
    cpu.SetReg(7, EN);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_NOTICE_STEP_0, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(2.0f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_NOTICE_STEP_1, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(2.0f));

    cpu.SetReg(0, EN);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_NOTICE_ENTER, cpu, mem));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_NOTICE_EPILOGUE);
}

TEST_CASE("MhxxFpsFixes[ShellStepW04AndW10ReadOnlyPipeline]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f); // 60 FPS
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    // --- W04 bowgun pierce: 2-frame hit-stop + age pause + crit-distance grid ---
    constexpr VAddr W04 = 0x08600000u;
    mem.WriteF32(W04 + MhxxFpsFixes::SH_STEP, 1.0f);
    mem.WriteF32(W04 + MhxxFpsFixes::SH_AGE, 4.0f);

    // Hit event at 0x004FF634: increments r1 and arms 1.0f remaining hold (2.0 - 1.0).
    cpu.SetReg(4, W04);
    cpu.SetReg(1, 0u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W04_HIT, cpu, mem));
    REQUIRE(cpu.GetReg(1) == 1u);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_W04_HIT + 4u);

    // Next flight update: age scale == 0.0f and movement dt == 0.0f (full 2nd frame of hit-stop).
    cpu.SetReg(4, W04);
    cpu.SetFloatReg(16, 1.0f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W04_AGE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.0f));
    cpu.SetReg(0, W04);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_SHELL_MOVE_1, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.0f));

    // Following flight update: hold expired -> full age advance (1.0f) and full movement dt (1.0f).
    cpu.SetReg(4, W04);
    cpu.SetFloatReg(16, 1.0f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W04_AGE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(1.0f));
    cpu.SetReg(0, W04);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_SHELL_MOVE_1, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(1.0f));

    // Crit distance age check at age=5.0f -> snaps to 30 FPS grid end (6.001f).
    mem.WriteF32(W04 + MhxxFpsFixes::SH_AGE, 5.0f);
    cpu.SetReg(4, W04);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W04_CRIT_AGE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(6.001f));

    // --- W10 bow pierce: hit timer -> slowdown 0.7f + rearm wait + crit-distance grid ---
    constexpr VAddr W10 = 0x08610000u;
    mem.WriteF32(W10 + MhxxFpsFixes::SH_STEP, 1.0f);
    mem.WriteF32(W10 + MhxxFpsFixes::SH_AGE, 2.0f);
    mem.WriteF32(W10 + MhxxFpsFixes::AR_SLOW, 2.0f);
    mem.WriteF32(MhxxFpsFixes::FN_W10_SLOWDOWN + 8u + 0x54u, 0.7f);

    // Update 0 (hit): AR_SLOW was just initialized to 2.0f.
    cpu.SetReg(4, W10);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W10_HIT_PIERCE, cpu, mem));
    REQUIRE(cpu.GetReg(1) == 0u);
    // Game's 0x0050AEB0 decrements AR_SLOW from 2.0f to 1.0f on update 0.
    mem.WriteF32(W10 + MhxxFpsFixes::AR_SLOW, 1.0f);

    // Update 1 (flight): AR_SLOW expires (1.0 - 1.0 <= 0) -> rearm wait adjusted to 0.0f & slowdown
    // observed.
    cpu.SetReg(4, W10);
    cpu.SetFloatReg(17, 1.0f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W10_AGE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(1.0f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W10_REARM_PIERCE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.0f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W10_SLOWDOWN, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.7f));

    // Crit distance age check at age=3.0f -> snaps to 30 FPS grid end (4.001f).
    mem.WriteF32(W10 + MhxxFpsFixes::SH_AGE, 3.0f);
    cpu.SetReg(7, W10);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_W10_CRIT_AGE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(4.001f));
}

TEST_CASE("MhxxFpsFixes[EmjumpCroAndCodeReadOnly]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f); // 60 FPS -> s = 0.5
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    // Load roEm060 CRO at 0x08800000 with verified producer instruction words.
    constexpr VAddr CRO_BASE = 0x08800000u;
    const std::array<std::pair<u32, u32>, 20> roem060_words{{
        {0x9D18u, 0xEE300A20u}, {0x9D2Cu, 0xEE300A20u}, {0x9D40u, 0xEE300A20u},
        {0x9D54u, 0xEE300A20u}, {0x9D68u, 0xEE300A20u}, {0x9D7Cu, 0xEE300A20u},
        {0x9D8Cu, 0xEE300A28u}, {0x9E0Cu, 0xEE300A20u}, {0x9E20u, 0xEE300A20u},
        {0x9E34u, 0xEE300A20u}, {0x9E48u, 0xEE300A20u}, {0x9E5Cu, 0xEE300A20u},
        {0x9E70u, 0xEE300A20u}, {0x9E80u, 0xEE300A28u}, {0x9F6Cu, 0xEE700A81u},
        {0x9F80u, 0xEE700A81u}, {0x9F90u, 0xEE700AA8u}, {0x9FD8u, 0xEE300A20u},
        {0x9FECu, 0xEE300A20u}, {0x9FFCu, 0xEE300A28u},
    }};
    for (const auto& [off, word] : roem060_words) {
        mem.Write32(CRO_BASE + off, word);
    }
    fixes.OnCroLoaded("roEm060", CRO_BASE, mem);
    REQUIRE(fixes.ActiveCroHookCount() == 20u);
    REQUIRE(fixes.ReadCode(CRO_BASE + 0x9D2Cu).has_value());

    // Simulate two 60 FPS sub-steps (s=0.5) of Y-axis with jerk=-0.2f; must equal 1 native 30 FPS
    // step: pos'=pos+vel, vel'=vel+acc, acc'=acc-0.2f!
    constexpr VAddr ST = 0x08900000u;
    mem.WriteF32(ST + MhxxFpsFixes::ST_POS + 4u, 10.0f);
    mem.WriteF32(ST + MhxxFpsFixes::ST_VEL + 4u, 8.0f);
    mem.WriteF32(ST + MhxxFpsFixes::ST_ACC + 4u, -1.0f);

    for (int sub = 0; sub < 2; ++sub) {
        // SVC at +0x9D2C (pos.y) -> game's +0x9D30 vstr s0, [r0, #0x44]
        cpu.SetReg(0, ST);
        REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_CRO_BASE + 2u, cpu, mem));
        REQUIRE(cpu.GetPC() == CRO_BASE + 0x9D30u);
        const float next_pos = cpu.GetFloatReg(0);
        mem.WriteF32(ST + MhxxFpsFixes::ST_POS + 4u, next_pos);

        // SVC at +0x9D68 (vel.y) -> game's +0x9D6C vstr s0, [r0, #0x14]
        REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_CRO_BASE + 5u, cpu, mem));
        REQUIRE(cpu.GetPC() == CRO_BASE + 0x9D6Cu);
        const float next_vel = cpu.GetFloatReg(0);
        mem.WriteF32(ST + MhxxFpsFixes::ST_VEL + 4u, next_vel);

        // SVC at +0x9D8C (acc.y) -> game's +0x9D90 vstr s0, [r0, #0x24]
        REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_CRO_BASE + 7u, cpu, mem));
        REQUIRE(cpu.GetPC() == CRO_BASE + 0x9D90u);
        const float next_acc = cpu.GetFloatReg(0);
        mem.WriteF32(ST + MhxxFpsFixes::ST_ACC + 4u, next_acc);
    }
    REQUIRE(mem.ReadF32(ST + MhxxFpsFixes::ST_POS + 4u) == Catch::Approx(18.0f).margin(1e-4f));
    REQUIRE(mem.ReadF32(ST + MhxxFpsFixes::ST_VEL + 4u) == Catch::Approx(7.0f).margin(1e-4f));
    REQUIRE(mem.ReadF32(ST + MhxxFpsFixes::ST_ACC + 4u) == Catch::Approx(-1.2f).margin(1e-4f));

    // Register roEm010 & test Plesioth hop clamp (FN_GROUND + FN_GROUND_CLAMP).
    constexpr VAddr RO10 = 0x08A00000u;
    mem.Write32(RO10 + MhxxFpsFixes::RO_EM010_BL_HOP_OFF, MhxxFpsFixes::RO_EM010_ORIG_BL);
    fixes.OnCroLoaded("roEm010", RO10, mem);
    REQUIRE(fixes.GetLoadedRoEm010Base() == RO10);

    constexpr VAddr EN = 0x08910000u;
    mem.Write32(EN + MhxxFpsFixes::EN_STATUS, ST);
    mem.WriteF32(EN + MhxxFpsFixes::ENT_STEP, 1.0f);
    mem.WriteF32(ST + MhxxFpsFixes::ST_POS + 4u, 0.0f);
    mem.WriteF32(ST + MhxxFpsFixes::ST_VEL + 4u, 10.0f);
    mem.WriteF32(ST + MhxxFpsFixes::ST_ACC + 4u, -2.0f);

    cpu.SetReg(0, EN);
    cpu.SetReg(14, RO10 + MhxxFpsFixes::RO_EM010_LR_HOP_MOVE);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_GROUND_ENTER, cpu, mem));
    REQUIRE(cpu.GetReg(0) == EN + 0x1000u);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_GROUND + 4u);

    // Ground clamp at 0x008BB8DC: s0 (pos.y=5) <= s1 (ground=12) -> ls true, s1 replaced with
    // y1 = 12 - (10*1 + 0.5*(-2)*1) = 3.0f so game's `vstrls s1, [r0, #0x44]` writes 3.0f!
    cpu.SetReg(0, ST);
    cpu.SetFloatReg(0, 5.0f);
    cpu.SetFloatReg(1, 12.0f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_GROUND_CLAMP, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(3.0f));
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_GROUND_CLAMP + 4u);

    // Register roEm069 & test Seltas Queen lift (SVC_MOVE_ENTER/ACC_SCALE/VEL_STEP).
    constexpr VAddr RO69 = 0x08B00000u;
    mem.Write32(RO69 + MhxxFpsFixes::RO_EM069_BL_LIFT_OFF, MhxxFpsFixes::RO_EM069_ORIG_BL);
    fixes.OnCroLoaded("roEm069", RO69, mem);
    REQUIRE(fixes.GetLoadedRoEm069Base() == RO69);

    cpu.SetReg(3, EN + 0x1000u);
    cpu.SetReg(14, RO69 + MhxxFpsFixes::RO_EM069_LR_LIFT_MOVE);
    cpu.SetFloatReg(7, 1.0f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_MOVE_ENTER, cpu, mem));
    REQUIRE(cpu.GetReg(1) == ST);
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_MOVE_ENTER + 4u);

    // Inside 0x008AE878: s1 = t^2 = 1.0, s2 = 0.5 -> scaled by 2.0/1.0 => 1.0f.
    cpu.SetReg(0, ST);
    cpu.SetFloatReg(1, 1.0f);
    cpu.SetFloatReg(2, 0.5f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_MOVE_ACC_SCALE, cpu, mem));
    REQUIRE(cpu.GetFloatReg(1) == Catch::Approx(1.0f));

    // Back in FN_MOVE at 0x008AE2D0: s7 updated to 2.0f so vel += acc * 2.0f!
    cpu.SetReg(3, EN + 0x1000u);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_MOVE_VEL_STEP, cpu, mem));
    REQUIRE(cpu.GetReg(0) == ST);
    REQUIRE(cpu.GetFloatReg(7) == Catch::Approx(2.0f));

    // Unloading CROs removes hooks cleanly.
    fixes.OnCroUnloaded(CRO_BASE);
    REQUIRE(fixes.ActiveCroHookCount() == 0u);
    REQUIRE_FALSE(fixes.ReadCode(CRO_BASE + 0x9D2Cu).has_value());
    REQUIRE(fixes.ClearCroHooks());
    REQUIRE(fixes.GetLoadedRoEm010Base() == 0u);
    REQUIRE(fixes.GetLoadedRoEm069Base() == 0u);
}

#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
TEST_CASE("MhxxFpsFixes[DynarmicRealInstructionSequence]", "[core][mhxx][jit]") {
    Core::Timing timing(1, 100);
    Core::System system;
    Memory::MemorySystem memory{system};
    auto page_table = std::make_shared<Memory::PageTable>();
    std::unordered_map<VAddr, std::shared_ptr<BufferMem>> backing_pages;
    MapMhxxTestMemory(memory, page_table, backing_pages);
    const u32 quarter_bits = FloatBits(0.25f);
    const u32 sentinel_bits = FloatBits(99.0f);

    // Activate MHXX hooks on Core::System.
    system.GetMhxxFpsFixes().OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, memory);
    REQUIRE(system.GetMhxxFpsFixes().IsPosLockEnabled());

    auto monitor = Core::MakeExclusiveMonitor(memory, 1);
    Core::ARM_Dynarmic cpu(system, memory, 0, timing.GetTimer(0), *monitor);
    cpu.SetPageTable(page_table);
    cpu.SetCPSR(0x00000010u); // ARM User mode
    cpu.SetVFPSystemReg(VFP_FPEXC, 0x40000000u); // Enable VFP
    cpu.SetReg(0, TEST_EN_ADDR);
    cpu.SetReg(14, TEST_RET_ADDR);
    cpu.SetPC(MhxxFpsFixes::FN_POSLOCK_LOAD);

    // Step 1: 0x008B5800 intercepted by ReadCode -> SVC_POSLOCK updates ONLY s0 = 0.25f!
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 4u);
    // Guest RAM at EN_HOLD must STILL be sentinel 99.0f (zero writes during SVC!).
    REQUIRE(memory.Read32(TEST_EN_ADDR + MhxxFpsFixes::EN_HOLD) == sentinel_bits);
    // Guest code word at 0x008B5800 is untouched!
    REQUIRE(memory.Read32(MhxxFpsFixes::FN_POSLOCK_LOAD) == MhxxFpsFixes::ORIG_POSLOCK_WORD0);

    // Step 2: real guest `add r0, r0, #0x1000`
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 8u);
    REQUIRE(cpu.GetReg(0) == TEST_EN_ADDR + 0x1000u);

    // Step 3: real guest `vstr s0, [r0, #0x20]` writes 0.25f to EN_HOLD!
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 12u);
    REQUIRE(memory.Read32(TEST_EN_ADDR + MhxxFpsFixes::EN_HOLD) == quarter_bits);

    // Step 4: real guest `bx lr` returns to RET_ADDR!
    cpu.Step();
    REQUIRE(cpu.GetPC() == TEST_RET_ADDR);
}

TEST_CASE("MhxxFpsFixes[AtkStepFlagsViaAndFresh]", "[core][mhxx]") {
    MockMemoryView mem;
    MockArmCpu cpu;
    MhxxFpsFixes fixes;

    PopulateMhxxSignatures(mem, true);
    SetupSystemStep(mem, 1.0f);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);

    constexpr VAddr OWNER = 0x08100000u;
    constexpr VAddr ATK_MON = 0x08102000u;
    constexpr VAddr ATK_PL = 0x08102200u;
    constexpr VAddr SP = 0x0FFF0000u;
    constexpr VAddr CALLER_LR = 0x00A11234u;

    for (u32 i = 0; i < 6; ++i) {
        mem.Write32(SP + i * 4u, i == 5 ? CALLER_LR : (0x1000u + i));
    }

    // 1) Monster attack with AT_FLAGS bit 1 (0x02) must use owner->OWN_SPEED (1.25f),
    //    matching MhHitAtk::update (`ldrh [r4, #0x30]; tst r1, #0x200`).
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_MFRAME, 0.0f);
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_SPEED, 1.25f);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write32(ATK_MON + MhxxFpsFixes::AT_OWNER, OWNER);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_VIA, 0u);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_FLAGS, 0x02u);
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_DELAY, 0.0f);
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_OPEN, 38.0f);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_KIND, 2u);

    cpu.SetReg(0, ATK_MON);
    cpu.SetReg(13, SP);
    cpu.SetReg(14, CALLER_LR);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_ENTER, cpu, mem));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_DELAY, cpu, mem));
    // grid = 2.0 * 1.25 = 2.5, half_update = 0.5 * 1.0 * 1.25 = 0.625 -> first = 1.875
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(1.875f));
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_DELAY, cpu.GetFloatReg(0) - 1.25f);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_EXIT, cpu, mem));

    // 2) While delay > 0, an increase in open alone must NOT re-trigger fresh.
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_OPEN, 50.0f);
    cpu.SetReg(0, ATK_MON);
    cpu.SetReg(13, SP);
    cpu.SetReg(14, CALLER_LR);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_ENTER, cpu, mem));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_DELAY, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(0.625f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_EXIT, cpu, mem));

    // 3) AT_VIA is a u8: dirty padding bytes at +0x11..+0x13 must not break is_hunter_weapon.
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_MFRAME, 0.0f);
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_SPEED, 1.0f);
    mem.Write8(ATK_PL + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write32(ATK_PL + MhxxFpsFixes::AT_OWNER, OWNER);
    mem.Write32(ATK_PL + MhxxFpsFixes::AT_VIA, 0xABCD1200u); // low byte == 0
    mem.Write8(ATK_PL + MhxxFpsFixes::AT_FLAGS, 0x02u);
    mem.WriteF32(ATK_PL + MhxxFpsFixes::AT_DELAY, 38.0f);
    mem.WriteF32(ATK_PL + MhxxFpsFixes::AT_OPEN, 10.0f);
    mem.Write8(ATK_PL + MhxxFpsFixes::AT_KIND, 1u);

    cpu.SetReg(0, ATK_PL);
    cpu.SetReg(13, SP);
    cpu.SetReg(14, CALLER_LR);
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_ENTER, cpu, mem));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_LOAD_DELAY, cpu, mem));
    REQUIRE(cpu.GetFloatReg(0) == Catch::Approx(36.5f));
    REQUIRE(fixes.HandleSvc(MhxxFpsFixes::SVC_ATK_EXIT, cpu, mem));
}
#endif

TEST_CASE("MhxxFpsFixes[DynComRealInstructionSequenceAndFlags]", "[core][mhxx][dyncom]") {
    Core::Timing timing(1, 100);
    Core::System system;
    Memory::MemorySystem memory{system};
    auto page_table = std::make_shared<Memory::PageTable>();
    std::unordered_map<VAddr, std::shared_ptr<BufferMem>> backing_pages;
    MapMhxxTestMemory(memory, page_table, backing_pages);
    const u32 quarter_bits = FloatBits(0.25f);
    const u32 sentinel_bits = FloatBits(99.0f);

    system.GetMhxxFpsFixes().OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, memory);
    REQUIRE(system.GetMhxxFpsFixes().IsLimiterSleepEnabled());
    REQUIRE(system.GetMhxxFpsFixes().IsPosLockEnabled());

    Core::ARM_DynCom cpu(system, memory, USER32MODE, 0, timing.GetTimer(0));
    system.SetRunningCore(&cpu);
    cpu.SetCPSR(0x00000010u); // ARM User mode

    // Non-finite remaining time forces limiter_sleep to emulate `cmp r0, #0x40000000`.
    // 0xFFFFFFFF - 0x40000000 = 0xBFFFFFFF -> N=1, Z=0, C=1, V=0 (blt taken).
    cpu.SetReg(0, 0xFFFFFFFFu);
    cpu.SetPC(MhxxFpsFixes::FN_LIMITER_CMP);
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_CMP + 4u);
    REQUIRE((cpu.GetCPSR() & 0xF0000000u) == 0xA0000000u);
    REQUIRE(memory.Read32(MhxxFpsFixes::FN_LIMITER_CMP) == MhxxFpsFixes::ORIG_LIMITER_WORD0);

    // Execute the real `blt #0x88e5d0`; DynCom must branch using the updated NZCV flags.
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_SPIN_CHECK);

    // Remaining time > LIMITER_MAX_SLEEP_MS (300.0f = 0x43960000) also bypasses limiter_sleep:
    // 0x43960000 - 0x40000000 = 0x03960000 -> N=0, Z=0, C=1, V=0 (blt NOT taken).
    cpu.SetReg(0, FloatBits(300.0f));
    cpu.SetPC(MhxxFpsFixes::FN_LIMITER_CMP);
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_CMP + 4u);
    REQUIRE((cpu.GetCPSR() & 0xF0000000u) == 0x20000000u);
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_LIMITER_CMP + 8u);

    // Execute the real poslock sequence under DynCom: SVC -> add -> vstr -> bx lr.
    cpu.SetReg(0, TEST_EN_ADDR);
    cpu.SetReg(14, TEST_RET_ADDR);
    cpu.SetPC(MhxxFpsFixes::FN_POSLOCK_LOAD);
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 4u);
    REQUIRE(memory.Read32(TEST_EN_ADDR + MhxxFpsFixes::EN_HOLD) == sentinel_bits);
    REQUIRE(memory.Read32(MhxxFpsFixes::FN_POSLOCK_LOAD) == MhxxFpsFixes::ORIG_POSLOCK_WORD0);
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 8u);
    REQUIRE(cpu.GetReg(0) == TEST_EN_ADDR + 0x1000u);
    cpu.Step();
    REQUIRE(cpu.GetPC() == MhxxFpsFixes::FN_POSLOCK_LOAD + 12u);
    REQUIRE(memory.Read32(TEST_EN_ADDR + MhxxFpsFixes::EN_HOLD) == quarter_bits);
    cpu.Step();
    REQUIRE(cpu.GetPC() == TEST_RET_ADDR);
}
