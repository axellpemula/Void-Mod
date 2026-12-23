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
ValueHook<float> g_MoveSpeed(1.0f);     // dump.cs:10342 TankEngine.speed (field sync)
ValueHook<bool> g_InfiniteFuel(false);  // dump.cs:10352 gasReducePerSecond (field sync)
ValueHook<float> g_MoveSpeedGet(1.0f);  // dump.cs:10442 get_Speed (getter belt)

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

// --- Battle cheat support: live TankHealth capture -------------------------
// The HP/ApplyHit hooks observe TankHealth objects the game is touching
// right now, so those pointers are safe to remember. Each slot keeps the
// il2cpp klass seen at capture time: if the address is later reused by a
// different class the klass re-check rejects it before any write.
double GetMonotonicTimeSeconds(); // defined below the UI block
void RunBattleActions(); // drains queued battle actions on the game thread

constexpr int kHealthCaptureCap = 16;
struct HealthCapture {
    std::atomic<void*> ptr{nullptr};
    std::atomic<void*> klass{nullptr};
    std::atomic<long long> tickMs{0};
};
HealthCapture g_HealthCaptures[kHealthCaptureCap];

// TankHealth._healthPoints (dump.cs:34946, offset 0x40) and the Unity
// object header: m_CachedPtr (dump.cs:716935, offset 0x10) is cleared on
// destroy, which is how stale captures are rejected at use time.
constexpr std::uintptr_t kTankHealthPointsOffset = 0x40;
constexpr std::uintptr_t kUnityCachedPtrOffset = 0x10;

void CaptureTankHealth(void* instance) {
    if (!instance) return;
    void* klass = nullptr;
    std::memcpy(&klass, instance, sizeof(void*));
    if (!klass) return;
    const long long nowMs = (long long)(GetMonotonicTimeSeconds() * 1000.0);
    for (int i = 0; i < kHealthCaptureCap; ++i) {
        if (g_HealthCaptures[i].ptr.load(std::memory_order_relaxed) == instance) {
            g_HealthCaptures[i].klass.store(klass, std::memory_order_relaxed);
            g_HealthCaptures[i].tickMs.store(nowMs, std::memory_order_relaxed);
            return;
        }
    }
    int slot = -1;
    int oldest = 0;
    for (int i = 0; i < kHealthCaptureCap; ++i) {
        void* p = g_HealthCaptures[i].ptr.load(std::memory_order_relaxed);
        if (!p) { slot = i; break; }
        if (g_HealthCaptures[i].tickMs.load(std::memory_order_relaxed) <
            g_HealthCaptures[oldest].tickMs.load(std::memory_order_relaxed))
            oldest = i;
    }
    if (slot < 0) slot = oldest;
    g_HealthCaptures[slot].ptr.store(nullptr, std::memory_order_relaxed);
    g_HealthCaptures[slot].klass.store(klass, std::memory_order_relaxed);
    g_HealthCaptures[slot].tickMs.store(nowMs, std::memory_order_relaxed);
    g_HealthCaptures[slot].ptr.store(instance, std::memory_order_release);
}

// A fresh capture inside the last 15s means a match is live right now.
bool HasFreshHealthCapture() {
    const long long nowMs = (long long)(GetMonotonicTimeSeconds() * 1000.0);
    for (int i = 0; i < kHealthCaptureCap; ++i) {
        if (g_HealthCaptures[i].ptr.load(std::memory_order_relaxed) &&
            nowMs - g_HealthCaptures[i].tickMs.load(std::memory_order_relaxed) <= 15000)
            return true;
    }
    return false;
}

// --- Mobility sync: TankEngine field writes from the player-gate hooks ----
// Infinite Fuel / Move Speed rewrite engine fields on every player-tank
// observation (same backing-field pattern as the auto-aim sync, so tiny
// inlined getters cannot defeat them) and restore on disable.
constexpr std::uintptr_t kTankEngineOffset = 0xA8;          // Tank._engine (dump.cs:9633)
constexpr std::uintptr_t kEngineSpeedOffset = 0x28;         // speed (dump.cs:10342)
constexpr std::uintptr_t kEngineDefaultSpeedOffset = 0x4C;  // _defaultSpeed (dump.cs:10358)
constexpr std::uintptr_t kEngineReduceOffset = 0x3C;        // gasReducePerSecond (dump.cs:10352)
constexpr std::uintptr_t kEngineNeedReduceOffset = 0xF7;    // IsNeedReduceFuel (dump.cs:10387)
constexpr std::uintptr_t kEngineTankOffset = 0x60;          // TankEngine._tank (dump.cs:10361)

struct EngineSyncState {
    void* engine = nullptr;
    float speed = 0.0f;
    float dflt = 0.0f;
    float reduce = 0.0f;
    bool saved = false;
    bool modified = false;
};
EngineSyncState g_EngineSync; // game-thread hooks only

void SyncEngineFields(void* tank) {
    if (!tank) return;
    void* engine = nullptr;
    std::memcpy(&engine, static_cast<unsigned char*>(tank) + kTankEngineOffset, sizeof(void*));
    if (!engine) return;
    unsigned char* e = static_cast<unsigned char*>(engine);
    if (g_EngineSync.engine != engine) {
        // Fresh engine (first sight or new match): pristine values, because
        // this sync only ever writes the player's own engine.
        g_EngineSync.engine = engine;
        std::memcpy(&g_EngineSync.speed, e + kEngineSpeedOffset, sizeof(float));
        std::memcpy(&g_EngineSync.dflt, e + kEngineDefaultSpeedOffset, sizeof(float));
        std::memcpy(&g_EngineSync.reduce, e + kEngineReduceOffset, sizeof(float));
        g_EngineSync.saved = true;
        g_EngineSync.modified = false;
    }
    if (!g_EngineSync.saved) return;
    const bool fuelOn = g_InfiniteFuel.enabled.load(std::memory_order_relaxed);
    const bool speedOn = g_MoveSpeed.enabled.load(std::memory_order_relaxed);
    if (!fuelOn && !speedOn) {
        if (g_EngineSync.modified) {
            std::memcpy(e + kEngineSpeedOffset, &g_EngineSync.speed, sizeof(float));
            std::memcpy(e + kEngineDefaultSpeedOffset, &g_EngineSync.dflt, sizeof(float));
            std::memcpy(e + kEngineReduceOffset, &g_EngineSync.reduce, sizeof(float));
            g_EngineSync.modified = false;
        }
        return;
    }
    if (fuelOn) {
        // Rate 0 stops consumption; IsNeedReduceFuel is game-managed and
        // re-asserted every tick while enabled (no restore needed).
        const float zero = 0.0f;
        std::memcpy(e + kEngineReduceOffset, &zero, sizeof(float));
        e[kEngineNeedReduceOffset] = 0;
    } else {
        std::memcpy(e + kEngineReduceOffset, &g_EngineSync.reduce, sizeof(float));
    }
    if (speedOn) {
        const float mult = g_MoveSpeed.value.load(std::memory_order_relaxed);
        const float sp = g_EngineSync.speed * mult;
        const float df = g_EngineSync.dflt * mult;
        std::memcpy(e + kEngineSpeedOffset, &sp, sizeof(float));
        std::memcpy(e + kEngineDefaultSpeedOffset, &df, sizeof(float));
    } else {
        std::memcpy(e + kEngineSpeedOffset, &g_EngineSync.speed, sizeof(float));
        std::memcpy(e + kEngineDefaultSpeedOffset, &g_EngineSync.dflt, sizeof(float));
    }
    g_EngineSync.modified = true;
}

// Getter belt for Move Speed: dump.cs:10442 TankEngine.get_Speed (gap 8 ->
// hook). Gates through TankEngine._tank so only the player's tank speeds up;
// the field sync above covers inlined readers.
float HookEngineSpeed(void* instance, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(GetHookOriginal(g_MoveSpeedGet));
    if (!original) return 0.0f;
    float speed = original(instance, method);
    if (g_MoveSpeed.enabled.load(std::memory_order_relaxed)) {
        void* tank = nullptr;
        std::memcpy(&tank, static_cast<unsigned char*>(instance) + kEngineTankOffset,
                    sizeof(void*));
        if (tank && CallIsPlayerTank(tank))
            speed *= g_MoveSpeed.value.load(std::memory_order_relaxed);
    }
    return speed;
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
    if (instance) CaptureTankHealth(instance);
    RunBattleActions();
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
        SyncEngineFields(instance);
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
    if (instance) CaptureTankHealth(instance);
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
        SyncEngineFields(instance);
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
    if (instance) CaptureTankHealth(instance);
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
        SyncEngineFields(instance);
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
        SyncEngineFields(instance);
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
        SyncEngineFields(instance);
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
        SyncEngineFields(instance);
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
    RunBattleActions(); // game thread in menus: drains unlock/cards queue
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
        SyncEngineFields(instance);
    }
    RunBattleActions();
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

// --- Battle cheats: instant win + enemy kill --------------------------------
// The game ships its own debug CheatProvider; DebugTool holds it at offset
// 0x30 (dump.cs:1109781). The three capture hooks below are pure
// passthroughs: whenever the game pumps the debug tool, the live DebugTool
// `this` pointer is read and the injected CheatProvider is kept for the
// Instant Win button (dump.cs:120075 CheatProvider.WinLevel).
constexpr std::uintptr_t kDebugToolCheatProviderOffset = 0x30;
std::atomic<void*> g_CheatProvider{nullptr};

ValueHook<bool> g_DebugToolEnableTouch(false); // capture, never enabled
ValueHook<bool> g_DebugToolInitCheat(false);   // capture, never enabled
ValueHook<bool> g_DebugToolSeqDone(false);     // capture, never enabled

void CaptureCheatProvider(void* debugTool) {
    if (!debugTool) return;
    void* cp = nullptr;
    std::memcpy(&cp, static_cast<unsigned char*>(debugTool) + kDebugToolCheatProviderOffset,
                sizeof(void*));
    if (cp) g_CheatProvider.store(cp, std::memory_order_release);
}

void DebugToolPassthrough(ValueHook<bool>& state, void* instance, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(state.original.load(std::memory_order_acquire));
    if (original) original(instance, method);
    CaptureCheatProvider(instance);
}

void HookDebugToolEnableTouch(void* instance, const void* method) {
    DebugToolPassthrough(g_DebugToolEnableTouch, instance, method);
}
void HookDebugToolInitCheat(void* instance, const void* method) {
    DebugToolPassthrough(g_DebugToolInitCheat, instance, method);
}
void HookDebugToolSeqDone(void* instance, const void* method) {
    DebugToolPassthrough(g_DebugToolSeqDone, instance, method);
}

// --- Battle action queue ----------------------------------------------------
// Button presses run on the GL render thread and must NOT call game code:
// set_HealthPoints fires OnHealthChanged into Unity UI (crash off the game
// thread - the original Kill Enemies bug) and WinLevel mutates game state.
// Presses only set pending flags; RunBattleActions() drains them from the
// TankHealth/Tank hooks, which run on the Unity game thread.
std::atomic<int> g_KillPending{0};
std::atomic<int> g_WinPending{0};
std::atomic<int> g_KillDoneCount{-1}; // -1 idle, >=0 enemies killed, -2 failed
std::atomic<int> g_WinFired{0};       // 0 idle, 1 WinLevel invoked

// Extra CheatProvider capture paths: the DebugTool trio above can all run
// before our hooks finish installing at boot, which left the Instant Win
// button permanently disabled (the reported bug).
// - dump.cs:120142 CheatProvider.OnGameStateChanged: `this` IS the provider;
//   fires on every game state transition (menu <-> match) after boot.
// - dump.cs:120071 CheatProvider..ctor: `this` is the fresh provider;
//   Zenject injects its services right after construction.
// - dump.cs:1109869 DebugTool.OnButtonClicked: backup through the
//   _cheatProvider field (offset 0x30) on a debug corner-tap.
ValueHook<bool> g_CheatOnState(false);    // capture, never enabled
ValueHook<bool> g_CheatCtor(false);       // capture, never enabled
ValueHook<bool> g_DebugToolCorner(false); // capture, never enabled

void HookCheatOnGameState(void* instance, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_CheatOnState.original.load(std::memory_order_acquire));
    if (original) original(instance, method);
    if (instance) g_CheatProvider.store(instance, std::memory_order_release);
    RunBattleActions(); // game thread on menu<->match transitions
}

void HookCheatCtor(void* instance, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_CheatCtor.original.load(std::memory_order_acquire));
    if (original) original(instance, method);
    if (instance) g_CheatProvider.store(instance, std::memory_order_release);
}

void HookDebugToolCorner(void* instance, const void* method) {
    DebugToolPassthrough(g_DebugToolCorner, instance, method);
}

// Kill every freshly captured enemy tank: call the real setter so death
// events fire, then force the backing field if the setter early-returned.
// dump.cs:34974 TankHealth.set_HealthPoints (gap 8 -> direct call).
int KillEnemiesImpl() {
    const uintptr_t setter = getAbsoluteAddress("libil2cpp.so", 0x50F5360);
    if (!IsExecutableTarget(setter, 8)) return -1;
    using SetHealth = void (*)(void*, int);
    const auto setHealth = reinterpret_cast<SetHealth>(setter);
    const long long nowMs = (long long)(GetMonotonicTimeSeconds() * 1000.0);
    int killed = 0;
    for (int i = 0; i < kHealthCaptureCap; ++i) {
        void* ptr = g_HealthCaptures[i].ptr.load(std::memory_order_acquire);
        if (!ptr) continue;
        if (nowMs - g_HealthCaptures[i].tickMs.load(std::memory_order_relaxed) > 15000)
            continue;
        void* klass = nullptr;
        std::memcpy(&klass, ptr, sizeof(void*));
        if (klass != g_HealthCaptures[i].klass.load(std::memory_order_relaxed)) continue;
        void* cached = nullptr;
        std::memcpy(&cached, static_cast<unsigned char*>(ptr) + kUnityCachedPtrOffset,
                    sizeof(void*));
        if (!cached) continue; // Unity destroyed the object
        if (IsPlayerHealth(ptr)) continue;
        int hp = 0;
        std::memcpy(&hp, static_cast<unsigned char*>(ptr) + kTankHealthPointsOffset,
                    sizeof(int));
        if (hp <= 0) continue;
        setHealth(ptr, 0);
        std::memcpy(&hp, static_cast<unsigned char*>(ptr) + kTankHealthPointsOffset,
                    sizeof(int));
        if (hp > 0) {
            hp = 0;
            std::memcpy(static_cast<unsigned char*>(ptr) + kTankHealthPointsOffset, &hp,
                        sizeof(int));
        }
        ++killed;
    }
    return killed;
}

// Instant Win: call the game's own CheatProvider.WinLevel (dump.cs:120075).
bool WinLevelImpl() {
    void* cp = g_CheatProvider.load(std::memory_order_acquire);
    if (!cp) return false;
    const uintptr_t win = getAbsoluteAddress("libil2cpp.so", 0x53CA004);
    if (!IsExecutableTarget(win, 16)) return false;
    using WinFn = void (*)(void*);
    reinterpret_cast<WinFn>(win)(cp);
    return true;
}

// Collection actions run in menus (no match needed) through the captured
// CheatProvider: dump.cs:120282 UnlockTanks, dump.cs:120300 GiveTankCards,
// dump.cs:120303 GiveWeaponCards.
std::atomic<int> g_UnlockPending{0};
std::atomic<int> g_CardsPending{0};
std::atomic<int> g_UnlockFired{0};
std::atomic<int> g_CardsFired{0};

bool UnlockTanksImpl() {
    void* cp = g_CheatProvider.load(std::memory_order_acquire);
    if (!cp) return false;
    const uintptr_t fn = getAbsoluteAddress("libil2cpp.so", 0x53D1D48);
    if (!IsExecutableTarget(fn, 16)) return false;
    using Fn = void (*)(void*);
    reinterpret_cast<Fn>(fn)(cp);
    return true;
}

bool GiveCardsImpl() {
    void* cp = g_CheatProvider.load(std::memory_order_acquire);
    if (!cp) return false;
    // Raise the cheat's card amount first (NumberRange max 10) via the
    // backing fields: dump.cs:119612 <TankCards> 0x18,
    // dump.cs:119616 <WeaponCards> 0x20.
    const int amount = 10;
    std::memcpy(static_cast<unsigned char*>(cp) + 0x18, &amount, sizeof(int));
    std::memcpy(static_cast<unsigned char*>(cp) + 0x20, &amount, sizeof(int));
    const uintptr_t tank = getAbsoluteAddress("libil2cpp.so", 0x53D2BE0);
    const uintptr_t weapon = getAbsoluteAddress("libil2cpp.so", 0x53D2F98);
    if (!IsExecutableTarget(tank, 16) || !IsExecutableTarget(weapon, 16)) return false;
    using Fn = void (*)(void*);
    reinterpret_cast<Fn>(tank)(cp);
    reinterpret_cast<Fn>(weapon)(cp);
    return true;
}

// GAME THREAD ONLY (drained from the TankHealth/Tank hooks). Re-checks the
// license and a live match because a queued press can sit across a menu or
// license change - losing the license must drop the pending cheat.
void RunBattleActions() {
    const int kill = g_KillPending.exchange(0, std::memory_order_acq_rel);
    const int win = g_WinPending.exchange(0, std::memory_order_acq_rel);
    const int unlock = g_UnlockPending.exchange(0, std::memory_order_acq_rel);
    const int cards = g_CardsPending.exchange(0, std::memory_order_acq_rel);
    if (!kill && !win && !unlock && !cards) return;
    if (!g_LicenseValid) return; // silently drop everything
    // Battle actions need a live match; collection actions run in menus.
    const bool live = HasFreshHealthCapture();
    if (kill && live) {
        const int n = KillEnemiesImpl();
        g_KillDoneCount.store(n >= 0 ? n : -2, std::memory_order_release);
    }
    if (win && live && WinLevelImpl())
        g_WinFired.store(1, std::memory_order_release);
    if (unlock && UnlockTanksImpl())
        g_UnlockFired.store(1, std::memory_order_release);
    if (cards && GiveCardsImpl())
        g_CardsFired.store(1, std::memory_order_release);
}

// Button handlers: queue only - game code runs on the game thread above.
void DoKillEnemies() { g_KillPending.store(1, std::memory_order_release); }
void DoInstantWin() { g_WinPending.store(1, std::memory_order_release); }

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
    // Mobility sync rides the player-gate hooks (field writes, no install);
    // the getter belt is best-effort and not required for availability.
    g_MoveSpeed.available = g_PlayerTankProbe.installed;
    g_InfiniteFuel.available = g_PlayerTankProbe.installed;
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

// One toggle flips a group of related patches together (Free Chest applies or
// restores both single-instruction patches as a unit and rolls back on error).
void PatchGroupCheckbox(const char* label, bool* enabled, MemoryPatch** patches, int count) {
    bool ready = g_PatchesReady;
    for (int i = 0; i < count; ++i) {
        if (!patches[i] || !patches[i]->isValid()) ready = false;
    }
    ImGui::BeginDisabled(!ready);
    if (ToggleRow(label, enabled)) {
        bool ok = true;
        for (int i = 0; i < count; ++i)
            ok = (*enabled ? patches[i]->Modify() : patches[i]->Restore()) && ok;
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
    // Battle queue: a queued press must not survive a license change.
    g_KillPending.store(0, std::memory_order_release);
    g_WinPending.store(0, std::memory_order_release);
    g_KillDoneCount.store(-1, std::memory_order_release);
    g_WinFired.store(0, std::memory_order_release);
    // Mobility + collection queue: same contract as the battle queue.
    g_MoveSpeed.enabled = false;
    g_InfiniteFuel.enabled = false;
    g_UnlockPending.store(0, std::memory_order_release);
    g_CardsPending.store(0, std::memory_order_release);
    g_UnlockFired.store(0, std::memory_order_release);
    g_CardsFired.store(0, std::memory_order_release);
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
    static const char* const pages[] = {"Player", "Weapon", "Match", "Economy", "Misc"};
    static const char* const details[] = {"Ketahanan dan serangan", "Tembakan dan senjata",
                                         "Waktu dan cuaca", "Saldo dan progres", "Lainnya"};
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
    // Player page: survivability and damage output.
    if (g_SelectedPage == 0) {
        IntHookControl("Tank HP", "##tankhp", g_TankHP);
        BoolHookControl("No Damage", g_ApplyHit);
        FloatHookControl("Damage", "##damage", g_DamageMult, 1.0f, 10.0f);
        FloatHookControl("Enemy Damage", "##enemydamage", g_EnemyDamage, 0.0f, 5.0f);
    }
    // Weapon page: aim assist, readiness, cooldowns, shot budget, velocity.
    if (g_SelectedPage == 1) {
        BoolHookControl("Auto Aim", g_AutoAim);
        BoolHookControl("Ready Shot", g_ReadyShot);
        BoolHookControl("No Cooldown", g_CooldownTurns);
        IntHookControl("Shots", "##shots", g_Shots);
        FloatHookControl("Shot Speed", "##shotspeed", g_ShotSpeed, 1.0f, 10.0f);
    }
    // Match page: turn timer, wind, bot accuracy, battle one-shot cheats.
    if (g_SelectedPage == 2) {
        FloatHookControl("Turn Time", "##turntime", g_TurnRemaining, 10.0f, 600.0f);
        BoolHookControl("No Wind", g_NoWind);
        FloatHookControl("Bot Accuracy", "##botaccuracy", g_BotAccuracySvc, 0.0f, 1.0f);
        ImGui::Spacing();
        ImGui::TextDisabled("Movement");
        BoolHookControl("Infinite Fuel", g_InfiniteFuel);
        FloatHookControl("Move Speed", "##movespeed", g_MoveSpeed, 1.0f, 3.0f);
        ImGui::Spacing();
        ImGui::TextDisabled("Battle");
        const bool liveMatch = HasFreshHealthCapture();
        ImGui::BeginDisabled(!liveMatch);
        if (ImGui::Button("Kill Enemies")) DoKillEnemies();
        ImGui::SameLine();
        ImGui::BeginDisabled(g_CheatProvider.load(std::memory_order_acquire) == nullptr);
        if (ImGui::Button("Instant Win")) DoInstantWin();
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        // Live status: presses queue, the game thread drains (see
        // RunBattleActions), so results appear one tick after the press.
        std::string battleStatus;
        const int killCount = g_KillDoneCount.load(std::memory_order_relaxed);
        if (g_KillPending.load(std::memory_order_relaxed))
            battleStatus = "Kill Enemies queued...";
        else if (killCount == -2)
            battleStatus = "Kill Enemies not ready";
        else if (killCount >= 0)
            battleStatus = "Enemy tanks defeated: " + std::to_string(killCount);
        const int winState = g_WinFired.load(std::memory_order_relaxed);
        if (g_WinPending.load(std::memory_order_relaxed))
            battleStatus = battleStatus.empty() ? "Instant Win queued..."
                                               : battleStatus + ", win queued...";
        else if (winState == 1)
            battleStatus = battleStatus.empty() ? "WinLevel invoked"
                                               : battleStatus + ", WinLevel invoked";
        if (battleStatus.empty() && liveMatch &&
            g_CheatProvider.load(std::memory_order_acquire) == nullptr)
            battleStatus = "Win hook not ready - leave and re-enter match";
        if (!battleStatus.empty())
            ImGui::TextDisabled("%s", battleStatus.c_str());
    }
    // Economy page: wallet set (queued), free chest, XP boost.
    if (g_SelectedPage == 3) {
        ImGui::BeginDisabled(!g_CoinsChange || !g_WalletCoinsHook.available);
        ImGui::Spacing();
        ImGui::TextUnformatted("Coins");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputInt("##coins-to-set", &g_NewCoins);
        g_NewCoins = std::max(0, g_NewCoins);
        if (ImGui::Button("Set##coins")) g_QueuedCoins.store(g_NewCoins, std::memory_order_release);
        ImGui::Spacing();
        ImGui::TextUnformatted("Gems");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputInt("##gems-to-set", &g_NewGems);
        g_NewGems = std::max(0, g_NewGems);
        if (ImGui::Button("Set##gems")) g_QueuedGems.store(g_NewGems, std::memory_order_release);
        if (g_QueuedCoins.load() >= 0 || g_QueuedGems.load() >= 0) {
            ImGui::TextUnformatted("Waiting for wallet read");
            if (ImGui::Button("Cancel Pending")) {
                g_QueuedCoins.store(-1, std::memory_order_release);
                g_QueuedGems.store(-1, std::memory_order_release);
            }
        }
        ImGui::EndDisabled();
        ImGui::Spacing();
        MemoryPatch* chestPatches[2] = {&hexPatches.TimerChestAvailable,
                                        &hexPatches.TimerChestTimeNeed};
        PatchGroupCheckbox("Free Chest", &isFreeChest, chestPatches, 2);
        IntHookControl("XP Boost", "##xpboost", g_XpBoost);
        ImGui::Spacing();
        ImGui::TextDisabled("Collection");
        ImGui::BeginDisabled(g_CheatProvider.load(std::memory_order_acquire) == nullptr);
        if (ImGui::Button("Unlock Tanks"))
            g_UnlockPending.store(1, std::memory_order_release);
        ImGui::SameLine();
        if (ImGui::Button("Give Cards"))
            g_CardsPending.store(1, std::memory_order_release);
        ImGui::EndDisabled();
        // Live status: presses queue, wallet/state hooks drain on the game
        // thread (see RunBattleActions).
        std::string collStatus;
        if (g_UnlockPending.load(std::memory_order_relaxed))
            collStatus = "Unlock Tanks queued...";
        else if (g_UnlockFired.load(std::memory_order_relaxed) == 1)
            collStatus = "All tanks unlocked";
        if (g_CardsPending.load(std::memory_order_relaxed))
            collStatus = collStatus.empty() ? "Give Cards queued..."
                                           : collStatus + ", cards queued...";
        else if (g_CardsFired.load(std::memory_order_relaxed) == 1)
            collStatus = collStatus.empty() ? "Cards granted: 10 + 10"
                                           : collStatus + ", cards granted";
        if (collStatus.empty() &&
            g_CheatProvider.load(std::memory_order_acquire) == nullptr)
            collStatus = "Game hook not ready - switch screens once";
        if (!collStatus.empty())
            ImGui::TextDisabled("%s", collStatus.c_str());
    }
    // Misc page: ads (policy + manager + SDK gates, client-only).
    if (g_SelectedPage == 4) {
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
        ImGui::TextDisabled("Semua iklan (interstitial, rewarded, banner)");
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
        // dump.cs:1109818 DebugTool.EnableTouchSequence (gap 628 -> capture)
        InstallValueHook(g_DebugToolEnableTouch, 0x2B29D78, reinterpret_cast<void*>(HookDebugToolEnableTouch));
        // dump.cs:1109857 DebugTool.InitCheatProvider (gap 816 -> capture)
        InstallValueHook(g_DebugToolInitCheat, 0x2B2A980, reinterpret_cast<void*>(HookDebugToolInitCheat));
        // dump.cs:1109872 DebugTool.OnSequenceCompleted (gap 328 -> capture)
        InstallValueHook(g_DebugToolSeqDone, 0x2B2B108, reinterpret_cast<void*>(HookDebugToolSeqDone));
        // dump.cs:120142 CheatProvider.OnGameStateChanged (gap 4532 -> capture)
        InstallValueHook(g_CheatOnState, 0x53CFB24, reinterpret_cast<void*>(HookCheatOnGameState));
        // dump.cs:120071 CheatProvider..ctor (gap 404 -> capture)
        InstallValueHook(g_CheatCtor, 0x53C9E70, reinterpret_cast<void*>(HookCheatCtor));
        // dump.cs:1109869 DebugTool.OnButtonClicked (gap 156 -> capture)
        InstallValueHook(g_DebugToolCorner, 0x2B2B06C, reinterpret_cast<void*>(HookDebugToolCorner));
        // dump.cs:10442 TankEngine.get_Speed (gap 8 -> Move Speed getter belt)
        InstallValueHook(g_MoveSpeedGet, 0x52B35A8, reinterpret_cast<void*>(HookEngineSpeed));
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
