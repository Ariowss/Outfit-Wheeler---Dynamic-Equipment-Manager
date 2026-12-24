#include "pch.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif

#ifdef max
#undef max
#endif

#ifdef min
#undef min
#endif

#include "EquipmentManager.h"
#include "OutfitManager.h"
#include "AdaptiveWardrobeManager.h"
#include "ExecutionQueue.h"
#include "Settings.h"
#include "thumbnail/ItemThumbnailService.h"
#include <windows.h>
#include <SKSE/SKSE.h>
#include <RE/B/BipedAnim.h>
#include <vector>
#include <algorithm>
#include <mutex>
#include <unordered_set>
#include <atomic>

static std::atomic<uint64_t> g_lastEquipTimestamp{ 0 };

struct SavedNPCDefaultOutfits {
    RE::BGSOutfit* defaultOutfit{ nullptr };
    RE::BGSOutfit* sleepOutfit{ nullptr };
};
static std::mutex g_suppressedOutfitsMutex;
static std::unordered_map<RE::FormID, SavedNPCDefaultOutfits> g_suppressedDefaultOutfits;

static void SuppressUniqueNPCDefaultOutfit(RE::Actor* a_actor) {
    if (!a_actor || a_actor->IsPlayerRef()) return;
    auto* base = a_actor->GetActorBase();
    if (!base || !base->IsUnique()) return;

    std::lock_guard<std::mutex> lock(g_suppressedOutfitsMutex);
    RE::FormID baseID = base->GetFormID();
    if (!g_suppressedDefaultOutfits.contains(baseID) && (base->defaultOutfit || base->sleepOutfit)) {
        g_suppressedDefaultOutfits[baseID] = { base->defaultOutfit, base->sleepOutfit };
    }
    base->defaultOutfit = nullptr;
    base->sleepOutfit = nullptr;
}

static void RestoreUniqueNPCDefaultOutfit(RE::Actor* a_actor) {
    if (!a_actor || a_actor->IsPlayerRef()) return;
    auto* base = a_actor->GetActorBase();
    if (!base) return;

    std::lock_guard<std::mutex> lock(g_suppressedOutfitsMutex);
    auto it = g_suppressedDefaultOutfits.find(base->GetFormID());
    if (it != g_suppressedDefaultOutfits.end()) {
        base->defaultOutfit = it->second.defaultOutfit;
        base->sleepOutfit = it->second.sleepOutfit;
        g_suppressedDefaultOutfits.erase(it);
    }
}

void RestoreSuppressedDefaultOutfits() {
    std::lock_guard<std::mutex> lock(g_suppressedOutfitsMutex);
    for (const auto& [baseID, saved] : g_suppressedDefaultOutfits) {
        auto* form = RE::TESForm::LookupByID(baseID);
        auto* base = form ? form->As<RE::TESNPC>() : nullptr;
        if (base) {
            base->defaultOutfit = saved.defaultOutfit;
            base->sleepOutfit = saved.sleepOutfit;
        }
    }
    g_suppressedDefaultOutfits.clear();
}

bool IsPureApparel(RE::TESForm* a_form) noexcept {
    if (!a_form) return false;
    if (a_form->GetFormType() != RE::FormType::Armor) {
        return false;
    }
    auto* armor = a_form->As<RE::TESObjectARMO>();
    if (!armor) return false;
    if (armor->HasPartOf(RE::BIPED_MODEL::BipedObjectSlot::kShield)) return false;

    if (!armor->GetPlayable()) return false;
    if ((armor->formFlags & 0x00000004) != 0) return false;

    const char* name = armor->GetName();
    if (!name || name[0] == '\0') return false;

    return true;
}

RE::Actor* ResolveActiveTargetActor() {
    std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
    if (g_manager.activeTargetActorID != 0 && g_manager.activeTargetActorID != 0x00000007 && g_manager.activeTargetActorID != 0x00000014) {
        auto* form = RE::TESForm::LookupByID(g_manager.activeTargetActorID);
        if (form) {
            auto* actor = form->As<RE::Actor>();
            if (actor && !actor->IsDead()) {
                return actor;
            }
        }
    }
    return RE::PlayerCharacter::GetSingleton();
}

bool IsItemInAnyWheelOutfit(RE::FormID a_formID) {
    std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
    for (const auto& [actorID, profile] : g_manager.actorProfiles) {
        for (const auto& wheel : profile.wheels) {
            for (const auto& slot : wheel.slots) {
                if (slot.outfit.has_value()) {
                    for (RE::FormID fID : slot.outfit->itemIDs) {
                        if (fID == a_formID) return true;
                    }
                    for (const auto& itm : slot.outfit->items) {
                        if (itm.formID == a_formID) return true;
                    }
                }
            }
        }
    }
    return false;
}

RE::TESObjectREFR* GetWardrobeContainer() {
    static std::atomic<RE::FormID> s_cachedWardrobeFormID{ 0 };
    RE::FormID cachedID = s_cachedWardrobeFormID.load(std::memory_order_relaxed);
    if (cachedID != 0) {
        auto* form = RE::TESForm::LookupByID(cachedID);
        if (form) {
            auto* refr = form->As<RE::TESObjectREFR>();
            if (refr) return refr;
        }
    }

    if (g_manager.wardrobeContainerFormID != 0) {
        auto* form = RE::TESForm::LookupByID(g_manager.wardrobeContainerFormID);
        if (form) {
            auto* refr = form->As<RE::TESObjectREFR>();
            if (refr) {
                s_cachedWardrobeFormID.store(g_manager.wardrobeContainerFormID, std::memory_order_relaxed);
                return refr;
            }
        }
    }

    auto* wardrobe = RE::TESForm::LookupByEditorID<RE::TESObjectREFR>("OutfitWheeler_WardrobeChestRef");
    if (wardrobe) {
        s_cachedWardrobeFormID.store(wardrobe->GetFormID(), std::memory_order_relaxed);
        return wardrobe;
    }

    auto* dataHandler = RE::TESDataHandler::GetSingleton();
    if (dataHandler) {
        auto* ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000002, "OutfitWheeler.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000002, "PrismaOutfitWheel.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }

        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000800, "OutfitWheeler.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000801, "OutfitWheeler.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000802, "OutfitWheeler.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000800, "PrismaOutfitWheel.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000801, "PrismaOutfitWheel.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
        ref = dataHandler->LookupForm<RE::TESObjectREFR>(0x00000802, "PrismaOutfitWheel.esp");
        if (ref) { s_cachedWardrobeFormID.store(ref->GetFormID(), std::memory_order_relaxed); return ref; }
    }

    return nullptr;
}

static int SafeValidateAndCleanExtraData(RE::ExtraDataList* a_xList) {
    if (!a_xList) return 0;
    __try {
        uintptr_t uList = reinterpret_cast<uintptr_t>(a_xList);
        if (uList < 0x10000 || uList >= 0x7FFFFFFFFFFF) return 0;

        auto* baseList = reinterpret_cast<RE::BaseExtraList*>(a_xList);
        RE::BSExtraData* node = baseList->GetData();
        int depth = 0;

        while (node && depth++ < 64) {
            uintptr_t uNode = reinterpret_cast<uintptr_t>(node);
            if (uNode < 0x10000 || uNode >= 0x7FFFFFFFFFFF) return 0;

            uintptr_t vtbl = *reinterpret_cast<uintptr_t*>(node);
            if (vtbl < 0x10000 || vtbl >= 0x7FFFFFFFFFFF) {
                // Null or invalid vtable pointer: root cause of save game crash call [rax+0x08]
                return 0;
            }

            auto type = node->GetType();
            if (static_cast<uint32_t>(type) > 0x100) {
                return 0;
            }

            node = node->next;
        }

        if (depth >= 64) return 0;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static bool HasMeaningfulContainerExtraData(RE::ExtraDataList* a_xList) {
    if (!a_xList) return false;
    __try {
        if (a_xList->HasType(RE::ExtraDataType::kEnchantment) ||
            a_xList->HasType(RE::ExtraDataType::kTextDisplayData) ||
            a_xList->HasType(RE::ExtraDataType::kUniqueID) ||
            a_xList->HasType(RE::ExtraDataType::kHealth) ||
            a_xList->HasType(RE::ExtraDataType::kCharge) ||
            a_xList->HasType(RE::ExtraDataType::kPoison)) {
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

static void SafeStripContainerWornFlags(RE::ExtraDataList* a_xList) {
    if (!a_xList) return;
    __try {
        if (a_xList->HasType(RE::ExtraDataType::kWorn)) {
            a_xList->RemoveByType(RE::ExtraDataType::kWorn);
        }
        if (a_xList->HasType(RE::ExtraDataType::kWornLeft)) {
            a_xList->RemoveByType(RE::ExtraDataType::kWornLeft);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static int SafeProbeEntryData(RE::InventoryEntryData* a_entry, RE::TESBoundObject** a_outObj, RE::BSSimpleList<RE::ExtraDataList*>** a_outExtra) {
    if (!a_entry) return 0;
    __try {
        uintptr_t uEntry = reinterpret_cast<uintptr_t>(a_entry);
        if (uEntry < 0x10000 || uEntry >= 0x7FFFFFFFFFFF) return 0;
        auto* obj = a_entry->object;
        if (!obj) return 0;
        uintptr_t uObj = reinterpret_cast<uintptr_t>(obj);
        if (uObj < 0x10000 || uObj >= 0x7FFFFFFFFFFF) return 0;
        *a_outObj = obj;
        *a_outExtra = a_entry->extraLists;
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static void DoSanitizeWardrobe(RE::InventoryChanges* invChanges) {
    if (!invChanges) return;
    __try {
        uintptr_t uList = reinterpret_cast<uintptr_t>(invChanges->entryList);
        if (uList < 0x10000 || uList >= 0x7FFFFFFFFFFF) return;

        auto* cur = invChanges->entryList->get_head();
        int count = 0;
        while (cur && count++ < 4096) {
            uintptr_t uCur = reinterpret_cast<uintptr_t>(cur);
            if (uCur < 0x10000 || uCur >= 0x7FFFFFFFFFFF) break;

            auto* entry = cur->item;
            if (entry) {
                RE::TESBoundObject* obj = nullptr;
                RE::BSSimpleList<RE::ExtraDataList*>* xLists = nullptr;
                if (SafeProbeEntryData(entry, &obj, &xLists) == 1 && xLists) {
                    uintptr_t uLists = reinterpret_cast<uintptr_t>(xLists);
                    if (uLists >= 0x10000 && uLists < 0x7FFFFFFFFFFF) {
                        auto* xCur = xLists->get_head();
                        int xCount = 0;
                        while (xCur && xCount++ < 128) {
                            uintptr_t uXCur = reinterpret_cast<uintptr_t>(xCur);
                            if (uXCur < 0x10000 || uXCur >= 0x7FFFFFFFFFFF) break;
                            auto* xList = xCur->item;
                            if (SafeValidateAndCleanExtraData(xList) == 1) {
                                SafeStripContainerWornFlags(xList);
                            }
                            xCur = xCur->next;
                        }
                    }
                }
            }
            cur = cur->next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SanitizeWardrobeContainer() {
    static std::mutex s_sanitizeMutex;
    std::lock_guard<std::mutex> lock(s_sanitizeMutex);

    auto* wardrobe = GetWardrobeContainer();
    if (!wardrobe) return;

    auto* xChanges = wardrobe->extraList.GetByType<RE::ExtraContainerChanges>();
    if (!xChanges || !xChanges->changes) return;

    DoSanitizeWardrobe(xChanges->changes);
}

std::vector<InventoryWornEntry> GetEquippedInventoryEntries(RE::Actor* a_actor) {
    std::vector<InventoryWornEntry> equipped;
    auto actor = a_actor ? a_actor : ResolveActiveTargetActor();
    if (!actor) return equipped;

    std::unordered_set<RE::FormID> bipedWornFormIDs;
    if (const auto& biped = actor->GetCurrentBiped()) {
        for (size_t i = 0; i < 42; ++i) {
            if (biped->objects[i].item) {
                bipedWornFormIDs.insert(biped->objects[i].item->GetFormID());
            }
        }
    }
    if (const auto& biped2 = actor->GetActorRuntimeData().biped) {
        for (size_t i = 0; i < 42; ++i) {
            if (biped2->objects[i].item) {
                bipedWornFormIDs.insert(biped2->objects[i].item->GetFormID());
            }
        }
    }

    auto inventory = actor->GetInventory();
    equipped.reserve(16);
    std::unordered_set<RE::FormID> addedFormIDs;

    for (const auto& [item, data] : inventory) {
        if (item && data.first > 0 && IsPureApparel(item) && data.second) {
            auto* bound = item->As<RE::TESBoundObject>();
            if (!bound) continue;

            auto* entryData = data.second.get();
            bool foundExtraWorn = false;
            if (entryData && entryData->extraLists) {
                for (auto* extraList : *entryData->extraLists) {
                    if (extraList && (extraList->HasType(RE::ExtraDataType::kWorn) || extraList->HasType(RE::ExtraDataType::kWornLeft))) {
                        InventoryWornEntry entry;
                        entry.object = bound;
                        entry.extraList = extraList;
                        equipped.push_back(entry);
                        foundExtraWorn = true;
                        addedFormIDs.insert(bound->GetFormID());
                    }
                }
            }
            if (!foundExtraWorn && (entryData->IsWorn() || bipedWornFormIDs.contains(bound->GetFormID()))) {
                InventoryWornEntry entry;
                entry.object = bound;
                entry.extraList = nullptr;
                equipped.push_back(entry);
                addedFormIDs.insert(bound->GetFormID());
            }
        }
    }

    for (RE::FormID fID : bipedWornFormIDs) {
        if (addedFormIDs.find(fID) == addedFormIDs.end()) {
            auto* form = RE::TESForm::LookupByID(fID);
            if (form && IsPureApparel(form)) {
                auto* bound = form->As<RE::TESBoundObject>();
                if (bound) {
                    InventoryWornEntry entry;
                    entry.object = bound;
                    entry.extraList = nullptr;
                    equipped.push_back(entry);
                    addedFormIDs.insert(fID);
                }
            }
        }
    }

    return equipped;
}

static const char* SafeGetExtraTextDisplayName(RE::ExtraDataList* a_xList) {
    if (!a_xList) return nullptr;
    __try {
        auto* xText = a_xList->GetExtraTextDisplayData();
        if (xText && xText->displayName.c_str() && xText->displayName.c_str()[0] != '\0') {
            return xText->displayName.c_str();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

static const char* SafeGetBoundObjectName(RE::TESBoundObject* a_boundObj) {
    if (!a_boundObj) return nullptr;
    __try {
        return a_boundObj->GetName();
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

std::string GetTrueItemDisplayName(RE::ExtraDataList* a_xList, RE::TESBoundObject* a_boundObj) {
    if (!a_boundObj) return "Apparel";
    const char* textName = SafeGetExtraTextDisplayName(a_xList);
    if (textName && textName[0] != '\0') {
        return std::string(textName);
    }
    const char* baseName = SafeGetBoundObjectName(a_boundObj);
    return (baseName && baseName[0] != '\0') ? std::string(baseName) : "Apparel";
}

std::string GetTrueItemCustomName(RE::ExtraDataList* a_xList) {
    const char* name = SafeGetExtraTextDisplayName(a_xList);
    return (name && name[0] != '\0') ? std::string(name) : "";
}

RE::EnchantmentItem* GetTrueItemEnchantment(RE::ExtraDataList* a_xList, RE::TESBoundObject* a_boundObj) {
    if (a_xList) {
        auto* xEnch = a_xList->GetByType<RE::ExtraEnchantment>();
        if (xEnch && xEnch->enchantment) {
            return xEnch->enchantment;
        }
        auto* xRef = a_xList->GetByType<RE::ExtraReferenceHandle>();
        auto ref = xRef ? xRef->GetOriginalReference() : nullptr;
        if (ref && !ref->IsDeleted()) {
            auto* refEnch = ref->extraList.GetByType<RE::ExtraEnchantment>();
            if (refEnch && refEnch->enchantment) {
                return refEnch->enchantment;
            }
        }
    }
    if (a_boundObj) {
        auto* arm = a_boundObj->As<RE::TESObjectARMO>();
        if (arm && arm->formEnchanting) {
            return arm->formEnchanting;
        }
        auto* wep = a_boundObj->As<RE::TESObjectWEAP>();
        if (wep && wep->formEnchanting) {
            return wep->formEnchanting;
        }
    }
    return nullptr;
}

bool MatchesWornEntry(const InventoryWornEntry& entry, const OutfitItem& target) {
    if (!entry.object || entry.object->GetFormID() != target.formID) return false;

    auto* boundObj = entry.object->As<RE::TESBoundObject>();
    auto* wornEnch = GetTrueItemEnchantment(entry.extraList, boundObj);
    RE::FormID wornEnchID = wornEnch ? wornEnch->GetFormID() : 0;

    if (target.enchantmentID != 0) {
        if (wornEnchID != target.enchantmentID) return false;
    } else {
        if (entry.extraList) {
            auto* xEnch = entry.extraList->GetByType<RE::ExtraEnchantment>();
            if (xEnch && xEnch->enchantment && xEnch->enchantment->GetFormID() != 0) {
                return false;
            }
        }
    }

    // ExtraUniqueID is runtime/container identity, not a stable save-game key.
    // Skyrim can regenerate it between sessions. Form, enchantment and custom
    // name remain authoritative; an exact UID is only a selection preference
    // in FindBestMatchingExtraList.

    if (!target.customName.empty()) {
        if (!entry.extraList) return false;
        std::string wornCustom = GetTrueItemCustomName(entry.extraList);
        if (wornCustom != target.customName) return false;
    }

    if (entry.extraList && SafeValidateAndCleanExtraData(entry.extraList) == 1) {
        bool entryIsLeft = entry.extraList->HasType(RE::ExtraDataType::kWornLeft);
        if (target.isWornLeft != entryIsLeft && (entry.extraList->HasType(RE::ExtraDataType::kWorn) || entryIsLeft)) {
            return false;
        }
    }

    return true;
}

static int SafeExtractExtraListsRaw(RE::BSSimpleList<RE::ExtraDataList*>* xLists, RE::ExtraDataList** outArr, int maxOut) {
    if (!xLists || !outArr || maxOut <= 0) return 0;
    int count = 0;
    __try {
        auto* cur = xLists->get_head();
        while (cur && count < maxOut) {
            uintptr_t uCur = reinterpret_cast<uintptr_t>(cur);
            if (uCur < 0x10000 || uCur >= 0x7FFFFFFFFFFF) break;
            auto* xList = cur->item;
            if (SafeValidateAndCleanExtraData(xList) == 1) {
                outArr[count++] = xList;
            }
            cur = cur->next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return count;
}

static std::vector<RE::ExtraDataList*> SafeGetExtraLists(RE::InventoryEntryData* a_entry) {
    std::vector<RE::ExtraDataList*> result;
    if (!a_entry) return result;
    RE::TESBoundObject* obj = nullptr;
    RE::BSSimpleList<RE::ExtraDataList*>* xLists = nullptr;
    if (SafeProbeEntryData(a_entry, &obj, &xLists) != 1 || !xLists) return result;
    uintptr_t uLists = reinterpret_cast<uintptr_t>(xLists);
    if (uLists < 0x10000 || uLists >= 0x7FFFFFFFFFFF) return result;

    RE::ExtraDataList* buf[128];
    int n = SafeExtractExtraListsRaw(xLists, buf, 128);
    for (int i = 0; i < n; ++i) {
        result.push_back(buf[i]);
    }
    return result;
}

RE::ExtraDataList* FindBestMatchingExtraList(RE::InventoryEntryData* entryData, const OutfitItem& target, RE::TESBoundObject* boundObj) {
    auto candLists = SafeGetExtraLists(entryData);
    if (candLists.empty()) {
        return nullptr;
    }

    RE::ExtraDataList* bestCandidate = nullptr;
    int highestScore = -1;

    for (auto* xList : candLists) {
        if (!xList || xList->HasType(RE::ExtraDataType::kWorn) || xList->HasType(RE::ExtraDataType::kWornLeft)) {
            continue;
        }

        auto* candEnch = GetTrueItemEnchantment(xList, boundObj);
        RE::FormID candEnchID = candEnch ? candEnch->GetFormID() : 0;

        if (target.enchantmentID != 0) {
            if (candEnchID != target.enchantmentID) {
                continue;
            }
        } else {
            auto* xEnch = xList->GetByType<RE::ExtraEnchantment>();
            if (xEnch && xEnch->enchantment && xEnch->enchantment->GetFormID() != 0) {
                continue;
            }
        }

        int score = 100;

        if (target.uniqueID != 0) {
            auto* xUID = xList->GetByType<RE::ExtraUniqueID>();
            if (xUID && xUID->uniqueID == target.uniqueID) {
                score += 20000;
            }
        }

        std::string candCustom = GetTrueItemCustomName(xList);
        if (!target.customName.empty()) {
            if (candCustom == target.customName) {
                score += 10000;
            } else if (candCustom.empty()) {
                score += 100;
            } else {
                continue;
            }
        } else {
            if (candCustom.empty()) {
                score += 5000;
            } else {
                score += 500;
            }
        }

        if (target.enchantmentID != 0 && candEnchID == target.enchantmentID) {
            score += 5000;
        }

        if (score > highestScore) {
            highestScore = score;
            bestCandidate = xList;
        }
    }

    if (!bestCandidate && target.enchantmentID == 0 && target.uniqueID == 0 && target.customName.empty()) {
        for (auto* xList : candLists) {
            if (xList && !xList->HasType(RE::ExtraDataType::kWorn) && !xList->HasType(RE::ExtraDataType::kWornLeft)) {
                auto* xEnch = xList->GetByType<RE::ExtraEnchantment>();
                if (!xEnch || !xEnch->enchantment || xEnch->enchantment->GetFormID() == 0) {
                    return xList;
                }
            }
        }
    }

    return bestCandidate;
}

static bool RequiresSpecificExtraList(const OutfitItem& target, RE::TESBoundObject* boundObj) {
    // Unique IDs may be regenerated after loading a save, so UID alone must
    // not prevent a stable form/enchantment/name fallback.
    if (!target.customName.empty()) return true;
    if (target.enchantmentID == 0) return false;
    auto* baseEnchantment = GetTrueItemEnchantment(nullptr, boundObj);
    return !baseEnchantment || baseEnchantment->GetFormID() != target.enchantmentID;
}

static void InvokeRemoveItem(RE::TESObjectREFR* a_container, RE::TESBoundObject* a_obj, int32_t a_count, RE::ExtraDataList* a_xList, RE::TESObjectREFR* a_target) {
    a_container->RemoveItem(a_obj, a_count, RE::ITEM_REMOVE_REASON::kStoreInContainer, a_xList, a_target);
}

static void SafeRemoveItem(RE::TESObjectREFR* a_container, RE::TESBoundObject* a_obj, int32_t a_count, RE::ExtraDataList* a_xList, RE::TESObjectREFR* a_target) {
    if (!a_container || !a_obj) return;
    __try {
        InvokeRemoveItem(a_container, a_obj, a_count, a_xList, a_target);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
            InvokeRemoveItem(a_container, a_obj, a_count, nullptr, a_target);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

static void SafeEquipObject(RE::ActorEquipManager* a_equipManager, RE::Actor* a_actor, RE::TESBoundObject* a_obj, RE::ExtraDataList* a_xList, const RE::BGSEquipSlot* a_slot = nullptr) {
    if (!a_equipManager || !a_actor || !a_obj) return;
    __try {
        a_equipManager->EquipObject(a_actor, a_obj, a_xList, 1, a_slot, false, false, true, true);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
            a_equipManager->EquipObject(a_actor, a_obj, nullptr, 1, a_slot, false, false, true, true);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

static void SafeUnequipObject(RE::ActorEquipManager* a_equipManager, RE::Actor* a_actor, RE::TESBoundObject* a_obj, RE::ExtraDataList* a_xList) {
    if (!a_equipManager || !a_actor || !a_obj) return;
    __try {
        a_equipManager->UnequipObject(a_actor, a_obj, a_xList, 1, nullptr, false, false, true, true);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
            a_equipManager->UnequipObject(a_actor, a_obj, nullptr, 1, nullptr, false, false, true, true);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

void AutoStashInactiveSlotItems(RE::Actor* a_actor, const std::unordered_set<RE::FormID>* a_knownWornIDs, bool a_force) {
    if (!a_force && !g_autoStashEnabled) return;
    auto* targetActor = a_actor ? a_actor : ResolveActiveTargetActor();
    if (!targetActor || !targetActor->Is3DLoaded() || targetActor->IsDead()) return;

    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;

    auto* wardrobe = GetWardrobeContainer();
    if (!wardrobe) return;

    std::unordered_set<RE::FormID> uniqueRegisteredIDs;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        RE::FormID canonicalID = (targetActor == RE::PlayerCharacter::GetSingleton()) ? 0x00000007 : targetActor->GetFormID();
        const auto& profile = g_manager.GetProfile(canonicalID);
        for (const auto& wheel : profile.wheels) {
            for (const auto& slot : wheel.slots) {
                if (slot.outfit.has_value()) {
                    for (RE::FormID fID : slot.outfit->itemIDs) {
                        if (fID != 0) uniqueRegisteredIDs.insert(fID);
                    }
                    for (const auto& itm : slot.outfit->items) {
                        if (itm.formID != 0) uniqueRegisteredIDs.insert(itm.formID);
                    }
                }
            }
        }
    }

    if (uniqueRegisteredIDs.empty()) return;

    std::unordered_set<RE::FormID> currentlyWornIDs;
    if (a_knownWornIDs) {
        currentlyWornIDs = *a_knownWornIDs;
    } else {
        auto currentlyWorn = GetEquippedInventoryEntries(targetActor);
        for (const auto& entry : currentlyWorn) {
            if (entry.object) {
                currentlyWornIDs.insert(entry.object->GetFormID());
            }
        }
    }

    auto actorInv = targetActor->GetInventory();
    for (RE::FormID fID : uniqueRegisteredIDs) {
        if (currentlyWornIDs.find(fID) == currentlyWornIDs.end()) {
            auto* form = RE::TESForm::LookupByID(fID);
            if (form && IsPureApparel(form)) {
                auto* boundObj = form->As<RE::TESBoundObject>();
                if (boundObj) {
                    auto it = actorInv.find(boundObj);
                    if (it != actorInv.end() && it->second.first > 0) {
                        int32_t count = it->second.first;
                        if (it->second.second) {
                            auto xLists = SafeGetExtraLists(it->second.second.get());
                            for (auto* xList : xLists) {
                                if (xList && HasMeaningfulContainerExtraData(xList)) {
                                    SafeStripContainerWornFlags(xList);
                                    SafeRemoveItem(targetActor, boundObj, 1, xList, wardrobe);
                                    count--;
                                    if (count <= 0) break;
                                }
                            }
                        }
                        if (count > 0) {
                            SafeRemoveItem(targetActor, boundObj, count, nullptr, wardrobe);
                        }
                    }
                }
            }
        }
    }
    SanitizeWardrobeContainer();
}

void PerformOutfitSwap(RE::Actor* targetActor, RE::ActorEquipManager* equipManager, const std::vector<OutfitItem>& targetItems) {
    if (!targetActor || !equipManager || !targetActor->Is3DLoaded() || targetActor->IsDead()) return;

    auto actorState = targetActor->AsActorState();
    if (actorState && (actorState->IsBleedingOut() || targetActor->IsInKillMove())) {
        return;
    }

    if (!targetActor->IsPlayerRef()) {
        auto* base = targetActor->GetActorBase();
        auto npcKw = RE::TESForm::LookupByEditorID<RE::BGSKeyword>("ActorTypeNPC");
        if (base && npcKw && !base->HasKeyword(npcKw) && !targetActor->HasKeyword(npcKw)) {
            return;
        }
        SuppressUniqueNPCDefaultOutfit(targetActor);
    }

    auto* wardrobe = GetWardrobeContainer();
    auto* player = RE::PlayerCharacter::GetSingleton();

    std::vector<OutfitItem> targetList;
    std::unordered_set<RE::FormID> targetFormIDs;
    targetList.reserve(targetItems.size());
    targetFormIDs.reserve(targetItems.size());

    for (const auto& itm : targetItems) {
        auto* form = RE::TESForm::LookupByID(itm.formID);
        if (form && IsPureApparel(form)) {
            targetList.push_back(itm);
            targetFormIDs.insert(itm.formID);
        }
    }

    auto currentlyWornEntries = GetEquippedInventoryEntries(targetActor);

    std::unordered_set<RE::FormID> registeredWheelIDs;
    if (g_autoStashEnabled && wardrobe) {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        RE::FormID canonicalID = (targetActor == player) ? 0x00000007 : targetActor->GetFormID();
        const auto& profile = g_manager.GetProfile(canonicalID);
        for (const auto& wheel : profile.wheels) {
            for (const auto& slot : wheel.slots) {
                if (slot.outfit.has_value()) {
                    for (RE::FormID fID : slot.outfit->itemIDs) {
                        if (fID != 0) registeredWheelIDs.insert(fID);
                    }
                    for (const auto& itm : slot.outfit->items) {
                        if (itm.formID != 0) registeredWheelIDs.insert(itm.formID);
                    }
                }
            }
        }
    }

    std::vector<bool> targetAlreadyWorn(targetList.size(), false);
    for (const auto& entry : currentlyWornEntries) {
        if (!entry.object || !IsPureApparel(entry.object)) continue;

        bool shouldKeep = false;
        for (size_t ti = 0; ti < targetList.size(); ++ti) {
            if (!targetAlreadyWorn[ti] && MatchesWornEntry(entry, targetList[ti])) {
                targetAlreadyWorn[ti] = true;
                shouldKeep = true;
                break;
            }
        }

        if (!shouldKeep) {
            auto* bound = entry.object->As<RE::TESBoundObject>();
            if (bound) {
                SafeUnequipObject(equipManager, targetActor, bound, entry.extraList);
            }
        }
    }

    if (wardrobe) {
        auto targetInv = targetActor->GetInventory();
        auto wardrobeInv = wardrobe->GetInventory();
        std::unordered_set<RE::TESBoundObject*> mutatedWardrobe;
        for (size_t ti = 0; ti < targetList.size(); ++ti) {
            if (targetAlreadyWorn[ti]) continue;
            const auto& itm = targetList[ti];
            auto* form = RE::TESForm::LookupByID(itm.formID);
            if (!form || !IsPureApparel(form)) continue;
            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) continue;

            auto targetIt = targetInv.find(boundObj);
            bool targetHasDesired = targetIt != targetInv.end() && targetIt->second.first > 0;
            if (targetHasDesired && RequiresSpecificExtraList(itm, boundObj)) {
                targetHasDesired = FindBestMatchingExtraList(targetIt->second.second.get(), itm, boundObj) != nullptr;
            }
            if (targetHasDesired) continue;

            if (mutatedWardrobe.contains(boundObj)) {
                wardrobeInv = wardrobe->GetInventory();
            }
            auto it = wardrobeInv.find(boundObj);
            if (it != wardrobeInv.end() && it->second.first > 0) {
                RE::ExtraDataList* xList = FindBestMatchingExtraList(it->second.second.get(), itm, boundObj);
                if (!xList && RequiresSpecificExtraList(itm, boundObj)) {
                    if (itm.enchantmentID != 0) {
                        auto* baseEnch = GetTrueItemEnchantment(nullptr, boundObj);
                        if (!baseEnch || baseEnch->GetFormID() != itm.enchantmentID) {
                            continue;
                        }
                    }
                }
                SafeRemoveItem(wardrobe, boundObj, 1, xList, targetActor);
                it->second.first--;
                mutatedWardrobe.insert(boundObj);
            }
        }
    }

    if (targetActor != player && player) {
        auto playerInv = player->GetInventory();
        auto targetInv = targetActor->GetInventory();
        std::unordered_set<RE::TESBoundObject*> mutatedPlayer;
        for (size_t ti = 0; ti < targetList.size(); ++ti) {
            if (targetAlreadyWorn[ti]) continue;
            const auto& itm = targetList[ti];
            auto* form = RE::TESForm::LookupByID(itm.formID);
            if (!form || !IsPureApparel(form)) continue;
            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) continue;

            auto targetIt = targetInv.find(boundObj);
            bool targetHasDesiredItem = targetIt != targetInv.end() && targetIt->second.first > 0;
            if (targetHasDesiredItem && RequiresSpecificExtraList(itm, boundObj)) {
                targetHasDesiredItem = FindBestMatchingExtraList(targetIt->second.second.get(), itm, boundObj) != nullptr;
            }
            if (!targetHasDesiredItem) {
                if (mutatedPlayer.contains(boundObj)) {
                    playerInv = player->GetInventory();
                }
                auto playerIt = playerInv.find(boundObj);
                if (playerIt != playerInv.end() && playerIt->second.first > 0) {
                    RE::ExtraDataList* xList = FindBestMatchingExtraList(playerIt->second.second.get(), itm, boundObj);
                    if (!xList && RequiresSpecificExtraList(itm, boundObj)) continue;
                    SafeRemoveItem(player, boundObj, 1, xList, targetActor);
                    playerIt->second.first--;
                    mutatedPlayer.insert(boundObj);
                }
            }
        }
    }

    auto freshInventory = targetActor->GetInventory();
    for (size_t ti = 0; ti < targetList.size(); ++ti) {
        if (targetAlreadyWorn[ti]) continue;
        const auto& itm = targetList[ti];
        auto* form = RE::TESForm::LookupByID(itm.formID);
        if (!form || !IsPureApparel(form)) continue;

        auto* boundObj = form->As<RE::TESBoundObject>();
        if (!boundObj) continue;

        auto it = freshInventory.find(boundObj);
        if (it != freshInventory.end() && it->second.first > 0) {
            auto* entryData = it->second.second.get();
            RE::ExtraDataList* targetExtra = FindBestMatchingExtraList(entryData, itm, boundObj);
            if (itm.enchantmentID != 0 && !targetExtra) {
                auto* baseEnch = GetTrueItemEnchantment(nullptr, boundObj);
                if (!baseEnch || baseEnch->GetFormID() != itm.enchantmentID) {
                    SKSE::log::warn("PerformOutfitSwap: Custom enchanted item {:08X} (ench {:08X}) not found with extra data, equipping base instance", itm.formID, itm.enchantmentID);
                }
            }
            const RE::BGSEquipSlot* targetSlot = nullptr;
            if (itm.isWornLeft) {
                targetSlot = RE::TESForm::LookupByID<RE::BGSEquipSlot>(0x00013F43);
            }
            SafeEquipObject(equipManager, targetActor, boundObj, targetExtra, targetSlot);
        }
    }

    std::unordered_set<RE::FormID> finalWornIDs;
    for (const auto& entry : currentlyWornEntries) {
        if (!entry.object || !IsPureApparel(entry.object)) continue;
        bool shouldKeep = false;
        for (const auto& targetItem : targetList) {
            if (MatchesWornEntry(entry, targetItem)) {
                shouldKeep = true;
                break;
            }
        }
        if (shouldKeep) {
            finalWornIDs.insert(entry.object->GetFormID());
        }
    }
    for (const auto& itm : targetList) {
        if (itm.formID != 0) {
            finalWornIDs.insert(itm.formID);
        }
    }

    AutoStashInactiveSlotItems(targetActor, &finalWornIDs);
}

void PerformAddonOverlayEquip(RE::Actor* targetActor, RE::ActorEquipManager* equipManager, const std::vector<OutfitItem>& targetItems) {
    if (!targetActor || !equipManager || !targetActor->Is3DLoaded() || targetActor->IsDead()) return;

    auto actorState = targetActor->AsActorState();
    if (actorState && (actorState->IsBleedingOut() || targetActor->IsInKillMove())) {
        return;
    }

    auto* wardrobe = GetWardrobeContainer();
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto currentlyWornEntries = GetEquippedInventoryEntries(targetActor);
    std::vector<bool> targetAlreadyWorn(targetItems.size(), false);
    for (const auto& entry : currentlyWornEntries) {
        if (!entry.object || !IsPureApparel(entry.object)) continue;
        for (size_t ti = 0; ti < targetItems.size(); ++ti) {
            if (!targetAlreadyWorn[ti] && MatchesWornEntry(entry, targetItems[ti])) {
                targetAlreadyWorn[ti] = true;
                break;
            }
        }
    }

    if (wardrobe) {
        auto targetInv = targetActor->GetInventory();
        auto wardrobeInv = wardrobe->GetInventory();
        std::unordered_set<RE::TESBoundObject*> mutatedWardrobe;
        for (size_t ti = 0; ti < targetItems.size(); ++ti) {
            if (targetAlreadyWorn[ti]) continue;
            const auto& itm = targetItems[ti];
            auto* form = RE::TESForm::LookupByID(itm.formID);
            if (!form || !IsPureApparel(form)) continue;
            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) continue;

            auto targetIt = targetInv.find(boundObj);
            bool targetHasDesired = targetIt != targetInv.end() && targetIt->second.first > 0;
            if (targetHasDesired && RequiresSpecificExtraList(itm, boundObj)) {
                targetHasDesired = FindBestMatchingExtraList(targetIt->second.second.get(), itm, boundObj) != nullptr;
            }
            if (targetHasDesired) continue;

            if (mutatedWardrobe.contains(boundObj)) {
                wardrobeInv = wardrobe->GetInventory();
            }
            auto it = wardrobeInv.find(boundObj);
            if (it != wardrobeInv.end() && it->second.first > 0) {
                RE::ExtraDataList* xList = FindBestMatchingExtraList(it->second.second.get(), itm, boundObj);
                if (!xList && RequiresSpecificExtraList(itm, boundObj)) {
                    if (itm.enchantmentID != 0) {
                        auto* baseEnch = GetTrueItemEnchantment(nullptr, boundObj);
                        if (!baseEnch || baseEnch->GetFormID() != itm.enchantmentID) {
                            continue;
                        }
                    }
                }
                SafeRemoveItem(wardrobe, boundObj, 1, xList, targetActor);
                it->second.first--;
                mutatedWardrobe.insert(boundObj);
            }
        }
    }

    if (targetActor != player && player) {
        auto playerInv = player->GetInventory();
        auto targetInv = targetActor->GetInventory();
        std::unordered_set<RE::TESBoundObject*> mutatedPlayer;
        for (size_t ti = 0; ti < targetItems.size(); ++ti) {
            if (targetAlreadyWorn[ti]) continue;
            const auto& itm = targetItems[ti];
            auto* form = RE::TESForm::LookupByID(itm.formID);
            if (!form || !IsPureApparel(form)) continue;
            auto* boundObj = form->As<RE::TESBoundObject>();
            if (!boundObj) continue;

            auto targetIt = targetInv.find(boundObj);
            bool targetHasDesired = targetIt != targetInv.end() && targetIt->second.first > 0;
            if (targetHasDesired && RequiresSpecificExtraList(itm, boundObj)) {
                targetHasDesired = FindBestMatchingExtraList(targetIt->second.second.get(), itm, boundObj) != nullptr;
            }
            if (!targetHasDesired) {
                if (mutatedPlayer.contains(boundObj)) {
                    playerInv = player->GetInventory();
                }
                auto playerIt = playerInv.find(boundObj);
                if (playerIt != playerInv.end() && playerIt->second.first > 0) {
                    RE::ExtraDataList* xList = FindBestMatchingExtraList(playerIt->second.second.get(), itm, boundObj);
                    if (!xList && RequiresSpecificExtraList(itm, boundObj)) continue;
                    SafeRemoveItem(player, boundObj, 1, xList, targetActor);
                    playerIt->second.first--;
                    mutatedPlayer.insert(boundObj);
                }
            }
        }
    }

    auto freshInventory = targetActor->GetInventory();
    for (size_t ti = 0; ti < targetItems.size(); ++ti) {
        if (targetAlreadyWorn[ti]) continue;
        const auto& itm = targetItems[ti];
        auto* form = RE::TESForm::LookupByID(itm.formID);
        if (!form || !IsPureApparel(form)) continue;

        auto* boundObj = form->As<RE::TESBoundObject>();
        if (!boundObj) continue;

        auto it = freshInventory.find(boundObj);
        if (it != freshInventory.end() && it->second.first > 0) {
            auto* entryData = it->second.second.get();
            RE::ExtraDataList* targetExtra = FindBestMatchingExtraList(entryData, itm, boundObj);
            if (itm.enchantmentID != 0 && !targetExtra) {
                auto* baseEnch = GetTrueItemEnchantment(nullptr, boundObj);
                if (!baseEnch || baseEnch->GetFormID() != itm.enchantmentID) {
                    SKSE::log::warn("PerformAddonOverlayEquip: Custom enchanted item {:08X} not found with extra data, equipping base instance", itm.formID);
                }
            }
            const RE::BGSEquipSlot* targetSlot = nullptr;
            if (itm.isWornLeft) {
                targetSlot = RE::TESForm::LookupByID<RE::BGSEquipSlot>(0x00013F43);
            }
            SafeEquipObject(equipManager, targetActor, boundObj, targetExtra, targetSlot);
        }
    }

    std::unordered_set<RE::FormID> knownWornIDs;
    for (const auto& entry : currentlyWornEntries) {
        if (entry.object) knownWornIDs.insert(entry.object->GetFormID());
    }
    for (const auto& itm : targetItems) {
        if (itm.formID != 0) knownWornIDs.insert(itm.formID);
    }
    AutoStashInactiveSlotItems(targetActor, &knownWornIDs);
}

void PerformOutfitSwap(RE::Actor* targetActor, RE::ActorEquipManager* equipManager, const std::vector<RE::FormID>& targetItemIDs) {
    std::vector<OutfitItem> converted;
    converted.reserve(targetItemIDs.size());
    for (auto fID : targetItemIDs) {
        OutfitItem itm;
        itm.formID = fID;
        converted.push_back(itm);
    }
    PerformOutfitSwap(targetActor, equipManager, converted);
}

void SaveOutfitToSlotImpl(size_t wheelIdx, size_t slotIdx) {
    auto targetActor = ResolveActiveTargetActor();
    auto equipped = GetEquippedInventoryEntries(targetActor);
    if (equipped.empty()) {
        RE::DebugNotification("No equipped armor/clothing to save!");
        return;
    }

    std::string savedName = "Outfit";
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        auto& wheels = g_manager.GetActiveWheels();
        if (wheelIdx >= wheels.size()) return;
        if (slotIdx >= wheels[wheelIdx].slots.size()) return;

        Outfit outfit;
        if (wheels[wheelIdx].slots[slotIdx].outfit.has_value()) {
            outfit = *wheels[wheelIdx].slots[slotIdx].outfit;
        } else {
            outfit.name = "Outfit " + std::to_string(slotIdx + 1);
            outfit.contextTag = "";
            outfit.icon = "";
            outfit.preferenceStars = 3;
            outfit.controlState = ControlState::Normal;
            outfit.usageCount = 0;
            outfit.lastWornTimestamp = 0;
        }

        outfit.itemIDs.clear();
        outfit.items.clear();
        outfit.itemIDs.reserve(equipped.size());
        outfit.items.reserve(equipped.size());

        bool hasLeftRing = false;
        bool hasRightRing = false;
        for (const auto& entry : equipped) {
            if (entry.object && IsPureApparel(entry.object)) {
                OutfitItem itm;
                itm.formID = entry.object->GetFormID();

                bool isRing = false;
                if (auto* arm = entry.object ? entry.object->As<RE::TESObjectARMO>() : nullptr) {
                    if (arm->HasPartOf(RE::BIPED_MODEL::BipedObjectSlot::kRing)) {
                        isRing = true;
                    }
                }

                if (entry.extraList) {
                    if (entry.extraList->HasType(RE::ExtraDataType::kWornLeft)) {
                        itm.isWornLeft = true;
                    }

                    auto* xUID = entry.extraList->GetByType<RE::ExtraUniqueID>();
                    if (xUID) {
                        itm.uniqueID = xUID->uniqueID;
                    }

                    auto* bound = entry.object ? entry.object->As<RE::TESBoundObject>() : nullptr;
                    auto* ench = GetTrueItemEnchantment(entry.extraList, bound);
                    if (ench) {
                        itm.enchantmentID = ench->GetFormID();
                    }

                    itm.customName = GetTrueItemCustomName(entry.extraList);
                }

                if (isRing) {
                    if (itm.isWornLeft) {
                        hasLeftRing = true;
                    } else if (hasRightRing && !hasLeftRing) {
                        itm.isWornLeft = true;
                        hasLeftRing = true;
                    } else {
                        hasRightRing = true;
                    }
                }

                if (itm.enchantmentID == 0 && entry.object) {
                    auto* bound = entry.object->As<RE::TESBoundObject>();
                    auto* ench = GetTrueItemEnchantment(nullptr, bound);
                    if (ench) {
                        itm.enchantmentID = ench->GetFormID();
                    }
                }

                if (entry.object) {
                    if (auto* bound = entry.object->As<RE::TESBoundObject>()) {
                        OutfitWheeler::Thumbnail::ItemThumbnailService::GetSingleton().QueueItem(bound);
                    }
                }

                outfit.items.push_back(itm);
                outfit.itemIDs.push_back(itm.formID);
            }
        }

        wheels[wheelIdx].slots[slotIdx].outfit = outfit;
        savedName = outfit.name;
        SaveDataInternal();
    }

    RE::DebugNotification(("Saved " + savedName).c_str());
}

void EquipSlotImpl(size_t wheelIdx, size_t slotIdx) {
    uint64_t now = GetTickCount64();
    if (now - g_lastEquipTimestamp.load(std::memory_order_relaxed) < 250) {
        return;
    }
    g_lastEquipTimestamp.store(now, std::memory_order_relaxed);

    Outfit targetOutfit;
    bool found = false;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        const auto& wheels = g_manager.GetActiveWheels();
        if (wheelIdx < wheels.size() && slotIdx < wheels[wheelIdx].slots.size()) {
            if (wheels[wheelIdx].slots[slotIdx].outfit.has_value()) {
                targetOutfit = *wheels[wheelIdx].slots[slotIdx].outfit;
                found = true;
            }
        }
    }

    if (!found) return;

    auto targetActor = ResolveActiveTargetActor();
    auto equipManager = RE::ActorEquipManager::GetSingleton();
    if (!targetActor || !equipManager) return;

    RE::FormID targetActorID = (targetActor == RE::PlayerCharacter::GetSingleton()) ? 0x00000007 : targetActor->GetFormID();

    std::vector<OutfitItem> targetItems;
    if (!targetOutfit.items.empty()) {
        targetItems = targetOutfit.items;
    } else {
        for (auto fID : targetOutfit.itemIDs) {
            OutfitItem itm;
            itm.formID = fID;
            targetItems.push_back(itm);
        }
    }

    if (targetItems.empty()) return;

    auto currentlyWornEntries = GetEquippedInventoryEntries(targetActor);

    if (targetOutfit.isAddon) {
        size_t addonMatches = 0;
        std::vector<bool> consumed(currentlyWornEntries.size(), false);
        for (const auto& itm : targetItems) {
            for (size_t i = 0; i < currentlyWornEntries.size(); ++i) {
                if (!consumed[i] && MatchesWornEntry(currentlyWornEntries[i], itm)) {
                    consumed[i] = true;
                    addonMatches++;
                    break;
                }
            }
        }

        bool allAddonWorn = (addonMatches == targetItems.size());

        if (allAddonWorn) {
            std::unordered_set<RE::FormID> knownWornIDs;
            std::vector<bool> unequipConsumed(targetItems.size(), false);
            for (const auto& entry : currentlyWornEntries) {
                if (!entry.object || !IsPureApparel(entry.object)) continue;
                bool isTargetAddonItem = false;
                for (size_t ti = 0; ti < targetItems.size(); ++ti) {
                    if (!unequipConsumed[ti] && MatchesWornEntry(entry, targetItems[ti])) {
                        unequipConsumed[ti] = true;
                        isTargetAddonItem = true;
                        auto* bound = entry.object->As<RE::TESBoundObject>();
                        if (bound) {
                            SafeUnequipObject(equipManager, targetActor, bound, entry.extraList);
                        }
                        break;
                    }
                }
                if (!isTargetAddonItem) {
                    knownWornIDs.insert(entry.object->GetFormID());
                }
            }
            AutoStashInactiveSlotItems(targetActor, &knownWornIDs);
            RE::DebugNotification(("Unequipped Addon " + targetOutfit.name).c_str());
        } else {
            PerformAddonOverlayEquip(targetActor, equipManager, targetItems);
            RE::DebugNotification(("Equipped Addon " + targetOutfit.name).c_str());
        }
        return;
    }

    size_t regularMatches = 0;
    std::vector<bool> regularConsumed(currentlyWornEntries.size(), false);
    for (const auto& itm : targetItems) {
        for (size_t i = 0; i < currentlyWornEntries.size(); ++i) {
            if (!regularConsumed[i] && MatchesWornEntry(currentlyWornEntries[i], itm)) {
                regularConsumed[i] = true;
                regularMatches++;
                break;
            }
        }
    }

    std::string clickedOutfitID = std::to_string(wheelIdx) + "_" + std::to_string(slotIdx);
    bool isCurrentlyActive = (AdaptiveWardrobeManager::GetSingleton()->GetCurrentOutfitID(targetActorID) == clickedOutfitID && regularMatches > 0);
    bool allRegularWorn = (!targetItems.empty() && (regularMatches == targetItems.size() || isCurrentlyActive));
    if (allRegularWorn) {
        std::unordered_set<RE::FormID> knownWornIDs;
        std::vector<bool> unequipConsumed(targetItems.size(), false);
        for (const auto& entry : currentlyWornEntries) {
            if (!entry.object || !IsPureApparel(entry.object)) continue;
            bool unequippedThis = false;
            for (size_t ti = 0; ti < targetItems.size(); ++ti) {
                if (!unequipConsumed[ti] && MatchesWornEntry(entry, targetItems[ti])) {
                    unequipConsumed[ti] = true;
                    unequippedThis = true;
                    auto* bound = entry.object->As<RE::TESBoundObject>();
                    if (bound) {
                        SafeUnequipObject(equipManager, targetActor, bound, entry.extraList);
                    }
                    break;
                }
            }
            if (!unequippedThis) {
                knownWornIDs.insert(entry.object->GetFormID());
            }
        }
        const bool isPlayerActor = (targetActor == RE::PlayerCharacter::GetSingleton());
        if (!isPlayerActor) {
            RestoreUniqueNPCDefaultOutfit(targetActor);
        }
        ContextFlags curCtx = ExecutionQueue::GetSingleton()->GatherActorContext(targetActor, isPlayerActor);
        AdaptiveWardrobeManager::GetSingleton()->SetCurrentOutfitID(targetActorID, "");
        AdaptiveWardrobeManager::GetSingleton()->SetManualOverride(targetActorID, curCtx);
        AutoStashInactiveSlotItems(targetActor, &knownWornIDs);
        RE::DebugNotification(("Unequipped " + targetOutfit.name).c_str());
        return;
    }

    AdaptiveWardrobeManager::GetSingleton()->RecordOutfitEquipped(targetActorID, clickedOutfitID, 0);
    PerformOutfitSwap(targetActor, equipManager, targetItems);
    RE::DebugNotification(("Equipped " + targetOutfit.name).c_str());
}

void RetrieveAllOutfitsToPlayer() {
    auto targetActor = ResolveActiveTargetActor();
    auto* wardrobe = GetWardrobeContainer();
    if (!targetActor || !wardrobe) return;

    auto wardrobeInv = wardrobe->GetInventory();
    for (const auto& [item, data] : wardrobeInv) {
        if (item && data.first > 0) {
            SafeRemoveItem(wardrobe, item, data.first, nullptr, targetActor);
        }
    }

    RE::DebugNotification("All outfits retrieved to character inventory!");
}

void StashAllOutfitsToWardrobe() {
    auto targetActor = ResolveActiveTargetActor();
    if (!targetActor) return;
    AutoStashInactiveSlotItems(targetActor, nullptr, true);
    RE::DebugNotification("All inactive outfits stored in wardrobe!");
}

void StashSlotOutfit(size_t wheelIdx, size_t slotIdx) {
    auto targetActor = ResolveActiveTargetActor();
    auto equipManager = RE::ActorEquipManager::GetSingleton();
    auto* wardrobe = GetWardrobeContainer();
    if (!targetActor || !equipManager || !wardrobe) return;

    std::vector<OutfitItem> slotOutfitItems;
    std::string outfitName = "Outfit";
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        const auto& wheels = g_manager.GetActiveWheels();
        if (wheelIdx < wheels.size() && slotIdx < wheels[wheelIdx].slots.size()) {
            if (wheels[wheelIdx].slots[slotIdx].outfit.has_value()) {
                const auto& o = *wheels[wheelIdx].slots[slotIdx].outfit;
                outfitName = o.name;
                slotOutfitItems = o.items;
                if (slotOutfitItems.empty() && !o.itemIDs.empty()) {
                    for (const auto& fID : o.itemIDs) {
                        OutfitItem itm;
                        itm.formID = fID;
                        slotOutfitItems.push_back(itm);
                    }
                }
            }
        }
    }
    if (slotOutfitItems.empty()) return;

    auto currentlyWorn = GetEquippedInventoryEntries(targetActor);
    for (const auto& targetItem : slotOutfitItems) {
        for (const auto& entry : currentlyWorn) {
            if (entry.object && IsPureApparel(entry.object) && MatchesWornEntry(entry, targetItem)) {
                auto* bound = entry.object->As<RE::TESBoundObject>();
                if (bound) {
                    SafeUnequipObject(equipManager, targetActor, bound, entry.extraList);
                    break;
                }
            }
        }
        auto* form = RE::TESForm::LookupByID(targetItem.formID);
        if (form && IsPureApparel(form)) {
            auto* bound = form->As<RE::TESBoundObject>();
            if (bound) {
                auto actorInv = targetActor->GetInventory();
                auto it = actorInv.find(bound);
                if (it != actorInv.end() && it->second.first > 0) {
                    RE::ExtraDataList* xList = FindBestMatchingExtraList(it->second.second.get(), targetItem, bound);
                    if (!xList && RequiresSpecificExtraList(targetItem, bound)) continue;
                    if (xList) {
                        SafeStripContainerWornFlags(xList);
                        if (!HasMeaningfulContainerExtraData(xList) || SafeValidateAndCleanExtraData(xList) != 1) {
                            xList = nullptr;
                        }
                    }
                    SafeRemoveItem(targetActor, bound, 1, xList, wardrobe);
                }
            }
        }
    }
    SanitizeWardrobeContainer();

    RE::DebugNotification(("Stored " + outfitName + " in wardrobe!").c_str());
}

void RetrieveSlotOutfit(size_t wheelIdx, size_t slotIdx) {
    auto targetActor = ResolveActiveTargetActor();
    auto* wardrobe = GetWardrobeContainer();
    if (!targetActor || !wardrobe) return;

    std::vector<OutfitItem> slotOutfitItems;
    std::string outfitName = "Outfit";
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        const auto& wheels = g_manager.GetActiveWheels();
        if (wheelIdx < wheels.size() && slotIdx < wheels[wheelIdx].slots.size()) {
            if (wheels[wheelIdx].slots[slotIdx].outfit.has_value()) {
                const auto& o = *wheels[wheelIdx].slots[slotIdx].outfit;
                outfitName = o.name;
                slotOutfitItems = o.items;
                if (slotOutfitItems.empty() && !o.itemIDs.empty()) {
                    for (const auto& fID : o.itemIDs) {
                        OutfitItem itm;
                        itm.formID = fID;
                        slotOutfitItems.push_back(itm);
                    }
                }
            }
        }
    }
    if (slotOutfitItems.empty()) return;

    for (const auto& targetItem : slotOutfitItems) {
        auto* form = RE::TESForm::LookupByID(targetItem.formID);
        if (form && IsPureApparel(form)) {
            auto* bound = form->As<RE::TESBoundObject>();
            if (bound) {
                auto wardrobeInv = wardrobe->GetInventory();
                auto it = wardrobeInv.find(bound);
                if (it != wardrobeInv.end() && it->second.first > 0) {
                    RE::ExtraDataList* xList = FindBestMatchingExtraList(it->second.second.get(), targetItem, bound);
                    if (!xList && RequiresSpecificExtraList(targetItem, bound)) continue;
                    SafeRemoveItem(wardrobe, bound, 1, xList, targetActor);
                }
            }
        }
    }

    RE::DebugNotification(("Retrieved " + outfitName + " to inventory!").c_str());
}

void StashWheelOutfits(size_t wheelIdx) {
    auto targetActor = ResolveActiveTargetActor();
    auto equipManager = RE::ActorEquipManager::GetSingleton();
    auto* wardrobe = GetWardrobeContainer();
    if (!targetActor || !equipManager || !wardrobe) return;

    std::vector<OutfitItem> wheelItems;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        const auto& wheels = g_manager.GetActiveWheels();
        if (wheelIdx < wheels.size()) {
            for (const auto& slot : wheels[wheelIdx].slots) {
                if (slot.outfit.has_value()) {
                    if (!slot.outfit->items.empty()) {
                        for (const auto& itm : slot.outfit->items) {
                            wheelItems.push_back(itm);
                        }
                    } else {
                        for (RE::FormID fID : slot.outfit->itemIDs) {
                            OutfitItem itm;
                            itm.formID = fID;
                            wheelItems.push_back(itm);
                        }
                    }
                }
            }
        }
    }
    if (wheelItems.empty()) return;

    auto currentlyWorn = GetEquippedInventoryEntries(targetActor);
    for (const auto& targetItem : wheelItems) {
        bool isWorn = false;
        for (const auto& entry : currentlyWorn) {
            if (entry.object && MatchesWornEntry(entry, targetItem)) {
                isWorn = true;
                break;
            }
        }
        if (!isWorn) {
            auto* form = RE::TESForm::LookupByID(targetItem.formID);
            if (form && IsPureApparel(form)) {
                auto* boundObj = form->As<RE::TESBoundObject>();
                if (boundObj) {
                    auto actorInv = targetActor->GetInventory();
                    auto it = actorInv.find(boundObj);
                    if (it != actorInv.end() && it->second.first > 0) {
                        RE::ExtraDataList* xList = FindBestMatchingExtraList(it->second.second.get(), targetItem, boundObj);
                        if (!xList && RequiresSpecificExtraList(targetItem, boundObj)) continue;
                        if (xList) {
                            SafeStripContainerWornFlags(xList);
                            if (!HasMeaningfulContainerExtraData(xList) || SafeValidateAndCleanExtraData(xList) != 1) {
                                xList = nullptr;
                            }
                        }
                        SafeRemoveItem(targetActor, boundObj, 1, xList, wardrobe);
                    }
                }
            }
        }
    }
    SanitizeWardrobeContainer();

    RE::DebugNotification("Wheel outfits stored in wardrobe!");
}

void RetrieveWheelOutfits(size_t wheelIdx) {
    auto targetActor = ResolveActiveTargetActor();
    auto* wardrobe = GetWardrobeContainer();
    if (!targetActor || !wardrobe) return;

    std::vector<OutfitItem> wheelItems;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dataMutex);
        const auto& wheels = g_manager.GetActiveWheels();
        if (wheelIdx < wheels.size()) {
            for (const auto& slot : wheels[wheelIdx].slots) {
                if (slot.outfit.has_value()) {
                    if (!slot.outfit->items.empty()) {
                        for (const auto& itm : slot.outfit->items) {
                            wheelItems.push_back(itm);
                        }
                    } else {
                        for (RE::FormID fID : slot.outfit->itemIDs) {
                            OutfitItem itm;
                            itm.formID = fID;
                            wheelItems.push_back(itm);
                        }
                    }
                }
            }
        }
    }
    if (wheelItems.empty()) return;

    for (const auto& targetItem : wheelItems) {
        auto* form = RE::TESForm::LookupByID(targetItem.formID);
        if (form && IsPureApparel(form)) {
            auto* bound = form->As<RE::TESBoundObject>();
            if (bound) {
                auto wardrobeInv = wardrobe->GetInventory();
                auto it = wardrobeInv.find(bound);
                if (it != wardrobeInv.end() && it->second.first > 0) {
                    RE::ExtraDataList* xList = FindBestMatchingExtraList(it->second.second.get(), targetItem, bound);
                    if (!xList && RequiresSpecificExtraList(targetItem, bound)) continue;
                    SafeRemoveItem(wardrobe, bound, 1, xList, targetActor);
                }
            }
        }
    }

    RE::DebugNotification("Retrieved wheel outfits to inventory!");
}
