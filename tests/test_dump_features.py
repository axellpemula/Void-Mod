#!/usr/bin/env python3
"""CI gates for the Shadow Hunter: Lost World mod (slug ``shadow``).

Four gate families:

1. ``DumpTargets``   - every hook RVA cited by ``native_imgui.cpp`` must exist
                       in ``dump_il2cpp.cs``, be unique, sit at least 16 bytes
                       before the next RVA, and its ``dump_il2cpp.cs:LINE``
                       comment must point at that very RVA line. Instance field
                       offset constants must cite the exact dump field line.
2. ``Menu``          - page/label wiring, Indonesian details, disabled-state
                       gating, availability chaining, no leaked internals in UI
                       labels, no leftovers from previous game targets.
3. ``LicenseWiring`` - slug/version live only in LicenseNative.cpp behind
                       OBFUSCATE, Java reads them through the native getter,
                       the workflow dex gate scans for the new slug, and every
                       feature toggle is covered by DisableLicensedFeatures.
4. ``HookHarness``   - compiles the extracted hook bodies with mocked trampolines
                       and asserts their behaviour (damage gating, meta writes,
                       gacha picks, refunds, spawn capture, availability...).

Run with:  python3 tests/test_dump_features.py
"""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from functools import lru_cache
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DUMP = ROOT / "dump_il2cpp.cs"
NATIVE = ROOT / "app/src/main/jni/native_imgui.cpp"
LICENSE_NATIVE = ROOT / "app/src/main/jni/LicenseNative.cpp"
LICENSE_CLIENT = ROOT / "app/src/main/java/com/aide/imgui/LicenseClient.java"
BUILD_YML = ROOT / ".github/workflows/build.yml"

# Every feature toggle the UI can enable - must be reset by the license gate
# (DisableLicensedFeatures walks kBoolFeatures / kFloatFeatures).
FEATURE_BOOLS = [
    "g_GodMode", "g_Invisible", "g_NoCooldown", "g_InstantWin",
    "g_Stars3", "g_AllChars", "g_AllCostumes", "g_CoreMenu",
    "g_AllElements", "g_OrbMax", "g_AutoAscended", "g_Unbanned",
    "g_FreeAncient", "g_FreeSet", "g_UnlimTickets", "g_UnlimKeys",
    "g_FreeOpals", "g_AllRarities",
]
FEATURE_FLOATS = [
    "g_HighDmg", "g_AtkSpeed", "g_MaxLevel", "g_Playtime",
    "g_MaxSetLevel", "g_GachaPick", "g_StatScale", "g_SubStatMax",
]
FEATURES = FEATURE_BOOLS + FEATURE_FLOATS

EXPECTED_PAGES = ["Combat", "Adventure", "Economy", "Status", "Hack Tool"]
EXPECTED_LABELS = [
    # Combat
    "God Mode", "High Damage", "Invisible", "No Cooldown", "Attack Speed",
    "Win Stage",
    # Adventure
    "Max Level", "Playtime Lock", "Max Set Level", "Unlock All Stars",
    "Unlock Characters", "Unlock Costumes", "Core Menu", "All Elements",
    "Orb Max Rarity", "Auto Ascended", "Unban Handling",
    # Economy
    "Free Ancient Spirit", "Free Set Upgrade", "Unlimited Tickets",
    "Unlimited Keys", "Free Opal Shop", "Gacha Reward #", "All Rarities",
    "Stat Scale", "SubStat Max",
    # Hack Tool
    "Enable All", "Disable All",
]

HOOK_RE = re.compile(
    r"InstallValueHook\((g_\w+Probe), (0x[0-9A-Fa-f]+), "
    r"reinterpret_cast<void\*>\((\w+)\)\);"
)
PATCH_RE = re.compile(r'\{(0x[0-9A-Fa-f]+), "([0-9A-Fa-f]+)", "(dump_il2cpp\.cs:\d+)"\}')
DIRECT_RVA_RE = re.compile(r'getAbsoluteAddress\("libil2cpp\.so", (0x[0-9A-Fa-f]+)\)')
CITE_RE = re.compile(r"dump_il2cpp\.cs:(\d+)")
OFFSET_RE = re.compile(
    r"constexpr std::uintptr_t (k\w+) = (0x[0-9A-Fa-f]+);[ \t]*// ([^@\n]+) @ dump_il2cpp\.cs:(\d+)"
)
INT_CONST_RE = re.compile(
    r"constexpr int (k\w+) = (-?\d+);[ \t]*//.*dump_il2cpp\.cs:(\d+)"
)
LABEL_RE = re.compile(r'(?:BoolHookControl|FloatHookControl)\("([^"]+)"')


@lru_cache(maxsize=1)
def dump_lines() -> tuple[str, ...]:
    return tuple(DUMP.read_text(encoding="utf-8", errors="replace").splitlines())


@lru_cache(maxsize=1)
def dump_rvas() -> tuple[int, ...]:
    rvas = set()
    for line in dump_lines():
        m = re.search(r"RVA: (0x[0-9A-Fa-f]+) ", line)
        if m:
            rvas.add(int(m.group(1), 16))
    return tuple(sorted(rvas))


@lru_cache(maxsize=1)
def native_text() -> str:
    return NATIVE.read_text(encoding="utf-8", errors="replace")


def hook_calls() -> list[tuple[str, int, str, str]]:
    """(probe, rva, callback, comment) for every InstallValueHook call."""
    lines = native_text().splitlines()
    out = []
    for i, line in enumerate(lines):
        m = HOOK_RE.search(line)
        if not m:
            continue
        comment = lines[i - 1].strip() if i > 0 else ""
        out.append((m.group(1), int(m.group(2), 16), m.group(3), comment))
    return out


def gap_to_next(rva: int) -> int:
    rvas = dump_rvas()
    idx = rvas.index(rva)  # raises ValueError when missing - test failure
    return rvas[idx + 1] - rva if idx + 1 < len(rvas) else -1


def extract_function(source: str, name: str) -> str:
    """Return the definition of ``name``; signatures must be single-line."""
    pattern = re.compile(
        r"^[^\n]*\b" + re.escape(name) + r"\([^)]*\) \{.*?\n\}",
        re.MULTILINE | re.DOTALL,
    )
    m = pattern.search(source)
    if not m:
        raise AssertionError(f"function {name} not found or multi-line signature")
    return m.group(0)


def slice_between(source: str, start: str, end_marker: str) -> str:
    s = source.index(start)
    e = source.index(end_marker, s) + len(end_marker)
    return source[s:e]


# ---------------------------------------------------------------------------
# 1. Dump targets: RVAs, gaps, citations, offsets
# ---------------------------------------------------------------------------
class DumpTargets(unittest.TestCase):
    def test_hook_calls_exist_with_gap_16(self):
        calls = hook_calls()
        self.assertGreaterEqual(len(calls), 30, "expected the full Shadow Hunter hook set")
        for probe, rva, _cb, comment in calls:
            with self.subTest(probe=probe, rva=hex(rva)):
                self.assertIn(rva, dump_rvas(), f"{probe} RVA 0x{rva:X} missing from dump")
                gap = gap_to_next(rva)
                self.assertGreaterEqual(
                    gap, 16,
                    f"{probe} 0x{rva:X} only {gap} bytes before next RVA (<16)",
                )

    def test_hook_rvas_unique(self):
        rvas = [r for _p, r, _c, _cm in hook_calls()]
        self.assertEqual(len(rvas), len(set(rvas)), "duplicate hook RVA")

    def test_hook_comments_cite_their_own_rva_line(self):
        lines = dump_lines()
        for probe, rva, _cb, comment in hook_calls():
            with self.subTest(probe=probe):
                m = CITE_RE.search(comment)
                self.assertIsNotNone(m, f"{probe}: comment lacks dump_il2cpp.cs:LINE")
                idx = int(m.group(1)) - 1
                cited = lines[idx]
                # Citations point at the method signature line; the RVA header
                # sits directly above it (or on the cited line itself).
                prev = lines[idx - 1] if idx > 0 else ""
                window = cited + "\n" + prev
                self.assertIn(
                    f"0x{rva:x}", window.lower(),
                    f"{probe}: lines {m.group(1)}/{-1 + 1} around cite lack 0x{rva:X}",
                )
                self.assertTrue(
                    "RVA:" in cited or "RVA:" in prev,
                    f"{probe}: cite {m.group(1)} is not adjacent to an RVA header",
                )

    def test_direct_call_rvas_exist_in_dump(self):
        rvas = {int(m, 16) for m in DIRECT_RVA_RE.findall(native_text())}
        self.assertTrue(rvas, "no direct getAbsoluteAddress RVAs found")
        for rva in rvas:
            with self.subTest(rva=hex(rva)):
                self.assertIn(rva, dump_rvas(), f"direct RVA 0x{rva:X} missing from dump")

    def test_hook_callbacks_defined_single_line(self):
        for _probe, _rva, callback, _comment in hook_calls():
            with self.subTest(callback=callback):
                src = native_text()
                pattern = re.compile(
                    r"^[^\n]*\b" + re.escape(callback) + r"\([^)]*\) \{$",
                    re.MULTILINE,
                )
                self.assertRegex(src, pattern, f"{callback} not defined single-line")

    def test_field_offset_constants_cite_dump_lines(self):
        lines = dump_lines()
        found = OFFSET_RE.findall(native_text())
        self.assertGreaterEqual(len(found), 15, "expected the full offset table")
        for name, offset, type_note, line_no in found:
            with self.subTest(name=name):
                cited = lines[int(line_no) - 1]
                self.assertIn(
                    f"// {offset}", cited,
                    f"{name}={offset} cites line {line_no} without field offset {offset}",
                )
                # The declared C# type must appear on the same dump line, so
                # offset + type + line stay bound together.
                token = type_note.strip().split()[0].rstrip("*")
                self.assertIn(
                    token, cited,
                    f"{name}: type token {token!r} not found at cited line {line_no}",
                )

    def test_int_constants_cite_dump_lines(self):
        lines = dump_lines()
        for name, value, line_no in INT_CONST_RE.findall(native_text()):
            with self.subTest(name=name):
                self.assertIn(
                    value, lines[int(line_no) - 1],
                    f"{name}={value} not found at cited line {line_no}",
                )

    def test_no_stale_game_code(self):
        src = native_text()
        for stale in (
            "stumble", "Stumble", "FallGirl", "TankHealth", "Move Speed",
            "0x4B6CB18", "coyote", "Coyote", "Opponents", "Instant Qualify",
            "RunQueuedActions", "TryCaptureLocal",
        ):
            self.assertNotIn(stale, src, f"stale leftover: {stale}")

    def test_anticheat_patch_targets(self):
        """Anti-cheat bypass hex patches: existence, uniqueness, gap >= 16,
        constant-return hex, and dump citation (AGENTS patch rule)."""
        src = native_text()
        block = slice_between(src, "kAntiCheatPatches[] = {", "};")
        entries = PATCH_RE.findall(block)
        self.assertEqual(len(entries), 3, "expected the three anti-cheat patches")
        hook_rvas = {r for _p, r, _c, _cm in hook_calls()}
        lines = dump_lines()
        allowed_hex = {"C0035FD6", "00008012C0035FD6"}  # ret / mov w0,#0; ret
        for rva_hex, hexbytes, cite in entries:
            rva = int(rva_hex, 16)
            with self.subTest(rva=rva_hex):
                self.assertIn(hexbytes, allowed_hex,
                              "patch must be a constant return (ret / false)")
                self.assertIn(rva, dump_rvas(), f"patch RVA {rva_hex} missing from dump")
                self.assertNotIn(rva, hook_rvas, "patch must not overlap a hook target")
                gap = gap_to_next(rva)
                self.assertGreaterEqual(gap, 16,
                                        f"patch {rva_hex} gap {gap} < 16 (hook-only zone)")
                m = CITE_RE.search(cite)
                self.assertIsNotNone(m, f"{rva_hex}: patch lacks dump citation")
                idx = int(m.group(1)) - 1
                cited = lines[idx]
                prev = lines[idx - 1] if idx > 0 else ""
                self.assertIn(f"0x{rva:x}", (cited + "\n" + prev).lower(),
                              f"{rva_hex}: cited line {m.group(1)} lacks the RVA")
                self.assertTrue(
                    "Execute()" in cited or "IsUserDataHack(" in cited,
                    f"{rva_hex}: cited line is not the patched method: {cited.strip()}",
                )
        # The heap switches are documented as neutralised, not patched.
        self.assertIn("forEnableCheckHack", src)
        self.assertIn("enableBanLocal", src)


# ---------------------------------------------------------------------------
# 2. Menu: pages, labels, gating, availability
# ---------------------------------------------------------------------------
class Menu(unittest.TestCase):
    def test_pages_and_details_present(self):
        src = native_text()
        pages_line = next(l for l in src.splitlines() if "const char* const pages[]" in l)
        for page in EXPECTED_PAGES:
            self.assertIn(f'"{page}"', pages_line, f"page {page} missing")
        details = slice_between(src, "const char* const details[]", "};")
        for phrase in (
            "Tempur dan pertahanan", "Progres akun dan dunia",
            "Item, gacha dan upgrade", "Status hook dan capture",
            "Alat pengembang",
        ):
            self.assertIn(phrase, details, f"detail phrase missing: {phrase}")

    def test_feature_labels_present(self):
        labels = LABEL_RE.findall(native_text())
        buttons = re.findall(r'ImGui::Button\("([^"#][^"]*)"', native_text())
        for label in EXPECTED_LABELS:
            self.assertTrue(
                label in labels or label in buttons, f"label missing from UI: {label}"
            )

    def test_labels_have_no_leaked_internals(self):
        src = native_text()
        labels = LABEL_RE.findall(src)
        self.assertGreaterEqual(len(labels), 25)
        for label in labels:
            self.assertNotRegex(label, r"0x[0-9A-Fa-f]{4,}", f"RVA in label {label!r}")
            for needle in ("il2cpp", "RVA", "MethodInfo", "dump", "hook", "Hook"):
                self.assertNotIn(needle, label, f"{needle!r} leaked into label {label!r}")

    def test_controls_disabled_when_unavailable(self):
        src = native_text()
        self.assertIn("ImGui::BeginDisabled(!state.available);", src)
        self.assertGreaterEqual(src.count("ImGui::BeginDisabled(!state.available);"), 2)
        self.assertIn("state.available", src)

    def test_every_feature_has_availability_chain(self):
        src = native_text()
        for name in FEATURES:
            with self.subTest(feature=name):
                self.assertRegex(
                    src, re.escape(name) + r"\.available\s*=",
                    f"{name} never chained in FinalizeAvailability",
                )

    def test_status_and_hack_pages_wired(self):
        src = native_text()
        self.assertIn("Hooks installed: %d/33", src)
        self.assertIn("Enable All", src)
        self.assertIn("Disable All", src)
        self.assertIn("Local hero id", src)


# ---------------------------------------------------------------------------
# 3. License wiring: slug/version placement + dex gate + reset coverage
# ---------------------------------------------------------------------------
class LicenseWiring(unittest.TestCase):
    def test_license_native_has_new_slug_and_version(self):
        src = LICENSE_NATIVE.read_text(encoding="utf-8")
        self.assertIn('OBFUSCATE("shadow")', src)
        self.assertIn('OBFUSCATE("0.1.5")', src)
        self.assertIn("xlooppanelid.vercel.app/api/validate", src)
        self.assertIn("MCowBQYDK2Vw", src)
        self.assertIn("RegisterLicenseNatives", src)
        self.assertNotIn("stumble-guys", src)
        self.assertNotIn('OBFUSCATE("0.1.0")', src)

    def test_license_client_reads_native_config_only(self):
        raw = LICENSE_CLIENT.read_text(encoding="utf-8")
        # Strip comments: the dex gate only sees real strings, and the file
        # documents the forbidden literals in its own comments.
        src = re.sub(r"/\*.*?\*/", "", raw, flags=re.DOTALL)
        src = re.sub(r"//.*?$", "", src, flags=re.MULTILINE)
        self.assertIn("nativeLicenseConfig(0)", src)
        self.assertIn("nativeLicenseConfig(1)", src)
        self.assertIn("nativeLicenseConfig(2)", src)
        for secret in (
            "xlooppanelid.vercel.app",
            "/api/validate",
            "MCowBQYDK2Vw",
            "stumble-guys",
            "tankstars",
            "shadow",
            "0.1.5",
        ):
            self.assertNotIn(secret, src, f"secret {secret!r} leaked into LicenseClient.java")
        # No native method is declared on LicenseClient itself.
        self.assertNotIn("native String", src)

    def test_workflow_dex_gate_covers_new_slug(self):
        src = BUILD_YML.read_text(encoding="utf-8")
        gate_line = next(
            (l for l in src.splitlines() if "for pat in" in l),
            "",
        )
        self.assertTrue(gate_line, "dex gate pattern loop missing")
        for pat in ("xlooppanelid.vercel.app", "/api/validate", "MCowBQYDK2Vw",
                    "tankstars", "stumble-guys", "shadow", "LicenseClient"):
            self.assertIn(f"'{pat}'", gate_line, f"dex gate missing pattern {pat}")
        self.assertIn("License dex gate OK", src)
        self.assertIn("BASE_APK_URL", src)

    def test_license_reset_covers_every_feature(self):
        src = native_text()
        arrays = slice_between(src, "ValueHook<bool>* const kBoolFeatures[]", "g_SubStatMax,")
        for name in FEATURES:
            with self.subTest(feature=name):
                self.assertIn(f"&{name}", arrays, f"{name} missing from reset arrays")
        disable = extract_function(src, "DisableLicensedFeatures")
        self.assertIn("kBoolFeatures", disable)
        self.assertIn("kFloatFeatures", disable)
        self.assertIn("g_WinFired", disable)
        self.assertIn("RestoreAntiCheatBypassLocked", disable,
                      "license loss must restore the anti-cheat hex patches")

    def test_anticheat_bypass_license_gated_no_ui(self):
        """Always-on means: applied on license valid (state handler +
        hack_thread), never exposed as a toggle row."""
        src = native_text()
        state = slice_between(
            src,
            "Java_com_aide_imgui_ImGuiGLSurfaceView_nativeLicenseState",
            "env->ReleaseStringUTFChars(message, chars);",
        )
        self.assertIn("ApplyAntiCheatBypassLocked", state,
                      "license-valid path must (re)apply the bypass")
        thread = slice_between(src, "void* hack_thread", "g_PatchesReady = true;")
        self.assertIn("ApplyAntiCheatBypassLocked", thread,
                      "hack_thread must apply the bypass once mappings are ready")
        self.assertNotRegex(src, r'(Bool|Float)HookControl\("Anti',
                            "bypass must not get a toggle row")
        self.assertIn('ImGui::Text("Anti-cheat bypass: %s"', src,
                      "Status page should show bypass diagnostics")

    def test_hack_tool_master_switch_touches_every_feature(self):
        src = native_text()
        hack_page = slice_between(src, "g_SelectedPage == 4", "ImGui::EndChild();")
        self.assertIn("kBoolFeatures", hack_page)
        self.assertIn("kFloatFeatures", hack_page)


# ---------------------------------------------------------------------------
# 4. Hook harness: compile extracted bodies + assert behaviour
# ---------------------------------------------------------------------------
class HookHarness(unittest.TestCase):
    """Compiles the real hook bodies with mocked trampolines."""

    PRELUDE = r"""
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

// ---- environment stubs -----------------------------------------------------
static bool IsExecutableTarget(uintptr_t, size_t) { return true; }
static int g_StubAddCalls = 0;
static int g_StubAddValue = 0;
static int g_StubAddReason = 0;
static void StubAdd(void*, int v, int r) { g_StubAddCalls++; g_StubAddValue = v; g_StubAddReason = r; }
static void* StubParse(int, const void*) { static long long box = 0x5150; return &box; }
static void StubCtor(void* self, double, const void*) {
    static long long fakeStr = 0x504E;               // stands in for "0" v-string
    long long v = (long long)&fakeStr;
    std::memcpy(self, &v, 8);
}
static uintptr_t getAbsoluteAddress(const char*, uintptr_t rva) {
    if (rva == 0x23A22A8) return (uintptr_t)&StubAdd;
    if (rva == 0x23ADB20) return (uintptr_t)&StubParse;
    if (rva == 0x239A8EC) return (uintptr_t)&StubCtor;
    return 0;
}
static bool g_LicenseValid = true;
static int g_RestoreCalls = 0;
static void RestoreAntiCheatBypassLocked() { g_RestoreCalls++; }

"""

    def _extract(self, src: str, name: str) -> str:
        return extract_function(src, name) + "\n\n"

    def _build_source(self) -> str:
        src = native_text()
        out = [self.PRELUDE]
        # ValueHook template (end on the ctor line - `original{nullptr};` also
        # contains the `};` substring, so a plain `};` marker truncates it)
        out.append(slice_between(
            src,
            "template <typename T> struct ValueHook {",
            "explicit ValueHook(T initial) : value(initial) {}",
        ) + "\n};\n\n")
        # Globals: probes + features + captures + offsets + DmgResult
        out.append(slice_between(
            src, "ValueHook<bool> g_RecvDmgProbe(false);", "float physicsHpLoss;"
        ) + "\n};\n\n")
        # Helpers
        for fn in (
            "GetPtr", "ReadI32", "WriteI32", "WriteF32", "WritePtr",
            "MakeProtectedInt", "MakeProtectedDoubleZero",
        ):
            out.append(self._extract(src, fn))
        # Feature reset arrays
        out.append(slice_between(
            src, "ValueHook<bool>* const kBoolFeatures[]", "g_SubStatMax,"
        ) + "\n};\n\n")
        # Behaviour under test
        for fn in (
            "IsOffensiveStatType", "ScaleStatsValue", "DrainMetaActions",
            "HookReceiveDamage", "HookCalculate", "HookFindTarget",
            "HookIsCastable", "HookBakeFloatValue", "HookFinishSetup",
            "HookAddPlayTime", "HookAddPlayTimeUser", "HookIsCompletedStar",
            "HookSetCompletedStar", "HookCharAvailable", "HookHasUnlocked",
            "HookSocketType", "HookSphereRarity", "RarityCapImpl",
            "HookAscendCapDifficulty", "HookGetUpgradeCost", "HookGetPrice",
            "HookConsumeValue", "HookGetGachaData", "HookRandomPick",
            "HookLevelUpCount", "LevelCapImpl", "HookLevelCapDifficulty",
            "HookBannedExecute", "HookSpawnHandler", "DisableLicensedFeatures",
        ):
            out.append(self._extract(src, fn))
        return "".join(out)

    MAIN = r"""
// ---- mocks -----------------------------------------------------------------
static int g_RecvCalls = 0;
static void MockRecv(void*, void*, const void*) { g_RecvCalls++; }

static int g_CalcCalls = 0;
static float g_CalcPowerScale = 0.f;
static int g_CalcRole = 0;
static DmgResult MockCalc(int, int, float ps, float, void*, void*, float, int role,
                          bool, bool, int, void*, bool, void*, int, const void*) {
    g_CalcCalls++; g_CalcPowerScale = ps; g_CalcRole = role;
    return DmgResult{};
}

static int g_FindCalls = 0;
static void* MockFind(void*, void*, void*, void*, int, int, int, int, bool, bool, const void*) {
    g_FindCalls++;
    return (void*)0xF1D;
}

static int g_CastCalls = 0;
static bool g_CastResult = false;
static bool MockCast(void*, const void*) { g_CastCalls++; return g_CastResult; }

static int g_BakeCalls = 0;
static float g_BakeResult = 1.5f;
static float MockBake(void*, const void*) { g_BakeCalls++; return g_BakeResult; }

static int g_WinCalls = 0;
static void* g_WinArg = nullptr;
static void MockWin(void* self, const void*) { g_WinCalls++; g_WinArg = self; }

static int g_CapCalls = 0;
static void* MockCap(void*, void*, const void*) { g_CapCalls++; return nullptr; }
static void* MockPrice(void*, int, const void*) { return nullptr; }
static int MockRarity(void*, const void*) { return 1; }

static int g_StarSetCalls = 0;
static int g_StarSetIdx[4];
static void MockStarSet(void*, int idx, const void*) {
    if (g_StarSetCalls < 4) g_StarSetIdx[g_StarSetCalls] = idx;
    g_StarSetCalls++;
}

static int g_StarQueryCalls = 0;
static bool MockStarQuery(void*, int, const void*) { g_StarQueryCalls++; return false; }

static int g_UpCostCalls = 0;
static int MockUpCost(void*, const void*) { g_UpCostCalls++; return 55; }

static int g_LvlCountCalls = 0;
static int MockLvlCount(void*, void*, void*, const void*) { g_LvlCountCalls++; return 10; }

static int g_PickCalls = 0;
static void* MockPick(void*, const void*) { g_PickCalls++; return (void*)0x99; }

static int g_BannedCalls = 0;
static void MockBanned(void*, const void*) { g_BannedCalls++; }

static int g_SpawnOrigCalls = 0;
static void MockSpawn(void*, void*, const void*) { g_SpawnOrigCalls++; }

#define CHECK(cond) do { if (!(cond)) { \
    std::printf("FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

int main() {
    // ---- God Mode: foreign damage dropped, own damage kept ------------------
    {
        g_GodMode.enabled.store(true);
        g_LocalEntityId.store(7);
        g_GodSkips.store(0);
        g_RecvDmgProbe.original.store((void*)&MockRecv);
        unsigned char dmg[0x40] = {0};
        int caster = 5;
        std::memcpy(dmg + 0x28, &caster, 4);       // DamageFromAttack.casterId
        HookReceiveDamage(nullptr, dmg, nullptr);
        CHECK(g_RecvCalls == 0);
        CHECK(g_GodSkips.load() == 1);
        caster = 7;                                 // own hit -> passes through
        std::memcpy(dmg + 0x28, &caster, 4);
        HookReceiveDamage(nullptr, dmg, nullptr);
        CHECK(g_RecvCalls == 1);
        g_LocalEntityId.store(0);                   // no capture yet -> passthrough
        HookReceiveDamage(nullptr, dmg, nullptr);
        CHECK(g_RecvCalls == 2);
        g_GodMode.enabled.store(false);
        HookReceiveDamage(nullptr, dmg, nullptr);
        CHECK(g_RecvCalls == 3);
    }
    // ---- High Damage: scale enemies only -----------------------------------
    {
        g_HighDmg.enabled.store(true);
        g_HighDmg.value.store(3.0f);
        g_CalcProbe.original.store((void*)&MockCalc);
        HookCalculate(0, 0, 1.0f, 1.0f, nullptr, nullptr, 1.0f, 3, false, false,
                      0, nullptr, false, nullptr, 0, nullptr);
        CHECK(g_CalcPowerScale == 3.0f && g_CalcRole == 3);
        HookCalculate(0, 0, 1.0f, 1.0f, nullptr, nullptr, 1.0f, 2, false, false,
                      0, nullptr, false, nullptr, 0, nullptr);
        CHECK(g_CalcPowerScale == 1.0f && g_CalcRole == 2);   // Hero untouched
        g_HighDmg.enabled.store(false);
    }
    // ---- Invisible / No Cooldown ------------------------------------------
    {
        g_FindProbe.original.store((void*)&MockFind);
        CHECK(HookFindTarget(nullptr, nullptr, nullptr, nullptr, 0, 0, 0, 0,
                             false, false, nullptr) == (void*)0xF1D);
        g_Invisible.enabled.store(true);
        CHECK(HookFindTarget(nullptr, nullptr, nullptr, nullptr, 0, 0, 0, 0,
                             false, false, nullptr) == nullptr);
        CHECK(g_FindCalls == 1);
        g_Invisible.enabled.store(false);

        g_CastableProbe.original.store((void*)&MockCast);
        g_CastResult = false;
        CHECK(HookIsCastable(nullptr, nullptr) == false);
        g_NoCooldown.enabled.store(true);
        CHECK(HookIsCastable(nullptr, nullptr) == true);
        CHECK(g_CastCalls == 1);                      // original skipped
        g_NoCooldown.enabled.store(false);
    }
    // ---- Stats scaling -----------------------------------------------------
    {
        g_BakeFloatProbe.original.store((void*)&MockBake);
        unsigned char stats[0x20] = {0};
        int type = 27;                                // StatsType.AtkSpeed
        std::memcpy(stats + 0x10, &type, 4);
        g_AtkSpeed.enabled.store(true);
        g_AtkSpeed.value.store(4.0f);
        CHECK(HookBakeFloatValue(stats, nullptr) == 1.5f * 4.0f);
        type = 1;                                     // RawAtk -> Stat Scale
        std::memcpy(stats + 0x10, &type, 4);
        g_AtkSpeed.enabled.store(false);
        g_StatScale.enabled.store(true);
        g_StatScale.value.store(2.0f);
        CHECK(HookBakeFloatValue(stats, nullptr) == 1.5f * 2.0f);
        type = 3;                                     // non-offensive -> untouched
        std::memcpy(stats + 0x10, &type, 4);
        CHECK(HookBakeFloatValue(stats, nullptr) == 1.5f);
        g_StatScale.enabled.store(false);
    }
    // ---- Drain: level / playtime / keys / win ------------------------------
    {
        g_LicenseValid = false;
        unsigned char mcd[0x100] = {0};
        g_MainData.store(mcd);
        g_MaxLevel.enabled.store(true);
        g_MaxLevel.value.store(88.5f);
        DrainMetaActions();
        float lv = 0; std::memcpy(&lv, mcd + 0x10, 4);
        CHECK(lv == 0.0f);                            // license off -> no write
        g_LicenseValid = true;
        DrainMetaActions();
        std::memcpy(&lv, mcd + 0x10, 4);
        CHECK(lv == 88.5f);

        g_Playtime.enabled.store(true);
        g_Playtime.value.store(1234.0f);
        DrainMetaActions();
        int pt = 0; std::memcpy(&pt, mcd + 0x7C, 4);
        CHECK(pt == 1234);

        unsigned char keys[0x30] = {0};
        int maxKey = 9;
        std::memcpy(keys + 0x14, &maxKey, 4);
        unsigned char* kptr = keys;
        std::memcpy(mcd + 0x80, &kptr, 8);
        g_UnlimKeys.enabled.store(true);
        DrainMetaActions();
        float cur = 0; std::memcpy(&cur, keys + 0x18, 4);
        CHECK(cur == 9.0f);

        unsigned char sys[8] = {0};
        g_GoNextSystem.store(sys);
        g_WinProbe.original.store((void*)&MockWin);
        g_InstantWin.enabled.store(true);
        DrainMetaActions();
        CHECK(g_WinCalls == 1 && g_WinArg == sys && g_WinFired.load() == 1);
        DrainMetaActions();                           // one-shot: not repeated
        CHECK(g_WinCalls == 1);
        g_InstantWin.enabled.store(false);
        DrainMetaActions();
        CHECK(g_WinFired.load() == 0);
        g_MaxLevel.enabled.store(false);
        g_Playtime.enabled.store(false);
        g_UnlimKeys.enabled.store(false);
    }
    // ---- Stars / caps / cost ----------------------------------------------
    {
        g_StarsSetProbe.original.store((void*)&MockStarSet);
        g_StarsQProbe.original.store((void*)&MockStarQuery);
        g_Stars3.enabled.store(true);
        g_StarSetCalls = 0;
        HookSetCompletedStar(nullptr, 1, nullptr);
        CHECK(g_StarSetCalls == 3);
        CHECK(g_StarSetIdx[0] == 0 && g_StarSetIdx[1] == 1 && g_StarSetIdx[2] == 2);
        CHECK(HookIsCompletedStar(nullptr, 2, nullptr) == true);
        CHECK(g_StarQueryCalls == 0);                 // original skipped
        g_Stars3.enabled.store(false);
        HookSetCompletedStar(nullptr, 1, nullptr);
        CHECK(g_StarSetCalls == 4 && g_StarSetIdx[3] == 1);

        g_UpCostProbe.original.store((void*)&MockUpCost);
        CHECK(HookGetUpgradeCost(nullptr, nullptr) == 55);
        g_FreeAncient.enabled.store(true);
        CHECK(HookGetUpgradeCost(nullptr, nullptr) == 0);
        g_FreeAncient.enabled.store(false);

        g_LevelUpCountProbe.original.store((void*)&MockLvlCount);
        CHECK(HookLevelUpCount(nullptr, nullptr, nullptr, nullptr) == 10);
        g_MaxSetLevel.enabled.store(true);
        CHECK(HookLevelUpCount(nullptr, nullptr, nullptr, nullptr) == 999);
        g_MaxSetLevel.enabled.store(false);

        g_CapDProbe.original.store((void*)&MockCap);
        CHECK(HookLevelCapDifficulty(nullptr, nullptr, nullptr) == nullptr);
        g_MaxSetLevel.enabled.store(true);
        CHECK(HookLevelCapDifficulty(nullptr, nullptr, nullptr) == StubParse(999, nullptr));
        g_MaxSetLevel.enabled.store(false);

        g_AscendCapDProbe.original.store((void*)&MockCap);
        g_AutoAscended.enabled.store(true);
        CHECK(HookAscendCapDifficulty(nullptr, nullptr, nullptr) == 6);  // Ultimate
        g_AutoAscended.enabled.store(false);
    }
    // ---- ConsumeValue refunds ---------------------------------------------
    {
        g_ConsumeProbe.original.store((void*)&MockSpawn);   // void(void*,int,int,void**,m)
        g_StubAddCalls = 0;
        unsigned char rd[8] = {0};
        g_TicketData.store(rd);
        // license off -> no refund even when gated
        g_LicenseValid = false;
        g_UnlimTickets.enabled.store(true);
        // original trampoline above has wrong signature but is never reached
        // with args we care about; call the hook body directly:
        // (hook calls original first - point it at a compatible no-op instead)
        g_ConsumeProbe.original.store(nullptr);
        HookConsumeValue(rd, 50, 0, nullptr, nullptr);
        CHECK(g_StubAddCalls == 0);
        g_LicenseValid = true;
        HookConsumeValue(rd, 50, 0, nullptr, nullptr);
        CHECK(g_StubAddCalls == 1 && g_StubAddValue == 50 && g_StubAddReason == 4);
        // non-matching resource with ticket gate only -> no refund
        unsigned char other[8] = {0};
        HookConsumeValue(other, 25, 0, nullptr, nullptr);
        CHECK(g_StubAddCalls == 1);
        // opal gate through UserData + 0x80
        g_UnlimTickets.enabled.store(false);
        g_FreeOpals.enabled.store(true);
        unsigned char ud[0x90] = {0};
        unsigned char* rdp = rd;
        std::memcpy(ud + 0x80, &rdp, 8);
        g_UserData.store(ud);
        HookConsumeValue(rd, 7, 0, nullptr, nullptr);
        CHECK(g_StubAddCalls == 2 && g_StubAddValue == 7);
        // free toggles refund everything
        g_FreeOpals.enabled.store(false);
        g_FreeAncient.enabled.store(true);
        HookConsumeValue(other, 3, 0, nullptr, nullptr);
        CHECK(g_StubAddCalls == 3 && g_StubAddValue == 3);
        g_FreeAncient.enabled.store(false);
        // non-positive value never refunded
        HookConsumeValue(other, -5, 0, nullptr, nullptr);
        CHECK(g_StubAddCalls == 3);
    }
    // ---- RandomPick: index / rarity / legacy layout ------------------------
    {
        g_RandomPickProbe.original.store((void*)&MockPick);
        void* e0 = (void*)0xA0; void* e1 = (void*)0xA1; void* e2 = (void*)0xA2;
        unsigned char arr[0x40] = {0};
        std::memcpy(arr + 0x18, &e0, 8);
        std::memcpy(arr + 0x20, &e1, 8);
        std::memcpy(arr + 0x28, &e2, 8);
        unsigned char list[0x28] = {0};
        int size = 3;
        unsigned char* arrp = arr;
        std::memcpy(list + 0x10, &arrp, 8);
        std::memcpy(list + 0x18, &size, 4);
        // both off -> original
        CHECK(HookRandomPick(list, nullptr) == (void*)0x99);
        CHECK(g_PickCalls == 1);
        g_GachaPick.enabled.store(true);
        g_GachaPick.value.store(1.0f);
        CHECK(HookRandomPick(list, nullptr) == e1);
        g_GachaPick.value.store(99.0f);               // clamped to last
        CHECK(HookRandomPick(list, nullptr) == e2);
        g_GachaPick.enabled.store(false);
        g_AllRarities.enabled.store(true);
        CHECK(HookRandomPick(list, nullptr) == e2);
        g_AllRarities.enabled.store(false);
        // legacy layout: null bounds at +0x18, elements from +0x20
        unsigned char arr2[0x40] = {0};
        std::memcpy(arr2 + 0x20, &e0, 8);
        std::memcpy(arr2 + 0x28, &e1, 8);
        std::memcpy(arr2 + 0x30, &e2, 8);
        unsigned char* arr2p = arr2;
        std::memcpy(list + 0x10, &arr2p, 8);
        g_AllRarities.enabled.store(true);
        CHECK(HookRandomPick(list, nullptr) == e2);
        g_GachaPick.enabled.store(true);
        g_GachaPick.value.store(1.0f);
        CHECK(HookRandomPick(list, nullptr) == e1);
        g_GachaPick.enabled.store(false);
        g_AllRarities.enabled.store(false);
        // empty list -> original
        size = 0;
        std::memcpy(list + 0x18, &size, 4);
        CHECK(HookRandomPick(list, nullptr) == (void*)0x99);
    }
    // ---- Spawn capture + ban/unlock shortcuts ------------------------------
    {
        g_SpawnProbe.original.store((void*)&MockSpawn);
        unsigned char args[0x40] = {0};
        unsigned char entity[0x20] = {0};
        unsigned char basic[8] = {1};
        int id = 42;
        std::memcpy(entity + 0x10, &id, 4);
        unsigned char* ep = entity;
        unsigned char* bp = basic;
        std::memcpy(args + 0x18, &ep, 8);
        std::memcpy(args + 0x28, &bp, 8);
        g_LocalEntityId.store(0);
        g_HasLocalId.store(false);
        HookSpawnHandler(nullptr, args, nullptr);
        CHECK(g_SpawnOrigCalls >= 1);
        CHECK(g_LocalEntityId.load() == 42 && g_HasLocalId.load());
        // no basic stats (mob) -> capture unchanged
        id = 99;
        std::memcpy(entity + 0x10, &id, 4);
        void* noBasic = nullptr;
        std::memcpy(args + 0x28, &noBasic, 8);
        HookSpawnHandler(nullptr, args, nullptr);
        CHECK(g_LocalEntityId.load() == 42);

        g_BannedProbe.original.store((void*)&MockBanned);
        HookBannedExecute(nullptr, nullptr);
        CHECK(g_BannedCalls == 1);                    // toggle off -> original runs
        g_Unbanned.enabled.store(true);
        HookBannedExecute(nullptr, nullptr);
        CHECK(g_BannedCalls == 1);                    // toggle on -> skipped
        g_Unbanned.enabled.store(false);

        g_HasUnlockedProbe.original.store((void*)&MockCast);
        g_CastResult = false;
        CHECK(HookHasUnlocked(nullptr, 3, nullptr) == false);
        g_CoreMenu.enabled.store(true);
        CHECK(HookHasUnlocked(nullptr, 3, nullptr) == true);
        g_CoreMenu.enabled.store(false);

        g_SphereRarityProbe.original.store((void*)&MockRarity);
        CHECK(HookSphereRarity(nullptr, nullptr) == 1);   // original path
        g_OrbMax.enabled.store(true);
        CHECK(HookSphereRarity(nullptr, nullptr) == 6);   // Rarity.Ultimate
        g_OrbMax.enabled.store(false);
    }
    // ---- GetPrice zero / license reset -------------------------------------
    {
        g_GetPriceProbe.original.store((void*)&MockPrice);
        CHECK(HookGetPrice(nullptr, 0, nullptr) == nullptr);
        g_FreeSet.enabled.store(true);
        void* zero = HookGetPrice(nullptr, 0, nullptr);
        CHECK(zero != nullptr);                       // ProtectedDouble 0 built
        g_FreeSet.enabled.store(false);

        for (auto* f : kBoolFeatures) f->enabled.store(true);
        for (auto* f : kFloatFeatures) f->enabled.store(true);
        DisableLicensedFeatures();
        for (auto* f : kBoolFeatures) CHECK(!f->enabled.load());
        for (auto* f : kFloatFeatures) CHECK(!f->enabled.load());
        CHECK(g_WinFired.load() == 0);
        CHECK(g_RestoreCalls >= 1);   // license loss restores the hex patches too
    }
    std::printf("harness OK\n");
    return 0;
}
"""

    def test_extracted_hooks_compile_and_behave(self):
        source = self._build_source() + self.MAIN
        with tempfile.TemporaryDirectory() as td:
            cpp = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            cpp.write_text(source, encoding="utf-8")
            compile_result = subprocess.run(
                ["g++", "-std=c++17", "-O0", "-w", str(cpp), "-o", str(exe)],
                capture_output=True, text=True,
            )
            if compile_result.returncode != 0:
                self.fail("harness compile failed:\n" + compile_result.stderr[-6000:])
            run_result = subprocess.run(
                [str(exe)], capture_output=True, text=True, timeout=60
            )
            self.assertEqual(run_result.returncode, 0, run_result.stdout + run_result.stderr)
            self.assertIn("harness OK", run_result.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
