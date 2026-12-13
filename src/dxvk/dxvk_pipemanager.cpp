#include "dxvk_device.h"
#include "dxvk_pipemanager.h"

namespace dxvk {

  DxvkPipelineWorkers::DxvkPipelineWorkers(
          DxvkDevice*                     device) {
    // Since application thread is always used by the synchronous pipeline compilation,
    // we can at least try to change a thread on which it happens - 
    // by doing that we are lowering load on application thread and potentially reduce stutters.

    // Use two CPU logical threads.
    // The only reason not to leave synchronous pipeline compilation single-threaded -
    // is to win the time which one thread spends compiling one pipeline,
    // and tell another thread to go for another pipeline.
    // Also, there are internal Vulkan driver locks exist which are limiting too.
    m_workerCount = 2;
    this->startWorkers();

    Logger::info(str::format("DXVK: Using ", m_workerCount, " threads for synchronous pipeline compilation."));
    }


  DxvkPipelineWorkers::~DxvkPipelineWorkers() {
    this->stopWorkers();
  }


  void DxvkPipelineWorkers::compileGraphicsPipeline(
          DxvkGraphicsPipeline*           pipeline,
    const DxvkGraphicsPipelineStateInfo&  state) {
    if (unlikely(pipeline == nullptr))
      return;

    { std::unique_lock lock(m_queueLock);
      m_queuedPipelines.push(PipelineEntry{pipeline, state});
      m_pendingTasks.fetch_add(1, std::memory_order_relaxed);
    }

    m_queueCond.notify_one();
  }


  bool DxvkPipelineWorkers::isBusy() const {
    return m_pendingTasks.load(std::memory_order_acquire) != 0ull;
  }


  void DxvkPipelineWorkers::stopWorkers() {
    { std::unique_lock lock(m_queueLock);

      if (!m_workersRunning)
        return;

      // Workers will finish queued tasks before exiting.
      m_workersRunning = false;
      m_queueCond.notify_all();
    }

    for (auto& worker : m_workers)
      worker.join();

    m_workers.clear();
  }


  void DxvkPipelineWorkers::startWorkers() {
    if (!m_workersRunning) {
      m_workersRunning = true;
      // Pre-allocate raw memory capacity without adding any elements.
      m_workers.reserve(m_workerCount);

      // Spawn the threads completely with the normal priority (by not specifying priority)
      // Lower priority leads to priority inversion issue
      for (uint32_t i = 0; i < m_workerCount; i++) {
        m_workers.emplace_back([this] { runWorker(); });
      }
    }
  }

  void DxvkPipelineWorkers::runWorker() {
    env::setThreadName("dxvk-shader");

    while (true) {
      PipelineEntry p;

      { std::unique_lock lock(m_queueLock);

        m_queueCond.wait(lock, [this] {
          return !m_workersRunning
              || !m_queuedPipelines.empty();
        });

        // During shutdown, finish queued work before exiting.
        if (!m_workersRunning && m_queuedPipelines.empty())
          break;

        // Direct 1-by-1 retrieval, std::move casts the item to an rvalue reference,
        // moving a few raw pointer addresses around, 
        // which is faster than copying, i.e. without std::move
        p = std::move(m_queuedPipelines.front());
        m_queuedPipelines.pop();
      } // Lock is cleanly released here

      // Compile exactly 1 pipeline safely outside the lock
      p.graphicsPipeline->compilePipeline(p.graphicsState);

      m_pendingTasks.fetch_sub(1, std::memory_order_release);
    }
  }

  DxvkPipelineManager::DxvkPipelineManager(
          DxvkDevice*         device)
  : m_device    (device),
    m_workers   (device) {
    if (likely(device->config().enableAsync))
      m_compiler = new DxvkPipelineCompiler(device);

  }


  DxvkPipelineManager::~DxvkPipelineManager() {
    this->stopWorkerThreads();

  }


  DxvkComputePipeline* DxvkPipelineManager::createComputePipeline(
    const DxvkComputePipelineShaders& shaders) {
    if (unlikely(shaders.cs == nullptr))
      return nullptr;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    
    auto pair = m_computePipelines.find(shaders);
    if (pair != m_computePipelines.end())
      return &pair->second;

    auto iter = m_computePipelines.emplace(
      std::piecewise_construct,
      std::tuple(shaders),
      std::tuple(m_device, this, shaders));
    return &iter.first->second;
  }


  DxvkGraphicsPipeline* DxvkPipelineManager::createGraphicsPipeline(
    const DxvkGraphicsPipelineShaders& shaders) {
    if (unlikely(shaders.vs == nullptr))
      return nullptr;

    std::lock_guard<dxvk::mutex> lock(m_mutex);

    auto pair = m_graphicsPipelines.find(shaders);
    if (pair != m_graphicsPipelines.end())
      return &pair->second;

    auto iter = m_graphicsPipelines.emplace(
      std::piecewise_construct,
      std::tuple(shaders),
      std::tuple(m_device, this, shaders));
    return &iter.first->second;
  }


  DxvkPipelineCount DxvkPipelineManager::getPipelineCount() const {
    DxvkPipelineCount result;
    result.numGraphicsPipelines = m_stats.numGraphicsPipelines.load();
    result.numComputePipelines  = m_stats.numComputePipelines.load();
    return result;
  }


  void DxvkPipelineManager::stopWorkerThreads() {
    if (likely(m_compiler != nullptr))
      m_compiler->stopWorkerThreads();
    m_workers.stopWorkers();
  }


  const DxvkDescriptorSetLayout* DxvkPipelineManager::createDescriptorSetLayout(
    const DxvkDescriptorSetLayoutKey& key) {
    auto pair = m_descriptorSetLayouts.find(key);
    if (pair != m_descriptorSetLayouts.end())
      return &pair->second;

    auto iter = m_descriptorSetLayouts.emplace(
      std::piecewise_construct,
      std::tuple(key),
      std::tuple(m_device, key));
    return &iter.first->second;
  }


  const DxvkPipelineLayout* DxvkPipelineManager::createPipelineLayout(
    const DxvkPipelineLayoutKey& key) {
    auto pair = m_pipelineLayouts.find(key);
    if (pair != m_pipelineLayouts.end())
      return &pair->second;

    auto iter = m_pipelineLayouts.emplace(
      std::piecewise_construct,
      std::tuple(key),
      std::tuple(m_device, key));
    return &iter.first->second;
  }


}
