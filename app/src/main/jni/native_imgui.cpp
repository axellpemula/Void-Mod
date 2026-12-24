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
// Stumble Guys feature states. dump.cs is the Stumble Guys dump (Image 0
// Stumble.Runtime, Image 1 quantum.code); techniques follow the dump.cs RVA
// gap rule - hooks only, no constant-return patches. Instance field offsets
// are cited per field and never mixed with RVAs. FP is an 8-byte fixed-point
// (dump.cs:1006008 SIZE = 8, RAW_ONE 65536); QBoolean is a 4-byte int
// (dump.cs:807838 SIZE = 4).
// ---------------------------------------------------------------------------

// Player page: local FallGirl + PhysicsBody3D field sync from the tick.
ValueHook<float> g_MoveSpeed(1.0f);  // dump.cs:294305 FallGirl.MaxSpeed 0x118
ValueHook<bool> g_NoStun(false);     // dump.cs:294334 FallGirl.Stunned 0x94
ValueHook<bool> g_Godmode(false);    // dump.cs:294286 FallGirl.Invincible 0x5C
ValueHook<float> g_JumpHeight(1.0f); // dump.cs:294298 FallGirl.JumpImpulse 0x100
ValueHook<bool> g_InfinityJump(false); // dump.cs:294267 FallGirl.CoyoteFrame 0x8
ValueHook<bool> g_LowGravity(false); // dump.cs:806537 PhysicsBody3D gravity 0x10
ValueHook<float> g_Fly(2.0f);        // dump.cs:806548 PhysicsBody3D.Velocity 0x88
ValueHook<float> g_DashBoost(1.0f);  // dump.cs:294271 FallGirl.DashPower 0xD8
ValueHook<bool> g_SlowFall(false);   // dump.cs:806548 PhysicsBody3D.Velocity 0x88

// Capture-only hooks (never enabled): raw install results chain feature
// availability in FinalizeAvailability.
ValueHook<bool> g_StateProbe(false);     // dump.cs:41670 GameManager.OnGameplayStateChanged
ValueHook<bool> g_MovementProbe(false);  // dump.cs:333352 MovementSystem.Update
ValueHook<bool> g_SetStateProbe(false);  // dump.cs:294499 FallGirlPlayerData.SetGameState
ValueHook<bool> g_IsPlayingProbe(false); // dump.cs:294502 FallGirlPlayerData.IsPlaying
ValueHook<bool> g_AiMoveProbe(false);    // dump.cs:333403 MovementSystem.ShouldUseAiMovement

// Round action queue: button presses only set flags; RunQueuedActions()
// drains them on the game thread (state/movement/data hooks).
std::atomic<int> g_EliminatePending{0};
std::atomic<int> g_QualifyPending{0};
std::atomic<int> g_EliminateFired{-1}; // -1 idle, >=0 opponents, -2 failed
std::atomic<int> g_QualifyFired{0};    // 0 idle, 1 applied, -2 failed

// Runtime captures (game thread writes; render thread reads atomics only).
std::atomic<void*> g_GameTargetManager{nullptr};
std::atomic<bool> g_LocalCaptured{false};
std::atomic<uint64_t> g_LocalEntity{0};  // EntityRef raw 8 (dump.cs:802701 SIZE 8)
std::atomic<uint32_t> g_LocalPlayer{0};  // PlayerRef raw 4 (dump.cs:808090 SIZE 4)
std::atomic<void*> g_LocalData{nullptr}; // local FallGirlPlayerData snapshot
std::atomic<void*> g_Frame{nullptr};     // last seen Quantum Frame*
std::atomic<unsigned char> g_GameplayState{0}; // GameplayState (dump.cs:276928)
std::atomic<int> g_SnapCount{0};
// Match-page diagnostics (screen is the only channel without logcat).
std::atomic<int> g_SyncGateHits{0};      // movement ticks where gate matched
std::atomic<int> g_SyncGateMisses{0};    // captured but entity mismatch
std::atomic<uint64_t> g_LastFilterEntity{0}; // last filter.e raw seen

// Per-player FallGirlPlayerData snapshots (atomic slots): enough for a full
// lobby, round-robined when full.
struct PlayerSnap {
    std::atomic<void*> data{nullptr};
    std::atomic<uint32_t> player{0};
};
constexpr int kPlayerSnapCap = 32;
PlayerSnap g_PlayerSnaps[kPlayerSnapCap];
std::atomic<int> g_SnapCursor{0};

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

// Game-specific detours moved to the Stumble Guys game layer below,
// after IsExecutableTarget and the install helpers.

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

// --- Stumble Guys game layer ------------------------------------------------
// Captures, detours and one-shot actions. All game code runs on the Unity
// game thread; the ImGui render thread only flips atomics (queue pattern).
void RunQueuedActions(); // defined at the end of this section
void TryCaptureLocal();  // defined in the capture section

// --- Mobility sync: FallGirl + PhysicsBody3D field writes from the tick ----
// FallGirl component offsets (class dump.cs:294252): MaxSpeed FP8 0x118
// (dump.cs:294305), SpeedMultiplier FP8 0x140 (dump.cs:294323),
// MaxSpeedMultiplier FP8 0x120 (dump.cs:294306), Acceleration FP8 0xC0
// (dump.cs:294258), JumpImpulse FP8 0x100 (dump.cs:294298), JumpTimer FP8
// 0x108 (dump.cs:294299), CoyoteFrame int 0x8 (dump.cs:294267), DashPower
// FP8 0xD8 (dump.cs:294271), AllowDash QBoolean4 0x48 (dump.cs:294259),
// CanDash 0x4C (dump.cs:294262), Invincible 0x5C (dump.cs:294286),
// StunEffectActive 0x90 / Stunned 0x94 (dump.cs:294328 / dump.cs:294334),
// StunEffectTimer 0x158 / StunTimer 0x160 (dump.cs:294330 / dump.cs:294333).
// MovementFilter (dump.cs:333316): PhysicsBody3D* b at 0x10 (dump.cs:333321),
// FallGirl* fg at 0x20 (dump.cs:333323).
// PhysicsBody3D (SIZE 184, dump.cs:806524): _gravityScaleRawInt int 0x10
// (dump.cs:806537), Velocity FPVector3 0x88 (dump.cs:806548; Y at +8,
// FPVector3 Y 0x8 dump.cs:1005828).
constexpr std::uintptr_t kFallGirlMaxSpeedOffset = 0x118;
constexpr std::uintptr_t kFallGirlSpeedMultiplierOffset = 0x140;
constexpr std::uintptr_t kFallGirlMaxSpeedMultiplierOffset = 0x120;
constexpr std::uintptr_t kFallGirlAccelerationOffset = 0xC0;
constexpr std::uintptr_t kFallGirlJumpImpulseOffset = 0x100;
constexpr std::uintptr_t kFallGirlJumpTimerOffset = 0x108;
constexpr std::uintptr_t kFallGirlCoyoteFrameOffset = 0x8;
constexpr std::uintptr_t kFallGirlDashPowerOffset = 0xD8;
constexpr std::uintptr_t kFallGirlAllowDashOffset = 0x48;
constexpr std::uintptr_t kFallGirlCanDashOffset = 0x4C;
constexpr std::uintptr_t kFallGirlInvincibleOffset = 0x5C;
constexpr std::uintptr_t kFallGirlStunEffectActiveOffset = 0x90;
constexpr std::uintptr_t kFallGirlStunnedOffset = 0x94;
constexpr std::uintptr_t kFallGirlStunEffectTimerOffset = 0x158;
constexpr std::uintptr_t kFallGirlStunTimerOffset = 0x160;
constexpr std::uintptr_t kFilterBodyOffset = 0x10;       // PhysicsBody3D*
constexpr std::uintptr_t kFilterFallGirlOffset = 0x20;
constexpr std::uintptr_t kBodyGravityScaleOffset = 0x10; // int raw
constexpr std::uintptr_t kBodyVelocityYOffset = 0x90;    // Velocity.Y FP8
constexpr long long kRawOne = 65536;                     // FP RAW_ONE
constexpr long long kSlowFallCapRaw = 65536;             // 1.0 unit/tick

// Pristine values are saved on first sight per FallGirl instance and only
// restored for fields this mod actually rewrote (dirty flags) - a value the
// game itself changed while the toggle was off is never clobbered.
struct FallGirlSyncState {
    void* fg = nullptr;
    long long maxSpeedRaw = 0;
    long long speedMultiplierRaw = 0;
    long long maxSpeedMultiplierRaw = 0;
    long long accelerationRaw = 0;
    long long jumpImpulseRaw = 0;
    long long jumpTimerRaw = 0;
    int coyoteFrame = 0;
    long long dashPowerRaw = 0;
    int allowDash = 0;
    int canDash = 0;
    int invincible = 0;
    int stunEffectActive = 0;
    int stunned = 0;
    long long stunEffectTimerRaw = 0;
    long long stunTimerRaw = 0;
    bool saved = false;
    bool speedDirty = false;   // MaxSpeed + SpeedMultiplier + Accel family
    bool jumpHeightDirty = false;
    bool infinityDirty = false;
    bool dashDirty = false;
    bool stunDirty = false;
    bool godDirty = false;
};
FallGirlSyncState g_FallGirlSync; // game thread only

// PhysicsBody3D pristine state (gravity scale is config-like: save once and
// restore on disable; Velocity writes are live sim state and are not
// restored - the sim rewrites them every step once a toggle stops).
struct BodySyncState {
    void* body = nullptr;
    int gravityScaleRaw = 0;
    bool saved = false;
    bool gravityDirty = false;
};
BodySyncState g_BodySync; // game thread only

static long long ReadI64(const unsigned char* base, std::uintptr_t off) {
    long long v = 0;
    std::memcpy(&v, base + off, sizeof(v));
    return v;
}
static void WriteI64(unsigned char* base, std::uintptr_t off, long long v) {
    std::memcpy(base + off, &v, sizeof(v));
}
static int ReadI32(const unsigned char* base, std::uintptr_t off) {
    int v = 0;
    std::memcpy(&v, base + off, sizeof(v));
    return v;
}
static void WriteI32(unsigned char* base, std::uintptr_t off, int v) {
    std::memcpy(base + off, &v, sizeof(v));
}

void SyncFallGirlFields(void* fg) {
    if (!fg) return;
    unsigned char* p = static_cast<unsigned char*>(fg);
    if (g_FallGirlSync.fg != fg) {
        g_FallGirlSync = FallGirlSyncState{};
        g_FallGirlSync.fg = fg;
    }
    if (!g_FallGirlSync.saved) {
        g_FallGirlSync.maxSpeedRaw = ReadI64(p, kFallGirlMaxSpeedOffset);
        g_FallGirlSync.invincible = ReadI32(p, kFallGirlInvincibleOffset);
        g_FallGirlSync.stunEffectActive = ReadI32(p, kFallGirlStunEffectActiveOffset);
        g_FallGirlSync.stunned = ReadI32(p, kFallGirlStunnedOffset);
        g_FallGirlSync.stunEffectTimerRaw = ReadI64(p, kFallGirlStunEffectTimerOffset);
        g_FallGirlSync.stunTimerRaw = ReadI64(p, kFallGirlStunTimerOffset);
        g_FallGirlSync.speedMultiplierRaw =
            ReadI64(p, kFallGirlSpeedMultiplierOffset);
        g_FallGirlSync.maxSpeedMultiplierRaw =
            ReadI64(p, kFallGirlMaxSpeedMultiplierOffset);
        g_FallGirlSync.accelerationRaw = ReadI64(p, kFallGirlAccelerationOffset);
        g_FallGirlSync.jumpImpulseRaw = ReadI64(p, kFallGirlJumpImpulseOffset);
        g_FallGirlSync.jumpTimerRaw = ReadI64(p, kFallGirlJumpTimerOffset);
        g_FallGirlSync.coyoteFrame = ReadI32(p, kFallGirlCoyoteFrameOffset);
        g_FallGirlSync.dashPowerRaw = ReadI64(p, kFallGirlDashPowerOffset);
        g_FallGirlSync.allowDash = ReadI32(p, kFallGirlAllowDashOffset);
        g_FallGirlSync.canDash = ReadI32(p, kFallGirlCanDashOffset);
        g_FallGirlSync.saved = true;
    }
    // Move Speed: one slider scales the whole speed family (cap, runtime
    // multiplier, cap multiplier, acceleration) - no second speed feature.
    if (g_MoveSpeed.enabled.load(std::memory_order_relaxed)) {
        const double mult = g_MoveSpeed.value.load(std::memory_order_relaxed);
        const struct { std::uintptr_t off; long long pristine; } speedFields[] = {
            {kFallGirlMaxSpeedOffset, g_FallGirlSync.maxSpeedRaw},
            {kFallGirlSpeedMultiplierOffset, g_FallGirlSync.speedMultiplierRaw},
            {kFallGirlMaxSpeedMultiplierOffset,
             g_FallGirlSync.maxSpeedMultiplierRaw},
            {kFallGirlAccelerationOffset, g_FallGirlSync.accelerationRaw},
        };
        for (const auto& f : speedFields) {
            const long long target = (long long)((double)f.pristine * mult);
            if (ReadI64(p, f.off) != target) WriteI64(p, f.off, target);
        }
        g_FallGirlSync.speedDirty = true;
    } else if (g_FallGirlSync.speedDirty) {
        WriteI64(p, kFallGirlMaxSpeedOffset, g_FallGirlSync.maxSpeedRaw);
        WriteI64(p, kFallGirlSpeedMultiplierOffset,
                 g_FallGirlSync.speedMultiplierRaw);
        WriteI64(p, kFallGirlMaxSpeedMultiplierOffset,
                 g_FallGirlSync.maxSpeedMultiplierRaw);
        WriteI64(p, kFallGirlAccelerationOffset, g_FallGirlSync.accelerationRaw);
        g_FallGirlSync.speedDirty = false;
    }
    // Jump Height: scale the jump impulse (pristine x slider).
    if (g_JumpHeight.enabled.load(std::memory_order_relaxed)) {
        const double mult = g_JumpHeight.value.load(std::memory_order_relaxed);
        const long long target =
            (long long)((double)g_FallGirlSync.jumpImpulseRaw * mult);
        if (ReadI64(p, kFallGirlJumpImpulseOffset) != target)
            WriteI64(p, kFallGirlJumpImpulseOffset, target);
        g_FallGirlSync.jumpHeightDirty = true;
    } else if (g_FallGirlSync.jumpHeightDirty) {
        WriteI64(p, kFallGirlJumpImpulseOffset, g_FallGirlSync.jumpImpulseRaw);
        g_FallGirlSync.jumpHeightDirty = false;
    }
    // Infinity Jump (safe coyote variant, no extra hook): hold the coyote
    // window and the jump cooldown at zero so a press is allowed mid-air;
    // restore pristine once on disable.
    if (g_InfinityJump.enabled.load(std::memory_order_relaxed)) {
        if (ReadI32(p, kFallGirlCoyoteFrameOffset) != 0)
            WriteI32(p, kFallGirlCoyoteFrameOffset, 0);
        if (ReadI64(p, kFallGirlJumpTimerOffset) != 0)
            WriteI64(p, kFallGirlJumpTimerOffset, 0);
        g_FallGirlSync.infinityDirty = true;
    } else if (g_FallGirlSync.infinityDirty) {
        WriteI32(p, kFallGirlCoyoteFrameOffset, g_FallGirlSync.coyoteFrame);
        WriteI64(p, kFallGirlJumpTimerOffset, g_FallGirlSync.jumpTimerRaw);
        g_FallGirlSync.infinityDirty = false;
    }
    // Dash Boost: scale DashPower and hold dash availability while enabled.
    if (g_DashBoost.enabled.load(std::memory_order_relaxed)) {
        const double mult = g_DashBoost.value.load(std::memory_order_relaxed);
        const long long target =
            (long long)((double)g_FallGirlSync.dashPowerRaw * mult);
        if (ReadI64(p, kFallGirlDashPowerOffset) != target)
            WriteI64(p, kFallGirlDashPowerOffset, target);
        if (ReadI32(p, kFallGirlAllowDashOffset) != 1)
            WriteI32(p, kFallGirlAllowDashOffset, 1);
        if (ReadI32(p, kFallGirlCanDashOffset) != 1)
            WriteI32(p, kFallGirlCanDashOffset, 1);
        g_FallGirlSync.dashDirty = true;
    } else if (g_FallGirlSync.dashDirty) {
        WriteI64(p, kFallGirlDashPowerOffset, g_FallGirlSync.dashPowerRaw);
        WriteI32(p, kFallGirlAllowDashOffset, g_FallGirlSync.allowDash);
        WriteI32(p, kFallGirlCanDashOffset, g_FallGirlSync.canDash);
        g_FallGirlSync.dashDirty = false;
    }
    // No Stun: keep stun state clear while enabled; restore pristine once on
    // disable - the game manages stun again from there.
    if (g_NoStun.enabled.load(std::memory_order_relaxed)) {
        if (ReadI32(p, kFallGirlStunnedOffset) != 0)
            WriteI32(p, kFallGirlStunnedOffset, 0);
        if (ReadI32(p, kFallGirlStunEffectActiveOffset) != 0)
            WriteI32(p, kFallGirlStunEffectActiveOffset, 0);
        if (ReadI64(p, kFallGirlStunTimerOffset) != 0)
            WriteI64(p, kFallGirlStunTimerOffset, 0);
        if (ReadI64(p, kFallGirlStunEffectTimerOffset) != 0)
            WriteI64(p, kFallGirlStunEffectTimerOffset, 0);
        g_FallGirlSync.stunDirty = true;
    } else if (g_FallGirlSync.stunDirty) {
        WriteI32(p, kFallGirlStunnedOffset, g_FallGirlSync.stunned);
        WriteI32(p, kFallGirlStunEffectActiveOffset,
                 g_FallGirlSync.stunEffectActive);
        WriteI64(p, kFallGirlStunTimerOffset, g_FallGirlSync.stunTimerRaw);
        WriteI64(p, kFallGirlStunEffectTimerOffset,
                 g_FallGirlSync.stunEffectTimerRaw);
        g_FallGirlSync.stunDirty = false;
    }
    // Godmode: Invincible = 1 (QBoolean 4-byte int) while enabled.
    if (g_Godmode.enabled.load(std::memory_order_relaxed)) {
        if (ReadI32(p, kFallGirlInvincibleOffset) != 1)
            WriteI32(p, kFallGirlInvincibleOffset, 1);
        g_FallGirlSync.godDirty = true;
    } else if (g_FallGirlSync.godDirty) {
        WriteI32(p, kFallGirlInvincibleOffset, g_FallGirlSync.invincible);
        g_FallGirlSync.godDirty = false;
    }
}

// PhysicsBody3D writes: fly drives Velocity.Y up (no restore - sim state),
// low gravity zeroes the gravity scale (config-like: restored once), slow
// fall clamps downward speed to a terminal cap.
void SyncBodyFields(void* body) {
    if (!body) return;
    unsigned char* p = static_cast<unsigned char*>(body);
    if (g_BodySync.body != body) {
        g_BodySync = BodySyncState{};
        g_BodySync.body = body;
    }
    if (!g_BodySync.saved) {
        g_BodySync.gravityScaleRaw = ReadI32(p, kBodyGravityScaleOffset);
        g_BodySync.saved = true;
    }
    const bool flyOn = g_Fly.enabled.load(std::memory_order_relaxed);
    const bool lowGOn = g_LowGravity.enabled.load(std::memory_order_relaxed);
    const bool slowOn = g_SlowFall.enabled.load(std::memory_order_relaxed);
    if (flyOn || lowGOn) {
        if (ReadI32(p, kBodyGravityScaleOffset) != 0)
            WriteI32(p, kBodyGravityScaleOffset, 0);
        g_BodySync.gravityDirty = true;
    } else if (g_BodySync.gravityDirty) {
        WriteI32(p, kBodyGravityScaleOffset, g_BodySync.gravityScaleRaw);
        g_BodySync.gravityDirty = false;
    }
    if (flyOn) {
        const double up = g_Fly.value.load(std::memory_order_relaxed);
        WriteI64(p, kBodyVelocityYOffset, (long long)(up * (double)kRawOne));
    } else if (slowOn) {
        const long long vy = ReadI64(p, kBodyVelocityYOffset);
        if (vy < -kSlowFallCapRaw)
            WriteI64(p, kBodyVelocityYOffset, -kSlowFallCapRaw);
    }
}

// MovementFilter gate: only the local player's body is touched. EntityRef is
// 8 raw bytes at filter+0x0 (dump.cs:802698); PhysicsBody3D* at filter+0x10
// (dump.cs:333321); FallGirl* at filter+0x20 (dump.cs:333323).
void SyncLocalFallGirl(void* filter) {
    if (!filter) return;
    if (!g_LocalCaptured.load(std::memory_order_acquire)) {
        TryCaptureLocal();
        if (!g_LocalCaptured.load(std::memory_order_acquire)) return;
    }
    uint64_t entity = 0;
    std::memcpy(&entity, filter, sizeof(uint64_t));
    g_LastFilterEntity.store(entity, std::memory_order_relaxed);
    if (entity != g_LocalEntity.load(std::memory_order_acquire)) {
        g_SyncGateMisses.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_SyncGateHits.fetch_add(1, std::memory_order_relaxed);
    void* fg = nullptr;
    std::memcpy(&fg, static_cast<unsigned char*>(filter) + kFilterFallGirlOffset,
                sizeof(void*));
    void* body = nullptr;
    std::memcpy(&body, static_cast<unsigned char*>(filter) + kFilterBodyOffset,
                sizeof(void*));
    if (fg) SyncFallGirlFields(fg);
    SyncBodyFields(body);
}

// --- Runtime captures -------------------------------------------------------
// GameManager._gameTargetManager (dump.cs:41643, instance offset 0x68) ->
// GameTargetManager._localUsers (dump.cs:41810, offset 0x20, List<>).
// List<T> layout: _items @0x10, _size @0x18; reference array data @+0x20.
// LocalUserGameplay (dump.cs:203577, class): EntityRef @0x20, PlayerRef @0x30.
// Refresh on every call: EntityRef/PlayerRef are assigned only when the round
// entity spawns, so a latch taken in the lobby would be empty (raw 0) and the
// movement gate would miss forever. Empty EntityRef (raw 0, dump.cs:802714
// EntityRef.None) is never latched; previous valid values are kept.
void TryCaptureLocal() {
    void* gtm = g_GameTargetManager.load(std::memory_order_acquire);
    if (!gtm) return;
    void* list = nullptr;
    std::memcpy(&list, static_cast<unsigned char*>(gtm) + 0x20, sizeof(void*));
    if (!list) return;
    int size = 0;
    std::memcpy(&size, static_cast<unsigned char*>(list) + 0x18, sizeof(int));
    if (size <= 0) return;
    void* items = nullptr;
    std::memcpy(&items, static_cast<unsigned char*>(list) + 0x10, sizeof(void*));
    if (!items) return;
    void* lug = nullptr;
    std::memcpy(&lug, static_cast<unsigned char*>(items) + 0x20, sizeof(void*));
    if (!lug) return;
    uint64_t entity = 0;
    uint32_t player = 0;
    std::memcpy(&entity, static_cast<unsigned char*>(lug) + 0x20, sizeof(uint64_t));
    std::memcpy(&player, static_cast<unsigned char*>(lug) + 0x30, sizeof(uint32_t));
    if (entity == 0) return; // not spawned yet - retry next event/tick
    const bool first = !g_LocalCaptured.load(std::memory_order_acquire);
    const bool changed =
        entity != g_LocalEntity.load(std::memory_order_acquire) ||
        player != g_LocalPlayer.load(std::memory_order_acquire);
    g_LocalEntity.store(entity, std::memory_order_release);
    g_LocalPlayer.store(player, std::memory_order_release);
    g_LocalCaptured.store(true, std::memory_order_release);
    // Link the matching player-data snapshot if it arrived first.
    if (first || changed) {
        for (int i = 0; i < kPlayerSnapCap; ++i) {
            if (g_PlayerSnaps[i].data.load(std::memory_order_acquire) &&
                g_PlayerSnaps[i].player.load(std::memory_order_acquire) == player) {
                g_LocalData.store(g_PlayerSnaps[i].data.load(std::memory_order_acquire),
                                  std::memory_order_release);
                break;
            }
        }
    }
}

// Upsert a FallGirlPlayerData snapshot (Player @0x20, GameState @0x1C -
// dump.cs:294477 / dump.cs:294469). Local data is linked as soon as the
// player is known.
void CapturePlayerData(void* data) {
    if (!data) return;
    uint32_t player = 0;
    std::memcpy(&player, static_cast<unsigned char*>(data) + 0x20, sizeof(uint32_t));
    for (int i = 0; i < kPlayerSnapCap; ++i) {
        if (g_PlayerSnaps[i].data.load(std::memory_order_acquire) == data) {
            g_PlayerSnaps[i].player.store(player, std::memory_order_release);
            return;
        }
    }
    const int at = g_SnapCursor.fetch_add(1, std::memory_order_acq_rel) % kPlayerSnapCap;
    g_PlayerSnaps[at].data.store(data, std::memory_order_release);
    g_PlayerSnaps[at].player.store(player, std::memory_order_release);
    int count = 0;
    for (int i = 0; i < kPlayerSnapCap; ++i)
        if (g_PlayerSnaps[i].data.load(std::memory_order_acquire)) ++count;
    g_SnapCount.store(count, std::memory_order_release);
    if (g_LocalCaptured.load(std::memory_order_acquire) &&
        player == g_LocalPlayer.load(std::memory_order_acquire))
        g_LocalData.store(data, std::memory_order_release);
}

// Level intro (GameplayState = 3, dump.cs:276928): drop last round's
// captures and pristine values so nothing stale is reused.
void ResetRoundCaptures() {
    for (int i = 0; i < kPlayerSnapCap; ++i) {
        g_PlayerSnaps[i].data.store(nullptr, std::memory_order_release);
        g_PlayerSnaps[i].player.store(0, std::memory_order_release);
    }
    g_SnapCursor.store(0, std::memory_order_release);
    g_SnapCount.store(0, std::memory_order_release);
    // EntityRef changes every round - drop the local latch so the next
    // state event re-reads fresh LUG data (empty is never kept).
    g_LocalCaptured.store(false, std::memory_order_release);
    g_LocalEntity.store(0, std::memory_order_release);
    g_LocalPlayer.store(0, std::memory_order_release);
    g_LocalData.store(nullptr, std::memory_order_release);
    g_Frame.store(nullptr, std::memory_order_release);
    g_EliminateFired.store(-1, std::memory_order_release);
    g_QualifyFired.store(0, std::memory_order_release);
    g_FallGirlSync = FallGirlSyncState{}; // re-save pristine next round
    g_BodySync = BodySyncState{};
}

// --- Detours ----------------------------------------------------------------
// dump.cs:41670 GameManager.OnGameplayStateChanged (gap 156 -> hook).
// Captures GameManager._gameTargetManager (dump.cs:41643, offset 0x68),
// reads the new GameplayState from the event (dump.cs:306742, offset 0x40)
// and drains the action queue on the game thread.
void HookGameplayState(void* instance, void* eventObj, const void* method) {
    using Original = void (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_StateProbe.original.load(std::memory_order_acquire));
    if (original) original(instance, eventObj, method);
    if (instance) {
        void* gtm = nullptr;
        std::memcpy(&gtm, static_cast<unsigned char*>(instance) + 0x68, sizeof(void*));
        if (gtm) g_GameTargetManager.store(gtm, std::memory_order_release);
    }
    if (eventObj) {
        unsigned char state = 0;
        std::memcpy(&state, static_cast<unsigned char*>(eventObj) + 0x40,
                    sizeof(unsigned char));
        g_GameplayState.store(state, std::memory_order_release);
        if (state == 3) ResetRoundCaptures(); // Level Intro -> fresh round
    }
    TryCaptureLocal(); // refresh AFTER reset so a new round latches fresh data
    RunQueuedActions();
}

// dump.cs:333352 MovementSystem.Update (gap 752 -> hook). Syncs the local
// FallGirl fields before and after the simulation step and drains the queue.
void HookMovementUpdate(void* frame, void* filter, const void* method) {
    using Original = void (*)(void*, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_MovementProbe.original.load(std::memory_order_acquire));
    if (frame) g_Frame.store(frame, std::memory_order_release);
    SyncLocalFallGirl(filter);
    if (original) original(frame, filter, method);
    SyncLocalFallGirl(filter); // re-assert after the sim wrote its fields
    RunQueuedActions();
}

// dump.cs:294499 FallGirlPlayerData.SetGameState (gap 80 -> hook).
void HookSetGameState(void* instance, int gameState, void* frame,
                      const void* method) {
    using Original = void (*)(void*, int, void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_SetStateProbe.original.load(std::memory_order_acquire));
    if (frame) g_Frame.store(frame, std::memory_order_release);
    if (original) original(instance, gameState, frame, method);
    CapturePlayerData(instance);
    RunQueuedActions();
}

// dump.cs:294502 FallGirlPlayerData.IsPlaying (gap 16 -> hook): cheap
// per-player capture while systems poll player states.
bool HookIsPlaying(void* instance, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_IsPlayingProbe.original.load(std::memory_order_acquire));
    const bool playing = original ? original(instance, method) : false;
    CapturePlayerData(instance);
    return playing;
}

// dump.cs:333403 MovementSystem.ShouldUseAiMovement (gap 24 -> hook): second
// capture path for player-data snapshots during movement ticks.
bool HookShouldUseAiMovement(void* data, const void* method) {
    using Original = bool (*)(void*, const void*);
    auto original = reinterpret_cast<Original>(
        g_AiMoveProbe.original.load(std::memory_order_acquire));
    const bool ai = original ? original(data, method) : false;
    CapturePlayerData(data);
    return ai;
}

// --- One-shot round actions -------------------------------------------------
// Eliminate every captured opponent through the game's own
// GameTargetManager.EliminatePlayer (dump.cs:41910). PlayerRef is a 4-byte
// struct passed by value (dump.cs:808090 SIZE = 4).
int EliminateOpponentsImpl() {
    void* gtm = g_GameTargetManager.load(std::memory_order_acquire);
    if (!gtm) return -1;
    if (!g_LocalCaptured.load(std::memory_order_acquire)) return -1;
    const uintptr_t target = getAbsoluteAddress("libil2cpp.so", 0x3133B34);
    if (!IsExecutableTarget(target, 16)) return -1;
    using Fn = void (*)(void*, int);
    const auto eliminate = reinterpret_cast<Fn>(target);
    const uint32_t local = g_LocalPlayer.load(std::memory_order_acquire);
    int eliminated = 0;
    for (int i = 0; i < kPlayerSnapCap; ++i) {
        void* data = g_PlayerSnaps[i].data.load(std::memory_order_acquire);
        if (!data) continue;
        const uint32_t player = g_PlayerSnaps[i].player.load(std::memory_order_acquire);
        if (player == local) continue;
        eliminate(gtm, static_cast<int>(player));
        ++eliminated;
    }
    return eliminated;
}

// Instant Qualify: set the local player's state to Winner through
// FallGirlPlayerData.SetGameState (dump.cs:294499; PlayerGameState.Winner = 1
// at dump.cs:277576). Best effort - the server may reconcile the result.
bool InstantQualifyImpl() {
    void* data = g_LocalData.load(std::memory_order_acquire);
    void* frame = g_Frame.load(std::memory_order_acquire);
    if (!data || !frame) return false;
    const uintptr_t target = getAbsoluteAddress("libil2cpp.so", 0x4B6CAC8);
    if (!IsExecutableTarget(target, 16)) return false;
    using Fn = void (*)(void*, int, void*);
    reinterpret_cast<Fn>(target)(data, 1 /*PlayerGameState.Winner*/, frame);
    return true;
}

// Button handlers: queue only - game code runs in RunQueuedActions().
void DoEliminateOpponents() {
    g_EliminatePending.store(1, std::memory_order_release);
}
void DoInstantQualify() {
    g_QualifyPending.store(1, std::memory_order_release);
}

// GAME THREAD ONLY (drained from the state/movement/data hooks). Re-checks
// the license: a queued press must not survive a license change. The guard
// makes InstantQualifyImpl's call into the hooked SetGameState re-entering
// this drain a no-op instead of a loop.
void RunQueuedActions() {
    static thread_local bool draining = false;
    if (draining) return;
    draining = true;
    struct DrainGuard {
        bool& flag;
        explicit DrainGuard(bool& f) : flag(f) {}
        ~DrainGuard() { flag = false; }
    } guard{draining};
    const int eliminate = g_EliminatePending.exchange(0, std::memory_order_acq_rel);
    const int qualify = g_QualifyPending.exchange(0, std::memory_order_acq_rel);
    if (!eliminate && !qualify) return;
    if (!g_LicenseValid) return; // silently drop everything
    if (qualify) {
        if (InstantQualifyImpl())
            g_QualifyFired.store(1, std::memory_order_release);
        else
            g_QualifyFired.store(-2, std::memory_order_release);
    }
    if (eliminate) {
        const int n = EliminateOpponentsImpl();
        g_EliminateFired.store(n >= 0 ? n : -2, std::memory_order_release);
    }
}

// Recomputes every chained toggle from the raw install results. Idempotent:
// called after the first pass and again after every retry round so a hook
// that only succeeded on a later attempt un-greys its whole group.
void FinalizeAvailability() {
    // Field-sync toggles need the movement tick plus the state capture chain
    // (the local player gate lives there). Raw `installed` results only -
    // retries below re-chain this after a transient boot failure.
    const bool stateChain = g_StateProbe.installed;
    g_MoveSpeed.available = stateChain && g_MovementProbe.installed;
    g_NoStun.available = g_MoveSpeed.available;
    g_Godmode.available = g_MoveSpeed.available;
    g_JumpHeight.available = g_MoveSpeed.available;
    g_InfinityJump.available = g_MoveSpeed.available;
    g_LowGravity.available = g_MoveSpeed.available;
    g_Fly.available = g_MoveSpeed.available;
    g_DashBoost.available = g_MoveSpeed.available;
    g_SlowFall.available = g_MoveSpeed.available;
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

// Called under g_ContextMutex whenever authorization is lost. Resets every
// feature flag and restores every patch - no cheat may survive a lost license.
void DisableLicensedFeatures() {
    // Player / Round features.
    g_MoveSpeed.enabled = false;
    g_NoStun.enabled = false;
    g_Godmode.enabled = false;
    g_JumpHeight.enabled = false;
    g_InfinityJump.enabled = false;
    g_LowGravity.enabled = false;
    g_Fly.enabled = false;
    g_DashBoost.enabled = false;
    g_SlowFall.enabled = false;
    // Round action queue: a queued press must not survive a license change.
    g_EliminatePending.store(0, std::memory_order_release);
    g_QualifyPending.store(0, std::memory_order_release);
    g_EliminateFired.store(-1, std::memory_order_release);
    g_QualifyFired.store(0, std::memory_order_release);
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
    static const char* const pages[] = {"Player", "Round", "Match", "Economy", "Misc"};
    static const char* const details[] = {"Gerakan dan pertahanan", "Aksi ronde",
                                         "Status permainan", "Informasi server", "Lainnya"};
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
    // Player page: local movement and survivability field sync.
    if (g_SelectedPage == 0) {
        FloatHookControl("Move Speed", "##movespeed", g_MoveSpeed, 1.0f, 3.0f);
        FloatHookControl("Jump Height", "##jumpheight", g_JumpHeight, 1.0f, 5.0f);
        BoolHookControl("Infinity Jump", g_InfinityJump);
        BoolHookControl("Low Gravity", g_LowGravity);
        FloatHookControl("Fly", "##fly", g_Fly, 1.0f, 5.0f);
        FloatHookControl("Dash Boost", "##dashboost", g_DashBoost, 1.0f, 3.0f);
        BoolHookControl("Slow Fall", g_SlowFall);
        BoolHookControl("No Stun", g_NoStun);
        BoolHookControl("Godmode", g_Godmode);
        if (!g_LocalCaptured.load(std::memory_order_relaxed))
            ImGui::TextDisabled("Local player not ready - switch screens once");
    }
    // Round page: one-shot actions queued here, drained on the game thread.
    if (g_SelectedPage == 1) {
        const bool gtmReady =
            g_GameTargetManager.load(std::memory_order_relaxed) != nullptr &&
            g_SnapCount.load(std::memory_order_relaxed) > 0;
        const bool qualifyReady =
            g_LocalData.load(std::memory_order_relaxed) != nullptr &&
            g_Frame.load(std::memory_order_relaxed) != nullptr;
        ImGui::BeginDisabled(!gtmReady);
        if (ImGui::Button("Eliminate Opponents")) DoEliminateOpponents();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!qualifyReady);
        if (ImGui::Button("Instant Qualify")) DoInstantQualify();
        ImGui::EndDisabled();
        // Live status: presses queue, the game thread drains (see
        // RunQueuedActions), so results appear one tick after the press.
        std::string roundStatus;
        const int elimState = g_EliminateFired.load(std::memory_order_relaxed);
        if (g_EliminatePending.load(std::memory_order_relaxed))
            roundStatus = "Eliminate queued...";
        else if (elimState == -2)
            roundStatus = "Eliminate not ready";
        else if (elimState >= 0)
            roundStatus = "Opponents eliminated: " + std::to_string(elimState);
        const int qualState = g_QualifyFired.load(std::memory_order_relaxed);
        if (g_QualifyPending.load(std::memory_order_relaxed))
            roundStatus = roundStatus.empty() ? "Qualify queued..."
                                              : roundStatus + ", qualify queued...";
        else if (qualState == 1)
            roundStatus = roundStatus.empty() ? "Qualify applied"
                                              : roundStatus + ", qualify applied";
        else if (qualState == -2)
            roundStatus = roundStatus.empty() ? "Qualify not ready"
                                              : roundStatus + ", qualify not ready";
        if (roundStatus.empty() && !gtmReady)
            roundStatus = "No players captured - enter a round first";
        if (!roundStatus.empty())
            ImGui::TextDisabled("%s", roundStatus.c_str());
    }
    // Match page: live state and capture readouts for troubleshooting.
    if (g_SelectedPage == 2) {
        ImGui::TextDisabled("State");
        static const char* const stateNames[] = {
            "Unknown", "Warm Up", "Matchmaking", "Level Intro",
            "Countdown", "Round Live", "Round Ended"};
        const unsigned char st = g_GameplayState.load(std::memory_order_relaxed);
        ImGui::Text("%s", st < 7 ? stateNames[st] : "Unknown");
        ImGui::Spacing();
        ImGui::TextDisabled("Captures");
        ImGui::Text("Local player: %s",
                    g_LocalCaptured.load(std::memory_order_relaxed) ? "ready"
                                                                    : "not ready");
        ImGui::Text("Round manager: %s",
                    g_GameTargetManager.load(std::memory_order_relaxed) ? "ready"
                                                                        : "not ready");
        ImGui::Text("Players captured: %d",
                    g_SnapCount.load(std::memory_order_relaxed));
        if (!g_LocalCaptured.load(std::memory_order_relaxed))
            ImGui::TextDisabled("Switch screens once so the game hooks can attach");
        ImGui::Spacing();
        ImGui::TextDisabled("Diagnostics");
        const int installedCount =
            (g_StateProbe.installed ? 1 : 0) + (g_MovementProbe.installed ? 1 : 0) +
            (g_SetStateProbe.installed ? 1 : 0) + (g_IsPlayingProbe.installed ? 1 : 0) +
            (g_AiMoveProbe.installed ? 1 : 0);
        ImGui::Text("Hooks installed: %d/5", installedCount);
        ImGui::Text("Sync gate: %d hit / %d miss",
                    g_SyncGateHits.load(std::memory_order_relaxed),
                    g_SyncGateMisses.load(std::memory_order_relaxed));
        ImGui::Text("Local entity: 0x%016llX",
                    (unsigned long long)g_LocalEntity.load(std::memory_order_relaxed));
        ImGui::Text("Filter entity: 0x%016llX",
                    (unsigned long long)g_LastFilterEntity.load(std::memory_order_relaxed));
        ImGui::Text("Local player: %u",
                    g_LocalPlayer.load(std::memory_order_relaxed));
        ImGui::Text("Frame: %s",
                    g_Frame.load(std::memory_order_relaxed) ? "seen" : "none");
    }
    // Economy page: server-validated commerce - nothing to change locally.
    if (g_SelectedPage == 3) {
        ImGui::TextWrapped(
            "Currency, gems and shop purchases are validated by the server. "
            "There is nothing safe to change locally.");
        ImGui::TextDisabled("Client-only: local wallet edits are not offered.");
    }
    // Misc page: about and license notes (expiry is shown at the top).
    if (g_SelectedPage == 4) {
        ImGui::TextDisabled("About");
        ImGui::TextWrapped(
            "Void Mod overlay. Every feature toggle and queued action resets "
            "when the license is lost.");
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
        uintptr_t top = getAbsoluteAddress("libil2cpp.so", 0x4B6CB18);
        if (top != 0 && IsExecutableTarget(top, 20)) break;
        sleep(1);
    }
    // RVAs correspond to dump.cs; they are not portable across game builds.
    // Every line comment below is the verified dump.cs line for that RVA.
    pthread_mutex_lock(&g_ContextMutex);
    if (!g_StopHackThread.load()) {
        // Stumble Guys hooks; every line cites the verified dump.cs line.
        // dump.cs:41670 GameManager.OnGameplayStateChanged (gap 156 -> hook)
        InstallValueHook(g_StateProbe, 0x3130898,
                         reinterpret_cast<void*>(HookGameplayState));
        // dump.cs:333352 MovementSystem.Update (gap 752 -> hook)
        InstallValueHook(g_MovementProbe, 0x4A49270,
                         reinterpret_cast<void*>(HookMovementUpdate));
        // dump.cs:294499 FallGirlPlayerData.SetGameState (gap 80 -> hook)
        InstallValueHook(g_SetStateProbe, 0x4B6CAC8,
                         reinterpret_cast<void*>(HookSetGameState));
        // dump.cs:294502 FallGirlPlayerData.IsPlaying (gap 16 -> hook)
        InstallValueHook(g_IsPlayingProbe, 0x4B6CB18,
                         reinterpret_cast<void*>(HookIsPlaying));
        // dump.cs:333403 MovementSystem.ShouldUseAiMovement (gap 24 -> hook)
        InstallValueHook(g_AiMoveProbe, 0x4A4BB70,
                         reinterpret_cast<void*>(HookShouldUseAiMovement));
        // A toggle is available only when its capture chain installed; the
        // retry rounds below re-chain through FinalizeAvailability.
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
