# Laporan Sweep - Void Mod untuk Tank Stars (com.playgendary.tanks)

Repo: `axellpemula/Void-Mod`, branch `arena/019af3a5-void-mod`.
Sumber kebenaran target: `dump.cs` (Il2CppDumper, 44 MB, 1.217.906 baris, Image 0 `Tanks.dll`, Assembly-CSharp = Image 107).

Aturan yang dipatuhi di seluruh dokumen ini:

- RVA dikutip dengan nomor baris `dump.cs`; satu signature harus match **tepat 1 baris** di kelas yang disebut (diverifikasi skrip, lihat "Hasil assertion").
- Field = offset instance, **bukan** RVA, dan tidak pernah dicampur dalam kolom yang sama.
- Jarak (gap) ke method berikutnya menentukan teknik: **gap < 16 byte → hook** (patch akan menimpa prolog tetangga), **gap ≥ 16 byte → patch** untuk return konstan.

---

## Fase 0 - Audit

### 0a. Audit lokal (dump.cs, sudah dijalankan)

| Item | Hasil | Bukti |
|---|---|---|
| Arsitektur runtime | **64-bit** (arm64 cocok) | Stride field pointer 8 byte pada kelas contoh (`Tank._tankType` 0x20 → `_centerPoint` 0x28, dll.) |
| Assembly game | Image 0 `Tanks.dll`; framework `Azur.*`; `Assembly-CSharp` = Image 107 | header `dump.cs` + daftar `// Image` |
| Class head `TankHealth` | `public class TankHealth : MonoBehaviour` di `dump.cs:34937` | grep `^public class TankHealth :` (bukan `TankHealthPointsMessage` di baris 7319) |
| Export metadata `il2cpp_*` | **Tidak dipakai** - tidak ada fitur port yang butuh routing per-kelas namespace. Perclass gating memakai field offset `TankHealth._isPlayerTank` (0x44) + capture trampoline `Tank.get_IsPlayerTank`. Karena itu mesin tidak bergantung pada keberadaan export `il2cpp_object_get_class` dsb. | desain Fase 2/3 |

### 0b. Audit base APK (dijalankan di CI job `merge`, sebelum injeksi)

`BASE_APK_URL` hanya tersedia sebagai secret repo (dijawab user: sudah ada di secret). Karena itu audit nyata + STOP-gate dijalankan di CI, bukan lokal:

| Item | Cara audit di CI | Gate |
|---|---|---|
| Daftar ABI | `unzip -l base.apk \| grep '^lib/'` | ditampilkan di log |
| Kehadiran `lib/arm64-v8a/libil2cpp.so` | grep path persis | **STOP** - kalau tidak ada, job gagal dengan `::error::` dan tidak ada APK final yang dihasilkan (port engine arm32/Dobby = jalur terpisah, sesuai instruksi) |
| Activity launcher | `aapt dump badging \| grep launchable-activity` | ditampilkan + dipakai untuk patch smali |
| Jumlah dex | hitung `classes*.dex` di zip | menentukan indeks dex mod (`classes{N+1}.dex`) |
| Versi Unity | `strings libil2cpp.so \| grep -E '^20..\\..*..[a-z][0-9]+$'` (best effort) | ditampilkan |
| Export `il2cpp_*` | `nm -D --defined-only libil2cpp.so` | **informatif saja** - mesin tidak bergantung padanya |

---

## Fase 1 - Peta target (tabel fitur final)

Kolom `Server-side?`: **client-only** = state online/PvP bisa di-set ulang server, fitur hanya mempengaruhi simulasi lokal/PvE.

| Fitur (menu) | Kelas | Signature | RVA | Baris | Teknik | Server-side? |
|---|---|---|---|---|---|---|
| Tank HP (current) | TankHealth | `public int get_HealthPoints()` | `0x50F19F4` | 34971 | hook (gap 36) + gate `_isPlayerTank` | client-only di PvP; efektif di PvE |
| Tank HP (current, jalur Tank) | Tank | `public int get_HealthPoints()` | `0x52AD870` | 9866 | hook (gap 24) + gate `get_IsPlayerTank` | sama |
| Tank HP (maks) | TankHealth | `public int get_MaxHealthPoints()` | `0x50F542C` | 34989 | hook (gap 8) + gate | sama |
| Tank HP (maks, jalur Tank) | Tank | `public int get_MaxHealthPoints()` | `0x52AD858` | 9863 | hook (gap 24) + gate | sama |
| No Damage | TankHealth | `public int ApplyHit(int damage, DamageInfo damageInfo)` | `0x50F54AC` | 35005 | hook (gap 320), damage→0 untuk tank pemain | client-only di PvP |
| (gate) player tank | Tank | `public bool get_IsPlayerTank()` | `0x52ADCFC` | 9938 | hook passthrough (gap 124), trampoline dipanggil hook lain | n/a |
| Damage (kelipatan) | Tank | `public float get_DamageMultiplier()` | `0x52AD6B4` | 9801 | hook (gap 8), `orig × slider` + gate pemain | client-only di PvP; efektif di PvE |
| Enemy Damage (kelipatan) | LevelManager | `public float get_EnemyDamageMultiplier()` | `0x51B7C44` | 5975 | hook (gap 24), `orig × slider` (default 1 = identitas) | client-only; **arah semantik belum diuji** (lihat risiko R3) |
| Auto Aim | Tank | `public bool get_IsCheatAutoAimEnabled()` | `0x52AF46C` | 9976 | hook (gap 8) → true + gate pemain **+ tulis field `_isPlayerAutoAimEnabled` di offset 0x212 (dump.cs:9691) dari hook Tank yang hidup** - menangani getter yang di-inline il2cpp | client-only |
| Ready Shot | Tank | `public bool get_IsReadyForShot()` | `0x52AF20C` | 9929 | hook (gap 8) → true + gate pemain | client-only |
| No Cooldown (turn) | WeaponMatchRules | `public int get_CooldownTurns()` | `0x5254A48` | 77369 | hook (gap 8) → 0; struct instance, `this` tak dideref | client-only |
| No Cooldown (start) | WeaponMatchRules | `public int get_StartCooldownTurns()` | `0x5254A40` | 77366 | hook (gap 8) → 0 | client-only |
| No Cooldown (sisa) | ProgressiveWeaponLoadoutSlotState | `public int get_RemainingCooldownTurns()` | `0x520C08C` | 68174 | hook (gap 8) → 0 | client-only |
| No Cooldown (selesai?) | ProgressiveWeaponLoadoutSlotState | `public bool get_IsCooldownFinished()` | `0x520C09C` | 68181 | hook (gap 36) → true | client-only |
| Shots (j tembakan) | LegacyWeaponLoadoutSlotState | `public int get_AvailableShotsCount()` | `0x5210E30` | 68672 | hook (gap 8) → nilai slider | client-only |
| Shot Speed (kelipatan) | Tank | `public float get_WeaponMaxSpeed()` | `0x52AD6C4` | 9808 | hook (gap 60), `orig × slider` + gate pemain | client-only |
| Turn Time (detik) | ArenaLevelTimer | `public float get_RemainingTurnTime()` | `0x520693C` | 67561 | hook (gap 28) → nilai slider | client-only di PvP (server pegang giliran) |
| Turn Time (bacaan internal) | LevelTimer | `public float get_CurrentTimerTime()` | `0x52079F8` | 67661 | hook (gap 8) → nilai slider | client-only |
| Turn Time (durasi konfig) | CommonLevelSettings | `public float get_TimerDuration()` | `0x5246734` | 74229 | hook (gap 8) → nilai slider | client-only |
| No Wind | LevelWeatherManager | `public float get_WindVelocity()` | `0x51F11DC` | 65295 | hook (gap 48) → 0.0f | client-only di PvP; efektif di PvE |
| No Wind | MovementsPhysics | `public float get_WindVelocity()` | `0x539E554` | 12239 | hook (gap 8) → 0.0f | sama |
| No Wind | LevelContext | `public float get_WindVelocity()` | `0x5246B10` | 74484 | hook (gap 8) → 0.0f | sama |
| Bot Accuracy (0..1) | AccuracyDynamicDifficultyService | `public float get_CurrentBotAccuracy()` | `0x522B76C` | 71104 | hook (gap 20) → nilai slider | client-only (AI lokal) |
| Bot Accuracy | DynamicDifficultyData | `public float get_CurrentBotAccuracy()` | `0x52300D8` | 71893 | hook (gap 8); **struct** - `this` pointer struct, tak dideref | client-only |
| Set Coins | CoinsWallet | `public int Get()` | `0x511DD98` | 42802 | hook (gap 120) - drainer antrean | client-only; server dapat menimpa saldo |
| Set Coins (tulis) | CoinsWallet | `private void ChangeCurrency(int amount)` | `0x511DD64` | 42805 | **direct call** (`getAbsoluteAddress` + `IsExecutableTarget`), tidak pernah di-hook | client-only |
| Set Gems | GemsWallet | `public int Get()` | `0x511E058` | 42856 | hook (gap 120) - drainer antrean | client-only |
| Set Gems (tulis) | GemsWallet | `private void ChangeCurrency(int amount)` | `0x511E024` | 42859 | **direct call**, tidak pernah di-hook | client-only |
| Free Chest (tersedia) | ProposalManager | `public bool get_IsTimerChestAvailable()` | `0x51BB2D0` | 6707 | **patch** `20 00 80 52 C0 03 5F D6` (return true, gap 172) | client-only; pemberian crate bisa dicek server |
| Free Chest (waktu) | ProposalManager | `public TimeSpan get_TimerChestTimeNeed()` | `0x51BB37C` | 6718 | **patch** `00 00 80 52 C0 03 5F D6` (return 0 = TimeSpan nol, gap 280) | client-only |
| XP Boost (kelipatan) | UserProgressionService | `public void ChangeExperience(int delta)` | `0x53B13CC` | 116197 | hook (gap 728), delta positif × slider (maks 1000, clamp INT_MAX) | client-only; server bisa menolak XP |
| No Ads | lihat 14 baris `docs/dump-inventory.tsv` (No Ads *) | policy + manager + SDK | `0x516D750` +13 lain | 51771+ | **14 patch** satu toggle: `AdvertisingAccessPolicy` (`IsAdsDisabled`/`IsNoAdsActive`→true, `CanShowInterstitial`/`CanShowRewarded`→false), `AdvertisingManager` (`CanShowAd`/`IsVideoAvailable`→false), `AdvertisingNecessaryGameData.IsNoAdsActive`→true, `MaxSdkAndroid` (`Is*Ready`→false, `ShowInterstitial`/`ShowRewardedAd`→ret), banner `BannerClient`/`AdManagerBannerClient` (`LoadAd`/`ShowBannerView`→ret) | client-only (menutup interstitial, rewarded, banner) |

### Field offsets (bukan RVA)

| Field | Kelas | Offset instance | Baris dump.cs | Dipakai untuk |
|---|---|---|---|---|
| `_isPlayerTank` (bool) | TankHealth | `0x44` | 34947 | gate "hanya HP/damage pemain": byte dibaca langsung dari `instance + 0x44` |

### Ringkasan teknik

- **29 hook** (InstallValueHook, pola `CHookFunction` dipertahankan) + **1 hook passthrough** (capture trampoline `get_IsPlayerTank`) - semua target ber-gap < 16 byte ATAU nilainya dinamis (slider/kelipatan/gate).
- **16 patch** MakePatch (return konstan/ret, semua gap ≥ 16 byte): Free Chest ×2 + No Ads ×14.
- **2 direct call** (setter wallet - tidak pernah di-hook, sesuai prioritas getter > setter).
- Tidak ada fitur yang butuh export `il2cpp_*` metadata.

---

## Fase 2 - Native

- `app/src/main/jni/native_imgui.cpp`: seluruh tabel hook/patch Subway Surfers diganti target Tank Stars di atas. Pola yang **dipertahankan persis** (dicek md5 terhadap HEAD): `MakePatch`, `InstallValueHook`, `ValueHook<T>`, `GetHookOriginal`, `CallValueHook`, `IsExecutableTarget`, `g_HookInstallMutex`, `g_ContextMutex`, `hack_thread` (tunggu `isLibraryLoaded` → install di bawah mutex → `g_PatchesReady = true`), `RenderMenuBubble`, blok lisensi UI, seluruh JNI view (`nativeInit/Render/Resize/...`), `DisableLicensedFeatures` dipanggil dari `nativeLicenseState(false)`.
- Setiap baris install membawa komentar `dump.cs:<baris>`.
- `LicenseNative.cpp` (baru): endpoint, slug `tankstars`, versi `0.2.0`, public key (placeholder) dibungkus `OBFUSCATE(...)`; getter `GetLicenseConfig` didaftarkan lewat `RegisterNatives` di `JNI_OnLoad` pada class `com.aide/imgui/ImGuiGLSurfaceView` (nama class dijaga keep-rule native methods). `Android.mk` menambah `LicenseNative.cpp`.
- `ImGuiGLSurfaceView.java` menambah deklarasi `static native String nativeLicenseConfig(int index);` (tanpa simbol ekspor `Java_*`).

Asumsi yang dicatat (keputusan paling konservatif + dokumentasi):

1. **A1 - ChangeCurrency = delta, bukan set absolut.** Nama `ChangeCurrency(int amount)` berdampingan dengan `Spend(int)`/`Add(int)` (kemungkinan besar memanggilnya dengan ±amount). Pemakaian: `delta = target - Get()` lalu `ChangeCurrency(delta)`. Jika ternyata absolut, efeknya nilai saldo jadi salah dan akan terlihat langsung saat uji perangkat (langkah 4 di bawah) - tidak berbahaya, tinggal ganti ke pemanggilan langsung `ChangeCurrency(target)`.
2. **A2 - Enemy Damage default 1.0 (identitas).** Arah semantik `LevelManager.EnemyDamageMultiplier` (damage *dari* musuh vs damage *ke* musuh) tidak bisa ditentukan dari signature. Default identitas = mengaktifkan toggle tidak mengubah apa pun sampai user menggeser slider; arah salah akan terlihat saat uji (musuh makin kuat → geser ke bawah).
3. **A3 - Public key = placeholder.** User memilih "pakai placeholder"; nilai repo lama `MCowBQYDK2VwAyEAKgIC...` dipakai sebagai placeholder. **Ganti dengan public key panel yang asli sebelum produksi** - kalau tidak, verifikasi tanda tangan selalu gagal.
4. **A4 - Tidak ada routing namespace.** Fitur power-up SYBO tidak dipertahankan; tidak ada padanan per-class config di wishlist Tank Stars, sehingga mesin sengaja tidak memakai `il2cpp_object_get_class` dsb.

## Fase 3 - Menu

5 halaman (label pendek, tanpa istilah IL2CPP/RVA): **Player** (Tank HP, No Damage, Damage, Enemy Damage), **Weapon** (Auto Aim, Ready Shot, No Cooldown, Shots, Shot Speed), **Match** (Turn Time, No Wind, Bot Accuracy), **Economy** (Coins/Gems set, Free Chest, XP Boost), **Misc** (No Ads + keterangan "Semua iklan (interstitial, rewarded, banner)"). Semua kontrol memakai `BeginDisabled(!state.available)`; `DisableLicensedFeatures()` me-reset **27 flag** + antrean wallet + me-restore **16 patch** saat lisensi hilang.

## Fase 4 - Lisensi & obfuscasi

- `buildTypes.release`: `minifyEnabled true`, `shrinkResources true`, `proguard-android-optimize.txt`, `-repackageclasses 'o'`, `-allowaccessmodification`, `debuggable false`.
- `proguard-rules.pro`: keep native methods (`-keepclasseswithmembernames`), keep Ed25519 (`net.i2p.crypto.eddsa`), keep `com.aide.imgui.MainActivity` + `Start(Context)` (dibutuhkan string smali merge).
- Signing dari env (`KEYSTORE_BASE64`/`KEYSTORE_PASSWORD`/`KEY_ALIAS`/`KEY_PASSWORD`); `mapping.txt` diupload sebagai artifact.
- **Gate CI (job build)**: gagal kalau `strings classes*.dex` memuat `xlooppanelid.vercel.app`, `/api/validate`, prefix `MCowBQYDK2Vw`, slug `tankstars`, atau `LicenseClient`. Verifikasi `MainActivity` + `Start` via `dexdump`.
- Manifest mod **tidak** punya intent-filter MAIN/LAUNCHER (anti ikon ganda); `INTERNET` tetap ada.

## Fase 5 - CI

- **Job `build`** (push/PR/dispatch): `git diff --check` → `tests/test_dump_features.py` → JDK17 (SDK manager) → Gradle 7.6 → JDK11 (AGP 7.4.2) → `LicenseTimeTest` → `assembleRelease` (trap `::error::` 3000 byte terakhir) → gate dex lisensi → dexdump `MainActivity` → upload APK + `mapping.txt`. `permissions: contents: read`.
- **Job `merge`** (hanya `workflow_dispatch`, `needs: build`): unduh `BASE_APK_URL` (gagal jelas kalau secret kosong) → **audit Fase 0 + STOP gate `arm64-v8a/libil2cpp.so`** → apktool **2.9.3** (URL pin + sha256 `7956eb04194300ce0d0a84ad18771eebc94b89fb8d1ddcce8ea4c056818646f4` + assert size 23254968) → decode → patch smali `onCreate` activity launcher (`invoke-static {p0}, Lcom/aide/imgui/MainActivity;->Start(Landroid/content/Context;)V` setelah `invoke-super`) → rebuild (fallback `--use-aapt1`) → injek `classes{N+1}.dex` + `lib/arm64-v8a/libnative_imgui.so` → `zipalign -p 4` → `apksigner sign` → `apksigner verify --print-certs` → upload `final.apk`.
- Tidak ada plugin/aplikasi yang tidak di-pin (Gradle 7.6, NDK 25.2.9519653, build-tools 29.0.3, apktool 2.9.3+checksum).

## Hasil assertion (lokal, 2026-12-22)

`python3 tests/test_dump_features.py` → **28/28 lulus** (termasuk `test_settings_page_and_config` baru), meliputi:

1. 32 target: signature match **tepat 1 baris**, kelas sesuai, RVA ada di `native_imgui.cpp`.
2. Anti-fabricasi: semua hex yang dipakai `InstallValueHook`/`MakePatch`/`getAbsoluteAddress` ada di `dump.cs`.
3. Gap ketiga `MakePatch` ≥ 16 byte (172/280/24).
4. Field `_isPlayerTank` = 0x44 ada di `dump.cs:34947` dan dipakai sebagai gate.
5. Menu: 6 halaman (termasuk Settings) + 15 label fitur + label Settings ada; tidak ada sisa Subway (Jump No Limit, SYBO, Power-ups, ...); tidak ada label UI berisi RVA/il2cpp.
6. Wiring lisensi: `LicenseClient.java` tanpa literal (endpoint/slug/key), 4× `nativeLicenseConfig`, `LicenseNative.cpp` berisi `OBFUSCATE` untuk keempat material, `RegisterLicenseNatives(env)` dipanggil dari `JNI_OnLoad`, `LicenseClient` tidak mendeklarasikan native method, manifest tanpa LAUNCHER, proguard/gradle sesuai spesifikasi, `DisableLicensedFeatures` me-reset 27 flag + 16 patch + 2 antrean, gate `g_LicenseValid` berada sebelum blok halaman fitur; auto-save key (`PREF_KEY`/`saveKey`) + grace transient (`responseParsed`/`definitive`/`RETRY_MS`) ter-assert; offset auto-aim `kTankCheatAutoAimOffset = 0x212` cocok `dump.cs:9691`.
7. Harness g++ (badan hook asli dikompilasi terhadap mock): bypass `ApplyHit` (disabled → damage diteruskan; enabled+pemain → 0; enabled+musuh → diteruskan), antrean wallet (`ChangeCurrency(delta)` + drain + re-read + guard re-entransi), kelipatan XP (positif ×N, negatif lewat, clamp INT_MAX), kelipatan Damage (gate pemain), `CooldownTurns` → 0 saat aktif / nilai asli saat nonaktif.

`git diff --check` → bersih.

## Hasil CI (final)

| Run | Trigger | Hasil |
|---|---|---|
| 51125496577 | pull_request #1 | build gagal: `AY_OBFUSCATE` → diganti `OBFUSCATE` (6 file) |
| 51127460461 | pull_request #1 | build gagal: sintaks R8 eddsa rule |
| 51128252277 | pull_request #1 | build gagal: lintVital ExpiredTargetSdkVersion → lint disable |
| 51129146762 | pull_request #1 | build gagal: Maven Central 429 (transient) |
| 51130143853 | pull_request #1 | build + gate lisensi lulus; gagal di dexdump check |
| 51131694439 | pull_request #1 | **build hijau** (dexcheck: raw string-pool fallback); PR #1 di-merge |
| 51132507003 | dispatch main | build hijau; merge gagal: sdkmanager butuh Java 17 |
| 51134402355 | dispatch main | merge gagal: glob `mod-out/*.apk` salah (artifact v4 pakai LCA path) |
| **51136500902** | **dispatch main** | **build ✓ + merge ✓ — APK final signed & verified** |

Artifacts run 51136500902:
- `Mod-Void-release-15` (570.626 byte): `app-release-unsigned.apk` + **`mapping.txt`** (retensi 14 hari).
- `TankStars-Mod-final-15` (**130.786.787 byte**): APK Tank Stars + mod ter-merge, **ter-sign + `apksigner verify --print-certs`** (retensi 30 hari).

Pipeline merge yang terbukti di CI: base APK 183 MB dari `BASE_APK_URL` → audit Fase 0 (241 export `il2cpp_*`, `lib/arm64-v8a/libil2cpp.so` ada) → apktool 2.9.3 (sha256 cocok) → patch `onCreate` launcher `UnityPlayerActivity` (smali_classes10) → rebuild (fallback aapt1) → inject dex mod di indeks bebas + `lib/arm64-v8a/libnative_imgui.so` → `zipalign -p 4` → `apksigner` → verify.

## Perbaikan rilis 2 (laporan bug pengguna)

Empat keluhan ditangani dengan akar masalah berikut:

1. **Keyboard tidak bisa dipakai di input ImGui.** Input teks memakai dialog
   EditText + IME (`dialogTextInput`); `showSoftInput()` dipanggil sekali
   dengan `SHOW_IMPLICIT` dan bisa ditolak saat jendela dialog baru muncul /
   game merebut fokus. Perbaikan: `showImeWithRetry` (retry backoff 250 ms
   bertingkat, maks 6 percobaan), listener `onWindowFocusChangeListener`
   (tampilkan ulang saat fokus kembali), dan log `VoidMod` di setiap kegagalan
   (`input dialog ...` / `IME refused to show`) supaya kegagalan perangkat
   bisa didiagnosis dari logcat.
2. **Auto Aim tidak berfungsi.** Hook getter `get_IsCheatAutoAimEnabled`
   (gap 8) bisa dilewati kalau il2cpp meng-inline getter mungil itu ke dalam
   kode aiming. Perbaikan: selain hook, `SyncAutoAimField` menulis byte
   backing field `Tank.<IsCheatAutoAimEnabled>` di **offset 0x212**
   (dump.cs:9691) - setara cheat bawaan `CheatProvider.SetPlayerAutoAim` -
   dipanggil hanya dari hook instance Tank yang sedang dipakai game (probe
   `get_IsPlayerTank`, HP, damage, ready-shot, shot-speed), jadi tidak pernah
   menyentuh pointer basi. Restore ke 0 saat toggle dimatikan.
3. **Fitur kadang work kadang nggak.** Akar masalah: `LicenseClient` me-refresh
   validasi tiap 5 menit dan **exception apa pun** (timeout, koneksi putus,
   5xx, 429) menjatuhkan `licenseState(false)` → `DisableLicensedFeatures()`
   → semua flag + patch di-reset di tengah main. Perbaikan: bedakan
   **transient** (sebelum/bukan respons server yang sah - sesi dipertahankan,
   retry tiap 30 detik) vs **definitif** (server menjawab penolakan <500
   selain 429, atau key kedaluwarsa - hanya saat itu sesi diakhiri). Sesi
   aktif tidak pernah mati karena gangguan jaringan.
4. **No Ads memblokir semua iklan.** Dari 1 patch (`get_CanShowInterstitial`)
   menjadi **14 patch dalam satu toggle**: kebijakan (`IsAdsDisabled`,
   `IsNoAdsActive`, `IsNoAdsActive` necessary-data → true; `CanShowRewarded`
   → false), gate manager (`CanShowAd`, `IsVideoAvailable` → false), SDK
   AppLovin MAX (`Is*Ready` → false, `ShowInterstitial`/`ShowRewardedAd` →
   `ret`), dan klien banner Google Mobile Ads (`LoadAd`/`ShowBannerView` →
   `ret`). Semua gap ≥ 16 byte, ter-restore saat lisensi hilang.
   Bonus: **auto-save key** - key yang pernah valid disimpan di prefs privat
   (`mod_cfg`/`saved_key`) dan auto-login saat game dibuka; key ditulis hanya
   oleh validasi sukses dan dihapus saat penolakan server yang cocok.

Verifikasi: `tests/test_dump_features.py` **24/24** (target14 patch No Ads
cocok 1 baris di kelas benar; gap ≥16; offset 0x212; harness `SyncAutoAimField`
bypass/aktif/gate musuh; auto-save + grace transient ter-assert).

## Perbaikan rilis 3 (bug ke-6: toggle redup nondeterministik)

**Gejala:** beberapa fitur kadang tidak bisa diaktifkan (UI agak redup),
daftar fitur yang kena berbeda tiap launch; relog membantu sebagian.

**Akar (audit CustomHook + `hack_thread`):** setiap hook/patch dipasang
**sekali jalan** saat `libil2cpp.so` terdeteksi, tanpa retry:

- CustomHook mencoba veneer near (`B` 4-byte) lalu jatuh ke stub absolut
  (16/20 byte). Pilihan tiap launch bergantung keberuntungan `mmap` +
  tekanan memori saat boot game → **pasangan prolog <20 byte** (gap 8/16)
  bisa bertabrakan saat fallback → `UNSAFE`/prolog rusak → fitur gagal;
- `mmap`/`mprotect`/`/proc/self/maps` transient saat boot → `NOMEM`,
  `PROTECT`, atau target belum `executable` → pass pertama melewatkan
  target;
- `available` (alias abu UI) di-chain satu kali → satu kegagalan
  mengabukan seluruh grup tanpa pemulihan.

**Fix di `native_imgui.cpp` (tanpa menyentuh `jni/CustomHook/`):**

1. **Sentinel**: tunggu maks30 detik sampai RVA tertinggi yang di-hook
   (`0x53B13CC`) benar-benar berada di region executable yang terbaca —
   pass pertama tidak lagi jalan saat peta belum siap.
2. **`TryInstallValueHook` + antrean `g_InstallRetries`**: setiap hook
   yang gagal (atau target belum siap) didaftarkan untuk dicoba ulang;
   `RetryPatch` melakukan hal sama untuk patch konstan (Free Chest/No
   Ads tetap melepas antreannya saat toggle aktif).
3. **`ValueHook.installed` + `FinalizeAvailability()`**: rantai
   `available` dihitung ulang dari hasil mentah, idempotent — dipanggil
   setelah pass pertama dan setiap ronde retry, sehingga hook yang baru
   berhasil meng-un-grey seluruh grupnya.
4. **Loop retry**: hingga20 ronde, jeda1 detik, kunci per-uptemuan
   (`g_ContextMutex` → `g_HookInstallMutex`, urutan sama dengan pass
   pertama). Tiap percobaan **me-roll ulang** keputusan veneer CustomHook,
   sehingga tumpang-tindih prolog gap8/16 pada launch pertama sembuh saat
   percobaan kedua memperoleh halaman near4-byte. Sisa gagal dicatat
   `LOGE` - tanpa jalan pintas, tanpa mengubah urutan install.

Aturan misi tetap: **gap<16 → hook** (cooldown tidak dikonversi ke
patch).

Verifikasi: `tests/test_dump_features.py` **25/25** (target, gap ≥16,
offset 0x212, harness, auto-save, plus cakupan retry/sentinel/`installed`);
`git diff --check` tetap bersih.

## Perbaikan rilis 4 (laporan bug pengguna: auto-save key + Damage)

### 1. Auto-save key tidak berfungsi

Tiga kelemahan nyata di `LicenseClient.java`:

1. **Penulisan async (`apply()`)** - key bisa hilang kalau proses game
   di-kill tepat setelah login sebelum flush ke disk.
2. **Tap Login dibuang diam-diam** saat auto-login masih berjalan
   (`if (inFlight) return;`) - pengguna menekan Login, tidak terjadi
   apa-apa, lalu mengira key tidak tersimpan.
3. **Auto-login yang ditolak "definitif" menghapus key tersimpan** -
   respons 4xx apa pun ber-body JSON (gangguan infra, redeploy) dianggap
   penolakan final dan `clearSavedKey()` dipanggil - launch berikutnya
   harus login ulang.

Perbaikan:

- `commit()` sinkron untuk `saveKey`/`clearSavedKey` (+ logcat
  sukses/gagal); key sudah di disk sebelum UI melapor sukses.
- `pendingLogin`: tap selama request berjalan membatalkannya
  (`generation++`) dan mengirim key tepat setelah request selesai -
  tidak pernah hilang.
- Key tersimpan hanya dihapus saat `key_expired` atau penolakan key yang
  baru diketik pengguna (`userTyped`); auto-login/refresh yang kena
  gangguan infra mempertahankannya.
- Logcat tag `VoidMod`: auto-login start, transient, rejected, antrean -
  tanpa pernah mencatat materi key.

### 2. Damage "kadang-kadang"

Dua akar masalah:

1. **Instalasi hook** (bug ke-6, rilis 3) - pasangan rapat
   `0x52AD6B4` (Damage) <-> `0x52AD6C4` (ShotSpeed) hanya bisa dipasang
   lewat veneer near dan bisa gagal sementara saat boot; sudah ditangani
   sentinel + retry.
2. **Getter di-inline il2cpp** - `Tank.<DamageMultiplier>` (dump.cs:9681,
   offset 0x204) dibaca langsung oleh sebagian jalur damage tanpa
   memanggil getter, sehingga hook getter tidak menjangkau jalur itu
   (pola yang sama persis dengan auto-aim 0x212).

Perbaikan: `SyncDamageField` menulis field di setiap situs hook Tank
yang hidup (6 titik + di dalam `HookTankDamage`), menangkap base pada
sentuhan pertama, menerapkan `base x slider`, dan mengembalikan base
saat toggle dimatikan. `HookTankDamage` mengembalikan produk absolut
yang sama - hanya dikali sekali, bukan `original x slider` yang akan
menggandakan dengan field yang sudah disinkronkan.

### 3. Shots & Shot Speed (penjelasan fitur)

- **Shots** = `LegacyWeaponLoadoutSlotState.get_AvailableShotsCount`
  (dump.cs:68672, field `0x1C` dump.cs:68660): jumlah peluru tersisa
  pada slot senjata di loadout. Toggle mengembalikan 999 - amunisi slot
  hampir tak terbatas selama match.
- **Shot Speed** = `Tank.get_WeaponMaxSpeed` (dump.cs:9808, property
  dump.cs:9702): kecepatan maksimum proyektil senjata. Slider x1-x10
  mengalikan kecepatan itu - peluru lebih cepat, lintasan lebih datar.

Verifikasi: `tests/test_dump_features.py` **27/27** (harness field-sync
Damage, cakupan auto-save, wiring); `git diff --check` bersih.

## Perbaikan rilis 5 (redesign UI total + halaman Settings)

Permintaan user: bangun ulang tampilan ImGui total (modern, bukan sekadar ganti warna) + menu Settings (skala menu, skala gelembung, warna tema, Config import/export).

1. **Sistem desain baru** (`native_imgui.cpp`): semua dimensi lewat `U(x) = x × density × menuScale`; palet `Theme` turunan dari satu warna aksen (`ApplyAccent`); `ApplyUiStyle()` membangun ulang style (rounding 14/12/10, WindowPadding (0,0), `ScaleAllSizes`, `FontScaleMain/Dpi`) hanya saat skala berubah — warna diterapkan tiap frame agar edit tema langsung terlihat.
2. **Widget kustom**: `ToggleRow` (track pill 44×24 + knob, hover halus, redup via `DisabledAlpha`), `CardBegin/CardEnd` (kartu rounded via `ImDrawListSplitter` 2-channel: latar+border di belakang konten), `NavigationItem` (pill + bar aksen), `AccentButton`. `PatchGroupCheckbox` dipertahankan verbatim (kontrak gate lisensi).
3. **Chrome menu**: jendela `NoTitleBar|NoMove` + title bar custom (hairline gradien aksen, drag via invisible button, emblem, "VOID MOD", chip FPS, chip lisensi LIFETIME/tanggal/countdown, tombol X); sidebar rail `U(112)` di layar lebar, chip nav 2–3 kolom bila lebar < `U(580)`; layar lisensi (input key + Paste/Login) tetap di posisi gate yang sama.
4. **Bubble baru**: squircle gradien vertikal aksen→gelap, ring pulse `sin`, emblem split-V; skala terpisah `g_BubbleScale` (0.50–2.00×).
5. **Halaman Settings** (indeks 5): Tampilan — slider `Menu Scale` (0.70–1.50) + `Bubble Scale`; Tema — 5 preset + `ColorEdit3` kustom; Config — `Export Config` / `Import Config` / `Reset Defaults` (reset memanggil `DisableLicensedFeatures()`).
6. **Config via clipboard**: `SerializeConfig()` (semua state fitur + settings) → JNI `nativeConfigAction/Text` → Java `copyToClipboard`; import: Java `readClipboard` → `nativeConfigImport` → `ApplyConfig` (tolak tanpa header `voidmod=1`; JNI cek `g_LicenseValid` lagi). Persist ke disk **hanya settings** (`voidmod.cfg` sibling `imgui.ini`: menuScale/bubbleScale/accent), simpan tertunda 1 detik — fitur tidak pernah ditulis ke disk (anti-bypass lisensi).
7. **Kontrak dijaga**: urutan gate lisensi identik (`if (!g_LicenseValid)` sebelum `DrawFeaturePage`); semua label 15 fitur + 6 halaman; anti-leftover; harness kompilasi hook tetap lulus.

**Verifikasi lokal:** `python3 tests/test_dump_features.py` → **28/28**; `g++ -fsyntax-only -std=c++17 -Wall -Wextra` terhadap imgui/KittyMemory/CustomHook asli + stub Android (jni.h, android/log.h, android/keycodes.h, GLES3/gl3.h) → 0 error, 0 warning dari file utama; `git diff --check` bersih. `dump.cs`, `jni/imgui`, `KittyMemory`, `CustomHook`, `Includes/`, compileSdk/AGP/NDK tidak disentuh.

## Sisa risiko

- **R1 - Belum diuji di perangkat.** Semua verifikasi bersifat static/harness. Uji perangkat wajib sebelum klaim bekerja (langkah di bawah).
- **R2 - Versi build game.** RVAs hanya berlaku untuk dump/base APK yang cocok. Kalau update game mengubah `libil2cpp.so`, semua offset harus dihitung ulang dari dump baru (audit CI mem-verifikasi keberadaan file-nya, bukan hash build).
- **R3 - Arah `EnemyDamageMultiplier`** tidak pasti (asumsi A2). Default identitas 1.0; salah arah = terlihat saat uji, bukan crash.
- **R4 - Semantics `ChangeCurrency`** (asumsi A1) - terlihat langsung saat uji saldo.
- **R5 - Softlock timer.** `Turn Time` membekukan bacaan sisa waktu; giliran yang menunggu waktu habis (forfeit) tidak akan pernah berakhir sampai toggle dimatikan. Selalu matikan sebelum keluar match.
- **R6 - Public key placeholder** (asumsi A3) - login akan gagal sampai key asli dipasang.
- **R7 - Patch `Free Chest`/`No Ads`** adalah return konstan/ret di fungsi target; kalau game memakai jalur SDK yang tidak melewati gate (mis. module ads yang dipanggil langsung tanpa `CanShowAd`), sebagian iklan bisa lolos (tidak crash). No Ads kini menutup 14 titik (policy/manager/SDK/banner) sehingga sisa risiko menyusut.
- **R9 - Keyboard input ImGui** memakai dialog EditText + IME; retry + focus-listener sudah dipasang, tapi kalau perangkat menolak IME tetap butuh logcat filter `VoidMod` (lihat log `IME refused to show`).
- **R10 - Auto Aim** kini menulis field `Tank` offset 0x212 (setara cheat bawaan game `SetPlayerAutoAim`); kalau aim-assist game membaca state lain yang belum terpetakan, efeknya perlu iterasi lagi - laporkan hasil di langkah uji 6.
- **R12 - Enemy Damage.** `LevelManager.get_EnemyDamageMultiplier` (dump.cs:5975) tidak punya field backing terverifikasi di kelasnya (kandidat `LevelStarter.EnemyDamageMultiplier` dump.cs:64870 beda objek) - kalau getter ini juga di-inline di sebagian jalur, toggle Enemy Damage bisa tetap intermittent setelah retry; penanganannya butuh bukti method body yang tidak tersedia di dump.
- **R8 - PvP.** Semua fitur ditandai client-only; state server (saldo, XP, giliran, damage hasil hitung ulang server) menang. Gunakan akun uji, bukan akun utama.

## Langkah uji perangkat

1. **Backup** akun game (login/progress tersinkron) sebelum memasang APK final dari artifact `TankStars-Mod-final-*`.
2. Pasang APK final, buka game → bubble mod muncul → **Login** dengan key panel (setelah public key asli terpasang). Tutup dan buka game lagi → harusnya **auto-login** tanpa mengetik key (auto-save).
3. Catat saldo awal (Coins/Gems) dan HP tank di layar.
4. **Economy**: Set Coins 50000 → buka layar wallet/kembali ke base → nilai baru terbaca? Ulangi Gems. Kalau tidak berubah → asumsi A1 salah, laporkan (fix: panggil `ChangeCurrency(target)` langsung).
5. **Player**: aktifkan Tank HP 5000 → HP bar = 5000/5000; aktifkan No Damage → tembakan musuh tidak mengurangi HP (PvE). Matikan Damage/Enemy Damage untuk lihat arah pengaruhnya (asumsi A2).
6. **Weapon**: No Cooldown → tembak beruntun tanpa jeda; Shots turun-tapi tak habis; Auto Aim → bidikan mengikuti/target snap (field cheat bawaan game dipaksa aktif; kalau tidak berubah → kirim logcat, lihat R10); Shot Speed 5× jelas lebih cepat.
7. **Match**: Turn Time 300 → timer giliran melompat ke ~300 dan tidak turun ke 0 (matikan sebelum selesai match, lihat R5); No Wind → lintasan peluru tanpa angin; Bot Accuracy 0 → bot meleset terus.
8. **Economy**: Free Chest → chest timer tersedia langsung; XP Boost 10 → XP match ~10× (catat XP sebelum/sesama; server bisa menolak, client-only).
9. **Misc**: No Ads → nyalakan sebelum main: interstitial, rewarded ("tonton iklan") dan banner semuanya tidak muncul lagi (tombol reward jadi tidak tersedia/nyaris tak berfungsi - memang disengaja, semua iklan diblokir).
10. **Lisensi hilang**: matikan key/reset → semua toggle mati, patch ter-restore (cek Free Chest/No Ads kembali nonaktif).
11. Laporkan hasil tiap langkah (terutama 4, 5, 8) untuk menutup/R3-R5.

## File yang diubah (port ini)

| File | Perubahan |
|---|---|
| `app/src/main/jni/native_imgui.cpp` | tabel hook/patch + halaman menu + `DisableLicensedFeatures` diganti target Tank Stars; `JNI_OnLoad` memanggil `RegisterLicenseNatives` |
| `app/src/main/jni/LicenseNative.cpp` | **baru** - material lisensi `OBFUSCATE` + `RegisterNatives` |
| `app/src/main/jni/Android.mk` | sumber `LicenseNative.cpp` |
| `app/src/main/java/com/aide/imgui/ImGuiGLSurfaceView.java` | deklarasi `nativeLicenseConfig(int)`; dialog input + IME retry/fokus/log diagnosa (perbaikan keyboard) |
| `app/src/main/java/com/aide/imgui/LicenseClient.java` | literal endpoint/slug/versi/key → getter native; auto-save key + retry transient (perbaikan sesi) |
| `app/src/main/AndroidManifest.xml` | intent-filter MAIN/LAUNCHER dihapus |
| `app/build.gradle` | release: minify+shrink+signing dari env |
| `app/proguard-rules.pro` | aturan keep/repackage/allowaccessmodification |
| `.github/workflows/build.yml` | job build (release+gate lisensi+dexdump) + job merge (audit+apktool+injek+sign) |
| `tests/test_dump_features.py` | 45 target (32 awal + 13 No Ads baru) + harness (termasuk `SyncAutoAimField`) + wiring lisensi + auto-save |
| `docs/sweep-report.md` | dokumen ini |
| `docs/dump-inventory.tsv` | inventaris target terverifikasi (pengganti inventaris Subway) |
| `AGENTS.md`, `README.md` | aturan kerja + cara build/pakai diperbarui |
