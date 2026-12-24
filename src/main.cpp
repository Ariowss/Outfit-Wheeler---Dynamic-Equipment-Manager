#include "pch.h"
#include "PrismaUI_API.h"
#include "Settings.h"
#include "OutfitManager.h"
#include "AdaptiveWardrobeManager.h"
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
        HideWheel();
        SKSE::GetTaskInterface()->AddTask([]() {
            auto player = RE::PlayerCharacter::GetSingleton();
            auto cam = RE::PlayerCamera::GetSingleton();
            if (cam && player) {
                cam->cameraTarget = player->GetHandle();
            }
        });
    } else if (message->type == SKSE::MessagingInterface::kPostLoadGame || message->type == SKSE::MessagingInterface::kNewGame) {
        LoadData();
        LoadINI();
        EnsurePrismaView();
        SanitizeWardrobeContainer();
        OutfitWheeler::Thumbnail::ItemThumbnailService::GetSingleton().Initialize();
        ExecutionQueue::GetSingleton()->ResetEnvironmentState();
        ExecutionQueue::GetSingleton()->RegisterEvents();
        HideWheel();
        SKSE::GetTaskInterface()->AddTask([]() {
            g_gameFullyLoaded.store(true, std::memory_order_release);
            ExecutionQueue::GetSingleton()->QueueManagedOutfitReapply();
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
        constexpr std::uint32_t kCurrentOutfitsRecord = 'COUT';
        constexpr std::uint32_t kCurrentOutfitsVersion = 1;

        serialization->SetUniqueID('OFWL');
        serialization->SetSaveCallback([](SKSE::SerializationInterface* a_intfc) {
            SanitizeWardrobeContainer();
            if (!a_intfc) return;
            auto entries = AdaptiveWardrobeManager::GetSingleton()->GetAllCurrentOutfitIDs();
            if (entries.empty()) return;
            if (!a_intfc->OpenRecord(kCurrentOutfitsRecord, kCurrentOutfitsVersion)) return;
            const std::uint32_t count = static_cast<std::uint32_t>(entries.size());
            a_intfc->WriteRecordData(&count, sizeof(count));
            for (const auto& [actorID, outfitID] : entries) {
                a_intfc->WriteRecordData(&actorID, sizeof(actorID));
                const std::uint32_t len = static_cast<std::uint32_t>(outfitID.size());
                a_intfc->WriteRecordData(&len, sizeof(len));
                if (len > 0) {
                    a_intfc->WriteRecordData(outfitID.data(), len);
                }
            }
        });
        serialization->SetLoadCallback([](SKSE::SerializationInterface* a_intfc) {
            SanitizeWardrobeContainer();
            if (!a_intfc) return;
            auto* manager = AdaptiveWardrobeManager::GetSingleton();
            std::uint32_t type = 0;
            std::uint32_t version = 0;
            std::uint32_t length = 0;
            while (a_intfc->GetNextRecordInfo(type, version, length)) {
                if (type == kCurrentOutfitsRecord && version == kCurrentOutfitsVersion) {
                    std::uint32_t count = 0;
                    if (!a_intfc->ReadRecordData(&count, sizeof(count))) break;
                    for (std::uint32_t i = 0; i < count; ++i) {
                        RE::FormID savedActorID = 0;
                        std::uint32_t len = 0;
                        if (!a_intfc->ReadRecordData(&savedActorID, sizeof(savedActorID))) break;
                        if (!a_intfc->ReadRecordData(&len, sizeof(len))) break;
                        if (len > 256) break;
                        std::string outfitID(len, '\0');
                        if (len > 0 && !a_intfc->ReadRecordData(outfitID.data(), len)) break;

                        RE::FormID resolvedID = savedActorID;
                        if (savedActorID != 0x00000007 && savedActorID != 0x00000014 && savedActorID != 0) {
                            if (!a_intfc->ResolveFormID(savedActorID, resolvedID)) {
                                continue;
                            }
                        } else {
                            resolvedID = 0x00000007;
                        }
                        if (!outfitID.empty()) {
                            manager->SetCurrentOutfitID(resolvedID, outfitID);
                        }
                    }
                }
            }
        });
        serialization->SetRevertCallback([](SKSE::SerializationInterface*) {
            SanitizeWardrobeContainer();
            RestoreSuppressedDefaultOutfits();
            AdaptiveWardrobeManager::GetSingleton()->ClearAllCurrentOutfitIDs();
        });
    }

    return true;
}
