# Void Mod - Tank Stars

Mod overlay ImGui untuk **Tank Stars** (`com.playgendary.tanks`, Unity IL2CPP, hanya `arm64-v8a`).
Build 100% lewat GitHub Actions; APK final adalah gabungan base APK game + mod
(dex baru + `libnative_imgui.so` + patch smali launcher).

## Fitur

| Halaman | Kontrol |
|---|---|
| Player | Tank HP, No Damage, Damage, Enemy Damage |
| Weapon | Auto Aim, Ready Shot, No Cooldown, Shots, Shot Speed |
| Match | Turn Time, No Wind, Bot Accuracy |
| Economy | Set Coins, Set Gems, Free Chest, XP Boost |
| Misc | No Ads (interstitial + rewarded + banner) |
| Settings | Menu Scale (0.70-1.50x), Bubble Scale (0.50-2.00x), tema warna (5 preset + kustom), Export/Import Config (via clipboard), Reset Defaults |

Catatan Config: `Export Config` menyalin seluruh state fitur + setelan ke clipboard;
`Import Config` membaca clipboard dan menerapkannya kembali. Hanya setelan
(skala + warna) yang disimpan ke disk (`voidmod.cfg`), state fitur tidak pernah
ditulis ke penyimpanan.

Fitur PvP/online bersifat **client-only** - state yang dipegang server (saldo,
XP, giliran, damage hasil hitung ulang) tetap menang. Instalasi hook/patch
menunggu peta `libil2cpp` siap (sentinel) lalu **di-retry otomatis** hingga
20 ronde saat boot game, sehingga daftar fitur yang tersedia konsisten di
setiap launch (lihat `docs/sweep-report.md`, "Perbaikan rilis 3"). Detail
lengkap per target (RVA + baris `dump.cs` + teknik + asumsi):
[`docs/sweep-report.md`](docs/sweep-report.md).

## Build (GitHub Actions)

1. **Job `build`** jalan otomatis di push/PR ke `main`:
   - menjalankan `tests/test_dump_features.py` (target dump + menu + wiring lisensi + harness hook),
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
   - injek dex mod di indeks bebas berikutnya + `lib/arm64-v8a/libnative_imgui.so`,
   - `zipalign -p 4` + `apksigner` + `apksigner verify --print-certs`,
   - upload artifact `TankStars-Mod-final-<run>`.

Secret yang dibutuhkan repo: `BASE_APK_URL`, `KEYSTORE_BASE64`,
`KEYSTORE_PASSWORD`, `KEY_ALIAS`, `KEY_PASSWORD`.

## Lisensi

Login key dari panel dilakukan di dalam mod. Endpoint, slug (`tankstars`),
versi (`0.2.0`) dan public key **hanya** ada di `app/src/main/jni/LicenseNative.cpp`
di balik `OBFUSCATE`, dibaca runtime lewat `nativeLicenseConfig` yang
didaftarkan `RegisterNatives` di `JNI_OnLoad` - tidak ada satu pun literal
tersebut di `classes.dex`. Public key saat ini **placeholder**; ganti dengan key
panel yang asli sebelum dipakai produksi.

Key yang sudah pernah **valid disimpan otomatis** di prefs privat aplikasi;
buka game lagi → auto-login tanpa mengetik ulang. Gagal jaringan sesaat
(timeout/5xx/rate-limit) **tidak** mengakhiri sesi - refresh tiap 5 menit hanya
menonaktifkan fitur kalau server benar-benar menolak key atau key kedaluwarsa.

## Uji perangkat (ringkas)

1. Backup akun, pasang `TankStars-Mod-final-*`, Login key (sekali saja - sesudahnya auto-login).
2. Catat saldo awal → Set Coins/Gems → cek wallet (menutup asumsi delta `ChangeCurrency`).
3. Player: Tank HP 5000 + No Damage di PvE; geser Damage/Enemy Damage untuk lihat arahnya.
4. Weapon/Match/Economy ikuti tabel fitur; **matikan Turn Time sebelum match selesai**.
5. Reset lisensi → semua toggle mati dan patch ter-restore.
6. Kalau keyboard tidak muncul saat mengetik di field mod, kirim logcat filter
   `VoidMod` (ada log `IME refused to show` / `input dialog` untuk diagnosa).

Detail langkah + daftar risiko: `docs/sweep-report.md`.
