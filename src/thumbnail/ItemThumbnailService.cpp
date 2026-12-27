#include "pch.h"
#include "ItemThumbnailService.h"
#include "ThumbnailDiskCache.h"
#include "ItemPreviewRenderer.h"
#include "../JSInterop.h"
#include "../Settings.h"
#include <d3d11.h>
#include <dxgi.h>
#include <atomic>

extern std::atomic<bool> g_gameFullyLoaded;
extern std::atomic<bool> isMenuOpen;
extern std::atomic<bool> g_isEditModeOpen;

namespace OutfitWheeler::Thumbnail
{
    namespace
    {
        using PresentFn = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT);
        PresentFn g_originalPresent{ nullptr };
        std::atomic<bool> g_presentHookInstalled{ false };

        HRESULT __stdcall PresentThunk(IDXGISwapChain* a_chain, UINT a_sync, UINT a_flags)
        {
            if (g_showItemPreviews.load(std::memory_order_acquire)) {
                ItemThumbnailService::GetSingleton().PumpRenderQueueOnPresent();
            }
            return g_originalPresent(a_chain, a_sync, a_flags);
        }
    }
    static void ResolveThumbnailKey(RE::TESBoundObject* a_item, std::string& outModName, uint32_t& outLocalFormID)
    {
        if (!a_item) {
            outModName = "__dynamic__";
            outLocalFormID = 0;
            return;
        }
        auto* file = a_item->GetFile(0);
        if (file) {
            outModName = std::string(file->GetFilename());
            outLocalFormID = a_item->GetLocalFormID();
        } else {
            outModName = "__dynamic__";
            outLocalFormID = a_item->GetFormID();
        }
    }

    ItemThumbnailService& ItemThumbnailService::GetSingleton()
    {
        static ItemThumbnailService instance;
        return instance;
    }

    ItemThumbnailService::ItemThumbnailService()
    {
        m_saveWorkerThread = std::thread(&ItemThumbnailService::WorkerLoop, this);
        m_scheduleWorkerThread = std::thread(&ItemThumbnailService::SchedulerLoop, this);
    }

    ItemThumbnailService::~ItemThumbnailService()
    {
        m_stopWorker.store(true, std::memory_order_release);
        m_saveCv.notify_all();
        m_scheduleCv.notify_all();
        if (m_saveWorkerThread.joinable()) {
            m_saveWorkerThread.detach();
        }
        if (m_scheduleWorkerThread.joinable()) {
            m_scheduleWorkerThread.detach();
        }
    }

    void ItemThumbnailService::Shutdown()
    {
        if (m_stopWorker.exchange(true)) return;
        {
            std::lock_guard<std::mutex> lock(m_renderQueueMutex);
            m_renderQueue.clear();
        }
        m_saveCv.notify_all();
        m_scheduleCv.notify_all();
        if (m_saveWorkerThread.joinable()) {
            m_saveWorkerThread.join();
        }
        if (m_scheduleWorkerThread.joinable()) {
            m_scheduleWorkerThread.join();
        }
    }

    bool ItemThumbnailService::EnsurePresentHook()
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire)) {
            return false;
        }
        if (g_presentHookInstalled.load(std::memory_order_acquire)) {
            return true;
        }

        auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
        if (!renderer) {
            return false;
        }
        auto* chain = reinterpret_cast<IDXGISwapChain*>(renderer->GetRuntimeData().renderWindows[0].swapChain);
        if (!chain) {
            return false;
        }

        if (g_presentHookInstalled.exchange(true, std::memory_order_acq_rel)) {
            return true;
        }

        auto** const vtbl = *reinterpret_cast<void***>(chain);
        constexpr std::size_t kPresentSlot = 8;

        DWORD oldProtect = 0;
        if (!::VirtualProtect(&vtbl[kPresentSlot], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
            logger::warn("[Thumbnail] Failed to unprotect IDXGISwapChain vtable for Present hook");
            g_presentHookInstalled.store(false, std::memory_order_release);
            return false;
        }

        g_originalPresent = reinterpret_cast<PresentFn>(vtbl[kPresentSlot]);
        vtbl[kPresentSlot] = reinterpret_cast<void*>(&PresentThunk);
        ::VirtualProtect(&vtbl[kPresentSlot], sizeof(void*), oldProtect, &oldProtect);

        logger::info("[Thumbnail] Installed lazy IDXGISwapChain::Present hook for Community Shaders-safe thumbnail rendering");
        return true;
    }

    bool ItemThumbnailService::Initialize()
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire)) {
            return false;
        }
        if (m_initialized) return true;

        auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
        if (!renderer) {
            logger::warn("[Thumbnail] Failed to get BSGraphics::Renderer singleton");
            return false;
        }

        auto& rtData = renderer->GetRuntimeData();
        auto* device = reinterpret_cast<ID3D11Device*>(rtData.forwarder);
        if (!device) {
            device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        }
        auto* context = reinterpret_cast<ID3D11DeviceContext*>(rtData.context);
        if (!device) {
            logger::warn("[Thumbnail] Failed to get D3D11 device from Renderer");
            return false;
        }

        m_initialized = ItemPreviewRenderer::GetSingleton().Initialize(device, context);
        if (m_initialized) {
            logger::info("[Thumbnail] ItemPreviewRenderer successfully initialized with D3D11 device");
        } else {
            logger::warn("[Thumbnail] ItemPreviewRenderer failed to initialize");
        }
        return m_initialized;
    }

    void ItemThumbnailService::WorkerLoop()
    {
        while (!m_stopWorker.load(std::memory_order_acquire)) {
            PendingSaveTask task;
            {
                std::unique_lock<std::mutex> lock(m_saveMutex);
                m_saveCv.wait(lock, [this]() {
                    return m_stopWorker.load(std::memory_order_acquire) || !m_saveQueue.empty();
                });
                if (m_stopWorker.load(std::memory_order_acquire) && m_saveQueue.empty()) {
                    break;
                }
                if (!m_saveQueue.empty()) {
                    task = std::move(m_saveQueue.front());
                    m_saveQueue.pop();
                }
            }

            if (!task.pixels.empty() && task.width > 0 && task.height > 0) {
                auto& cache = ThumbnailDiskCache::GetSingleton();
                auto destPath = cache.GetThumbnailPath(task.modName, task.localFormID);
                const bool saved = cache.SaveRgbaToPng(destPath, task.pixels.data(), task.width, task.height);
                {
                    std::lock_guard<std::mutex> queueLock(m_queueMutex);
                    m_inFlightFormIDs.erase(task.formID);
                    if (saved) {
                        m_failedFormIDs.erase(task.formID);
                    } else {
                        m_failedFormIDs.insert(task.formID);
                    }
                }
                if (saved) {
                    logger::info("[Thumbnail] Saved thumbnail PNG -> {}", destPath.string());
                    std::string relPath = cache.GetRelativePath(task.modName, task.localFormID);
                    if (task.formID != 0) {
                        auto* taskInterface = SKSE::GetTaskInterface();
                        if (taskInterface) {
                            taskInterface->AddTask([fID = task.formID, rPath = std::move(relPath)]() {
                                NotifyThumbnailReady(fID, rPath);
                            });
                        }
                    }
                } else if (task.formID != 0) {
                    auto* taskInterface = SKSE::GetTaskInterface();
                    if (taskInterface) {
                        taskInterface->AddTask([fID = task.formID]() { NotifyThumbnailFailed(fID); });
                    }
                }
            }
        }
    }

    void ItemThumbnailService::EnqueueSaveTask(const std::string& modName, uint32_t localFormID, uint32_t formID, std::vector<uint8_t> pixels, uint32_t w, uint32_t h)
    {
        {
            std::lock_guard<std::mutex> lock(m_saveMutex);
            m_saveQueue.push(PendingSaveTask{ modName, localFormID, formID, std::move(pixels), w, h });
        }
        m_saveCv.notify_one();
    }

    static int SafeRenderModelSEH(const PendingRenderTask& a_task, std::vector<uint8_t>& a_pixels, uint32_t& a_w, uint32_t& a_h)
    {
        __try {
            return ItemPreviewRenderer::GetSingleton().RenderModelToBuffer(
                a_task.modelData, a_task.isWeapon, a_task.isShield, a_task.minRadius, a_pixels, a_w, a_h) ? 1 : 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ItemPreviewRenderer::GetSingleton().EmergencyRestorePipeline();
            return -1;
        }
    }

    std::string ItemThumbnailService::GetOrGenerateThumbnail(RE::TESBoundObject* a_item)
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire) || !a_item) return "";

        std::string modName;
        uint32_t localFormID = 0;
        ResolveThumbnailKey(a_item, modName, localFormID);

        auto& cache = ThumbnailDiskCache::GetSingleton();
        if (cache.HasThumbnail(modName, localFormID)) {
            return cache.GetRelativePath(modName, localFormID);
        }

        QueueItem(a_item, true);
        return "";
    }

    void ItemThumbnailService::StartProcessing()
    {
        ScheduleProcessing();
    }

    bool ItemThumbnailService::HasPendingItems() const
    {
        std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(m_queueMutex));
        return !m_highPriorityQueue.empty() || !m_normalPriorityQueue.empty();
    }

    void ItemThumbnailService::QueueItem(RE::TESBoundObject* a_item, bool a_highPriority)
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire) || !a_item) return;

        std::string modName;
        uint32_t localFormID = 0;
        ResolveThumbnailKey(a_item, modName, localFormID);
        if (ThumbnailDiskCache::GetSingleton().HasThumbnail(modName, localFormID)) {
            std::string relPath = ThumbnailDiskCache::GetSingleton().GetRelativePath(modName, localFormID);
            NotifyThumbnailReady(a_item->GetFormID(), relPath);
            return;
        }

        auto formID = a_item->GetFormID();
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (a_highPriority) {
                m_failedFormIDs.erase(formID);
                if (m_highPriorityFormIDs.contains(formID) || m_inFlightFormIDs.contains(formID)) {
                    return;
                }
                std::erase(m_normalPriorityQueue, formID);
                m_queuedFormIDs.erase(formID);
                m_highPriorityFormIDs.insert(formID);
                m_highPriorityQueue.push_back(formID);
            } else {
                if (m_failedFormIDs.contains(formID)) {
                    return;
                }
                if (m_queuedFormIDs.contains(formID) || m_highPriorityFormIDs.contains(formID) || m_inFlightFormIDs.contains(formID)) {
                    return;
                }
                m_queuedFormIDs.insert(formID);
                m_normalPriorityQueue.push_back(formID);
            }
        }
        ScheduleProcessing();
    }

    void ItemThumbnailService::QueueItems(const std::vector<RE::TESBoundObject*>& a_items, bool a_highPriority)
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire) || a_items.empty()) return;

        std::vector<std::pair<RE::FormID, std::string>> readyItems;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            auto& cache = ThumbnailDiskCache::GetSingleton();

            if (a_highPriority) {
                for (auto* item : a_items) {
                    if (!item) continue;
                    std::string modName;
                    uint32_t localFormID = 0;
                    ResolveThumbnailKey(item, modName, localFormID);
                    if (cache.HasThumbnail(modName, localFormID)) {
                        readyItems.push_back({ item->GetFormID(), cache.GetRelativePath(modName, localFormID) });
                        continue;
                    }

                    auto formID = item->GetFormID();
                    m_failedFormIDs.erase(formID);
                    if (!m_highPriorityFormIDs.contains(formID) && !m_inFlightFormIDs.contains(formID)) {
                        std::erase(m_normalPriorityQueue, formID);
                        m_queuedFormIDs.erase(formID);
                        m_highPriorityFormIDs.insert(formID);
                        m_highPriorityQueue.push_back(formID);
                    }
                }
            } else {
                for (auto rit = a_items.rbegin(); rit != a_items.rend(); ++rit) {
                    auto* item = *rit;
                    if (!item) continue;
                    std::string modName;
                    uint32_t localFormID = 0;
                    ResolveThumbnailKey(item, modName, localFormID);
                    if (cache.HasThumbnail(modName, localFormID)) {
                        readyItems.push_back({ item->GetFormID(), cache.GetRelativePath(modName, localFormID) });
                        continue;
                    }

                    auto formID = item->GetFormID();
                    if (m_failedFormIDs.contains(formID)) continue;
                    if (m_highPriorityFormIDs.contains(formID) || m_inFlightFormIDs.contains(formID)) continue;
                    if (m_queuedFormIDs.contains(formID)) {
                        std::erase(m_normalPriorityQueue, formID);
                    } else {
                        m_queuedFormIDs.insert(formID);
                    }
                    m_normalPriorityQueue.push_front(formID);
                }
            }
        }

        if (!readyItems.empty()) {
            NotifyThumbnailsBatchReady(readyItems);
        }

        ScheduleProcessing();
    }

    void ItemThumbnailService::ScheduleProcessing()
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire) || !g_gameFullyLoaded.load(std::memory_order_acquire)) return;

        {
            std::lock_guard<std::mutex> lock(m_scheduleMutex);
            m_scheduleRequested = true;
        }
        m_scheduleCv.notify_one();
    }

    void ItemThumbnailService::SchedulerLoop()
    {
        while (!m_stopWorker.load(std::memory_order_acquire)) {
            {
                std::unique_lock<std::mutex> lock(m_scheduleMutex);
                m_scheduleCv.wait(lock, [this]() {
                    return m_stopWorker.load(std::memory_order_acquire) || m_scheduleRequested;
                });
                if (m_stopWorker.load(std::memory_order_acquire)) break;

                m_scheduleRequested = false;
                const auto now = std::chrono::steady_clock::now();
                if (m_nextRenderTime > now) {
                    m_scheduleCv.wait_until(lock, m_nextRenderTime, [this]() {
                        return m_stopWorker.load(std::memory_order_acquire);
                    });
                    if (m_stopWorker.load(std::memory_order_acquire)) break;
                }
                m_nextRenderTime = std::chrono::steady_clock::now() + std::chrono::milliseconds(16);
            }

            if (m_processingScheduled.exchange(true)) continue;

            auto* taskInterface = SKSE::GetTaskInterface();
            if (!taskInterface) {
                m_processingScheduled.store(false);
                continue;
            }

            taskInterface->AddTask([this]() {
            if (!g_showItemPreviews.load(std::memory_order_acquire) || !g_gameFullyLoaded.load(std::memory_order_acquire)) {
                m_processingScheduled.store(false);
                return;
            }

            auto* ui = RE::UI::GetSingleton();
            if (ui && (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::FaderMenu::MENU_NAME))) {
                m_processingScheduled.store(false);
                ScheduleProcessing();
                return;
            }

            bool menuVisible = isMenuOpen.load(std::memory_order_acquire) || g_isEditModeOpen.load(std::memory_order_acquire);
            bool shouldProcess = true;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (m_highPriorityQueue.empty()) {
                    if (!menuVisible) {
                        shouldProcess = false;
                    }
                }
            }
            if (shouldProcess) {
                try {
                    ProcessQueue(1);
                } catch (...) {}
            }
            m_processingScheduled.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                bool nowMenuVisible = isMenuOpen.load(std::memory_order_acquire) || g_isEditModeOpen.load(std::memory_order_acquire);
                bool hasMore = !m_highPriorityQueue.empty() || (!m_normalPriorityQueue.empty() && nowMenuVisible);
                if (hasMore && g_gameFullyLoaded.load(std::memory_order_acquire) && g_showItemPreviews.load(std::memory_order_acquire)) {
                    ScheduleProcessing();
                }
            }
            });
        }
    }

    void ItemThumbnailService::ProcessQueue(uint32_t maxItemsPerFrame)
    {
        if (!g_showItemPreviews.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_highPriorityQueue.clear();
                m_normalPriorityQueue.clear();
                m_highPriorityFormIDs.clear();
                m_queuedFormIDs.clear();
                m_inFlightFormIDs.clear();
            }
            {
                std::lock_guard<std::mutex> rlock(m_renderQueueMutex);
                m_renderQueue.clear();
            }
            return;
        }

        {
            std::lock_guard<std::mutex> rlock(m_renderQueueMutex);
            if (m_renderQueue.size() >= 2) {
                return;
            }
        }

        uint32_t budget = (maxItemsPerFrame > 0) ? 1u : 0u;

        uint32_t processed = 0;
        uint32_t skipped = 0;
        while (processed < budget && skipped < 100) {
            RE::FormID formID = 0;
            bool isHighPriority = false;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                if (!m_highPriorityQueue.empty()) {
                    formID = m_highPriorityQueue.front();
                    m_highPriorityQueue.pop_front();
                    isHighPriority = true;
                    if (formID != 0) {
                        m_highPriorityFormIDs.erase(formID);
                        m_queuedFormIDs.erase(formID);
                        m_inFlightFormIDs.insert(formID);
                    }
                } else if (!m_normalPriorityQueue.empty()) {
                    formID = m_normalPriorityQueue.front();
                    m_normalPriorityQueue.pop_front();
                    if (formID != 0) {
                        m_queuedFormIDs.erase(formID);
                        m_inFlightFormIDs.insert(formID);
                    }
                } else {
                    break;
                }
            }

            RE::TESForm* lookedUp = (formID != 0) ? RE::TESForm::LookupByID(formID) : nullptr;
            RE::TESBoundObject* item = lookedUp ? lookedUp->As<RE::TESBoundObject>() : nullptr;
            if (!item) {
                if (formID != 0) {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    m_inFlightFormIDs.erase(formID);
                }
                skipped++;
                continue;
            }

            std::string modName;
            uint32_t localFormID = 0;
            ResolveThumbnailKey(item, modName, localFormID);

            if (!ThumbnailDiskCache::GetSingleton().HasThumbnail(modName, localFormID)) {
                ItemModelData modelData = ItemMeshExtractor::ExtractItemModel(item);
                if (!modelData.valid || modelData.submeshes.empty() || !EnsurePresentHook()) {
                    {
                        std::lock_guard<std::mutex> lock(m_queueMutex);
                        m_inFlightFormIDs.erase(item->GetFormID());
                        m_failedFormIDs.insert(item->GetFormID());
                    }
                    NotifyThumbnailFailed(item->GetFormID());
                    processed++;
                    continue;
                }

                PendingRenderTask renderTask;
                renderTask.modName = std::move(modName);
                renderTask.localFormID = localFormID;
                renderTask.formID = item->GetFormID();
                renderTask.modelData = std::move(modelData);
                renderTask.isWeapon = item->IsWeapon();
                renderTask.isShield = false;
                renderTask.minRadius = 16.0f;

                if (auto* armor = item->As<RE::TESObjectARMO>()) {
                    renderTask.isShield = armor->IsShield();
                    using BipedSlot = RE::BIPED_MODEL::BipedObjectSlot;
                    uint32_t flags = static_cast<uint32_t>(armor->GetSlotMask());
                    if (flags & static_cast<uint32_t>(BipedSlot::kBody)) {
                        renderTask.minRadius = 36.0f;
                    } else if (flags & (static_cast<uint32_t>(BipedSlot::kHead) | static_cast<uint32_t>(BipedSlot::kHair) | static_cast<uint32_t>(BipedSlot::kCirclet))) {
                        renderTask.minRadius = 18.0f;
                    } else if (flags & static_cast<uint32_t>(BipedSlot::kHands)) {
                        renderTask.minRadius = 18.0f;
                    } else if (flags & static_cast<uint32_t>(BipedSlot::kFeet)) {
                        renderTask.minRadius = 22.0f;
                    } else if (flags & static_cast<uint32_t>(BipedSlot::kShield)) {
                        renderTask.minRadius = 28.0f;
                    } else {
                        renderTask.minRadius = 10.0f;
                    }
                } else if (renderTask.isWeapon) {
                    renderTask.minRadius = 24.0f;
                }

                {
                    std::lock_guard<std::mutex> rlock(m_renderQueueMutex);
                    m_renderQueue.push_back(std::move(renderTask));
                }
                processed++;
            } else {
                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    m_inFlightFormIDs.erase(item->GetFormID());
                }
                if (isHighPriority) {
                    std::string relPath = ThumbnailDiskCache::GetSingleton().GetRelativePath(modName, localFormID);
                    NotifyThumbnailReady(item->GetFormID(), relPath);
                }
                skipped++;
            }
        }
    }

    void ItemThumbnailService::PumpRenderQueueOnPresent()
    {
        if (m_stopWorker.load(std::memory_order_acquire)) {
            return;
        }

        PendingRenderTask task;
        {
            std::lock_guard<std::mutex> rlock(m_renderQueueMutex);
            if (m_renderQueue.empty()) {
                return;
            }
            task = std::move(m_renderQueue.front());
            m_renderQueue.pop_front();
        }

        auto failTask = [this, formID = task.formID]() {
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_inFlightFormIDs.erase(formID);
                m_failedFormIDs.insert(formID);
            }
            if (auto* taskInterface = SKSE::GetTaskInterface()) {
                taskInterface->AddTask([formID]() { NotifyThumbnailFailed(formID); });
            }
        };

        if (!m_initialized) {
            Initialize();
        }
        if (!m_initialized) {
            failTask();
            return;
        }

        try {
            std::vector<uint8_t> pixels;
            uint32_t w = 0, h = 0;
            int res = SafeRenderModelSEH(task, pixels, w, h);
            if (res == 1 && !pixels.empty()) {
                EnqueueSaveTask(task.modName, task.localFormID, task.formID, std::move(pixels), w, h);
                logger::info("[Thumbnail] Rendered 3D thumbnail on Present for [{}] 0x{:08X}", task.modName, task.localFormID);
            } else {
                if (res == -1) {
                    logger::warn("[Thumbnail] Hardware fault rendering [{}] 0x{:08X}", task.modName, task.localFormID);
                } else {
                    logger::warn("[Thumbnail] Failed to render thumbnail for [{}] 0x{:08X}", task.modName, task.localFormID);
                }
                failTask();
            }
        } catch (const std::exception& e) {
            ItemPreviewRenderer::GetSingleton().EmergencyRestorePipeline();
            logger::warn("[Thumbnail] Exception rendering [{}] 0x{:08X}: {}", task.modName, task.localFormID, e.what());
            failTask();
        } catch (...) {
            ItemPreviewRenderer::GetSingleton().EmergencyRestorePipeline();
            logger::warn("[Thumbnail] Unknown exception rendering [{}] 0x{:08X}", task.modName, task.localFormID);
            failTask();
        }
    }
}

extern "C" __declspec(dllexport) bool OutfitWheeler_GenerateThumbnail(uint32_t a_formID)
{
    if (!g_showItemPreviews.load(std::memory_order_acquire)) return false;
    auto* form = RE::TESForm::LookupByID(a_formID);
    auto* bound = form ? form->As<RE::TESBoundObject>() : nullptr;
    if (!bound) {
        return false;
    }

    std::string path = OutfitWheeler::Thumbnail::ItemThumbnailService::GetSingleton().GetOrGenerateThumbnail(bound);
    return !path.empty();
}

extern "C" __declspec(dllexport) bool OutfitWheeler_HasThumbnail(uint32_t a_formID)
{
    auto* form = RE::TESForm::LookupByID(a_formID);
    auto* bound = form ? form->As<RE::TESBoundObject>() : nullptr;
    if (!bound) return false;

    std::string modName;
    uint32_t localFormID = 0;
    OutfitWheeler::Thumbnail::ResolveThumbnailKey(bound, modName, localFormID);

    return OutfitWheeler::Thumbnail::ThumbnailDiskCache::GetSingleton().HasThumbnail(modName, localFormID);
}
