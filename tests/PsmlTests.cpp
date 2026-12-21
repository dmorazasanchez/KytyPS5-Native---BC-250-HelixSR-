#include "common/abi.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/pssr.h"
#include "loader/symbolDatabase.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace Libs::LibPsml {
void InitPsml_1(Loader::SymbolDatabase *symbols);
}

namespace {
bool g_trinity = true;
}

// Use a synthetic 12 GiB direct-memory aperture without initializing the kernel.
namespace Libs::LibKernel::Memory {
size_t KYTY_SYSV_ABI KernelGetDirectMemorySize() { return 12ull << 30; }
}

namespace Loader {
bool SystemContentIsTrinityMode() { return g_trinity; }
} // namespace Loader

namespace {

namespace Pm4 = Libs::Graphics::Pm4;
namespace Pssr = Libs::Graphics::Pssr;

constexpr int ERROR_ALREADY_INITIALIZED = static_cast<int>(0x8a810002u);
constexpr int ERROR_TOO_MANY_CONTEXTS = static_cast<int>(0x8a810004u);
constexpr int ERROR_INVALID_CONTEXT = static_cast<int>(0x8a810005u);
constexpr int ERROR_NO_SPACE = static_cast<int>(0x8a810006u);
constexpr int ERROR_BAD_COMMAND_BUFFER = static_cast<int>(0x8a810007u);
constexpr int ERROR_NULL_ARGUMENT = static_cast<int>(0x8a810009u);
constexpr int ERROR_NULL_TEXTURE = static_cast<int>(0x8a81000au);
constexpr int ERROR_INVALID_TEXTURE = static_cast<int>(0x8a81000bu);
constexpr int ERROR_RENDER_SIZE = static_cast<int>(0x8a81000eu);
constexpr int ERROR_OUTPUT_TEXTURE = static_cast<int>(0x8a81000fu);
constexpr int ERROR_NOT_TRINITY = static_cast<int>(0x8a810012u);
constexpr int ERROR_INVALID_SHARED = static_cast<int>(0x8a810014u);
constexpr uint64_t CANARY = 0xfedcba9876543210;

struct MemoryBlock {
  uint64_t offset = 0;
  uint64_t size = 0x200000;
};

struct SharedParameters {
  uint32_t profile = 0;
  uint32_t reserved = 0;
  const MemoryBlock *blocks = nullptr;
  uint64_t block_count = 0;
  uint64_t virtual_address = 0;
};

struct ContextParameters {
  uint32_t profile = 0;
  uint32_t reserved = 0;
  const MemoryBlock *blocks = nullptr;
  uint64_t block_count = 0;
  uint16_t width = 960;
  uint16_t height = 540;
  uint32_t reserved1 = 0;
  const void *depth_copy = nullptr;
  const void *motion_copy = nullptr;
  const char *name = nullptr;
  void *shared = nullptr;
};
static_assert(offsetof(ContextParameters, shared) == 0x38);

struct CommandSpace {
  uint32_t *cmd;
  uint32_t dwords;
};

struct DispatchParameters {
  const uint32_t *output = nullptr;
  const uint32_t *input = nullptr;
  const uint32_t *motion = nullptr;
  const uint32_t *previous_depth = nullptr;
  const uint32_t *depth = nullptr;
  const uint32_t *exposure = nullptr;
  std::array<uint8_t, 0x34> unused0{};
  float pre_exposure = 1.0f;
  std::array<uint8_t, 0x88> unused1{};
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t x = 0;
  uint32_t y = 0;
  float jitter[2]{};
  float motion_scale[2]{1.0f, 1.0f};
  float motion_offset[2]{};
  float motion_gamma = 0.0f;
  uint8_t reset = 0;
  uint32_t flags = 0;
  const void *vr_lookup = nullptr;
};
static_assert(offsetof(DispatchParameters, pre_exposure) == 0x64);
static_assert(offsetof(DispatchParameters, width) == 0xf0);
static_assert(offsetof(DispatchParameters, vr_lookup) == 0x128);

struct LegacyDispatchParameters {
  const uint32_t *output = nullptr;
  const uint32_t *input = nullptr;
  std::array<uint8_t, 0xe0> unused{};
  uint32_t width = 0;
  uint32_t height = 0;
  float jitter[2]{};
  float motion_scale[2]{1.0f, 1.0f};
  float motion_offset[2]{};
  float motion_gamma = 0.0f;
  uint8_t reset = 0;
  uint32_t flags = 0;
};
static_assert(offsetof(LegacyDispatchParameters, flags) == 0x118);

struct GuardedHandle {
  uint64_t before = CANARY;
  void *value = nullptr;
  std::array<uint64_t, 128> after;

  GuardedHandle() { after.fill(CANARY); }

  bool Intact() const {
    return before == CANARY &&
           std::all_of(after.begin(), after.end(),
                       [](uint64_t value) { return value == CANARY; });
  }
};

using Initialize = int(KYTY_SYSV_ABI *)();
using CreateShared = int(KYTY_SYSV_ABI *)(void **, const SharedParameters *);
using CreateContext = int(KYTY_SYSV_ABI *)(void **, const ContextParameters *);
using Release = int(KYTY_SYSV_ABI *)(void *);
using GetSize = int(KYTY_SYSV_ABI *)(const void *, uint32_t *);
using Dispatch = int(KYTY_SYSV_ABI *)(const void *, const CommandSpace *,
                                      const void *);
using GetBias = int(KYTY_SYSV_ABI *)(const void *, float *, uint32_t, uint32_t);
using Predicate = int(KYTY_SYSV_ABI *)(const void *);

Loader::SymbolDatabase g_symbols;

template <typename T> T Function(const char *nid) {
  const auto *symbol = g_symbols.FindByNid(nid, Loader::SymbolType::Func);
  EXPECT_NE(symbol, nullptr);
  return symbol == nullptr ? nullptr : reinterpret_cast<T>(symbol->vaddr);
}

std::array<uint32_t, 8> Texture(uint32_t width, uint32_t height,
                                uint32_t address) {
  std::array<uint32_t, 8> result{};
  result[0] = address;
  result[1] = (((width - 1) & 3) << 30) | (36u << 20);
  result[2] = ((width - 1) >> 2) | ((height - 1) << 14);
  result[3] = (9u << 28) | (1u << 20) | 0xfacu;
  return result;
}

class PsmlTest : public testing::Test {
protected:
  static void SetUpTestSuite() {
    g_trinity = false;
    ASSERT_EQ(Function<Initialize>("3WVD91e12ZQ")(), ERROR_NOT_TRINITY);
    g_trinity = true;
    ASSERT_EQ(Function<Initialize>("3WVD91e12ZQ")(), 0);
  }

  void SetUp() override {
    SharedParameters params;
    params.blocks = blocks.data();
    params.block_count = blocks.size();
    GuardedHandle result;
    ASSERT_EQ(Function<CreateShared>("eWoKNeB6V-k")(&result.value, &params), 0);
    ASSERT_TRUE(result.Intact());
    ASSERT_GT(reinterpret_cast<uintptr_t>(result.value), 0x10000u);
    shared = result.value;

    context_params.blocks = blocks.data();
    context_params.block_count = 1;
    context_params.shared = shared;
    result.value = nullptr;
    ASSERT_EQ(
        Function<CreateContext>("fccGInHrj8A")(&result.value, &context_params),
        0);
    ASSERT_TRUE(result.Intact());
    ASSERT_GT(reinterpret_cast<uintptr_t>(result.value), 0x10000u);
    context = result.value;
  }

  void TearDown() override {
    for (auto *extra : extra_contexts) {
      EXPECT_EQ(Function<Release>("JaLBe0P3jSU")(extra), 0);
    }
    if (context != nullptr) {
      EXPECT_EQ(Function<Release>("JaLBe0P3jSU")(context), 0);
    }
    if (shared != nullptr) {
      EXPECT_EQ(Function<Release>("jEevBXmagOQ")(shared), 0);
    }
  }

  std::array<MemoryBlock, 52> blocks;
  ContextParameters context_params;
  void *shared = nullptr;
  void *context = nullptr;
  std::vector<void *> extra_contexts;
};

TEST_F(PsmlTest, HandlesPreserveAdjacentMemoryAndRejectReleasedObjects) {
  EXPECT_EQ(Function<Initialize>("3WVD91e12ZQ")(), ERROR_ALREADY_INITIALIZED);
  uint32_t size = 0;
  EXPECT_EQ(Function<GetSize>("AHalTX9wFZY")(context, &size), 0);
  EXPECT_EQ(size, Pssr::PacketBodyV2 + 1);
  EXPECT_EQ(Function<Release>("jEevBXmagOQ")(shared), ERROR_INVALID_CONTEXT);
  EXPECT_EQ(Function<Predicate>("LXq+6mIxpCw")(context), 0);
  EXPECT_EQ(Function<Release>("JaLBe0P3jSU")(context), 0);
  EXPECT_EQ(Function<Release>("JaLBe0P3jSU")(context), ERROR_INVALID_CONTEXT);
  EXPECT_EQ(Function<GetSize>("AHalTX9wFZY")(context, &size),
            ERROR_INVALID_CONTEXT);
  EXPECT_EQ(Function<Predicate>("LXq+6mIxpCw")(context), ERROR_INVALID_CONTEXT);
  context = nullptr;
  EXPECT_EQ(Function<Release>("jEevBXmagOQ")(shared), 0);
  EXPECT_EQ(Function<Release>("jEevBXmagOQ")(shared), ERROR_INVALID_SHARED);
  shared = nullptr;
  EXPECT_EQ(
      Function<GetSize>("AHalTX9wFZY")(reinterpret_cast<void *>(1), &size),
      ERROR_INVALID_CONTEXT);
}

TEST_F(PsmlTest, LegacyContextVariantsUseTheirOwnLayoutsAndOutputResolution) {
  context_params.shared = reinterpret_cast<void *>(1);
  GuardedHandle result;
  ASSERT_EQ(
      Function<CreateContext>("gxv3i+MTEzU")(&result.value, &context_params),
      ERROR_INVALID_SHARED);
  ASSERT_EQ(
      Function<CreateContext>("fccGInHrj8A")(&result.value, &context_params),
      ERROR_INVALID_SHARED);
  ASSERT_TRUE(result.Intact());
  ASSERT_EQ(result.value, nullptr);
  ASSERT_EQ(
      Function<CreateContext>("vUk2pWMx3KQ")(&result.value, &context_params),
      0);
  ASSERT_TRUE(result.Intact());
  extra_contexts.push_back(result.value);
  float bias = 0;
  EXPECT_EQ(Function<GetBias>("GHna9-DvnUk")(result.value, &bias, 480, 270), 0);
  EXPECT_FLOAT_EQ(bias, -2.0f);
  ASSERT_EQ(
      Function<CreateContext>("2ecEbQaf9VU")(&result.value, &context_params),
      0);
  ASSERT_TRUE(result.Intact());
  extra_contexts.push_back(result.value);
  EXPECT_EQ(Function<GetBias>("GHna9-DvnUk")(result.value, &bias, 1920, 1080),
            0);
  EXPECT_FLOAT_EQ(bias, -2.0f);
}

TEST_F(PsmlTest, CapsLiveContextsAndReleasesCapacity) {
  for (int i = 0; i < 3; ++i) {
    void *extra = nullptr;
    ASSERT_EQ(Function<CreateContext>("gxv3i+MTEzU")(&extra, &context_params),
              0);
    extra_contexts.push_back(extra);
  }
  void *fifth = nullptr;
  EXPECT_EQ(Function<CreateContext>("gxv3i+MTEzU")(&fifth, &context_params),
            ERROR_TOO_MANY_CONTEXTS);
  EXPECT_EQ(fifth, nullptr);
  EXPECT_EQ(Function<Release>("JaLBe0P3jSU")(extra_contexts.back()), 0);
  extra_contexts.pop_back();
  ASSERT_EQ(Function<CreateContext>("gxv3i+MTEzU")(&fifth, &context_params), 0);
  extra_contexts.push_back(fifth);
}

TEST_F(PsmlTest, DispatchSnapshotsFixedSlotsAndActiveExtent) {
  auto output = Texture(960, 540, 0x10000);
  auto input = Texture(1920, 1080, 0x20000);
  DispatchParameters params{.output = output.data(),
                            .input = input.data(),
                            .width = 640,
                            .height = 360};
  std::array<uint32_t, Pssr::RequestDwords + 12> command;
  command.fill(0xdeadbeef);
  const CommandSpace space{command.data() + 1, Pssr::RequestDwords + 9};
  ASSERT_EQ(Function<Dispatch>("94iBp3KvIuI")(context, &space, &params), 0);
  EXPECT_EQ(KYTY_PM4_LEN(command[1]), space.dwords);
  EXPECT_EQ(KYTY_PM4_R(command[1]), Pm4::R_PSSR);
  EXPECT_EQ((command[1] >> 8) & 0xffu, Pm4::IT_NOP);
  Pssr::Request request;
  std::memcpy(&request, command.data() + 2, sizeof(request));
  EXPECT_EQ(std::memcmp(request.output, output.data(), sizeof(request.output)),
            0);
  EXPECT_EQ(std::memcmp(request.input, input.data(), sizeof(request.input)), 0);
  EXPECT_EQ(request.width, 640u);
  EXPECT_EQ(request.height, 360u);
  EXPECT_EQ(command.front(), 0xdeadbeefu);
  EXPECT_EQ(command[1 + space.dwords], 0xdeadbeefu);
  for (size_t i = 2 + Pssr::RequestDwords; i < 1 + space.dwords; ++i) {
    EXPECT_EQ(command[i], 0u);
  }
  output.fill(0);
  input.fill(0);
  params = {};
  Pssr::Request snapshot;
  std::memcpy(&snapshot, command.data() + 2, sizeof(snapshot));
  EXPECT_EQ(std::memcmp(&snapshot, &request, sizeof(request)), 0);
}

TEST_F(PsmlTest, DispatchCarriesTemporalInputs) {
  const auto output = Texture(960, 540, 0x10000);
  const auto input = Texture(960, 540, 0x20000);
  const auto motion = Texture(960, 540, 0x30000);
  const auto depth = Texture(960, 540, 0x40000);
  const auto exposure = Texture(1, 1, 0x50000);
  DispatchParameters params{.output = output.data(),
                            .input = input.data(),
                            .motion = motion.data(),
                            .depth = depth.data(),
                            .exposure = exposure.data(),
                            .pre_exposure = 0.0f,
                            .width = 640,
                            .height = 360,
                            .x = 16,
                            .y = 8,
                            .jitter = {0.25f, -0.375f},
                            .motion_scale = {-480.0f, 270.0f},
                            .motion_gamma = 1.0f,
                            .reset = 1,
                            .flags = 1u << 15};
  std::array<uint32_t, Pssr::RequestDwords + 1> command{};
  const CommandSpace space{command.data(), command.size()};
  const auto dispatch = [&] {
    EXPECT_EQ(Function<Dispatch>("94iBp3KvIuI")(context, &space, &params), 0);
    Pssr::Request request;
    std::memcpy(&request, command.data() + 1, sizeof(request));
    return request;
  };
  auto request = dispatch();
  EXPECT_EQ(std::to_array(request.motion), motion);
  EXPECT_EQ(std::to_array(request.depth), depth);
  EXPECT_EQ(std::to_array(request.exposure), exposure);
  EXPECT_EQ(request.context, reinterpret_cast<uintptr_t>(context));
  EXPECT_EQ(request.x, 16u);
  EXPECT_EQ(request.y, 8u);
  EXPECT_EQ(std::to_array(request.jitter), std::to_array(params.jitter));
  EXPECT_EQ(std::to_array(request.motion_scale),
            std::to_array(params.motion_scale));
  EXPECT_EQ(request.pre_exposure, 1.0f);
  EXPECT_EQ(request.flags, Pssr::kReset | Pssr::kReverseDepth);

  params.reset = 0;
  params.flags = 1u << 16;
  params.pre_exposure = 2.0f;
  params.exposure = nullptr;
  params.motion_gamma = 0.0f;
  request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kAutoExposure);
  EXPECT_EQ(request.pre_exposure, 2.0f);
  EXPECT_EQ(std::to_array(request.exposure), decltype(exposure){});
  params.flags = 0;
  params.motion_gamma = 2.0f;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  params.motion_gamma = 0.0f;
  params.motion_offset[1] = -1.0f;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  params.motion_offset[1] = 0.0f;
  params.flags = 1u << 14;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  params.flags = 1u << 31;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  params.flags = 0;
  params.vr_lookup = &params;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
}

TEST_F(PsmlTest, LegacyDispatchHasNoRenderOffsetAndTwoFlags) {
  const auto output = Texture(960, 540, 0x10000);
  const auto input = Texture(960, 540, 0x20000);
  LegacyDispatchParameters params{.output = output.data(),
                                  .input = input.data(),
                                  .width = 640,
                                  .height = 360,
                                  .jitter = {0.25f, -0.375f},
                                  .motion_scale = {-480.0f, 270.0f},
                                  .reset = 1,
                                  .flags =
                                      (1u << 14) | (1u << 15) | (1u << 16)};
  std::array<uint32_t, Pssr::RequestDwords + 1> command{};
  const CommandSpace space{command.data(), command.size()};
  const auto dispatch = [&] {
    EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params), 0);
    Pssr::Request request;
    std::memcpy(&request, command.data() + 1, sizeof(request));
    return request;
  };
  const auto request = dispatch();
  EXPECT_EQ(request.width, 640u);
  EXPECT_EQ(request.height, 360u);
  EXPECT_EQ(request.x, 0u);
  EXPECT_EQ(request.y, 0u);
  EXPECT_EQ(std::to_array(request.jitter), std::to_array(params.jitter));
  EXPECT_EQ(request.flags, Pssr::kReset | Pssr::kReverseDepth);
  params.flags = 1u << 31;
  EXPECT_EQ(dispatch().flags, Pssr::kReset | Pssr::kSpatialOnly);
}

TEST_F(PsmlTest, DispatchAcceptsEqualSizedBuffersAndValidatesWithoutWriting) {
  auto output = Texture(960, 540, 0x10000);
  auto input = Texture(960, 540, 0x20000);
  DispatchParameters params{.output = output.data(),
                            .input = input.data(),
                            .width = 960,
                            .height = 540};
  uint32_t dwords = 0;
  ASSERT_EQ(Function<GetSize>("AHalTX9wFZY")(context, &dwords), 0);
  std::vector<uint32_t> command(dwords, 0xdeadbeef);
  CommandSpace space{command.data(), dwords};
  ASSERT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params), 0);
  // A space short of the extension (a caller that reserved the version 1
  // size) takes the version 1 packet; one short of the Request is refused.
  space.dwords = dwords - 1;
  ASSERT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params), 0);
  EXPECT_EQ(command[0], KYTY_PM4(dwords - 1, Pm4::IT_NOP, Pm4::R_PSSR));
  EXPECT_TRUE(std::all_of(command.begin() + 1 + Pssr::RequestDwords,
                          command.begin() + dwords - 1,
                          [](uint32_t value) { return value == 0; }));
  std::fill(command.begin(), command.end(), 0xdeadbeef);
  space.dwords = Pssr::RequestDwords;
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_NO_SPACE);
  space.dwords = 0x4002;
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_BAD_COMMAND_BUFFER);
  space.dwords = dwords;
  params.width = 961;
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_RENDER_SIZE);
  params.width = 960;
  output = Texture(960, 539, 0x10000);
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_OUTPUT_TEXTURE);
  params.input = nullptr;
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_NULL_TEXTURE);
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, nullptr),
            ERROR_NULL_ARGUMENT);
  EXPECT_TRUE(std::all_of(command.begin(), command.end(),
                          [](uint32_t value) { return value == 0xdeadbeef; }));
}

TEST_F(PsmlTest, DispatchChecksDescriptorContractAndSelectedMip) {
  auto output = Texture(960, 540, 0x10000);
  auto input = Texture(1920, 1080, 0x20000);
  input[3] |= (1u << 12) | (1u << 16);
  input[5] |= 1u << 4;
  DispatchParameters params{.output = output.data(),
                            .input = input.data(),
                            .width = 960,
                            .height = 540};
  std::array<uint32_t, Pssr::RequestDwords + 1> command{};
  const CommandSpace space{command.data(), command.size()};
  ASSERT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params), 0);
  command.fill(0xdeadbeef);
  params.width = 961;
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_RENDER_SIZE);
  params.width = 960;
  input[1] &= ~(0x1ffu << 20);
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_INVALID_TEXTURE);
  input = Texture(960, 540, 0x20000);
  input[3] = (input[3] & ~(0xfu << 28)) | (14u << 28);
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_INVALID_TEXTURE);
  input = Texture(960, 540, 0x20000);
  output[3] &= ~(0x1fu << 20);
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_OUTPUT_TEXTURE);
  output = Texture(960, 540, 0x20000);
  EXPECT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params),
            ERROR_OUTPUT_TEXTURE);
  EXPECT_TRUE(std::all_of(command.begin(), command.end(),
                          [](uint32_t value) { return value == 0xdeadbeef; }));
}

constexpr int MFSR2_NOT_INITIALIZED = static_cast<int>(0x8a8a0001u);
constexpr int MFSR2_ALREADY_INITIALIZED = static_cast<int>(0x8a8a0002u);
constexpr int MFSR2_INVALID_PROFILE = static_cast<int>(0x8a8a0003u);
constexpr int MFSR2_INVALID_CONTEXT = static_cast<int>(0x8a8a0005u);
constexpr int MFSR2_CORRUPTED = static_cast<int>(0x8a8a0007u);
constexpr int MFSR2_NULL_ARGUMENT = static_cast<int>(0x8a8a0009u);
constexpr int MFSR2_NULL_TEXTURE = static_cast<int>(0x8a8a000au);
constexpr int MFSR2_INVALID_TEXTURE = static_cast<int>(0x8a8a000bu);
constexpr int MFSR2_INVALID_PARAMETER = static_cast<int>(0x8a8a000du);
constexpr int MFSR2_RENDER_SIZE = static_cast<int>(0x8a8a000eu);
constexpr int MFSR2_NOT_AVAILABLE = static_cast<int>(0x8a8a0012u);
constexpr int MFSR2_INVALID_SHARED = static_cast<int>(0x8a8a0014u);
constexpr int MFSR2_TOO_MANY_SHARED = static_cast<int>(0x8a8a0015u);

struct Requirements {
  uint64_t size = 0;
  uint64_t alignment = 0;
  uint64_t count = 0;
};

struct Mfsr2SharedParameters {
  uint32_t profile = 0;
  uint32_t flags = 0;
  const MemoryBlock *blocks = nullptr;
  uint64_t block_count = 0;
  uint16_t max_width = 7680;
  uint16_t max_height = 4320;
  uint32_t reserved = 0;
};

struct Mfsr2ContextParameters {
  uint32_t profile = 0;
  uint32_t reserved = 0;
  const void *shared = nullptr;
  const MemoryBlock *blocks = nullptr;
  uint64_t block_count = 0;
  const char *name = nullptr;
  uint16_t width = 3840;
  uint16_t height = 2160;
  uint32_t color_space = 0;
};
static_assert(offsetof(Mfsr2ContextParameters, width) == 0x28);

struct Mfsr2DispatchParameters {
  const uint32_t *output = nullptr;
  const uint32_t *color = nullptr;
  const uint32_t *motion = nullptr;
  const uint32_t *depth = nullptr;
  const uint32_t *exposure = nullptr;
  const uint32_t *particle_mask = nullptr;
  float pre_exposure = 1.0f;
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  float jitter[2]{};
  float motion_scale[2]{1.0f, 1.0f};
  float motion_offset[2]{};
  float depth_range[2]{};
  uint8_t reset = 0;
  uint8_t reserved = 0;
  uint8_t encoding = 0;
  uint8_t particle_bits = 0;
  uint32_t flags = 0;
  float sharpness = 0.0f;
};
static_assert(offsetof(Mfsr2DispatchParameters, x) == 0x34);
static_assert(offsetof(Mfsr2DispatchParameters, flags) == 0x68);
static_assert(offsetof(Mfsr2DispatchParameters, sharpness) == 0x6c);

using GetRequirements = int(KYTY_SYSV_ABI *)(Requirements *, const void *);
using Create = int(KYTY_SYSV_ABI *)(void **, const void *);

class PsmlMfsr2Test : public testing::Test {
protected:
  static void SetUpTestSuite() {
    Requirements requirements;
    const Mfsr2SharedParameters params;
    ASSERT_EQ(Function<GetRequirements>("1ic5q-kdOsc")(&requirements, &params),
              MFSR2_NOT_INITIALIZED);
    g_trinity = false;
    ASSERT_EQ(Function<Initialize>("o+NM86gEwFE")(), MFSR2_NOT_AVAILABLE);
    g_trinity = true;
    ASSERT_EQ(Function<Initialize>("o+NM86gEwFE")(), 0);
    ASSERT_EQ(Function<Initialize>("o+NM86gEwFE")(), MFSR2_ALREADY_INITIALIZED);
  }

  void *NewContext(uint16_t width, uint16_t height, uint64_t block_count,
                   int expected = 0) {
    Mfsr2ContextParameters params;
    params.shared = &shared_handle;
    params.blocks = blocks.data();
    params.block_count = block_count;
    params.width = width;
    params.height = height;
    void *context = nullptr;
    EXPECT_EQ(Function<Create>("m9JLPc3wOQw")(&context, &params), expected);
    EXPECT_EQ(context != nullptr, expected == 0);
    return context;
  }

  std::array<MemoryBlock, 127> blocks;
  int shared_handle = 0;
};

TEST_F(PsmlMfsr2Test, SharedRequirementsCoverMaximumsUpTo8K) {
  Mfsr2SharedParameters params;
  Requirements requirements;
  ASSERT_EQ(Function<GetRequirements>("1ic5q-kdOsc")(&requirements, &params),
            0);
  EXPECT_EQ(requirements.size, 0x200000u);
  EXPECT_EQ(requirements.alignment, 0x200000u);
  EXPECT_EQ(requirements.count, 123u);
  params.max_width = 959;
  EXPECT_EQ(Function<GetRequirements>("1ic5q-kdOsc")(&requirements, &params),
            MFSR2_INVALID_PARAMETER);
  params.max_width = 3840;
  params.max_height = 4321;
  EXPECT_EQ(Function<GetRequirements>("1ic5q-kdOsc")(&requirements, &params),
            MFSR2_INVALID_PARAMETER);
  params.max_height = 2160;
  params.profile = 1;
  EXPECT_EQ(Function<GetRequirements>("1ic5q-kdOsc")(&requirements, &params),
            MFSR2_INVALID_PROFILE);
  EXPECT_EQ(Function<GetRequirements>("1ic5q-kdOsc")(nullptr, &params),
            MFSR2_NULL_ARGUMENT);
}

TEST_F(PsmlMfsr2Test, SharedResourcesAreSingleAndTakeTheRequiredBlocks) {
  Mfsr2SharedParameters params;
  params.blocks = blocks.data();
  params.block_count = 122;
  void *shared = nullptr;
  EXPECT_EQ(Function<Create>("gMduXCLYrNg")(&shared, &params),
            MFSR2_INVALID_PARAMETER);
  params.block_count = 123;
  ASSERT_EQ(Function<Create>("gMduXCLYrNg")(&shared, &params), 0);
  ASSERT_NE(shared, nullptr);
  EXPECT_EQ(Function<Create>("gMduXCLYrNg")(nullptr, &params),
            MFSR2_TOO_MANY_SHARED);
  EXPECT_EQ(Function<Release>("0GAw7SmkwII")(shared), 0);
  ASSERT_EQ(Function<Create>("gMduXCLYrNg")(&shared, &params), 0);
  EXPECT_EQ(Function<Release>("0GAw7SmkwII")(shared), 0);
}

TEST_F(PsmlMfsr2Test, ContextRequirementsScaleWithOutputAndFourContextsFit) {
  Mfsr2ContextParameters params;
  params.shared = &shared_handle;
  Requirements requirements;
  for (const auto [width, height, count] :
       std::array<std::array<uint16_t, 3>, 5>{{{3840, 2160, 32},
                                               {1920, 1080, 8},
                                               {2560, 1440, 15},
                                               {7680, 4320, 127},
                                               {1, 1, 1}}}) {
    params.width = width;
    params.height = height;
    ASSERT_EQ(
        Function<GetRequirements>("5z2gBlqxJ+0")(&requirements, &params), 0);
    EXPECT_EQ(requirements.count, count) << width << "x" << height;
  }
  params.color_space = 2;
  EXPECT_EQ(Function<GetRequirements>("5z2gBlqxJ+0")(&requirements, &params),
            MFSR2_INVALID_PARAMETER);
  params.color_space = 0;
  params.shared = nullptr;
  EXPECT_EQ(Function<GetRequirements>("5z2gBlqxJ+0")(&requirements, &params),
            MFSR2_INVALID_SHARED);

  std::vector<void *> contexts;
  for (int i = 0; i < 4; ++i) {
    contexts.push_back(NewContext(1920, 1080, 8));
  }
  NewContext(1920, 1080, 1, MFSR2_TOO_MANY_SHARED);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(contexts.back()), 0);
  NewContext(1920, 1080, 1, MFSR2_INVALID_PARAMETER);
  contexts.back() = NewContext(1, 1, 1);
  for (auto *context : contexts) {
    EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), 0);
  }
}

TEST_F(PsmlMfsr2Test, DispatchFillsTheReservedSpaceWithOnePacket) {
  void *context = NewContext(3840, 2160, 32);
  std::array<uint32_t, 2> size{0, 0xdeadbeef};
  ASSERT_EQ(Function<GetSize>("ZLL31lzzxr4")(context, size.data()), 0);
  EXPECT_EQ(size[1], 0xdeadbeefu);
  const uint32_t dwords = size[0];
  ASSERT_EQ(dwords, 0x800u);
  auto output = Texture(3840, 2160, 0x10000);
  auto color = Texture(2944, 1656, 0x20000);
  Mfsr2DispatchParameters params;
  params.output = output.data();
  params.color = color.data();
  params.width = 2560;
  params.height = 1440;
  std::vector<uint32_t> command(dwords + 2, 0xdeadbeef);
  const CommandSpace space{command.data() + 1, dwords};
  ASSERT_EQ(Function<Dispatch>("lrJwpLjKXRc")(context, &space, &params), 0);
  EXPECT_EQ(command[1], KYTY_PM4(dwords, Pm4::IT_NOP, Pm4::R_PSSR));
  Pssr::Request request;
  std::memcpy(&request, command.data() + 2, sizeof(request));
  EXPECT_EQ(std::memcmp(request.output, output.data(), sizeof(request.output)),
            0);
  EXPECT_EQ(std::memcmp(request.input, color.data(), sizeof(request.input)), 0);
  EXPECT_EQ(request.width, 2560u);
  EXPECT_EQ(request.height, 1440u);
  Pssr::Extension ext;
  bool has_ext = false;
  ASSERT_TRUE(Pssr::ParsePacket(command.data() + 2, dwords - 1, &request, &ext,
                                &has_ext));
  EXPECT_TRUE(has_ext);
  EXPECT_EQ(ext.source, static_cast<uint32_t>(Pssr::Source::Mfsr2));
  EXPECT_TRUE(std::all_of(command.begin() + 2 + Pssr::PacketBodyV2,
                          command.end() - 1,
                          [](uint32_t value) { return value == 0; }));
  EXPECT_EQ(command.front(), 0xdeadbeefu);
  EXPECT_EQ(command.back(), 0xdeadbeefu);

  const auto expect_nop = [&](const void *dispatch_context, int expected) {
    command[1] = 0xdeadbeef;
    EXPECT_EQ(Function<Dispatch>("lrJwpLjKXRc")(dispatch_context, &space,
                                                &params),
              expected);
    EXPECT_EQ(command[1], KYTY_PM4(dwords, Pm4::IT_NOP, Pm4::R_ZERO));
  };
  params.x = 385;
  expect_nop(context, MFSR2_INVALID_TEXTURE);
  params.x = 0;
  params.height = 0;
  expect_nop(context, MFSR2_RENDER_SIZE);
  params.height = 1440;
  params.color = nullptr;
  expect_nop(context, MFSR2_NULL_TEXTURE);
  params.color = color.data();
  output = Texture(3840, 2159, 0x10000);
  expect_nop(context, MFSR2_INVALID_TEXTURE);
  expect_nop(nullptr, MFSR2_INVALID_CONTEXT);
  EXPECT_EQ(command.front(), 0xdeadbeefu);
  EXPECT_EQ(command.back(), 0xdeadbeefu);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), 0);
}

TEST_F(PsmlMfsr2Test, DispatchCarriesTemporalInputs) {
  void *context = NewContext(3840, 2160, 32);
  const auto output = Texture(3840, 2160, 0x10000);
  const auto color = Texture(2560, 1440, 0x20000);
  const auto motion = Texture(2560, 1440, 0x30000);
  const auto depth = Texture(2560, 1440, 0x40000);
  const auto exposure = Texture(1, 1, 0x50000);
  Mfsr2DispatchParameters params{.output = output.data(),
                                 .color = color.data(),
                                 .motion = motion.data(),
                                 .depth = depth.data(),
                                 .exposure = exposure.data(),
                                 .pre_exposure = 0.5f,
                                 .x = 32,
                                 .y = 24,
                                 .width = 1920,
                                 .height = 1080,
                                 .jitter = {-0.125f, 0.5f},
                                 .motion_scale = {-1280.0f, 720.0f},
                                 .reset = 1,
                                 .flags = 1};
  std::vector<uint32_t> command(0x800);
  const CommandSpace space{command.data(), 0x800};
  const auto dispatch = [&] {
    EXPECT_EQ(Function<Dispatch>("lrJwpLjKXRc")(context, &space, &params), 0);
    Pssr::Request request;
    std::memcpy(&request, command.data() + 1, sizeof(request));
    return request;
  };
  auto request = dispatch();
  EXPECT_EQ(std::to_array(request.motion), motion);
  EXPECT_EQ(std::to_array(request.depth), depth);
  EXPECT_EQ(std::to_array(request.exposure), exposure);
  EXPECT_EQ(request.context, reinterpret_cast<uintptr_t>(context));
  EXPECT_EQ(request.x, 32u);
  EXPECT_EQ(request.y, 24u);
  EXPECT_EQ(std::to_array(request.jitter), std::to_array(params.jitter));
  EXPECT_EQ(std::to_array(request.motion_scale),
            std::to_array(params.motion_scale));
  EXPECT_EQ(request.pre_exposure, 0.5f);
  EXPECT_EQ(request.flags, Pssr::kReset | Pssr::kReverseDepth);

  params.reset = 0;
  params.flags = 1u << 1;
  params.motion = nullptr;
  request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kAutoExposure);
  EXPECT_EQ(std::to_array(request.motion), decltype(motion){});
  params.flags = 0;
  params.encoding = 1;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  params.encoding = 0;
  params.flags = 1u << 2;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  params.flags = 0;
  params.motion_offset[0] = 1.0f;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), 0);
}

// A dispatch rejects a set reserved byte, a pre-exposure that is not a positive finite value
// and a render size past the context's output, and a space without room for the packet is
// corrupted under one NOP. A context's first written packet starts its history.
TEST_F(PsmlMfsr2Test, DispatchChecksParametersAndResetsANewContext) {
  void *context = NewContext(1920, 1080, 8);
  const auto output = Texture(1920, 1080, 0x10000);
  const auto color = Texture(1920, 1080, 0x20000);
  Mfsr2DispatchParameters params{.output = output.data(), .color = color.data(),
                                 .width = 1920, .height = 1080};
  std::vector<uint32_t> command(0x800);
  CommandSpace space{command.data(), 0x800};
  const auto dispatch = [&](int expected) {
    command[0] = 0xdeadbeef;
    EXPECT_EQ(Function<Dispatch>("lrJwpLjKXRc")(context, &space, &params), expected);
    Pssr::Request request;
    std::memcpy(&request, command.data() + 1, sizeof(request));
    return request.flags;
  };
  for (const float exposure : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN(),
                               std::numeric_limits<float>::infinity()}) {
    params.pre_exposure = exposure;
    dispatch(MFSR2_INVALID_PARAMETER);
  }
  params.pre_exposure = 1.0f;
  params.reserved = 1;
  dispatch(MFSR2_INVALID_PARAMETER);
  params.reserved = 0;
  params.width = 1921;
  dispatch(MFSR2_RENDER_SIZE);
  params.width = 1920;
  params.x = UINT32_MAX;
  dispatch(MFSR2_INVALID_TEXTURE);
  params.x = 0;
  space.dwords = Pssr::RequestDwords;
  dispatch(MFSR2_CORRUPTED);
  EXPECT_EQ(command[0], KYTY_PM4(Pssr::RequestDwords, Pm4::IT_NOP, Pm4::R_ZERO));
  space.dwords = 0;
  dispatch(MFSR2_CORRUPTED);
  EXPECT_EQ(command[0], 0xdeadbeefu);
  space.dwords = 0x800;
  EXPECT_EQ(dispatch(0), Pssr::kReset);
  EXPECT_EQ(dispatch(0), 0u);
  const auto serial = [&] {
    Pssr::Extension ext{};
    std::memcpy(&ext, command.data() + 1 + Pssr::RequestDwords, sizeof(ext));
    return ext.context_generation;
  };
  const auto first = serial();
  EXPECT_NE(first, 0u);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), 0);
  dispatch(MFSR2_INVALID_CONTEXT);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), MFSR2_INVALID_CONTEXT);
  context = NewContext(1920, 1080, 8);
  EXPECT_EQ(dispatch(0), Pssr::kReset);
  EXPECT_NE(serial(), first);
  EXPECT_EQ(dispatch(0), 0u);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), 0);
}


// Version 2 packets: the Extension after the Request carries the inputs and
// fields the Request has no room for, as the title passed them, and what the
// library found about each. Nothing in it changes the Request.
Pssr::Request ParseV2(const std::vector<uint32_t> &command,
                      Pssr::Extension *ext) {
  Pssr::Request request{};
  bool has_ext = false;
  EXPECT_TRUE(Pssr::ParsePacket(command.data() + 1,
                                static_cast<uint32_t>(command.size()) - 1,
                                &request, ext, &has_ext));
  EXPECT_TRUE(has_ext);
  return request;
}

TEST_F(PsmlTest, PacketVersion2CarriesThePreviousDepthAndMotionFields) {
  const auto output = Texture(960, 540, 0x10000);
  const auto input = Texture(960, 540, 0x20000);
  const auto motion = Texture(960, 540, 0x30000);
  const auto depth = Texture(960, 540, 0x40000);
  const auto previous = Texture(960, 540, 0x60000);
  DispatchParameters params{.output = output.data(),
                            .input = input.data(),
                            .motion = motion.data(),
                            .previous_depth = previous.data(),
                            .depth = depth.data(),
                            .width = 640,
                            .height = 360,
                            .x = 16,
                            .y = 8,
                            .motion_gamma = 1.0f,
                            .flags = 1u << 15};
  uint32_t dwords = 0;
  ASSERT_EQ(Function<GetSize>("AHalTX9wFZY")(context, &dwords), 0);
  ASSERT_EQ(dwords, Pssr::PacketBodyV2 + 1);
  std::vector<uint32_t> command(dwords, 0xdeadbeef);
  const CommandSpace space{command.data(), dwords};
  Pssr::Extension ext{};
  const auto dispatch = [&] {
    EXPECT_EQ(Function<Dispatch>("94iBp3KvIuI")(context, &space, &params), 0);
    return ParseV2(command, &ext);
  };
  auto request = dispatch();
  EXPECT_EQ(ext.magic, Pssr::ExtensionMagic);
  EXPECT_EQ(ext.dwords, Pssr::ExtensionDwords);
  EXPECT_EQ(ext.source, static_cast<uint32_t>(Pssr::Source::Psml));
  EXPECT_EQ(ext.title_flags, 1u << 15);
  EXPECT_EQ(std::to_array(ext.previous_depth), previous);
  EXPECT_EQ(ext.present, Pssr::kHasPreviousDepth);
  EXPECT_EQ(ext.issues, 0u);
  EXPECT_EQ(ext.context_width, 960u);
  EXPECT_EQ(ext.context_height, 540u);
  EXPECT_EQ(request.flags, Pssr::kReverseDepth);
  EXPECT_EQ(std::to_array(request.depth), depth);

  // A previous depth short of the render rectangle, or at the output's
  // address, is kept as passed and flagged unusable.
  const auto small = Texture(640, 360, 0x60000);
  params.previous_depth = small.data();
  request = dispatch();
  EXPECT_EQ(ext.issues, Pssr::kPreviousDepthInvalid);
  EXPECT_EQ(std::to_array(ext.previous_depth), small);
  EXPECT_EQ(request.flags, Pssr::kReverseDepth);
  params.previous_depth = output.data();
  dispatch();
  EXPECT_EQ(ext.issues,
            Pssr::kPreviousDepthInvalid | Pssr::kInputAliasesOutput);
  params.previous_depth = nullptr;
  dispatch();
  EXPECT_EQ(ext.present, 0u);
  EXPECT_EQ(ext.issues, 0u);
  EXPECT_EQ(std::to_array(ext.previous_depth), decltype(previous){});

  // Motion offset, gamma and a VR lookup are recorded; they still make the
  // dispatch spatial, as before.
  params.previous_depth = previous.data();
  params.motion_offset[0] = 0.5f;
  params.motion_gamma = 2.2f;
  params.vr_lookup = &params;
  request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kReverseDepth | Pssr::kSpatialOnly);
  EXPECT_EQ(ext.present, Pssr::kHasPreviousDepth | Pssr::kHasMotionOffset |
                             Pssr::kHasMotionGamma | Pssr::kHasVrLookup);
  EXPECT_EQ(ext.motion_offset[0], 0.5f);
  EXPECT_EQ(ext.motion_gamma, 2.2f);
  EXPECT_EQ(command.size(), dwords);
}

TEST_F(PsmlTest, NonFiniteTemporalFieldsMakeTheDispatchSpatial) {
  const auto output = Texture(960, 540, 0x10000);
  const auto input = Texture(960, 540, 0x20000);
  const auto motion = Texture(960, 540, 0x30000);
  const auto depth = Texture(960, 540, 0x40000);
  DispatchParameters params{.output = output.data(),
                            .input = input.data(),
                            .motion = motion.data(),
                            .depth = depth.data(),
                            .width = 960,
                            .height = 540};
  std::vector<uint32_t> command(Pssr::PacketBodyV2 + 1);
  const CommandSpace space{command.data(),
                           static_cast<uint32_t>(command.size())};
  Pssr::Extension ext{};
  const auto dispatch = [&] {
    EXPECT_EQ(Function<Dispatch>("94iBp3KvIuI")(context, &space, &params), 0);
    return ParseV2(command, &ext);
  };
  constexpr float nan = std::numeric_limits<float>::quiet_NaN();
  constexpr float inf = std::numeric_limits<float>::infinity();
  EXPECT_EQ(dispatch().flags, 0u);
  params.jitter[1] = nan;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  EXPECT_EQ(ext.issues, Pssr::kNonFiniteJitter);
  params.jitter[1] = 0.0f;
  params.motion_scale[0] = -inf;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  EXPECT_EQ(ext.issues, Pssr::kNonFiniteMotionScale);
  params.motion_scale[0] = 1.0f;
  params.pre_exposure = nan;
  const auto request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kSpatialOnly);
  EXPECT_EQ(request.pre_exposure, 1.0f);
  EXPECT_EQ(ext.issues, Pssr::kNonFinitePreExposure);
  params.pre_exposure = 1.0f;
  params.motion_gamma = nan;
  EXPECT_EQ(dispatch().flags, Pssr::kSpatialOnly);
  EXPECT_EQ(ext.issues, Pssr::kNonFiniteMotionGamma);
  params.motion_gamma = 0.0f;
  // An unusable depth or motion image is reported; the Request still
  // carries it as before (the host renderer resolves it).
  const auto small = Texture(480, 270, 0x40000);
  params.depth = small.data();
  EXPECT_EQ(dispatch().flags, 0u);
  EXPECT_EQ(ext.issues, Pssr::kDepthInvalid);
  params.depth = depth.data();
  params.motion = output.data();
  EXPECT_EQ(dispatch().flags, 0u);
  EXPECT_EQ(ext.issues, Pssr::kMotionInvalid | Pssr::kInputAliasesOutput);
}

TEST_F(PsmlTest, LegacyDispatchRecordsItsSourceAndPreviousDepthSlot) {
  const auto output = Texture(960, 540, 0x10000);
  const auto input = Texture(960, 540, 0x20000);
  const auto previous = Texture(960, 540, 0x60000);
  LegacyDispatchParameters params{.output = output.data(),
                                  .input = input.data(),
                                  .width = 640,
                                  .height = 360,
                                  .flags = (1u << 15) | (1u << 16)};
  // The legacy block shares the first resource slots (previous depth: slot 3,
  // at +0x18, which is +0x08 into its unused bytes).
  const uint32_t *previous_pointer = previous.data();
  std::memcpy(params.unused.data() + 0x08, &previous_pointer,
              sizeof(previous_pointer));
  std::vector<uint32_t> command(Pssr::PacketBodyV2 + 1);
  const CommandSpace space{command.data(),
                           static_cast<uint32_t>(command.size())};
  ASSERT_EQ(Function<Dispatch>("RUNLFro+qok")(context, &space, &params), 0);
  Pssr::Extension ext{};
  const auto request = ParseV2(command, &ext);
  EXPECT_EQ(ext.source, static_cast<uint32_t>(Pssr::Source::PsmlLegacy));
  EXPECT_EQ(ext.title_flags, 1u << 15); // its two flags, as the HLE keeps them
  EXPECT_EQ(std::to_array(ext.previous_depth), previous);
  EXPECT_EQ(ext.present, Pssr::kHasPreviousDepth);
  EXPECT_EQ(request.flags, Pssr::kReverseDepth);
}

TEST(PssrPacketTest, ParsesVersion1And2BodiesAndRejectsMalformedExtensions) {
  std::vector<uint32_t> body(Pssr::PacketBodyV2, 0);
  Pssr::Request request{};
  request.width = 1920;
  std::memcpy(body.data(), &request, sizeof(request));
  Pssr::Extension ext{};
  ext.magic = Pssr::ExtensionMagic;
  ext.dwords = Pssr::ExtensionDwords;
  ext.source = static_cast<uint32_t>(Pssr::Source::Mfsr2);
  std::memcpy(body.data() + Pssr::RequestDwords, &ext, sizeof(ext));
  Pssr::Request parsed{};
  Pssr::Extension out{};
  bool has_ext = false;
  ASSERT_TRUE(Pssr::ParsePacket(body.data(), Pssr::PacketBodyV2, &parsed, &out,
                                &has_ext));
  EXPECT_TRUE(has_ext);
  EXPECT_EQ(parsed.width, 1920u);
  EXPECT_EQ(out.source, static_cast<uint32_t>(Pssr::Source::Mfsr2));
  // Version 1: no extension.
  ASSERT_TRUE(Pssr::ParsePacket(body.data(), Pssr::PacketBodyV1, &parsed, &out,
                                &has_ext));
  EXPECT_FALSE(has_ext);
  EXPECT_EQ(out.magic, 0u);
  // A wrong magic or size is not an extension (the packet stays version 1).
  body[Pssr::RequestDwords] ^= 1u;
  ASSERT_TRUE(Pssr::ParsePacket(body.data(), Pssr::PacketBodyV2, &parsed, &out,
                                &has_ext));
  EXPECT_FALSE(has_ext);
  body[Pssr::RequestDwords] ^= 1u;
  body[Pssr::RequestDwords + 1] += 1;
  ASSERT_TRUE(Pssr::ParsePacket(body.data(), Pssr::PacketBodyV2, &parsed, &out,
                                &has_ext));
  EXPECT_FALSE(has_ext);
  // Too short for a Request.
  EXPECT_FALSE(Pssr::ParsePacket(body.data(), Pssr::PacketBodyV1 - 1, &parsed,
                                 &out, &has_ext));
  EXPECT_FALSE(Pssr::ParsePacket(nullptr, Pssr::PacketBodyV2, &parsed, &out,
                                 &has_ext));
}

TEST_F(PsmlMfsr2Test, PacketVersion2CarriesParticleMaskDepthRangeAndColorSpace) {
  Mfsr2ContextParameters context_params;
  context_params.shared = &shared_handle;
  context_params.blocks = blocks.data();
  context_params.block_count = 32;
  context_params.color_space = 1;
  void *context = nullptr;
  ASSERT_EQ(Function<Create>("m9JLPc3wOQw")(&context, &context_params), 0);
  const auto output = Texture(3840, 2160, 0x10000);
  const auto color = Texture(2560, 1440, 0x20000);
  const auto motion = Texture(2560, 1440, 0x30000);
  const auto depth = Texture(2560, 1440, 0x40000);
  const auto particles = Texture(2560, 1440, 0x60000);
  Mfsr2DispatchParameters params{.output = output.data(),
                                 .color = color.data(),
                                 .motion = motion.data(),
                                 .depth = depth.data(),
                                 .particle_mask = particles.data(),
                                 .width = 1920,
                                 .height = 1080,
                                 .depth_range = {0.25f, 1.0f},
                                 .particle_bits = 3,
                                 .flags = 1,
                                 .sharpness = 0.5f};
  std::vector<uint32_t> command(0x800);
  const CommandSpace space{command.data(), 0x800};
  Pssr::Extension ext{};
  const auto dispatch = [&] {
    EXPECT_EQ(Function<Dispatch>("lrJwpLjKXRc")(context, &space, &params), 0);
    return ParseV2(command, &ext);
  };
  auto request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kReset | Pssr::kReverseDepth);
  EXPECT_EQ(ext.source, static_cast<uint32_t>(Pssr::Source::Mfsr2));
  EXPECT_EQ(ext.title_flags, 1u);
  EXPECT_EQ(std::to_array(ext.particle_mask), particles);
  EXPECT_EQ(ext.particle_bits, 3u);
  EXPECT_EQ(ext.encoding, 0u);
  EXPECT_EQ(ext.depth_range[0], 0.25f);
  EXPECT_EQ(ext.depth_range[1], 1.0f);
  EXPECT_EQ(ext.sharpness, 0.5f);
  EXPECT_EQ(ext.color_space, 1u);
  EXPECT_EQ(ext.context_width, 3840u);
  EXPECT_EQ(ext.context_height, 2160u);
  EXPECT_EQ(ext.present, Pssr::kHasParticleMask | Pssr::kHasParticleBits |
                             Pssr::kHasDepthRange | Pssr::kHasSharpness |
                             Pssr::kHasColorSpace);
  EXPECT_EQ(ext.issues, 0u);

  // The block PPSA38500 01.002.001 fills (static stores at its one call site:
  // no particle mask, bits, encoding, motion offset or sharpness; flags 1)
  // stays temporal.
  params.particle_mask = nullptr;
  params.particle_bits = 0;
  params.sharpness = 0.0f;
  params.depth_range[0] = params.depth_range[1] = 0.0f;
  request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kReverseDepth);
  EXPECT_EQ(ext.present, Pssr::kHasColorSpace);
  EXPECT_EQ(ext.issues, 0u);

  // A particle mask short of the render rectangle is kept and flagged.
  const auto small = Texture(1280, 720, 0x60000);
  params.particle_mask = small.data();
  request = dispatch();
  EXPECT_EQ(ext.issues, Pssr::kParticleMaskInvalid);
  EXPECT_EQ(request.flags, Pssr::kReverseDepth);
  params.particle_mask = nullptr;

  // Non-finite fields: jitter and motion scale make it spatial, the
  // carried-only ones are flagged.
  constexpr float nan = std::numeric_limits<float>::quiet_NaN();
  params.depth_range[1] = nan;
  params.sharpness = nan;
  request = dispatch();
  EXPECT_EQ(request.flags, Pssr::kReverseDepth);
  EXPECT_EQ(ext.issues,
            Pssr::kNonFiniteDepthRange | Pssr::kNonFiniteSharpness);
  params.depth_range[1] = 1.0f;
  params.sharpness = 0.0f;
  params.jitter[0] = nan;
  EXPECT_EQ(dispatch().flags, Pssr::kReverseDepth | Pssr::kSpatialOnly);
  EXPECT_EQ(ext.issues, Pssr::kNonFiniteJitter);
  EXPECT_EQ(Function<Release>("Kyy1baXgaVU")(context), 0);
}
} // namespace

int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  Libs::LibPsml::InitPsml_1(&g_symbols);
  return RUN_ALL_TESTS();
}
