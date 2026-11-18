#include "pch.h"
#include "PrismaUI_API.h"
#include "Settings.h"
#include "OutfitManager.h"
#include "EquipmentManager.h"
#include "InputHandler.h"
#include "JSInterop.h"
#include "ExecutionQueue.h"
#include "thumbnail/ItemThumbnailService.h"
#include "ModCatalogManager.h"
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include <spdlog/sinks/basic_file_sink.h>

PRISMA_UI_API::IVPrismaUI2* PrismaUI = nullptr;
PrismaView view = 0;
bool g_hasFullV2API = false;

static void InitLog() {
    auto path = SKSE::log::log_directory();
    if (!path) return;
    *path /= "PrismaOutfitWheel.log";
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
    auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
    log->set_level(spdlog::level::trace);
    log->flush_on(spdlog::level::trace);
    spdlog::set_default_logger(std::move(log));
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
}

void EnsurePrismaView() {
    if (!PrismaUI) {
        SKSE::log::info("Requesting PrismaUI API Interface v2");
        PrismaUI = PRISMA_UI_API::RequestPluginAPI<PRISMA_UI_API::IVPrismaUI2>();
        if (PrismaUI) {
            g_hasFullV2API = true;
        } else {
            SKSE::log::warn("IVPrismaUI2 request failed, trying IVPrismaUI1");
            PrismaUI = static_cast<PRISMA_UI_API::IVPrismaUI2*>(
                PRISMA_UI_API::RequestPluginAPI(PRISMA_UI_API::InterfaceVersion::V1)
            );
            if (!PrismaUI) {
                SKSE::log::warn("PrismaUI API is not available yet; the next load event or wheel-open attempt will retry");
            }
        }
    }
    if (PrismaUI && view == 0) {
        const char* viewPath = "PrismaOutfitWheel/index.html";
        view = PrismaUI->CreateView(viewPath, OnDomReadyCallbackFunc);
        if (view != 0) {
            PrismaUI->Hide(view);
            PrismaUI->Unfocus(view);
            isMenuOpen.store(false, std::memory_order_release);
            g_isEditModeOpen.store(false, std::memory_order_release);
            if (g_hasFullV2API) PrismaUI->RegisterConsoleCallback(view, OnConsoleMessageCallbackFunc);
            PrismaUI->SetScrollingPixelSize(view, 40);
            RegisterJSListeners(view);
            SKSE::log::info("PrismaUI view created successfully");
        } else {
            SKSE::log::error(
                "PrismaUI could not create '{}'. Verify Data/PrismaUI/views/PrismaOutfitWheel/index.html is installed",
                viewPath);
        }
    }
}

static void SKSEMessageHandler(SKSE::MessagingInterface::Message* message) {
    if (!message) return;
    if (message->type == SKSE::MessagingInterface::kPostLoad) {
        // PrismaUI's API explicitly becomes requestable at/after PostLoad.
        EnsurePrismaView();
    } else if (message->type == SKSE::MessagingInterface::kDataLoaded) {
        LoadData();
        // INI is the user-editable source of truth for settings.  Loading it
        // last prevents stale JSON settings from silently undoing manual edits.
        LoadINI();
        OutfitWheeler::Thumbnail::ItemThumbnailService::GetSingleton().Initialize();
        ModCatalogManager::GetSingleton()->EnsureCatalogIndexed();
        EnsurePrismaView();
        WheelInputHandler::Register();
    } else if (message->type == SKSE::MessagingInterface::kPreLoadGame) {
        g_gameFullyLoaded.store(false, std::memory_order_release);
        g_gameSessionGeneration.fetch_add(1, std::memory_order_acq_rel);
        ExecutionQueue::GetSingleton()->ResetEnvironmentState();
        isMenuOpen.store(false, std::memory_order_release);
        g_isEditModeOpen.store(false, std::memory_order_release);
        g_isTyping.store(false, std::memory_order_release);
        SKSE::GetTaskInterface()->AddTask([]() {
            if (PrismaUI && view != 0) {
                PrismaUI->Unfocus(view);
                PrismaUI->Hide(view);
            }
            RestoreStudioActors();
            auto player = RE::PlayerCharacter::GetSingleton();
            auto cam = RE::PlayerCamera::GetSingleton();
            if (cam && player) {
                cam->cameraTarget = player->GetHandle();
            }
        });
    } else if (message->type == SKSE::MessagingInterface::kPostLoadGame || message->type == SKSE::MessagingInterface::kNewGame) {
        LoadData();
        LoadINI();
        // PrismaUI can become available after kDataLoaded on some runtime/plugin
        // combinations.  Retrying here fixes a permanently dead wheel on those
        // installations (notably reported on the 1.7 runtime family).
        EnsurePrismaView();
        SanitizeWardrobeContainer();
        OutfitWheeler::Thumbnail::ItemThumbnailService::GetSingleton().Initialize();
        ExecutionQueue::GetSingleton()->ResetEnvironmentState();
        ExecutionQueue::GetSingleton()->RegisterEvents();
        isMenuOpen.store(false, std::memory_order_release);
        g_isEditModeOpen.store(false, std::memory_order_release);
        g_isTyping.store(false, std::memory_order_release);
        SKSE::GetTaskInterface()->AddTask([]() {
            g_gameFullyLoaded.store(true, std::memory_order_release);
            ExecutionQueue::GetSingleton()->QueueManagedOutfitReapply();
            if (PrismaUI && view != 0) {
                PrismaUI->Unfocus(view);
                PrismaUI->Hide(view);
            }
            RestoreStudioActors();
            auto player = RE::PlayerCharacter::GetSingleton();
            auto cam = RE::PlayerCamera::GetSingleton();
            if (cam && player) {
                cam->cameraTarget = player->GetHandle();
            }
        });
    } else if (message->type == SKSE::MessagingInterface::kSaveGame) {
        SanitizeWardrobeContainer();
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse) {
    SKSE::Init(a_skse);
    InitLog();
    SKSE::log::info("Outfit Wheeler v4.3.0 loading on Skyrim runtime {}", REL::Module::get().version().string("."));
    auto messaging = SKSE::GetMessagingInterface();
    if (!messaging) return false;
    messaging->RegisterListener(SKSEMessageHandler);

    auto serialization = SKSE::GetSerializationInterface();
    if (serialization) {
        serialization->SetUniqueID('OFWL');
        serialization->SetSaveCallback([](SKSE::SerializationInterface*) {
            SanitizeWardrobeContainer();
        });
        serialization->SetLoadCallback([](SKSE::SerializationInterface*) {
            SanitizeWardrobeContainer();
        });
        serialization->SetRevertCallback([](SKSE::SerializationInterface*) {
            SanitizeWardrobeContainer();
        });
    }

    return true;
}
