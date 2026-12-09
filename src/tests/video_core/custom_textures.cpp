// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/image_interface.h"
#include "video_core/custom_textures/custom_tex_manager.h"
#include "video_core/custom_textures/material.h"

namespace {

class MockImageInterface final : public Frontend::ImageInterface {
public:
    bool DecodePNG(std::vector<u8>& dst, u32& width, u32& height,
                   std::span<const u8> src) override {
        decode_calls.fetch_add(1, std::memory_order_relaxed);
        if (src.empty()) {
            return false;
        }
        width = 4;
        height = 2;
        dst.resize(static_cast<std::size_t>(width) * height * 4);
        // Simulate decode work after resize to catch unlocked IsLoaded() races.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        for (std::size_t i = 0; i < dst.size(); ++i) {
            dst[i] = static_cast<u8>((i + 1) & 0xFF);
        }
        return true;
    }

    std::atomic<u32> decode_calls{0};
};

} // namespace

TEST_CASE("Settings[AsyncPresentationDefaultFalse]", "[common]") {
    REQUIRE_FALSE(Settings::values.async_presentation.GetDefault());
    REQUIRE_FALSE(Settings::values.async_presentation.GetValue());
}

TEST_CASE("CustomTextures[ConcurrentSharedMaterialLoad]", "[video_core]") {
    const auto temp_path =
        std::filesystem::temp_directory_path() / "azahar_test_shared_custom_tex.png";
    {
        std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
        const char dummy_bytes[] = {'P', 'N', 'G', '!'};
        out.write(dummy_bytes, sizeof(dummy_bytes));
    }
    SCOPE_EXIT({
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
    });

    MockImageInterface image_interface;
    VideoCore::CustomTexture shared_tex{image_interface};
    shared_tex.path = temp_path.string();
    shared_tex.file_format = VideoCore::CustomFileFormat::PNG;
    shared_tex.type = VideoCore::MapType::Color;

    constexpr std::size_t num_materials = 8;
    std::vector<VideoCore::Material> materials(num_materials);
    for (std::size_t i = 0; i < num_materials; ++i) {
        materials[i].hash = 0x1000ull + i;
        materials[i].AddMapTexture(&shared_tex);
    }

    std::atomic<bool> start_flag{false};
    std::vector<std::thread> threads;
    threads.reserve(num_materials);
    for (std::size_t i = 0; i < num_materials; ++i) {
        threads.emplace_back([&, i] {
            while (!start_flag.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            materials[i].LoadFromDisk(true);
        });
    }
    start_flag.store(true, std::memory_order_release);
    for (auto& t : threads) {
        t.join();
    }

    REQUIRE(image_interface.decode_calls.load() == 1u);
    REQUIRE(shared_tex.IsLoaded());
    REQUIRE(shared_tex.data.size() == 4u * 2u * 4u);

    u64 total_accounted_size = 0;
    for (const auto& mat : materials) {
        REQUIRE(mat.IsDecoded());
        REQUIRE(mat.width == 4u);
        REQUIRE(mat.height == 2u);
        REQUIRE(mat.format == VideoCore::CustomPixelFormat::RGBA8);
        total_accounted_size += mat.size;
    }
    REQUIRE(total_accounted_size == shared_tex.data.size());
}

TEST_CASE("CustomTextures[MissingFileMarksMaterialFailed]", "[video_core]") {
    MockImageInterface image_interface;
    VideoCore::CustomTexture missing_tex{image_interface};
    missing_tex.path =
        (std::filesystem::temp_directory_path() / "azahar_nonexistent_custom_tex_99999.png")
            .string();
    missing_tex.file_format = VideoCore::CustomFileFormat::PNG;
    missing_tex.type = VideoCore::MapType::Color;

    VideoCore::Material material{};
    material.hash = 0xDEADull;
    material.AddMapTexture(&missing_tex);
    material.LoadFromDisk(true);

    REQUIRE_FALSE(missing_tex.IsLoaded());
    REQUIRE(material.IsFailed());
}

TEST_CASE("CustomTexManager[ClearAsyncUploadsDropsPendingCallbacks]", "[video_core]") {
    Core::System& system = Core::System::GetInstance();
    auto prev_image_interface = system.GetImageInterface();
    const bool prev_async = Settings::values.async_custom_loading.GetValue();
    SCOPE_EXIT({
        system.RegisterImageInterface(prev_image_interface);
        Settings::values.async_custom_loading.SetValue(prev_async);
    });

    auto mock_interface = std::make_shared<MockImageInterface>();
    system.RegisterImageInterface(mock_interface);
    Settings::values.async_custom_loading.SetValue(true);

    VideoCore::CustomTexManager manager{system};

    // Calling PreloadTextures before FindCustomTextures must safely no-op.
    std::atomic_bool stop_run{false};
    manager.PreloadTextures(stop_run, {});

    VideoCore::Material material{};
    material.state = VideoCore::DecodeState::Decoded;

    auto sentinel = std::make_shared<int>(42);
    std::weak_ptr<int> weak_sentinel = sentinel;
    bool callback_invoked = false;

    const bool uploaded_immediately = manager.Decode(&material, [s = std::move(sentinel),
                                                                 &callback_invoked]() -> bool {
        callback_invoked = true;
        return *s == 42;
    });

    REQUIRE_FALSE(uploaded_immediately);
    REQUIRE_FALSE(weak_sentinel.expired());

    manager.ClearAsyncUploads();

    REQUIRE(weak_sentinel.expired());
    REQUIRE_FALSE(callback_invoked);
}
