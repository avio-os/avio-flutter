// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/fml/file.h"
#include "flutter/fml/synchronization/waitable_event.h"

#include <limits>
#include <set>

#include "flutter/testing/testing.h"  // IWYU pragma: keep
#include "impeller/base/validation.h"
#include "impeller/core/formats.h"
#include "impeller/renderer/backend/vulkan/command_buffer_vk.h"
#include "impeller/renderer/backend/vulkan/command_pool_vk.h"
#include "impeller/renderer/backend/vulkan/context_vk.h"
#include "impeller/renderer/backend/vulkan/pipeline_library_vk.h"
#include "impeller/renderer/backend/vulkan/swapchain/surface_vk.h"
#include "impeller/renderer/backend/vulkan/swapchain/transients_pool_vk.h"
#include "impeller/renderer/backend/vulkan/test/mock_vulkan.h"
#include "impeller/renderer/backend/vulkan/texture_vk.h"
#include "vulkan/vulkan_core.h"

namespace impeller {
namespace testing {

TEST(ContextVKTest, CommonHardwareConcurrencyConfigurations) {
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(100u), 4u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(9u), 4u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(8u), 4u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(7u), 3u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(6u), 3u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(5u), 2u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(4u), 2u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(3u), 1u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(2u), 1u);
  EXPECT_EQ(ContextVK::ChooseThreadCountForWorkers(1u), 1u);
}

TEST(ContextVKTest, ReadOnlyPipelineCacheNeverPersists) {
  fml::ScopedTemporaryDirectory cache_directory;
  auto context = MockVulkanContextBuilder()
                     .SetSettingsCallback(
                         [&cache_directory](ContextVK::Settings& settings) {
                           settings.cache_directory =
                               fml::Duplicate(cache_directory.fd().get());
                           settings.pipeline_cache_access =
                               PipelineCacheAccessVK::kReadOnly;
                           settings.pipeline_cache_max_data_bytes = 1024u;
                         })
                     .Build();
  ASSERT_TRUE(context);

  auto pipeline_library = context->GetPipelineLibrary();
  ASSERT_TRUE(pipeline_library);
  PipelineLibraryVK::Cast(*pipeline_library)
      .GetPSOCache()
      ->PersistCacheToDisk();

  EXPECT_FALSE(
      fml::FileExists(cache_directory.fd(), "flutter.impeller.vkcache"));
}

TEST(ContextVKTest, DeletesCommandPools) {
  std::weak_ptr<ContextVK> weak_context;
  std::weak_ptr<CommandPoolVK> weak_pool;
  {
    std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();
    auto const pool = context->GetCommandPoolRecycler()->Get();
    weak_pool = pool;
    weak_context = context;
    ASSERT_TRUE(weak_pool.lock());
    ASSERT_TRUE(weak_context.lock());
  }
  ASSERT_FALSE(weak_pool.lock());
  ASSERT_FALSE(weak_context.lock());
}

// Exercise the real allocator and surface builder. A failed cached attachment
// must not escape into the generic render-target helper's allocation fallback.
static void CheckRequiredSurfaceAllocationFailure(bool fail_depth, bool msaa) {
  ScopedValidationDisable disable_validation;
  bool fail_allocations = false;
  size_t failed_attempts = 0u;
  auto context =
      MockVulkanContextBuilder()
          .SetImageAllocationFailureCallback(
              [&](const VkImageCreateInfo& info) {
                const bool is_depth =
                    info.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
                if (fail_allocations && is_depth == fail_depth) {
                  failed_attempts++;
                  return true;
                }
                return false;
              })
          .Build();
  ASSERT_TRUE(context);
  TextureDescriptor desc;
  desc.size = ISize(640, 34);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;
  desc.usage = TextureUsage::kRenderTarget;
  desc.storage_mode = StorageMode::kDevicePrivate;
  auto resolve = context->GetResourceAllocator()->CreateTexture(desc);
  ASSERT_TRUE(resolve);
  auto source = std::const_pointer_cast<TextureSourceVK>(
      TextureVK::Cast(*resolve).GetTextureSource());
  auto pool = context->GetSwapchainTransientsPool();
  auto transients = pool->Acquire(desc, msaa);
  ASSERT_TRUE(transients);
  fail_allocations = true;
  auto failed =
      SurfaceVK::WrapSwapchainImage(transients, source, [] { return true; });
  EXPECT_FALSE(failed);
  EXPECT_EQ(failed_attempts, 1u);
  EXPECT_TRUE(GetMockVulkanQueueSubmitBatchCounts().empty());

  // A later opportunity retries this same cached entry after pressure clears.
  fail_allocations = false;
  auto recovered =
      SurfaceVK::WrapSwapchainImage(transients, source, [] { return true; });
  ASSERT_TRUE(recovered);
  EXPECT_TRUE(recovered->IsValid());
  EXPECT_TRUE(recovered->GetRenderTarget().GetDepthAttachment().has_value());
  EXPECT_TRUE(recovered->GetRenderTarget().GetStencilAttachment().has_value());
  EXPECT_EQ(pool->GetUsage().entries, 1u);
}

TEST(ContextVKTest, SurfaceRejectsFailedMultisampleColorAllocation) {
  CheckRequiredSurfaceAllocationFailure(false, true);
}

TEST(ContextVKTest, SurfaceRejectsFailedMultisampleDepthAllocation) {
  CheckRequiredSurfaceAllocationFailure(true, true);
}

TEST(ContextVKTest, SurfaceRejectsFailedSingleSampleDepthAllocation) {
  CheckRequiredSurfaceAllocationFailure(true, false);
}

// Red before EN46a: a second acquisition of a leased key allocated a second
// full attachment set.
TEST(ContextVKTest, TransientsPoolSharesOneEntryPerKeyWhileWrapperLeased) {
  TextureDescriptor desc;
  desc.size = ISize(100, 100);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;

  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD32FloatS8UInt,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 8u,
                            .max_bytes = 1024u * 1024u,
                            .allow_environment_override = false,
                        });

  auto first = pool.Acquire(desc, /*enable_msaa=*/true);
  ASSERT_TRUE(first);
  const auto usage = pool.GetUsage();
  EXPECT_EQ(usage.entries, 1u);

  // Two same-sized views in one frame: the second target shares the set.
  auto second = pool.Acquire(desc, /*enable_msaa=*/true);
  ASSERT_TRUE(second);
  EXPECT_EQ(first, second);
  EXPECT_EQ(pool.GetUsage(), usage);

  first.reset();
  auto third = pool.Acquire(desc, /*enable_msaa=*/true);
  EXPECT_EQ(third, second);
  EXPECT_EQ(pool.GetUsage(), usage);
}

// Red before EN46a: a key whose textures were still referenced by submitted
// GPU work allocated a second set for the next frame.
TEST(ContextVKTest, TransientsPoolSharesOneEntryPerKeyWhileTracked) {
  auto context = MockVulkanContextBuilder().Build();
  auto pool = context->GetSwapchainTransientsPool();

  TextureDescriptor desc;
  desc.size = ISize(100, 100);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;

  auto first = pool->Acquire(desc, /*enable_msaa=*/true);
  ASSERT_TRUE(first);
  auto* first_raw = first.get();
  auto msaa = first->GetMSAATexture();
  auto depth_stencil = first->GetDepthStencilTexture();
  ASSERT_TRUE(msaa);
  ASSERT_TRUE(depth_stencil);
  auto* msaa_raw = msaa.get();
  auto* depth_stencil_raw = depth_stencil.get();
  auto command_buffer = context->CreateCommandBuffer();
  ASSERT_TRUE(command_buffer);
  auto& command_buffer_vk = CommandBufferVK::Cast(*command_buffer);
  ASSERT_TRUE(command_buffer_vk.Track(msaa));
  ASSERT_TRUE(command_buffer_vk.Track(depth_stencil));

  first.reset();
  msaa.reset();
  depth_stencil.reset();
  auto second = pool->Acquire(desc, /*enable_msaa=*/true);
  ASSERT_TRUE(second);
  EXPECT_EQ(second.get(), first_raw);
  EXPECT_EQ(pool->GetUsage().entries, 1u);
  // The shared set hands out the same attachments, not fresh allocations.
  EXPECT_EQ(second->GetMSAATexture().get(), msaa_raw);
  EXPECT_EQ(second->GetDepthStencilTexture().get(), depth_stencil_raw);

  command_buffer.reset();
  auto third = pool->Acquire(desc, /*enable_msaa=*/true);
  EXPECT_EQ(third.get(), first_raw);
  EXPECT_EQ(pool->GetUsage().entries, 1u);
}

TEST(ContextVKTest, TransientsPoolDistinctKeysStayDistinct) {
  TextureDescriptor desc;
  desc.size = ISize(64, 64);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;
  TextureDescriptor wider = desc;
  wider.size = ISize(65, 64);
  TextureDescriptor taller = desc;
  taller.size = ISize(64, 65);
  TextureDescriptor other_format = desc;
  other_format.format = PixelFormat::kB8G8R8A8UNormInt;

  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD24UnormS8Uint,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 8u,
                            .max_bytes = 16u * 1024u * 1024u,
                            .allow_environment_override = false,
                        });

  auto base = pool.Acquire(desc, /*enable_msaa=*/true);
  auto single_sample = pool.Acquire(desc, /*enable_msaa=*/false);
  auto wide = pool.Acquire(wider, /*enable_msaa=*/true);
  auto tall = pool.Acquire(taller, /*enable_msaa=*/true);
  auto formatted = pool.Acquire(other_format, /*enable_msaa=*/true);
  ASSERT_TRUE(base && single_sample && wide && tall && formatted);
  const std::set<SwapchainTransientsVK*> distinct = {
      base.get(), single_sample.get(), wide.get(), tall.get(), formatted.get()};
  EXPECT_EQ(distinct.size(), 5u);
  EXPECT_EQ(pool.GetUsage().entries, 5u);

  // Re-acquiring every key returns its one entry.
  EXPECT_EQ(pool.Acquire(desc, /*enable_msaa=*/true), base);
  EXPECT_EQ(pool.Acquire(desc, /*enable_msaa=*/false), single_sample);
  EXPECT_EQ(pool.Acquire(wider, /*enable_msaa=*/true), wide);
  EXPECT_EQ(pool.Acquire(taller, /*enable_msaa=*/true), tall);
  EXPECT_EQ(pool.Acquire(other_format, /*enable_msaa=*/true), formatted);
  EXPECT_EQ(pool.GetUsage().entries, 5u);
}

// A shared entry is never trimmed while any render target or submitted GPU
// work still references its attachments.
TEST(ContextVKTest, TransientsPoolTrimKeepsSharedEntryWhileTracked) {
  auto context = MockVulkanContextBuilder().Build();
  auto pool = context->GetSwapchainTransientsPool();

  TextureDescriptor desc;
  desc.size = ISize(100, 100);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;

  auto first = pool->Acquire(desc, /*enable_msaa=*/true);
  auto second = pool->Acquire(desc, /*enable_msaa=*/true);
  ASSERT_TRUE(first);
  ASSERT_EQ(first, second);
  auto depth_stencil = first->GetDepthStencilTexture();
  ASSERT_TRUE(depth_stencil);
  auto command_buffer = context->CreateCommandBuffer();
  ASSERT_TRUE(command_buffer);
  ASSERT_TRUE(CommandBufferVK::Cast(*command_buffer).Track(depth_stencil));
  depth_stencil.reset();

  // Leased by one wrapper.
  first.reset();
  EXPECT_EQ(pool->TrimIdle().after.entries, 1u);
  // No wrapper, still referenced by recorded GPU work.
  second.reset();
  EXPECT_EQ(pool->TrimIdle().after.entries, 1u);
  // Idle.
  command_buffer.reset();
  EXPECT_EQ(pool->TrimIdle().after.entries, 0u);
}

// Reproduce the shipped Avio host profile without allocating GPU memory. A
// leased key is shared, so only distinct extents can exhaust the six-entry
// cap; slower GPU completion keeps those leases alive longer, and no OOM,
// broken driver, or battery policy is needed.
TEST(ContextVKTest, AvioSixEntryProfileRefusesBothSamplesUntilLeaseCompletes) {
  TextureDescriptor desc;
  desc.format = PixelFormat::kR8G8B8A8UNormInt;
  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD24UnormS8Uint,
                        false, {6u, 256u * 1024u * 1024u, false});
  std::vector<std::shared_ptr<SwapchainTransientsVK>> leases;
  for (int64_t i = 0; i < 6; i++) {
    desc.size = ISize(64 + i, 64);
    auto lease = pool.Acquire(desc, true);
    ASSERT_TRUE(lease);
    leases.push_back(std::move(lease));
    // A leased key never refuses its own re-acquisition.
    EXPECT_EQ(pool.Acquire(desc, true), leases.back());
  }
  desc.size = ISize(64, 70);
  for (size_t frame = 0; frame < 100u; frame++) {
    TransientsPoolRefusalVK refusal;
    EXPECT_FALSE(pool.Acquire(desc, true, &refusal));
    EXPECT_TRUE(refusal.refused);
    EXPECT_TRUE(refusal.entry_limit);
    EXPECT_FALSE(refusal.byte_limit);
    EXPECT_FALSE(refusal.invalid_footprint);
    EXPECT_EQ(refusal.entries, 6u);
    EXPECT_FALSE(pool.Acquire(desc, false, &refusal));
    EXPECT_TRUE(refusal.entry_limit);
    EXPECT_FALSE(refusal.byte_limit);
    EXPECT_EQ(pool.GetUsage().entries, 6u);
  }
  leases.pop_back();
  EXPECT_TRUE(pool.Acquire(desc, true));
  leases.clear();
  EXPECT_EQ(pool.TrimIdle().after.entries, 0u);
}

TEST(ContextVKTest, TransientsPoolNeverEvictsLeasedEntryToExceedLimit) {
  TextureDescriptor first_desc;
  first_desc.size = ISize(64, 64);
  first_desc.format = PixelFormat::kR8G8B8A8UNormInt;
  TextureDescriptor second_desc = first_desc;
  second_desc.size = ISize(65, 64);

  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD32FloatS8UInt,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 1u,
                            .max_bytes = 1024u * 1024u,
                            .allow_environment_override = false,
                        });

  auto first = pool.Acquire(first_desc, /*enable_msaa=*/false);
  ASSERT_TRUE(first);
  EXPECT_EQ(pool.GetUsage().entries, 1u);
  EXPECT_FALSE(pool.Acquire(second_desc, /*enable_msaa=*/false));
  EXPECT_EQ(pool.GetUsage().entries, 1u);

  first.reset();
  EXPECT_TRUE(pool.Acquire(second_desc, /*enable_msaa=*/false));
  EXPECT_EQ(pool.GetUsage().entries, 1u);
}

TEST(ContextVKTest, TransientsPoolRejectsEntryLargerThanByteBudget) {
  TextureDescriptor desc;
  desc.size = ISize(100, 100);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;

  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD32FloatS8UInt,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 8u,
                            .max_bytes = 1u,
                            .allow_environment_override = false,
                        });

  TransientsPoolRefusalVK refusal;
  EXPECT_FALSE(pool.Acquire(desc, /*enable_msaa=*/true, &refusal));
  EXPECT_TRUE(refusal.byte_limit);
  EXPECT_FALSE(refusal.entry_limit);
  EXPECT_FALSE(refusal.invalid_footprint);
  EXPECT_EQ(pool.GetUsage(), ResourceCacheUsage{});
}

TEST(ContextVKTest, TransientsPoolRejectsOverflowingFootprint) {
  TextureDescriptor desc;
  desc.size = ISize(std::numeric_limits<int64_t>::max(),
                    std::numeric_limits<int64_t>::max());
  desc.format = PixelFormat::kR8G8B8A8UNormInt;

  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD32FloatS8UInt,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 8u,
                            .max_bytes = std::numeric_limits<size_t>::max(),
                            .allow_environment_override = false,
                        });

  EXPECT_FALSE(pool.Acquire(desc, /*enable_msaa=*/true));
  EXPECT_EQ(pool.GetUsage(), ResourceCacheUsage{});
}

namespace {

TransientsPoolVK MakeOwnerTestPool() {
  return TransientsPoolVK(std::weak_ptr<Context>(),
                          PixelFormat::kD24UnormS8Uint,
                          /*supports_memoryless_textures=*/false,
                          TransientsPoolLimitsVK{
                              .max_entries = 8u,
                              .max_bytes = 64u * 1024u * 1024u,
                              .allow_environment_override = false,
                          });
}

TextureDescriptor OwnerTestDescriptor(int64_t width, int64_t height) {
  TextureDescriptor desc;
  desc.size = ISize(width, height);
  desc.format = PixelFormat::kR8G8B8A8UNormInt;
  return desc;
}

}  // namespace

// Red before EN46b: nothing released a removed view's set before the caps.
TEST(ContextVKTest, TransientsPoolRemovedViewReleasesItsOnlyKey) {
  auto pool = MakeOwnerTestPool();
  const auto desc = OwnerTestDescriptor(128, 64);
  ASSERT_TRUE(pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 7}));
  ASSERT_EQ(pool.GetUsage().entries, 1u);

  const auto released = pool.ReleaseOwner(TransientsOwnerVK{.view_id = 7});
  EXPECT_EQ(released.entries, 1u);
  EXPECT_GT(released.bytes, 0u);
  EXPECT_EQ(pool.GetUsage(), ResourceCacheUsage{});
}

// Red before EN46b: a resized view's old extent stayed until the caps.
TEST(ContextVKTest, TransientsPoolResizedViewReleasesOldKey) {
  auto pool = MakeOwnerTestPool();
  const auto before = OwnerTestDescriptor(128, 64);
  const auto after = OwnerTestDescriptor(128, 96);
  const TransientsOwnerVK owner{.view_id = 3};

  ASSERT_TRUE(pool.Acquire(before, true, owner));
  auto new_set = pool.Acquire(after, true, owner);
  ASSERT_TRUE(new_set);
  // Re-keying never frees inside Acquire.
  EXPECT_EQ(pool.GetUsage().entries, 2u);

  // The end-of-frame check frees the extent no existing view holds.
  EXPECT_EQ(pool.ReleaseOrphans().entries, 1u);
  EXPECT_EQ(pool.GetUsage().entries, 1u);
  EXPECT_EQ(pool.Acquire(after, true, owner), new_set);
  // Taking the old extent again is a fresh entry.
  auto again = pool.Acquire(before, true, TransientsOwnerVK{.view_id = 4});
  ASSERT_TRUE(again);
  EXPECT_EQ(pool.GetUsage().entries, 2u);
}

TEST(ContextVKTest, TransientsPoolSharedKeySurvivesOneOwnerRemoval) {
  auto pool = MakeOwnerTestPool();
  const auto desc = OwnerTestDescriptor(128, 64);
  auto first = pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 1});
  auto second = pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 2});
  ASSERT_TRUE(first);
  ASSERT_EQ(first, second);
  first.reset();
  second.reset();

  EXPECT_EQ(pool.ReleaseOwner(TransientsOwnerVK{.view_id = 1}).entries, 0u);
  EXPECT_EQ(pool.ReleaseOrphans().entries, 0u);
  EXPECT_EQ(pool.GetUsage().entries, 1u);

  EXPECT_EQ(pool.ReleaseOwner(TransientsOwnerVK{.view_id = 2}).entries, 1u);
  EXPECT_EQ(pool.GetUsage().entries, 0u);
}

// A successor view that takes the extent before its predecessor is removed
// keeps the warm set.
TEST(ContextVKTest, TransientsPoolMakeBeforeBreakRemountKeepsEntry) {
  auto pool = MakeOwnerTestPool();
  const auto desc = OwnerTestDescriptor(2880, 30);
  auto predecessor = pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 16});
  ASSERT_TRUE(predecessor);
  auto* set = predecessor.get();
  predecessor.reset();

  auto successor = pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 25});
  EXPECT_EQ(successor.get(), set);
  successor.reset();
  EXPECT_EQ(pool.ReleaseOwner(TransientsOwnerVK{.view_id = 16}).entries, 0u);
  EXPECT_EQ(pool.ReleaseOrphans().entries, 0u);
  EXPECT_EQ(pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 25}).get(),
            set);
}

// An orphan is freed only after its last wrapper and its last GPU use are
// gone; never while either still references the attachments.
TEST(ContextVKTest, TransientsPoolOrphanFreedOnlyWhenIdle) {
  auto context = MockVulkanContextBuilder().Build();
  auto pool = context->GetSwapchainTransientsPool();
  const auto desc = OwnerTestDescriptor(100, 100);
  const TransientsOwnerVK owner{.view_id = 9};

  auto leased = pool->Acquire(desc, true, owner);
  ASSERT_TRUE(leased);
  auto depth_stencil = leased->GetDepthStencilTexture();
  ASSERT_TRUE(depth_stencil);
  auto command_buffer = context->CreateCommandBuffer();
  ASSERT_TRUE(command_buffer);
  ASSERT_TRUE(CommandBufferVK::Cast(*command_buffer).Track(depth_stencil));
  depth_stencil.reset();

  // Still leased by a wrapper.
  EXPECT_EQ(pool->ReleaseOwner(owner).entries, 0u);
  EXPECT_EQ(pool->GetUsage().entries, 1u);
  // Only referenced by recorded GPU work.
  leased.reset();
  EXPECT_EQ(pool->ReleaseOrphans().entries, 0u);
  EXPECT_EQ(pool->GetUsage().entries, 1u);
  // Idle.
  command_buffer.reset();
  EXPECT_EQ(pool->ReleaseOrphans().entries, 1u);
  EXPECT_EQ(pool->GetUsage().entries, 0u);
}

// Hidden views keep ownership: an owned, idle, unorphaned entry is not
// released by the orphan check.
TEST(ContextVKTest, TransientsPoolOwnedIdleEntryIsNotAnOrphan) {
  auto pool = MakeOwnerTestPool();
  const auto desc = OwnerTestDescriptor(64, 64);
  ASSERT_TRUE(pool.Acquire(desc, true, TransientsOwnerVK{.view_id = 1}));
  EXPECT_EQ(pool.ReleaseOrphans().entries, 0u);
  EXPECT_EQ(pool.ReleaseOwner(TransientsOwnerVK{.view_id = 2}).entries, 0u);
  EXPECT_EQ(pool.GetUsage().entries, 1u);
}

// A refused acquisition leaves the owner on the extent it already holds.
TEST(ContextVKTest, TransientsPoolRefusedAcquisitionKeepsOwnership) {
  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD24UnormS8Uint,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 1u,
                            .max_bytes = 64u * 1024u * 1024u,
                            .allow_environment_override = false,
                        });
  const auto held = OwnerTestDescriptor(64, 64);
  const auto refused = OwnerTestDescriptor(64, 65);
  const TransientsOwnerVK owner{.view_id = 1};
  auto lease = pool.Acquire(held, true, owner);
  ASSERT_TRUE(lease);
  EXPECT_FALSE(pool.Acquire(refused, true, owner));
  lease.reset();
  EXPECT_EQ(pool.ReleaseOrphans().entries, 0u);
  EXPECT_EQ(pool.GetUsage().entries, 1u);
}

// At the caps an idle orphan is evicted before a warm owned entry.
TEST(ContextVKTest, TransientsPoolCapEvictsOrphansFirst) {
  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD24UnormS8Uint,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 2u,
                            .max_bytes = 64u * 1024u * 1024u,
                            .allow_environment_override = false,
                        });
  const auto hidden_view = OwnerTestDescriptor(64, 64);
  const auto old_extent = OwnerTestDescriptor(64, 65);
  const auto new_extent = OwnerTestDescriptor(64, 66);
  auto* warm =
      pool.Acquire(hidden_view, true, TransientsOwnerVK{.view_id = 1}).get();
  ASSERT_TRUE(pool.Acquire(old_extent, true, TransientsOwnerVK{.view_id = 2}));
  // View 2 moves; its old extent becomes an idle orphan at the LRU front.
  ASSERT_TRUE(pool.Acquire(new_extent, true, TransientsOwnerVK{.view_id = 2}));
  EXPECT_EQ(pool.GetUsage().entries, 2u);
  EXPECT_EQ(
      pool.Acquire(hidden_view, true, TransientsOwnerVK{.view_id = 1}).get(),
      warm);
}

// The device memory the allocator actually made for a set's attachments.
static size_t AttachmentAllocationBytes(SwapchainTransientsVK& set) {
  size_t bytes = 0u;
  if (const auto& msaa = set.GetMSAATexture()) {
    bytes += msaa->GetAllocatedByteSize();
  }
  if (const auto& depth_stencil = set.GetDepthStencilTexture()) {
    bytes += depth_stencil->GetAllocatedByteSize();
  }
  return bytes;
}

// Real bytes are the allocator's sizes (mock Vulkan reports a 1024-byte
// memory requirement per image), recorded once the attachments exist.
TEST(ContextVKTest, TransientsPoolAccountsNominalAndRealBytes) {
  auto context = MockVulkanContextBuilder().Build();
  auto pool = context->GetSwapchainTransientsPool();
  const auto desc = OwnerTestDescriptor(100, 100);
  auto set = pool->Acquire(desc, true);
  ASSERT_TRUE(set);
  // Nothing is allocated until a target materializes the attachments.
  EXPECT_EQ(pool->ReportUsage(false).real_bytes, 0u);
  ASSERT_TRUE(set->GetMSAATexture());
  ASSERT_TRUE(set->GetDepthStencilTexture());
  EXPECT_GE(set->GetMSAATexture()->GetAllocatedByteSize(), 1024u);
  EXPECT_GE(set->GetDepthStencilTexture()->GetAllocatedByteSize(), 1024u);

  const auto report = pool->ReportUsage(false);
  EXPECT_EQ(report.entries, 1u);
  EXPECT_EQ(report.nominal_bytes, pool->GetUsage().bytes);
  EXPECT_GT(report.nominal_bytes, 0u);
  EXPECT_EQ(report.real_bytes, AttachmentAllocationBytes(*set));
  EXPECT_EQ(report.leased_entries, 1u);
}

TEST(ContextVKTest, TransientsPoolPeakLeasedResetsOnReport) {
  auto pool = MakeOwnerTestPool();
  auto first = pool.Acquire(OwnerTestDescriptor(64, 64), true);
  auto second = pool.Acquire(OwnerTestDescriptor(32, 32), true);
  ASSERT_TRUE(first && second);
  const size_t both = pool.GetUsage().bytes;
  first.reset();
  second.reset();

  const auto report = pool.ReportUsage(/*start_new_interval=*/true);
  EXPECT_EQ(report.leased_entries, 0u);
  EXPECT_EQ(report.peak_leased_nominal_bytes, both);
  // The next interval starts from what is leased now.
  EXPECT_EQ(pool.ReportUsage(false).peak_leased_nominal_bytes, 0u);
  auto again = pool.Acquire(OwnerTestDescriptor(32, 32), true);
  EXPECT_LT(pool.ReportUsage(false).peak_leased_nominal_bytes, both);
  EXPECT_GT(pool.ReportUsage(false).peak_leased_nominal_bytes, 0u);
}

TEST(ContextVKTest, TransientsPoolReportsDistinctKeysDuplicatesAndOrphans) {
  auto context = MockVulkanContextBuilder().Build();
  auto pool = context->GetSwapchainTransientsPool();
  const auto island = OwnerTestDescriptor(2880, 30);
  const auto full = OwnerTestDescriptor(2880, 1800);
  // Three views; two share one extent.
  size_t island_bytes = 0u;
  for (int64_t view : {1, 2}) {
    auto set = pool->Acquire(island, true, TransientsOwnerVK{.view_id = view});
    ASSERT_TRUE(set && set->GetMSAATexture() && set->GetDepthStencilTexture());
    island_bytes = AttachmentAllocationBytes(*set);
  }
  ASSERT_GT(island_bytes, 0u);
  ASSERT_TRUE(pool->Acquire(full, true, TransientsOwnerVK{.view_id = 3}));

  auto report = pool->ReportUsage(true);
  EXPECT_EQ(report.entries, 2u);
  EXPECT_EQ(report.distinct_keys, 2u);
  EXPECT_EQ(report.duplicate_entries, 0u);
  EXPECT_EQ(report.orphans_released_entries, 0u);

  pool->ReleaseOwner(TransientsOwnerVK{.view_id = 1});
  pool->ReleaseOwner(TransientsOwnerVK{.view_id = 2});
  report = pool->ReportUsage(true);
  EXPECT_EQ(report.entries, 1u);
  EXPECT_EQ(report.orphans_released_entries, 1u);
  EXPECT_EQ(report.orphans_released_real_bytes, island_bytes);
  EXPECT_EQ(pool->ReportUsage(false).orphans_released_entries, 0u);
}

TEST(ContextVKTest, TransientsPoolReportsCreatedEntriesAndBytes) {
  auto context = MockVulkanContextBuilder().Build();
  auto pool = context->GetSwapchainTransientsPool();
  const auto desc = OwnerTestDescriptor(100, 100);
  size_t first_bytes = 0u;
  {
    auto set = pool->Acquire(desc, true);
    ASSERT_TRUE(set && set->GetMSAATexture() && set->GetDepthStencilTexture());
    first_bytes = AttachmentAllocationBytes(*set);
    // A hit creates nothing.
    ASSERT_EQ(pool->Acquire(desc, true), set);
  }
  ASSERT_GT(first_bytes, 0u);
  auto report = pool->ReportUsage(true);
  EXPECT_EQ(report.created_entries, 1u);
  EXPECT_EQ(report.created_real_bytes, first_bytes);

  // A set created and freed within one interval is still counted.
  size_t second_bytes = 0u;
  {
    auto set = pool->Acquire(OwnerTestDescriptor(50, 50), true);
    ASSERT_TRUE(set && set->GetDepthStencilTexture());
    second_bytes = set->GetDepthStencilTexture()->GetAllocatedByteSize();
  }
  ASSERT_GT(second_bytes, 0u);
  EXPECT_EQ(pool->TrimIdle().after.entries, 0u);
  report = pool->ReportUsage(true);
  EXPECT_EQ(report.created_entries, 1u);
  EXPECT_EQ(report.created_real_bytes, second_bytes);
  EXPECT_EQ(pool->ReportUsage(false).created_entries, 0u);
}

TEST(ContextVKTest, TransientsPoolTrimDropsOnlyIdleEntries) {
  TextureDescriptor first_desc;
  first_desc.size = ISize(64, 64);
  first_desc.format = PixelFormat::kR8G8B8A8UNormInt;
  TextureDescriptor second_desc = first_desc;
  second_desc.size = ISize(65, 64);

  TransientsPoolVK pool(std::weak_ptr<Context>(), PixelFormat::kD32FloatS8UInt,
                        /*supports_memoryless_textures=*/false,
                        TransientsPoolLimitsVK{
                            .max_entries = 4u,
                            .max_bytes = 1024u * 1024u,
                            .allow_environment_override = false,
                        });

  auto leased = pool.Acquire(first_desc, /*enable_msaa=*/false);
  ASSERT_TRUE(leased);
  {
    auto idle = pool.Acquire(second_desc, /*enable_msaa=*/false);
    ASSERT_TRUE(idle);
  }
  const auto before = pool.GetUsage();
  ASSERT_EQ(before.entries, 2u);

  const auto first_trim = pool.TrimIdle();
  EXPECT_EQ(first_trim.before, before);
  EXPECT_EQ(first_trim.after.entries, 1u);
  EXPECT_LT(first_trim.after.bytes, first_trim.before.bytes);

  leased.reset();
  const auto second_trim = pool.TrimIdle();
  EXPECT_EQ(second_trim.before.entries, 1u);
  EXPECT_EQ(second_trim.after, ResourceCacheUsage{});
}

TEST(ContextVKTest, DeletesCommandPoolsOnAllThreads) {
  std::weak_ptr<ContextVK> weak_context;
  std::weak_ptr<CommandPoolVK> weak_pool_main;

  std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();
  weak_pool_main = context->GetCommandPoolRecycler()->Get();
  weak_context = context;
  ASSERT_TRUE(weak_pool_main.lock());
  ASSERT_TRUE(weak_context.lock());

  // Start a second thread that obtains a command pool.
  fml::AutoResetWaitableEvent latch1, latch2;
  std::weak_ptr<CommandPoolVK> weak_pool_thread;
  std::thread thread([&]() {
    weak_pool_thread = context->GetCommandPoolRecycler()->Get();
    latch1.Signal();
    latch2.Wait();
  });

  // Delete the ContextVK on the main thread.
  latch1.Wait();
  context.reset();
  ASSERT_FALSE(weak_pool_main.lock());
  ASSERT_FALSE(weak_context.lock());

  // Stop the second thread and check that its command pool has been deleted.
  latch2.Signal();
  thread.join();
  ASSERT_FALSE(weak_pool_thread.lock());
}

TEST(ContextVKTest, ThreadLocalCleanupDeletesCommandPool) {
  std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();

  fml::AutoResetWaitableEvent latch1, latch2;
  std::weak_ptr<CommandPoolVK> weak_pool;
  std::thread thread([&]() {
    weak_pool = context->GetCommandPoolRecycler()->Get();
    context->DisposeThreadLocalCachedResources();
    latch1.Signal();
    latch2.Wait();
  });

  latch1.Wait();
  ASSERT_FALSE(weak_pool.lock());

  latch2.Signal();
  thread.join();
}

TEST(ContextVKTest, DeletePipelineAfterContext) {
  std::shared_ptr<Pipeline<PipelineDescriptor>> pipeline;
  std::shared_ptr<std::vector<std::string>> functions;
  {
    std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();
    PipelineDescriptor pipeline_desc;
    pipeline_desc.SetVertexDescriptor(std::make_shared<VertexDescriptor>());
    PipelineFuture<PipelineDescriptor> pipeline_future =
        context->GetPipelineLibrary()->GetPipeline(pipeline_desc);
    pipeline = pipeline_future.Get();
    ASSERT_TRUE(pipeline);
    functions = GetMockVulkanFunctions(context->GetDevice());
    ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                          "vkCreateGraphicsPipelines") != functions->end());
  }
  ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkDestroyDevice") != functions->end());
}

TEST(ContextVKTest, PipelineCensusTracksAsyncFrameOriginAndRetainedObjects) {
  auto context = MockVulkanContextBuilder().Build();
  ASSERT_TRUE(context);
  auto library = context->GetPipelineLibrary();
  auto& vk_library = PipelineLibraryVK::Cast(*library);
  auto ledger = vk_library.GetResourceLedger();
  PipelineDescriptor descriptor;
  descriptor.SetVertexDescriptor(std::make_shared<VertexDescriptor>());
  std::shared_ptr<Pipeline<PipelineDescriptor>> warm;
  {
    warm = library->GetPipeline(descriptor, /*async=*/false).Get();
  }
  ASSERT_TRUE(warm);
  auto report = vk_library.GetAvioRenderResourceReport(true);
  ASSERT_EQ(report.entries_count, 1u);
  EXPECT_EQ(report.entries[0].usage.entries, 1u);
  EXPECT_EQ(report.entries[0].usage.created_entries, 1u);
  EXPECT_EQ(report.first_use_compiles, 0u);
  descriptor.SetSampleCount(SampleCount::kCount4);
  std::shared_ptr<Pipeline<PipelineDescriptor>> frame;
  {
    PipelineFuture<PipelineDescriptor> pending;
    {
      const AvioRasterFrameScope scope;
      pending = library->GetPipeline(descriptor, /*async=*/true);
    }
    frame = pending.Get();
  }
  ASSERT_TRUE(frame);
  {
    const AvioRasterFrameScope scope;
    EXPECT_EQ(library->GetPipeline(descriptor, /*async=*/false).Get(), frame);
  }
  report = vk_library.GetAvioRenderResourceReport(true);
  EXPECT_EQ(report.entries[0].usage.entries, 2u);
  EXPECT_EQ(report.entries[0].usage.created_entries, 1u);
  EXPECT_EQ(report.first_use_compiles, 1u);
  context.reset();
  library.reset();
  EXPECT_EQ(ledger->Report(false).entries[0].usage.entries, 2u);
  warm.reset();
  frame.reset();
  EXPECT_EQ(ledger->Report(false).entries[0].usage.entries, 0u);
}

TEST(ContextVKTest, FailedComputeCreationDoesNotCountAsFirstUseCompile) {
  ScopedValidationDisable disable_validation;
  auto context = MockVulkanContextBuilder().Build();
  ASSERT_TRUE(context);
  auto library = context->GetPipelineLibrary();
  auto& vk_library = PipelineLibraryVK::Cast(*library);
  const auto before = vk_library.GetAvioRenderResourceReport(true);
  {
    const AvioRasterFrameScope scope;
    EXPECT_EQ(library->GetPipeline(ComputePipelineDescriptor{}, /*async=*/false)
                  .Get(),
              nullptr);
  }
  const auto after = vk_library.GetAvioRenderResourceReport(false);
  EXPECT_EQ(after.entries[0].usage.entries, before.entries[0].usage.entries);
  EXPECT_EQ(after.entries[0].usage.created_entries, 0u);
  EXPECT_EQ(after.first_use_compiles, 0u);
}

TEST(ContextVKTest, DeleteShaderFunctionAfterContext) {
  std::shared_ptr<const ShaderFunction> shader_function;
  std::shared_ptr<std::vector<std::string>> functions;
  {
    std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();
    PipelineDescriptor pipeline_desc;
    pipeline_desc.SetVertexDescriptor(std::make_shared<VertexDescriptor>());
    std::vector<uint8_t> data = {0x03, 0x02, 0x23, 0x07};
    context->GetShaderLibrary()->RegisterFunction(
        "foobar_fragment_main", ShaderStage::kFragment,
        std::make_shared<fml::DataMapping>(data), [](bool) {});
    shader_function = context->GetShaderLibrary()->GetFunction(
        "foobar_fragment_main", ShaderStage::kFragment);
    ASSERT_TRUE(shader_function);
    functions = GetMockVulkanFunctions(context->GetDevice());
    ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                          "vkCreateShaderModule") != functions->end());
  }
  ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkDestroyDevice") != functions->end());
}

TEST(ContextVKTest, DeletePipelineLibraryAfterContext) {
  std::shared_ptr<PipelineLibrary> pipeline_library;
  std::shared_ptr<std::vector<std::string>> functions;
  {
    std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();
    PipelineDescriptor pipeline_desc;
    pipeline_desc.SetVertexDescriptor(std::make_shared<VertexDescriptor>());
    pipeline_library = context->GetPipelineLibrary();
    functions = GetMockVulkanFunctions(context->GetDevice());
    ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                          "vkCreatePipelineCache") != functions->end());
  }
  ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkDestroyDevice") != functions->end());
}

TEST(ContextVKTest, CanCreateContextInAbsenceOfValidationLayers) {
  // The mocked methods don't report the presence of a validation layer but we
  // explicitly ask for validation. Context creation should continue anyway.
  auto context = MockVulkanContextBuilder()
                     .SetSettingsCallback([](auto& settings) {
                       settings.enable_validation = true;
                     })
                     .Build();
  ASSERT_NE(context, nullptr);
  const CapabilitiesVK* capabilites_vk =
      reinterpret_cast<const CapabilitiesVK*>(context->GetCapabilities().get());
  ASSERT_FALSE(capabilites_vk->AreValidationsEnabled());
}

TEST(ContextVKTest, CanCreateContextWithValidationLayers) {
  auto context =
      MockVulkanContextBuilder()
          .SetSettingsCallback(
              [](auto& settings) { settings.enable_validation = true; })
          .SetInstanceExtensions(
              {"VK_KHR_surface", "VK_MVK_macos_surface", "VK_EXT_debug_utils"})
          .SetInstanceLayers({"VK_LAYER_KHRONOS_validation"})
          .Build();
  ASSERT_NE(context, nullptr);
  const CapabilitiesVK* capabilites_vk =
      reinterpret_cast<const CapabilitiesVK*>(context->GetCapabilities().get());
  ASSERT_TRUE(capabilites_vk->AreValidationsEnabled());
}

// In Impeller's 2D renderer, we no longer use stencil-only formats. They're
// less widely supported than combined depth-stencil formats, so make sure we
// don't fail initialization if we can't find a suitable stencil format.
TEST(CapabilitiesVKTest, ContextInitializesWithNoStencilFormat) {
  const std::shared_ptr<ContextVK> context =
      MockVulkanContextBuilder()
          .SetPhysicalDeviceFormatPropertiesCallback(
              [](VkPhysicalDevice physicalDevice, VkFormat format,
                 VkFormatProperties* pFormatProperties) {
                if (format == VK_FORMAT_R8G8B8A8_UNORM) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eColorAttachment);
                } else if (format == VK_FORMAT_D32_SFLOAT_S8_UINT) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eDepthStencilAttachment);
                }
                // Ignore just the stencil format.
              })
          .Build();
  ASSERT_NE(context, nullptr);
  const CapabilitiesVK* capabilites_vk =
      reinterpret_cast<const CapabilitiesVK*>(context->GetCapabilities().get());
  ASSERT_EQ(capabilites_vk->GetDefaultDepthStencilFormat(),
            PixelFormat::kD32FloatS8UInt);
  ASSERT_EQ(capabilites_vk->GetDefaultStencilFormat(),
            PixelFormat::kD32FloatS8UInt);
}

// Impeller's 2D renderer relies on hardware support for a combined
// depth-stencil format (widely supported). So fail initialization if a suitable
// one couldn't be found. That way we have an opportunity to fallback to
// OpenGLES.
TEST(CapabilitiesVKTest,
     ContextFailsInitializationForNoCombinedDepthStencilFormat) {
  ScopedValidationDisable disable_validation;
  const std::shared_ptr<ContextVK> context =
      MockVulkanContextBuilder()
          .SetPhysicalDeviceFormatPropertiesCallback(
              [](VkPhysicalDevice physicalDevice, VkFormat format,
                 VkFormatProperties* pFormatProperties) {
                if (format == VK_FORMAT_R8G8B8A8_UNORM) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eColorAttachment);
                }
                // Ignore combined depth-stencil formats.
              })
          .Build();
  ASSERT_EQ(context, nullptr);
}

TEST(ContextVKTest, WarmUpFunctionCreatesRenderPass) {
  const std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();

  context->SetOffscreenFormat(PixelFormat::kR8G8B8A8UNormInt);
  context->InitializeCommonlyUsedShadersIfNeeded();

  auto functions = GetMockVulkanFunctions(context->GetDevice());
  ASSERT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkCreateRenderPass") != functions->end());
}

TEST(ContextVKTest, FatalMissingValidations) {
  EXPECT_DEATH(const std::shared_ptr<ContextVK> context =
                   MockVulkanContextBuilder()
                       .SetSettingsCallback([](ContextVK::Settings& settings) {
                         settings.enable_validation = true;
                         settings.fatal_missing_validations = true;
                       })
                       .Build(),
               "");
}

TEST(ContextVKTest, HasDefaultColorFormat) {
  std::shared_ptr<ContextVK> context = MockVulkanContextBuilder().Build();

  const CapabilitiesVK* capabilites_vk =
      reinterpret_cast<const CapabilitiesVK*>(context->GetCapabilities().get());
  ASSERT_NE(capabilites_vk->GetDefaultColorFormat(), PixelFormat::kUnknown);
}

TEST(ContextVKTest, EmbedderOverridesRequiresTimelineDeviceExtension) {
  ContextVK::EmbedderData data;
  auto other_context = MockVulkanContextBuilder().Build();

  data.instance = other_context->GetInstance();
  data.device = other_context->GetDevice();
  data.physical_device = other_context->GetPhysicalDevice();
  data.queue = VkQueue{};
  data.queue_family_index = 0;
  data.instance_extensions = {"VK_KHR_surface",
                              "VK_KHR_portability_enumeration"};
  data.device_extensions = {"VK_KHR_swapchain"};

  ScopedValidationDisable scoped;
  auto context = MockVulkanContextBuilder().SetEmbedderData(data).Build();

  EXPECT_EQ(context, nullptr);
}

TEST(ContextVKTest, EmbedderOverrides) {
  ContextVK::EmbedderData data;
  auto other_context = MockVulkanContextBuilder().Build();

  data.instance = other_context->GetInstance();
  data.device = other_context->GetDevice();
  data.physical_device = other_context->GetPhysicalDevice();
  data.queue = VkQueue{};
  data.queue_family_index = 0;
  data.instance_extensions = {"VK_KHR_surface",
                              "VK_KHR_portability_enumeration"};
  data.device_extensions = {"VK_KHR_swapchain",
                            VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME};

  auto context = MockVulkanContextBuilder().SetEmbedderData(data).Build();

  EXPECT_TRUE(context->IsValid());
  EXPECT_EQ(context->GetInstance(), other_context->GetInstance());
  EXPECT_EQ(context->GetDevice(), other_context->GetDevice());
  EXPECT_EQ(context->GetPhysicalDevice(), other_context->GetPhysicalDevice());
  EXPECT_EQ(context->GetGraphicsQueue()->GetIndex().index, 0u);
  EXPECT_EQ(context->GetGraphicsQueue()->GetIndex().family, 0u);
}

TEST(CapabilitiesVKTest, CoverageQueriesExactSampledR8AndStencilResources) {
  std::vector<VkPhysicalDeviceImageFormatInfo2> requests;
  auto context = MockVulkanContextBuilder()
                     .SetImageFormatPropertiesCallback(
                         [&](VkPhysicalDevice,
                             const VkPhysicalDeviceImageFormatInfo2* info,
                             VkImageFormatProperties2* properties) {
                           requests.push_back(*info);
                           properties->imageFormatProperties.sampleCounts =
                               VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
                           return VK_SUCCESS;
                         })
                     .Build();
  ASSERT_TRUE(context);
  const auto& capabilities = CapabilitiesVK::Cast(*context->GetCapabilities());
  EXPECT_TRUE(capabilities.SupportsAvioCoverageResources());
  EXPECT_TRUE(
      std::any_of(requests.begin(), requests.end(), [](const auto& info) {
        return info.format == VK_FORMAT_R8_UNORM &&
               info.type == VK_IMAGE_TYPE_2D &&
               info.tiling == VK_IMAGE_TILING_OPTIMAL &&
               info.usage == (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT) &&
               info.flags == 0;
      }));
  EXPECT_TRUE(
      std::any_of(requests.begin(), requests.end(), [](const auto& info) {
        return info.format == VK_FORMAT_S8_UINT &&
               info.usage == VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      }));
}

TEST(CapabilitiesVKTest, CoverageRejectsNonStandardSampleLocations) {
  auto context =
      MockVulkanContextBuilder()
          .SetPhysicalPropertiesCallback(
              [](VkPhysicalDevice, VkPhysicalDeviceProperties* props) {
                props->limits.standardSampleLocations = VK_FALSE;
              })
          .Build();
  ASSERT_TRUE(context);
  EXPECT_FALSE(CapabilitiesVK::Cast(*context->GetCapabilities())
                   .SupportsAvioCoverageResources());
}

TEST(CapabilitiesVKTest, CoverageRejectsUnsupportedSampledR8FourSamples) {
  auto context =
      MockVulkanContextBuilder()
          .SetImageFormatPropertiesCallback(
              [](VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2* info,
                 VkImageFormatProperties2* properties) {
                properties->imageFormatProperties.sampleCounts =
                    info->format == VK_FORMAT_R8_UNORM ? VK_SAMPLE_COUNT_1_BIT
                                                       : VK_SAMPLE_COUNT_4_BIT;
                return VK_SUCCESS;
              })
          .Build();
  ASSERT_TRUE(context);
  EXPECT_FALSE(CapabilitiesVK::Cast(*context->GetCapabilities())
                   .SupportsAvioCoverageResources());
}

TEST(CapabilitiesVKTest, CoverageRejectsUnsupportedStencilFormatUsage) {
  auto context =
      MockVulkanContextBuilder()
          .SetImageFormatPropertiesCallback(
              [](VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2* info,
                 VkImageFormatProperties2* properties) {
                if (info->format == VK_FORMAT_S8_UINT) {
                  return VK_ERROR_FORMAT_NOT_SUPPORTED;
                }
                properties->imageFormatProperties.sampleCounts =
                    VK_SAMPLE_COUNT_4_BIT;
                return VK_SUCCESS;
              })
          .Build();
  ASSERT_TRUE(context);
  EXPECT_FALSE(CapabilitiesVK::Cast(*context->GetCapabilities())
                   .SupportsAvioCoverageResources());
}

TEST(ContextVKTest, BatchSubmitCommandBuffersOnArm) {
  std::shared_ptr<ContextVK> context =
      MockVulkanContextBuilder()
          .SetPhysicalPropertiesCallback(
              [](VkPhysicalDevice device, VkPhysicalDeviceProperties* prop) {
                prop->vendorID = 0x13B5;  // ARM
                prop->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
              })
          .Build();

  EXPECT_TRUE(context->EnqueueCommandBuffer(context->CreateCommandBuffer()));
  EXPECT_TRUE(context->EnqueueCommandBuffer(context->CreateCommandBuffer()));

  // If command buffers are batch submitted, we should have created them but not
  // submitted them after enqueueing.
  auto functions = GetMockVulkanFunctions(context->GetDevice());
  EXPECT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkAllocateCommandBuffers") != functions->end());
  EXPECT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkCreateFence") == functions->end());

  context->FlushCommandBuffers();

  // After flushing, timeline completion still must not allocate per-submit
  // VkFence objects.
  functions = GetMockVulkanFunctions(context->GetDevice());
  EXPECT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkCreateFence") == functions->end());

  auto submit_batch_counts = GetMockVulkanQueueSubmitBatchCounts();
  ASSERT_FALSE(submit_batch_counts.empty());
  EXPECT_EQ(submit_batch_counts.back(), 2u);

  auto submit_wait_counts = GetMockVulkanQueueSubmitWaitCounts();
  ASSERT_FALSE(submit_wait_counts.empty());
  const auto& last_wait_counts = submit_wait_counts.back();
  ASSERT_EQ(last_wait_counts.size(), 2u);
  EXPECT_EQ(last_wait_counts[0], 0u);
  EXPECT_EQ(last_wait_counts[1], 1u);

  auto submit_signal_counts = GetMockVulkanQueueSubmitSignalCounts();
  ASSERT_FALSE(submit_signal_counts.empty());
  const auto& last_signal_counts = submit_signal_counts.back();
  ASSERT_EQ(last_signal_counts.size(), 2u);
  EXPECT_EQ(last_signal_counts[0], 1u);
  EXPECT_EQ(last_signal_counts[1], 1u);

  auto submit_signal_values = GetMockVulkanQueueSubmitSignalValues();
  ASSERT_FALSE(submit_signal_values.empty());
  const auto& last_signal_values = submit_signal_values.back();
  ASSERT_EQ(last_signal_values.size(), 2u);
  EXPECT_TRUE(last_signal_values[0].empty());
  ASSERT_EQ(last_signal_values[1].size(), 1u);
  EXPECT_GT(last_signal_values[1][0], 0u);
}

TEST(ContextVKTest, BatchSubmitCommandBuffersOnNonArm) {
  std::shared_ptr<ContextVK> context =
      MockVulkanContextBuilder()
          .SetPhysicalPropertiesCallback(
              [](VkPhysicalDevice device, VkPhysicalDeviceProperties* prop) {
                prop->vendorID = 0x8686;  // Made up ID
                prop->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
              })
          .Build();

  EXPECT_TRUE(context->EnqueueCommandBuffer(context->CreateCommandBuffer()));
  EXPECT_TRUE(context->EnqueueCommandBuffer(context->CreateCommandBuffer()));

  // If command buffers are not batched, enqueue submits immediately without a
  // per-submit VkFence.
  auto functions = GetMockVulkanFunctions(context->GetDevice());
  EXPECT_TRUE(std::find(functions->begin(), functions->end(),
                        "vkAllocateCommandBuffers") != functions->end());
  EXPECT_FALSE(std::find(functions->begin(), functions->end(),
                         "vkCreateFence") != functions->end());
}

TEST(ContextVKTest, AHBSwapchainCapabilitiesCanBeMissing) {
  {
    std::shared_ptr<ContextVK> context =
        MockVulkanContextBuilder()
            .SetSettingsCallback([](ContextVK::Settings& settings) {
              settings.enable_surface_control = true;
            })
            .Build();

    EXPECT_FALSE(context->GetShouldEnableSurfaceControlSwapchain());
  }

  ContextVK::EmbedderData data;
  auto other_context = MockVulkanContextBuilder().Build();

  data.instance = other_context->GetInstance();
  data.device = other_context->GetDevice();
  data.physical_device = other_context->GetPhysicalDevice();
  data.queue = VkQueue{};
  data.queue_family_index = 0;
  data.instance_extensions = {"VK_KHR_surface", "VK_KHR_android_surface"};
  data.device_extensions = {"VK_KHR_swapchain",
                            VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
                            VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME};

  auto context = MockVulkanContextBuilder()
                     .SetSettingsCallback([](ContextVK::Settings& settings) {
                       settings.enable_surface_control = true;
                     })
                     .SetEmbedderData(data)
                     .Build();

  EXPECT_TRUE(context->GetShouldEnableSurfaceControlSwapchain());

}  // namespace impeller

TEST(ContextVKTest, HashIsUniqueAcrossThreads) {
  uint64_t hash1, hash2;
  std::thread thread1([&]() {
    auto context = MockVulkanContextBuilder().Build();
    hash1 = context->GetHash();
  });
  std::thread thread2([&]() {
    auto context = MockVulkanContextBuilder().Build();
    hash2 = context->GetHash();
  });
  thread1.join();
  thread2.join();

  EXPECT_NE(hash1, hash2);
}

TEST(ContextVKTest, PreferredOffscreenFormatAppliesBGRA8WhenSupported) {
  auto supported_context =
      MockVulkanContextBuilder()
          .SetSettingsCallback([](ContextVK::Settings& settings) {
            settings.preferred_offscreen_format =
                PixelFormat::kB8G8R8A8UNormInt;
          })
          .SetPhysicalDeviceFormatPropertiesCallback(
              [](VkPhysicalDevice, VkFormat format,
                 VkFormatProperties* pFormatProperties) {
                if (format == VK_FORMAT_R8G8B8A8_UNORM ||
                    format == VK_FORMAT_B8G8R8A8_UNORM) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eColorAttachment |
                          vk::FormatFeatureFlagBits::eSampledImage |
                          vk::FormatFeatureFlagBits::eTransferSrc |
                          vk::FormatFeatureFlagBits::eTransferDst);
                } else if (format == VK_FORMAT_D24_UNORM_S8_UINT ||
                           format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                           format == VK_FORMAT_S8_UINT) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eDepthStencilAttachment);
                }
              })
          .Build();
  ASSERT_TRUE(supported_context);
  EXPECT_EQ(supported_context->GetCapabilities()->GetDefaultColorFormat(),
            PixelFormat::kB8G8R8A8UNormInt);

  auto fallback_context =
      MockVulkanContextBuilder()
          .SetSettingsCallback([](ContextVK::Settings& settings) {
            settings.preferred_offscreen_format =
                PixelFormat::kB8G8R8A8UNormInt;
          })
          .SetPhysicalDeviceFormatPropertiesCallback(
              [](VkPhysicalDevice, VkFormat format,
                 VkFormatProperties* pFormatProperties) {
                if (format == VK_FORMAT_R8G8B8A8_UNORM) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eColorAttachment);
                } else if (format == VK_FORMAT_D24_UNORM_S8_UINT ||
                           format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                           format == VK_FORMAT_S8_UINT) {
                  pFormatProperties->optimalTilingFeatures =
                      static_cast<VkFormatFeatureFlags>(
                          vk::FormatFeatureFlagBits::eDepthStencilAttachment);
                }
              })
          .Build();
  ASSERT_TRUE(fallback_context);
  EXPECT_EQ(fallback_context->GetCapabilities()->GetDefaultColorFormat(),
            PixelFormat::kR8G8B8A8UNormInt);
}

}  // namespace testing
}  // namespace impeller
