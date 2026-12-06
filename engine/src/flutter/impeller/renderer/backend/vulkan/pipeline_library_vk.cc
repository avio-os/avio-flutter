// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "impeller/renderer/backend/vulkan/pipeline_library_vk.h"

#include <cstdint>

#include "flutter/fml/container.h"
#include "flutter/fml/trace_event.h"
#include "impeller/base/promise.h"
#include "impeller/base/validation.h"
#include "impeller/renderer/backend/vulkan/context_vk.h"
#include "impeller/renderer/backend/vulkan/formats_vk.h"
#include "impeller/renderer/backend/vulkan/pipeline_vk.h"
#include "impeller/renderer/backend/vulkan/shader_function_vk.h"
#include "impeller/renderer/render_resource_scope.h"

namespace impeller {

PipelineLibraryVK::PipelineLibraryVK(
    const std::shared_ptr<DeviceHolderVK>& device_holder,
    std::shared_ptr<const Capabilities> caps,
    fml::UniqueFD cache_directory,
    PipelineCacheAccessVK cache_access,
    size_t pipeline_cache_max_data_bytes,
    std::shared_ptr<fml::ConcurrentTaskRunner> worker_task_runner)
    : device_holder_(device_holder),
      pso_cache_(
          std::make_shared<PipelineCacheVK>(std::move(caps),
                                            device_holder,
                                            std::move(cache_directory),
                                            cache_access,
                                            pipeline_cache_max_data_bytes)),
      worker_task_runner_(std::move(worker_task_runner)),
      compile_queue_(PipelineCompileQueueVulkan::Create(worker_task_runner_)) {
  FML_DCHECK(worker_task_runner_);
  if (!pso_cache_->IsValid() || !worker_task_runner_) {
    return;
  }

  is_valid_ = true;
}

PipelineLibraryVK::~PipelineLibraryVK() = default;

// |PipelineLibrary|
bool PipelineLibraryVK::IsValid() const {
  return is_valid_;
}

std::unique_ptr<ComputePipelineVK> PipelineLibraryVK::CreateComputePipeline(
    const ComputePipelineDescriptor& desc,
    PipelineKey pipeline_key,
    AvioPipelineCreationOrigin origin) {
  TRACE_EVENT0("flutter", __FUNCTION__);
  vk::ComputePipelineCreateInfo pipeline_info;

  //----------------------------------------------------------------------------
  /// Shader Stage
  ///
  const auto entrypoint = desc.GetStageEntrypoint();
  if (!entrypoint) {
    VALIDATION_LOG << "Compute shader is missing an entrypoint.";
    return nullptr;
  }

  std::shared_ptr<DeviceHolderVK> strong_device = device_holder_.lock();
  if (!strong_device) {
    return nullptr;
  }
  auto device_properties = strong_device->GetPhysicalDevice().getProperties();
  auto max_wg_size = device_properties.limits.maxComputeWorkGroupSize;

  // Specialization constant 0 carries the workgroup size. Set it to the device
  // maximum. This only affects shaders that declare their size with
  // `local_size_x_id = 0`. A shader with a literal `local_size` has no such
  // constant, so Vulkan ignores this and uses the size baked into the module.
  vk::SpecializationMapEntry specialization_map_entry[1];

  uint32_t workgroup_size_x = max_wg_size[0];
  specialization_map_entry[0].constantID = 0;
  specialization_map_entry[0].offset = 0;
  specialization_map_entry[0].size = sizeof(uint32_t);

  vk::SpecializationInfo specialization_info;
  specialization_info.mapEntryCount = 1;
  specialization_info.pMapEntries = &specialization_map_entry[0];
  specialization_info.dataSize = sizeof(uint32_t);
  specialization_info.pData = &workgroup_size_x;

  vk::PipelineShaderStageCreateInfo info;
  info.setStage(vk::ShaderStageFlagBits::eCompute);
  info.setPName("main");
  info.setModule(ShaderFunctionVK::Cast(entrypoint.get())->GetModule());
  info.setPSpecializationInfo(&specialization_info);
  pipeline_info.setStage(info);

  //----------------------------------------------------------------------------
  /// Pipeline Layout a.k.a the descriptor sets and uniforms.
  ///
  std::vector<vk::DescriptorSetLayoutBinding> desc_bindings;

  for (auto layout : desc.GetDescriptorSetLayouts()) {
    auto vk_desc_layout = ToVKDescriptorSetLayoutBinding(layout);
    desc_bindings.push_back(vk_desc_layout);
  }

  vk::DescriptorSetLayoutCreateInfo descs_layout_info;
  descs_layout_info.setBindings(desc_bindings);

  auto [descs_result, descs_layout] =
      strong_device->GetDevice().createDescriptorSetLayoutUnique(
          descs_layout_info);
  if (descs_result != vk::Result::eSuccess) {
    VALIDATION_LOG << "unable to create uniform descriptors";
    return nullptr;
  }

  ContextVK::SetDebugName(strong_device->GetDevice(), descs_layout.get(),
                          "Descriptor Set Layout " + desc.GetLabel());

  //----------------------------------------------------------------------------
  /// Create the pipeline layout.
  ///
  vk::PipelineLayoutCreateInfo pipeline_layout_info;
  pipeline_layout_info.setSetLayouts(descs_layout.get());
  auto pipeline_layout = strong_device->GetDevice().createPipelineLayoutUnique(
      pipeline_layout_info);
  if (pipeline_layout.result != vk::Result::eSuccess) {
    VALIDATION_LOG << "Could not create pipeline layout for pipeline "
                   << desc.GetLabel() << ": "
                   << vk::to_string(pipeline_layout.result);
    return nullptr;
  }
  pipeline_info.setLayout(pipeline_layout.value.get());

  //----------------------------------------------------------------------------
  /// Finally, all done with the setup info. Create the pipeline itself.
  ///
  auto pipeline = pso_cache_->CreatePipeline(pipeline_info);
  if (!pipeline) {
    VALIDATION_LOG << "Could not create graphics pipeline: " << desc.GetLabel();
    return nullptr;
  }

  ContextVK::SetDebugName(strong_device->GetDevice(), *pipeline_layout.value,
                          "Pipeline Layout " + desc.GetLabel());
  ContextVK::SetDebugName(strong_device->GetDevice(), *pipeline,
                          "Pipeline " + desc.GetLabel());

  return std::make_unique<ComputePipelineVK>(
      device_holder_,
      weak_from_this(),                  //
      desc,                              //
      std::move(pipeline),               //
      std::move(pipeline_layout.value),  //
      std::move(descs_layout),           //
      pipeline_key, origin);
}

// |PipelineLibrary|
PipelineFuture<PipelineDescriptor> PipelineLibraryVK::GetPipeline(
    PipelineDescriptor descriptor,
    bool async,
    bool threadsafe) {
  Lock lock(pipelines_mutex_);
  if (auto found = pipelines_.find(descriptor); found != pipelines_.end()) {
    return found->second;
  }

  cache_dirty_.store(true, std::memory_order_release);
  if (!IsValid()) {
    return {
        descriptor,
        RealizedFuture<std::shared_ptr<Pipeline<PipelineDescriptor>>>(nullptr)};
  }

  auto promise = std::make_shared<
      NoExceptionPromise<std::shared_ptr<Pipeline<PipelineDescriptor>>>>();
  auto pipeline_future =
      PipelineFuture<PipelineDescriptor>{descriptor, promise->get_future()};
  pipelines_[descriptor] = pipeline_future;

  auto weak_this = weak_from_this();

  PipelineKey next_key = pipeline_key_++;
  const auto origin = AvioPipelineCreationOrigin::Capture();
  auto generation_task = [descriptor, weak_this, promise, next_key, origin]() {
    auto thiz = weak_this.lock();
    if (!thiz) {
      promise->set_value(nullptr);
      return;
    }

    auto& self = PipelineLibraryVK::Cast(*thiz);
    auto pipeline = PipelineVK::Create(
        descriptor,                  //
        self.device_holder_.lock(),  //
        weak_this,                   //
        next_key,                    //
        {}, origin                   //
    );
    if (pipeline && pipeline->IsValid()) {
      // Mark dirty on completion too: an earlier async persist may have
      // cleared cache_dirty_ while this pipeline was still compiling.
      self.cache_dirty_.store(true, std::memory_order_release);
    }
    promise->set_value(std::move(pipeline));
  };

  if (async) {
    compile_queue_->PostJobForDescriptor(descriptor,
                                         std::move(generation_task));
  } else {
    generation_task();
  }

  return pipeline_future;
}

// |PipelineLibrary|
PipelineFuture<ComputePipelineDescriptor> PipelineLibraryVK::GetPipeline(
    ComputePipelineDescriptor descriptor,
    bool async) {
  Lock lock(pipelines_mutex_);
  if (auto found = compute_pipelines_.find(descriptor);
      found != compute_pipelines_.end()) {
    return found->second;
  }

  cache_dirty_.store(true, std::memory_order_release);
  if (!IsValid()) {
    return {
        descriptor,
        RealizedFuture<std::shared_ptr<Pipeline<ComputePipelineDescriptor>>>(
            nullptr)};
  }

  auto promise = std::make_shared<
      std::promise<std::shared_ptr<Pipeline<ComputePipelineDescriptor>>>>();
  auto pipeline_future = PipelineFuture<ComputePipelineDescriptor>{
      descriptor, promise->get_future()};
  compute_pipelines_[descriptor] = pipeline_future;

  auto weak_this = weak_from_this();

  PipelineKey next_key = pipeline_key_++;
  const auto origin = AvioPipelineCreationOrigin::Capture();
  auto generation_task = [descriptor, weak_this, promise, next_key, origin]() {
    auto self = weak_this.lock();
    if (!self) {
      promise->set_value(nullptr);
      VALIDATION_LOG << "Pipeline library was collected before the pipeline "
                        "could be created.";
      return;
    }

    auto& library = PipelineLibraryVK::Cast(*self);
    auto pipeline = library.CreateComputePipeline(descriptor, next_key, origin);
    if (!pipeline) {
      promise->set_value(nullptr);
      VALIDATION_LOG << "Could not create pipeline: " << descriptor.GetLabel();
      return;
    }

    if (pipeline->IsValid()) {
      library.cache_dirty_.store(true, std::memory_order_release);
    }
    promise->set_value(std::move(pipeline));
  };

  if (async) {
    worker_task_runner_->PostTask(generation_task);
  } else {
    generation_task();
  }

  return pipeline_future;
}

// |PipelineLibrary|
bool PipelineLibraryVK::HasPipeline(const PipelineDescriptor& descriptor) {
  Lock lock(pipelines_mutex_);
  return pipelines_.find(descriptor) != pipelines_.end();
}

// |PipelineLibrary|
void PipelineLibraryVK::RemovePipelinesWithEntryPoint(
    std::shared_ptr<const ShaderFunction> function) {
  Lock lock(pipelines_mutex_);

  fml::erase_if(pipelines_, [&](auto item) {
    return item->first.GetEntrypointForStage(function->GetStage())
        ->IsEqual(*function);
  });
}

void PipelineLibraryVK::DidAcquireSurfaceFrame() {
  if (++frames_acquired_ >= 50u) {
    PersistPipelineCacheIfDirty(/*sync=*/false);
    frames_acquired_ = 0u;
  }
}

void PipelineLibraryVK::StopAsyncPersistence() {
  async_persist_disabled_.store(true, std::memory_order_release);
}

void PipelineLibraryVK::PersistPipelineCacheIfDirty(bool sync) {
  if (!IsValid() || !pso_cache_) {
    return;
  }
  if (sync) {
    if (!cache_dirty_.exchange(false, std::memory_order_acq_rel)) {
      return;
    }
    persist_scheduled_.store(false, std::memory_order_release);
    pso_cache_->PersistCacheToDisk();
    return;
  }
  if (async_persist_disabled_.load(std::memory_order_acquire)) {
    return;
  }
  if (!cache_dirty_.load(std::memory_order_acquire)) {
    return;
  }
  if (persist_scheduled_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  PersistPipelineCacheToDisk();
}

void PipelineLibraryVK::PersistPipelineCacheToDisk() {
  auto weak_this = weak_from_this();
  worker_task_runner_->PostTask([weak_this]() {
    auto library = weak_this.lock();
    if (!library) {
      return;
    }
    auto& self = PipelineLibraryVK::Cast(*library);
    self.persist_scheduled_.store(false, std::memory_order_release);
    if (!self.cache_dirty_.exchange(false, std::memory_order_acq_rel)) {
      return;
    }
    if (self.pso_cache_) {
      self.pso_cache_->PersistCacheToDisk();
    }
  });
}

const std::shared_ptr<PipelineCacheVK>& PipelineLibraryVK::GetPSOCache() const {
  return pso_cache_;
}

const std::shared_ptr<fml::ConcurrentTaskRunner>&
PipelineLibraryVK::GetWorkerTaskRunner() const {
  return worker_task_runner_;
}

const std::shared_ptr<PipelineResourceLedger>&
PipelineLibraryVK::GetResourceLedger() const {
  return resource_ledger_;
}

AvioRenderResourceReport PipelineLibraryVK::GetAvioRenderResourceReport(
    bool start_new_interval) const {
  return IsValid() ? resource_ledger_->Report(start_new_interval)
                   : AvioRenderResourceReport{};
}

PipelineCompileQueue* PipelineLibraryVK::GetPipelineCompileQueue() const {
  return compile_queue_.get();
}

}  // namespace impeller
