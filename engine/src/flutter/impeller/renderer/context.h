// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FLUTTER_IMPELLER_RENDERER_CONTEXT_H_
#define FLUTTER_IMPELLER_RENDERER_CONTEXT_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>

#include "fml/closure.h"
#include "impeller/base/flags.h"
#include "impeller/base/thread_safety.h"
#include "impeller/core/allocator.h"
#include "impeller/core/antialiasing_policy.h"
#include "impeller/core/formats.h"
#include "impeller/core/gpu_submission_tracker.h"
#include "impeller/renderer/capabilities.h"
#include "impeller/renderer/command_queue.h"
#include "impeller/renderer/render_resource_report.h"
#include "impeller/renderer/sampler_library.h"

namespace flutter::testing {
class DlSurfaceInstanceImpeller;
}

namespace impeller {

class ShaderLibrary;
class CommandBuffer;
class PipelineLibrary;
class AvioCoverageRegion;

/// Accounted resources held by a context-owned idle cache.
struct ResourceCacheUsage {
  size_t entries = 0u;
  size_t bytes = 0u;

  constexpr bool operator==(const ResourceCacheUsage&) const = default;
};

/// Exact before/after accounting for an idle-only cache trim.
struct ResourceCacheTrimResult {
  ResourceCacheUsage before;
  ResourceCacheUsage after;

  constexpr bool operator==(const ResourceCacheTrimResult&) const = default;
};

/// A wrapper for provided a deferred initialization of impeller to various
/// engine subsystems.
class ImpellerContextFuture {
 public:
  explicit ImpellerContextFuture(
      std::future<std::shared_ptr<impeller::Context>> context);

  std::shared_ptr<impeller::Context> GetContext();

 private:
  std::mutex mutex_;
  std::future<std::shared_ptr<impeller::Context>> future_;
  std::shared_ptr<impeller::Context> context_;
  bool did_wait_ = false;
};

//------------------------------------------------------------------------------
/// @brief      To do anything rendering related with Impeller, you need a
///             context.
///
///             Contexts are expensive to construct and typically you only need
///             one in the process. The context represents a connection to a
///             graphics or compute accelerator on the device.
///
///             If there are multiple context in a process, it would typically
///             be for separation of concerns (say, use with multiple engines in
///             Flutter), talking to multiple accelerators, or talking to the
///             same accelerator using different client APIs (Metal, Vulkan,
///             OpenGL ES, etc..).
///
///             Contexts are thread-safe. They may be created, used, and
///             collected (though not from a thread used by an internal pool) on
///             any thread. They may also be accessed simultaneously from
///             multiple threads.
///
///             Contexts are abstract and a concrete instance must be created
///             using one of the subclasses of `Context` in
///             `//impeller/renderer/backend`.
class Context {
 public:
  enum class BackendType {
    kMetal,
    kOpenGLES,
    kVulkan,
  };

  /// The maximum number of tasks that should ever be stored for
  /// `StoreTaskForGPU`.
  ///
  /// This number was arbitrarily chosen. The idea is that this is a somewhat
  /// rare situation where tasks happen to get executed in that tiny amount of
  /// time while an app is being backgrounded but still executing.
  static constexpr int32_t kMaxTasksAwaitingGPU = 1024;

  //----------------------------------------------------------------------------
  /// @brief      Destroys an Impeller context.
  ///
  virtual ~Context();

  //----------------------------------------------------------------------------
  /// @brief      Get the graphics backend of an Impeller context.
  ///
  ///             This is useful for cases where a renderer needs to track and
  ///             lookup backend-specific resources, like shaders or uniform
  ///             layout information.
  ///
  ///             It's not recommended to use this as a substitute for
  ///             per-backend capability checking. Instead, check for specific
  ///             capabilities via `GetCapabilities()`.
  ///
  /// @return     The graphics backend of the `Context`.
  ///
  virtual BackendType GetBackendType() const = 0;

  // TODO(129920): Refactor and move to capabilities.
  virtual std::string DescribeGpuModel() const = 0;

  //----------------------------------------------------------------------------
  /// @brief      Determines if a context is valid. If the caller ever receives
  ///             an invalid context, they must discard it and construct a new
  ///             context. There is no recovery mechanism to repair a bad
  ///             context.
  ///
  ///             It is convention in Impeller to never return an invalid
  ///             context from a call that returns an pointer to a context. The
  ///             call implementation performs validity checks itself and return
  ///             a null context instead of a pointer to an invalid context.
  ///
  ///             How a context goes invalid is backend specific. It could
  ///             happen due to device loss, or any other unrecoverable error.
  ///
  /// @return     If the context is valid.
  ///
  virtual bool IsValid() const = 0;

  // Immutable context policy; embedders without negotiation retain MSAA4.
  virtual const AvioAntialiasingConfig& GetAvioAntialiasingConfig() const {
    static constexpr AvioAntialiasingConfig legacy;
    return legacy;
  }

  // Report only. Unsupported backends return unavailable, never false zeros.
  virtual AvioRenderResourceReport GetAvioRenderResourceReport(
      bool start_new_interval) const {
    return {};
  }

  //----------------------------------------------------------------------------
  /// @brief      Get the capabilities of Impeller context. All optionally
  ///             supported feature of the platform, client-rendering API, and
  ///             device can be queried using the `Capabilities`.
  ///
  /// @return     The capabilities. Can never be `nullptr` for a valid context.
  ///
  virtual const std::shared_ptr<const Capabilities>& GetCapabilities()
      const = 0;

  // TODO(129920): Refactor and move to capabilities.
  virtual bool UpdateOffscreenLayerPixelFormat(PixelFormat format);

  //----------------------------------------------------------------------------
  /// @brief      Returns the allocator used to create textures and buffers on
  ///             the device.
  ///
  /// @return     The resource allocator. Can never be `nullptr` for a valid
  ///             context.
  ///
  virtual std::shared_ptr<Allocator> GetResourceAllocator() const = 0;

  //----------------------------------------------------------------------------
  /// @brief      Returns the library of shaders used to specify the
  ///             programmable stages of a pipeline.
  ///
  /// @return     The shader library. Can never be `nullptr` for a valid
  ///             context.
  ///
  virtual std::shared_ptr<ShaderLibrary> GetShaderLibrary() const = 0;

  //----------------------------------------------------------------------------
  /// @brief      Returns the library of combined image samplers used in
  ///             shaders.
  ///
  /// @return     The sampler library. Can never be `nullptr` for a valid
  ///             context.
  ///
  virtual std::shared_ptr<SamplerLibrary> GetSamplerLibrary() const = 0;

  //----------------------------------------------------------------------------
  /// @brief      Returns the library of pipelines used by render or compute
  ///             commands.
  ///
  /// @return     The pipeline library. Can never be `nullptr` for a valid
  ///             context.
  ///
  virtual std::shared_ptr<PipelineLibrary> GetPipelineLibrary() const = 0;

  //----------------------------------------------------------------------------
  /// @brief      Create a new command buffer. Command buffers can be used to
  ///             encode graphics, blit, or compute commands to be submitted to
  ///             the device.
  ///
  ///             A command buffer can only be used on a single thread.
  ///             Multi-threaded render, blit, or compute passes must create a
  ///             new command buffer on each thread.
  ///
  /// @return     A new command buffer.
  ///
  virtual std::shared_ptr<CommandBuffer> CreateCommandBuffer() const = 0;

  /// @brief Return the graphics queue for submitting command buffers.
  virtual std::shared_ptr<CommandQueue> GetCommandQueue() const = 0;

  // Release registered external-target attachment metadata while the rendering
  // context is current, before its raster thread stops. This issues no wait.
  virtual bool RetireExternalRenderTargets() { return true; }

  //----------------------------------------------------------------------------
  /// @brief      Force all pending asynchronous work to finish. This is
  ///             achieved by deleting all owned concurrent message loops.
  ///
  virtual void Shutdown() = 0;

  // Cold teardown proof, queried only after Shutdown. Backends without borrowed
  // native-device quarantine preserve their existing shutdown contract.
  virtual bool IsSafeToDestroyNativeResources() const { return true; }

  /// Stores a task on the `ContextMTL` that is awaiting access for the GPU.
  ///
  /// The task will be executed in the event that the GPU access has changed to
  /// being available or that the task has been canceled. The task should
  /// operate with the `SyncSwitch` to make sure the GPU is accessible.
  ///
  /// If the queue of pending tasks is cleared without GPU access, then the
  /// failure callback will be invoked and the primary task function will not
  ///
  /// Threadsafe.
  ///
  /// `task` will be executed on the platform thread.
  virtual void StoreTaskForGPU(const fml::closure& task,
                               const fml::closure& failure) {
    FML_CHECK(false && "not supported in this context");
  }

  /// Run backend specific additional setup and create common shader variants.
  ///
  /// This bootstrap is intended to improve the performance of several
  /// first frame benchmarks that are tracked in the flutter device lab.
  /// The workload includes initializing commonly used but not default
  /// shader variants, as well as forcing driver initialization.
  virtual void InitializeCommonlyUsedShadersIfNeeded() const {}

  /// Dispose resources that are cached on behalf of the current thread.
  ///
  /// Some backends such as Vulkan may cache resources that can be reused while
  /// executing a rendering operation.  This API can be called after the
  /// operation completes in order to clear the cache.
  virtual void DisposeThreadLocalCachedResources() {}

  /// Drop context-scoped cached resources which are provably idle. Resources
  /// leased by a render target or referenced by submitted GPU work remain
  /// owned by the cache. Backends without such a cache return zero usage.
  virtual ResourceCacheTrimResult TrimIdleResourceCaches() { return {}; }

  /// The render-target owner `owner` (an embedder view id) no longer exists.
  /// Context-scoped attachment caches drop its claim and free, once idle, the
  /// entries that no existing owner holds. Called on the raster thread when
  /// the view is collected. Backends without such a cache do nothing.
  virtual void ReleaseTransientOwner(int64_t owner) {}

  /// Free idle context-scoped attachment entries that no existing owner holds.
  /// Called on the raster thread once per raster frame, after every view has
  /// rendered. Backends without such a cache do nothing.
  virtual void ReleaseOrphanedTransients() {}

  /// Notify the backend that a raster frame has finished. Embedders that do
  /// not use a KHR swapchain rely on this boundary to drive periodic pipeline
  /// cache persistence.
  virtual void NotifyRasterFrameEnd() {}

  /// @brief Enqueue command_buffer for submission by the end of the frame.
  ///
  /// Certain backends may immediately flush the command buffer if batch
  /// submission is not supported. This functionality is not thread safe
  /// and should only be used via the ContentContext for rendering a
  /// 2D workload.
  ///
  /// Returns true if submission has succeeded. If the buffer is enqueued
  /// then no error may be returned until FlushCommandBuffers is called.
  [[nodiscard]] virtual bool EnqueueCommandBuffer(
      std::shared_ptr<CommandBuffer> command_buffer);

  /// @brief Flush all pending command buffers.
  ///
  /// Returns whether or not submission was successful. This functionality
  /// is not threadsafe and should only be used via the ContentContext for
  /// rendering a 2D workload.
  [[nodiscard]] virtual bool FlushCommandBuffers();

  virtual bool AddTrackingFence(const std::shared_ptr<Texture>& texture) const;

  virtual std::shared_ptr<const IdleWaiter> GetIdleWaiter() const;

  //----------------------------------------------------------------------------
  /// @brief Returns the tracker recording GPU completion of command buffer
  ///        submissions, or nullptr if the backend does not provide one.
  ///
  /// Used by per-frame transient allocators to avoid reusing memory the GPU
  /// is still reading.
  virtual std::shared_ptr<const GpuSubmissionTracker> GetSubmissionTracker()
      const;

  //----------------------------------------------------------------------------
  /// Resets any thread local state that may interfere with embedders.
  ///
  /// Today, only the OpenGL backend can trample on thread local state that the
  /// embedder can access. This call puts the GL state in a sane "clean" state.
  ///
  /// Impeller itself is resilient to a dirty thread local state table.
  ///
  virtual void ResetThreadLocalState() const;

  /// @brief Retrieve the runtime stage for this context type.
  ///
  /// This is used by the engine shell and other subsystems for loading the
  /// correct shader types.
  virtual RuntimeStageBackend GetRuntimeStageBackend() const = 0;

  /// @brief Submit the command buffer that renders to the onscreen surface.
  virtual bool SubmitOnscreen(std::shared_ptr<CommandBuffer> cmd_buffer);

  const Flags& GetFlags() const { return flags_; }

  // Initialization is serialized once per context. Readers only take a
  // bounded bookkeeping lock; texture creation never runs on a frame turn.
  std::shared_ptr<AvioCoverageRegion> GetAvioCoverageRegion() const;
  // Fixed CPU counters. Areas are integer device bounding-box pixels, never
  // allocation bytes or inferred shaded-sample counts.
  void RecordAvioCoverageDraw(AvioCoverageReason reason,
                              uint64_t bounding_box_pixels);
  void RecordAvioCoverageClassification(AvioCoverageReason reason,
                                        uint64_t draw_count,
                                        uint64_t bounding_box_pixels);
  void RecordAvioCoverageLayerDemand(uint64_t nominal_bytes,
                                     uint64_t scope_count);
  AvioRenderResourceReport GetAvioCoverageUsageReport(
      bool start_new_interval) const;
  std::shared_ptr<AvioCoverageRegion> InitializeAvioCoverageRegion(
      const std::function<std::shared_ptr<AvioCoverageRegion>()>& create,
      std::function<AvioRenderResourceReport(const AvioCoverageRegion&, bool)>
          descriptor_report = {});
  // The immutable cold provider exposes a region's fixed descriptor inventory
  // without making the backend renderer depend on entity implementation types.
  AvioRenderResourceReport GetAvioCoverageRegionResourceReport(
      bool start_new_interval) const;

 protected:
  explicit Context(const Flags& flags);

  Flags flags_;
  std::vector<std::function<void()>> per_frame_task_;

 private:
  mutable std::mutex avio_coverage_region_mutex_;
  mutable std::mutex avio_coverage_usage_mutex_;
  mutable AvioRenderResourceReport avio_coverage_usage_;
  mutable uint64_t avio_nominal_layer_demand_ = 0;
  mutable uint64_t avio_classified_scope_count_ = 0;
  std::shared_ptr<AvioCoverageRegion> avio_coverage_region_;
  std::function<AvioRenderResourceReport(const AvioCoverageRegion&, bool)>
      avio_region_descriptor_report_;
  Context(const Context&) = delete;

  Context& operator=(const Context&) = delete;

  /// @brief    Wait until all previously submitted command buffers are
  ///           processed and displayed by the GPU.
  ///
  /// WARNING:  This method call is unnecessary for nearly all use cases
  ///           since asynchronous workloads are the expected norm and calling
  ///           this method can negatively affect application performance.
  ///           Its only use is for cases like benchmarking where proper
  ///           performance metrics can only be collected by including
  ///           all background processing of the GPU.
  ///
  /// Outstanding unflushed command buffers are not committed, submitted,
  /// or enqueued by this method and such buffers should have already been
  /// flushed before this method is called. The method will only wait for
  /// work to be done that has already been submitted to the GPU.
  ///
  /// @return   True if the queue was successfully processed, otherwise
  ///           false if there was an error or if the backend does not
  ///           support synchronous reporting of completion. Implementations
  ///           intended entirely for testing might simply return false,
  ///           but they would not be used for benchmarking or other
  ///           situations where we might measure GPU performance.
  virtual bool FinishQueue() = 0;

  friend class flutter::testing::DlSurfaceInstanceImpeller;
};

}  // namespace impeller

#endif  // FLUTTER_IMPELLER_RENDERER_CONTEXT_H_
