// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <unordered_map>
#include "core/core_timing.h"
#include "core/hle/mhxx_fps_fixes.h"
#include "core/perf_stats.h"
#include "video_core/gpu.h"

namespace {

using Core::MhxxFpsFixes;

class MockMemoryView final : public MhxxFpsFixes::MemoryView {
public:
    bool IsReadable(VAddr addr) const override {
        return bytes.find(addr) != bytes.end();
    }

    u8 Read8(VAddr addr) override {
        auto it = bytes.find(addr);
        return it != bytes.end() ? it->second : 0u;
    }

    u32 Read32(VAddr addr) override {
        u32 value = 0;
        for (u32 i = 0; i < 4u; ++i) {
            value |= static_cast<u32>(Read8(addr + i)) << (8u * i);
        }
        return value;
    }

    void Write8(VAddr addr, u8 value) {
        bytes[addr] = value;
    }

    void Write32(VAddr addr, u32 value) override {
        for (u32 i = 0; i < 4u; ++i) {
            bytes[addr + i] = static_cast<u8>((value >> (8u * i)) & 0xFFu);
        }
    }

    float ReadF32(VAddr addr) {
        const u32 bits = Read32(addr);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    void WriteF32(VAddr addr, float value) {
        u32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        Write32(addr, bits);
    }

    void MapZeroRegion(VAddr base, u32 size) {
        for (u32 i = 0; i < size; ++i) {
            bytes[base + i] = 0u;
        }
    }

    void InstallValidMhxx140Signature() {
        Write32(MhxxFpsFixes::FN_ATK_UPDATE, MhxxFpsFixes::ORIG_ATK_WORD0);
        Write32(MhxxFpsFixes::FN_ATK_UPDATE + 4u, MhxxFpsFixes::ORIG_ATK_WORD1);
        Write32(MhxxFpsFixes::FN_W04_UPDATE, MhxxFpsFixes::ORIG_W04_WORD0);
        Write32(MhxxFpsFixes::FN_W04_UPDATE + 4u, MhxxFpsFixes::ORIG_W04_WORD1);
        Write32(MhxxFpsFixes::FN_W10_UPDATE, MhxxFpsFixes::ORIG_W10_WORD0);
        Write32(MhxxFpsFixes::FN_W10_UPDATE + 4u, MhxxFpsFixes::ORIG_W10_WORD1);
    }

private:
    std::unordered_map<VAddr, u8> bytes;
};

bool ApproxEqual(float actual, float expected, float tol = 1e-3f) {
    return std::fabs(actual - expected) <= tol;
}

} // namespace

TEST_CASE("MhxxFpsFixes[Lcd60HzTiming]", "[core]") {
    REQUIRE(VideoCore::FRAME_TICKS == 4468531ull);
    REQUIRE(std::fabs(SCREEN_REFRESH_RATE - 60.0) < 1e-5);
    REQUIRE(Core::Timing::MAX_SLICE_LENGTH == 20000);
}

TEST_CASE("MhxxFpsFixes[HighResEventWakeAndDeadline]", "[core]") {
    Core::HighResEvent ev;
    const auto start = std::chrono::steady_clock::now();
    // Deadline expires without signal -> returns false.
    REQUIRE_FALSE(ev.WaitUntil(start + std::chrono::milliseconds(3)));
    REQUIRE(std::chrono::steady_clock::now() >= start + std::chrono::milliseconds(2));

    // Pre-signaled event wakes immediately -> returns true and resets.
    ev.Set();
    REQUIRE(ev.WaitUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
    REQUIRE_FALSE(ev.WaitUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds(1)));

    // Cross-thread signal wakes before deadline.
    std::thread waker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ev.Set();
    });
    const auto wake_start = std::chrono::steady_clock::now();
    REQUIRE(ev.WaitUntil(wake_start + std::chrono::milliseconds(200)));
    waker.join();
}

TEST_CASE("MhxxFpsFixes[SignatureAndVirtualTrampolines]", "[core]") {
    MockMemoryView mem;
    mem.InstallValidMhxx140Signature();

    MhxxFpsFixes fixes;
    REQUIRE_FALSE(fixes.IsActive());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_UPDATE).has_value());

    // Wrong Title ID must not activate.
    fixes.OnGameLoaded(0x0004000000187000ull, mem);
    REQUIRE_FALSE(fixes.IsActive());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_UPDATE).has_value());

    // Wrong binary version signature must not activate.
    mem.Write32(MhxxFpsFixes::FN_W04_UPDATE, 0xE12FFF1Eu);
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);
    REQUIRE_FALSE(fixes.IsActive());

    // Restore valid v1.4.0 signature -> activates.
    mem.InstallValidMhxx140Signature();
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);
    REQUIRE(fixes.IsActive());

    // Hook entries emit private SVCs.
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_UPDATE) == 0xEF0000F0u);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_W04_UPDATE) == 0xEF0000F2u);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::FN_W10_UPDATE) == 0xEF0000F4u);

    // Virtual trampolines emit original prologues, exact ARM branches, and exit SVCs.
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_ATK_EXEC) == MhxxFpsFixes::ORIG_ATK_WORD0);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_ATK_BR) == 0xEA22AFF5u);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_ATK_RET) == 0xEF0000F1u);

    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_W04_EXEC) == MhxxFpsFixes::ORIG_W04_WORD0);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_W04_BR) == 0xEA104096u);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_W04_RET) == 0xEF0000F3u);

    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_W10_EXEC) == MhxxFpsFixes::ORIG_W10_WORD0);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_W10_BR) == 0xEA106A41u);
    REQUIRE(fixes.ReadCode(MhxxFpsFixes::TRAMP_W10_RET) == 0xEF0000F5u);

    // Unrelated addresses (including user cheat padding caves) stay untouched.
    REQUIRE_FALSE(fixes.ReadCode(0x00BF2500u).has_value());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_UPDATE + 4u).has_value());

    // If a 3GX plugin patches a hooked entry, CheckGuestCodeModified yields cleanly.
    fixes.CheckGuestCodeModified(mem);
    REQUIRE(fixes.IsActive());
    mem.Write32(MhxxFpsFixes::FN_ATK_UPDATE, 0xE51FF004u);
    fixes.CheckGuestCodeModified(mem);
    REQUIRE_FALSE(fixes.IsActive());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_UPDATE).has_value());

    // Re-activate then test explicit Reset().
    mem.InstallValidMhxx140Signature();
    fixes.OnGameLoaded(MhxxFpsFixes::MHXX_JP_TITLE_ID, mem);
    REQUIRE(fixes.IsActive());

    fixes.Reset();
    REQUIRE_FALSE(fixes.IsActive());
    REQUIRE_FALSE(fixes.ReadCode(MhxxFpsFixes::FN_ATK_UPDATE).has_value());
}

TEST_CASE("MhxxFpsFixes[AtkStepMonsterAndHunterWindows]", "[core]") {
    MockMemoryView mem;
    constexpr VAddr SYS = 0x08001000u;
    constexpr VAddr OWNER = 0x08002000u;
    constexpr VAddr ATK_MON = 0x08003000u;
    constexpr VAddr ATK_HUNTER_WPN = 0x08003200u;
    constexpr VAddr ATK_HUNTER_SHELL = 0x08003400u;

    mem.MapZeroRegion(SYS, 0x100u);
    mem.MapZeroRegion(OWNER, 0x300u);
    mem.MapZeroRegion(ATK_MON, 0x100u);
    mem.MapZeroRegion(ATK_HUNTER_WPN, 0x100u);
    mem.MapZeroRegion(ATK_HUNTER_SHELL, 0x100u);

    mem.Write32(MhxxFpsFixes::G_SYS, SYS);
    mem.WriteF32(SYS + MhxxFpsFixes::SYS_STEP, 1.0f); // 60 FPS

    MhxxFpsFixes fixes;

    // 1. Monster attack (Hellblade tail slam: delay=82, open=20, speed=1.207).
    // grid = 2.0 * 1.207 = 2.414; end = 102.0; ceil(102 / 2.414 - 0.001) = 43 -> last = 103.802.
    mem.WriteF32(OWNER + MhxxFpsFixes::OWN_SPEED, 1.207f);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write32(ATK_MON + MhxxFpsFixes::AT_OWNER, OWNER);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_FLAGS, 2u);
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_DELAY, 82.0f);
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_OPEN, 20.0f);
    mem.Write8(ATK_MON + MhxxFpsFixes::AT_KIND, 2u);

    int slot = -1;
    REQUIRE(fixes.ApplyAtkPre(ATK_MON, mem, slot));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_MON + MhxxFpsFixes::AT_DELAY), 82.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_MON + MhxxFpsFixes::AT_OPEN), 21.802f));

    // Simulate one engine countdown step and verify frame 2 does not re-extend.
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_DELAY, 82.0f - 1.207f);
    fixes.ApplyAtkPost(ATK_MON, slot, mem);
    const float open_after_start = mem.ReadF32(ATK_MON + MhxxFpsFixes::AT_OPEN);
    REQUIRE(fixes.ApplyAtkPre(ATK_MON, mem, slot));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_MON + MhxxFpsFixes::AT_OPEN), open_after_start));

    // 2. Hunter weapon attack (Critical Juncture counter: delay=0, open=15, via=0, speed=1.0).
    // First test shifts to 30fps frame 2 (delay=1.5, open=13.5 so update 2 hits delay<=0).
    mem.Write8(ATK_HUNTER_WPN + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write8(ATK_HUNTER_WPN + MhxxFpsFixes::AT_VIA, 0u);
    mem.Write8(ATK_HUNTER_WPN + MhxxFpsFixes::AT_FLAGS, 0u);
    mem.WriteF32(ATK_HUNTER_WPN + MhxxFpsFixes::AT_DELAY, 0.0f);
    mem.WriteF32(ATK_HUNTER_WPN + MhxxFpsFixes::AT_OPEN, 15.0f);
    mem.Write8(ATK_HUNTER_WPN + MhxxFpsFixes::AT_KIND, 1u);

    REQUIRE(fixes.ApplyAtkPre(ATK_HUNTER_WPN, mem, slot));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_HUNTER_WPN + MhxxFpsFixes::AT_DELAY), 1.5f));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_HUNTER_WPN + MhxxFpsFixes::AT_OPEN), 13.5f));

    // 3. Hunter non-weapon attack (via != 0) must be bypassed untouched.
    mem.Write8(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_ALIVE, 1u);
    mem.Write8(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_VIA, 2u);
    mem.WriteF32(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_DELAY, 0.0f);
    mem.WriteF32(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_OPEN, 15.0f);
    mem.Write8(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_KIND, 1u);

    REQUIRE_FALSE(fixes.ApplyAtkPre(ATK_HUNTER_SHELL, mem, slot));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_DELAY), 0.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_HUNTER_SHELL + MhxxFpsFixes::AT_OPEN), 15.0f));

    // 4. Native 30 FPS (step=2.0 and jitter=1.995) must leave attacks completely untouched.
    fixes.Reset();
    mem.WriteF32(SYS + MhxxFpsFixes::SYS_STEP, 1.995f);
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_DELAY, 82.0f);
    mem.WriteF32(ATK_MON + MhxxFpsFixes::AT_OPEN, 20.0f);
    REQUIRE(fixes.ApplyAtkPre(ATK_MON, mem, slot));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_MON + MhxxFpsFixes::AT_DELAY), 82.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(ATK_MON + MhxxFpsFixes::AT_OPEN), 20.0f));
}

TEST_CASE("MhxxFpsFixes[ShellStepBowgunPierce60Fps]", "[core]") {
    MockMemoryView mem;
    constexpr VAddr SHELL = 0x08010000u;
    mem.MapZeroRegion(SHELL, 0x1300u);

    MhxxFpsFixes fixes;

    // Setup Pierce Lv1 shell at 60 FPS (step=1.0), approaching Hit 1 at age=12.0.
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_STEP, 1.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_POS, 600.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE, 12.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE_WAS, 11.0f);
    mem.Write8(SHELL + MhxxFpsFixes::SH_HITS, 0u);

    // Frame 13: odd-age update hits monster -> GridBefore aligns engine-visible age to 14.001
    // (30fps critical distance grid), shell stops for this update and increments hits to 1.
    auto st = fixes.ApplyW04Pre(SHELL, mem);
    const float engine_seen_age_before_step = mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE);
    REQUIRE(ApproxEqual(engine_seen_age_before_step, 13.001f));
    // On a hit, game stands still (pos unchanged, age unchanged, age_was copied, hits++).
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE_WAS, engine_seen_age_before_step);
    mem.Write8(SHELL + MhxxFpsFixes::SH_HITS, 1u);
    fixes.ApplyW04Post(st, mem);

    // True age restored to 12.0, position unchanged at 600.0.
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_POS), 600.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE), 12.0f));

    // Next update (2nd frame of 2-frame hitstop): engine tries to fly +50 units and age +1.0,
    // but ApplyW04Post must hold both position and age completely still.
    st = fixes.ApplyW04Pre(SHELL, mem);
    const float age_in = mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE_WAS, age_in);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE, age_in + 1.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_POS, mem.ReadF32(SHELL + MhxxFpsFixes::SH_POS) + 50.0f);
    fixes.ApplyW04Post(st, mem);

    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_POS), 600.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE), 12.0f));

    // Following 4 flight frames move 4 * 50 = 200 units (matching 30 FPS spacing) and age 12 -> 16.
    for (int f = 0; f < 4; ++f) {
        st = fixes.ApplyW04Pre(SHELL, mem);
        const float a = mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE);
        mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE_WAS, a);
        mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE, a + 1.0f);
        mem.WriteF32(SHELL + MhxxFpsFixes::SH_POS, mem.ReadF32(SHELL + MhxxFpsFixes::SH_POS) + 50.0f);
        fixes.ApplyW04Post(st, mem);
    }

    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_POS), 800.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE), 16.0f));

    // Very small initial step at age 0 must never make SH_AGE negative.
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_STEP, 0.01f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE, 0.0f);
    st = fixes.ApplyW04Pre(SHELL, mem);
    REQUIRE(mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE) > 0.0f);
    fixes.ApplyW04Post(st, mem);

    // 30 FPS (step = 2.0) must leave bowgun shells untouched.
    fixes.Reset();
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_STEP, 2.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_POS, 100.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE, 12.0f);
    mem.Write8(SHELL + MhxxFpsFixes::SH_HITS, 0u);
    st = fixes.ApplyW04Pre(SHELL, mem);
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE), 12.0f));
    mem.Write8(SHELL + MhxxFpsFixes::SH_HITS, 1u);
    fixes.ApplyW04Post(st, mem);

    // Subsequent 30 FPS frame flies freely without any extra hold.
    st = fixes.ApplyW04Pre(SHELL, mem);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_POS, 200.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE_WAS, 12.0f);
    mem.WriteF32(SHELL + MhxxFpsFixes::SH_AGE, 14.0f);
    fixes.ApplyW04Post(st, mem);
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_POS), 200.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(SHELL + MhxxFpsFixes::SH_AGE), 14.0f));
}

TEST_CASE("MhxxFpsFixes[ShellStepBowPierceArrow60Fps]", "[core]") {
    MockMemoryView mem;
    constexpr VAddr ARROW1 = 0x08020000u;
    constexpr VAddr ARROW2 = 0x08022000u;
    mem.MapZeroRegion(ARROW1, 0x1300u);
    mem.MapZeroRegion(ARROW2, 0x1300u);

    MhxxFpsFixes fixes;

    auto run_arrow_gap = [&](VAddr arrow) {
        mem.WriteF32(arrow + MhxxFpsFixes::SH_STEP, 1.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_POS, 0.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_VEL, 100.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE, 16.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_SLOW, 0.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_REARM, 0.0f);

        // Update 1: hit starts 4-frame timer (stored as 4 - step = 3.0), moves +100.
        auto st = fixes.ApplyW10Pre(arrow, mem);
        float a = mem.ReadF32(arrow + MhxxFpsFixes::SH_AGE);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE_WAS, a);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE, a + 1.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_POS, mem.ReadF32(arrow + MhxxFpsFixes::SH_POS) + 100.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_SLOW, 3.0f);
        fixes.ApplyW10Post(st, mem);

        // Update 2 (frame 1 -> 2): timer 3 -> 2, moves +100.
        st = fixes.ApplyW10Pre(arrow, mem);
        a = mem.ReadF32(arrow + MhxxFpsFixes::SH_AGE);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE_WAS, a);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE, a + 1.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_POS, mem.ReadF32(arrow + MhxxFpsFixes::SH_POS) + 100.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_SLOW, 2.0f);
        fixes.ApplyW10Post(st, mem);

        // Update 3 (frame 2 -> 3): timer 2 -> 1, engine moves +100 (un-slowed).
        st = fixes.ApplyW10Pre(arrow, mem);
        a = mem.ReadF32(arrow + MhxxFpsFixes::SH_AGE);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE_WAS, a);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE, a + 1.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_POS, mem.ReadF32(arrow + MhxxFpsFixes::SH_POS) + 100.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_SLOW, 1.0f);
        fixes.ApplyW10Post(st, mem);

        // Update 4 (frame 3 -> 4): timer expires (1 -> 0), engine slows velocity by 0.7, moves +70,
        // and sets 1-frame rearm wait.
        st = fixes.ApplyW10Pre(arrow, mem);
        a = mem.ReadF32(arrow + MhxxFpsFixes::SH_AGE);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE_WAS, a);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_AGE, a + 1.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_VEL, 70.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::SH_POS, mem.ReadF32(arrow + MhxxFpsFixes::SH_POS) + 70.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_SLOW, 0.0f);
        mem.WriteF32(arrow + MhxxFpsFixes::AR_REARM, 1.0f);
        fixes.ApplyW10Post(st, mem);
    };

    // First arrow (learns 0.7 factor and pulls back overshoot on frame 4).
    run_arrow_gap(ARROW1);
    REQUIRE(ApproxEqual(mem.ReadF32(ARROW1 + MhxxFpsFixes::SH_POS), 340.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(ARROW1 + MhxxFpsFixes::AR_REARM), 0.0f));

    // Second arrow (slows directly from frame 2 using learned 0.7 factor).
    run_arrow_gap(ARROW2);
    REQUIRE(ApproxEqual(mem.ReadF32(ARROW2 + MhxxFpsFixes::SH_POS), 340.0f));
    REQUIRE(ApproxEqual(mem.ReadF32(ARROW2 + MhxxFpsFixes::AR_REARM), 0.0f));
}
