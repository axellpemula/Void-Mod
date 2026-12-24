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

// Install readiness gate for the UI ("waiting for libil2cpp"); set once
// the first hook pass has run in hack_thread.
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
// Shadow Hunter: Lost World feature states. dump_il2cpp.cs is the game dump
// (Image 0 Assembly-CSharp, TypeDefIndex 0-11646 = game code); every hook
// cites its verified dump_il2cpp.cs line and each target was gap-checked
// (>= 16 bytes to the next RVA). Instance field offsets are cited per field
// and never mixed with RVAs. Techniques: hooks only, no constant patches.
// ---------------------------------------------------------------------------

// Capture-only probes (never enabled): raw install results chain feature
// availability in FinalizeAvailability.
ValueHook<bool> g_RecvDmgProbe(false);      // HealthComponent.ReceiveDamage
ValueHook<bool> g_CalcProbe(false);         // DamageFormula.Calculate
ValueHook<bool> g_FindProbe(false);         // BattleUtils.FindTarget
ValueHook<bool> g_CastableProbe(false);     // SkillCastingRequirement.IsCastable
ValueHook<bool> g_BaseFloatProbe(false);    // Stats.get_BaseFloatValue
ValueHook<bool> g_BakeFloatProbe(false);    // Stats.BakeFloatValue
ValueHook<bool> g_WinProbe(false);          // DungeonEffectGoNextStageSystem.Win
ValueHook<bool> g_AddPTProbe(false);        // MainCharacterData.AddPlayTime
ValueHook<bool> g_AddPTUProbe(false);       // UserData.AddPlayTime
ValueHook<bool> g_StarsQProbe(false);       // NodeProgress.IsCompletedStar
ValueHook<bool> g_StarsSetProbe(false);     // NodeProgress.SetCompletedStar
ValueHook<bool> g_CheckAvailProbe(false);   // UserDataUtils.CheckMainCharacterDataAvailable
ValueHook<bool> g_ValidateCostumeProbe(false); // ValidateUserDataCmd.ValidateCostumeData
ValueHook<bool> g_HasUnlockedProbe(false);  // FeatureUnlockedData.HasUnlocked
ValueHook<bool> g_UnlockFeatProbe(false);   // FeatureUtils.IsUnlockFeature
ValueHook<bool> g_SocketTypeProbe(false);   // SphereSocketTypeInfo.get_Type
ValueHook<bool> g_SphereRarityProbe(false); // SphereCollectData.get_Rarity
ValueHook<bool> g_AscendCapDProbe(false);   // WorldRankUtils.GetAscendRarityCap (Difficulty)
ValueHook<bool> g_AscendCapMProbe(false);   // WorldRankUtils.GetAscendRarityCap (MainCharacterData)
ValueHook<bool> g_EvolveCapDProbe(false);   // WorldRankUtils.GetEvolveRarityCap (Difficulty)
ValueHook<bool> g_EvolveCapMProbe(false);   // WorldRankUtils.GetEvolveRarityCap (MainCharacterData)
ValueHook<bool> g_UpCostProbe(false);       // UpgradeItemLogic.GetUpgradeCost
ValueHook<bool> g_GetPriceProbe(false);     // EquipmentLevelUpPrice.GetPrice
ValueHook<bool> g_ConsumeProbe(false);      // ResourceDataExtension.ConsumeValue
ValueHook<bool> g_GachaDataProbe(false);    // GachaEventDrawLogic.GetGachaEventData
ValueHook<bool> g_RandomPickProbe(false);   // GachaEventDrawLogic.RandomPick
ValueHook<bool> g_LevelUpCountProbe(false); // InstantLevelUpEquipmentView.LevelUpCount
ValueHook<bool> g_CapDProbe(false);         // WorldRankUtils.GetEquipmentLevelCap (Difficulty)
ValueHook<bool> g_CapMProbe(false);         // WorldRankUtils.GetEquipmentLevelCap (MainCharacterData)
ValueHook<bool> g_SubStatProbe(false);      // AncientWeaponUtils.GetSubStatScale
ValueHook<bool> g_BannedProbe(false);       // OnBannedByBlacklistCmd.Execute
ValueHook<bool> g_FinishSetupProbe(false);  // DungeonEffectGoNextStageSystem.FinishSetupDungeon
ValueHook<bool> g_SpawnProbe(false);        // DungeonFactory spawn handler

// Combat page.
ValueHook<bool> g_GodMode(false);     // dump_il2cpp.cs:93905 ReceiveDamage gate
ValueHook<float> g_HighDmg(2.0f);     // dump_il2cpp.cs:93106 Calculate powerScale
ValueHook<bool> g_Invisible(false);   // dump_il2cpp.cs:383916 FindTarget -> null
ValueHook<bool> g_NoCooldown(false);  // dump_il2cpp.cs:83093 IsCastable -> true
ValueHook<float> g_AtkSpeed(2.0f);    // Stats AtkSpeed=27 (dump_il2cpp.cs:164779)
ValueHook<bool> g_InstantWin(false);  // dump_il2cpp.cs:154963 Win()

// Adventure page.
ValueHook<float> g_MaxLevel(100.0f);   // MainCharacterData.level 0x10 (dump_il2cpp.cs:101132)
ValueHook<float> g_Playtime(0.0f);     // MainCharacterData.playTime 0x7C (dump_il2cpp.cs:101147)
ValueHook<float> g_MaxSetLevel(999.0f);// level cap + instant level-up count
ValueHook<bool> g_Stars3(false);       // NodeProgress starCompleted (dump_il2cpp.cs:91507)
ValueHook<bool> g_AllChars(false);     // dump_il2cpp.cs:102882 availability -> true
ValueHook<bool> g_AllCostumes(false);  // dump_il2cpp.cs:99346 validation skip
ValueHook<bool> g_CoreMenu(false);     // dump_il2cpp.cs:277876/277939 unlock -> true
ValueHook<bool> g_AllElements(false);  // SphereSocketTypeInfo.maxCount 0x18 (dump_il2cpp.cs:120023)
ValueHook<bool> g_OrbMax(false);       // SphereCollectData.get_Rarity -> Ultimate (dump_il2cpp.cs:324617)
ValueHook<bool> g_AutoAscended(false); // ascend/evolve rarity cap -> Ultimate
ValueHook<bool> g_Unbanned(false);     // dump_il2cpp.cs:33542 ban cmd skip

// Economy page.
ValueHook<bool> g_FreeAncient(false);  // GetUpgradeCost -> 0 + material refund
ValueHook<bool> g_FreeSet(false);      // GetPrice -> 0 + material refund
ValueHook<bool> g_UnlimTickets(false); // GachaEventData.ticketData refund
ValueHook<bool> g_UnlimKeys(false);    // KeyData.curKey = maxKey (dump_il2cpp.cs:150958)
ValueHook<bool> g_FreeOpals(false);    // UserData.AncientOpalData refund (dump_il2cpp.cs:102468)
ValueHook<float> g_GachaPick(0.0f);    // RandomPick reward index
ValueHook<bool> g_AllRarities(false);  // RandomPick -> last (top-tier) entry
ValueHook<float> g_StatScale(2.0f);    // offensive StatsType family scale
ValueHook<float> g_SubStatMax(4.0f);   // AncientWeaponUtils.GetSubStatScale scale

// Runtime captures (game thread writes; render thread reads atomics only).
std::atomic<void*> g_MainData{nullptr};      // MainCharacterData instance
std::atomic<void*> g_UserData{nullptr};      // UserData instance
std::atomic<void*> g_TicketData{nullptr};    // GachaEventData.ticketData (ResourceData)
std::atomic<void*> g_GoNextSystem{nullptr};  // DungeonEffectGoNextStageSystem
std::atomic<int> g_LocalEntityId{0};         // local hero Entity.id (dump_il2cpp.cs:83436)
std::atomic<bool> g_HasLocalId{false};
std::atomic<int> g_WinFired{0};              // 0 idle, 1 fired, -1 not ready
std::atomic<int> g_GodSkips{0};              // damage instances dropped (diagnostics)
constexpr int kSocketCap = 16;
std::atomic<void*> g_SocketInfos[kSocketCap];
std::atomic<int> g_SocketCount{0};

// Field offsets (instance layout - never RVAs). Format: <C# type> @ dump line.
// The cited dump line carries both the field type and the same offset, and
// the CI test asserts type token + offset against that exact line. Reads and
// writes below use typed helpers (ReadI32/WriteI32/WriteF32/GetPtr/WritePtr)
// matching each type; object fields are pointers, ProtectedInt/Double are
// { string v } structs built through the game's own Parse/ctor.
constexpr std::uintptr_t kMcdLevel = 0x10;        // float @ dump_il2cpp.cs:101132
constexpr std::uintptr_t kMcdPlayTime = 0x7C;     // int @ dump_il2cpp.cs:101147
constexpr std::uintptr_t kMcdKeyData = 0x80;      // KeyData* @ dump_il2cpp.cs:101148
constexpr std::uintptr_t kKeyMax = 0x14;          // int @ dump_il2cpp.cs:150957
constexpr std::uintptr_t kKeyCur = 0x18;          // float @ dump_il2cpp.cs:150958
constexpr std::uintptr_t kUdOpalData = 0x80;      // ResourceData* @ dump_il2cpp.cs:102468
constexpr std::uintptr_t kTicketData = 0x18;      // ResourceData* @ dump_il2cpp.cs:272268
constexpr std::uintptr_t kDmgCasterId = 0x28;     // int @ dump_il2cpp.cs:82208
constexpr std::uintptr_t kSpawnEntity = 0x18;     // Entity* @ dump_il2cpp.cs:266168
constexpr std::uintptr_t kSpawnBasicStats = 0x28; // HeroConfig.BasicStats* @ dump_il2cpp.cs:266170
constexpr std::uintptr_t kEntityId = 0x10;        // int @ dump_il2cpp.cs:83436
constexpr std::uintptr_t kSocketMaxCount = 0x18;  // ProtectedInt { string } 8B @ dump_il2cpp.cs:120023
constexpr std::uintptr_t kStatsType = 0x10;       // StatsType enum int @ dump_il2cpp.cs:164535
constexpr std::uintptr_t kListItems = 0x10;       // object[]* @ dump_il2cpp.cs:476360
constexpr std::uintptr_t kListSize = 0x18;        // int @ dump_il2cpp.cs:476361
constexpr int kStatsTypeAtkSpeed = 27;            // dump_il2cpp.cs:164779
constexpr int kEntityRoleHero = 2;                // dump_il2cpp.cs:266156
constexpr int kRarityUltimate = 6;                // dump_il2cpp.cs:324617
constexpr int kAddReasonDeveloper = 4;            // dump_il2cpp.cs:99855
constexpr int kMaxSetLevelCount = 999;

// DamageFormula.Result mirrors the dump struct (dump_il2cpp.cs:92793,
// size 0x24 -> returned via sret; the identical declaration keeps the ABI).
struct DmgResult {
    float totalDmg;
    float finalHpLost;
    bool isCrit;
    float shieldLost;
    float fireHpLost;
    float lightningHpLost;
    float poisonHpLost;
    float iceHpLost;
    float physicsHpLoss;
};

template <typename T> T* GetPtr(const unsigned char* base, std::uintptr_t off) {
    T* v = nullptr;
    std::memcpy(&v, base + off, sizeof(void*));
    return v;
}
static int ReadI32(const unsigned char* base, std::uintptr_t off) {
    int v = 0;
    std::memcpy(&v, base + off, sizeof(v));
    return v;
}
static void WriteI32(unsigned char* base, std::uintptr_t off, int v) {
    std::memcpy(base + off, &v, sizeof(v));
}
static void WriteF32(unsigned char* base, std::uintptr_t off, float v) {
    std::memcpy(base + off, &v, sizeof(v));
}
static void WritePtr(unsigned char* base, std::uintptr_t off, void* v) {
    std::memcpy(base + off, &v, sizeof(void*));
}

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

// ProtectedInt/ProtectedDouble are { string v } structs (dump_il2cpp.cs:102892
// / dump_il2cpp.cs:102931): build one through the game's own Parse/ctor so the
// encrypted string format stays intact. MethodInfo* is unused by these bodies
// (same direct-call convention as the rest of this mod).
static void* MakeProtectedInt(int value) {
    static std::atomic<void*> cached{nullptr};
    void* s = cached.load(std::memory_order_acquire);
    if (s) return s;
    using ParseFn = void* (*)(int, const void*);
    const uintptr_t addr = getAbsoluteAddress("libil2cpp.so", 0x23ADB20);
    if (!addr || !IsExecutableTarget(addr, 16)) return nullptr;
    s = reinterpret_cast<ParseFn>(addr)(value, nullptr);
    if (s) cached.store(s, std::memory_order_release);
    return s;
}

static void* MakeProtectedDoubleZero() {
    using CtorFn = void (*)(void*, double, const void*);
    const uintptr_t addr = getAbsoluteAddress("libil2cpp.so", 0x239A8EC);
    if (!addr || !IsExecutableTarget(addr, 16)) return nullptr;
    alignas(8) unsigned char buf[8] = {0};
    reinterpret_cast<CtorFn>(addr)(buf, 0.0, nullptr);
    void* s = nullptr;
    std::memcpy(&s, buf, sizeof(void*));
    return s;
}

// ---------------------------------------------------------------------------
// Anti-cheat bypass (arena / arena 2v2): permanent background hex patches,
// no UI row. AGENTS rule - gap >= 16 may patch a constant return only; the
// three targets have gaps 936/984/748 and get `ret` / `return false`.
// The arena flow's detector chain (CheckDataHackCmd.Execute ->
// IsUserDataHack) is neutralised regardless of the heap switches
// CheatTool.forEnableCheckHack (dump_il2cpp.cs:155154) and
// LocalBanData.enableBanLocal (dump_il2cpp.cs:103291), which cannot be
// patched statically. Applied while the license is valid (license-state
// handler + hack_thread), restored by DisableLicensedFeatures otherwise.
struct AntiCheatPatch {
    uintptr_t rva;
    const char* hex;  // AArch64 constant-return bytes
    const char* cite; // dump_il2cpp.cs line of the patched method
};
static const AntiCheatPatch kAntiCheatPatches[] = {
    // dump_il2cpp.cs:103783 CheckDataHackCmd.Execute -> ret (gap 936)
    {0x23B3DE4, "C0035FD6", "dump_il2cpp.cs:103783"},
    // dump_il2cpp.cs:103786 CheckDataHackCmd.IsUserDataHack -> false (gap 984)
    {0x23B418C, "00008012C0035FD6", "dump_il2cpp.cs:103786"},
    // dump_il2cpp.cs:294297 ChatUtils.IsUserDataHack -> false (gap 748)
    {0x2A59A78, "00008012C0035FD6", "dump_il2cpp.cs:294297"},
};
// Written under g_ContextMutex; the Status page reads it for diagnostics.
std::atomic<bool> g_AntiCheatApplied{false};

// Caller holds g_ContextMutex. Idempotent; all-or-nothing: stays pending
// until every target sits in an executable mapping (retried from hack_thread).
static void ApplyAntiCheatBypassLocked() {
    if (g_AntiCheatApplied.load(std::memory_order_relaxed)) return;
    if (!g_LicenseValid) return;
    for (const AntiCheatPatch& p : kAntiCheatPatches) {
        const uintptr_t addr = getAbsoluteAddress("libil2cpp.so", p.rva);
        if (!addr || !IsExecutableTarget(addr, 16)) return; // mappings not ready
    }
    for (const AntiCheatPatch& p : kAntiCheatPatches) {
        patchOffset("libil2cpp.so", p.rva, p.hex, true);
    }
    g_AntiCheatApplied.store(true, std::memory_order_release);
    LOGI("anti-cheat bypass active (%zu patches)", sizeof(kAntiCheatPatches) / sizeof(kAntiCheatPatches[0]));
}

// Caller holds g_ContextMutex. Restores the original bytes saved by
// MemoryPatch so a lost license leaves no patched code behind.
static void RestoreAntiCheatBypassLocked() {
    if (!g_AntiCheatApplied.load(std::memory_order_relaxed)) return;
    for (const AntiCheatPatch& p : kAntiCheatPatches) {
        patchOffset("libil2cpp.so", p.rva, p.hex, false);
    }
    g_AntiCheatApplied.store(false, std::memory_order_release);
    LOGI("anti-cheat bypass restored");
}

// Forward declarations for the drain used by several hooks.
void DrainMetaActions();

// GAME THREAD ONLY (drained from AddPlayTime / IsCastable / FinishSetup).
// Re-checks the license first: queued work must not survive a license change.
void DrainMetaActions() {
    static thread_local bool draining = false;
    if (draining) return;
    draining = true;
    struct DrainGuard {
        bool& flag;
        explicit DrainGuard(bool& f) : flag(f) {}
        ~DrainGuard() { flag = false; }
    } guard{draining};
    if (!g_LicenseValid) return;
    // Win Stage one-shot: dispatch the game's own Win() on the captured
    // DungeonEffectGoNextStageSystem instance (dump_il2cpp.cs:154942).
    if (g_InstantWin.enabled.load(std::memory_order_relaxed)) {
        if (g_WinFired.load(std::memory_order_relaxed) == 0) {
            void* sys = g_GoNextSystem.load(std::memory_order_acquire);
            void* win = g_WinProbe.original.load(std::memory_order_acquire);
            if (sys && win) {
                reinterpret_cast<void (*)(void*, const void*)>(win)(sys, nullptr);
                g_WinFired.store(1, std::memory_order_release);
            } else {
                g_WinFired.store(-1, std::memory_order_release);
            }
        }
    } else if (g_WinFired.load(std::memory_order_relaxed) != 0) {
        g_WinFired.store(0, std::memory_order_release);
    }
    void* mcd = g_MainData.load(std::memory_order_acquire);
    if (!mcd) return;
    unsigned char* p = static_cast<unsigned char*>(mcd);
    // Max Level: write the account level float (client-only; server may
    // reconcile on save sync).
    if (g_MaxLevel.enabled.load(std::memory_order_relaxed)) {
        WriteF32(p, kMcdLevel, g_MaxLevel.value.load(std::memory_order_relaxed));
    }
    // Playtime Lock: hold the play counter at the chosen value.
    if (g_Playtime.enabled.load(std::memory_order_relaxed)) {
        const int seconds = static_cast<int>(g_Playtime.value.load(std::memory_order_relaxed));
        if (ReadI32(p, kMcdPlayTime) != seconds) WriteI32(p, kMcdPlayTime, seconds);
    }
    // Unlimited Keys: keep curKey at maxKey (KeyData dump_il2cpp.cs:150953).
    if (g_UnlimKeys.enabled.load(std::memory_order_relaxed)) {
        unsigned char* keys = reinterpret_cast<unsigned char*>(GetPtr<void>(p, kMcdKeyData));
        if (keys) {
            const int maxKey = ReadI32(keys, kKeyMax);
            WriteF32(keys, kKeyCur, static_cast<float>(maxKey));
        }
    }
    // All Elements: re-assert maxCount = 999 on every captured socket config.
    if (g_AllElements.enabled.load(std::memory_order_relaxed)) {
        void* p999 = MakeProtectedInt(kMaxSetLevelCount);
        if (p999) {
            const int n = g_SocketCount.load(std::memory_order_acquire);
            for (int i = 0; i < n && i < kSocketCap; ++i) {
                void* info = g_SocketInfos[i].load(std::memory_order_acquire);
                if (info) WritePtr(static_cast<unsigned char*>(info), kSocketMaxCount, p999);
            }
        }
    }
}

// --- Detours ---------------------------------------------------------------

// dump_il2cpp.cs:93905 HealthComponent.ReceiveDamage (gap 248 -> hook).
// God Mode drops damage whose caster is not the captured local hero entity
// (DamageFromAttack.casterId 0x28, dump_il2cpp.cs:82208); damage the local
// hero deals still applies so enemies stay killable.
void HookReceiveDamage(void* self, void* d, const void* method) {
    using Original = void (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_RecvDmgProbe.original.load(std::memory_order_acquire));
    if (g_GodMode.enabled.load(std::memory_order_relaxed) && d) {
        const int localId = g_LocalEntityId.load(std::memory_order_acquire);
        if (localId != 0) {
            const int casterId = ReadI32(static_cast<const unsigned char*>(d), kDmgCasterId);
            if (casterId != localId) {
                g_GodSkips.fetch_add(1, std::memory_order_relaxed);
                return; // foreign/environmental damage dropped
            }
        }
    }
    if (original) original(self, d, method);
}

// dump_il2cpp.cs:93106 DamageFormula.Calculate (gap 3612 -> hook).
// High Damage scales powerScale unless the target is the Hero (enemy hitting
// the player keeps its vanilla damage); EntityRole.Hero = 2 at
// dump_il2cpp.cs:266156.
DmgResult HookCalculate(int skillCategory, int skillDamageType, float powerScale, float dmgFrameScale, void* casterStats, void* targetStats, float hitBoxModifierScale, int targetEntityRole, bool cannotCrit, bool isContributionFromModifier, int typeOfModifier, void* flagValues, bool ignorePowerScale, void* report, int dmgOverride, const void* method) {
    using Original = DmgResult (*)(int, int, float, float, void*, void*, float, int, bool, bool, int, void*, bool, void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_CalcProbe.original.load(std::memory_order_acquire));
    if (g_HighDmg.enabled.load(std::memory_order_relaxed) &&
        targetEntityRole != kEntityRoleHero) {
        powerScale *= g_HighDmg.value.load(std::memory_order_relaxed);
    }
    if (!original) return DmgResult{};
    return original(skillCategory, skillDamageType, powerScale, dmgFrameScale,
                    casterStats, targetStats, hitBoxModifierScale, targetEntityRole,
                    cannotCrit, isContributionFromModifier, typeOfModifier,
                    flagValues, ignorePowerScale, report, dmgOverride, method);
}

// dump_il2cpp.cs:383916 BattleUtils.FindTarget (gap 612 -> hook). Invisible
// returns a null Entity (class, dump_il2cpp.cs:83433): AI/auto-targeting can
// no longer acquire a target while the toggle is on; manual input skills do
// not route through this helper.
void* HookFindTarget(void* self, void* promiseWorld, void* viewRange, void* targetInfo, int specificGroupId, int specificSubId, int numOfTarget, int compareType, bool allowEnvironment, bool allowInvi, const void* method) {
    using Original = void* (*)(void*, void*, void*, void*, int, int, int, int, bool, bool, const void*);
    auto original = reinterpret_cast<Original>(
        g_FindProbe.original.load(std::memory_order_acquire));
    if (g_Invisible.enabled.load(std::memory_order_relaxed)) return nullptr;
    return original ? original(self, promiseWorld, viewRange, targetInfo,
                               specificGroupId, specificSubId, numOfTarget,
                               compareType, allowEnvironment, allowInvi, method)
                    : nullptr;
}

// dump_il2cpp.cs:83093 SkillCastingRequirement.IsCastable (gap 128 -> hook).
// No Cooldown: the skill gate always reports castable (cooldown resources and
// conditions are bypassed while the toggle is on).
bool HookIsCastable(void* self, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_CastableProbe.original.load(std::memory_order_acquire));
    if (g_NoCooldown.enabled.load(std::memory_order_relaxed)) return true;
    return original ? original(self, method) : false;
}

// Offensive StatsType family (RawAtk, CritDmgScale, SkillScale, Boss/Hero
// DmgScale, elemental RawAtk, NormalAtkUpScale) - enum at dump_il2cpp.cs:164749.
static bool IsOffensiveStatType(int type) {
    switch (type) {
        case 1: case 2: case 6: case 7: case 8:
        case 16: case 19: case 22: case 25: case 34:
            return true;
        default:
            return false;
    }
}

// Shared scale for the Stats read paths (AtkSpeed toggle + Stat Scale toggle).
static float ScaleStatsValue(void* self, float v) {
    if (!self || v == 0.0f) return v;
    const int type = ReadI32(static_cast<const unsigned char*>(self), kStatsType);
    if (g_AtkSpeed.enabled.load(std::memory_order_relaxed) &&
        type == kStatsTypeAtkSpeed) {
        return v * g_AtkSpeed.value.load(std::memory_order_relaxed);
    }
    if (g_StatScale.enabled.load(std::memory_order_relaxed) &&
        IsOffensiveStatType(type)) {
        return v * g_StatScale.value.load(std::memory_order_relaxed);
    }
    return v;
}

// dump_il2cpp.cs:164595 Stats.get_BaseFloatValue (gap 28 -> hook).
float HookBaseFloatValue(void* self, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_BaseFloatProbe.original.load(std::memory_order_acquire));
    if (!original) return 0.0f;
    return ScaleStatsValue(self, original(self, method));
}

// dump_il2cpp.cs:164646 Stats.BakeFloatValue (gap 32 -> hook): the baked
// value stored back into the stat is scaled, so later get_BakedFloatValue
// reads (field-backed) observe the scale. Toggle before entering battle for
// full coverage; modifier changes re-bake mid-run.
float HookBakeFloatValue(void* self, const void* method) {
    using Original = float (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_BakeFloatProbe.original.load(std::memory_order_acquire));
    if (!original) return 0.0f;
    return ScaleStatsValue(self, original(self, method));
}

// dump_il2cpp.cs:154963 DungeonEffectGoNextStageSystem.Win (gap 124 -> hook).
// Pass-through that publishes the trampoline for DrainMetaActions.
void HookWin(void* self, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_WinProbe.original.load(std::memory_order_acquire));
    if (original) original(self, method);
}

// dump_il2cpp.cs:154954 DungeonEffectGoNextStageSystem.FinishSetupDungeon
// (gap 216 -> hook): captures the system instance Win() is dispatched on.
void HookFinishSetup(void* self, void* dungeonLogic, const void* method) {
    using Original = void (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_FinishSetupProbe.original.load(std::memory_order_acquire));
    if (self) g_GoNextSystem.store(self, std::memory_order_release);
    if (original) original(self, dungeonLogic, method);
    DrainMetaActions();
}

// dump_il2cpp.cs:101436 MainCharacterData.AddPlayTime (gap 24 -> hook).
// Captures the account object and drains the meta writes (level, playtime,
// keys) on the game thread.
void HookAddPlayTime(void* self, int second, const void* method) {
    using Original = void (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_AddPTProbe.original.load(std::memory_order_acquire));
    if (self) g_MainData.store(self, std::memory_order_release);
    if (original) original(self, second, method);
    DrainMetaActions();
}

// dump_il2cpp.cs:102557 UserData.AddPlayTime (gap 24 -> hook): captures the
// profile object (AncientOpalData lives at 0x80, dump_il2cpp.cs:102468).
void HookAddPlayTimeUser(void* self, int second, const void* method) {
    using Original = void (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_AddPTUProbe.original.load(std::memory_order_acquire));
    if (self) g_UserData.store(self, std::memory_order_release);
    if (original) original(self, second, method);
    DrainMetaActions();
}

// dump_il2cpp.cs:91553 NodeProgress.IsCompletedStar (gap 48 -> hook).
bool HookIsCompletedStar(void* self, int index, const void* method) {
    using Original = bool (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_StarsQProbe.original.load(std::memory_order_acquire));
    if (g_Stars3.enabled.load(std::memory_order_relaxed)) return true;
    return original ? original(self, index, method) : false;
}

// dump_il2cpp.cs:91556 NodeProgress.SetCompletedStar (gap 52 -> hook):
// marking any star marks all three (the game writes its own array).
void HookSetCompletedStar(void* self, int index, const void* method) {
    using Original = void (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_StarsSetProbe.original.load(std::memory_order_acquire));
    if (!original) return;
    if (g_Stars3.enabled.load(std::memory_order_relaxed)) {
        original(self, 0, method);
        original(self, 1, method);
        original(self, 2, method);
        return;
    }
    original(self, index, method);
}

// dump_il2cpp.cs:102882 UserDataUtils.CheckMainCharacterDataAvailable
// (gap 380 -> hook): every character reads as owned.
bool HookCharAvailable(void* userData, void* character, const void* method) {
    using Original = bool (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_CheckAvailProbe.original.load(std::memory_order_acquire));
    if (g_AllChars.enabled.load(std::memory_order_relaxed)) return true;
    return original ? original(userData, character, method) : false;
}

// dump_il2cpp.cs:99346 ValidateUserDataCmd.ValidateCostumeData (gap 1252 ->
// hook): costume validation no longer rejects during account validation.
void HookValidateCostume(void* self, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_ValidateCostumeProbe.original.load(std::memory_order_acquire));
    if (g_AllCostumes.enabled.load(std::memory_order_relaxed)) return;
    if (original) original(self, method);
}

// dump_il2cpp.cs:277876 FeatureUnlockedData.HasUnlocked (gap 88 -> hook).
bool HookHasUnlocked(void* self, int featureName, const void* method) {
    using Original = bool (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_HasUnlockedProbe.original.load(std::memory_order_acquire));
    if (g_CoreMenu.enabled.load(std::memory_order_relaxed)) return true;
    return original ? original(self, featureName, method) : false;
}

// dump_il2cpp.cs:277939 FeatureUtils.IsUnlockFeature (gap 276 -> hook).
bool HookIsUnlockFeature(int featureName, void* mainCharacterData, void* configManager, const void* method) {
    using Original = bool (*)(int, void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_UnlockFeatProbe.original.load(std::memory_order_acquire));
    if (g_CoreMenu.enabled.load(std::memory_order_relaxed)) return true;
    return original ? original(featureName, mainCharacterData, configManager, method)
                    : false;
}

// dump_il2cpp.cs:120034 SphereSocketTypeInfo.get_Type (gap 92 -> hook).
// All Elements: latch the config instance and force maxCount = 999 so every
// socket element type passes its count check.
int HookSocketType(void* self, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_SocketTypeProbe.original.load(std::memory_order_acquire));
    if (self && g_AllElements.enabled.load(std::memory_order_relaxed)) {
        int n = g_SocketCount.load(std::memory_order_acquire);
        bool seen = false;
        for (int i = 0; i < n && i < kSocketCap; ++i) {
            if (g_SocketInfos[i].load(std::memory_order_acquire) == self) {
                seen = true;
                break;
            }
        }
        if (!seen && n < kSocketCap) {
            if (g_SocketCount.compare_exchange_strong(n, n + 1)) {
                g_SocketInfos[n].store(self, std::memory_order_release);
            }
        }
        void* p999 = MakeProtectedInt(kMaxSetLevelCount);
        if (p999) WritePtr(static_cast<unsigned char*>(self), kSocketMaxCount, p999);
    }
    return original ? original(self, method) : 0;
}

// dump_il2cpp.cs:218268 SphereCollectData.get_Rarity (gap 24 -> hook).
// Orb Max: spheres read as Rarity.Ultimate (dump_il2cpp.cs:324617) - the dump
// has no per-sphere level field, rarity is the sphere's power tier.
int HookSphereRarity(void* self, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_SphereRarityProbe.original.load(std::memory_order_acquire));
    if (g_OrbMax.enabled.load(std::memory_order_relaxed)) return kRarityUltimate;
    return original ? original(self, method) : 0;
}

// Auto Ascended: ascend/evolve rarity caps forced to Ultimate. Each overload
// keeps its own probe so the correct trampoline is restored (shared callback
// would call the wrong original). Overload signatures (dump_il2cpp.cs:15883/
// 15886/15889/15892, gaps 32/44/32/44): (Difficulty, ConfigManager, method)
// or (MainCharacterData*, ConfigManager, method) - register-identical.
static int RarityCapImpl(void* original, void* a, void* b, const void* method) {
    using Original = int (*)(void*, void*, const void*);
    if (g_AutoAscended.enabled.load(std::memory_order_relaxed)) return kRarityUltimate;
    return original ? reinterpret_cast<Original>(original)(a, b, method) : 0;
}
int HookAscendCapDifficulty(void* a, void* b, const void* method) {
    return RarityCapImpl(g_AscendCapDProbe.original.load(std::memory_order_acquire), a, b, method);
}
int HookAscendCapMainChar(void* a, void* b, const void* method) {
    return RarityCapImpl(g_AscendCapMProbe.original.load(std::memory_order_acquire), a, b, method);
}
int HookEvolveCapDifficulty(void* a, void* b, const void* method) {
    return RarityCapImpl(g_EvolveCapDProbe.original.load(std::memory_order_acquire), a, b, method);
}
int HookEvolveCapMainChar(void* a, void* b, const void* method) {
    return RarityCapImpl(g_EvolveCapMProbe.original.load(std::memory_order_acquire), a, b, method);
}

// dump_il2cpp.cs:247697 UpgradeItemLogic.GetUpgradeCost (gap 172 -> hook).
// Free Ancient/Spirit: upgrade cost reads as 0.
int HookGetUpgradeCost(void* self, const void* method) {
    using Original = int (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_UpCostProbe.original.load(std::memory_order_acquire));
    if (g_FreeAncient.enabled.load(std::memory_order_relaxed)) return 0;
    return original ? original(self, method) : 0;
}

// dump_il2cpp.cs:112717 EquipmentLevelUpPrice.GetPrice (gap 84 -> hook).
// Free Set Upgrade: price reads as ProtectedDouble 0 (struct built via its
// own ctor, dump_il2cpp.cs:102939).
void* HookGetPrice(void* self, int resourcesType, const void* method) {
    using Original = void* (*)(void*, int, const void*);
    auto original = reinterpret_cast<Original>(
        g_GetPriceProbe.original.load(std::memory_order_acquire));
    if (g_FreeSet.enabled.load(std::memory_order_relaxed)) {
        void* zero = MakeProtectedDoubleZero();
        if (zero) return zero;
    }
    return original ? original(self, resourcesType, method) : nullptr;
}

// dump_il2cpp.cs:102087 ResourceDataExtension.ConsumeValue (gap 648 -> hook).
// Refund path: after the game consumes, Add() the same amount back
// (ResourceData.Add dump_il2cpp.cs:102062, AddReason.Developer = 4 at
// dump_il2cpp.cs:99855) for the gated resources - net cost 0.
void HookConsumeValue(void* resourceData, int value, int consumeReason, void** encryptValue, const void* method) {
    using Original = void (*)(void*, int, int, void**, const void*);
    auto original = reinterpret_cast<Original>(
        g_ConsumeProbe.original.load(std::memory_order_acquire));
    if (original) original(resourceData, value, consumeReason, encryptValue, method);
    if (!g_LicenseValid || !resourceData || value <= 0) return;
    bool gate = false;
    if (g_UnlimTickets.enabled.load(std::memory_order_relaxed)) {
        void* td = g_TicketData.load(std::memory_order_acquire);
        if (td && td == resourceData) gate = true;
    }
    if (!gate && g_FreeOpals.enabled.load(std::memory_order_relaxed)) {
        void* ud = g_UserData.load(std::memory_order_acquire);
        if (ud) {
            void* opal = GetPtr<void>(static_cast<const unsigned char*>(ud), kUdOpalData);
            if (opal && opal == resourceData) gate = true;
        }
    }
    if (!gate && (g_FreeAncient.enabled.load(std::memory_order_relaxed) ||
                  g_FreeSet.enabled.load(std::memory_order_relaxed))) {
        gate = true; // upgrade materials / gold refunded while a free toggle is on
    }
    if (!gate) return;
    using AddFn = void (*)(void*, int, int);
    const uintptr_t addr = getAbsoluteAddress("libil2cpp.so", 0x23A22A8);
    if (addr && IsExecutableTarget(addr, 16))
        reinterpret_cast<AddFn>(addr)(resourceData, value, kAddReasonDeveloper);
}

// dump_il2cpp.cs:272045 GachaEventDrawLogic.GetGachaEventData (gap 184 ->
// hook): captures GachaEventData so ticketData (0x18, dump_il2cpp.cs:272268)
// can be gated in ConsumeValue.
void* HookGetGachaData(void* self, void* mainCharacterData, void* configManager, const void* method) {
    using Original = void* (*)(void*, void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_GachaDataProbe.original.load(std::memory_order_acquire));
    void* data = original ? original(self, mainCharacterData, configManager, method)
                          : nullptr;
    if (data) {
        void* tickets = GetPtr<void>(static_cast<const unsigned char*>(data), kTicketData);
        if (tickets) g_TicketData.store(tickets, std::memory_order_release);
    }
    return data;
}

// dump_il2cpp.cs:272036 GachaEventDrawLogic.RandomPick (gap 816 -> hook).
// Gacha Reward: force the chosen index; All Rarities: take the last pool
// entry (config lists are ordered common -> rarest). List<T>._items/_size at
// 0x10/0x18 (dump_il2cpp.cs:476360/476361); object-array elements sit at
// +0x18 on modern il2cpp, +0x20 when a legacy null bounds pointer occupies
// +0x18 - detected at runtime.
void* HookRandomPick(void* total, const void* method) {
    using Original = void* (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_RandomPickProbe.original.load(std::memory_order_acquire));
    const bool idxMode = g_GachaPick.enabled.load(std::memory_order_relaxed);
    const bool rarMode = g_AllRarities.enabled.load(std::memory_order_relaxed);
    if ((!idxMode && !rarMode) || !total) return original ? original(total, method) : nullptr;
    int size = 0;
    std::memcpy(&size, static_cast<unsigned char*>(total) + kListSize, sizeof(int));
    if (size <= 0) return original ? original(total, method) : nullptr;
    void* items = GetPtr<void>(static_cast<unsigned char*>(total), kListItems);
    if (!items) return original ? original(total, method) : nullptr;
    int elemOff = 0x18;
    void* first = nullptr;
    std::memcpy(&first, static_cast<unsigned char*>(items) + 0x18, sizeof(void*));
    if (first == nullptr) elemOff = 0x20; // legacy layout: null bounds slot
    int idx = size - 1;
    if (idxMode) {
        int want = static_cast<int>(g_GachaPick.value.load(std::memory_order_relaxed) + 0.5f);
        if (want < 0) want = 0;
        if (want >= size) want = size - 1;
        idx = want;
    }
    void* pick = nullptr;
    std::memcpy(&pick, static_cast<unsigned char*>(items) + elemOff +
                           static_cast<std::ptrdiff_t>(idx) * sizeof(void*),
                sizeof(void*));
    if (!pick) return original ? original(total, method) : nullptr;
    return pick;
}

// dump_il2cpp.cs:324204 InstantLevelUpEquipmentView.LevelUpCount (gap 272 ->
// hook): the instant level-up button applies up to 999 levels while Max Set
// Level is on (combine with Free Set Upgrade for cost 0).
int HookLevelUpCount(void* self, void* equipmentCollectData, void* mainCharacterData, const void* method) {
    using Original = int (*)(void*, void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_LevelUpCountProbe.original.load(std::memory_order_acquire));
    if (g_MaxSetLevel.enabled.load(std::memory_order_relaxed)) return kMaxSetLevelCount;
    return original ? original(self, equipmentCollectData, mainCharacterData, method) : 0;
}

// WorldRankUtils.GetEquipmentLevelCap overloads (dump_il2cpp.cs:15865/15868,
// gaps 56/24): cap reads as ProtectedInt 999 while Max Set Level is on.
// Per-overload wrappers again - each probe owns its own trampoline.
static void* LevelCapImpl(void* original, void* a, void* b, const void* method) {
    using Original = void* (*)(void*, void*, const void*);
    if (g_MaxSetLevel.enabled.load(std::memory_order_relaxed)) {
        void* s = MakeProtectedInt(kMaxSetLevelCount);
        if (s) return s;
    }
    return original ? reinterpret_cast<Original>(original)(a, b, method) : nullptr;
}
void* HookLevelCapDifficulty(void* a, void* b, const void* method) {
    return LevelCapImpl(g_CapDProbe.original.load(std::memory_order_acquire), a, b, method);
}
void* HookLevelCapMainChar(void* a, void* b, const void* method) {
    return LevelCapImpl(g_CapMProbe.original.load(std::memory_order_acquire), a, b, method);
}

// dump_il2cpp.cs:373192 AncientWeaponUtils.GetSubStatScale (gap 192 -> hook).
// SubStat Max: scale the rolled substat value.
float HookSubStatScale(void* ancientWeaponCollectData, int statType, void* mainCharacterData, void* configManager, const void* method) {
    using Original = float (*)(void*, int, void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_SubStatProbe.original.load(std::memory_order_acquire));
    if (!original) return 0.0f;
    const float v = original(ancientWeaponCollectData, statType, mainCharacterData,
                             configManager, method);
    if (g_SubStatMax.enabled.load(std::memory_order_relaxed))
        return v * g_SubStatMax.value.load(std::memory_order_relaxed);
    return v;
}

// dump_il2cpp.cs:33542 OnBannedByBlacklistCmd.Execute (gap 1112 -> hook).
// Unban Handling (client-only): the local client ignores the ban command and
// never shows the ban popup; the server-side ban itself is unchanged.
void HookBannedExecute(void* self, const void* method) {
    using Original = void (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_BannedProbe.original.load(std::memory_order_acquire));
    if (g_Unbanned.enabled.load(std::memory_order_relaxed)) return;
    if (original) original(self, method);
}

// dump_il2cpp.cs:86418 DungeonFactory.<.ctor>b__2 spawn handler (gap 196 ->
// hook): a spawn whose args carry HeroConfig.BasicStats (0x28,
// dump_il2cpp.cs:266170) is the hero - in the solo dungeon that entity id
// (dump_il2cpp.cs:83436) is the local player, gating God Mode.
void HookSpawnHandler(void* sender, void* args, const void* method) {
    using Original = void (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_SpawnProbe.original.load(std::memory_order_acquire));
    if (original) original(sender, args, method);
    if (!args) return;
    void* entity = GetPtr<void>(static_cast<unsigned char*>(args), kSpawnEntity);
    void* basic = GetPtr<void>(static_cast<unsigned char*>(args), kSpawnBasicStats);
    if (entity && basic) {
        const int id = ReadI32(static_cast<unsigned char*>(entity), kEntityId);
        if (id != 0) {
            g_LocalEntityId.store(id, std::memory_order_release);
            g_HasLocalId.store(true, std::memory_order_release);
        }
    }
}

// Recomputes every chained toggle from the raw install results. Idempotent:
// called after the first pass and again after every retry round so a hook
// that only succeeded on a later attempt un-greys its whole group.
void FinalizeAvailability() {
    const bool recvChain = g_RecvDmgProbe.installed && g_SpawnProbe.installed;
    g_GodMode.available = recvChain;
    g_HighDmg.available = g_CalcProbe.installed;
    g_Invisible.available = g_FindProbe.installed;
    g_NoCooldown.available = g_CastableProbe.installed;
    const bool statsChain = g_BaseFloatProbe.installed && g_BakeFloatProbe.installed;
    g_AtkSpeed.available = statsChain;
    g_StatScale.available = statsChain;
    g_InstantWin.available = g_WinProbe.installed && g_FinishSetupProbe.installed;
    const bool mcdChain = g_AddPTProbe.installed;
    g_MaxLevel.available = mcdChain;
    g_Playtime.available = mcdChain;
    g_UnlimKeys.available = mcdChain;
    g_Stars3.available = g_StarsQProbe.installed && g_StarsSetProbe.installed;
    g_AllChars.available = g_CheckAvailProbe.installed;
    g_AllCostumes.available = g_ValidateCostumeProbe.installed;
    g_CoreMenu.available = g_HasUnlockedProbe.installed && g_UnlockFeatProbe.installed;
    g_AllElements.available = g_SocketTypeProbe.installed;
    g_OrbMax.available = g_SphereRarityProbe.installed;
    g_AutoAscended.available = g_AscendCapDProbe.installed && g_AscendCapMProbe.installed &&
                               g_EvolveCapDProbe.installed && g_EvolveCapMProbe.installed;
    g_Unbanned.available = g_BannedProbe.installed;
    const bool consumeChain = g_ConsumeProbe.installed;
    g_FreeAncient.available = g_UpCostProbe.installed && consumeChain;
    g_FreeSet.available = g_GetPriceProbe.installed && consumeChain;
    g_UnlimTickets.available = consumeChain && g_GachaDataProbe.installed;
    g_FreeOpals.available = consumeChain && g_AddPTUProbe.installed;
    g_GachaPick.available = g_RandomPickProbe.installed;
    g_AllRarities.available = g_RandomPickProbe.installed;
    g_SubStatMax.available = g_SubStatProbe.installed;
    g_MaxSetLevel.available = g_LevelUpCountProbe.installed && g_CapDProbe.installed &&
                              g_CapMProbe.installed;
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

void BoolHookControl(const char* label, ValueHook<bool>& state) {
    bool enabled = state.enabled.load(std::memory_order_relaxed);
    ImGui::BeginDisabled(!state.available);
    if (ToggleRow(label, &enabled)) state.enabled.store(enabled, std::memory_order_relaxed);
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

// Every feature toggle the license gate owns - losing the license must leave
// no cheat behind (values are also re-pinned by the test suite).
ValueHook<bool>* const kBoolFeatures[] = {
    &g_GodMode, &g_Invisible, &g_NoCooldown, &g_InstantWin,
    &g_Stars3, &g_AllChars, &g_AllCostumes, &g_CoreMenu,
    &g_AllElements, &g_OrbMax, &g_AutoAscended, &g_Unbanned,
    &g_FreeAncient, &g_FreeSet, &g_UnlimTickets, &g_UnlimKeys,
    &g_FreeOpals, &g_AllRarities,
};
ValueHook<float>* const kFloatFeatures[] = {
    &g_HighDmg, &g_AtkSpeed, &g_MaxLevel, &g_Playtime,
    &g_MaxSetLevel, &g_GachaPick, &g_StatScale, &g_SubStatMax,
};

// Called under g_ContextMutex whenever authorization is lost. Resets every
// feature flag - no cheat may survive a lost license.
void DisableLicensedFeatures() {
    for (ValueHook<bool>* f : kBoolFeatures) f->enabled.store(false, std::memory_order_relaxed);
    for (ValueHook<float>* f : kFloatFeatures) f->enabled.store(false, std::memory_order_relaxed);
    g_WinFired.store(0, std::memory_order_release);
    RestoreAntiCheatBypassLocked();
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
    ImGui::SetWindowSize(ImVec2(size, size), ImGuiCond_Always);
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
                        ImVec2(c.x + size * 0.025f, c.y + size * 0.16f),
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
    ImGui::SetWindowSize(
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
    static const char* const pages[] = {"Combat", "Adventure", "Economy", "Status", "Hack Tool"};
    static const char* const details[] = {"Tempur dan pertahanan", "Progres akun dan dunia",
                                         "Item, gacha dan upgrade", "Status hook dan capture",
                                         "Alat pengembang"};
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
    ImGui::PushID(g_SelectedPage); // Keep scroll positions separate per page.
    ImGui::BeginChild("##page", ImVec2(0, 0));
    ImGui::TextColored(ImVec4(0.60f, 0.83f, 0.72f, 1.0f), "%s", pages[g_SelectedPage]);
    ImGui::TextDisabled("%s", details[g_SelectedPage]);
    ImGui::Spacing();
    // Combat page: battle-simulation hooks (client-side, effective locally).
    if (g_SelectedPage == 0) {
        BoolHookControl("God Mode", g_GodMode);
        FloatHookControl("High Damage", "##highdmg", g_HighDmg, 1.0f, 10.0f);
        BoolHookControl("Invisible", g_Invisible);
        BoolHookControl("No Cooldown", g_NoCooldown);
        FloatHookControl("Attack Speed", "##atkspeed", g_AtkSpeed, 1.0f, 10.0f);
        BoolHookControl("Win Stage", g_InstantWin);
        const int winState = g_WinFired.load(std::memory_order_relaxed);
        if (winState == 1) ImGui::TextDisabled("Stage win dispatched");
        else if (winState == -1) ImGui::TextDisabled("Enter a stage first");
        if (g_GodMode.enabled.load(std::memory_order_relaxed) &&
            !g_HasLocalId.load(std::memory_order_relaxed))
            ImGui::TextDisabled("Local hero not captured yet - enter a stage once");
        if (g_GodMode.enabled.load(std::memory_order_relaxed))
            ImGui::TextDisabled("Damage dropped: %d", g_GodSkips.load(std::memory_order_relaxed));
    }
    // Adventure page: account/meta writes (client-only; server may reconcile).
    if (g_SelectedPage == 1) {
        FloatHookControl("Max Level", "##maxlevel", g_MaxLevel, 1.0f, 100.0f);
        FloatHookControl("Playtime Lock", "##playtime", g_Playtime, 0.0f, 2000000.0f);
        FloatHookControl("Max Set Level", "##maxsetlevel", g_MaxSetLevel, 1.0f, 999.0f);
        BoolHookControl("Unlock All Stars", g_Stars3);
        BoolHookControl("Unlock Characters", g_AllChars);
        BoolHookControl("Unlock Costumes", g_AllCostumes);
        BoolHookControl("Core Menu", g_CoreMenu);
        BoolHookControl("All Elements", g_AllElements);
        BoolHookControl("Orb Max Rarity", g_OrbMax);
        BoolHookControl("Auto Ascended", g_AutoAscended);
        BoolHookControl("Unban Handling", g_Unbanned);
        if (!g_MainData.load(std::memory_order_relaxed))
            ImGui::TextDisabled("Account not captured - open the lobby once");
    }
    // Economy page: currency refunds, gacha picks and value scales.
    if (g_SelectedPage == 2) {
        BoolHookControl("Free Ancient Spirit", g_FreeAncient);
        BoolHookControl("Free Set Upgrade", g_FreeSet);
        BoolHookControl("Unlimited Tickets", g_UnlimTickets);
        BoolHookControl("Unlimited Keys", g_UnlimKeys);
        BoolHookControl("Free Opal Shop", g_FreeOpals);
        FloatHookControl("Gacha Reward #", "##gachapick", g_GachaPick, 0.0f, 24.0f);
        BoolHookControl("All Rarities", g_AllRarities);
        FloatHookControl("Stat Scale", "##statscale", g_StatScale, 1.0f, 10.0f);
        FloatHookControl("SubStat Max", "##substatmax", g_SubStatMax, 1.0f, 10.0f);
        ImGui::TextDisabled("Gacha picks and refunds are client-only");
    }
    // Status page: capture/hook diagnostics (the only channel without logcat).
    if (g_SelectedPage == 3) {
        ImGui::TextDisabled("Captures");
        ImGui::Text("Account: %s", g_MainData.load(std::memory_order_relaxed) ? "ready" : "not ready");
        ImGui::Text("Profile: %s", g_UserData.load(std::memory_order_relaxed) ? "ready" : "not ready");
        ImGui::Text("Tickets: %s", g_TicketData.load(std::memory_order_relaxed) ? "ready" : "not ready");
        ImGui::Text("Local hero id: %s",
                    g_HasLocalId.load(std::memory_order_relaxed)
                        ? std::to_string(g_LocalEntityId.load(std::memory_order_relaxed)).c_str()
                        : "not captured");
        ImGui::Text("Stage system: %s",
                    g_GoNextSystem.load(std::memory_order_relaxed) ? "ready" : "not ready");
        ImGui::Text("Socket configs latched: %d", g_SocketCount.load(std::memory_order_relaxed));
        ImGui::Spacing();
        ImGui::TextDisabled("Hooks");
        const int installedCount =
            (g_RecvDmgProbe.installed ? 1 : 0) + (g_CalcProbe.installed ? 1 : 0) +
            (g_FindProbe.installed ? 1 : 0) + (g_CastableProbe.installed ? 1 : 0) +
            (g_BaseFloatProbe.installed ? 1 : 0) + (g_BakeFloatProbe.installed ? 1 : 0) +
            (g_WinProbe.installed ? 1 : 0) + (g_AddPTProbe.installed ? 1 : 0) +
            (g_AddPTUProbe.installed ? 1 : 0) + (g_StarsQProbe.installed ? 1 : 0) +
            (g_StarsSetProbe.installed ? 1 : 0) + (g_CheckAvailProbe.installed ? 1 : 0) +
            (g_ValidateCostumeProbe.installed ? 1 : 0) + (g_HasUnlockedProbe.installed ? 1 : 0) +
            (g_UnlockFeatProbe.installed ? 1 : 0) + (g_SocketTypeProbe.installed ? 1 : 0) +
            (g_SphereRarityProbe.installed ? 1 : 0) + (g_AscendCapDProbe.installed ? 1 : 0) +
            (g_AscendCapMProbe.installed ? 1 : 0) + (g_EvolveCapDProbe.installed ? 1 : 0) +
            (g_EvolveCapMProbe.installed ? 1 : 0) + (g_UpCostProbe.installed ? 1 : 0) +
            (g_GetPriceProbe.installed ? 1 : 0) + (g_ConsumeProbe.installed ? 1 : 0) +
            (g_GachaDataProbe.installed ? 1 : 0) + (g_RandomPickProbe.installed ? 1 : 0) +
            (g_LevelUpCountProbe.installed ? 1 : 0) + (g_CapDProbe.installed ? 1 : 0) +
            (g_CapMProbe.installed ? 1 : 0) + (g_SubStatProbe.installed ? 1 : 0) +
            (g_BannedProbe.installed ? 1 : 0) + (g_FinishSetupProbe.installed ? 1 : 0) +
            (g_SpawnProbe.installed ? 1 : 0);
        ImGui::Text("Hooks installed: %d/33", installedCount);
        if (installedCount < 33 && !g_InstallRetries.empty())
            ImGui::TextDisabled("Retrying failed installs...");
        ImGui::Text("Anti-cheat bypass: %s",
                    g_AntiCheatApplied.load(std::memory_order_relaxed) ? "active" : "off");
        ImGui::Spacing();
        ImGui::TextDisabled("God mode drops: %d", g_GodSkips.load(std::memory_order_relaxed));
    }
    // Hack Tool page (#27): master switch for every feature plus about notes.
    if (g_SelectedPage == 4) {
        ImGui::TextDisabled("Master");
        if (ImGui::Button("Enable All", ImVec2(-1.0f, 32.0f * g_Scale))) {
            for (ValueHook<bool>* f : kBoolFeatures) f->enabled.store(true, std::memory_order_relaxed);
            for (ValueHook<float>* f : kFloatFeatures) f->enabled.store(true, std::memory_order_relaxed);
        }
        if (ImGui::Button("Disable All", ImVec2(-1.0f, 32.0f * g_Scale))) {
            for (ValueHook<bool>* f : kBoolFeatures) f->enabled.store(false, std::memory_order_relaxed);
            for (ValueHook<float>* f : kFloatFeatures) f->enabled.store(false, std::memory_order_relaxed);
            g_WinFired.store(0, std::memory_order_release);
        }
        ImGui::Spacing();
        ImGui::TextDisabled("About");
        ImGui::TextWrapped(
            "Void Mod overlay for Shadow Hunter. Every feature toggle resets "
            "when the license is lost. Server-validated values are client-only.");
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
        // Permanent background anti-cheat bypass: on with the license, no UI.
        ApplyAntiCheatBypassLocked();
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
        style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.31f, 0.35f, 0.36f, 1.0f);
        style.Colors[ImGuiCol_FrameBgActive] = ImVec4(0.34f, 0.40f, 0.38f, 1.0f);
        style.Colors[ImGuiCol_Button] = ImVec4(0.31f, 0.37f, 0.35f, 1.0f);
        style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.39f, 0.47f, 0.44f, 1.0f);
        style.Colors[ImGuiCol_ButtonActive] = ImVec4(0.44f, 0.55f, 0.49f, 1.0f);
        style.Colors[ImGuiCol_SliderGrab] = ImVec4(0.54f, 0.78f, 0.66f, 1.0f);
        style.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.68f, 0.87f, 0.74f, 1.0f);
        style.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0.18f, 0.20f, 0.21f, 0.0f);
        style.Colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.40f, 0.45f, 0.44f, 1.0f);
        style.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.52f, 0.59f, 0.57f, 1.0f);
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
    io.DeltaTime = (g_Time > 0) ? (float)(now - g_Time) : (1.0f / 60.0f);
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
    (void)clazz;
    return (jint)input_bridge::GetInputCursor();
}

JNIEXPORT jint JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeGetInputFlags(JNIEnv* env, jclass clazz) {
    (void)clazz;
    return (jint)input_bridge::GetInputFlags();
}

JNIEXPORT jlong JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeGetAckInputSeq(JNIEnv* env, jclass clazz) {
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
            inserted.assign(utf, (size_t)env->GetStringLength(insertText));
            env->ReleaseStringUTFChars(insertText, utf);
        }
    }

    input_bridge::QueueTextEdit((uint64_t)seq, (int)delStart, (int)delLen, inserted);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeSetInputSelection(
        JNIEnv* env, jclass clazz, jint selStart, jint selEnd) {
    (void)clazz;
    input_bridge::SetInputSelection((int)selStart, (int)selEnd);
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeCommitInputText(JNIEnv* env, jclass clazz) {
    (void)clazz;
    input_bridge::CommitInputText();
}

JNIEXPORT void JNICALL
Java_com_aide_imgui_ImGuiGLSurfaceView_nativeCancelInputText(JNIEnv* env, jclass clazz) {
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
    // maps segments progressively and /proc/self/maps can be unreadable for a
    // moment under boot pressure. Wait until the highest hooked RVA sits in
    // a readable executable region so the first pass does not skip targets.
    for (int i = 0; i < 30 && !g_StopHackThread.load(); ++i) {
        uintptr_t top = getAbsoluteAddress("libil2cpp.so", 0x29CE084);
        if (top != 0 && IsExecutableTarget(top, 20)) break;
        sleep(1);
    }
    // RVAs correspond to dump_il2cpp.cs; they are not portable across game builds.
    // Every line comment below is the verified dump_il2cpp.cs line for that RVA.
    pthread_mutex_lock(&g_ContextMutex);
    if (!g_StopHackThread.load()) {
        // Shadow Hunter hooks; every line cites the verified dump_il2cpp.cs line.
        // dump_il2cpp.cs:93905 HealthComponent.ReceiveDamage (gap 248 -> hook)
        InstallValueHook(g_RecvDmgProbe, 0x2353888, reinterpret_cast<void*>(HookReceiveDamage));
        // dump_il2cpp.cs:93106 DamageFormula.Calculate (gap 3612 -> hook)
        InstallValueHook(g_CalcProbe, 0x2342D2C, reinterpret_cast<void*>(HookCalculate));
        // dump_il2cpp.cs:383916 BattleUtils.FindTarget (gap 612 -> hook)
        InstallValueHook(g_FindProbe, 0x20B31B8, reinterpret_cast<void*>(HookFindTarget));
        // dump_il2cpp.cs:83093 SkillCastingRequirement.IsCastable (gap 128 -> hook)
        InstallValueHook(g_CastableProbe, 0x22EF358, reinterpret_cast<void*>(HookIsCastable));
        // dump_il2cpp.cs:164595 Stats.get_BaseFloatValue (gap 28 -> hook)
        InstallValueHook(g_BaseFloatProbe, 0x261FF50, reinterpret_cast<void*>(HookBaseFloatValue));
        // dump_il2cpp.cs:164646 Stats.BakeFloatValue (gap 32 -> hook)
        InstallValueHook(g_BakeFloatProbe, 0x2621FF0, reinterpret_cast<void*>(HookBakeFloatValue));
        // dump_il2cpp.cs:154963 DungeonEffectGoNextStageSystem.Win (gap 124 -> hook)
        InstallValueHook(g_WinProbe, 0x25CA9C0, reinterpret_cast<void*>(HookWin));
        // dump_il2cpp.cs:154954 DungeonEffectGoNextStageSystem.FinishSetupDungeon (gap 216 -> hook)
        InstallValueHook(g_FinishSetupProbe, 0x25CA5BC, reinterpret_cast<void*>(HookFinishSetup));
        // dump_il2cpp.cs:101436 MainCharacterData.AddPlayTime (gap 24 -> hook)
        InstallValueHook(g_AddPTProbe, 0x23A21F8, reinterpret_cast<void*>(HookAddPlayTime));
        // dump_il2cpp.cs:102557 UserData.AddPlayTime (gap 24 -> hook)
        InstallValueHook(g_AddPTUProbe, 0x23A3DB0, reinterpret_cast<void*>(HookAddPlayTimeUser));
        // dump_il2cpp.cs:91553 NodeProgress.IsCompletedStar (gap 48 -> hook)
        InstallValueHook(g_StarsQProbe, 0x2335B9C, reinterpret_cast<void*>(HookIsCompletedStar));
        // dump_il2cpp.cs:91556 NodeProgress.SetCompletedStar (gap 52 -> hook)
        InstallValueHook(g_StarsSetProbe, 0x2335BCC, reinterpret_cast<void*>(HookSetCompletedStar));
        // dump_il2cpp.cs:102882 UserDataUtils.CheckMainCharacterDataAvailable (gap 380 -> hook)
        InstallValueHook(g_CheckAvailProbe, 0x23AD46C, reinterpret_cast<void*>(HookCharAvailable));
        // dump_il2cpp.cs:99346 ValidateUserDataCmd.ValidateCostumeData (gap 1252 -> hook)
        InstallValueHook(g_ValidateCostumeProbe, 0x2383E74, reinterpret_cast<void*>(HookValidateCostume));
        // dump_il2cpp.cs:277876 FeatureUnlockedData.HasUnlocked (gap 88 -> hook)
        InstallValueHook(g_HasUnlockedProbe, 0x29CD94C, reinterpret_cast<void*>(HookHasUnlocked));
        // dump_il2cpp.cs:277939 FeatureUtils.IsUnlockFeature (gap 276 -> hook)
        InstallValueHook(g_UnlockFeatProbe, 0x29CE084, reinterpret_cast<void*>(HookIsUnlockFeature));
        // dump_il2cpp.cs:120034 SphereSocketTypeInfo.get_Type (gap 92 -> hook)
        InstallValueHook(g_SocketTypeProbe, 0x246E0A4, reinterpret_cast<void*>(HookSocketType));
        // dump_il2cpp.cs:218268 SphereCollectData.get_Rarity (gap 24 -> hook)
        InstallValueHook(g_SphereRarityProbe, 0x2813394, reinterpret_cast<void*>(HookSphereRarity));
        // dump_il2cpp.cs:15883 WorldRankUtils.GetAscendRarityCap Difficulty (gap 32 -> hook)
        InstallValueHook(g_AscendCapDProbe, 0x1E9689C, reinterpret_cast<void*>(HookAscendCapDifficulty));
        // dump_il2cpp.cs:15886 WorldRankUtils.GetAscendRarityCap MainCharacterData (gap 44 -> hook)
        InstallValueHook(g_AscendCapMProbe, 0x1E968BC, reinterpret_cast<void*>(HookAscendCapMainChar));
        // dump_il2cpp.cs:15889 WorldRankUtils.GetEvolveRarityCap Difficulty (gap 32 -> hook)
        InstallValueHook(g_EvolveCapDProbe, 0x1E968E8, reinterpret_cast<void*>(HookEvolveCapDifficulty));
        // dump_il2cpp.cs:15892 WorldRankUtils.GetEvolveRarityCap MainCharacterData (gap 44 -> hook)
        InstallValueHook(g_EvolveCapMProbe, 0x1E96908, reinterpret_cast<void*>(HookEvolveCapMainChar));
        // dump_il2cpp.cs:247697 UpgradeItemLogic.GetUpgradeCost (gap 172 -> hook)
        InstallValueHook(g_UpCostProbe, 0x28E7B44, reinterpret_cast<void*>(HookGetUpgradeCost));
        // dump_il2cpp.cs:112717 EquipmentLevelUpPrice.GetPrice (gap 84 -> hook)
        InstallValueHook(g_GetPriceProbe, 0x242E734, reinterpret_cast<void*>(HookGetPrice));
        // dump_il2cpp.cs:102087 ResourceDataExtension.ConsumeValue (gap 648 -> hook)
        InstallValueHook(g_ConsumeProbe, 0x23A4F00, reinterpret_cast<void*>(HookConsumeValue));
        // dump_il2cpp.cs:272045 GachaEventDrawLogic.GetGachaEventData (gap 184 -> hook)
        InstallValueHook(g_GachaDataProbe, 0x29A4998, reinterpret_cast<void*>(HookGetGachaData));
        // dump_il2cpp.cs:272036 GachaEventDrawLogic.RandomPick (gap 816 -> hook)
        InstallValueHook(g_RandomPickProbe, 0x29A4C90, reinterpret_cast<void*>(HookRandomPick));
        // dump_il2cpp.cs:324204 InstantLevelUpEquipmentView.LevelUpCount (gap 272 -> hook)
        InstallValueHook(g_LevelUpCountProbe, 0x1F244C0, reinterpret_cast<void*>(HookLevelUpCount));
        // dump_il2cpp.cs:15865 WorldRankUtils.GetEquipmentLevelCap Difficulty (gap 56 -> hook)
        InstallValueHook(g_CapDProbe, 0x1E967AC, reinterpret_cast<void*>(HookLevelCapDifficulty));
        // dump_il2cpp.cs:15868 WorldRankUtils.GetEquipmentLevelCap MainCharacterData (gap 24 -> hook)
        InstallValueHook(g_CapMProbe, 0x1E967E4, reinterpret_cast<void*>(HookLevelCapMainChar));
        // dump_il2cpp.cs:373192 AncientWeaponUtils.GetSubStatScale (gap 192 -> hook)
        InstallValueHook(g_SubStatProbe, 0x206FB74, reinterpret_cast<void*>(HookSubStatScale));
        // dump_il2cpp.cs:33542 OnBannedByBlacklistCmd.Execute (gap 1112 -> hook)
        InstallValueHook(g_BannedProbe, 0x2164E14, reinterpret_cast<void*>(HookBannedExecute));
        // dump_il2cpp.cs:86418 DungeonFactory spawn handler (gap 196 -> hook)
        InstallValueHook(g_SpawnProbe, 0x2313960, reinterpret_cast<void*>(HookSpawnHandler));
        // A toggle is available only when its capture chain installed; the
        // retry rounds below re-chain through FinalizeAvailability.
        FinalizeAvailability();
        // Auto-login may already be valid before the first hook pass - start
        // the permanent anti-cheat bypass as soon as mappings are ready.
        ApplyAntiCheatBypassLocked();
        g_PatchesReady = true;
    }
    pthread_mutex_unlock(&g_ContextMutex);

    // Retry deferred installs. Game boot competes for memory/maps, so the
    // first pass can fail transiently (mmap veneer, mprotect, unreadable
    // /proc/self/maps) and CustomHook's near-veneer choice varies per launch.
    // Each round re-rolls those decisions; a success un-greys its whole group
    // through FinalizeAvailability.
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
        ApplyAntiCheatBypassLocked();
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
