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
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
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

// Registered in JNI_OnLoad; defined in LicenseNative.cpp. Holds every license
// literal behind OBFUSCATE so none of them can reach classes.dex.
int RegisterLicenseNatives(JNIEnv* env);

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
float g_Scale = 2.0f;         // device density, from nativeInit
float g_MenuScale = 1.0f;     // user UI scale (Settings), 0.70..1.50
float g_BubbleScale = 1.0f;   // user bubble scale (Settings), 0.50..2.00
float g_AppliedUiScale = -1.0f; // internal: last applied density x menu scale
ImVec4 g_AccentColor(0.36f, 0.69f, 0.57f, 1.0f); // theme accent (Settings)
// Settings > Config: clipboard export/import handshake with Java.
int g_ConfigAction = 0; // 1 = export ready, 2 = import requested
std::string g_ConfigExportText;
std::string g_ConfigStatus; // Indonesian status line under the config buttons
bool g_ConfigDirty = false; // settings changed, persist soon
double g_ConfigSaveAt = 0.0;
bool g_ConfigLoaded = false; // settings loaded from disk once
std::string g_ConfigPath;    // sibling of imgui.ini: voidmod.cfg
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

// Tank Stars patches (constant returns, every RVA gap >= 16 bytes verified
// against dump.cs - see docs/sweep-report.md for the line references).
struct My_Patches {
    // dump.cs:6707 ProposalManager.get_IsTimerChestAvailable -> return true
    MemoryPatch TimerChestAvailable;
    // dump.cs:6718 ProposalManager.get_TimerChestTimeNeed -> return 0
    MemoryPatch TimerChestTimeNeed;
    // No Ads group (docs/sweep-report.md): policy flags, manager gates and
    // SDK entry points so no ad surface (interstitial, rewarded, banner)
    // can render while the toggle is on.
    // dump.cs:51771 AdvertisingAccessPolicy.get_CanShowInterstitial -> false
    MemoryPatch NoInterstitial;
    MemoryPatch AdsDisabledFlag;         // get_IsAdsDisabled -> true
    MemoryPatch NoAdsActiveFlag;         // get_IsNoAdsActive -> true
    MemoryPatch NoRewarded;              // get_CanShowRewarded -> false
    MemoryPatch CanShowAdOff;            // AdvertisingManager.CanShowAd -> false
    MemoryPatch VideoUnavailable;        // IsVideoAvailable -> false
    MemoryPatch NoAdsNecessary;          // NecessaryGameData.IsNoAdsActive -> true
    MemoryPatch MaxInterNotReady;        // IsInterstitialReady -> false
    MemoryPatch MaxShowInterRet;         // ShowInterstitial -> ret
    MemoryPatch MaxRewardedNotReady;     // IsRewardedAdReady -> false
    MemoryPatch MaxShowRewardedRet;      // ShowRewardedAd -> ret
    MemoryPatch BannerShowRet;           // ShowBannerView -> ret
    MemoryPatch BannerLoadRet;           // BannerClient.LoadAd -> ret
    MemoryPatch AdManagerBannerLoadRet;  // AdManagerBannerClient.LoadAd -> ret
} hexPatches;
bool isFreeChest = false;
bool isNoAds = false;
bool g_PatchesReady = false;

// Hook callbacks can run on game threads while the render thread edits controls.
// CHookFunction publishes its trampoline after redirecting the entry, so a
// callback arriving during installation waits for this separate mutex.
pthread_mutex_t g_HookInstallMutex = PTHREAD_MUTEX_INITIALIZER;

// Deferred install attempts (failed hooks/patches). Written and drained only
// by hack_thread; each retry re-rolls CustomHook's near-veneer choice, so it
// heals both transient mmap/mprotect/maps failures during game boot and
// close-prologue overlaps that failed relocation on the first pass.
std::vector<std::function<bool()>> g_InstallRetries;
template <typename T> struct ValueHook {
    std::atomic<void*> original{nullptr};
    std::atomic<bool> enabled{false};
    std::atomic<T> value;
    bool installed = false; // raw CHookFunction result, protected by g_ContextMutex
    bool available = false; // installed && dependency chain, protected by g_ContextMutex
    explicit ValueHook(T initial) : value(initial) {}
};

// ---------------------------------------------------------------------------
// Tank Stars feature states. Technique per target follows the dump.cs RVA gap:
// gap < 16 bytes -> hook (patch would clobber the next prolog), gap >= 16 ->
// patch for constant returns. Player gating uses TankHealth._isPlayerTank
// (field offset 0x44, dump.cs:34947) and the captured Tank.get_IsPlayerTank
// trampoline (dump.cs:9938) - field offsets are never mixed with RVAs.
// ---------------------------------------------------------------------------

// Player page ---------------------------------------------------------------
ValueHook<int> g_TankHP(5000);            // dump.cs:34971 TankHealth.get_HealthPoints
ValueHook<int> g_TankHPTankShadow(5000);  // dump.cs:9866 Tank.get_HealthPoints
ValueHook<int> g_TankMaxHPShadow(5000);   // dump.cs:34989 TankHealth.get_MaxHealthPoints
ValueHook<int> g_TankMaxHPTankShadow(5000); // dump.cs:9863 Tank.get_MaxHealthPoints
ValueHook<bool> g_ApplyHit(false);        // dump.cs:35005 TankHealth.ApplyHit
ValueHook<bool> g_PlayerTankProbe(false); // dump.cs:9938 capture, never enabled
ValueHook<float> g_DamageMult(1.0f);      // dump.cs:9801 Tank.get_DamageMultiplier
ValueHook<float> g_EnemyDamage(1.0f);     // dump.cs:5975 LevelManager enemy damage

// Weapon page ---------------------------------------------------------------
ValueHook<bool> g_AutoAim(false);         // dump.cs:9976
ValueHook<bool> g_ReadyShot(false);       // dump.cs:9929
ValueHook<bool> g_CooldownTurns(false);   // dump.cs:77369 (UI-bound primary)
ValueHook<bool> g_CooldownStart(false);   // dump.cs:77366 shadow
ValueHook<bool> g_RemainingCooldown(false); // dump.cs:68174 shadow
ValueHook<bool> g_CooldownFinished(false);  // dump.cs:68181 shadow
ValueHook<int> g_Shots(999);              // dump.cs:68672
ValueHook<float> g_ShotSpeed(1.0f);       // dump.cs:9808

// Match page ----------------------------------------------------------------
ValueHook<float> g_TurnRemaining(60.0f);  // dump.cs:67561 (UI-bound primary)
ValueHook<float> g_CurrentTimer(60.0f);   // dump.cs:67661 shadow
ValueHook<float> g_TimerDuration(60.0f);  // dump.cs:74229 shadow
ValueHook<bool> g_NoWind(false);          // dump.cs:65295 (UI-bound primary)
ValueHook<float> g_WindPhysics(0.0f);     // dump.cs:12239 shadow
ValueHook<float> g_WindContext(0.0f);     // dump.cs:74484 shadow
ValueHook<float> g_BotAccuracySvc(0.0f);  // dump.cs:71104 (UI-bound primary)
ValueHook<float> g_BotAccuracyData(0.0f); // dump.cs:71893 shadow (struct)

// Economy page --------------------------------------------------------------
// Wallet writes use direct CoinsWallet/GemsWallet.ChangeCurrency pointers
// (dump.cs:42805 / 42859) - setters are never hooked. ChangeCurrency is
// treated as a delta(amount) adjustment consistent with Spend()/Add();
// the assumption is documented in docs/sweep-report.md.
typedef void (*CoinsChangeFn)(void* instance, int amount, const void* method);
typedef void (*GemsChangeFn)(void* instance, int amount, const void* method);
CoinsChangeFn g_CoinsChange = nullptr;
GemsChangeFn g_GemsChange = nullptr;
std::atomic<int> g_QueuedCoins{-1}, g_QueuedGems{-1};
thread_local bool g_ApplyingCoins = false;
thread_local bool g_ApplyingGems = false;
int g_NewCoins = 9999, g_NewGems = 99;
ValueHook<int> g_WalletCoinsHook(0); // dump.cs:42802 CoinsWallet.Get
ValueHook<int> g_WalletGemsHook(0);  // dump.cs:42856 GemsWallet.Get
ValueHook<int> g_XpBoost(10);        // dump.cs:116197 ChangeExperience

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

// TankHealth._isPlayerTank instance field (dump.cs:34947, offset 0x44).
// Field offset, not an RVA - verified from the TankHealth class body.
constexpr std::uintptr_t kTankHealthIsPlayerTankOffset = 0x44;

// Gate a TankHealth instance to the local player's tank.
bool IsPlayerHealth(void* instance) {
    if (!instance) return false;
    std::uint8_t flag = 0;
    std::memcpy(&flag, static_cast<unsigned char*>(instance) + kTankHealthIsPlayerTankOffset, 1);
    return flag != 0;
}

// Gate a Tank instance through the captured get_IsPlayerTank trampoline.
bool CallIsPlayerTank(void* instance) {
    if (!instance) return false;
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(g_PlayerTankProbe.original.load(std::memory_order_acquire));
    if (!original) return false;
    return original(instance, nullptr);
}

// Tank.<IsCheatAutoAimEnabled>k__BackingField (dump.cs:9691, instance offset
// 0x212) - field offset, not an RVA. il2cpp may inline the tiny property
// getter into the aiming code, which silently defeats a hook on the getter
// alone, so the toggle also writes the backing field while the game is
// actively using a live player Tank (only called from Tank hooks below,
// never on a stale pointer).
constexpr std::uintptr_t kTankCheatAutoAimOffset = 0x212;
std::atomic<bool> g_AutoAimFieldWritten{false};

void SyncAutoAimField(void* tank) {
    if (!tank) return;
    unsigned char* p = static_cast<unsigned char*>(tank) + kTankCheatAutoAimOffset;
    if (g_AutoAim.enabled.load(std::memory_order_relaxed)) {
        *p = 1;
        g_AutoAimFieldWritten.store(true, std::memory_order_relaxed);
    } else if (g_AutoAimFieldWritten.exchange(false, std::memory_order_relaxed)) {
        *p = 0;
    }
}

// Tank.<DamageMultiplier>k__BackingField (dump.cs:9681, instance offset
// 0x204) - same inlining hazard as auto-aim: some damage paths call the
// getter, others read the field directly. While enabled the field holds
// base x slider (base captured on first touch); on disable the captured
// base is restored. The getter hook returns the same absolute product so
// the two paths can never multiply twice.
constexpr std::uintptr_t kTankDamageMultOffset = 0x204;
std::atomic<void*> g_DamageSyncTank{nullptr};
std::atomic<float> g_DamageSyncBase{1.0f};
std::atomic<bool> g_DamageFieldWritten{false};

void SyncDamageField(void* tank) {
    if (!tank) return;
    float* p = reinterpret_cast<float*>(static_cast<unsigned char*>(tank) +
                                        kTankDamageMultOffset);
    if (g_DamageMult.enabled.load(std::memory_order_relaxed)) {
        if (g_DamageSyncTank.load(std::memory_order_relaxed) != tank) {
            g_DamageSyncBase.store(*p, std::memory_order_relaxed);
            g_DamageSyncTank.store(tank, std::memory_order_relaxed);
        }
        *p = g_DamageSyncBase.load(std::memory_order_relaxed) *
             g_DamageMult.value.load(std::memory_order_relaxed);
        g_DamageFieldWritten.store(true, std::memory_order_relaxed);
    } else if (g_DamageFieldWritten.exchange(false, std::memory_order_relaxed)) {
        if (g_DamageSyncTank.load(std::memory_order_relaxed) == tank)
            *p = g_DamageSyncBase.load(std::memory_order_relaxed);
        g_DamageSyncTank.store(nullptr, std::memory_order_relaxed);
    }
}

// Player HP: TankHealth.get_HealthPoints (dump.cs:34971, gap 36 -> hook).
int HookTankHealthHP(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_TankHP));
    if (!original) return 0;
    if (instance && g_TankHP.enabled.load(std::memory_order_relaxed) && IsPlayerHealth(instance))
        return g_TankHP.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Player HP: Tank.get_HealthPoints (dump.cs:9866, gap 24 -> hook).
int HookTankHP(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_TankHPTankShadow));
    if (!original) return 0;
    bool isPlayer = instance && CallIsPlayerTank(instance);
    if (isPlayer) {
        SyncAutoAimField(instance);
        SyncDamageField(instance);
    }
    if (isPlayer && g_TankHP.enabled.load(std::memory_order_relaxed))
        return g_TankHP.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Player max HP: TankHealth.get_MaxHealthPoints (dump.cs:34989, gap 8 -> hook).
int HookTankHealthMaxHP(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_TankMaxHPShadow));
    if (!original) return 0;
    if (instance && g_TankHP.enabled.load(std::memory_order_relaxed) && IsPlayerHealth(instance))
        return g_TankHP.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Player max HP: Tank.get_MaxHealthPoints (dump.cs:9863, gap 24 -> hook).
int HookTankMaxHP(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_TankMaxHPTankShadow));
    if (!original) return 0;
    bool isPlayer = instance && CallIsPlayerTank(instance);
    if (isPlayer) {
        SyncAutoAimField(instance);
        SyncDamageField(instance);
    }
    if (isPlayer && g_TankHP.enabled.load(std::memory_order_relaxed))
        return g_TankHP.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// No Damage: TankHealth.ApplyHit (dump.cs:35005, gap 320 -> hook; damage
// intake is zeroed only for the local player's tank).
int HookApplyHit(void* instance, int damage, void* damageInfo, const void* method) {
    using Original = int (*)(void*, int, void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_ApplyHit));
    if (!original) return 0;
    if (instance && g_ApplyHit.enabled.load(std::memory_order_relaxed) && IsPlayerHealth(instance))
        damage = 0;
    return original(instance, damage, damageInfo, method);
}

// Damage: Tank.get_DamageMultiplier (dump.cs:9801, gap 8 -> hook).
float HookTankDamage(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_DamageMult));
    if (!original) return 0.0f;
    if (instance && CallIsPlayerTank(instance)) {
        // Apply or restore the backing field first so getter callers and
        // inlined field readers observe the same absolute value (base x
        // slider) - never original() x slider, which would compound.
        SyncDamageField(instance);
        if (g_DamageMult.enabled.load(std::memory_order_relaxed))
            return g_DamageSyncBase.load(std::memory_order_relaxed) *
                   g_DamageMult.value.load(std::memory_order_relaxed);
    }
    return original(instance, method);
}

// Enemy damage: LevelManager.get_EnemyDamageMultiplier (dump.cs:5975,
// gap 24 -> hook; manager-wide, no per-instance gate needed).
float HookEnemyDamage(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_EnemyDamage));
    if (!original) return 0.0f;
    if (instance && g_EnemyDamage.enabled.load(std::memory_order_relaxed))
        return original(instance, method) * g_EnemyDamage.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Auto Aim: Tank.get_IsCheatAutoAimEnabled (dump.cs:9976, gap 8 -> hook).
// The getter hook covers direct calls; SyncAutoAimField covers inlined reads
// of the backing field (dump.cs:9691 offset 0x212).
bool HookAutoAim(void* instance, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_AutoAim));
    if (!original) return false;
    bool isPlayer = instance && CallIsPlayerTank(instance);
    if (isPlayer) {
        SyncAutoAimField(instance);
        SyncDamageField(instance);
    }
    if (isPlayer && g_AutoAim.enabled.load(std::memory_order_relaxed))
        return true;
    return original(instance, method);
}

// Ready Shot: Tank.get_IsReadyForShot (dump.cs:9929, gap 8 -> hook).
bool HookReadyShot(void* instance, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_ReadyShot));
    if (!original) return false;
    bool isPlayer = instance && CallIsPlayerTank(instance);
    if (isPlayer) {
        SyncAutoAimField(instance);
        SyncDamageField(instance);
    }
    if (isPlayer && g_ReadyShot.enabled.load(std::memory_order_relaxed))
        return true;
    return original(instance, method);
}

// No Cooldown: WeaponMatchRules.get_CooldownTurns (dump.cs:77369, gap 8 ->
// hook; returns int - 0 turns of cooldown). WeaponMatchRules is a struct;
// `this` is a struct pointer that is never dereferenced here.
int HookCooldownTurns(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_CooldownTurns));
    if (!original) return 0;
    if (instance && g_CooldownTurns.enabled.load(std::memory_order_relaxed))
        return 0;
    return original(instance, method);
}

// No Cooldown shadow: WeaponMatchRules.get_StartCooldownTurns (dump.cs:77366).
int HookCooldownStart(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_CooldownStart));
    if (!original) return 0;
    if (instance && g_CooldownTurns.enabled.load(std::memory_order_relaxed))
        return 0;
    return original(instance, method);
}

// No Cooldown shadow: ProgressiveWeaponLoadoutSlotState.get_RemainingCooldownTurns
// (dump.cs:68174).
int HookRemainingCooldown(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_RemainingCooldown));
    if (!original) return 0;
    if (instance && g_CooldownTurns.enabled.load(std::memory_order_relaxed))
        return 0;
    return original(instance, method);
}

// No Cooldown shadow: ProgressiveWeaponLoadoutSlotState.get_IsCooldownFinished
// (dump.cs:68181).
bool HookCooldownFinished(void* instance, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_CooldownFinished));
    if (!original) return false;
    if (instance && g_CooldownTurns.enabled.load(std::memory_order_relaxed))
        return true;
    return original(instance, method);
}

// Shots: LegacyWeaponLoadoutSlotState.get_AvailableShotsCount (dump.cs:68672,
// gap 8 -> hook).
int HookShots(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_Shots));
    if (!original) return 0;
    if (instance && g_Shots.enabled.load(std::memory_order_relaxed))
        return g_Shots.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Shot Speed: Tank.get_WeaponMaxSpeed (dump.cs:9808, gap 60 -> hook).
float HookShotSpeed(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_ShotSpeed));
    if (!original) return 0.0f;
    bool isPlayer = instance && CallIsPlayerTank(instance);
    if (isPlayer) {
        SyncAutoAimField(instance);
        SyncDamageField(instance);
    }
    if (isPlayer && g_ShotSpeed.enabled.load(std::memory_order_relaxed))
        return original(instance, method) * g_ShotSpeed.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Turn Time: ArenaLevelTimer.get_RemainingTurnTime (dump.cs:67561, gap 28).
float HookTurnRemaining(void* instance, const void* method) {
    return CallValueHook(g_TurnRemaining, instance, method);
}

// Turn Time shadow: LevelTimer.get_CurrentTimerTime (dump.cs:67661).
float HookCurrentTimer(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_CurrentTimer));
    if (!original) return 0.0f;
    if (instance && g_TurnRemaining.enabled.load(std::memory_order_relaxed))
        return g_TurnRemaining.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Turn Time shadow: CommonLevelSettings.get_TimerDuration (dump.cs:74229).
float HookTimerDuration(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_TimerDuration));
    if (!original) return 0.0f;
    if (instance && g_TurnRemaining.enabled.load(std::memory_order_relaxed))
        return g_TurnRemaining.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// No Wind: LevelWeatherManager.get_WindVelocity (dump.cs:65295, gap 48).
float HookWindWeather(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_NoWind));
    if (!original) return 0.0f;
    if (instance && g_NoWind.enabled.load(std::memory_order_relaxed))
        return 0.0f;
    return original(instance, method);
}

// No Wind shadow: MovementsPhysics.get_WindVelocity (dump.cs:12239).
float HookWindPhysics(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_WindPhysics));
    if (!original) return 0.0f;
    if (instance && g_NoWind.enabled.load(std::memory_order_relaxed))
        return 0.0f;
    return original(instance, method);
}

// No Wind shadow: LevelContext.get_WindVelocity (dump.cs:74484).
float HookWindContext(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_WindContext));
    if (!original) return 0.0f;
    if (instance && g_NoWind.enabled.load(std::memory_order_relaxed))
        return 0.0f;
    return original(instance, method);
}

// Bot Accuracy: AccuracyDynamicDifficultyService.get_CurrentBotAccuracy
// (dump.cs:71104, gap 20 -> hook).
float HookBotAccuracy(void* instance, const void* method) {
    return CallValueHook(g_BotAccuracySvc, instance, method);
}

// Bot Accuracy shadow: DynamicDifficultyData.get_CurrentBotAccuracy
// (dump.cs:71893; struct instance pointer, never dereferenced).
float HookBotAccuracyData(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_BotAccuracyData));
    if (!original) return 0.0f;
    if (instance && g_BotAccuracySvc.enabled.load(std::memory_order_relaxed))
        return g_BotAccuracySvc.value.load(std::memory_order_relaxed);
    return original(instance, method);
}

// Set Coins: CoinsWallet.Get (dump.cs:42802, gap 120). When a target balance
// is queued, write the delta through the direct ChangeCurrency pointer and
// re-read the real balance. thread_local guard prevents recursion if the
// setter reads the getter back.
int HookWalletCoinsGet(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_WalletCoinsHook));
    if (!original) return 0;
    if (instance && g_CoinsChange && !g_ApplyingCoins) {
        int target = g_QueuedCoins.exchange(-1, std::memory_order_acq_rel);
        if (target >= 0) {
            int current = original(instance, method);
            int delta = target - current;
            if (delta != 0) {
                g_ApplyingCoins = true;
                g_CoinsChange(instance, delta, nullptr);
                g_ApplyingCoins = false;
                return original(instance, method);
            }
            return current;
        }
    }
    return original(instance, method);
}

// Set Gems: GemsWallet.Get (dump.cs:42856, gap 120) - same queue pattern.
int HookWalletGemsGet(void* instance, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_WalletGemsHook));
    if (!original) return 0;
    if (instance && g_GemsChange && !g_ApplyingGems) {
        int target = g_QueuedGems.exchange(-1, std::memory_order_acq_rel);
        if (target >= 0) {
            int current = original(instance, method);
            int delta = target - current;
            if (delta != 0) {
                g_ApplyingGems = true;
                g_GemsChange(instance, delta, nullptr);
                g_ApplyingGems = false;
                return original(instance, method);
            }
            return current;
        }
    }
    return original(instance, method);
}

// XP Boost: UserProgressionService.ChangeExperience (dump.cs:116197,
// gap 728 -> hook). Positive deltas are multiplied; penalties pass through.
void HookChangeExperience(void* instance, int delta, const void* method) {
    using Original = void (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_XpBoost));
    if (!original) return;
    if (instance && delta > 0 && g_XpBoost.enabled.load(std::memory_order_relaxed)) {
        int multiplier = std::min(1000, std::max(1, g_XpBoost.value.load(std::memory_order_relaxed)));
        delta = delta > INT_MAX / multiplier ? INT_MAX : delta * multiplier;
    }
    original(instance, delta, method);
}

// Player gate capture: Tank.get_IsPlayerTank (dump.cs:9938, gap 124). Pure
// passthrough - only its trampoline is consumed by the Tank hooks above.
bool HookIsPlayerTankProbe(void* instance, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_PlayerTankProbe));
    if (!original) return false;
    bool isPlayer = original(instance, method);
    // The game is querying this exact instance right now, so it is safe to
    // keep the auto-aim backing field in sync here (live object only).
    if (isPlayer) {
        SyncAutoAimField(instance);
        SyncDamageField(instance);
    }
    return isPlayer;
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

template <typename T> bool TryInstallValueHook(ValueHook<T>& state, uintptr_t rva, void* callback) {
    uintptr_t address = getAbsoluteAddress("libil2cpp.so", rva);
    if (!IsExecutableTarget(address, 20)) return false;
    void* original = nullptr;
    pthread_mutex_lock(&g_HookInstallMutex);
    int result = hook(reinterpret_cast<void*>(address), callback, &original);
    if (result == CHOOK_OK && original) {
        state.original.store(original, std::memory_order_release);
        state.installed = true;
        state.available = true;
        pthread_mutex_unlock(&g_HookInstallMutex);
        return true;
    }
    pthread_mutex_unlock(&g_HookInstallMutex);
    LOGE("Hook failed at RVA 0x%lx: %d (queued for retry)", (unsigned long)rva, result);
    return false;
}

template <typename T> void InstallValueHook(ValueHook<T>& state, uintptr_t rva, void* callback) {
    if (TryInstallValueHook(state, rva, callback)) return;
    g_InstallRetries.push_back([&state, rva, callback]() {
        return TryInstallValueHook(state, rva, callback);
    });
}

// Creates a constant-return patch now, or queues recreation until the target
// mapping is ready (the first pass can run while libil2cpp is still being
// mapped). Replaced only while the owning toggle is off, so a live patch is
// never swapped from under the user.
void RetryPatch(uintptr_t rva, const char* hex, MemoryPatch* slot) {
    *slot = MakePatch(rva, hex);
    if (slot->isValid()) return;
    LOGE("Patch target not ready at RVA 0x%lx (queued for retry)", (unsigned long)rva);
    g_InstallRetries.push_back([slot, rva, hex]() {
        if (isFreeChest || isNoAds) return true; // toggle active: drop the retry
        *slot = MakePatch(rva, hex);
        if (slot->isValid()) return true;
        LOGE("Patch retry failed at RVA 0x%lx", (unsigned long)rva);
        return false;
    });
}

// Recomputes every chained toggle from the raw install results. Idempotent:
// called after the first pass and again after every retry round so a hook
// that only succeeded on a later attempt un-greys its whole group.
void FinalizeAvailability() {
    g_TankHP.available = g_TankHP.installed && g_TankHPTankShadow.installed &&
                         g_TankMaxHPShadow.installed && g_TankMaxHPTankShadow.installed &&
                         g_PlayerTankProbe.installed;
    g_CooldownTurns.available = g_CooldownTurns.installed && g_CooldownStart.installed &&
                                g_RemainingCooldown.installed && g_CooldownFinished.installed;
    g_TurnRemaining.available = g_TurnRemaining.installed && g_CurrentTimer.installed &&
                                g_TimerDuration.installed;
    g_NoWind.available = g_NoWind.installed && g_WindPhysics.installed &&
                         g_WindContext.installed;
    g_BotAccuracySvc.available = g_BotAccuracySvc.installed && g_BotAccuracyData.installed;
    g_DamageMult.available = g_DamageMult.installed && g_PlayerTankProbe.installed;
    g_AutoAim.available = g_AutoAim.installed && g_PlayerTankProbe.installed;
    g_ReadyShot.available = g_ReadyShot.installed && g_PlayerTankProbe.installed;
    g_ShotSpeed.available = g_ShotSpeed.installed && g_PlayerTankProbe.installed;
}

// ---------------------------------------------------------------------------
// Design system (full visual rebuild, not a recolor of stock widgets):
// dark layered surfaces, accent-driven state, rounded cards. Every
// dimension flows through U() = density x menu scale, so Settings scales
// the whole UI; fonts follow via style.FontScaleMain/Dpi.
float U(float x) { return x * g_Scale * g_MenuScale; }

struct Theme {
    ImVec4 accent, accentHover, accentPressed, accentSoft, onAccent;
    ImVec4 window, card, row, rowHover, border;
    ImVec4 text, textDim, textFaint;
    ImVec4 ok, danger;
};
Theme g_Theme;

ImVec4 MixColor(const ImVec4& a, const ImVec4& b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}
ImVec4 WithAlpha(const ImVec4& c, float a) { return ImVec4(c.x, c.y, c.z, a); }

double GetMonotonicTimeSeconds(); // defined below the UI block

// Rebuilds the derived palette from the user accent (Settings > Tema).
void ApplyAccent(const ImVec4& accent) {
    g_AccentColor = ImVec4(accent.x, accent.y, accent.z, 1.0f);
    Theme& t = g_Theme;
    t.accent = g_AccentColor;
    t.accentHover = MixColor(g_AccentColor, ImVec4(1, 1, 1, 1), 0.14f);
    t.accentPressed = MixColor(g_AccentColor, ImVec4(0, 0, 0, 1), 0.20f);
    t.accentSoft = WithAlpha(g_AccentColor, 0.16f);
    t.onAccent = ImVec4(0.06f, 0.08f, 0.08f, 1.0f);
    t.window = ImVec4(0.070f, 0.080f, 0.085f, 1.0f);
    t.card = ImVec4(0.100f, 0.115f, 0.122f, 1.0f);
    t.row = ImVec4(0.130f, 0.147f, 0.155f, 1.0f);
    t.rowHover = MixColor(t.row, ImVec4(1, 1, 1, 1), 0.07f);
    t.border = ImVec4(1, 1, 1, 0.08f);
    t.text = ImVec4(0.93f, 0.95f, 0.95f, 1.0f);
    t.textDim = ImVec4(0.62f, 0.67f, 0.68f, 1.0f);
    t.textFaint = ImVec4(0.45f, 0.50f, 0.51f, 1.0f);
    t.ok = ImVec4(0.44f, 0.85f, 0.62f, 1.0f);
    t.danger = ImVec4(0.96f, 0.46f, 0.48f, 1.0f);
    g_ClearColor = ImVec4(t.window.x, t.window.y, t.window.z, 1.0f);
}

// Rebuilds the ImGui style when density x menu scale changes; theme colors
// are reapplied every call (cheap) so accent edits show immediately.
void ApplyUiStyle() {
    ImGuiStyle& style = ImGui::GetStyle();
    const float want = g_Scale * g_MenuScale;
    if (want != g_AppliedUiScale) {
        ImGuiStyle base;
        base.WindowPadding = ImVec2(0, 0); // chrome positions content itself
        base.ItemSpacing = ImVec2(8, 8);
        base.ItemInnerSpacing = ImVec2(6, 6);
        base.FramePadding = ImVec2(10, 7);
        base.ScrollbarSize = 7.0f;
        base.TouchExtraPadding = ImVec2(5, 5);
        base.WindowRounding = 14.0f;
        base.ChildRounding = 12.0f;
        base.FrameRounding = 10.0f;
        base.GrabRounding = 10.0f;
        base.PopupRounding = 12.0f;
        base.ScrollbarRounding = 7.0f;
        base.WindowBorderSize = 0.0f;
        base.ChildBorderSize = 1.0f;
        base.PopupBorderSize = 1.0f;
        base.DisabledAlpha = 0.45f;
        base.ScaleAllSizes(want);
        base.FontScaleDpi = g_Scale;
        base.FontScaleMain = g_MenuScale;
        style = base;
        g_AppliedUiScale = want;
    }
    const Theme& t = g_Theme;
    style.Colors[ImGuiCol_Text] = t.text;
    style.Colors[ImGuiCol_TextDisabled] = t.textDim;
    style.Colors[ImGuiCol_WindowBg] = t.window;
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    style.Colors[ImGuiCol_PopupBg] = t.card;
    style.Colors[ImGuiCol_Border] = t.border;
    style.Colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    style.Colors[ImGuiCol_TitleBg] = t.window;
    style.Colors[ImGuiCol_TitleBgActive] = t.card;
    style.Colors[ImGuiCol_FrameBg] = t.row;
    style.Colors[ImGuiCol_FrameBgHovered] = t.rowHover;
    style.Colors[ImGuiCol_FrameBgActive] = MixColor(t.row, t.accent, 0.30f);
    style.Colors[ImGuiCol_Button] = t.row;
    style.Colors[ImGuiCol_ButtonHovered] = t.rowHover;
    style.Colors[ImGuiCol_ButtonActive] = MixColor(t.row, t.accent, 0.35f);
    style.Colors[ImGuiCol_Header] = t.accentSoft;
    style.Colors[ImGuiCol_HeaderHovered] = WithAlpha(t.accent, 0.30f);
    style.Colors[ImGuiCol_HeaderActive] = WithAlpha(t.accent, 0.45f);
    style.Colors[ImGuiCol_CheckMark] = t.accent;
    style.Colors[ImGuiCol_SliderGrab] = t.accent;
    style.Colors[ImGuiCol_SliderGrabActive] = t.accentHover;
    style.Colors[ImGuiCol_Separator] = WithAlpha(ImVec4(1, 1, 1, 1), 0.08f);
    style.Colors[ImGuiCol_SeparatorHovered] = WithAlpha(t.accent, 0.50f);
    style.Colors[ImGuiCol_SeparatorActive] = t.accent;
    style.Colors[ImGuiCol_ResizeGrip] = t.accentSoft;
    style.Colors[ImGuiCol_ResizeGripHovered] = WithAlpha(t.accent, 0.40f);
    style.Colors[ImGuiCol_ResizeGripActive] = t.accent;
    style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    style.Colors[ImGuiCol_ScrollbarGrab] = WithAlpha(ImVec4(1, 1, 1, 1), 0.16f);
    style.Colors[ImGuiCol_ScrollbarGrabHovered] = WithAlpha(ImVec4(1, 1, 1, 1), 0.28f);
    style.Colors[ImGuiCol_ScrollbarGrabActive] = WithAlpha(t.accent, 0.75f);
    style.Colors[ImGuiCol_TextSelectedBg] = t.accentSoft;
    style.Colors[ImGuiCol_NavHighlight] = t.accent;
    style.Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
}

// Primary call-to-action button (accent fill, dark label).
bool AccentButton(const char* label, const ImVec2& size) {
    ImGui::PushStyleColor(ImGuiCol_Button, g_Theme.accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, g_Theme.accentHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, g_Theme.accentPressed);
    ImGui::PushStyleColor(ImGuiCol_Text, g_Theme.onAccent);
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return clicked;
}

// Pill switch row: label left, track right. Hover adds a faint surface;
// disabled state dims everything through style.DisabledAlpha.
bool ToggleRow(const char* label, bool* value) {
    ImGui::PushID(label);
    const float width = ImMax(1.0f, ImGui::GetContentRegionAvail().x);
    const float trackW = U(44.0f), trackH = U(24.0f);
    const float labelWidth = ImMax(1.0f, width - trackW - U(26.0f));
    const ImVec2 labelSize = ImGui::CalcTextSize(label, nullptr, false, labelWidth);
    const float h = ImMax(U(34.0f), labelSize.y + U(16.0f));
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##toggle", ImVec2(width, h),
                                                ImGuiButtonFlags_EnableNav);
    if (clicked) *value = !*value;
    const bool disabled = ImGui::IsItemDisabled();
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const Theme& t = g_Theme;
    const float dim = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
    if (hovered && !disabled)
        draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h),
                            ImGui::GetColorU32(WithAlpha(ImVec4(1, 1, 1, 1), 0.045f)),
                            U(10.0f));
    const ImVec2 trackMax(pos.x + width - U(10.0f), pos.y + h * 0.5f);
    const ImVec2 trackMin(trackMax.x - trackW, trackMax.y - trackH * 0.5f);
    const ImVec4 trackCol = *value ? WithAlpha(t.accent, dim) : WithAlpha(t.row, dim);
    draw->AddRectFilled(trackMin, trackMax, ImGui::GetColorU32(trackCol), trackH * 0.5f);
    if (*value)
        draw->AddRect(trackMin, trackMax,
                      ImGui::GetColorU32(WithAlpha(t.accent, 0.35f * dim)),
                      trackH * 0.5f, 0, U(1.5f));
    const float knobR = trackH * 0.36f;
    const float knobX = *value ? trackMax.x - trackH * 0.5f : trackMin.x + trackH * 0.5f;
    draw->AddCircleFilled(ImVec2(knobX, trackMin.y + trackH * 0.5f), knobR,
                          ImGui::GetColorU32(WithAlpha(ImVec4(1, 1, 1, 1), dim)), 24);
    const ImVec4 clip(pos.x + U(10.0f), pos.y, trackMin.x - U(8.0f), pos.y + h);
    draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                  ImVec2(pos.x + U(10.0f), pos.y + (h - labelSize.y) * 0.5f),
                  ImGui::GetColorU32(WithAlpha(t.text, dim)), label, nullptr,
                  labelWidth, &clip);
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

// Core flip for a patch group: always performs the transition, rolls the
// whole group back to "off" on any failure (shared by UI and config import).
bool ApplyPatchGroupValue(bool want, bool* enabled, MemoryPatch** patches, int count) {
    bool ready = g_PatchesReady;
    for (int i = 0; i < count; ++i)
        if (!patches[i] || !patches[i]->isValid()) ready = false;
    if (!ready) return false;
    bool ok = true;
    for (int i = 0; i < count; ++i)
        ok = (want ? patches[i]->Modify() : patches[i]->Restore()) && ok;
    if (!ok) {
        for (int i = 0; i < count; ++i)
            if (patches[i]->isValid()) patches[i]->Restore();
        *enabled = false;
        LOGE("Failed to toggle patch group");
        return false;
    }
    *enabled = want;
    for (int i = 0; i < count; ++i) {
        if (patches[i] && patches[i]->isValid()) {
            char* begin = reinterpret_cast<char*>(patches[i]->get_TargetAddress());
            __builtin___clear_cache(begin, begin + patches[i]->get_PatchSize());
        }
    }
    return true;
}

// One toggle flips a group of related patches together (Free Chest applies or
// restores both single-instruction patches as a unit and rolls back on error).
void PatchGroupCheckbox(const char* label, bool* enabled, MemoryPatch** patches, int count) {
    bool ready = g_PatchesReady;
    for (int i = 0; i < count; ++i) {
        if (!patches[i] || !patches[i]->isValid()) ready = false;
    }
    ImGui::BeginDisabled(!ready);
    if (ToggleRow(label, enabled)) {
        // ToggleRow already flipped *enabled; force the real transition.
        const bool want = *enabled;
        bool ok = true;
        for (int i = 0; i < count; ++i)
            ok = (want ? patches[i]->Modify() : patches[i]->Restore()) && ok;
        if (!ok) {
            for (int i = 0; i < count; ++i)
                if (patches[i]->isValid()) patches[i]->Restore();
            *enabled = false;
            LOGE("Failed to toggle patch group: %s", label);
        }
        for (int i = 0; i < count; ++i) {
            if (patches[i] && patches[i]->isValid()) {
                char* begin = reinterpret_cast<char*>(patches[i]->get_TargetAddress());
                __builtin___clear_cache(begin, begin + patches[i]->get_PatchSize());
            }
        }
    }
    ImGui::EndDisabled();
}

// Sidebar/rail navigation item: pill background, accent indicator bar.
bool NavigationItem(const char* label, bool selected, float width) {
    const float h = U(36.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(label, ImVec2(width, h),
                                                ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Theme& t = g_Theme;
    if (selected) {
        dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h),
                          ImGui::GetColorU32(t.accentSoft), U(10.0f));
        dl->AddRectFilled(ImVec2(pos.x + U(3.0f), pos.y + h * 0.24f),
                          ImVec2(pos.x + U(6.0f), pos.y + h * 0.76f),
                          ImGui::GetColorU32(t.accent), U(2.0f));
    } else if (hovered) {
        dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h),
                          ImGui::GetColorU32(WithAlpha(ImVec4(1, 1, 1, 1), 0.05f)),
                          U(10.0f));
    }
    const ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                ImVec2(pos.x + U(14.0f), pos.y + (h - ts.y) * 0.5f),
                ImGui::GetColorU32(selected ? t.accent : t.textDim), label);
    return clicked;
}

// Rounded card around a control group. Content renders into draw channel 1;
// the background is painted into channel 0 at CardEnd when the height is
// known, so the surface always sits behind the controls.
static ImDrawListSplitter g_CardSplitter;
static ImVec2 g_CardStart;
static float g_CardWidth = 0.0f;

void CardBegin(const char* id, const char* title) {
    ImGui::PushID(id);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    g_CardStart = ImGui::GetCursorScreenPos();
    g_CardWidth = ImGui::GetContentRegionAvail().x;
    if (title && title[0]) {
        ImGui::TextColored(g_Theme.textDim, "%s", title);
        ImGui::Dummy(ImVec2(0.0f, U(6.0f)));
    }
}

void CardEnd() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const ImVec2 end(g_CardStart.x + g_CardWidth, cursor.y + U(8.0f));
    dl->ChannelsSetCurrent(0);
    dl->AddRectFilled(g_CardStart, end, ImGui::GetColorU32(g_Theme.card), U(14.0f));
    dl->AddRect(g_CardStart, end, ImGui::GetColorU32(g_Theme.border), U(14.0f),
                0, U(1.0f));
    dl->ChannelsMerge();
    ImGui::PopID();
    ImGui::Dummy(ImVec2(0.0f, U(12.0f)));
}

// ---------------------------------------------------------------------------
// Config: clipboard export/import (features + settings) and local settings
// persistence. The on-disk file keeps ONLY scale/theme - feature states
// travel through the clipboard so no cheat state is ever written to disk.

void MarkConfigDirty() {
    g_ConfigDirty = true;
    g_ConfigSaveAt = GetMonotonicTimeSeconds() + 1.0;
}

void EnsureConfigPath() {
    if (!g_ConfigPath.empty()) return;
    if (g_IniPath[0] == '\0') return;
    std::string p(g_IniPath);
    const size_t slash = p.find_last_of('/');
    g_ConfigPath = (slash == std::string::npos ? std::string(".") : p.substr(0, slash))
                   + "/voidmod.cfg";
}

std::string SerializeSettings() {
    char buf[192];
    std::string s = "voidmod=1\n";
    snprintf(buf, sizeof(buf), "menuScale=%.2f\nbubbleScale=%.2f\naccent=%.3f,%.3f,%.3f\n",
             g_MenuScale, g_BubbleScale, g_AccentColor.x, g_AccentColor.y,
             g_AccentColor.z);
    return s + buf;
}

// Full clipboard payload: settings plus every user-facing feature state.
std::string SerializeConfig() {
    char buf[192];
    std::string s = SerializeSettings();
    auto addB = [&](const char* n, bool on) {
        snprintf(buf, sizeof(buf), "%s=%d\n", n, on ? 1 : 0);
        s += buf;
    };
    auto addI = [&](const char* n, int v) {
        snprintf(buf, sizeof(buf), "%s=%d\n", n, v);
        s += buf;
    };
    auto addF = [&](const char* n, float v) {
        snprintf(buf, sizeof(buf), "%s=%.4f\n", n, v);
        s += buf;
    };
    using std::memory_order_relaxed;
    addB("tankhp.on", g_TankHP.enabled.load(memory_order_relaxed));
    addI("tankhp.val", g_TankHP.value.load(memory_order_relaxed));
    addB("nodamage.on", g_ApplyHit.enabled.load(memory_order_relaxed));
    addB("damage.on", g_DamageMult.enabled.load(memory_order_relaxed));
    addF("damage.val", g_DamageMult.value.load(memory_order_relaxed));
    addB("enemydamage.on", g_EnemyDamage.enabled.load(memory_order_relaxed));
    addF("enemydamage.val", g_EnemyDamage.value.load(memory_order_relaxed));
    addB("autoaim.on", g_AutoAim.enabled.load(memory_order_relaxed));
    addB("readyshot.on", g_ReadyShot.enabled.load(memory_order_relaxed));
    addB("nocooldown.on", g_CooldownTurns.enabled.load(memory_order_relaxed));
    addB("shots.on", g_Shots.enabled.load(memory_order_relaxed));
    addI("shots.val", g_Shots.value.load(memory_order_relaxed));
    addB("shotspeed.on", g_ShotSpeed.enabled.load(memory_order_relaxed));
    addF("shotspeed.val", g_ShotSpeed.value.load(memory_order_relaxed));
    addB("turntime.on", g_TurnRemaining.enabled.load(memory_order_relaxed));
    addF("turntime.val", g_TurnRemaining.value.load(memory_order_relaxed));
    addB("nowind.on", g_NoWind.enabled.load(memory_order_relaxed));
    addB("botaccuracy.on", g_BotAccuracySvc.enabled.load(memory_order_relaxed));
    addF("botaccuracy.val", g_BotAccuracySvc.value.load(memory_order_relaxed));
    addB("xpboost.on", g_XpBoost.enabled.load(memory_order_relaxed));
    addI("xpboost.val", g_XpBoost.value.load(memory_order_relaxed));
    addB("freechest", isFreeChest);
    addB("noads", isNoAds);
    addI("coins.set", g_NewCoins);
    addI("gems.set", g_NewGems);
    return s;
}

bool ConfigBool(const std::string& v) { return v == "1" || v == "true"; }

// Applies one key=value line. Returns false for unknown keys.
bool ApplyConfigEntry(const std::string& k, const std::string& v) {
    using std::memory_order_relaxed;
    if (k == "voidmod") return true;
    if (k == "menuScale") {
        g_MenuScale = ImClamp(strtof(v.c_str(), nullptr), 0.70f, 1.50f);
        return true;
    }
    if (k == "bubbleScale") {
        g_BubbleScale = ImClamp(strtof(v.c_str(), nullptr), 0.50f, 2.00f);
        return true;
    }
    if (k == "accent") {
        float r = 0, g = 0, b = 0;
        if (sscanf(v.c_str(), "%f,%f,%f", &r, &g, &b) == 3 &&
            std::isfinite(r) && std::isfinite(g) && std::isfinite(b)) {
            ApplyAccent(ImVec4(ImClamp(r, 0.0f, 1.0f), ImClamp(g, 0.0f, 1.0f),
                               ImClamp(b, 0.0f, 1.0f), 1.0f));
            return true;
        }
        return false;
    }
    // Feature toggles and values (Settings sits behind the license gate,
    // and nativeConfigImport re-checks it before calling us).
    if (k == "tankhp.on") { g_TankHP.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "tankhp.val") { int n = atoi(v.c_str()); if (n < 0) return false; g_TankHP.value.store(n, memory_order_relaxed); return true; }
    if (k == "nodamage.on") { g_ApplyHit.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "damage.on") { g_DamageMult.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "damage.val") { float f = strtof(v.c_str(), nullptr); if (!std::isfinite(f)) return false; g_DamageMult.value.store(f, memory_order_relaxed); return true; }
    if (k == "enemydamage.on") { g_EnemyDamage.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "enemydamage.val") { float f = strtof(v.c_str(), nullptr); if (!std::isfinite(f)) return false; g_EnemyDamage.value.store(f, memory_order_relaxed); return true; }
    if (k == "autoaim.on") { g_AutoAim.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "readyshot.on") { g_ReadyShot.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "nocooldown.on") { g_CooldownTurns.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "shots.on") { g_Shots.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "shots.val") { int n = atoi(v.c_str()); if (n < 0) return false; g_Shots.value.store(n, memory_order_relaxed); return true; }
    if (k == "shotspeed.on") { g_ShotSpeed.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "shotspeed.val") { float f = strtof(v.c_str(), nullptr); if (!std::isfinite(f)) return false; g_ShotSpeed.value.store(f, memory_order_relaxed); return true; }
    if (k == "turntime.on") { g_TurnRemaining.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "turntime.val") { float f = strtof(v.c_str(), nullptr); if (!std::isfinite(f)) return false; g_TurnRemaining.value.store(f, memory_order_relaxed); return true; }
    if (k == "nowind.on") { g_NoWind.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "botaccuracy.on") { g_BotAccuracySvc.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "botaccuracy.val") { float f = strtof(v.c_str(), nullptr); if (!std::isfinite(f)) return false; g_BotAccuracySvc.value.store(f, memory_order_relaxed); return true; }
    if (k == "xpboost.on") { g_XpBoost.enabled.store(ConfigBool(v), memory_order_relaxed); return true; }
    if (k == "xpboost.val") { int n = atoi(v.c_str()); if (n < 0) return false; g_XpBoost.value.store(n, memory_order_relaxed); return true; }
    if (k == "freechest") {
        MemoryPatch* group[2] = {&hexPatches.TimerChestAvailable, &hexPatches.TimerChestTimeNeed};
        if (ConfigBool(v) != isFreeChest) return ApplyPatchGroupValue(ConfigBool(v), &isFreeChest, group, 2);
        return true;
    }
    if (k == "noads") {
        MemoryPatch* group[] = {
            &hexPatches.NoInterstitial, &hexPatches.AdsDisabledFlag,
            &hexPatches.NoAdsActiveFlag, &hexPatches.NoRewarded,
            &hexPatches.CanShowAdOff, &hexPatches.VideoUnavailable,
            &hexPatches.NoAdsNecessary, &hexPatches.MaxInterNotReady,
            &hexPatches.MaxShowInterRet, &hexPatches.MaxRewardedNotReady,
            &hexPatches.MaxShowRewardedRet, &hexPatches.BannerShowRet,
            &hexPatches.BannerLoadRet, &hexPatches.AdManagerBannerLoadRet};
        if (ConfigBool(v) != isNoAds)
            return ApplyPatchGroupValue(ConfigBool(v), &isNoAds, group,
                                        (int)(sizeof(group) / sizeof(group[0])));
        return true;
    }
    if (k == "coins.set") { int n = atoi(v.c_str()); if (n < 0) return false; g_NewCoins = n; return true; }
    if (k == "gems.set") { int n = atoi(v.c_str()); if (n < 0) return false; g_NewGems = n; return true; }
    return false;
}

// Parses a clipboard payload. Returns applied line count, or -1 when the
// header is missing (not a Void Mod config).
int ApplyConfig(const std::string& text) {
    if (text.find("voidmod=1") == std::string::npos) return -1;
    int applied = 0, unknown = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        if (ApplyConfigEntry(line.substr(0, eq), line.substr(eq + 1))) applied++;
        else unknown++;
    }
    if (unknown > 0)
        LOGE("Config: %d unknown line(s) skipped", unknown);
    MarkConfigDirty();
    return applied;
}

// Disk persistence: settings only (scale + accent), never feature states.
void LoadConfigFile() {
    EnsureConfigPath();
    if (g_ConfigPath.empty()) return;
    FILE* f = fopen(g_ConfigPath.c_str(), "rb");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof(line), f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        const size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = s.substr(0, eq);
        if (k == "menuScale" || k == "bubbleScale" || k == "accent")
            ApplyConfigEntry(k, s.substr(eq + 1));
    }
    fclose(f);
    LOGI("Config loaded: menuScale=%.2f bubbleScale=%.2f", g_MenuScale, g_BubbleScale);
}

void SaveConfigFile() {
    EnsureConfigPath();
    if (g_ConfigPath.empty()) return;
    FILE* f = fopen(g_ConfigPath.c_str(), "wb");
    if (!f) {
        LOGE("Config save failed: %s", g_ConfigPath.c_str());
        return;
    }
    const std::string data = SerializeSettings();
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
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

// Called under g_ContextMutex whenever authorization is lost. Resets every
// feature flag and restores every patch - no cheat may survive a lost license.
void DisableLicensedFeatures() {
    // Player
    g_TankHP.enabled = false;
    g_TankHPTankShadow.enabled = false;
    g_TankMaxHPShadow.enabled = false;
    g_TankMaxHPTankShadow.enabled = false;
    g_ApplyHit.enabled = false;
    g_PlayerTankProbe.enabled = false;
    g_DamageMult.enabled = false;
    g_EnemyDamage.enabled = false;
    // Weapon
    g_AutoAim.enabled = false;
    g_ReadyShot.enabled = false;
    g_CooldownTurns.enabled = false;
    g_CooldownStart.enabled = false;
    g_RemainingCooldown.enabled = false;
    g_CooldownFinished.enabled = false;
    g_Shots.enabled = false;
    g_ShotSpeed.enabled = false;
    // Match
    g_TurnRemaining.enabled = false;
    g_CurrentTimer.enabled = false;
    g_TimerDuration.enabled = false;
    g_NoWind.enabled = false;
    g_WindPhysics.enabled = false;
    g_WindContext.enabled = false;
    g_BotAccuracySvc.enabled = false;
    g_BotAccuracyData.enabled = false;
    // Economy
    g_QueuedCoins.store(-1, std::memory_order_release);
    g_QueuedGems.store(-1, std::memory_order_release);
    g_WalletCoinsHook.enabled = false;
    g_WalletGemsHook.enabled = false;
    g_XpBoost.enabled = false;
    // Restore every patch (Free Chest group + No Ads group).
    struct PatchState { bool* on; MemoryPatch* patch; };
    PatchState patches[] = {{&isFreeChest, &hexPatches.TimerChestAvailable},
                            {&isFreeChest, &hexPatches.TimerChestTimeNeed},
                            {&isNoAds, &hexPatches.NoInterstitial},
                            {&isNoAds, &hexPatches.AdsDisabledFlag},
                            {&isNoAds, &hexPatches.NoAdsActiveFlag},
                            {&isNoAds, &hexPatches.NoRewarded},
                            {&isNoAds, &hexPatches.CanShowAdOff},
                            {&isNoAds, &hexPatches.VideoUnavailable},
                            {&isNoAds, &hexPatches.NoAdsNecessary},
                            {&isNoAds, &hexPatches.MaxInterNotReady},
                            {&isNoAds, &hexPatches.MaxShowInterRet},
                            {&isNoAds, &hexPatches.MaxRewardedNotReady},
                            {&isNoAds, &hexPatches.MaxShowRewardedRet},
                            {&isNoAds, &hexPatches.BannerShowRet},
                            {&isNoAds, &hexPatches.BannerLoadRet},
                            {&isNoAds, &hexPatches.AdManagerBannerLoadRet}};
    for (auto& p : patches) {
        if (*p.on && p.patch->isValid() && p.patch->Restore()) {
            char* begin = reinterpret_cast<char*>(p.patch->get_TargetAddress());
            __builtin___clear_cache(begin, begin + p.patch->get_PatchSize());
        }
    }
    isFreeChest = false;
    isNoAds = false;
}

// Compact, draggable launcher: squircle with an accent gradient, breathing
// ring, and the split-V emblem - fully vector, scale from Settings.
void RenderMenuBubble() {
    const float screenW = ImMax(1.0f, static_cast<float>(g_Width));
    const float screenH = ImMax(1.0f, static_cast<float>(g_Height));
    const float unit = g_Scale * g_BubbleScale;
    const float size = ImClamp(54.0f * unit, 26.0f, ImMin(screenW, screenH) * 0.5f);
    if (g_BubblePos.x < 0.0f || g_BubblePos.y < 0.0f)
        g_BubblePos = ImVec2(screenW - size - 12.0f * unit, screenH * 0.4f);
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
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f * unit)) {
        g_BubbleDragging = true;
        const ImVec2 delta = ImGui::GetIO().MouseDelta;
        g_BubblePos.x = ImClamp(g_BubblePos.x + delta.x, 0.0f, ImMax(0.0f, screenW - size));
        g_BubblePos.y = ImClamp(g_BubblePos.y + delta.y, 0.0f, ImMax(0.0f, screenH - size));
    }
    if (clicked && !g_BubbleDragging) g_MenuOpen = true;
    if (ImGui::IsItemDeactivated()) g_BubbleDragging = false;

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const Theme& t = g_Theme;
    const ImVec2 c(p.x + size * 0.5f, p.y + size * 0.5f);
    const float r = size * 0.44f;
    const ImVec4 dark = MixColor(t.accent, ImVec4(0, 0, 0, 1), 0.42f);
    // Drop shadow, then the gradient squircle.
    draw->AddCircleFilled(ImVec2(c.x, c.y + size * 0.05f), r, IM_COL32(0, 0, 0, 70), 40);
    const ImVec2 boxMin(c.x - r, c.y - r), boxMax(c.x + r, c.y + r);
    draw->AddRectFilledMultiColor(boxMin, boxMax,
                                  ImGui::GetColorU32(t.accent), ImGui::GetColorU32(t.accent),
                                  ImGui::GetColorU32(dark), ImGui::GetColorU32(dark));
    draw->AddRect(boxMin, boxMax, ImGui::GetColorU32(WithAlpha(ImVec4(1, 1, 1, 1), 0.22f)),
                  size * 0.30f, 0, ImMax(1.0f, size * 0.022f));
    // Breathing ring: gentle pulse while the menu is closed.
    const float pulse = 0.5f + 0.5f * (float)std::sin(ImGui::GetTime() * 2.2);
    draw->AddRect(ImVec2(boxMin.x - size * 0.06f, boxMin.y - size * 0.06f),
                  ImVec2(boxMax.x + size * 0.06f, boxMax.y + size * 0.06f),
                  ImGui::GetColorU32(WithAlpha(t.accent, 0.10f + 0.18f * pulse)),
                  size * 0.34f, 0, ImMax(1.0f, size * 0.02f));
    // Split-V emblem in white with a shaded second stroke.
    draw->AddQuadFilled(ImVec2(c.x - size * 0.24f, c.y - size * 0.19f),
                        ImVec2(c.x - size * 0.12f, c.y - size * 0.19f),
                        ImVec2(c.x + size * 0.025f, c.y + size * 0.15f),
                        ImVec2(c.x - size * 0.04f, c.y + size * 0.23f),
                        IM_COL32(255, 255, 255, 235));
    draw->AddQuadFilled(ImVec2(c.x + size * 0.14f, c.y - size * 0.19f),
                        ImVec2(c.x + size * 0.25f, c.y - size * 0.19f),
                        ImVec2(c.x + size * 0.025f, c.y + size * 0.23f),
                        ImVec2(c.x - size * 0.025f, c.y + size * 0.12f),
                        ImGui::GetColorU32(WithAlpha(t.onAccent, 0.55f)));
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// Builds the compact license chip shown in the title bar.
void BuildLicenseChip(char* out, size_t outSize) {
    if (g_LicenseExpiryMs == 0) {
        snprintf(out, outSize, "LIFETIME");
        return;
    }
    const double left = std::max(0.0, g_LicenseDeadline - GetMonotonicTimeSeconds());
    if (left >= 86400.0) {
        const time_t expiration = static_cast<time_t>(g_LicenseExpiryMs / 1000);
        struct tm local = {};
        localtime_r(&expiration, &local);
        snprintf(out, outSize, "%02d-%02d-%04d", local.tm_mday, local.tm_mon + 1,
                 local.tm_year + 1900);
    } else {
        const int seconds = static_cast<int>(left);
        snprintf(out, outSize, "%02d:%02d:%02d", seconds / 3600, (seconds / 60) % 60,
                 seconds % 60);
    }
}

// Title bar: gradient hairline, emblem, brand, FPS, license chip, close.
// Dragging anywhere on the bar moves the window (the window is NoMove).
void DrawTitleBar(float winW) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Theme& t = g_Theme;
    const ImVec2 winPos = ImGui::GetWindowPos();
    const float tbH = U(46.0f);
    const float r = U(14.0f);
    // Accent hairline along the top edge, inset past the rounded corners.
    dl->AddRectFilledMultiColor(ImVec2(winPos.x + r, winPos.y),
                                ImVec2(winPos.x + winW - r, winPos.y + U(3.0f)),
                                ImGui::GetColorU32(t.accent),
                                ImGui::GetColorU32(WithAlpha(t.accent, 0.20f)),
                                ImGui::GetColorU32(WithAlpha(t.accent, 0.20f)),
                                ImGui::GetColorU32(t.accent));
    // Right cluster first so the drag region can stop before it.
    char chip[48];
    BuildLicenseChip(chip, sizeof(chip));
    const ImVec2 chipTs = ImGui::CalcTextSize(chip);
    const ImVec2 chipSize(chipTs.x + U(20.0f), chipTs.y + U(10.0f));
    const float closeW = U(30.0f);
    const float rightStart = winPos.x + winW - U(12.0f) - closeW - U(10.0f) - chipSize.x;
    const ImVec2 chipPos(rightStart, winPos.y + (tbH - chipSize.y) * 0.5f);
    dl->AddRectFilled(chipPos, ImVec2(chipPos.x + chipSize.x, chipPos.y + chipSize.y),
                      ImGui::GetColorU32(t.accentSoft), chipSize.y * 0.5f);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                ImVec2(chipPos.x + U(10.0f), chipPos.y + (chipSize.y - chipTs.y) * 0.5f),
                ImGui::GetColorU32(t.ok), chip);
    // FPS between brand and chip.
    char fps[32];
    snprintf(fps, sizeof(fps), "%.0f FPS", ImGui::GetIO().Framerate);
    const ImVec2 fpsTs = ImGui::CalcTextSize(fps);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                ImVec2(rightStart - U(14.0f) - fpsTs.x, winPos.y + (tbH - fpsTs.y) * 0.5f),
                ImGui::GetColorU32(t.textFaint), fps);
    // Drag region (left of the right cluster).
    ImGui::SetCursorPos(ImVec2(U(8.0f), U(5.0f)));
    const float dragW = ImMax(U(60.0f), rightStart - winPos.x - U(8.0f));
    ImGui::InvisibleButton("##drag", ImVec2(dragW, tbH - U(10.0f)));
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f)) {
        ImVec2 np = ImGui::GetWindowPos();
        np.x += ImGui::GetIO().MouseDelta.x;
        np.y += ImGui::GetIO().MouseDelta.y;
        if (g_Width > 0 && g_Height > 0) {
            const float minVisible = ImMin(U(48.0f), ImMin((float)g_Width, (float)g_Height));
            np.x = ImClamp(np.x, -winW + minVisible, (float)g_Width - minVisible);
            np.y = ImClamp(np.y, 0.0f, (float)g_Height - minVisible);
        }
        ImGui::SetWindowPos(np);
    }
    // Branding drawn over the drag region (no items, so no overlap issues).
    const ImVec2 c0(winPos.x + U(18.0f), winPos.y + tbH * 0.5f);
    const float emR = U(12.0f);
    dl->AddCircleFilled(c0, emR, ImGui::GetColorU32(t.accent), 28);
    {
        const ImVec2 vs = ImGui::CalcTextSize("V");
        dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                    ImVec2(c0.x - vs.x * 0.5f, c0.y - vs.y * 0.5f),
                    ImGui::GetColorU32(t.onAccent), "V");
    }
    const float savedScale = ImGui::GetStyle().FontScaleMain;
    ImGui::GetStyle().FontScaleMain = savedScale * 1.14f;
    const ImVec2 brandTs = ImGui::CalcTextSize("VOID MOD");
    ImGui::GetStyle().FontScaleMain = savedScale;
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize() * 1.14f,
                ImVec2(c0.x + emR + U(10.0f), winPos.y + (tbH - brandTs.y * 1.14f) * 0.5f),
                ImGui::GetColorU32(t.text), "VOID MOD");
    // Close button.
    ImGui::SetCursorScreenPos(ImVec2(winPos.x + winW - U(12.0f) - closeW,
                                     winPos.y + (tbH - U(30.0f)) * 0.5f));
    if (ImGui::Button("X", ImVec2(closeW, U(30.0f)))) g_MenuOpen = false;
    // Separator with a short accent lead-in.
    const ImVec2 sep(winPos.x, winPos.y + tbH);
    dl->AddRectFilled(sep, ImVec2(sep.x + winW, sep.y + U(1.0f)),
                      ImGui::GetColorU32(t.border));
    dl->AddRectFilled(sep, ImVec2(sep.x + U(72.0f), sep.y + U(1.5f)),
                      ImGui::GetColorU32(t.accent));
    ImGui::SetCursorPosY(tbH + U(1.0f));
}

// License screen: centered brand card with key input and primary actions.
void DrawLicenseScreen(float winW) {
    const Theme& t = g_Theme;
    const float pad = U(26.0f);
    const float contentW = winW - pad * 2.0f;
    ImGui::SetCursorPos(ImVec2(pad, U(70.0f)));
    const float savedScale = ImGui::GetStyle().FontScaleMain;
    ImGui::GetStyle().FontScaleMain = savedScale * 1.35f;
    ImGui::TextColored(t.accent, "AKSES LISENSI");
    ImGui::GetStyle().FontScaleMain = savedScale;
    ImGui::SetCursorPosX(pad);
    ImGui::TextColored(t.textDim, "Masuk untuk membuka kontrol Void Mod.");
    ImGui::SetCursorPosX(pad);
    ImGui::Dummy(ImVec2(0.0f, U(14.0f)));
    ImGui::SetCursorPosX(pad);
    ImGui::TextColored(t.textDim, "Masukan Key:");
    ImGui::SetCursorPosX(pad);
    ImGui::SetNextItemWidth(contentW);
    ImGui::InputText("##licensekey", g_LicenseInput, sizeof(g_LicenseInput),
                     ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_Password);
    ImGui::SetCursorPosX(pad);
    ImGui::Dummy(ImVec2(0.0f, U(10.0f)));
    ImGui::SetCursorPosX(pad);
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float half = ImMax(1.0f, (contentW - gap) * 0.5f);
    if (ImGui::Button("Paste", ImVec2(half, U(40.0f)))) g_LicenseAction = 1;
    ImGui::SameLine();
    if (AccentButton("Login", ImVec2(half, U(40.0f)))) {
        g_LicenseAction = 2;
        g_LicenseMessage = "Memvalidasi...";
    }
    if (!g_LicenseMessage.empty()) {
        ImGui::SetCursorPosX(pad);
        ImGui::TextWrapped("%s", g_LicenseMessage.c_str());
    }
}

// Feature card grid for the five cheat pages (unchanged semantics).
void DrawFeaturePage(int page) {
    if (page == 0) { // Player: survivability and damage output.
        CardBegin("survivability", "SURVIVABILITY");
        IntHookControl("Tank HP", "##tankhp", g_TankHP);
        BoolHookControl("No Damage", g_ApplyHit);
        CardEnd();
        CardBegin("offense", "OFFENSE");
        FloatHookControl("Damage", "##damage", g_DamageMult, 1.0f, 10.0f);
        FloatHookControl("Enemy Damage", "##enemydamage", g_EnemyDamage, 0.0f, 5.0f);
        CardEnd();
    }
    if (page == 1) { // Weapon: aim assist, readiness, cooldowns, velocity.
        CardBegin("combat", "COMBAT");
        BoolHookControl("Auto Aim", g_AutoAim);
        BoolHookControl("Ready Shot", g_ReadyShot);
        BoolHookControl("No Cooldown", g_CooldownTurns);
        CardEnd();
        CardBegin("ballistics", "BALLISTICS");
        IntHookControl("Shots", "##shots", g_Shots);
        FloatHookControl("Shot Speed", "##shotspeed", g_ShotSpeed, 1.0f, 10.0f);
        CardEnd();
    }
    if (page == 2) { // Match: turn timer, wind, bot accuracy.
        CardBegin("timer", "TIMER & WEATHER");
        FloatHookControl("Turn Time", "##turntime", g_TurnRemaining, 10.0f, 600.0f);
        BoolHookControl("No Wind", g_NoWind);
        CardEnd();
        CardBegin("ai", "OPPONENT AI");
        FloatHookControl("Bot Accuracy", "##botaccuracy", g_BotAccuracySvc, 0.0f, 1.0f);
        CardEnd();
    }
    if (page == 3) { // Economy: wallet set (queued), free chest, XP boost.
        CardBegin("wallet", "WALLET");
        ImGui::BeginDisabled(!g_CoinsChange || !g_WalletCoinsHook.available);
        ImGui::TextColored(g_Theme.textDim, "Coins");
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float setW = ImMax(U(72.0f), ImGui::GetContentRegionAvail().x * 0.30f);
        ImGui::SetNextItemWidth(-(setW + gap));
        ImGui::InputInt("##coins-to-set", &g_NewCoins);
        g_NewCoins = std::max(0, g_NewCoins);
        ImGui::SameLine();
        ImGui::Button("Set##coins", ImVec2(setW, 0));
        if (ImGui::IsItemClicked()) g_QueuedCoins.store(g_NewCoins, std::memory_order_release);
        ImGui::TextColored(g_Theme.textDim, "Gems");
        ImGui::SetNextItemWidth(-(setW + gap));
        ImGui::InputInt("##gems-to-set", &g_NewGems);
        g_NewGems = std::max(0, g_NewGems);
        ImGui::SameLine();
        ImGui::Button("Set##gems", ImVec2(setW, 0));
        if (ImGui::IsItemClicked()) g_QueuedGems.store(g_NewGems, std::memory_order_release);
        if (g_QueuedCoins.load() >= 0 || g_QueuedGems.load() >= 0) {
            ImGui::TextColored(g_Theme.textFaint, "Waiting for wallet read");
            if (ImGui::Button("Cancel Pending")) {
                g_QueuedCoins.store(-1, std::memory_order_release);
                g_QueuedGems.store(-1, std::memory_order_release);
            }
        }
        ImGui::EndDisabled();
        CardEnd();
        CardBegin("rewards", "REWARDS");
        MemoryPatch* chestPatches[2] = {&hexPatches.TimerChestAvailable,
                                        &hexPatches.TimerChestTimeNeed};
        PatchGroupCheckbox("Free Chest", &isFreeChest, chestPatches, 2);
        IntHookControl("XP Boost", "##xpboost", g_XpBoost);
        CardEnd();
    }
    if (page == 4) { // Misc: ads (policy + manager + SDK gates, client-only).
        CardBegin("ads", "ADVERTISING");
        MemoryPatch* adPatches[] = {
            &hexPatches.NoInterstitial, &hexPatches.AdsDisabledFlag,
            &hexPatches.NoAdsActiveFlag, &hexPatches.NoRewarded,
            &hexPatches.CanShowAdOff, &hexPatches.VideoUnavailable,
            &hexPatches.NoAdsNecessary, &hexPatches.MaxInterNotReady,
            &hexPatches.MaxShowInterRet, &hexPatches.MaxRewardedNotReady,
            &hexPatches.MaxShowRewardedRet, &hexPatches.BannerShowRet,
            &hexPatches.BannerLoadRet, &hexPatches.AdManagerBannerLoadRet};
        PatchGroupCheckbox("No Ads", &isNoAds, adPatches,
                           (int)(sizeof(adPatches) / sizeof(adPatches[0])));
        ImGui::TextColored(g_Theme.textFaint, "Semua iklan (interstitial, rewarded, banner)");
        CardEnd();
    }
}

// Settings page: display scale, theme accent, config import/export.
void DrawSettingsPage() {
    CardBegin("tampilan", "TAMPILAN");
    ImGui::TextColored(g_Theme.textDim, "Menu Scale");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::SliderFloat("##menu-scale", &g_MenuScale, 0.70f, 1.50f, "%.2f"))
        MarkConfigDirty();
    ImGui::TextColored(g_Theme.textFaint, "Ukuran menu utama");
    ImGui::Spacing();
    ImGui::TextColored(g_Theme.textDim, "Bubble Scale");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::SliderFloat("##bubble-scale", &g_BubbleScale, 0.50f, 2.00f, "%.2f"))
        MarkConfigDirty();
    ImGui::TextColored(g_Theme.textFaint, "Ukuran gelembung launcher");
    CardEnd();

    CardBegin("tema", "TEMA WARNA");
    static const struct { const char* name; ImVec4 col; } kPresets[] = {
        {"Emerald", {0.36f, 0.69f, 0.57f, 1.0f}},
        {"Ocean", {0.30f, 0.62f, 0.89f, 1.0f}},
        {"Violet", {0.66f, 0.52f, 0.95f, 1.0f}},
        {"Amber", {0.95f, 0.72f, 0.30f, 1.0f}},
        {"Rose", {0.93f, 0.44f, 0.55f, 1.0f}},
    };
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const int columns = 3;
    const float chipW = ImMax(1.0f, (ImGui::GetContentRegionAvail().x - (columns - 1) * gap) / columns);
    for (int i = 0; i < (int)(sizeof(kPresets) / sizeof(kPresets[0])); ++i) {
        if (i % columns != 0) ImGui::SameLine();
        const bool active = ImFabs(g_AccentColor.x - kPresets[i].col.x) < 0.02f &&
                            ImFabs(g_AccentColor.y - kPresets[i].col.y) < 0.02f &&
                            ImFabs(g_AccentColor.z - kPresets[i].col.z) < 0.02f;
        ImGui::PushID(i);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, g_Theme.accentSoft);
            ImGui::PushStyleColor(ImGuiCol_Text, g_Theme.accent);
        }
        if (ImGui::Button(kPresets[i].name, ImVec2(chipW, 0))) {
            ApplyAccent(kPresets[i].col);
            MarkConfigDirty();
        }
        if (active) ImGui::PopStyleColor(2);
        ImGui::PopID();
    }
    ImGui::Spacing();
    float col[3] = {g_AccentColor.x, g_AccentColor.y, g_AccentColor.z};
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::ColorEdit3("##custom-accent", col,
                          ImGuiColorEditFlags_Float | ImGuiColorEditFlags_NoInputs)) {
        ApplyAccent(ImVec4(col[0], col[1], col[2], 1.0f));
        MarkConfigDirty();
    }
    ImGui::TextColored(g_Theme.textFaint, "Warna aksen kustom");
    CardEnd();

    CardBegin("config", "CONFIG");
    const float cfgGap = ImGui::GetStyle().ItemSpacing.x;
    const float cfgW = ImMax(1.0f, (ImGui::GetContentRegionAvail().x - 2.0f * cfgGap) / 3.0f);
    if (ImGui::Button("Export Config", ImVec2(cfgW, 0))) {
        g_ConfigExportText = SerializeConfig();
        g_ConfigAction = 1;
        g_ConfigStatus = "Config disalin ke clipboard";
    }
    ImGui::SameLine();
    if (ImGui::Button("Import Config", ImVec2(cfgW, 0))) {
        g_ConfigAction = 2;
        g_ConfigStatus = "Membaca clipboard...";
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset Defaults", ImVec2(cfgW, 0))) {
        DisableLicensedFeatures();
        g_MenuScale = 1.0f;
        g_BubbleScale = 1.0f;
        ApplyAccent(ImVec4(0.36f, 0.69f, 0.57f, 1.0f));
        g_NewCoins = 9999;
        g_NewGems = 99;
        MarkConfigDirty();
        g_ConfigStatus = "Setelan direset";
    }
    if (!g_ConfigStatus.empty())
        ImGui::TextColored(g_Theme.textDim, "%s", g_ConfigStatus.c_str());
    ImGui::TextColored(g_Theme.textFaint,
                       "Export/Import memakai clipboard perangkat");
    CardEnd();
}

void RenderUI() {
    ApplyUiStyle();
    if (!g_ConfigLoaded) {
        g_ConfigLoaded = true;
        LoadConfigFile();
    }
    if (g_ConfigDirty && GetMonotonicTimeSeconds() >= g_ConfigSaveAt) {
        g_ConfigDirty = false;
        SaveConfigFile();
    }

    if (!g_MenuOpen) {
        RenderMenuBubble();
        return;
    }

    const float screenW = ImMax(1.0f, static_cast<float>(g_Width));
    const float screenH = ImMax(1.0f, static_cast<float>(g_Height));
    const float winW = ImClamp(U(430.0f), 260.0f, screenW - 16.0f);
    const float winH = ImClamp(U(540.0f), 260.0f, screenH - 16.0f);
    ImGui::SetNextWindowPos(ImVec2(U(16.0f), U(28.0f)), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);
    ImGui::SetNextWindowCollapsed(false, ImGuiCond_Always);
    ImGui::Begin("Void Mod", &g_MenuOpen,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (!g_MenuOpen) {
        ImGui::End();
        RenderMenuBubble();
        return;
    }

    if (g_ClampWindowNextFrame && g_Width > 0 && g_Height > 0) {
        g_ClampWindowNextFrame = false;
        const ImVec2 pos = ImGui::GetWindowPos();
        const float minVisible = ImMin(U(48.0f), ImMin(screenW, screenH));
        const float clampedX = ImClamp(pos.x, -winW + minVisible, screenW - minVisible);
        const float clampedY = ImClamp(pos.y, 0.0f, screenH - minVisible);
        if (clampedX != pos.x || clampedY != pos.y)
            ImGui::SetWindowPos(ImVec2(clampedX, clampedY));
    }

    DrawTitleBar(winW);

    if (!g_LicenseValid) {
        DrawLicenseScreen(winW);
        ImGui::End();
        return;
    }

    static const char* const pages[] = {"Player", "Weapon", "Match", "Economy", "Misc", "Settings"};
    static const char* const details[] = {"Ketahanan dan serangan", "Tembakan dan senjata",
                                         "Waktu dan cuaca", "Saldo dan progres", "Lainnya",
                                         "Tampilan, tema, config"};
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##body", ImVec2(0, 0));
    ImGui::PopStyleVar();
    const float bodyAvail = ImGui::GetContentRegionAvail().x;
    const bool compact = bodyAvail < U(580.0f);
    if (compact) {
        // Horizontal chip nav above the page (narrow windows). Fixed height
        // so the page child below still gets the remaining space.
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const int columns = bodyAvail < U(380.0f) ? 2 : 3;
        const float innerAvail = bodyAvail - 2.0f * U(12.0f);
        const float itemW = ImMax(1.0f, (innerAvail - (columns - 1) * gap) / columns);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(12.0f), U(8.0f)));
        ImGui::BeginChild("##navrow", ImVec2(0, U(52.0f)), 0, ImGuiWindowFlags_NoScrollbar);
        ImGui::PopStyleVar();
        for (int i = 0; i < 6; ++i) {
            if (i % columns != 0) ImGui::SameLine();
            if (NavigationItem(pages[i], g_SelectedPage == i, itemW)) g_SelectedPage = i;
        }
        ImGui::EndChild();
        if (!g_PatchesReady)
            ImGui::TextColored(g_Theme.textFaint, "Menunggu libil2cpp.so...");
    } else {
        const float railW = U(112.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(8.0f), U(12.0f)));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, WithAlpha(ImVec4(1, 1, 1, 1), 0.028f));
        ImGui::BeginChild("##rail", ImVec2(railW, 0));
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
        for (int i = 0; i < 6; ++i)
            if (NavigationItem(pages[i], g_SelectedPage == i, -1.0f)) g_SelectedPage = i;
        if (!g_PatchesReady)
            ImGui::TextColored(g_Theme.textFaint, "Menunggu libil2cpp.so...");
        ImGui::EndChild();
        ImGui::SameLine();
    }
    ImGui::PushID(g_SelectedPage); // Keep scroll positions separate for each page.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(14.0f), U(12.0f)));
    ImGui::BeginChild("##page", ImVec2(0, 0));
    ImGui::PopStyleVar();
    {
        const float savedScale = ImGui::GetStyle().FontScaleMain;
        ImGui::GetStyle().FontScaleMain = savedScale * 1.18f;
        ImGui::TextColored(g_Theme.text, "%s", pages[g_SelectedPage]);
        ImGui::GetStyle().FontScaleMain = savedScale;
        ImGui::TextColored(g_Theme.textFaint, "%s", details[g_SelectedPage]);
        ImGui::Dummy(ImVec2(0.0f, U(8.0f)));
    }
    if (g_SelectedPage <= 4) DrawFeaturePage(g_SelectedPage);
    else DrawSettingsPage();
    ImGui::EndChild();
    ImGui::PopID();
    ImGui::EndChild();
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
// Settings > Config: Java polls the action once per frame, moves the
// payload through the Android clipboard, and hands imports back here.
JNIEXPORT jint JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeConfigAction(JNIEnv*, jclass, jlong viewId) {
    pthread_mutex_lock(&g_ContextMutex);
    int action = (g_ActiveViewId == viewId) ? g_ConfigAction : 0;
    if (action) g_ConfigAction = 0;
    pthread_mutex_unlock(&g_ContextMutex);
    return action;
}
JNIEXPORT jstring JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeConfigText(JNIEnv* env, jclass, jlong viewId) {
    pthread_mutex_lock(&g_ContextMutex);
    jstring text = env->NewStringUTF(
            g_ActiveViewId == viewId ? g_ConfigExportText.c_str() : "");
    pthread_mutex_unlock(&g_ContextMutex);
    return text;
}
JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeConfigImport(JNIEnv* env, jclass, jlong viewId,
                                                          jstring text) {
    if (!text) return;
    const char* chars = env->GetStringUTFChars(text, nullptr);
    if (!chars) return;
    pthread_mutex_lock(&g_ContextMutex);
    if (g_ActiveViewId == viewId) {
        if (!g_LicenseValid) {
            g_ConfigStatus = "Lisensi tidak aktif";
        } else if (chars[0] == '\0') {
            g_ConfigStatus = "Clipboard kosong";
        } else {
            const int n = ApplyConfig(chars);
            if (n >= 0) {
                g_ConfigStatus = "Config diimpor (" + std::to_string(n) + " nilai)";
            } else {
                g_ConfigStatus = "Format config tidak dikenal";
            }
        }
    }
    pthread_mutex_unlock(&g_ContextMutex);
    env->ReleaseStringUTFChars(text, chars);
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
        // Full visual rebuild lives in RenderUI via ApplyUiStyle(); here we
        // only seed the theme and force the first style pass.
        ApplyAccent(g_AccentColor);
        g_AppliedUiScale = -1.0f;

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
    // isLibraryLoaded only proves one executable mapping exists; the linker
    // maps segments progressively and /proc/self/maps can be unreadable for
    // a moment under boot pressure. Wait until the highest hooked RVA sits in
    // a readable executable region so the first pass does not skip targets.
    for (int i = 0; i < 30 && !g_StopHackThread.load(); ++i) {
        uintptr_t top = getAbsoluteAddress("libil2cpp.so", 0x53B13CC);
        if (top != 0 && IsExecutableTarget(top, 20)) break;
        sleep(1);
    }
    // RVAs correspond to dump.cs; they are not portable across game builds.
    // Every line comment below is the verified dump.cs line for that RVA.
    pthread_mutex_lock(&g_ContextMutex);
    if (!g_StopHackThread.load()) {
        // --- Player ---
        // dump.cs:34971 TankHealth.get_HealthPoints (gap 36 -> hook)
        InstallValueHook(g_TankHP, 0x50F19F4, reinterpret_cast<void*>(HookTankHealthHP));
        // dump.cs:9866 Tank.get_HealthPoints (gap 24 -> hook)
        InstallValueHook(g_TankHPTankShadow, 0x52AD870, reinterpret_cast<void*>(HookTankHP));
        // dump.cs:34989 TankHealth.get_MaxHealthPoints (gap 8 -> hook)
        InstallValueHook(g_TankMaxHPShadow, 0x50F542C, reinterpret_cast<void*>(HookTankHealthMaxHP));
        // dump.cs:9863 Tank.get_MaxHealthPoints (gap 24 -> hook)
        InstallValueHook(g_TankMaxHPTankShadow, 0x52AD858, reinterpret_cast<void*>(HookTankMaxHP));
        // dump.cs:35005 TankHealth.ApplyHit (gap 320 -> hook)
        InstallValueHook(g_ApplyHit, 0x50F54AC, reinterpret_cast<void*>(HookApplyHit));
        // dump.cs:9938 Tank.get_IsPlayerTank (gap 124 -> passthrough capture)
        InstallValueHook(g_PlayerTankProbe, 0x52ADCFC, reinterpret_cast<void*>(HookIsPlayerTankProbe));
        // dump.cs:9801 Tank.get_DamageMultiplier (gap 8 -> hook)
        InstallValueHook(g_DamageMult, 0x52AD6B4, reinterpret_cast<void*>(HookTankDamage));
        // dump.cs:5975 LevelManager.get_EnemyDamageMultiplier (gap 24 -> hook)
        InstallValueHook(g_EnemyDamage, 0x51B7C44, reinterpret_cast<void*>(HookEnemyDamage));
        // --- Weapon ---
        // dump.cs:9976 Tank.get_IsCheatAutoAimEnabled (gap 8 -> hook)
        InstallValueHook(g_AutoAim, 0x52AF46C, reinterpret_cast<void*>(HookAutoAim));
        // dump.cs:9929 Tank.get_IsReadyForShot (gap 8 -> hook)
        InstallValueHook(g_ReadyShot, 0x52AF20C, reinterpret_cast<void*>(HookReadyShot));
        // dump.cs:77369 WeaponMatchRules.get_CooldownTurns (gap 8 -> hook)
        InstallValueHook(g_CooldownTurns, 0x5254A48, reinterpret_cast<void*>(HookCooldownTurns));
        // dump.cs:77366 WeaponMatchRules.get_StartCooldownTurns (gap 8 -> hook)
        InstallValueHook(g_CooldownStart, 0x5254A40, reinterpret_cast<void*>(HookCooldownStart));
        // dump.cs:68174 ProgressiveWeaponLoadoutSlotState.get_RemainingCooldownTurns
        InstallValueHook(g_RemainingCooldown, 0x520C08C, reinterpret_cast<void*>(HookRemainingCooldown));
        // dump.cs:68181 ProgressiveWeaponLoadoutSlotState.get_IsCooldownFinished
        InstallValueHook(g_CooldownFinished, 0x520C09C, reinterpret_cast<void*>(HookCooldownFinished));
        // dump.cs:68672 LegacyWeaponLoadoutSlotState.get_AvailableShotsCount
        InstallValueHook(g_Shots, 0x5210E30, reinterpret_cast<void*>(HookShots));
        // dump.cs:9808 Tank.get_WeaponMaxSpeed (gap 60 -> hook)
        InstallValueHook(g_ShotSpeed, 0x52AD6C4, reinterpret_cast<void*>(HookShotSpeed));
        // --- Match ---
        // dump.cs:67561 ArenaLevelTimer.get_RemainingTurnTime (gap 28 -> hook)
        InstallValueHook(g_TurnRemaining, 0x520693C, reinterpret_cast<void*>(HookTurnRemaining));
        // dump.cs:67661 LevelTimer.get_CurrentTimerTime (gap 8 -> hook)
        InstallValueHook(g_CurrentTimer, 0x52079F8, reinterpret_cast<void*>(HookCurrentTimer));
        // dump.cs:74229 CommonLevelSettings.get_TimerDuration (gap 8 -> hook)
        InstallValueHook(g_TimerDuration, 0x5246734, reinterpret_cast<void*>(HookTimerDuration));
        // dump.cs:65295 LevelWeatherManager.get_WindVelocity (gap 48 -> hook)
        InstallValueHook(g_NoWind, 0x51F11DC, reinterpret_cast<void*>(HookWindWeather));
        // dump.cs:12239 MovementsPhysics.get_WindVelocity (gap 8 -> hook)
        InstallValueHook(g_WindPhysics, 0x539E554, reinterpret_cast<void*>(HookWindPhysics));
        // dump.cs:74484 LevelContext.get_WindVelocity (gap 8 -> hook)
        InstallValueHook(g_WindContext, 0x5246B10, reinterpret_cast<void*>(HookWindContext));
        // dump.cs:71104 AccuracyDynamicDifficultyService.get_CurrentBotAccuracy
        InstallValueHook(g_BotAccuracySvc, 0x522B76C, reinterpret_cast<void*>(HookBotAccuracy));
        // dump.cs:71893 DynamicDifficultyData.get_CurrentBotAccuracy (struct)
        InstallValueHook(g_BotAccuracyData, 0x52300D8, reinterpret_cast<void*>(HookBotAccuracyData));
        // --- Economy ---
        // dump.cs:42805 CoinsWallet.ChangeCurrency - direct call, never hooked
        const uintptr_t coinsChange = getAbsoluteAddress("libil2cpp.so", 0x511DD64);
        if (IsExecutableTarget(coinsChange, 4))
            g_CoinsChange = reinterpret_cast<CoinsChangeFn>(coinsChange);
        // dump.cs:42802 CoinsWallet.Get (gap 120 -> hook, queue drain)
        InstallValueHook(g_WalletCoinsHook, 0x511DD98, reinterpret_cast<void*>(HookWalletCoinsGet));
        // dump.cs:42859 GemsWallet.ChangeCurrency - direct call, never hooked
        const uintptr_t gemsChange = getAbsoluteAddress("libil2cpp.so", 0x511E024);
        if (IsExecutableTarget(gemsChange, 4))
            g_GemsChange = reinterpret_cast<GemsChangeFn>(gemsChange);
        // dump.cs:42856 GemsWallet.Get (gap 120 -> hook, queue drain)
        InstallValueHook(g_WalletGemsHook, 0x511E058, reinterpret_cast<void*>(HookWalletGemsGet));
        // dump.cs:116197 UserProgressionService.ChangeExperience (gap 728)
        InstallValueHook(g_XpBoost, 0x53B13CC, reinterpret_cast<void*>(HookChangeExperience));
        // --- Patches (constant returns, gaps >= 16) ---
        // dump.cs:6707 get_IsTimerChestAvailable -> return true (gap 172)
        RetryPatch(0x51BB2D0, "20 00 80 52 C0 03 5F D6", &hexPatches.TimerChestAvailable);
        // dump.cs:6718 get_TimerChestTimeNeed -> return 0 (gap 280, TimeSpan)
        RetryPatch(0x51BB37C, "00 00 80 52 C0 03 5F D6", &hexPatches.TimerChestTimeNeed);
        // dump.cs:51771 get_CanShowInterstitial -> return false (gap 24)
        RetryPatch(0x516D750, "00 00 80 52 C0 03 5F D6", &hexPatches.NoInterstitial);
        // No Ads: policy layer (AdvertisingAccessPolicy / necessary-info).
        // dump.cs:51765 get_IsAdsDisabled -> return true (gap 52)
        RetryPatch(0x516D65C, "20 00 80 52 C0 03 5F D6", &hexPatches.AdsDisabledFlag);
        // dump.cs:51768 get_IsNoAdsActive -> return true (gap 192)
        RetryPatch(0x516D690, "20 00 80 52 C0 03 5F D6", &hexPatches.NoAdsActiveFlag);
        // dump.cs:51774 get_CanShowRewarded -> return false (gap 40)
        RetryPatch(0x516D768, "00 00 80 52 C0 03 5F D6", &hexPatches.NoRewarded);
        // dump.cs:52047 AdvertisingManager.CanShowAd -> return false (gap 76)
        RetryPatch(0x516E1A4, "00 00 80 52 C0 03 5F D6", &hexPatches.CanShowAdOff);
        // dump.cs:52007 AdvertisingManager.IsVideoAvailable -> return false (gap 340)
        RetryPatch(0x516E578, "00 00 80 52 C0 03 5F D6", &hexPatches.VideoUnavailable);
        // dump.cs:52152 AdvertisingNecessaryGameData.get_IsNoAdsActive -> true (gap 20)
        RetryPatch(0x5172144, "20 00 80 52 C0 03 5F D6", &hexPatches.NoAdsNecessary);
        // AppLovin MAX SDK: readiness false + show methods no-op (gaps 288/436).
        RetryPatch(0x48ADCC8, "00 00 80 52 C0 03 5F D6", &hexPatches.MaxInterNotReady);
        RetryPatch(0x48ADDE8, "C0 03 5F D6", &hexPatches.MaxShowInterRet);
        RetryPatch(0x48AE170, "00 00 80 52 C0 03 5F D6", &hexPatches.MaxRewardedNotReady);
        RetryPatch(0x48AE290, "C0 03 5F D6", &hexPatches.MaxShowRewardedRet);
        // Google Mobile Ads banner clients: never load or show (gaps 212/124).
        RetryPatch(0x4847434, "C0 03 5F D6", &hexPatches.BannerShowRet);
        RetryPatch(0x4846428, "C0 03 5F D6", &hexPatches.BannerLoadRet);
        RetryPatch(0x483EA90, "C0 03 5F D6", &hexPatches.AdManagerBannerLoadRet);
        // A toggle is available only when every hook it depends on installed
        // (see FinalizeAvailability): the four HP getters need the
        // get_IsPlayerTank capture; cooldown/turn/wind/accuracy shadows
        // mirror their primary.
        FinalizeAvailability();
        g_PatchesReady = true;
    }
    pthread_mutex_unlock(&g_ContextMutex);

    // Retry deferred installs. Game boot competes for memory/maps, so the
    // first pass can fail transiently (mmap veneer, mprotect, unreadable
    // /proc/self/maps) and CustomHook's near-veneer choice varies per launch
    // - which is why a different set of toggles used to stay grey. Each round
    // re-rolls those decisions; a success un-greys its whole group through
    // FinalizeAvailability.
    for (int round = 0; round < 20 && !g_StopHackThread.load(); ++round) {
        if (g_InstallRetries.empty()) break;
        sleep(1);
        std::vector<std::function<bool()>> pending;
        pending.reserve(g_InstallRetries.size());
        for (auto& attempt : g_InstallRetries) {
            // One attempt per Context lock so the render thread only waits
            // for a single install (mmap search), not the whole batch.
            pthread_mutex_lock(&g_ContextMutex);
            bool ok = attempt();
            pthread_mutex_unlock(&g_ContextMutex);
            if (!ok) pending.push_back(attempt);
        }
        g_InstallRetries.swap(pending);
        pthread_mutex_lock(&g_ContextMutex);
        FinalizeAvailability();
        pthread_mutex_unlock(&g_ContextMutex);
        LOGI("install retries round %d: %zu pending", round + 1, g_InstallRetries.size());
    }
    if (!g_InstallRetries.empty()) {
        LOGE("%zu install(s) still failing after retries - those toggles stay disabled",
             g_InstallRetries.size());
    } else if (!g_StopHackThread.load()) {
        LOGI("all deferred installs completed");
    }

    LOGI("arm64");
#endif
    return nullptr;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;

    // Register the license config getter (LicenseNative.cpp) before any Java
    // class can call it. LicenseClient.java reads endpoint/slug/version/key
    // exclusively through this native, so none of them exist as dex strings.
    JNIEnv* env = nullptr;
    if (vm != nullptr && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK &&
        env != nullptr) {
        if (RegisterLicenseNatives(env) != 0) {
            LOGE("RegisterLicenseNatives failed - license login unavailable");
        }
    }

    pthread_t gameThread = 0;
    if (pthread_create(&gameThread, nullptr, hack_thread, nullptr) == 0) {
        pthread_detach(gameThread);
    }

    return JNI_VERSION_1_6;
}

} // extern "C"
