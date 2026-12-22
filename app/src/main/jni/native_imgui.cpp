#include <jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <string>
#include <vector>

#include <android/keycodes.h>
#include <android/log.h>
#include <GLES3/gl3.h>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_opengl3.h"

#include "Includes/InputBridge.h"
#include "Includes/Macros.h"
#include "KittyMemory/KittyMemory.h"
#include "KittyMemory/MemoryPatch.h"

namespace {

using namespace input_bridge;

pthread_mutex_t g_ContextMutex = PTHREAD_MUTEX_INITIALIZER;
jlong g_ActiveViewId = 0;
bool g_ContextCreated = false;
bool g_RendererInitialized = false;
bool g_TransparentOverlay = false;
bool g_TransparentSurface = false;
bool g_ClampWindowNextFrame = false;
int g_Width = 0;
int g_Height = 0;
float g_Scale = 2.0f;
double g_Time = 0.0;
char g_IniPath[512] = {0};

std::atomic<bool> g_StopHackThread(false);
bool g_LicenseValid = false;
char g_LicenseInput[129] = {};
std::string g_LicenseMessage;
int g_LicenseAction = 0;
int g_SelectedPage = 0;
bool g_MenuOpen = true;
bool g_BubbleDragging = false;
ImVec2 g_BubblePos(-1.0f, -1.0f);
int64_t g_LicenseExpiryMs = 0;
double g_LicenseDeadline = 0;

// Patch state is accessed under g_ContextMutex by the render and setup threads.
ImVec4 g_ClearColor = ImVec4(0.15f, 0.17f, 0.18f, 1.00f);
struct My_Patches {
    MemoryPatch JumpLimit;
    MemoryPatch NoLowerCollision;
    MemoryPatch NoCornerCollision;
} hexPatches;
bool isJumpLimit = false;
bool isNoLowerCollision = false;
bool isNoCornerCollision = false;
bool g_PatchesReady = false;

// Hook callbacks can run on game threads while the render thread edits controls.
// CHookFunction publishes its trampoline after redirecting the entry, so a
// callback arriving during installation waits for this separate mutex.
pthread_mutex_t g_HookInstallMutex = PTHREAD_MUTEX_INITIALIZER;
template <typename T> struct ValueHook {
    std::atomic<void*> original{nullptr};
    std::atomic<bool> enabled{false};
    std::atomic<T> value;
    bool available = false; // protected by g_ContextMutex
    explicit ValueHook(T initial) : value(initial) {}
};
ValueHook<float> g_Speed(2.0f), g_Gravity(-10.0f), g_JumpHeight(10.0f);
ValueHook<float> g_LaneDuration(0.1f), g_AirJumpHeight(10.0f), g_DiveSpeed(20.0f), g_RollDuration(0.5f);
ValueHook<float> g_PowerDuration(120.0f), g_Distance(1000.0f);
ValueHook<float> g_MagnetTime(120.0f), g_JetpackTime(120.0f), g_SneakerTime(120.0f);
ValueHook<float> g_BoardTime(120.0f), g_ScoreBoostTime(120.0f), g_DoubleScoreTime(120.0f);
ValueHook<float> g_JetpackSpeed(100.0f);
using ObjectGetClass = void* (*)(void*);
using ClassGetText = const char* (*)(void*);
ObjectGetClass g_ObjectGetClass = nullptr;
ClassGetText g_ClassGetName = nullptr;
ClassGetText g_ClassGetNamespace = nullptr;
ValueHook<int> g_ScoreMultiplier(50);
ValueHook<int> g_WalletReadHook(0);
using SetWalletCurrency = void (*)(void*, int, int, int64_t, const void*);
SetWalletCurrency g_SetWalletCurrency = nullptr;
std::atomic<int> g_QueuedCoins{-1}, g_QueuedKeys{-1};
thread_local bool g_ApplyingWallet = false;
int g_NewCoins = 9999, g_NewKeys = 99;
ValueHook<bool> g_ActivePowerUpdate(false), g_MovementUpdate(false);
ValueHook<bool> g_FreeCurrencyPurchase(true);
using CloneCurrency = void* (*)(void*, const void*);
CloneCurrency g_CloneCurrency = nullptr;
ValueHook<bool> g_FreeRevive(true), g_SkipInterstitial(true), g_InterstitialHelper(true), g_AutoRevive(true);
using ReviveWithKeys = void (*)(void*, const void*);
ReviveWithKeys g_ReviveWithKeys = nullptr;
ValueHook<int> g_MissionBoost(10);
ValueHook<float> g_TimeScale(0.5f);
using GetTimeScale = float (*)(int, const void*);
using ChangeTimeScale = void (*)(int, float, float, const void*);
GetTimeScale g_GetTimeScale = nullptr;
ChangeTimeScale g_ChangeTimeScale = nullptr;
// TimeScaleController.Update owns these values on the game thread.
bool g_TimeScaleApplied = false;
float g_PreviousDebugScale = 1.0f;
float g_LastDebugScale = 1.0f;

template <typename T> void* GetHookOriginal(ValueHook<T>& state) {
    void* original = state.original.load(std::memory_order_acquire);
    if (!original) {
        pthread_mutex_lock(&g_HookInstallMutex);
        original = state.original.load(std::memory_order_acquire);
        pthread_mutex_unlock(&g_HookInstallMutex);
    }
    return original;
}

template <typename T> T CallValueHook(ValueHook<T>& state, void* instance, const void* method) {
    using Original = T (*)(void*, const void*);
    void* original = GetHookOriginal(state);
    if (!original) return T();
    if (instance && state.enabled.load(std::memory_order_relaxed))
        return state.value.load(std::memory_order_relaxed);
    return reinterpret_cast<Original>(original)(instance, method);
}
#define VALUE_CALLBACK(name, type, slot) \
    type name(void* instance, const void* method) { return CallValueHook(slot, instance, method); }
VALUE_CALLBACK(HookSpeed, float, g_Speed)
VALUE_CALLBACK(HookGravity, float, g_Gravity)
VALUE_CALLBACK(HookJumpHeight, float, g_JumpHeight)
VALUE_CALLBACK(HookLaneDuration, float, g_LaneDuration)
VALUE_CALLBACK(HookAirJumpHeight, float, g_AirJumpHeight)
VALUE_CALLBACK(HookDiveSpeed, float, g_DiveSpeed)
VALUE_CALLBACK(HookRollDuration, float, g_RollDuration)
VALUE_CALLBACK(HookScoreMultiplier, int, g_ScoreMultiplier)
VALUE_CALLBACK(HookDistance, float, g_Distance)
VALUE_CALLBACK(HookJetpackSpeed, float, g_JetpackSpeed)
#undef VALUE_CALLBACK

// PowerConfig.GetDuration(int level), not the parameterless Power.GetDuration.
// Specific config overrides take priority over the existing all-powers toggle.
ValueHook<float>* FindPowerDurationOverride(void* instance) {
    if (!instance || !g_ObjectGetClass || !g_ClassGetName || !g_ClassGetNamespace) return nullptr;
    void* klass = g_ObjectGetClass(instance);
    if (!klass) return nullptr;
    const char* name = g_ClassGetName(klass);
    const char* namespaze = g_ClassGetNamespace(klass);
    if (!name || !namespaze || strcmp(namespaze, "SYBO.RunnerCore.Powers") != 0) return nullptr;
    if (strcmp(name, "PowerConfigMagnet") == 0) return &g_MagnetTime;
    if (strcmp(name, "PowerConfigJetpack") == 0) return &g_JetpackTime;
    if (strcmp(name, "PowerConfigSuperSneaker") == 0) return &g_SneakerTime;
    if (strcmp(name, "PowerConfigDefaultBoard") == 0) return &g_BoardTime;
    if (strcmp(name, "PowerConfigScoreBooster") == 0) return &g_ScoreBoostTime;
    if (strcmp(name, "PowerConfigDoubleScore") == 0) return &g_DoubleScoreTime;
    return nullptr;
}

float HookPowerDuration(void* instance, int level, const void* method) {
    using Original = float (*)(void*, int, const void*);
    void* original = GetHookOriginal(g_PowerDuration);
    if (!original) return 0.0f;
    ValueHook<float>* specific = FindPowerDurationOverride(instance);
    if (specific && specific->enabled.load(std::memory_order_relaxed))
        return specific->value.load(std::memory_order_relaxed);
    if (instance && g_PowerDuration.enabled.load(std::memory_order_relaxed))
        return g_PowerDuration.value.load(std::memory_order_relaxed);
    return reinterpret_cast<Original>(original)(instance, level, method);
}

// Temporarily override cached movement fields during the game's movement step.
void HookMovementUpdate(void* instance, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_MovementUpdate));
    if (!original) return;
    if (!instance) { original(instance, method); return; }
    void* abilities = nullptr;
    memcpy(&abilities, static_cast<unsigned char*>(instance) + 0xB0, sizeof(abilities));
    if (!abilities) { original(instance, method); return; }
    auto* p = static_cast<unsigned char*>(abilities);
    const bool speed = g_Speed.enabled.load(std::memory_order_relaxed);
    const bool gravity = g_Gravity.enabled.load(std::memory_order_relaxed);
    const float requestedSpeed = g_Speed.value.load(std::memory_order_relaxed);
    const float requestedGravity = g_Gravity.value.load(std::memory_order_relaxed);
    float savedSpeed = 0, savedGravity = 0, after = 0;
    if (speed) { memcpy(&savedSpeed, p + 0x78, 4); memcpy(p + 0x78, &requestedSpeed, 4); }
    if (gravity) { memcpy(&savedGravity, p + 0x7C, 4); memcpy(p + 0x7C, &requestedGravity, 4); }
    original(instance, method);
    if (speed) { memcpy(&after, p + 0x78, 4); if (after == requestedSpeed) memcpy(p + 0x78, &savedSpeed, 4); }
    if (gravity) { memcpy(&after, p + 0x7C, 4); if (after == requestedGravity) memcpy(p + 0x7C, &savedGravity, 4); }
}

// Temporarily expose the requested duration to the normal active-power update.
// The saved duration is restored after the call unless the game changed it.
void HookActivePowerUpdate(void* instance, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_ActivePowerUpdate));
    if (!original) return;
    if (!instance) { original(instance, method); return; }
    auto* p = static_cast<unsigned char*>(instance);
    int status = 0;
    void* config = nullptr;
    memcpy(&status, p + 0x80, sizeof(status));
    if (status != 1) { original(instance, method); return; }
    memcpy(&config, p + 0x78, sizeof(config));
    ValueHook<float>* specific = FindPowerDurationOverride(config);
    ValueHook<float>* selected = nullptr;
    if (specific && specific->enabled.load(std::memory_order_relaxed)) selected = specific;
    else if (g_PowerDuration.enabled.load(std::memory_order_relaxed)) selected = &g_PowerDuration;
    if (!selected) { original(instance, method); return; }
    float saved = 0, after = 0;
    const float desired = selected->value.load(std::memory_order_relaxed);
    memcpy(&saved, p + 0x3C, sizeof(saved));
    memcpy(p + 0x3C, &desired, sizeof(desired));
    original(instance, method);
    memcpy(&after, p + 0x3C, sizeof(after));
    if (after == desired) memcpy(p + 0x3C, &saved, sizeof(saved));
}

// WalletModel.GetCurrency(CurrencyType): process queued writes, then return the real balance.
int HookWalletCurrency(void* instance, int type, const void* method) {
    using Original = int (*)(void*, int, const void*);
    void* original = GetHookOriginal(g_WalletReadHook);
    if (!original) return 0;
    // Process each request on the thread invoking the live WalletModel getter.
    // Never keep a managed object pointer across calls or scene transitions.
    if (instance && g_SetWalletCurrency && !g_ApplyingWallet && (type == 1 || type == 2)) {
        auto& pending = type == 1 ? g_QueuedCoins : g_QueuedKeys;
        int value = pending.exchange(-1, std::memory_order_acq_rel);
        if (value >= 0) {
            g_ApplyingWallet = true;
            g_SetWalletCurrency(instance, type, value, 0, nullptr);
            g_ApplyingWallet = false;
        }
    }
    return reinterpret_cast<Original>(original)(instance, type, method);
}

// Only the synchronous in-game currency purchase path is touched. Never mutate
// the shared ProductData price: pass a separate Currency clone with zero value.
void* HookPurchaseWithCurrency(void* instance, void* product, void* cost, const void* method) {
    using Original = void* (*)(void*, void*, void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_FreeCurrencyPurchase));
    if (!original) return nullptr;
    if (!instance || !product || !cost || !g_CloneCurrency ||
        !g_FreeCurrencyPurchase.enabled.load(std::memory_order_relaxed))
        return original(instance, product, cost, method);
    int type = 0;
    memcpy(&type, static_cast<unsigned char*>(cost) + 0x10, sizeof(type));
    // Do not reinterpret IAP, ad, or other payment types as free.
    if (type != 1 && type != 2) return original(instance, product, cost, method);
    void* clone = g_CloneCurrency(cost, nullptr);
    if (!clone || clone == cost) return original(instance, product, cost, method);
    int zero = 0;
    memcpy(static_cast<unsigned char*>(clone) + 0x14, &zero, sizeof(zero));
    return original(instance, product, clone, method);
}

// Override only the cost query; the normal revive flow still handles state.
int HookReviveCost(void* instance, float runTime, const void* method) {
    using Original = int (*)(void*, float, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_FreeRevive));
    if (!original) return 0;
    if (instance && g_FreeRevive.enabled.load(std::memory_order_relaxed)) return 0;
    return original(instance, runTime, method);
}

// Run the game's own key-revive action after the base screen has prepared.
// It remains subject to the game's normal key availability and state checks.
void HookReviveScreenPrepare(void* instance, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_AutoRevive));
    if (!original) return;
    original(instance, method);
    if (instance && g_AutoRevive.enabled.load(std::memory_order_relaxed))
        g_ReviveWithKeys(instance, nullptr);
}

// Apply a bounded multiplier only to positive additive objective progress.
// Set/reset and ChangeIfHigher events keep their original semantics.
void HookMissionProgress(void* instance, void* objective, int mode, int value, const void* method) {
    using Original = void (*)(void*, void*, int, int, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_MissionBoost));
    if (!original) return;
    if (instance && objective && mode == 0 && value > 0 &&
        g_MissionBoost.enabled.load(std::memory_order_relaxed)) {
        int multiplier = std::min(1000, std::max(1, g_MissionBoost.value.load(std::memory_order_relaxed)));
        value = value > INT_MAX / multiplier ? INT_MAX : value * multiplier;
    }
    original(instance, objective, mode, value, method);
}

// Skip the placement check for interstitials only, not rewarded ads.
bool HookInterstitialCheck(void* instance, void* placement, const void* method) {
    using Original = bool (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_SkipInterstitial));
    if (!original) return false;
    if (instance && placement && g_SkipInterstitial.enabled.load(std::memory_order_relaxed)) return false;
    return original(instance, placement, method);
}

// Also suppress the higher-level interstitial helper, leaving rewarded ads alone.
bool HookTryShowInterstitial(void* instance, int location, const void* method) {
    using Original = bool (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_InterstitialHelper));
    if (!original) return false;
    if (instance && g_SkipInterstitial.enabled.load(std::memory_order_relaxed)) return false;
    return original(instance, location, method);
}

// Apply the game's Debug key from its own update thread. Other time-scale keys,
// including pause, remain under the game's control.
void HookTimeScaleUpdate(float delta, const void* method) {
    using Original = void (*)(float, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_TimeScale));
    if (!original) return;
    original(delta, method);
    const bool enabled = g_TimeScale.enabled.load(std::memory_order_relaxed);
    constexpr int debugKey = 4; // TimeScaleKey.Debug
    if (enabled) {
        const float requested = g_TimeScale.value.load(std::memory_order_relaxed);
        const float current = g_GetTimeScale(debugKey, nullptr);
        if (!g_TimeScaleApplied) {
            g_PreviousDebugScale = current;
            g_TimeScaleApplied = true;
            g_LastDebugScale = -1.0f;
        } else if (current != g_LastDebugScale) {
            // Preserve a newer debug-key value set by the game or another tool.
            g_PreviousDebugScale = current;
        }
        if (requested != current) {
            g_ChangeTimeScale(debugKey, requested, 0.0f, nullptr);
        }
        g_LastDebugScale = requested;
    } else if (g_TimeScaleApplied) {
        g_ChangeTimeScale(debugKey, g_PreviousDebugScale, 0.0f, nullptr);
        g_TimeScaleApplied = false;
    }
}

// Do not read an RVA outside a readable executable libil2cpp mapping. This is
// not a build-identity check: offsets still require the exact matching game.
bool IsExecutableTarget(uintptr_t address, size_t size) {
    if (!address || !size || address > UINTPTR_MAX - size) return false;
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long start, end;
        char perms[5] = {};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) == 3 &&
            perms[0] == 'r' && perms[2] == 'x' && strstr(line, "libil2cpp.so") &&
            address >= start && address + size <= end) {
            found = true;
            break;
        }
    }
    fclose(maps);
    return found;
}

MemoryPatch MakePatch(uintptr_t rva, const char* hex) {
    uintptr_t address = getAbsoluteAddress("libil2cpp.so", rva);
    if (!IsExecutableTarget(address, 8)) return MemoryPatch();
    return MemoryPatch::createWithHex(address, hex);
}

template <typename T> void InstallValueHook(ValueHook<T>& state, uintptr_t rva, void* callback) {
    uintptr_t address = getAbsoluteAddress("libil2cpp.so", rva);
    if (!IsExecutableTarget(address, 20)) return;
    void* original = nullptr;
    pthread_mutex_lock(&g_HookInstallMutex);
    int result = hook(reinterpret_cast<void*>(address), callback, &original);
    if (result == CHOOK_OK && original) {
        state.original.store(original, std::memory_order_release);
        state.available = true;
    } else {
        LOGE("Hook failed at RVA 0x%lx: %d", (unsigned long)rva, result);
    }
    pthread_mutex_unlock(&g_HookInstallMutex);
}

// A full-width, touch-sized control. The native ImGui item owns interaction;
// the switch and row are drawn separately so state and disabled alpha remain clear.
bool ToggleRow(const char* label, bool* value) {
    ImGui::PushID(label);
    const float width = ImMax(1.0f, ImGui::GetContentRegionAvail().x);
    const float labelWidth = ImMax(1.0f, width - 54.0f * g_Scale);
    const ImVec2 labelSize = ImGui::CalcTextSize(label, nullptr, false, labelWidth);
    const float h = ImMax(34.0f * g_Scale, labelSize.y + 14.0f * g_Scale);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##toggle", ImVec2(width, h), ImGuiButtonFlags_EnableNav);
    if (clicked) *value = !*value;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 row = ImGui::GetColorU32(ImGui::IsItemHovered() ? ImVec4(0.31f, 0.34f, 0.35f, 1) : ImVec4(0.25f, 0.28f, 0.29f, 1));
    draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h), row, 6.0f * g_Scale);
    const float trackW = 30.0f * g_Scale, trackH = 17.0f * g_Scale;
    const float right = pos.x + width - 9.0f * g_Scale;
    const float top = pos.y + (h - trackH) * 0.5f;
    draw->AddRectFilled(ImVec2(right - trackW, top), ImVec2(right, top + trackH),
                        ImGui::GetColorU32(*value ? ImVec4(0.36f, 0.69f, 0.57f, 1) : ImVec4(0.42f, 0.46f, 0.46f, 1)), trackH * 0.5f);
    const float knob = trackH * 0.35f;
    draw->AddCircleFilled(ImVec2(*value ? right - trackH * 0.5f : right - trackW + trackH * 0.5f,
                                  top + trackH * 0.5f), knob, ImGui::GetColorU32(ImVec4(1, 1, 1, 1)));
    const ImVec4 clip(pos.x + 9.0f * g_Scale, pos.y, right - trackW - 6.0f * g_Scale, pos.y + h);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                  ImVec2(pos.x + 9.0f * g_Scale, pos.y + (h - labelSize.y) * 0.5f),
                  ImGui::GetColorU32(ImGuiCol_Text), label, nullptr, labelWidth, &clip);
    ImGui::PopID();
    return clicked;
}

void FloatHookControl(const char* label, const char* id, ValueHook<float>& state,
                      float minimum, float maximum) {
    bool enabled = state.enabled.load(std::memory_order_relaxed);
    ImGui::BeginDisabled(!state.available);
    if (ToggleRow(label, &enabled)) state.enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        float value = state.value.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderFloat(id, &value, minimum, maximum)) state.value.store(value, std::memory_order_relaxed);
    }
    ImGui::EndDisabled();
}

void IntHookControl(const char* label, const char* id, ValueHook<int>& state) {
    bool enabled = state.enabled.load(std::memory_order_relaxed);
    ImGui::BeginDisabled(!state.available);
    if (ToggleRow(label, &enabled)) state.enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        int value = state.value.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::InputInt(id, &value)) state.value.store(std::max(0, value), std::memory_order_relaxed);
    }
    ImGui::EndDisabled();
}

void BoolHookControl(const char* label, ValueHook<bool>& state) {
    bool enabled = state.enabled.load(std::memory_order_relaxed);
    ImGui::BeginDisabled(!state.available);
    if (ToggleRow(label, &enabled)) state.enabled.store(enabled, std::memory_order_relaxed);
    ImGui::EndDisabled();
}

void PatchCheckbox(const char* label, bool* enabled, MemoryPatch& patch) {
    ImGui::BeginDisabled(!g_PatchesReady || !patch.isValid());
    if (ToggleRow(label, enabled)) {
        if (!(*enabled ? patch.Modify() : patch.Restore())) {
            *enabled = !*enabled;
            LOGE("Failed to toggle patch: %s", label);
        } else {
            char* begin = reinterpret_cast<char*>(patch.get_TargetAddress());
            __builtin___clear_cache(begin, begin + patch.get_PatchSize());
        }
    }
    ImGui::EndDisabled();
}

// Navigation is deliberately drawn as a compact rail rather than a stack of
// open headers. Standard buttons preserve keyboard/controller navigation.
bool NavigationItem(const char* label, bool selected, float width) {
    ImGui::PushStyleColor(ImGuiCol_Button, selected ? ImVec4(0.26f, 0.38f, 0.35f, 1) : ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, selected ? ImVec4(0.91f, 0.96f, 0.93f, 1) : ImVec4(0.73f, 0.78f, 0.77f, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.10f, 0.5f));
    bool clicked = ImGui::Button(label, ImVec2(width, 30.0f * g_Scale));
    if (selected) {
        ImVec2 p = ImGui::GetItemRectMin(), q = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + 6.0f * g_Scale),
            ImVec2(p.x + 3.0f * g_Scale, q.y - 6.0f * g_Scale),
            ImGui::GetColorU32(ImVec4(0.54f, 0.78f, 0.66f, 1)), 2.0f * g_Scale);
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    return clicked;
}

void DestroyImGuiLocked() {
    input_bridge::ResetAll();

    if (g_RendererInitialized) {
        ImGui_ImplOpenGL3_Shutdown();
        g_RendererInitialized = false;
    }
    if (g_ContextCreated) {
        ImGui::DestroyContext();
        g_ContextCreated = false;
    }
    g_ActiveViewId = 0;
}

double GetMonotonicTimeSeconds() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}




// Called under g_ContextMutex whenever authorization is lost.
void DisableLicensedFeatures() {
    g_Speed.enabled = false; g_Gravity.enabled = false; g_JumpHeight.enabled = false;
    g_LaneDuration.enabled = false; g_AirJumpHeight.enabled = false; g_DiveSpeed.enabled = false;
    g_RollDuration.enabled = false; g_PowerDuration.enabled = false; g_Distance.enabled = false;
    g_MagnetTime.enabled = false; g_JetpackTime.enabled = false; g_SneakerTime.enabled = false;
    g_BoardTime.enabled = false; g_ScoreBoostTime.enabled = false; g_DoubleScoreTime.enabled = false;
    g_JetpackSpeed.enabled = false; g_ScoreMultiplier.enabled = false;
    g_FreeCurrencyPurchase.enabled = false; g_FreeRevive.enabled = false; g_AutoRevive.enabled = false;
    g_SkipInterstitial.enabled = false; g_MissionBoost.enabled = false; g_TimeScale.enabled = false;
    g_QueuedCoins.store(-1); g_QueuedKeys.store(-1);
    struct PatchState { bool* on; MemoryPatch* patch; };
    PatchState patches[] = {{&isJumpLimit, &hexPatches.JumpLimit},
                            {&isNoLowerCollision, &hexPatches.NoLowerCollision},
                            {&isNoCornerCollision, &hexPatches.NoCornerCollision}};
    for (auto& p : patches) {
        if (*p.on && p.patch->isValid() && p.patch->Restore()) {
            char* begin = reinterpret_cast<char*>(p.patch->get_TargetAddress());
            __builtin___clear_cache(begin, begin + p.patch->get_PatchSize());
            *p.on = false;
        }
    }
}

// Compact, draggable launcher. The split-V emblem is drawn as vectors so it
// remains crisp at every density without loading an external image asset.
void RenderMenuBubble() {
    const float screenW = ImMax(1.0f, static_cast<float>(g_Width));
    const float screenH = ImMax(1.0f, static_cast<float>(g_Height));
    const float size = ImMax(1.0f, ImMin(52.0f * g_Scale, ImMin(screenW, screenH)));
    if (g_BubblePos.x < 0.0f || g_BubblePos.y < 0.0f)
        g_BubblePos = ImVec2(screenW - size - 12.0f * g_Scale, screenH * 0.4f);
    g_BubblePos.x = ImClamp(g_BubblePos.x, 0.0f, ImMax(0.0f, screenW - size));
    g_BubblePos.y = ImClamp(g_BubblePos.y, 0.0f, ImMax(0.0f, screenH - size));

    ImGui::SetNextWindowPos(g_BubblePos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(size, size), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
    ImGui::Begin("##void-bubble", nullptr, ImGuiWindowFlags_NoDecoration |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoBackground);
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##open-menu", ImVec2(size, size), ImGuiButtonFlags_EnableNav);
    if (ImGui::IsItemActivated()) g_BubbleDragging = false;
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f * g_Scale)) {
        g_BubbleDragging = true;
        const ImVec2 delta = ImGui::GetIO().MouseDelta;
        g_BubblePos.x = ImClamp(g_BubblePos.x + delta.x, 0.0f, ImMax(0.0f, screenW - size));
        g_BubblePos.y = ImClamp(g_BubblePos.y + delta.y, 0.0f, ImMax(0.0f, screenH - size));
    }
    if (clicked && !g_BubbleDragging) g_MenuOpen = true;
    if (ImGui::IsItemDeactivated()) g_BubbleDragging = false;

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + size * 0.5f, p.y + size * 0.5f);
    const float r = size * 0.46f;
    const ImU32 base = ImGui::GetColorU32(ImVec4(0.07f, 0.16f, 0.16f, 1.0f));
    const ImU32 edge = ImGui::GetColorU32(ImVec4(0.42f, 0.71f, 0.63f, 1.0f));
    const ImU32 mark = ImGui::GetColorU32(ImVec4(0.91f, 0.96f, 0.91f, 1.0f));
    draw->AddCircleFilled(c, r, base, 40);
    draw->AddCircle(c, r - size * 0.035f, edge, 40, ImMax(1.0f, size * 0.025f));
    // Two offset strokes form a V with a narrow break through its lower point.
    draw->AddQuadFilled(ImVec2(c.x - size * 0.25f, c.y - size * 0.20f),
                        ImVec2(c.x - size * 0.13f, c.y - size * 0.20f),
                        ImVec2(c.x + size * 0.025f, c.y + size * 0.16f),
                        ImVec2(c.x - size * 0.04f, c.y + size * 0.24f), mark);
    draw->AddQuadFilled(ImVec2(c.x + size * 0.15f, c.y - size * 0.20f),
                        ImVec2(c.x + size * 0.26f, c.y - size * 0.20f),
                        ImVec2(c.x + size * 0.025f, c.y + size * 0.24f),
                        ImVec2(c.x - size * 0.025f, c.y + size * 0.13f), edge);
    ImGui::End();
    ImGui::PopStyleVar(3);
}

void RenderUI() {
    ImGuiIO& io = ImGui::GetIO();
    if (!g_MenuOpen) {
        RenderMenuBubble();
        return;
    }

    float maxWinW = (g_Width > 0) ? ImMax(160.0f, (float)g_Width - 32.0f) : 320.0f * g_Scale;
    float maxWinH = (g_Height > 0) ? ImMax(140.0f, (float)g_Height - 48.0f) : 260.0f * g_Scale;
    ImVec2 defaultPos(16.0f * g_Scale, 32.0f * g_Scale);
    if (g_Width > 0 && defaultPos.x > (float)g_Width - 160.0f) {
        defaultPos.x = 16.0f;
    }
    if (g_Height > 0 && defaultPos.y > (float)g_Height - 140.0f) {
        defaultPos.y = 24.0f;
    }
    ImGui::SetNextWindowPos(defaultPos, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(
            ImVec2(ImMin(380.0f * g_Scale, maxWinW), ImMin(420.0f * g_Scale, maxWinH)),
            ImGuiCond_FirstUseEver);

    // Ignore an old saved collapsed title bar; the close button now uses the bubble.
    ImGui::SetNextWindowCollapsed(false, ImGuiCond_Always);
    ImGui::Begin("Void Mod", &g_MenuOpen, ImGuiWindowFlags_NoCollapse);
    if (!g_MenuOpen) {
        ImGui::End();
        RenderMenuBubble();
        return;
    }

    if (g_ClampWindowNextFrame && g_Width > 0 && g_Height > 0) {
        g_ClampWindowNextFrame = false;
        ImVec2 pos = ImGui::GetWindowPos();
        ImVec2 size = ImGui::GetWindowSize();
        float clampedW = ImMin(size.x, ImMax(160.0f, (float)g_Width - 16.0f));
        float clampedH = ImMin(size.y, ImMax(140.0f, (float)g_Height - 16.0f));
        if (clampedW != size.x || clampedH != size.y) {
            ImGui::SetWindowSize(ImVec2(clampedW, clampedH));
            size = ImVec2(clampedW, clampedH);
        }
        float minVisible = ImMin(48.0f * g_Scale, ImMin(size.x, size.y));
        float clampedX = ImClamp(pos.x, -size.x + minVisible, (float)g_Width - minVisible);
        float clampedY = ImClamp(pos.y, 0.0f, (float)g_Height - minVisible);
        if (clampedX != pos.x || clampedY != pos.y) {
            ImGui::SetWindowPos(ImVec2(clampedX, clampedY));
        }
    }

    if (!g_LicenseValid) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.60f, 0.83f, 0.72f, 1.0f), "AKSES LISENSI");
        ImGui::TextWrapped("Masuk untuk membuka kontrol Void Mod.");
        ImGui::Spacing();
        ImGui::TextUnformatted("Masukan Key:");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputText("##licensekey", g_LicenseInput, sizeof(g_LicenseInput),
                         ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_Password);
        const float loginButtonWidth = ImMax(1.0f, (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f);
        if (ImGui::Button("Paste", ImVec2(loginButtonWidth, 32.0f * g_Scale))) g_LicenseAction = 1;
        ImGui::SameLine();
        if (ImGui::Button("Login", ImVec2(loginButtonWidth, 32.0f * g_Scale))) { g_LicenseAction = 2; g_LicenseMessage = "Memvalidasi..."; }
        if (!g_LicenseMessage.empty()) ImGui::TextWrapped("%s", g_LicenseMessage.c_str());
        ImGui::End();
        return;
    }
    if (!g_PatchesReady) ImGui::TextWrapped("Menunggu libil2cpp.so...");
    ImGui::Text("FPS: %.1f", io.Framerate);
    if (g_LicenseExpiryMs == 0) ImGui::TextUnformatted("Exp: Lifetime");
    else {
        double left = std::max(0.0, g_LicenseDeadline - GetMonotonicTimeSeconds());
        if (left >= 86400.0) {
            time_t expiration = static_cast<time_t>(g_LicenseExpiryMs / 1000);
            struct tm local = {};
            localtime_r(&expiration, &local);
            ImGui::Text("Exp: %02d-%02d-%04d", local.tm_mday, local.tm_mon + 1, local.tm_year + 1900);
        } else {
            int seconds = static_cast<int>(left);
            ImGui::Text("Exp: %02d:%02d:%02d", seconds / 3600, (seconds / 60) % 60, seconds % 60);
        }
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    static const char* const pages[] = {"Player", "Economy", "Power-ups", "Game Flow", "Misc"};
    static const char* const details[] = {"Gerakan dan kontrol", "Pembelian dan saldo", "Durasi dan kecepatan", "Revive dan progres", "Lainnya"};
    const float availableWidth = ImGui::GetContentRegionAvail().x;
    const bool compact = availableWidth < 265.0f * g_Scale;
    const float railWidth = 87.0f * g_Scale;
    if (compact) {
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const int columns = availableWidth < 235.0f * g_Scale ? 2 : 3;
        const float itemWidth = ImMax(1.0f, (availableWidth - (columns - 1) * gap) / columns);
        for (int i = 0; i < 5; ++i) {
            if (i % columns != 0) ImGui::SameLine();
            if (NavigationItem(pages[i], g_SelectedPage == i, itemWidth)) g_SelectedPage = i;
        }
        ImGui::Spacing();
    } else {
        ImGui::BeginChild("##navigation", ImVec2(railWidth, 0));
        for (int i = 0; i < 5; ++i)
            if (NavigationItem(pages[i], g_SelectedPage == i, -1.0f)) g_SelectedPage = i;
        ImGui::EndChild();
        ImGui::SameLine();
    }
    ImGui::PushID(g_SelectedPage); // Keep scroll positions separate for each page.
    ImGui::BeginChild("##page", ImVec2(0, 0));
    ImGui::TextColored(ImVec4(0.60f, 0.83f, 0.72f, 1.0f), "%s", pages[g_SelectedPage]);
    ImGui::TextDisabled("%s", details[g_SelectedPage]);
    ImGui::Spacing();
    if (g_SelectedPage == 0) {
        PatchCheckbox("Jump No Limit", &isJumpLimit, hexPatches.JumpLimit);
        PatchCheckbox("No Low Collision", &isNoLowerCollision, hexPatches.NoLowerCollision);
        PatchCheckbox("No Corner Collision", &isNoCornerCollision, hexPatches.NoCornerCollision);
        FloatHookControl("Speed", "##speed", g_Speed, 0.1f, 5.0f);
        FloatHookControl("Gravity", "##gravity", g_Gravity, -100.0f, -0.1f);
        FloatHookControl("Jump Height", "##jumpheight", g_JumpHeight, 0.1f, 50.0f);
        FloatHookControl("Lane Time", "##lane", g_LaneDuration, 0.02f, 1.0f);
        FloatHookControl("Air Jump", "##airjump", g_AirJumpHeight, 0.1f, 50.0f);
        FloatHookControl("Dive Speed", "##dive", g_DiveSpeed, 0.1f, 100.0f);
        FloatHookControl("Roll Duration", "##roll", g_RollDuration, 0.05f, 5.0f);
    }
    if (g_SelectedPage == 1) {
        BoolHookControl("Free Purchase", g_FreeCurrencyPurchase);
        ImGui::BeginDisabled(!g_SetWalletCurrency || !g_WalletReadHook.available);
        ImGui::Spacing();
        ImGui::TextUnformatted("Coins");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputInt("##coins-to-set", &g_NewCoins);
        g_NewCoins = std::max(0, g_NewCoins);
        if (ImGui::Button("Set##coins")) g_QueuedCoins.store(g_NewCoins, std::memory_order_release);
        ImGui::Spacing();
        ImGui::TextUnformatted("Keys");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputInt("##keys-to-set", &g_NewKeys);
        g_NewKeys = std::max(0, g_NewKeys);
        if (ImGui::Button("Set##keys")) g_QueuedKeys.store(g_NewKeys, std::memory_order_release);
        if (g_QueuedCoins.load() >= 0 || g_QueuedKeys.load() >= 0) {
            ImGui::TextUnformatted("Waiting for wallet read");
            if (ImGui::Button("Cancel Pending")) {
                g_QueuedCoins.store(-1, std::memory_order_release);
                g_QueuedKeys.store(-1, std::memory_order_release);
            }
        }
        ImGui::EndDisabled();
    }
    if (g_SelectedPage == 2) {
        FloatHookControl("Power Duration", "##powerduration", g_PowerDuration, 1.0f, 600.0f);
        FloatHookControl("Magnet Time", "##magnettime", g_MagnetTime, 1.0f, 600.0f);
        FloatHookControl("Jetpack Time", "##jetpacktime", g_JetpackTime, 1.0f, 600.0f);
        FloatHookControl("Sneakers Time", "##sneakertime", g_SneakerTime, 1.0f, 600.0f);
        FloatHookControl("Board Time", "##boardtime", g_BoardTime, 1.0f, 600.0f);
        FloatHookControl("Score Boost Time", "##scoreboosttime", g_ScoreBoostTime, 1.0f, 600.0f);
        FloatHookControl("2x Score Time", "##doublescoretime", g_DoubleScoreTime, 1.0f, 600.0f);
        FloatHookControl("Jetpack Speed", "##jetpackspeed", g_JetpackSpeed, 1.0f, 300.0f);
    }
    if (g_SelectedPage == 3) {
        BoolHookControl("Free Revive", g_FreeRevive);
        BoolHookControl("Auto Revive", g_AutoRevive);
        IntHookControl("Mission Boost", "##missionboost", g_MissionBoost);
        IntHookControl("Score Multiplier", "##scoremultiplier", g_ScoreMultiplier);
        FloatHookControl("Run Distance", "##distance", g_Distance, 0.0f, 100000.0f);
        FloatHookControl("Time Scale", "##timescale", g_TimeScale, 0.1f, 2.0f);
    }
    if (g_SelectedPage == 4) {
        BoolHookControl("No Ads", g_SkipInterstitial);
        ImGui::TextDisabled("Iklan selingan");
    }
    ImGui::EndChild();
    ImGui::PopID();
    ImGui::End();
}


} // namespace

extern "C" {

JNIEXPORT jint JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeLicenseAction(JNIEnv*, jclass, jlong viewId) {
    pthread_mutex_lock(&g_ContextMutex);
    int action = g_ActiveViewId == viewId ? g_LicenseAction : 0;
    if (action) g_LicenseAction = 0;
    pthread_mutex_unlock(&g_ContextMutex);
    return action;
}
JNIEXPORT jstring JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeLicenseKey(JNIEnv* env, jclass, jlong viewId) {
    pthread_mutex_lock(&g_ContextMutex);
    jstring key = env->NewStringUTF(g_ActiveViewId == viewId ? g_LicenseInput : "");
    pthread_mutex_unlock(&g_ContextMutex);
    return key;
}
JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeLicensePaste(JNIEnv* env, jclass, jlong viewId, jstring text) {
    if (!text) return;
    const char* value = env->GetStringUTFChars(text, nullptr);
    if (!value) return;
    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId == viewId && !g_LicenseValid) {
        if (strlen(value) >= sizeof(g_LicenseInput)) g_LicenseMessage = "Key terlalu panjang";
        else snprintf(g_LicenseInput, sizeof(g_LicenseInput), "%s", value);
    }
    pthread_mutex_unlock(&g_ContextMutex);
    env->ReleaseStringUTFChars(text, value);
}
JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeLicenseState(JNIEnv* env, jclass, jboolean valid,
                                                          jstring message, jlong expiry, jlong remaining) {
    const char* chars = message ? env->GetStringUTFChars(message, nullptr) : nullptr;
    pthread_mutex_lock(&g_ContextMutex);
    g_LicenseValid = valid == JNI_TRUE;
    g_LicenseMessage = chars ? chars : "";
    if (g_LicenseValid) {
        g_LicenseExpiryMs = expiry;
        g_LicenseDeadline = GetMonotonicTimeSeconds() + (double)remaining / 1000.0;
        memset(g_LicenseInput, 0, sizeof(g_LicenseInput));
    } else {
        DisableLicensedFeatures();
        g_LicenseExpiryMs = 0;
        g_LicenseDeadline = 0;
    }
    pthread_mutex_unlock(&g_ContextMutex);
    if (chars) env->ReleaseStringUTFChars(message, chars);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeInit(
        JNIEnv* env, jclass clazz, jlong viewId, jfloat density, jstring iniPath,
        jboolean transparentOverlay, jboolean transparentSurface) {
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);

    if (g_ActiveViewId != 0 && g_ActiveViewId != viewId) {
        DestroyImGuiLocked();
    }
    g_ActiveViewId = viewId;
    g_TransparentOverlay = (transparentOverlay == JNI_TRUE);
    g_TransparentSurface = g_TransparentOverlay || (transparentSurface == JNI_TRUE);
    if (!g_TransparentOverlay) {
        g_StopHackThread.store(true);
    }

    if (!g_ContextCreated) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();

        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;

        if (iniPath != nullptr) {
            const char* raw_path = env->GetStringUTFChars(iniPath, nullptr);
            if (raw_path != nullptr) {
                strncpy(g_IniPath, raw_path, sizeof(g_IniPath) - 1);
                g_IniPath[sizeof(g_IniPath) - 1] = '\0';
                env->ReleaseStringUTFChars(iniPath, raw_path);
                io.IniFilename = g_IniPath;
            }
        }

        g_Scale = (density >= 1.0f) ? (float)density : 1.0f;

        ImGuiStyle& style = ImGui::GetStyle();
        ImGui::StyleColorsDark();
        style.WindowTitleAlign = ImVec2(0.5f, 0.5f);
        style.ScrollbarSize = 8.0f;
        style.WindowPadding = ImVec2(12.0f, 10.0f);
        style.ItemSpacing = ImVec2(6.0f, 6.0f);
        style.FramePadding = ImVec2(8.0f, 6.0f);
        // Soft charcoal surfaces with a muted sage accent, never pure black.
        style.Colors[ImGuiCol_Text] = ImVec4(0.94f, 0.95f, 0.93f, 1.0f);
        style.Colors[ImGuiCol_TextDisabled] = ImVec4(0.64f, 0.69f, 0.68f, 1.0f);
        style.Colors[ImGuiCol_WindowBg] = ImVec4(0.18f, 0.20f, 0.21f, 1.0f);
        style.Colors[ImGuiCol_ChildBg] = ImVec4(0.18f, 0.20f, 0.21f, 1.0f);
        style.Colors[ImGuiCol_PopupBg] = ImVec4(0.21f, 0.23f, 0.24f, 1.0f);
        style.Colors[ImGuiCol_Border] = ImVec4(0.36f, 0.40f, 0.40f, 0.65f);
        style.Colors[ImGuiCol_TitleBg] = ImVec4(0.22f, 0.26f, 0.26f, 1.0f);
        style.Colors[ImGuiCol_TitleBgActive] = ImVec4(0.25f, 0.30f, 0.29f, 1.0f);
        style.Colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.22f, 0.26f, 0.26f, 1.0f);
        style.Colors[ImGuiCol_FrameBg] = ImVec4(0.25f, 0.28f, 0.29f, 1.0f);
        style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.31f, 0.35f, 0.35f, 1.0f);
        style.Colors[ImGuiCol_FrameBgActive] = ImVec4(0.34f, 0.40f, 0.38f, 1.0f);
        style.Colors[ImGuiCol_Button] = ImVec4(0.31f, 0.37f, 0.35f, 1.0f);
        style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.39f, 0.47f, 0.44f, 1.0f);
        style.Colors[ImGuiCol_ButtonActive] = ImVec4(0.44f, 0.55f, 0.49f, 1.0f);
        style.Colors[ImGuiCol_SliderGrab] = ImVec4(0.54f, 0.78f, 0.66f, 1.0f);
        style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.68f, 0.87f, 0.74f, 1.0f);
        style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.18f, 0.20f, 0.21f, 0.0f);
        style.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.40f, 0.45f, 0.44f, 1.0f);
        style.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.52f, 0.59f, 0.56f, 1.0f);
        style.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.60f, 0.71f, 0.65f, 1.0f);
        style.Colors[ImGuiCol_Separator] = ImVec4(0.36f, 0.40f, 0.39f, 0.75f);
        style.Colors[ImGuiCol_TextSelectedBg] = ImVec4(0.34f, 0.56f, 0.47f, 0.70f);
        style.FrameRounding = 6.0f;
        style.GrabRounding = 6.0f;
        style.WindowRounding = 6.0f;
        style.TouchExtraPadding = ImVec2(4.0f, 4.0f);
        style.ScaleAllSizes(g_Scale);
        style.FontScaleDpi = g_Scale;

        g_ContextCreated = true;
    }

    if (g_RendererInitialized) {
        ImGui_ImplOpenGL3_Shutdown();
        g_RendererInitialized = false;
    }

    if (!ImGui_ImplOpenGL3_Init("#version 300 es")) {
        LOGE("ImGui_ImplOpenGL3_Init failed");
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }

    g_RendererInitialized = true;
    g_Time = 0.0;
    LOGI("ImGui initialized (GL ES 3.0, scale=%.2f, overlay=%d)", g_Scale, g_TransparentOverlay ? 1 : 0);
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeResize(
        JNIEnv* env, jclass clazz, jlong viewId, jint width, jint height) {
    (void)env;
    (void)clazz;
    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId) {
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }
    g_Width = (width > 0) ? (int)width : 1;
    g_Height = (height > 0) ? (int)height : 1;
    g_ClampWindowNextFrame = true;
    glViewport(0, 0, g_Width, g_Height);
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT jboolean JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeRender(JNIEnv* env, jclass clazz, jlong viewId) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId || !g_ContextCreated || !g_RendererInitialized || g_Width <= 0 || g_Height <= 0) {
        pthread_mutex_unlock(&g_ContextMutex);
        return JNI_FALSE;
    }

    input_bridge::ApplyPendingTextInput();

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)g_Width, (float)g_Height);

    const double now = GetMonotonicTimeSeconds();
    io.DeltaTime = (g_Time > 0.0) ? (float)(now - g_Time) : (1.0f / 60.0f);
    if (io.DeltaTime <= 0.0f) {
        io.DeltaTime = 1.0f / 60.0f;
    }
    g_Time = now;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    RenderUI();
    input_bridge::UpdateTextInputSnapshot();

    ImGui::Render();
    input_bridge::UpdateHitRects();

    glViewport(0, 0, g_Width, g_Height);
    if (g_TransparentSurface) {
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    } else {
        glClearColor(g_ClearColor.x, g_ClearColor.y, g_ClearColor.z, g_ClearColor.w);
    }
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    jboolean wantInput = io.WantTextInput ? JNI_TRUE : JNI_FALSE;
    pthread_mutex_unlock(&g_ContextMutex);
    return wantInput;
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeShutdown(JNIEnv* env, jclass clazz, jlong viewId) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId) {
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }
    g_StopHackThread.store(true);
    DestroyImGuiLocked();
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT jboolean JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeIsPointOnMenu(
        JNIEnv* env, jclass clazz, jfloat x, jfloat y) {
    (void)env;
    (void)clazz;
    return input_bridge::IsPointOnMenu(x, y) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeOnTouch(
        JNIEnv* env, jclass clazz, jlong viewId, jint action, jfloat x, jfloat y, jint toolType) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId || !g_ContextCreated) {
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }

    ImGuiIO& io = ImGui::GetIO();
    input_bridge::OnTouch(io, (int)action, x, y, (int)toolType);
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeOnGenericMotion(
        JNIEnv* env, jclass clazz, jlong viewId, jint action, jfloat x, jfloat y,
        jfloat hScroll, jfloat vScroll, jint buttonState, jint toolType) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId || !g_ContextCreated) {
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }

    ImGuiIO& io = ImGui::GetIO();
    input_bridge::OnGenericMotion(io, (int)action, x, y, hScroll, vScroll,
                                  (int)buttonState, (int)toolType);
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeOnKey(
        JNIEnv* env, jclass clazz, jlong viewId, jint keyCode, jboolean down, jint metaFlags) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId || !g_ContextCreated) {
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }

    ImGuiIO& io = ImGui::GetIO();
    input_bridge::OnKey(io, (int)keyCode, down == JNI_TRUE, (int)metaFlags);
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeOnChar(
        JNIEnv* env, jclass clazz, jlong viewId, jint codePoint) {
    (void)env;
    (void)clazz;

    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId != viewId || !g_ContextCreated || codePoint <= 0) {
        pthread_mutex_unlock(&g_ContextMutex);
        return;
    }

    input_bridge::OnChar((unsigned int)codePoint);
    pthread_mutex_unlock(&g_ContextMutex);
}

JNIEXPORT jstring JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeGetInputText(JNIEnv* env, jclass clazz) {
    (void)clazz;
    std::string text = input_bridge::GetInputText();
    return env->NewStringUTF(text.c_str());
}

JNIEXPORT jint JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeGetInputCursor(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jint)input_bridge::GetInputCursor();
}

JNIEXPORT jint JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeGetInputFlags(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jint)input_bridge::GetInputFlags();
}

JNIEXPORT jlong JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeGetAckInputSeq(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    return (jlong)input_bridge::GetAckInputSeq();
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeQueueTextEdit(
        JNIEnv* env, jclass clazz, jlong seq, jint delStart, jint delLen, jstring insertText) {
    (void)clazz;

    std::string inserted;
    if (insertText != nullptr) {
        const char* utf = env->GetStringUTFChars(insertText, nullptr);
        if (utf != nullptr) {
            inserted = utf;
            env->ReleaseStringUTFChars(insertText, utf);
        }
    }

    input_bridge::QueueTextEdit((uint64_t)seq, (int)delStart, (int)delLen, inserted);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeSetInputSelection(
        JNIEnv* env, jclass clazz, jint selStart, jint selEnd) {
    (void)env;
    (void)clazz;
    input_bridge::SetInputSelection((int)selStart, (int)selEnd);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeCommitInputText(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    input_bridge::CommitInputText();
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeCancelInputText(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    input_bridge::CancelInputText();
}

void* hack_thread(void*) {
#if defined(__aarch64__)
    CHookSetLogger([](const char* message, void*) {
        if (message != nullptr) {
            LOGI("CustomHook: %s", message);
        }
    }, nullptr);

    while (!g_StopHackThread.load() && !isLibraryLoaded("libil2cpp.so")) {
        sleep(1);
    }
    if (g_StopHackThread.load()) {
        return nullptr;
    }
    // RVAs correspond to dump.cs; they are not portable across game builds.
    pthread_mutex_lock(&g_ContextMutex);
    if (!g_StopHackThread.load()) {
        hexPatches.JumpLimit = MakePatch(0x1F49A80, "E0 E1 84 52 C0 03 5F D6");
        hexPatches.NoLowerCollision = MakePatch(0x1F4BFDC, "20 00 80 52 C0 03 5F D6");
        hexPatches.NoCornerCollision = MakePatch(0x1F4BBE8, "20 00 80 52 C0 03 5F D6");
        InstallValueHook(g_MovementUpdate, 0x1F4A008, reinterpret_cast<void*>(HookMovementUpdate));
        InstallValueHook(g_Speed, 0x1F4CEFC, reinterpret_cast<void*>(HookSpeed));
        InstallValueHook(g_Gravity, 0x1F4CF0C, reinterpret_cast<void*>(HookGravity));
        InstallValueHook(g_JumpHeight, 0x1F48694, reinterpret_cast<void*>(HookJumpHeight));
        InstallValueHook(g_LaneDuration, 0x1F493E4, reinterpret_cast<void*>(HookLaneDuration));
        InstallValueHook(g_AirJumpHeight, 0x1F48928, reinterpret_cast<void*>(HookAirJumpHeight));
        InstallValueHook(g_DiveSpeed, 0x1F48E60, reinterpret_cast<void*>(HookDiveSpeed));
        InstallValueHook(g_RollDuration, 0x1F4CF1C, reinterpret_cast<void*>(HookRollDuration));
        const uintptr_t setWallet = getAbsoluteAddress("libil2cpp.so", 0x3DFA2D4);
        if (IsExecutableTarget(setWallet, 4)) g_SetWalletCurrency = reinterpret_cast<SetWalletCurrency>(setWallet);
        InstallValueHook(g_WalletReadHook, 0x3DF9CAC, reinterpret_cast<void*>(HookWalletCurrency));
        InstallValueHook(g_ScoreMultiplier, 0x1FBC188, reinterpret_cast<void*>(HookScoreMultiplier));
        // Resolve metadata APIs only if exported by the loaded target. The
        // general power control remains available when these are absent.
        void* il2cpp = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
        if (il2cpp) {
            g_ObjectGetClass = reinterpret_cast<ObjectGetClass>(dlsym(il2cpp, "il2cpp_object_get_class"));
            g_ClassGetName = reinterpret_cast<ClassGetText>(dlsym(il2cpp, "il2cpp_class_get_name"));
            g_ClassGetNamespace = reinterpret_cast<ClassGetText>(dlsym(il2cpp, "il2cpp_class_get_namespace"));
            dlclose(il2cpp);
        }
        InstallValueHook(g_PowerDuration, 0x1F346BC, reinterpret_cast<void*>(HookPowerDuration));
        InstallValueHook(g_ActivePowerUpdate, 0x1F3526C, reinterpret_cast<void*>(HookActivePowerUpdate));
        const bool canIdentifyPower = g_PowerDuration.available && g_ObjectGetClass && g_ClassGetName && g_ClassGetNamespace;
        g_MagnetTime.available = g_JetpackTime.available = g_SneakerTime.available = canIdentifyPower;
        g_BoardTime.available = g_ScoreBoostTime.available = g_DoubleScoreTime.available = canIdentifyPower;
        InstallValueHook(g_JetpackSpeed, 0x1F4D418, reinterpret_cast<void*>(HookJetpackSpeed));
        InstallValueHook(g_Distance, 0x1FBD394, reinterpret_cast<void*>(HookDistance));
        // Currency.Clone is a managed allocation; resolve it before exposing the control.
        const uintptr_t cloneCurrency = getAbsoluteAddress("libil2cpp.so", 0x3D9A550);
        if (IsExecutableTarget(cloneCurrency, 4)) {
            g_CloneCurrency = reinterpret_cast<CloneCurrency>(cloneCurrency);
            InstallValueHook(g_FreeCurrencyPurchase, 0x250B69C, reinterpret_cast<void*>(HookPurchaseWithCurrency));
        }
        InstallValueHook(g_FreeRevive, 0x22C0840, reinterpret_cast<void*>(HookReviveCost));
        const uintptr_t reviveWithKeys = getAbsoluteAddress("libil2cpp.so", 0x218034C);
        if (IsExecutableTarget(reviveWithKeys, 4)) {
            g_ReviveWithKeys = reinterpret_cast<ReviveWithKeys>(reviveWithKeys);
            InstallValueHook(g_AutoRevive, 0x217F118, reinterpret_cast<void*>(HookReviveScreenPrepare));
        }
        InstallValueHook(g_MissionBoost, 0x246D408, reinterpret_cast<void*>(HookMissionProgress));
        InstallValueHook(g_SkipInterstitial, 0x23814E4, reinterpret_cast<void*>(HookInterstitialCheck));
        InstallValueHook(g_InterstitialHelper, 0x1FDC15C, reinterpret_cast<void*>(HookTryShowInterstitial));
        g_SkipInterstitial.available = g_SkipInterstitial.available || g_InterstitialHelper.available;
        const uintptr_t getScale = getAbsoluteAddress("libil2cpp.so", 0x22D8628);
        const uintptr_t changeScale = getAbsoluteAddress("libil2cpp.so", 0x22D82B4);
        if (IsExecutableTarget(getScale, 4) && IsExecutableTarget(changeScale, 4)) {
            g_GetTimeScale = reinterpret_cast<GetTimeScale>(getScale);
            g_ChangeTimeScale = reinterpret_cast<ChangeTimeScale>(changeScale);
            InstallValueHook(g_TimeScale, 0x22D86A8, reinterpret_cast<void*>(HookTimeScaleUpdate));
        }
        g_PatchesReady = true;
    }
    pthread_mutex_unlock(&g_ContextMutex);

    LOGI("arm64");
#endif
    return nullptr;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)vm;
    (void)reserved;

    pthread_t gameThread = 0;
    if (pthread_create(&gameThread, nullptr, hack_thread, nullptr) == 0) {
        pthread_detach(gameThread);
    }

    return JNI_VERSION_1_6;
}

} // extern "C"
