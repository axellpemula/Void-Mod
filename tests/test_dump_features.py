"""Validate Tank Stars targets, menu labels and license wiring against dump.cs.

Every hooked/patched RVA in native_imgui.cpp must resolve to exactly one
method in dump.cs with the expected class and signature; every MakePatch RVA
must have a gap of at least 16 bytes to the next method; the menu must expose
the Tank Stars feature set (no Subway Surfers leftovers); and the license
material must be wired through the native getter without any dex literal.
"""
import pathlib
import re
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]

# (class, signature, rva-hex) - verified one-line matches in dump.cs.
TARGETS = [
    ('TankHealth', 'public int get_HealthPoints()', '50F19F4'),
    ('Tank', 'public int get_HealthPoints()', '52AD870'),
    ('TankHealth', 'public int get_MaxHealthPoints()', '50F542C'),
    ('Tank', 'public int get_MaxHealthPoints()', '52AD858'),
    ('TankHealth', 'public int ApplyHit(int damage, DamageInfo damageInfo)', '50F54AC'),
    ('Tank', 'public bool get_IsPlayerTank()', '52ADCFC'),
    ('Tank', 'public float get_DamageMultiplier()', '52AD6B4'),
    ('LevelManager', 'public float get_EnemyDamageMultiplier()', '51B7C44'),
    ('Tank', 'public bool get_IsCheatAutoAimEnabled()', '52AF46C'),
    ('Tank', 'public bool get_IsReadyForShot()', '52AF20C'),
    ('WeaponMatchRules', 'public int get_CooldownTurns()', '5254A48'),
    ('WeaponMatchRules', 'public int get_StartCooldownTurns()', '5254A40'),
    ('ProgressiveWeaponLoadoutSlotState', 'public int get_RemainingCooldownTurns()', '520C08C'),
    ('ProgressiveWeaponLoadoutSlotState', 'public bool get_IsCooldownFinished()', '520C09C'),
    ('LegacyWeaponLoadoutSlotState', 'public int get_AvailableShotsCount()', '5210E30'),
    ('Tank', 'public float get_WeaponMaxSpeed()', '52AD6C4'),
    ('ArenaLevelTimer', 'public float get_RemainingTurnTime()', '520693C'),
    ('LevelTimer', 'public float get_CurrentTimerTime()', '52079F8'),
    ('CommonLevelSettings', 'public float get_TimerDuration()', '5246734'),
    ('LevelWeatherManager', 'public float get_WindVelocity()', '51F11DC'),
    ('MovementsPhysics', 'public float get_WindVelocity()', '539E554'),
    ('LevelContext', 'public float get_WindVelocity()', '5246B10'),
    ('AccuracyDynamicDifficultyService', 'public float get_CurrentBotAccuracy()', '522B76C'),
    ('DynamicDifficultyData', 'public float get_CurrentBotAccuracy()', '52300D8'),
    ('CoinsWallet', 'public int Get()', '511DD98'),
    ('CoinsWallet', 'private void ChangeCurrency(int amount)', '511DD64'),
    ('GemsWallet', 'public int Get()', '511E058'),
    ('GemsWallet', 'private void ChangeCurrency(int amount)', '511E024'),
    ('ProposalManager', 'public bool get_IsTimerChestAvailable()', '51BB2D0'),
    ('ProposalManager', 'public TimeSpan get_TimerChestTimeNeed()', '51BB37C'),
    ('UserProgressionService', 'public void ChangeExperience(int delta)', '53B13CC'),
    ('AdvertisingAccessPolicy', 'public bool get_CanShowInterstitial()', '516D750'),
    # No Ads group: policy flags, manager gates and SDK entry points.
    ('AdvertisingAccessPolicy', 'public bool get_IsAdsDisabled()', '516D65C'),
    ('AdvertisingAccessPolicy', 'public bool get_IsNoAdsActive()', '516D690'),
    ('AdvertisingAccessPolicy', 'public bool get_CanShowRewarded()', '516D768'),
    ('AdvertisingManager', 'private bool CanShowAd(AdModule module)', '516E1A4'),
    ('AdvertisingManager', 'public bool IsVideoAvailable()', '516E578'),
    ('AdvertisingNecessaryGameData', 'public bool get_IsNoAdsActive()', '5172144'),
    ('MaxSdkAndroid', 'public static bool IsInterstitialReady(string adUnitIdentifier)', '48ADCC8'),
    ('MaxSdkAndroid', 'public static void ShowInterstitial(string adUnitIdentifier, string placement, string customData)', '48ADDE8'),
    ('MaxSdkAndroid', 'public static bool IsRewardedAdReady(string adUnitIdentifier)', '48AE170'),
    ('MaxSdkAndroid', 'public static void ShowRewardedAd(string adUnitIdentifier, string placement, string customData)', '48AE290'),
    ('BannerClient', 'public void ShowBannerView()', '4847434'),
    ('BannerClient', 'public virtual void LoadAd(AdRequest request)', '4846428'),
    ('AdManagerBannerClient', 'public override void LoadAd(AdRequest request)', '483EA90'),
    # Battle cheats: instant win via the game's own CheatProvider + enemy
    # kill through TankHealth.set_HealthPoints (DebugTool capture hooks).
    ('CheatProvider', 'public void WinLevel()', '53CA004'),
    ('TankHealth', 'public void set_HealthPoints(int value)', '50F5360'),
    ('DebugTool', 'public void EnableTouchSequence()', '2B29D78'),
    ('DebugTool', 'private void InitCheatProvider()', '2B2A980'),
    ('DebugTool', 'private void OnSequenceCompleted()', '2B2B108'),
    ('DebugTool', 'private void OnButtonClicked(Corner corner)', '2B2B06C'),
    # Collection cheats (CheatProvider, menu context).
    ('CheatProvider', 'private void UnlockTanks()', '53D1D48'),
    ('CheatProvider', 'private void GiveTankCards()', '53D2BE0'),
    ('CheatProvider', 'private void GiveWeaponCards()', '53D2F98'),
]

# Every flag DisableLicensedFeatures must reset (UI states, shadows, queues,
# patch toggles) - losing the license must leave no cheat behind.
LICENSE_RESET_FLAGS = [
    'g_TankHP', 'g_TankHPTankShadow', 'g_TankMaxHPShadow', 'g_TankMaxHPTankShadow',
    'g_ApplyHit', 'g_PlayerTankProbe', 'g_DamageMult', 'g_EnemyDamage',
    'g_AutoAim', 'g_ReadyShot',
    'g_CooldownTurns', 'g_CooldownStart', 'g_RemainingCooldown', 'g_CooldownFinished',
    'g_Shots', 'g_ShotSpeed',
    'g_TurnRemaining', 'g_CurrentTimer', 'g_TimerDuration',
    'g_NoWind', 'g_WindPhysics', 'g_WindContext',
    'g_BotAccuracySvc', 'g_BotAccuracyData',
    'g_MoveSpeed', 'g_InfiniteFuel',
    'g_WalletCoinsHook', 'g_WalletGemsHook', 'g_XpBoost',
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
        """Anti-fabrication: any hex RVA used for hooks/patches/direct calls
        must exist in dump.cs."""
        used = set()
        for pattern in (
            r'InstallValueHook\([^,]+,\s*(0x[0-9A-Fa-f]+)',
            r'(?:MakePatch|RetryPatch)\((0x[0-9A-Fa-f]+)',
            r'getAbsoluteAddress\("libil2cpp\.so",\s*(0x[0-9A-Fa-f]+)\)',
        ):
            used.update(re.findall(pattern, self.native))
        self.assertTrue(used, 'no RVAs found in native_imgui.cpp')
        dump_rvas = {f'0x{r:0X}' for r in self.rvas} | {f'0x{r:0x}' for r in self.rvas}
        for rva in sorted(used):
            with self.subTest(rva=rva):
                self.assertIn(rva, dump_rvas, f'{rva} not present in dump.cs')

    def test_patch_gaps_at_least_16_bytes(self):
        """MakePatch is only safe when the next method starts >= 16 bytes away."""
        patch_rvas = [int(r, 16) for r in re.findall(r'(?:MakePatch|RetryPatch)\((0x[0-9A-Fa-f]+)', self.native)]
        self.assertGreaterEqual(len(patch_rvas), 3, 'expected the 3 Tank Stars patches')
        for rva in patch_rvas:
            with self.subTest(rva=hex(rva)):
                self.assertIn(rva, self.rvas, f'{hex(rva)} not in dump.cs')
                later = [r for r in self.rvas if r > rva]
                self.assertTrue(later, f'{hex(rva)} is the last RVA in dump')
                gap = later[0] - rva
                self.assertGreaterEqual(
                    gap, 16,
                    f'{hex(rva)} gap {gap} < 16 - patch would clobber the next prolog')

    def test_player_field_offset_documented(self):
        """Field offsets are not RVAs: the player gate reads TankHealth._isPlayerTank
        at instance offset 0x44 (dump.cs:34947)."""
        self.assertIn('kTankHealthIsPlayerTankOffset = 0x44', self.native)
        field_lines = [
            (i + 1, l) for i, l in enumerate(self.lines)
            if '_isPlayerTank; // 0x44' in l
        ]
        self.assertTrue(field_lines, 'dump.cs must declare _isPlayerTank at 0x44')

    def test_damage_field_sync_wiring(self):
        """Damage must survive il2cpp inlining the getter: the hook writes
        Tank.<DamageMultiplier> (dump.cs:9681, offset 0x204) through
        SyncDamageField at every live player-tank site, and the getter
        returns the absolute base x slider (never original x slider, which
        would double with the synced field)."""
        self.assertIn('kTankDamageMultOffset = 0x204', self.native)
        self.assertIn('dump.cs:9681', self.native)
        self.assertIn('void SyncDamageField', self.native)
        # Every auto-aim sync site must also sync the damage field.
        self.assertGreaterEqual(self.native.count('SyncDamageField(instance)'), 7)
        # The getter hook must not compound with the field write.
        self.assertNotIn('original(instance, method) * g_DamageMult.value',
                         self.native)
        self.assertIn('g_DamageSyncBase.load(std::memory_order_relaxed) *', self.native)

    def test_install_retry_and_availability_recompute(self):
        """Hook/patch installs can fail transiently during game boot (mmap,
        mprotect, unreadable maps) and CustomHook's near-veneer choice varies
        per launch - that is why a different set of toggles used to stay grey.
        Every failure must be queued, retried, and re-chained via
        FinalizeAvailability (raw `installed` flag, not the chained
        `available`)."""
        self.assertIn('g_InstallRetries', self.native)
        self.assertIn('bool installed = false', self.native)
        self.assertIn('RetryPatch(', self.native)
        self.assertIn('FinalizeAvailability()', self.native)
        self.assertIn('all deferred installs completed', self.native)
        # Sentinel: the first pass waits until a high RVA is executable.
        self.assertIn('IsExecutableTarget(top, 20)', self.native)
        # The chain is recomputed from raw install results (idempotent).
        match = re.search(r'void FinalizeAvailability\(\) \{(.*?)\n\}', self.native, re.S)
        self.assertIsNotNone(match, 'FinalizeAvailability not found')
        body = match.group(1)
        for group in ('g_TankHP', 'g_CooldownTurns', 'g_TurnRemaining', 'g_NoWind',
                      'g_BotAccuracySvc', 'g_DamageMult', 'g_AutoAim',
                      'g_ReadyShot', 'g_ShotSpeed'):
            self.assertIn(f'{group}.available = {group}.installed', body,
                          f'{group} chain not recomputed from installed')
        # Retry loop must run after the first pass and re-chain every round.
        retry_at = self.native.find('for (int round = 0; round < 20')
        self.assertNotEqual(retry_at, -1, 'retry loop missing')
        rechain_at = self.native.find('FinalizeAvailability();', retry_at)
        self.assertNotEqual(rechain_at, -1, 'retry loop must re-chain availability')

    def test_auto_aim_field_offset_documented(self):
        """Auto aim also writes Tank.<IsCheatAutoAimEnabled> backing field at
        instance offset 0x212 (dump.cs:9691) - a field offset, not an RVA."""
        self.assertIn('kTankCheatAutoAimOffset = 0x212', self.native)
        self.assertIn('SyncAutoAimField', self.native)
        field_lines = [
            (i + 1, l) for i, l in enumerate(self.lines)
            if '<IsCheatAutoAimEnabled>k__BackingField; // 0x212' in l
        ]
        self.assertTrue(field_lines, 'dump.cs must declare the auto-aim field at 0x212')


class MenuTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.native = (ROOT / 'app/src/main/jni/native_imgui.cpp').read_text(encoding='utf-8')

    def test_pages_present(self):
        for page in ('Player', 'Weapon', 'Match', 'Economy', 'Misc'):
            self.assertIn(f'"{page}"', self.native)

    def test_feature_labels_present(self):
        labels = [
            'Tank HP', 'No Damage', 'Damage', 'Enemy Damage',
            'Auto Aim', 'Ready Shot', 'No Cooldown', 'Shots', 'Shot Speed',
            'Turn Time', 'No Wind', 'Bot Accuracy',
            'Free Chest', 'XP Boost', 'No Ads',
            'Kill Enemies', 'Instant Win',
            'Infinite Fuel', 'Move Speed', 'Unlock Tanks', 'Give Cards',
        ]
        for label in labels:
            self.assertIn(f'"{label}"', self.native)

    def test_battle_cheats(self):
        """Match page: enemy kill via TankHealth.set_HealthPoints (0x50F5360,
        dump.cs:34974) and instant win via CheatProvider.WinLevel (0x53CA004,
        dump.cs:120075). CheatProvider is captured from DebugTool._cheatProvider
        (offset 0x30, dump.cs:1109781) through three passthrough hooks."""
        for rva in ('0x50F5360', '0x53CA004', '0x2B29D78', '0x2B2A980', '0x2B2B108',
                    '0x53CFB24', '0x53C9E70', '0x2B2B06C'):
            self.assertIn(rva, self.native, f'missing battle RVA {rva}')
        for citation in ('dump.cs:34974', 'dump.cs:120075', 'dump.cs:1109781',
                         'dump.cs:34946', 'dump.cs:716935', 'dump.cs:120142',
                         'dump.cs:120071', 'dump.cs:1109869'):
            self.assertIn(citation, self.native, f'missing citation {citation}')
        self.assertIn('CaptureTankHealth', self.native)
        self.assertIn('g_CheatProvider', self.native)
        self.assertIn('HasFreshHealthCapture', self.native)
        self.assertIn('kUnityCachedPtrOffset', self.native)
        # Both one-shot buttons live behind the license-gated Match page.
        self.assertIn('DoKillEnemies', self.native)
        self.assertIn('DoInstantWin', self.native)
        # Thread contract: buttons only queue; game code runs via
        # RunBattleActions() on the game thread (render-thread calls crash).
        self.assertIn('RunBattleActions', self.native)
        self.assertIn('g_KillPending', self.native)
        self.assertIn('g_WinPending', self.native)
        drain_hp = self.native.index('CaptureTankHealth(instance);')
        self.assertIn('RunBattleActions();',
                      self.native[drain_hp:drain_hp + 200],
                      'HP hook must drain the battle queue on the game thread')
        # License loss drops queued presses (atomic clears, not .enabled).
        disable = self.native[self.native.index('void DisableLicensedFeatures()'):
                              self.native.index('void DisableLicensedFeatures()') + 2500]
        self.assertIn('g_KillPending.store(0', disable)
        self.assertIn('g_WinPending.store(0', disable)

    def test_mobility_and_collection(self):
        """Move Speed + Infinite Fuel sync TankEngine fields (dump.cs:10342
        speed 0x28, dump.cs:10352 gasReducePerSecond 0x3C, dump.cs:9633
        Tank._engine 0xA8, getter belt dump.cs:10442) from player-gated Tank
        hooks; Unlock Tanks / Give Cards call CheatProvider methods
        (dump.cs:120282/120300/120303) drained on the game thread."""
        for rva in ('0x53D1D48', '0x53D2BE0', '0x53D2F98', '0x52B35A8'):
            self.assertIn(rva, self.native, f'missing mobility/collection RVA {rva}')
        for citation in ('dump.cs:120282', 'dump.cs:120300', 'dump.cs:120303',
                         'dump.cs:10342', 'dump.cs:10352', 'dump.cs:10358',
                         'dump.cs:9633', 'dump.cs:10387', 'dump.cs:119612',
                         'dump.cs:119616', 'dump.cs:10442', 'dump.cs:10361'):
            self.assertIn(citation, self.native, f'missing citation {citation}')
        self.assertIn('SyncEngineFields', self.native)
        self.assertIn('g_UnlockPending', self.native)
        self.assertIn('g_CardsPending', self.native)
        # Menu drain: the wallet hook runs on the game thread in menus.
        wallet = self.native[self.native.index('int HookWalletCoinsGet('):]
        self.assertIn('RunBattleActions();', wallet[:wallet.index('\n}')])
        # License loss drops the collection queue and disables mobility.
        disable = self.native[self.native.index('void DisableLicensedFeatures()'):
                              self.native.index('void DisableLicensedFeatures()') + 3000]
        self.assertIn('g_UnlockPending.store(0', disable)
        self.assertIn('g_CardsPending.store(0', disable)
        self.assertIn('g_MoveSpeed.enabled = false', disable)
        self.assertIn('g_InfiniteFuel.enabled = false', disable)

    def test_no_subway_leftovers(self):
        for stale in ('Jump No Limit', 'Power-ups', 'Game Flow', 'Free Revive',
                      'Mission Boost', 'SYBO', 'subway', 'Jetpack', 'Time Scale'):
            self.assertNotIn(stale, self.native)

    def test_ui_labels_contain_no_rva_or_il2cpp_terms(self):
        # Only strings that reach the screen (control labels, page/details
        # arrays) are checked; log messages are developer-facing.
        label_args = re.findall(
            r'(?:FloatHookControl|IntHookControl|BoolHookControl|PatchCheckbox|'
            r'PatchGroupCheckbox|NavigationItem)\(\s*"([^"]*)"', self.native)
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
        for secret in ('http', 'MCowBQYDK2Vw', '/api/validate', 'tankstars', 'xlooppanelid'):
            self.assertNotIn(secret, code, f'LicenseClient.java leaks {secret}')
        self.assertEqual(code.count('nativeLicenseConfig('), 4)

    def test_native_holds_obfuscated_material(self):
        self.assertIn('OBFUSCATE', self.license_native)
        self.assertIn('xlooppanelid.vercel.app/api/validate', self.license_native)
        self.assertIn('OBFUSCATE("tankstars")', self.license_native)
        self.assertIn('OBFUSCATE("0.2.0")', self.license_native)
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

    def test_disable_resets_every_flag_and_restores_patches(self):
        match = re.search(r'void DisableLicensedFeatures\(\) \{(.*?)\n\}', self.native, re.S)
        self.assertIsNotNone(match, 'DisableLicensedFeatures not found')
        body = match.group(1)
        for flag in LICENSE_RESET_FLAGS:
            self.assertIn(f'{flag}.enabled = false', body, f'{flag} not reset on license loss')
        self.assertIn('g_QueuedCoins.store(-1', body)
        self.assertIn('g_QueuedGems.store(-1', body)
        self.assertIn('hexPatches.TimerChestAvailable', body)
        self.assertIn('hexPatches.TimerChestTimeNeed', body)
        self.assertIn('hexPatches.NoInterstitial', body)
        # Every No Ads patch must be restored when the license is lost.
        for field in ('AdsDisabledFlag', 'NoAdsActiveFlag', 'NoRewarded',
                      'CanShowAdOff', 'VideoUnavailable', 'NoAdsNecessary',
                      'MaxInterNotReady', 'MaxShowInterRet',
                      'MaxRewardedNotReady', 'MaxShowRewardedRet',
                      'BannerShowRet', 'BannerLoadRet',
                      'AdManagerBannerLoadRet'):
            self.assertIn(f'hexPatches.{field}', body,
                          f'{field} not restored on license loss')
        self.assertIn('isFreeChest = false', body)
        self.assertIn('isNoAds = false', body)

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
    """Compile the real hook bodies against mocks: disabled path must forward
    to the original (bypass order), enabled path must apply the cheat."""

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
    bool available = false;
    explicit ValueHook(T initial) : value(initial) {}
};
template <typename T> void* GetHookOriginal(ValueHook<T>& state) {
    return state.original.load(std::memory_order_acquire);
}
constexpr std::uintptr_t kTankHealthIsPlayerTankOffset = 0x44;
bool IsPlayerHealth(void* instance) {
    if (!instance) return false;
    std::uint8_t flag = 0;
    std::memcpy(&flag, static_cast<unsigned char*>(instance) + kTankHealthIsPlayerTankOffset, 1);
    return flag != 0;
}
bool g_FakeIsPlayerTank = false;
bool CallIsPlayerTank(void*) { return g_FakeIsPlayerTank; }
void CaptureTankHealth(void*) {} // battle-capture registry mock (see native)
void RunBattleActions() {} // battle/collection queue drain mock (see native)
void SyncEngineFields(void*) {} // TankEngine field-sync mock (see native)

ValueHook<int> g_TankHP(5000);
ValueHook<bool> g_ApplyHit(false);
ValueHook<float> g_DamageMult(1.0f);
ValueHook<bool> g_CooldownTurns(false);
ValueHook<int> g_XpBoost(10);
ValueHook<int> g_WalletCoinsHook(0);
ValueHook<bool> g_AutoAim(false);
std::atomic<bool> g_AutoAimFieldWritten{false};
constexpr std::uintptr_t kTankCheatAutoAimOffset = 0x212;
constexpr std::uintptr_t kTankDamageMultOffset = 0x204;
std::atomic<void*> g_DamageSyncTank{nullptr};
std::atomic<float> g_DamageSyncBase{1.0f};
std::atomic<bool> g_DamageFieldWritten{false};
static bool FakeBoolGet(void*, const void*) {
    return false;
}
std::atomic<int> g_QueuedCoins{-1};
thread_local bool g_ApplyingCoins = false;
typedef void (*CoinsChangeFn)(void* instance, int amount, const void* method);
CoinsChangeFn g_CoinsChange = nullptr;

// Test seams.
static int g_FakeCurrent = 0;
static int g_LastChangeAmount = 0;
static int g_ChangeCalls = 0;
static int g_OriginalCalls = 0;
static int g_ForwardedDamage = -1;
static void FakeChange(void*, int amount, const void*) {
    g_ChangeCalls++;
    g_LastChangeAmount = amount;
    g_FakeCurrent += amount;
}
static int FakeCoinsGet(void*, const void*) {
    g_OriginalCalls++;
    return g_FakeCurrent;
}
static int FakeHealthGet(void*, const void*) {
    g_OriginalCalls++;
    return 100;
}
static float FakeFloatGet(void*, const void*) {
    g_OriginalCalls++;
    return 2.0f;
}
static int FakeIntGet(void*, const void*) {
    g_OriginalCalls++;
    return 7;
}
static int FakeApplyHit(void*, int damage, void*, const void*) {
    g_OriginalCalls++;
    g_ForwardedDamage = damage;
    return damage;
}
static void FakeChangeExperience(void*, int delta, const void*) {
    g_OriginalCalls++;
    g_ForwardedDamage = delta;
}
'''

    def _compile(self, functions, main_body):
        source = self.PRELUDE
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

    def test_hook_apply_hit_bypass_and_player_gate(self):
        main = r'''
    alignas(16) unsigned char player[0x60];
    alignas(16) unsigned char enemy[0x60];
    std::memset(player, 0, sizeof(player));
    std::memset(enemy, 0, sizeof(enemy));
    player[kTankHealthIsPlayerTankOffset] = 1;
    enemy[kTankHealthIsPlayerTankOffset] = 0;
    auto hook = reinterpret_cast<int (*)(void*, int, void*, const void*)>(HookApplyHit);
    g_ApplyHit.original.store((void*)FakeApplyHit);
    // Disabled: original sees the real damage (bypass order).
    g_ApplyHit.enabled = false;
    g_OriginalCalls = 0;
    assert(hook(player, 50, nullptr, nullptr) == 50);
    assert(g_ForwardedDamage == 50 && g_OriginalCalls == 1);
    // Enabled on the player tank: damage zeroed before the original runs.
    g_ApplyHit.enabled = true;
    assert(hook(player, 50, nullptr, nullptr) == 0);
    assert(g_ForwardedDamage == 0);
    // Enabled on an enemy tank: untouched (per-instance gate).
    g_ApplyHit.enabled = true;
    assert(hook(enemy, 50, nullptr, nullptr) == 50);
    assert(g_ForwardedDamage == 50);
'''
        self._compile(['HookApplyHit'], main)

    def test_hook_wallet_get_drains_queue_via_delta(self):
        main = r'''
    auto hook = reinterpret_cast<int (*)(void*, const void*)>(HookWalletCoinsGet);
    g_WalletCoinsHook.original.store((void*)FakeCoinsGet);
    g_CoinsChange = FakeChange;
    g_FakeCurrent = 100;
    g_ChangeCalls = 0;
    g_OriginalCalls = 0;
    // No queue: pure forward.
    g_QueuedCoins = -1;
    assert(hook((void*)0x1, nullptr) == 100);
    assert(g_ChangeCalls == 0);
    // Queue 500 with current 100: ChangeCurrency receives delta 400, the
    // queue is drained and the fresh balance is re-read.
    g_QueuedCoins = 500;
    int result = hook((void*)0x1, nullptr);
    assert(g_ChangeCalls == 1 && g_LastChangeAmount == 400);
    assert(result == 500);
    assert(g_QueuedCoins.load() == -1);
    // Second call with empty queue: no further writes.
    assert(hook((void*)0x1, nullptr) == 500);
    assert(g_ChangeCalls == 1);
    // Re-entry guard: while applying, the hook never re-enters the setter.
    g_ApplyingCoins = true;
    g_QueuedCoins = 999;
    assert(hook((void*)0x1, nullptr) == 500);
    assert(g_ChangeCalls == 1);
    g_ApplyingCoins = false;
    g_QueuedCoins = -1;
'''
        self._compile(['HookWalletCoinsGet'], main)

    def test_hook_change_experience_multiplier(self):
        main = r'''
    auto hook = reinterpret_cast<void (*)(void*, int, const void*)>(HookChangeExperience);
    g_XpBoost.original.store((void*)FakeChangeExperience);
    g_ForwardedDamage = -1;
    // Disabled: delta untouched (bypass).
    g_XpBoost.enabled = false;
    g_XpBoost.value = 10;
    hook((void*)0x1, 5, nullptr);
    assert(g_ForwardedDamage == 5);
    // Enabled: positive delta multiplied, result clamped to INT_MAX.
    g_XpBoost.enabled = true;
    hook((void*)0x1, 5, nullptr);
    assert(g_ForwardedDamage == 50);
    // Negative deltas (penalties) pass through even when enabled.
    hook((void*)0x1, -3, nullptr);
    assert(g_ForwardedDamage == -3);
    // Huge delta clamps instead of overflowing.
    hook((void*)0x1, INT_MAX, nullptr);
    assert(g_ForwardedDamage == INT_MAX);
'''
        self._compile(['HookChangeExperience'], main)

    def test_hook_tank_damage_multiplier_with_player_gate(self):
        """Getter hook + backing-field sync: while enabled the hook returns
        base x slider (base captured from Tank offset 0x204) and writes the
        same product into the field for inlined readers; on disable the
        captured base is restored - never original() x slider, which would
        compound with the synced field."""
        main = r'''
    alignas(16) unsigned char tank[0x220];
    std::memset(tank, 0, sizeof(tank));
    float* field = reinterpret_cast<float*>(tank + kTankDamageMultOffset);
    *field = 2.0f; // per-tank base multiplier
    auto hook = reinterpret_cast<float (*)(void*, const void*)>(HookTankDamage);
    g_DamageMult.original.store((void*)FakeFloatGet);
    g_DamageMult.value = 3.0f;
    g_FakeIsPlayerTank = true;
    // Disabled: original value (bypass), field untouched.
    g_DamageMult.enabled = false;
    assert(hook(tank, nullptr) == 2.0f);
    assert(*field == 2.0f);
    // Enabled on the player tank: base x slider, field synced for inlined
    // readers (2.0 x 3 = 6.0, not original 2.0 x 3 through both paths).
    g_DamageMult.enabled = true;
    assert(hook(tank, nullptr) == 6.0f);
    assert(*field == 6.0f);
    // Disabled again: the captured base is restored on the next live call.
    g_DamageMult.enabled = false;
    assert(hook(tank, nullptr) == 2.0f);
    assert(*field == 2.0f);
    // Enemy tank: the per-instance gate leaves the field untouched.
    g_FakeIsPlayerTank = false;
    g_DamageMult.enabled = true;
    assert(hook(tank, nullptr) == 2.0f);
    assert(*field == 2.0f);
    g_DamageMult.enabled = false;
'''
        self._compile(['SyncDamageField', 'HookTankDamage'], main)

    def test_hook_auto_aim_writes_backing_field(self):
        """Auto aim must work even when il2cpp inlines the tiny getter: the
        hook also writes Tank.<IsCheatAutoAimEnabled> at offset 0x212 while
        the game is using the live player tank, and restores it on disable."""
        main = r'''
    alignas(16) unsigned char tank[0x220];
    std::memset(tank, 0, sizeof(tank));
    unsigned char* field = tank + kTankCheatAutoAimOffset;
    auto hook = reinterpret_cast<bool (*)(void*, const void*)>(HookAutoAim);
    g_AutoAim.original.store((void*)FakeBoolGet);
    g_FakeIsPlayerTank = true;
    // Disabled: original result, field untouched.
    g_AutoAim.enabled = false;
    assert(hook(tank, nullptr) == false);
    assert(*field == 0);
    // Enabled: returns true and writes the backing field to 1.
    g_AutoAim.enabled = true;
    assert(hook(tank, nullptr) == true);
    assert(*field == 1);
    // Disabled again: the field is restored on the next live call.
    g_AutoAim.enabled = false;
    assert(hook(tank, nullptr) == false);
    assert(*field == 0);
    // Enemy tank: the per-instance gate leaves the field untouched.
    g_FakeIsPlayerTank = false;
    g_AutoAim.enabled = true;
    *field = 0;
    assert(hook(tank, nullptr) == false);
    assert(*field == 0);
    g_AutoAim.enabled = false;
'''
        self._compile(['SyncAutoAimField', 'SyncDamageField', 'HookAutoAim'], main)

    def test_hook_cooldown_returns_zero_when_enabled(self):
        main = r'''
    auto hook = reinterpret_cast<int (*)(void*, const void*)>(HookCooldownTurns);
    g_CooldownTurns.original.store((void*)FakeIntGet);
    // Disabled: original cooldown passes through (bypass).
    g_CooldownTurns.enabled = false;
    assert(hook((void*)0x1, nullptr) == 7);
    // Enabled: 0 cooldown turns.
    g_CooldownTurns.enabled = true;
    assert(hook((void*)0x1, nullptr) == 0);
'''
        self._compile(['HookCooldownTurns'], main)


if __name__ == '__main__':
    unittest.main()
