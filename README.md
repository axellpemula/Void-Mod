# Void Mod - Stumble Guys

Mod overlay ImGui untuk **Stumble Guys** (Scopely, Unity IL2CPP + Quantum ECS,
hanya `arm64-v8a`). Dump bersumber dari `dump.cs` (Image 0 `Stumble.Runtime`,
Image 1 `quantum.code`) - identitas dan versi game selalu dibaca dari header
`// Image 0` dump, bukan dari ingatan. Build 100% lewat GitHub Actions; APK
final adalah gabungan base APK game + mod (dex baru + `libnative_imgui.so` +
patch smali launcher).

## Fitur

| Halaman | Kontrol |
|---|---|
| Player | Move Speed (1-3x), Jump Height (1-5x), Infinity Jump, Low Gravity, Fly (1-5x), Dash Boost (1-3x), Slow Fall, No Stun, Godmode |
| Round | Eliminate Opponents, Instant Qualify |
| Match | Status gameplay + hasil capture (local player, round manager, jumlah pemain) |
| Economy | Catatan: currency/shop tervalidasi server - tidak ada perubahan lokal |
| Misc | About / catatan lisensi |

Semua fitur **client-only**: sim Quantum berjalan di client, tetapi server
bisa merekonsiliasi (terutama Instant Qualify). Currency, gems dan pembelian
shop dipegang server - tidak ditawarkan di mod (jujur, bukan disembunyikan).

Teknik per target (RVA + baris `dump.cs` + gap + asumsi): [`docs/sweep-report.md`](docs/sweep-report.md),
inventaris target: [`docs/dump-inventory.tsv`](docs/dump-inventory.tsv).

## Build (GitHub Actions)

1. **Job `build`** jalan otomatis di push/PR ke `main`:
   - menjalankan `tests/test_dump_features.py` (target dump + gap hook + menu + wiring lisensi + harness hook),
   - `assembleRelease` (R8 minify + shrink; signing aktif kalau secret keystore ada),
   - **gate lisensi**: build gagal kalau `strings classes*.dex` memuat host endpoint,
     `/api/validate`, prefix `MCowBQYDK2Vw`, slug, atau `LicenseClient`,
   - verifikasi `MainActivity` + `Start` via `dexdump`,
   - upload artifact `Mod-Void-release-<run>` (APK + `mapping.txt`).
2. **Job `merge`** (hanya `workflow_dispatch`, butuh secret `BASE_APK_URL`):
   - audit base APK (ABI, jumlah dex, activity launcher, versi Unity, export `il2cpp_*`)
     + **STOP** kalau `lib/arm64-v8a/libil2cpp.so` tidak ada,
   - apktool 2.9.3 (pin URL + sha256), patch `onCreate` launcher →
     `invoke-static {p0}, Lcom/aide/imgui/MainActivity;->Start(Landroid/content/Context;)V`,
   - injeksi dex mod di indeks bebas berikutnya + `lib/arm64-v8a/libnative_imgui.so`,
   - `zipalign -p 4` + `apksigner` + `apksigner verify --print-certs`,
   - upload artifact `Mod-Void-Game-final-<run>`.

Secret yang dibutuhkan repo: `BASE_APK_URL` (base APK game yang sama dengan
sumber `dump.cs`), `KEYSTORE_BASE64`, `KEYSTORE_PASSWORD`, `KEY_ALIAS`,
`KEY_PASSWORD`.

## Lisensi

Login key dari panel dilakukan di dalam mod. Endpoint, slug (`stumble-guys`),
versi (`0.1.0`) dan public key **hanya** ada di `app/src/main/jni/LicenseNative.cpp`
di balik `OBFUSCATE`, dibaca runtime lewat `nativeLicenseConfig` yang
didaftarkan `RegisterNatives` di `JNI_OnLoad` - tidak ada satu pun literal
tersebut di `classes.dex`. Public key saat ini **placeholder**; ganti dengan key
panel yang asli sebelum dipakai produksi. (Panel harus mengenal slug
`stumble-guys` versi `0.1.0` - konfigurasi ada di sisi panel.)

Key yang sudah pernah **valid disimpan otomatis** di prefs privat aplikasi;
buka game lagi → auto-login tanpa mengetik ulang. Gagal jaringan sesaat
(timeout/5xx/rate-limit) **tidak** mengakhiri sesi - refresh tiap 5 menit hanya
menonaktifkan fitur kalau server benar-benar menolak key atau key kedaluwarsa.

## Kontrak game-thread

Tombol (Eliminate Opponents, Instant Qualify) hanya menaruh flag atomik;
eksekusi game berjalan di **game thread** lewat drain `RunQueuedActions()`
dari hook state (`GameManager.OnGameplayStateChanged`), hook tick
(`MovementSystem.Update`) dan hook data pemain (`SetGameState`/`IsPlaying`).
Kehilangan lisensi membuang antrian dan mematikan semua toggle. Sync field
(`Move Speed`/`No Stun`/`Godmode`) menulis komponen `FallGirl` milik pemain
lokal saja (gerbang EntityRef), menyimpan nilai pristine saat terlihat pertama
kali dan mengembalikannya saat toggle/matikan (dirty-flag - nilai yang diubah
game sendiri saat toggle off tidak pernah ditimpa).

## Uji perangkat (ringkas)

1. Backup akun, pasang `Mod-Void-Game-final-*`, Login key (sekali saja - sesudahnya auto-login).
2. Buka menu mod → halaman Match: tunggu `Local player: ready` (state hook aktif saat transisi layar).
3. Player: aktifkan Move Speed 2x + No Stun + Godmode di round; gerakan harus terasa lebih cepat, stun/ko tidak aktif.
4. Round: masuk round sampai `Players captured: N` > 0 → Eliminate Opponents; Instant Qualify **best-effort** (server bisa merekonsiliasi).
5. Reset lisensi → semua toggle mati dan antrian dibuang.
6. Kalau keyboard tidak muncul saat mengetik di field mod, kirim logcat filter
   `VoidMod` (ada log `IME refused to show` / `input dialog` untuk diagnosa).

Risiko yang belum diverifikasi di perangkat (asumsi dump, lihat sweep-report):
semua fitur gerak (speed/jump/fly/gravity) dijalankan di sim client lalu
disinkronkan ke pemain lain - terlihat online, tapi tanpa jaminan server
menerima anomali (risiko deteksi ada).
frekuensi capture pemain, rekonsiliasi server Instant Qualify, dan thread
simulasi Quantum (default main thread).
