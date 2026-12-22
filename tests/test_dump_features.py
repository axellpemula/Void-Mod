"""Validate that added native targets still match this dump, not the game binary."""
import pathlib
import re
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class DumpTargetsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lines = (ROOT / 'dump.cs').read_text(encoding='utf-8').splitlines()
        cls.native = (ROOT / 'app/src/main/jni/native_imgui.cpp').read_text(encoding='utf-8')

    def test_targets(self):
        targets = [
            ('WalletModel', 'public void SetCurrency(CurrencyType type, int value, long expirationValue = 0)', '3DFA2D4'),
            ('Power', 'public void UpdatePower()', '1F3526C'),
            ('CharacterMotor', 'public void UpdateMovement()', '1F4A008'),
            ('ShopManager', 'private PurchaseEventData PurchaseWithCurrency(ProductData product, Currency cost)', '250B69C'),
            ('Currency', 'public Currency Clone()', '3D9A550'),
            ('PowerConfig', 'public float GetDuration(int level)', '1F346BC'),
            ('JetpackPowerEffect', 'private float get_FlightSpeed()', '1F4D418'),
            ('InterstitialsHelper', 'public bool TryShowInterstitial(InterstitialLocation location)', '1FDC15C'),
            ('AdPlacementsManager', 'public bool ShouldShowInterstitial(string placementId)', '23814E4'),
            ('MainReviveSystem', 'public int GetReviveCost(float runTime)', '22C0840'),
            ('RunReviveScreen', 'protected override void OnPrepare()', '217F118'),
            ('RunReviveScreen', 'public void ReviveWithKeys()', '218034C'),
            ('MissionsManager', 'private void HandleObjectiveProgress(Objective objective, ChangeMode mode, int value)', '246D408'),
            ('TimeScaleController', 'public static float GetTimeScale(TimeScaleKey key)', '22D8628'),
            ('TimeScaleController', 'public static void ChangeTimeScale(TimeScaleKey key, float target, float duration = 0)', '22D82B4'),
            ('TimeScaleController', 'public static void Update(float unscaledDeltaTime)', '22D86A8'),
        ]
        classes = []
        current = ''
        for line in self.lines:
            match = re.search(r'\b(?:class|struct|interface|enum)\s+(\w+)', line)
            if match and 'TypeDefIndex:' in line:
                current = match.group(1)
            classes.append(current)
        for cls, signature, rva in targets:
            with self.subTest(signature=signature):
                matches = [i for i, line in enumerate(self.lines)
                           if signature in line and i > 0 and f'RVA: 0x{rva} ' in self.lines[i - 1]]
                self.assertEqual(len(matches), 1)
                self.assertEqual(classes[matches[0]], cls)
                self.assertIn(f'0x{rva}', self.native)

    def test_auto_revive_hook_order_and_bypass(self):
        match = re.search(r'void HookReviveScreenPrepare\([^\n]*\) \{[\s\S]*?\n\}', self.native)
        self.assertIsNotNone(match)
        harness = r"""
#include <atomic>
#include <cassert>
template <typename T> struct ValueHook { std::atomic<bool> enabled{false}; void* original = nullptr; };
ValueHook<bool> g_AutoRevive;
template <typename T> void* GetHookOriginal(ValueHook<T>& h) { return h.original; }
using ReviveWithKeys = void (*)(void*, const void*);
ReviveWithKeys g_ReviveWithKeys = nullptr;
int stage = 0;
void original(void*, const void*) { assert(stage == 0); stage = 1; }
void revive(void*, const void*) { assert(stage == 1); stage = 2; }
""" + match.group(0) + r"""
int main() {
    g_AutoRevive.original = reinterpret_cast<void*>(original);
    g_ReviveWithKeys = revive;
    void* instance = reinterpret_cast<void*>(1);
    HookReviveScreenPrepare(instance, nullptr); assert(stage == 1);
    stage = 0; g_AutoRevive.enabled = true;
    HookReviveScreenPrepare(instance, nullptr); assert(stage == 2);
    stage = 0; HookReviveScreenPrepare(nullptr, nullptr); assert(stage == 1);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'revive.cpp'
            executable = pathlib.Path(tmp) / 'revive-test'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_free_purchase_is_scoped_and_preserves_original_cost(self):
        match = re.search(r'void\* HookPurchaseWithCurrency\([^\n]*\) \{[\s\S]*?\n\}', self.native)
        self.assertIsNotNone(match)
        harness = r"""
#include <atomic>
#include <cassert>
#include <cstring>
template <typename T> struct ValueHook { std::atomic<bool> enabled{false}; void* original = nullptr; };
ValueHook<bool> g_FreeCurrencyPurchase;
template <typename T> void* GetHookOriginal(ValueHook<T>& h) { return h.original; }
using CloneCurrency = void* (*)(void*, const void*);
CloneCurrency g_CloneCurrency;
struct Currency { char header[16]; int type; int value; };
Currency clone; void* received = nullptr;
void* makeClone(void* p, const void*) { clone = *static_cast<Currency*>(p); return &clone; }
void* original(void*, void*, void* c, const void*) { received = c; return c; }
""" + match.group(0) + r"""
int main() {
    void* p = reinterpret_cast<void*>(1); Currency cost{}; cost.type = 1; cost.value = 100;
    g_FreeCurrencyPurchase.original = reinterpret_cast<void*>(original); g_CloneCurrency = makeClone;
    HookPurchaseWithCurrency(p,p,&cost,nullptr); assert(received == &cost && cost.value == 100);
    g_FreeCurrencyPurchase.enabled = true; HookPurchaseWithCurrency(p,p,&cost,nullptr);
    assert(received == &clone && clone.value == 0 && cost.value == 100);
    cost.type = 2; HookPurchaseWithCurrency(p,p,&cost,nullptr); assert(received == &clone);
    cost.type = 10; HookPurchaseWithCurrency(p,p,&cost,nullptr); assert(received == &cost);
    cost.type = 13; HookPurchaseWithCurrency(p,p,&cost,nullptr); assert(received == &cost);
    g_FreeCurrencyPurchase.enabled = false; cost.type = 1;
    HookPurchaseWithCurrency(p,p,&cost,nullptr); assert(received == &cost && cost.value == 100);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'purchase.cpp'
            executable = pathlib.Path(tmp) / 'purchase-test'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_active_power_update_mock(self):
        match = re.search(r'void HookActivePowerUpdate\([^\n]*\) \{[\s\S]*?\n\}', self.native)
        self.assertIsNotNone(match)
        harness = r"""
#include <atomic>
#include <cassert>
#include <cstring>
template <typename T> struct ValueHook { std::atomic<bool> enabled{false}; std::atomic<T> value{}; void* original = nullptr; };
ValueHook<bool> g_ActivePowerUpdate;
ValueHook<float> g_PowerDuration, specific;
template <typename T> void* GetHookOriginal(ValueHook<T>& h) { return h.original; }
ValueHook<float>* FindPowerDurationOverride(void*) { return &specific; }
float seen = 0; bool replace = false;
void original(void* p, const void*) { if (!p) return; memcpy(&seen, (char*)p + 0x3c, 4); if (replace) { float n = 33; memcpy((char*)p+0x3c,&n,4); } }
""" + match.group(0) + r"""
int main() {
    char p[0x90]{}; float old = 10; int active = 1; memcpy(p+0x3c,&old,4); memcpy(p+0x80,&active,4);
    g_ActivePowerUpdate.original = reinterpret_cast<void*>(original);
    g_PowerDuration.value = 50; g_PowerDuration.enabled = true;
    HookActivePowerUpdate(p, nullptr); float after; memcpy(&after,p+0x3c,4); assert(seen == 50 && after == 10);
    specific.enabled = true; specific.value = 70;
    HookActivePowerUpdate(p, nullptr); memcpy(&after,p+0x3c,4); assert(seen == 70 && after == 10);
    replace = true; HookActivePowerUpdate(p, nullptr); memcpy(&after,p+0x3c,4); assert(after == 33);
    replace = false; specific.enabled = false; g_PowerDuration.enabled = false;
    HookActivePowerUpdate(p, nullptr); assert(seen == 33);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'power.cpp'
            executable = pathlib.Path(tmp) / 'power-test'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_movement_update_mock(self):
        match = re.search(r'void HookMovementUpdate\([^\n]*\) \{[\s\S]*?\n\}', self.native)
        self.assertIsNotNone(match)
        harness = r"""
#include <atomic>
#include <cassert>
#include <cstring>
template <typename T> struct ValueHook { std::atomic<bool> enabled{false}; std::atomic<T> value{}; void* original = nullptr; };
ValueHook<bool> g_MovementUpdate;
ValueHook<float> g_Speed, g_Gravity;
template <typename T> void* GetHookOriginal(ValueHook<T>& h) { return h.original; }
float speedSeen=0, gravitySeen=0;
void original(void* instance, const void*) { void* a; memcpy(&a,(char*)instance+0xb0,sizeof(a)); memcpy(&speedSeen,(char*)a+0x78,4); memcpy(&gravitySeen,(char*)a+0x7c,4); }
""" + match.group(0) + r"""
int main() {
    char motor[0xc0]{}, abilities[0x90]{}; void* a = abilities; memcpy(motor+0xb0,&a,sizeof(a));
    float s=1, g=-10; memcpy(abilities+0x78,&s,4); memcpy(abilities+0x7c,&g,4);
    g_MovementUpdate.original = reinterpret_cast<void*>(original); g_Speed.enabled=true; g_Speed.value=3; g_Gravity.enabled=true; g_Gravity.value=-20;
    HookMovementUpdate(motor,nullptr); assert(speedSeen==3 && gravitySeen==-20);
    memcpy(&s,abilities+0x78,4); memcpy(&g,abilities+0x7c,4); assert(s==1 && g==-10);
    g_Speed.enabled=false; g_Gravity.enabled=false; HookMovementUpdate(motor,nullptr); assert(speedSeen==1 && gravitySeen==-10);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'movement.cpp'
            executable = pathlib.Path(tmp) / 'movement-test'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_wallet_queue_mock(self):
        match = re.search(r'int HookWalletCurrency\([^\n]*\) \{[\s\S]*?\n\}', self.native)
        self.assertIsNotNone(match)
        harness = r"""
#include <atomic>
#include <cassert>
#include <cstdint>
template <typename T> struct ValueHook { std::atomic<bool> enabled{false}; std::atomic<T> value{}; void* original = nullptr; };
ValueHook<int> g_WalletReadHook;
template <typename T> void* GetHookOriginal(ValueHook<T>& h) { return h.original; }
using SetWalletCurrency = void (*)(void*, int, int, int64_t, const void*);
SetWalletCurrency g_SetWalletCurrency = nullptr;
std::atomic<int> g_QueuedCoins{-1}, g_QueuedKeys{-1};
thread_local bool g_ApplyingWallet = false;
int coins=10, keys=5, calls=0;
int original(void*, int type, const void*) { return type == 1 ? coins : keys; }
void setter(void*, int type, int value, int64_t expiry, const void*) { assert(expiry == 0); ++calls; (type == 1 ? coins : keys) = value; }
""" + match.group(0) + r"""
int main() {
    void* p = reinterpret_cast<void*>(1);
    g_WalletReadHook.original = reinterpret_cast<void*>(original); g_SetWalletCurrency = setter;
    g_QueuedCoins = 100; g_QueuedKeys = 30;
    assert(HookWalletCurrency(p,1,nullptr) == 100 && calls == 1 && g_QueuedKeys == 30);
    assert(HookWalletCurrency(p,2,nullptr) == 30 && calls == 2);
    assert(HookWalletCurrency(p,1,nullptr) == 100 && calls == 2);
    g_QueuedCoins = 7; HookWalletCurrency(nullptr,1,nullptr); assert(g_QueuedCoins == 7);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'wallet.cpp'
            executable = pathlib.Path(tmp) / 'wallet-test'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_interstitial_helper_toggle(self):
        match = re.search(r'bool HookTryShowInterstitial\([^\n]*\) \{[\s\S]*?\n\}', self.native)
        self.assertIsNotNone(match)
        harness = r"""
#include <atomic>
#include <cassert>
template <typename T> struct ValueHook { std::atomic<bool> enabled{false}; void* original = nullptr; };
ValueHook<bool> g_SkipInterstitial, g_InterstitialHelper;
template <typename T> void* GetHookOriginal(ValueHook<T>& h) { return h.original; }
int calls = 0;
bool original(void*, int location, const void*) { ++calls; return location == 3; }
""" + match.group(0) + r"""
int main() {
    void* p = reinterpret_cast<void*>(1);
    g_InterstitialHelper.original = reinterpret_cast<void*>(original);
    assert(HookTryShowInterstitial(p, 3, nullptr) && calls == 1);
    g_SkipInterstitial.enabled = true;
    assert(!HookTryShowInterstitial(p, 3, nullptr) && calls == 1);
    assert(HookTryShowInterstitial(nullptr, 3, nullptr) && calls == 2);
    g_SkipInterstitial.enabled = false;
    assert(HookTryShowInterstitial(p, 3, nullptr) && calls == 3);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'interstitial.cpp'
            executable = pathlib.Path(tmp) / 'interstitial-test'
            source.write_text(harness, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', str(source), '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_fov_unsafe_hook_disabled(self):
        self.assertNotIn('InstallValueHook(g_Fov', self.native)
        self.assertNotIn('FloatHookControl("FOV"', self.native)

    def test_economy_only_requested_controls(self):
        for label in ('Run Coins', 'Run Keys', 'Wallet Coins (Read)', 'Wallet Keys (Read)'):
            self.assertNotIn('"' + label + '"', self.native)
        for label in ('Free Purchase', 'Coins', 'Keys', 'Set##coins', 'Set##keys'):
            self.assertIn('"' + label + '"', self.native)
        self.assertIn('ImGui::Button("Set##coins")) g_QueuedCoins.store', self.native)
        self.assertIn('ImGui::Button("Set##keys")) g_QueuedKeys.store', self.native)
        self.assertNotIn('HookRunCoins', self.native)
        self.assertNotIn('HookRunKeys', self.native)

    def test_license_wiring(self):
        self.assertLess(self.native.index('TextUnformatted("Masukan Key:")'),
                        self.native.index('InputText("##licensekey"'))
        client = (ROOT / 'app/src/main/java/com/aide/imgui/LicenseClient.java').read_text(encoding='utf-8')
        manifest = (ROOT / 'app/src/main/AndroidManifest.xml').read_text(encoding='utf-8')
        for field in ('"key"', '"tool_slug"', '"tool_version"', '"hardware_id"', '"nonce"'):
            self.assertIn(field, client)
        self.assertIn('verifier.verify(signature)', client)
        self.assertIn('new SecureRandom().nextBytes(random)', client)
        self.assertIn('setInstanceFollowRedirects(false)', client)
        self.assertIn('android.permission.INTERNET', manifest)
        self.assertIn('DisableLicensedFeatures();', self.native)
        self.assertLess(self.native.index('if (!g_LicenseValid) {', self.native.index('void RenderUI()')), self.native.index('static const char* const pages[]'))

    def test_custom_widgets_headless(self):
        start = self.native.index('bool ToggleRow(')
        end = self.native.index('\nvoid FloatHookControl', start)
        toggle = self.native[start:end]
        start = self.native.index('bool NavigationItem(')
        end = self.native.index('\n\nvoid DestroyImGuiLocked()', start)
        navigation = self.native[start:end]
        start = self.native.index('void RenderMenuBubble()')
        end = self.native.index('\nvoid RenderUI()', start)
        bubble = self.native[start:end]
        harness = r"""
#include "imgui.h"
#include "imgui_internal.h"
#include <cassert>
float g_Scale = 1.0f;
int g_Width = 500, g_Height = 500;
bool g_MenuOpen = false, g_BubbleDragging = false;
ImVec2 g_BubblePos(-1.0f, -1.0f);
""" + toggle + '\n' + navigation + '\n' + bubble + r"""
int main() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(500, 500); io.DeltaTime = 1.0f/60.0f; io.IniFilename = nullptr;
    unsigned char* pixels; int w, h; io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    bool enabled = false, disabled = false, selected = false;
    ImVec2 togglePos, disabledPos, navigationPos;
    for (int frame = 0; frame < 13; ++frame) {
        if (frame == 1) io.AddMousePosEvent(togglePos.x, togglePos.y);
        if (frame == 2) io.AddMouseButtonEvent(0, true);
        if (frame == 3) io.AddMouseButtonEvent(0, false);
        if (frame == 5) io.AddMousePosEvent(disabledPos.x, disabledPos.y);
        if (frame == 6) io.AddMouseButtonEvent(0, true);
        if (frame == 7) io.AddMouseButtonEvent(0, false);
        if (frame == 9) io.AddMousePosEvent(navigationPos.x, navigationPos.y);
        if (frame == 10) io.AddMouseButtonEvent(0, true);
        if (frame == 11) io.AddMouseButtonEvent(0, false);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(20,20)); ImGui::SetNextWindowSize(ImVec2(350,300));
        ImGui::Begin("test");
        ToggleRow("Jump No Limit", &enabled);
        if (!frame) { ImVec2 p=ImGui::GetItemRectMin(), q=ImGui::GetItemRectMax(); togglePos=ImVec2((p.x+q.x)/2,(p.y+q.y)/2); assert(q.y-p.y >= 34); }
        ImGui::BeginDisabled(); ToggleRow("Unavailable", &disabled); ImGui::EndDisabled();
        if (!frame) { ImVec2 p=ImGui::GetItemRectMin(), q=ImGui::GetItemRectMax(); disabledPos=ImVec2((p.x+q.x)/2,(p.y+q.y)/2); }
        if (NavigationItem("Economy", selected, 90)) selected = true;
        if (!frame) { ImVec2 p=ImGui::GetItemRectMin(), q=ImGui::GetItemRectMax(); navigationPos=ImVec2((p.x+q.x)/2,(p.y+q.y)/2); }
        ImGui::End(); ImGui::Render();
    }
    assert(enabled && !disabled && selected);
    ImGui::DestroyContext();

    ImGui::CreateContext();
    ImGuiIO& bubbleIo = ImGui::GetIO();
    bubbleIo.DisplaySize = ImVec2(500, 500); bubbleIo.DeltaTime = 1.0f/60.0f; bubbleIo.IniFilename = nullptr;
    bubbleIo.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    ImVec2 point; float originalX = 0;
    for (int frame = 0; frame < 11; ++frame) {
        if (frame == 1) bubbleIo.AddMousePosEvent(point.x, point.y);
        if (frame == 2) bubbleIo.AddMouseButtonEvent(0, true);
        if (frame == 3) bubbleIo.AddMouseButtonEvent(0, false);
        if (frame == 4) { assert(g_MenuOpen); g_MenuOpen = false; originalX = g_BubblePos.x; }
        if (frame == 5) bubbleIo.AddMousePosEvent(point.x, point.y);
        if (frame == 6) bubbleIo.AddMouseButtonEvent(0, true);
        if (frame == 7) bubbleIo.AddMousePosEvent(point.x - 70, point.y + 30);
        if (frame == 8) bubbleIo.AddMouseButtonEvent(0, false);
        ImGui::NewFrame();
        RenderMenuBubble();
        if (frame == 0) point = ImVec2(g_BubblePos.x + 26, g_BubblePos.y + 26);
        ImGui::Render();
    }
    assert(!g_MenuOpen && g_BubblePos.x < originalX && g_BubblePos.x >= 0 && g_BubblePos.y >= 0);
    ImGui::DestroyContext();
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            source = pathlib.Path(tmp) / 'ui.cpp'
            executable = pathlib.Path(tmp) / 'ui-test'
            source.write_text(harness, encoding='utf-8')
            imgui = ROOT / 'app/src/main/jni/imgui'
            subprocess.run(['g++', '-std=c++17', '-I' + str(imgui), str(source),
                            *[str(imgui / name) for name in ('imgui.cpp', 'imgui_draw.cpp', 'imgui_tables.cpp', 'imgui_widgets.cpp')],
                            '-o', str(executable)], check=True)
            subprocess.run([str(executable)], check=True)

    def test_progress_and_time_enums(self):
        text = '\n'.join(self.lines)
        self.assertRegex(text, r'public enum ChangeMode // TypeDefIndex: 5369[\s\S]{0,220}public const ChangeMode Change = 0;')
        self.assertRegex(text, r'public enum TimeScaleKey // TypeDefIndex: 4195[\s\S]{0,400}public const TimeScaleKey Debug = 4;')

    def test_power_config_routing(self):
        text = '\n'.join(self.lines)
        for name in ('PowerConfigMagnet', 'PowerConfigJetpack', 'PowerConfigSuperSneaker',
                     'PowerConfigDefaultBoard', 'PowerConfigScoreBooster', 'PowerConfigDoubleScore'):
            with self.subTest(config=name):
                self.assertRegex(text, r'public class ' + name + r' : PowerConfig\b')
                self.assertIn('"' + name + '"', self.native)
        self.assertIn('"SYBO.RunnerCore.Powers"', self.native)

    def test_requested_menu_text(self):
        for removed in ('RVA hanya untuk build', 'Viewport:', 'Override getter saat run'):
            self.assertNotIn(removed, self.native)
        self.assertIn('Jump No Limit', self.native)
        self.assertIn('style.WindowTitleAlign = ImVec2(0.5f, 0.5f);', self.native)
        self.assertIn('style.ScrollbarSize = 8.0f;', self.native)
        self.assertIn('ImGuiButtonFlags_EnableNav', self.native)
        self.assertIn('ImGui::Begin("Void Mod", &g_MenuOpen, ImGuiWindowFlags_NoCollapse);', self.native)
        self.assertIn('ImGui::SetNextWindowCollapsed(false, ImGuiCond_Always);', self.native)
        self.assertIn('BeginChild("##navigation"', self.native)
        self.assertIn('BeginChild("##page"', self.native)
        for name in ('Player', 'Economy', 'Power-ups', 'Game Flow', 'Misc'):
            self.assertIn('"' + name + '"', self.native)
        self.assertLess(self.native.index('FPS: %.1f'), self.native.index('static const char* const pages[]'))


if __name__ == '__main__':
    unittest.main()
