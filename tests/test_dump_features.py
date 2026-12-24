"""Validate Stumble Guys targets, menu labels and license wiring against dump.cs.

Every hooked RVA in native_imgui.cpp must resolve to exactly one method in
dump.cs with the expected class and signature and a gap of at least 16 bytes
to the next method; the menu must expose the Stumble Guys feature set (no
Tank Stars leftovers); and the license material must be wired through the
native getter without any dex literal.
"""
import pathlib
import re
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

# (class, signature, rva-hex) - verified one-line matches in dump.cs.
TARGETS = [
    ('GameManager', 'private void OnGameplayStateChanged(EventOnGameplayStateChanged e)',
     '3130898'),
    ('MovementSystem', 'public override void Update(Frame f, ref MovementFilter filter)',
     '4A49270'),
    ('FallGirlPlayerData', 'public void SetGameState(PlayerGameState gameState, Frame frame)',
     '4B6CAC8'),
    ('FallGirlPlayerData', 'public bool IsPlaying()', '4B6CB18'),
    ('MovementSystem',
     'public static bool ShouldUseAiMovement(FallGirlPlayerData* fallGirlPlayerData)',
     '4A4BB70'),
    ('GameTargetManager', 'public void EliminatePlayer(PlayerRef playerRef)', '3133B34'),
]

# Every flag DisableLicensedFeatures must reset (UI states + queue): losing
# the license must leave no cheat behind.
LICENSE_RESET_FLAGS = [
    'g_MoveSpeed', 'g_NoStun', 'g_Godmode', 'g_JumpHeight', 'g_InfinityJump',
    'g_LowGravity', 'g_Fly', 'g_DashBoost', 'g_SlowFall',
]


class DumpTargetsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lines = (ROOT / 'dump.cs').read_text(encoding='utf-8', errors='replace').splitlines()
        cls.native = (ROOT / 'app/src/main/jni/native_imgui.cpp').read_text(encoding='utf-8')
        cls.classes = []
        current = ''
        for line in cls.lines:
            match = re.search(r'\b(?:class|struct|interface|enum)\s+(\w+)', line)
            if match and 'TypeDefIndex:' in line:
                current = match.group(1)
            cls.classes.append(current)
        cls.rvas = sorted(
            int(m.group(1), 16)
            for m in (re.search(r'RVA: (0x[0-9A-Fa-f]+) ', l) for l in cls.lines)
            if m
        )

    def test_targets_match_exactly_one_line_with_expected_class(self):
        for cls_name, signature, rva in TARGETS:
            with self.subTest(signature=signature):
                matches = [
                    i for i, line in enumerate(self.lines)
                    if signature in line and i > 0 and f'RVA: 0x{rva} ' in self.lines[i - 1]
                ]
                self.assertEqual(len(matches), 1,
                                 f'{signature} @ 0x{rva}: {len(matches)} matches')
                self.assertEqual(self.classes[matches[0]], cls_name)
                # The RVA must be referenced by native_imgui.cpp.
                self.assertIn(f'0x{rva}', self.native)

    def test_every_native_rva_exists_in_dump(self):
        """Anti-fabrication: any hex RVA used for hooks or direct calls
        must exist in dump.cs."""
        used = set()
        for pattern in (
            r'InstallValueHook\([^,]+,\s*(0x[0-9A-Fa-f]+)',
            r'getAbsoluteAddress\("libil2cpp\.so",\s*(0x[0-9A-Fa-f]+)\)',
        ):
            used.update(re.findall(pattern, self.native))
        self.assertTrue(used, 'no RVAs found in native_imgui.cpp')
        dump_rvas = {f'0x{r:0X}' for r in self.rvas} | {f'0x{r:0x}' for r in self.rvas}
        for rva in sorted(used):
            with self.subTest(rva=rva):
                self.assertIn(rva, dump_rvas, f'{rva} not present in dump.cs')

    def test_hook_gaps_at_least_16_bytes(self):
        """Inline hooks relocate the prologue; a target whose next method
        starts < 16 bytes away would be clobbered."""
        hook_rvas = [int(r, 16) for r in
                     re.findall(r'InstallValueHook\([^,]+,\s*(0x[0-9A-Fa-f]+)', self.native)]
        self.assertGreaterEqual(len(hook_rvas), 5, 'expected the 5 Stumble Guys hooks')
        self.assertEqual(len(set(hook_rvas)), len(hook_rvas), 'duplicate hook RVA')
        for rva in hook_rvas:
            with self.subTest(rva=hex(rva)):
                self.assertIn(rva, self.rvas, f'{hex(rva)} not in dump.cs')
                later = [r for r in self.rvas if r > rva]
                self.assertTrue(later, f'{hex(rva)} is the last RVA in dump')
                gap = later[0] - rva
                self.assertGreaterEqual(
                    gap, 16,
                    f'{hex(rva)} gap {gap} < 16 - hook would clobber the next prolog')

    def test_fallgirl_offsets_documented(self):
        """Field offsets are not RVAs: the mobility sync writes FallGirl
        component fields (MaxSpeed 0x118, Invincible 0x5C, stun fields) and
        reads MovementFilter.fg at 0x20 - every offset is cited to its dump
        line, and FP/QBoolean sizes come from the dump structs themselves."""
        for const in ('kFallGirlMaxSpeedOffset = 0x118',
                      'kFallGirlSpeedMultiplierOffset = 0x140',
                      'kFallGirlMaxSpeedMultiplierOffset = 0x120',
                      'kFallGirlAccelerationOffset = 0xC0',
                      'kFallGirlJumpImpulseOffset = 0x100',
                      'kFallGirlJumpTimerOffset = 0x108',
                      'kFallGirlCoyoteFrameOffset = 0x8',
                      'kFallGirlDashPowerOffset = 0xD8',
                      'kFallGirlAllowDashOffset = 0x48',
                      'kFallGirlCanDashOffset = 0x4C',
                      'kFallGirlInvincibleOffset = 0x5C',
                      'kFallGirlStunEffectActiveOffset = 0x90',
                      'kFallGirlStunnedOffset = 0x94',
                      'kFallGirlStunEffectTimerOffset = 0x158',
                      'kFallGirlStunTimerOffset = 0x160',
                      'kFilterBodyOffset = 0x10',
                      'kFilterFallGirlOffset = 0x20',
                      'kBodyGravityScaleOffset = 0x10',
                      'kBodyVelocityYOffset = 0x90'):
            self.assertIn(const, self.native, f'missing offset constant {const}')
        for citation in ('dump.cs:294305', 'dump.cs:294286', 'dump.cs:294334',
                         'dump.cs:294333', 'dump.cs:294328', 'dump.cs:294330',
                         'dump.cs:294298', 'dump.cs:294299', 'dump.cs:294267',
                         'dump.cs:294271', 'dump.cs:294259', 'dump.cs:294262',
                         'dump.cs:294323', 'dump.cs:294306', 'dump.cs:294258',
                         'dump.cs:806537', 'dump.cs:806548', 'dump.cs:806524',
                         'dump.cs:1005828', 'dump.cs:333316', 'dump.cs:333321',
                         'dump.cs:333323', 'dump.cs:1006008', 'dump.cs:807838',
                         'dump.cs:802698', 'dump.cs:802701'):
            self.assertIn(citation, self.native, f'missing citation {citation}')
        # Dump ground truth for the cited offsets.
        self.assertTrue(any('public FP MaxSpeed; // 0x118' in l for l in self.lines))
        self.assertTrue(any('public QBoolean Invincible; // 0x5C' in l for l in self.lines))
        self.assertTrue(any('public QBoolean Stunned; // 0x94' in l for l in self.lines))
        self.assertTrue(any('public FP StunTimer; // 0x160' in l for l in self.lines))
        self.assertIn('SIZE = 8', self.lines[1006007])   # dump.cs:1006008 FP
        self.assertIn('SIZE = 4', self.lines[807837])    # dump.cs:807838 QBoolean
        self.assertTrue(any('public FP JumpImpulse; // 0x100' in l for l in self.lines))
        self.assertTrue(any('public int CoyoteFrame; // 0x8' in l for l in self.lines))
        self.assertTrue(any('public FP DashPower; // 0xD8' in l for l in self.lines))
        self.assertTrue(any('internal int _gravityScaleRawInt; // 0x10' in l
                            for l in self.lines))
        self.assertTrue(any('public FPVector3 Velocity; // 0x88' in l for l in self.lines))
        self.assertTrue(any('public FP Y; // 0x8' in l for l in self.lines))

    def test_install_retry_and_availability_recompute(self):
        """Hook installs can fail transiently during game boot (mmap, mprotect,
        unreadable maps) and CustomHook's near-veneer choice varies per launch.
        Every failure must be queued, retried, and re-chained via
        FinalizeAvailability (raw `installed` flag, not the chained
        `available`)."""
        self.assertIn('g_InstallRetries', self.native)
        self.assertIn('bool installed = false', self.native)
        self.assertIn('FinalizeAvailability()', self.native)
        self.assertIn('all deferred installs completed', self.native)
        # Sentinel: the first pass waits until the highest hooked RVA is executable.
        self.assertIn('IsExecutableTarget(top, 20)', self.native)
        self.assertIn('0x4B6CB18', self.native)
        # The chain is recomputed from raw install results (idempotent).
        match = re.search(r'void FinalizeAvailability\(\) \{(.*?)\n\}', self.native, re.S)
        self.assertIsNotNone(match, 'FinalizeAvailability not found')
        body = match.group(1)
        self.assertIn('const bool stateChain = g_StateProbe.installed;', body)
        self.assertIn('g_MoveSpeed.available = stateChain && g_MovementProbe.installed;', body)
        self.assertIn('g_NoStun.available = g_MoveSpeed.available;', body)
        self.assertIn('g_Godmode.available = g_MoveSpeed.available;', body)
        # Retry loop must run after the first pass and re-chain every round.
        retry_at = self.native.find('for (int round = 0; round < 20')
        self.assertNotEqual(retry_at, -1, 'retry loop missing')
        rechain_at = self.native.find('FinalizeAvailability();', retry_at)
        self.assertNotEqual(rechain_at, -1, 'retry loop must re-chain availability')
        # The new game uses hooks only - no constant-return patches remain.
        self.assertNotIn('RetryPatch(', self.native)
        self.assertNotIn('MakePatch(', self.native)


class MenuTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.native = (ROOT / 'app/src/main/jni/native_imgui.cpp').read_text(encoding='utf-8')

    def test_pages_present(self):
        for page in ('Player', 'Round', 'Match', 'Economy', 'Misc'):
            self.assertIn(f'"{page}"', self.native)

    def test_feature_labels_present(self):
        labels = [
            'Move Speed', 'Jump Height', 'Infinity Jump', 'Low Gravity',
            'Fly', 'Dash Boost', 'Slow Fall', 'No Stun', 'Godmode',
            'Eliminate Opponents', 'Instant Qualify',
        ]
        for label in labels:
            self.assertIn(f'"{label}"', self.native)

    def test_round_actions(self):
        """Round page: eliminate opponents through GameTargetManager.
        EliminatePlayer (0x3133B34, dump.cs:41910) and instant qualify
        through FallGirlPlayerData.SetGameState (0x4B6CAC8, dump.cs:294499,
        PlayerGameState.Winner = 1 at dump.cs:277576). GameManager captures
        _gameTargetManager (dump.cs:41643, offset 0x68) and the local player
        through GameTargetManager._localUsers (dump.cs:41810, offset 0x20)."""
        for rva in ('0x3133B34', '0x4B6CAC8'):
            self.assertIn(rva, self.native, f'missing round-action RVA {rva}')
        for citation in ('dump.cs:41910', 'dump.cs:41643', 'dump.cs:41810',
                         'dump.cs:306742', 'dump.cs:277576', 'dump.cs:808090',
                         'dump.cs:203577', 'dump.cs:294477', 'dump.cs:41670',
                         'dump.cs:294469'):
            self.assertIn(citation, self.native, f'missing citation {citation}')
        self.assertIn('EliminateOpponentsImpl', self.native)
        self.assertIn('InstantQualifyImpl', self.native)
        self.assertIn('g_EliminatePending', self.native)
        self.assertIn('g_QualifyPending', self.native)
        self.assertIn('DoEliminateOpponents', self.native)
        self.assertIn('DoInstantQualify', self.native)
        # Thread contract: buttons only queue; game code runs via
        # RunQueuedActions() on the game thread (render-thread calls crash).
        self.assertIn('RunQueuedActions', self.native)
        for detour in ('void HookGameplayState(', 'void HookMovementUpdate(',
                       'void HookSetGameState('):
            at = self.native.index(detour)
            body = self.native[at:at + 1400]
            self.assertIn('RunQueuedActions();', body,
                          f'{detour} must drain the queue on the game thread')
        run_at = self.native.index('void RunQueuedActions() {')
        run_body = self.native[run_at:run_at + 1400]
        self.assertIn('if (!g_LicenseValid) return;', run_body,
                      'license loss must drop queued presses')
        # License loss drops the queue (atomic clears, not .enabled).
        disable = self.native[self.native.index('void DisableLicensedFeatures()'):
                              self.native.index('void DisableLicensedFeatures()') + 1200]
        self.assertIn('g_EliminatePending.store(0', disable)
        self.assertIn('g_QualifyPending.store(0', disable)
        self.assertIn('g_EliminateFired.store(-1', disable)
        self.assertIn('g_QualifyFired.store(0', disable)

    def test_movement_sync(self):
        """Move Speed / No Stun / Godmode sync FallGirl component fields from
        MovementSystem.Update (0x4A49270, dump.cs:333352) gated to the local
        EntityRef captured via GameManager.OnGameplayStateChanged
        (0x3130898, dump.cs:41670). Capture probes: SetGameState 0x4B6CAC8,
        IsPlaying 0x4B6CB18, ShouldUseAiMovement 0x4A4BB70."""
        for rva in ('0x4A49270', '0x3130898', '0x4B6CAC8', '0x4B6CB18', '0x4A4BB70'):
            self.assertIn(rva, self.native, f'missing movement RVA {rva}')
        for citation in ('dump.cs:333352', 'dump.cs:41670', 'dump.cs:294499',
                         'dump.cs:294502', 'dump.cs:333403', 'dump.cs:276928'):
            self.assertIn(citation, self.native, f'missing citation {citation}')
        self.assertIn('SyncFallGirlFields', self.native)
        self.assertIn('SyncBodyFields', self.native)
        self.assertIn('SyncLocalFallGirl', self.native)
        self.assertIn('g_JumpHeight', self.native)
        self.assertIn('g_InfinityJump', self.native)
        self.assertIn('g_LowGravity', self.native)
        self.assertIn('g_Fly', self.native)
        self.assertIn('g_DashBoost', self.native)
        self.assertIn('g_SlowFall', self.native)
        self.assertIn('g_BodySync', self.native)
        self.assertIn('g_SyncGateHits', self.native)
        self.assertIn('g_LastFilterEntity', self.native)
        self.assertIn('Hooks installed', self.native)
        self.assertIn('dump.cs:802714', self.native)
        self.assertIn('g_LocalCaptured', self.native)
        self.assertIn('TryCaptureLocal', self.native)
        self.assertIn('CapturePlayerData', self.native)
        self.assertIn('ResetRoundCaptures', self.native)
        # Availability chain + license resets for the three toggles.
        self.assertIn('g_MoveSpeed.available = stateChain && g_MovementProbe.installed',
                      self.native)
        disable = self.native[self.native.index('void DisableLicensedFeatures()'):
                              self.native.index('void DisableLicensedFeatures()') + 1200]
        for flag in LICENSE_RESET_FLAGS:
            self.assertIn(f'{flag}.enabled = false', disable)

    def test_no_tankstars_leftovers(self):
        """The port must not keep any Tank Stars feature code or labels."""
        for stale in ('TankHealth', 'CheatProvider', 'TankEngine', 'Kill Enemies',
                      'Instant Win', 'Unlock Tanks', 'Give Cards', 'Infinite Fuel',
                      'Enemy Damage', 'Auto Aim', 'Free Chest', 'No Ads',
                      'hexPatches', 'isNoAds', 'HasFreshHealthCapture'):
            self.assertNotIn(stale, self.native, f'stale Tank Stars leftover: {stale}')

    def test_ui_labels_contain_no_rva_or_il2cpp_terms(self):
        # Only strings that reach the screen (control labels, buttons,
        # page/details arrays) are checked; log messages are developer-facing.
        label_args = re.findall(
            r'(?:FloatHookControl|IntHookControl|BoolHookControl|PatchCheckbox|'
            r'PatchGroupCheckbox|NavigationItem|ImGui::Button)\(\s*"([^"]*)"', self.native)
        arrays = []
        for arr in re.findall(r'(?:pages|details)\[\] = \{(.*?)\};', self.native, re.S):
            arrays.extend(re.findall(r'"([^"]*)"', arr))
        self.assertTrue(label_args, 'no control labels found')
        self.assertTrue(arrays, 'pages/details arrays not found')
        for label in label_args + arrays:
            with self.subTest(label=label):
                self.assertIsNone(
                    re.search(r'RVA|il2cpp|DWORD|MethodInfo', label, re.I),
                    f'UI label {label!r} exposes engine internals')


class LicenseWiringTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.native = (ROOT / 'app/src/main/jni/native_imgui.cpp').read_text(encoding='utf-8')
        cls.license_native = (ROOT / 'app/src/main/jni/LicenseNative.cpp').read_text(encoding='utf-8')
        cls.license_java = (ROOT / 'app/src/main/java/com/aide/imgui/LicenseClient.java').read_text(encoding='utf-8')
        cls.view_java = (ROOT / 'app/src/main/java/com/aide/imgui/ImGuiGLSurfaceView.java').read_text(encoding='utf-8')
        cls.manifest = (ROOT / 'app/src/main/AndroidManifest.xml').read_text(encoding='utf-8')
        cls.proguard = (ROOT / 'app/proguard-rules.pro').read_text(encoding='utf-8')
        cls.gradle = (ROOT / 'app/build.gradle').read_text(encoding='utf-8')

    def test_java_has_no_license_literals(self):
        # Strip comments first: only compiled literals matter for the dex gate.
        code = re.sub(r'//.*', '', self.license_java)
        for secret in ('http', 'MCowBQYDK2Vw', '/api/validate', 'tankstars',
                        'stumble-guys', 'xlooppanelid'):
            self.assertNotIn(secret, code, f'LicenseClient.java leaks {secret}')
        self.assertEqual(code.count('nativeLicenseConfig('), 4)

    def test_native_holds_obfuscated_material(self):
        self.assertIn('OBFUSCATE', self.license_native)
        self.assertIn('xlooppanelid.vercel.app/api/validate', self.license_native)
        self.assertIn('OBFUSCATE("stumble-guys")', self.license_native)
        self.assertIn('OBFUSCATE("0.1.0")', self.license_native)
        self.assertIn('MCowBQYDK2Vw', self.license_native)

    def test_register_natives_called_from_jni_onload(self):
        self.assertIn('RegisterLicenseNatives', self.license_native)
        self.assertIn('{"nativeLicenseConfig", "(I)Ljava/lang/String;"', self.license_native)
        match = re.search(r'JNI_OnLoad\(JavaVM\* vm, void\* reserved\) \{(.*?)\n\}', self.native, re.S)
        self.assertIsNotNone(match, 'JNI_OnLoad not found')
        self.assertIn('RegisterLicenseNatives(env)', match.group(1))
        # LicenseClient must not DECLARE a native method (it would be kept by
        # the native-methods keep rule and leak its class name into the dex).
        self.assertIsNone(
            re.search(r'(?m)^\s*(?:\w+\s+)*native\s+\w+\s*[\(;]', self.license_java),
            'LicenseClient declares a native method')
        self.assertIn('static native String nativeLicenseConfig', self.view_java)

    def test_key_autosave_and_transient_grace(self):
        # Auto-login: the accepted key is persisted and reused on initialize,
        # so a relaunch never asks for the key again.
        self.assertIn('PREF_KEY', self.license_java)
        self.assertIn('saveKey(value)', self.license_java)
        self.assertIn('getString(PREF_KEY, null)', self.license_java)
        # Transient failures (timeouts, refused connections, 5xx, 429) must
        # not end an authorized session; only a parsed server rejection may
        # deauthorize. This is what used to reset every feature flag on the
        # 5-minute refresh ("fitur kadang work kadang nggak").
        self.assertIn('responseParsed', self.license_java)
        self.assertIn('definitive', self.license_java)
        self.assertIn('refreshAt = now + RETRY_MS', self.license_java)
        self.assertIn('retryAt = now + RETRY_MS', self.license_java)

    def test_autosave_survives_relaunch(self):
        """Auto-save must be durable and self-healing: commit() (not the
        async apply) so a kill right after login cannot lose the key, a login
        tap during an in-flight auto-login is queued instead of dropped, and
        an auto-login rejected for infra reasons must not wipe the stored
        key (only key_expired or a user-typed rejection may)."""
        # Durable writes.
        self.assertIn('putString(PREF_KEY, value).commit()', self.license_java)
        self.assertIn('remove(PREF_KEY).commit()', self.license_java)
        # Queued login tap: never silently dropped while inFlight.
        self.assertIn('pendingLogin', self.license_java)
        self.assertIn('login queued behind in-flight request', self.license_java)
        self.assertIn('login queue flushed', self.license_java)
        # Storage key policy: forget only on expiry or user-typed rejection.
        self.assertIn('"key_expired".equals(reason)', self.license_java)
        self.assertIn('boolean forget = userTyped ||', self.license_java)
        # Auto-login marks the request (userTyped=false) and is observable in
        # logcat without ever logging key material.
        self.assertIn('startRequest(generation, saved, false)', self.license_java)
        self.assertIn('private static final String TAG = "VoidMod"', self.license_java)
        self.assertIn('auto-login: stored key found', self.license_java)
        self.assertNotRegex(
            self.license_java,
            r'Log\.[wi]\(TAG,[^;]*\+\s*(value|key|clean|queued|saved)\b',
            'logcat must never carry key material')

    def test_manifest_has_internet_but_no_launcher(self):
        self.assertIn('android.permission.INTERNET', self.manifest)
        self.assertNotIn('android.intent.category.LAUNCHER', self.manifest)
        self.assertNotIn('android.intent.action.MAIN', self.manifest)

    def test_proguard_rules(self):
        self.assertIn('-keepclasseswithmembernames class * { native <methods>; }', self.proguard)
        self.assertIn('-keep class net.i2p.crypto.eddsa', self.proguard)
        self.assertIn('-keep class com.aide.imgui.MainActivity', self.proguard)
        self.assertIn('public static void Start(android.content.Context);', self.proguard)
        self.assertIn("-repackageclasses 'o'", self.proguard)
        self.assertIn('-allowaccessmodification', self.proguard)

    def test_release_build_minified_and_signed_from_env(self):
        self.assertIn('minifyEnabled true', self.gradle)
        self.assertIn('shrinkResources true', self.gradle)
        self.assertIn('proguard-android-optimize.txt', self.gradle)
        self.assertIn('debuggable false', self.gradle)
        self.assertIn('KEYSTORE_BASE64', self.gradle)

    def test_disable_resets_every_flag(self):
        match = re.search(r'void DisableLicensedFeatures\(\) \{(.*?)\n\}', self.native, re.S)
        self.assertIsNotNone(match, 'DisableLicensedFeatures not found')
        body = match.group(1)
        for flag in LICENSE_RESET_FLAGS:
            self.assertIn(f'{flag}.enabled = false', body, f'{flag} not reset on license loss')
        self.assertIn('g_EliminatePending.store(0', body)
        self.assertIn('g_QualifyPending.store(0', body)

    def test_license_gate_wraps_feature_pages(self):
        # The feature pages must sit behind the g_LicenseValid branch.
        match = re.search(r'void RenderUI\(\) \{(.*)', self.native, re.S)
        self.assertIsNotNone(match)
        body = match.group(1)
        gate = body.find('if (!g_LicenseValid)')
        pages = body.find('g_SelectedPage == 0')
        self.assertNotEqual(gate, -1, 'license gate missing')
        self.assertNotEqual(pages, -1, 'feature pages missing')
        self.assertLess(gate, pages, 'feature pages must come after the license gate')
        # Lost license must call DisableLicensedFeatures (nativeLicenseState path).
        self.assertIn('DisableLicensedFeatures();', self.native)


def _extract_function(source, name):
    # Match the full definition: optional return type/qualifiers on the same
    # line, then the body up to the first column-0 closing brace.
    match = re.search(
        rf'^[^\n]*\b{re.escape(name)}\([^)]*\) \{{.*?\n\}}',
        source, re.M | re.S)
    if not match:
        raise AssertionError(f'function {name} not found')
    return match.group(0)


class HookHarnessTest(unittest.TestCase):
    """Compile the real hook bodies against mocks: the local gate must leave
    foreign entities untouched, captures must upsert/link, and the queue must
    drop on license loss."""

    @classmethod
    def setUpClass(cls):
        cls.native = (ROOT / 'app/src/main/jni/native_imgui.cpp').read_text(encoding='utf-8')

    PRELUDE = r'''
#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <algorithm>

template <typename T> struct ValueHook {
    std::atomic<void*> original{nullptr};
    std::atomic<bool> enabled{false};
    std::atomic<T> value;
    bool installed = false;
    bool available = false;
    explicit ValueHook(T initial) : value(initial) {}
};

bool g_LicenseValid = true;

// Feature toggles read by the extracted sync/queue bodies.
ValueHook<float> g_MoveSpeed(1.0f);
ValueHook<bool> g_NoStun(false);
ValueHook<bool> g_Godmode(false);
ValueHook<float> g_JumpHeight(1.0f);
ValueHook<bool> g_InfinityJump(false);
ValueHook<bool> g_LowGravity(false);
ValueHook<float> g_Fly(2.0f);
ValueHook<float> g_DashBoost(1.0f);
ValueHook<bool> g_SlowFall(false);

// Capture probes (tests store fake originals into .original).
ValueHook<bool> g_StateProbe(false);
ValueHook<bool> g_MovementProbe(false);
ValueHook<bool> g_SetStateProbe(false);
ValueHook<bool> g_IsPlayingProbe(false);
ValueHook<bool> g_AiMoveProbe(false);

// Round action queue.
std::atomic<int> g_EliminatePending{0};
std::atomic<int> g_QualifyPending{0};
std::atomic<int> g_EliminateFired{-1};
std::atomic<int> g_QualifyFired{0};

// Runtime captures.
std::atomic<void*> g_GameTargetManager{nullptr};
std::atomic<bool> g_LocalCaptured{false};
std::atomic<uint64_t> g_LocalEntity{0};
std::atomic<uint32_t> g_LocalPlayer{0};
std::atomic<void*> g_LocalData{nullptr};
std::atomic<void*> g_Frame{nullptr};
std::atomic<unsigned char> g_GameplayState{0};
std::atomic<int> g_SnapCount{0};
std::atomic<int> g_SyncGateHits{0};
std::atomic<int> g_SyncGateMisses{0};
std::atomic<uint64_t> g_LastFilterEntity{0};
struct PlayerSnap {
    std::atomic<void*> data{nullptr};
    std::atomic<uint32_t> player{0};
};
constexpr int kPlayerSnapCap = 32;
PlayerSnap g_PlayerSnaps[kPlayerSnapCap];
std::atomic<int> g_SnapCursor{0};

// Field offsets + pristine-state slot (mirror of the native declarations).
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
constexpr std::uintptr_t kFilterBodyOffset = 0x10;
constexpr std::uintptr_t kFilterFallGirlOffset = 0x20;
constexpr std::uintptr_t kBodyGravityScaleOffset = 0x10;
constexpr std::uintptr_t kBodyVelocityYOffset = 0x90;
constexpr long long kRawOne = 65536;
constexpr long long kSlowFallCapRaw = 65536;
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
    bool speedDirty = false;
    bool jumpHeightDirty = false;
    bool infinityDirty = false;
    bool dashDirty = false;
    bool stunDirty = false;
    bool godDirty = false;
};
FallGirlSyncState g_FallGirlSync;
struct BodySyncState {
    void* body = nullptr;
    int gravityScaleRaw = 0;
    bool saved = false;
    bool gravityDirty = false;
};
BodySyncState g_BodySync;

// Test seams.
static int g_DrainCalls = 0;
static int g_OriginalCalls = 0;
static int g_EliminateCalls = 0;
static int g_LastEliminatedPlayer = -1;
static int g_QualifyCalls = 0;
static int g_LastQualifyState = -1;
static void* g_LastQualifyData = nullptr;
static void* g_LastQualifyFrame = nullptr;

static void FakeMovementOriginal(void*, void*, const void*) { ++g_OriginalCalls; }
static void FakeEliminate(void*, int player) {
    ++g_EliminateCalls;
    g_LastEliminatedPlayer = player;
}
static void FakeSetGameState(void* data, int state, void* frame) {
    ++g_QualifyCalls;
    g_LastQualifyState = state;
    g_LastQualifyData = data;
    g_LastQualifyFrame = frame;
}
static uintptr_t getAbsoluteAddress(const char*, uintptr_t rva) {
    if (rva == 0x3133B34) return (uintptr_t)&FakeEliminate;
    if (rva == 0x4B6CAC8) return (uintptr_t)&FakeSetGameState;
    return 0;
}
static bool IsExecutableTarget(uintptr_t addr, size_t) { return addr != 0; }
'''

    def _compile(self, functions, main_body, mocks=''):
        source = self.PRELUDE + mocks
        for name in functions:
            source += '\n' + _extract_function(self.native, name) + '\n'
        source += '\nint main() {\n' + main_body + '\n    return 0;\n}\n'
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'harness.cpp'
            out = pathlib.Path(tmp) / 'harness'
            src.write_text(source, encoding='utf-8')
            proc = subprocess.run(
                ['g++', '-std=c++17', '-Wall', '-o', str(out), str(src)],
                capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, f'compile failed:\n{proc.stderr}\n---\n{source}')
            run = subprocess.run([str(out)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f'harness failed:\n{run.stdout}\n{run.stderr}')

    def test_sync_local_fallgirl_gate_and_restore(self):
        """Movement tick: only the local EntityRef's FallGirl is written;
        Move Speed doubles the pristine cap and restores it on disable; No
        Stun + Godmode force their fields every tick and restore pristine on
        disable; the original always runs; the queue drains every tick."""
        mocks = 'void RunQueuedActions() { ++g_DrainCalls; }\n'
        main = r'''
    g_LocalCaptured.store(true);
    g_LocalEntity.store(0x1122334455667788ull);
    g_MovementProbe.original.store((void*)FakeMovementOriginal);

    alignas(16) unsigned char fg[0x200];
    std::memset(fg, 0, sizeof(fg));
    long long* speed = reinterpret_cast<long long*>(fg + kFallGirlMaxSpeedOffset);
    *speed = 393216; // pristine 6.0 in FP (RAW_ONE 65536)
    long long* jumpImpulse =
        reinterpret_cast<long long*>(fg + kFallGirlJumpImpulseOffset);
    long long* jumpTimer =
        reinterpret_cast<long long*>(fg + kFallGirlJumpTimerOffset);
    int* coyote = reinterpret_cast<int*>(fg + kFallGirlCoyoteFrameOffset);
    long long* dashPower =
        reinterpret_cast<long long*>(fg + kFallGirlDashPowerOffset);
    int* allowDash = reinterpret_cast<int*>(fg + kFallGirlAllowDashOffset);
    int* canDash = reinterpret_cast<int*>(fg + kFallGirlCanDashOffset);
    *jumpImpulse = 1000;
    *jumpTimer = 12345;
    *coyote = 7;
    *dashPower = 500;
    *allowDash = 0;
    *canDash = 0;

    // Local physics body: gravity scale 3, rest zero.
    alignas(16) unsigned char body[0xC0];
    std::memset(body, 0, sizeof(body));
    int* gravity = reinterpret_cast<int*>(body + kBodyGravityScaleOffset);
    long long* velY = reinterpret_cast<long long*>(body + kBodyVelocityYOffset);
    *gravity = 3;
    *velY = 0;

    alignas(16) unsigned char filter[0x28];
    std::memset(filter, 0, sizeof(filter));
    uint64_t localEntity = 0x1122334455667788ull;
    unsigned char* fgPtr = fg;
    unsigned char* bodyPtr = body;
    std::memcpy(filter, &localEntity, 8);
    std::memcpy(filter + kFilterBodyOffset, &bodyPtr, 8);
    std::memcpy(filter + kFilterFallGirlOffset, &fgPtr, 8);

    auto hook = reinterpret_cast<void (*)(void*, void*, const void*)>(HookMovementUpdate);

    // Disabled: original runs, no writes, pristine saved on first sight.
    g_OriginalCalls = 0;
    g_DrainCalls = 0;
    hook((void*)0x1, filter, nullptr);
    assert(g_OriginalCalls == 1);
    assert(*speed == 393216);
    assert(g_DrainCalls == 1);

    // Move Speed 2x: cap doubled before the sim step.
    g_MoveSpeed.enabled = true;
    g_MoveSpeed.value = 2.0f;
    hook((void*)0x1, filter, nullptr);
    assert(*speed == 786432);
    assert(g_OriginalCalls == 2);

    // Disable: pristine restored.
    g_MoveSpeed.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*speed == 393216);

    // No Stun + Godmode: fields forced, stun state cleared mid-tick.
    g_NoStun.enabled = true;
    g_Godmode.enabled = true;
    *reinterpret_cast<int*>(fg + kFallGirlStunnedOffset) = 1;
    *reinterpret_cast<int*>(fg + kFallGirlStunEffectActiveOffset) = 1;
    *reinterpret_cast<long long*>(fg + kFallGirlStunTimerOffset) = 4242;
    hook((void*)0x1, filter, nullptr);
    assert(*reinterpret_cast<int*>(fg + kFallGirlStunnedOffset) == 0);
    assert(*reinterpret_cast<int*>(fg + kFallGirlStunEffectActiveOffset) == 0);
    assert(*reinterpret_cast<long long*>(fg + kFallGirlStunTimerOffset) == 0);
    assert(*reinterpret_cast<int*>(fg + kFallGirlInvincibleOffset) == 1);

    // Disable: pristine restored (stun fields were 0 before the mod).
    g_NoStun.enabled = false;
    g_Godmode.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*reinterpret_cast<int*>(fg + kFallGirlStunnedOffset) == 0);
    assert(*reinterpret_cast<int*>(fg + kFallGirlInvincibleOffset) == 0);

    // Foreign entity: the gate leaves its FallGirl untouched.
    alignas(16) unsigned char fg2[0x200];
    std::memset(fg2, 0, sizeof(fg2));
    long long* speed2 = reinterpret_cast<long long*>(fg2 + kFallGirlMaxSpeedOffset);
    *speed2 = 1000;
    alignas(16) unsigned char filter2[0x28];
    std::memset(filter2, 0, sizeof(filter2));
    uint64_t enemyEntity = 0x99;
    unsigned char* fg2Ptr = fg2;
    std::memcpy(filter2, &enemyEntity, 8);
    std::memcpy(filter2 + kFilterFallGirlOffset, &fg2Ptr, 8);
    g_MoveSpeed.enabled = true;
    g_MoveSpeed.value = 3.0f;
    g_Godmode.enabled = true;
    hook((void*)0x1, filter2, nullptr);
    assert(*speed2 == 1000);
    assert(*reinterpret_cast<int*>(fg2 + kFallGirlInvincibleOffset) == 0);
    g_MoveSpeed.enabled = false;
    g_Godmode.enabled = false;

    // Local entity with no capture yet: gate must not write anything.
    g_LocalCaptured.store(false);
    g_GameTargetManager.store(nullptr); // TryCaptureLocal cannot succeed
    hook((void*)0x1, filter, nullptr);
    g_LocalCaptured.store(true);

    // Jump Height: impulse scaled and restored.
    g_JumpHeight.enabled = true;
    g_JumpHeight.value = 3.0f;
    hook((void*)0x1, filter, nullptr);
    assert(*jumpImpulse == 3000);
    g_JumpHeight.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*jumpImpulse == 1000);

    // Infinity Jump: coyote window + cooldown held at zero, restored.
    g_InfinityJump.enabled = true;
    hook((void*)0x1, filter, nullptr);
    assert(*coyote == 0);
    assert(*jumpTimer == 0);
    g_InfinityJump.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*coyote == 7);
    assert(*jumpTimer == 12345);

    // Dash Boost: power scaled, dash availability forced, restored.
    g_DashBoost.enabled = true;
    g_DashBoost.value = 2.0f;
    hook((void*)0x1, filter, nullptr);
    assert(*dashPower == 1000);
    assert(*allowDash == 1);
    assert(*canDash == 1);
    g_DashBoost.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*dashPower == 500);
    assert(*allowDash == 0);
    assert(*canDash == 0);

    // Fly: gravity zeroed + Velocity.Y driven up; gravity restored on disable
    // (velocity is sim state and is intentionally not restored).
    g_Fly.enabled = true;
    hook((void*)0x1, filter, nullptr);
    assert(*gravity == 0);
    assert(*velY == (long long)(2.0 * 65536));
    g_Fly.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*gravity == 3);

    // Low Gravity alone: same gravity write + restore.
    g_LowGravity.enabled = true;
    hook((void*)0x1, filter, nullptr);
    assert(*gravity == 0);
    g_LowGravity.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*gravity == 3);

    // Slow Fall: downward speed clamped to the terminal cap.
    *velY = -10 * 65536;
    g_SlowFall.enabled = true;
    hook((void*)0x1, filter, nullptr);
    assert(*velY == -65536);
    g_SlowFall.enabled = false;
    hook((void*)0x1, filter, nullptr);
    assert(*velY == -65536); // sim state: no restore by design

    assert(g_DrainCalls == 19);
'''
        self._compile(['ReadI64', 'WriteI64', 'ReadI32', 'WriteI32',
                       'SyncFallGirlFields', 'SyncBodyFields', 'TryCaptureLocal',
                       'CapturePlayerData', 'SyncLocalFallGirl',
                       'HookMovementUpdate'],
                      main, mocks)

    def test_player_captures_link_and_reset(self):
        """Local capture walks GameManager -> _localUsers List -> array ->
        LocalUserGameplay (EntityRef @0x20, PlayerRef @0x30). Player-data
        snapshots upsert by pointer, dedupe, and link the local player's data
        whether it arrives before or after the local capture. Round reset
        clears snapshots and the pristine slot."""
        main = r'''
    // Fake GameTargetManager._localUsers -> List[0] -> LocalUserGameplay.
    alignas(16) unsigned char lug[0x60];
    std::memset(lug, 0, sizeof(lug));
    uint64_t entity = 0x00AA000000000001ull;
    uint32_t player = 7;
    std::memcpy(lug + 0x20, &entity, 8);
    std::memcpy(lug + 0x30, &player, 4);

    alignas(16) unsigned char items[0x40];
    std::memset(items, 0, sizeof(items));
    void* lugPtr = lug;
    std::memcpy(items + 0x20, &lugPtr, 8); // _items[0] (array data at +0x20)

    alignas(16) unsigned char list[0x40];
    std::memset(list, 0, sizeof(list));
    void* itemsPtr = items;
    int size = 1;
    std::memcpy(list + 0x10, &itemsPtr, 8); // _items
    std::memcpy(list + 0x18, &size, 4);     // _size

    alignas(16) unsigned char gtm[0x80];
    std::memset(gtm, 0, sizeof(gtm));
    void* listPtr = list;
    std::memcpy(gtm + 0x20, &listPtr, 8); // _localUsers

    g_GameTargetManager.store(gtm);
    g_LocalCaptured.store(false);
    // Empty EntityRef (lobby, not spawned) must NOT latch - this was the
    // bug that made every field-sync gate miss while the UI showed "ready".
    uint64_t zeroEntity = 0;
    std::memcpy(lug + 0x20, &zeroEntity, 8);
    TryCaptureLocal();
    assert(!g_LocalCaptured.load());
    assert(g_LocalEntity.load() == 0);
    // Assigned EntityRef latches.
    std::memcpy(lug + 0x20, &entity, 8);
    TryCaptureLocal();
    assert(g_LocalCaptured.load());
    assert(g_LocalEntity.load() == entity);
    assert(g_LocalPlayer.load() == 7);
    // Refresh on later events: changed values update the latch.
    uint64_t entity2 = 0x00BB000000000002ull;
    uint32_t player2 = 9;
    std::memcpy(lug + 0x20, &entity2, 8);
    std::memcpy(lug + 0x30, &player2, 4);
    TryCaptureLocal();
    assert(g_LocalEntity.load() == entity2);
    assert(g_LocalPlayer.load() == 9);
    std::memcpy(lug + 0x20, &entity, 8);
    std::memcpy(lug + 0x30, &player, 4);
    TryCaptureLocal();
    assert(g_LocalPlayer.load() == 7);

    // Snapshots: upsert + dedupe + local link (data arrives after local).
    alignas(16) unsigned char d1[0x40], d2[0x40];
    std::memset(d1, 0, sizeof(d1));
    std::memset(d2, 0, sizeof(d2));
    uint32_t p1 = 7, p2 = 3;
    std::memcpy(d1 + 0x20, &p1, 4);
    std::memcpy(d2 + 0x20, &p2, 4);
    CapturePlayerData(d1);
    CapturePlayerData(d2);
    CapturePlayerData(d1); // dedupe: same pointer
    assert(g_SnapCount.load() == 2);
    assert(g_LocalData.load() == d1);

    // Round reset clears snapshots, the local-data link AND the local latch
    // (EntityRef changes every round).
    ResetRoundCaptures();
    assert(g_SnapCount.load() == 0);
    assert(g_LocalData.load() == nullptr);
    assert(g_PlayerSnaps[0].data.load() == nullptr);
    assert(!g_LocalCaptured.load());
    assert(g_LocalEntity.load() == 0);

    // Data-first order: snapshot before local capture, then linked by
    // TryCaptureLocal's scan.
    g_LocalCaptured.store(false);
    CapturePlayerData(d1);
    assert(g_LocalData.load() == nullptr);
    TryCaptureLocal();
    assert(g_LocalCaptured.load());
    assert(g_LocalData.load() == d1);
    assert(g_SnapCount.load() == 1);
'''
        self._compile(['TryCaptureLocal', 'CapturePlayerData', 'ResetRoundCaptures'],
                      main)

    def test_round_queue_license_gate_and_targets(self):
        """Queue: eliminate hits every captured opponent except the local
        player; qualify calls SetGameState(Winner=1) with the captured local
        data + frame; license loss drops the queue without touching game
        code; missing captures fail visibly (-2)."""
        main = r'''
    g_LicenseValid = true;
    g_GameTargetManager.store((void*)0x1000);
    g_LocalCaptured.store(true);
    g_LocalPlayer.store(7);

    alignas(16) unsigned char dOpp1[0x40], dOpp2[0x40], dLocal[0x40];
    std::memset(dOpp1, 0, sizeof(dOpp1));
    std::memset(dOpp2, 0, sizeof(dOpp2));
    std::memset(dLocal, 0, sizeof(dLocal));
    uint32_t pOpp1 = 3, pOpp2 = 5, pLocal = 7;
    std::memcpy(dOpp1 + 0x20, &pOpp1, 4);
    std::memcpy(dOpp2 + 0x20, &pOpp2, 4);
    std::memcpy(dLocal + 0x20, &pLocal, 4);
    g_PlayerSnaps[0].data.store(dOpp1);
    g_PlayerSnaps[0].player.store(3);
    g_PlayerSnaps[1].data.store(dOpp2);
    g_PlayerSnaps[1].player.store(5);
    g_PlayerSnaps[2].data.store(dLocal);
    g_PlayerSnaps[2].player.store(7);
    g_SnapCount.store(3);
    g_LocalData.store(dLocal);
    g_Frame.store((void*)0x2000);

    // Both queued: eliminate 2 opponents (local skipped), qualify Winner=1.
    g_EliminatePending.store(1);
    g_QualifyPending.store(1);
    RunQueuedActions();
    assert(g_EliminateCalls == 2);
    assert(g_LastEliminatedPlayer == 5); // last non-local snap
    assert(g_QualifyCalls == 1);
    assert(g_LastQualifyState == 1);
    assert(g_LastQualifyData == dLocal);
    assert(g_LastQualifyFrame == (void*)0x2000);
    assert(g_EliminateFired.load() == 2);
    assert(g_QualifyFired.load() == 1);
    assert(g_EliminatePending.load() == 0);
    assert(g_QualifyPending.load() == 0);

    // License loss drops the queue without touching game code.
    g_LicenseValid = false;
    g_EliminatePending.store(1);
    RunQueuedActions();
    assert(g_EliminateCalls == 2);
    assert(g_EliminatePending.load() == 0);

    // Qualify without captured local data fails visibly.
    g_LicenseValid = true;
    g_LocalData.store(nullptr);
    g_QualifyPending.store(1);
    RunQueuedActions();
    assert(g_QualifyCalls == 1);
    assert(g_QualifyFired.load() == -2);

    // Eliminate without the local gate fails instead of hitting everyone.
    g_LocalData.store(dLocal);
    g_LocalCaptured.store(false);
    g_EliminatePending.store(1);
    RunQueuedActions();
    assert(g_EliminateCalls == 2);
    assert(g_EliminateFired.load() == -2);

    // Empty queue: nothing happens, fired states untouched.
    RunQueuedActions();
    assert(g_EliminateCalls == 2);
    assert(g_QualifyCalls == 1);
'''
        self._compile(['EliminateOpponentsImpl', 'InstantQualifyImpl',
                       'DoEliminateOpponents', 'DoInstantQualify', 'RunQueuedActions'],
                      main)


if __name__ == '__main__':
    unittest.main()
