# Inventaris dump dan batas verifikasi

`dump.cs`: 1.007.058 baris; seluruh 51 potongan (50 × 20.000, terakhir 7.058) dipindai secara mekanis. Lima pencarian kata kunci menghasilkan 3.753, 61, 1.777, 634, dan 557 kecocokan. `dump.cs` mengandung dua byte NUL, sehingga pencarian dilakukan dengan `grep -a`.

`dump-inventory.tsv` adalah inventaris heuristik, bukan daftar fitur yang sudah diverifikasi: 26.721 baris kandidat dalam 5.502 pasangan assembly/kelas; banyak entri hanyalah field, properti, overload, kode pustaka, atau metode abstrak. Kolom RVA hanya perkiraan hasil ekstraksi dan harus diperiksa lagi pada dump sebelum digunakan. Nomor baris menunjuk signature/field. Field berupa offset instance, bukan RVA; tidak boleh diperlakukan sebagai alamat global.

| Fitur | Kelas | Signature | RVA | Teknik | Baris |
|---|---|---|---|---|---:|
| Jump No Limit | CharacterMotorAbilities | public int get_JumpLimit() | 0x1F49A80 | patch arm64, restore | 11522 |
| No Lower Collision | CharacterMotorAbilities | public bool get_NoLowerCollision() | 0x1F4BFDC | patch arm64, restore | 11534 |
| No Corner Collision | CharacterMotorAbilities | public bool get_NoCornerCollision() | 0x1F4BBE8 | patch arm64, restore | 11537 |
| Speed multiplier | CharacterMotorAbilities | public float get_SpeedMultiplier() | 0x1F4CEFC | hook / bypass | 11498 |
| Gravity | CharacterMotorAbilities | public float get_Gravity() | 0x1F4CF0C | hook / bypass | 11509 |
| Jump height | CharacterMotorAbilities | public float get_JumpHeight() | 0x1F48694 | hook / bypass | 11516 |
| Lane duration | CharacterMotorAbilities | public float get_LaneChangeDuration() | 0x1F493E4 | hook / bypass | 11528 |
| Air jump height | CharacterMotorAbilities | public float get_AirJumpHeight() | 0x1F48928 | hook / bypass | 11519 |
| Dive speed | CharacterMotorAbilities | public float get_DiveSpeed() | 0x1F48E60 | hook / bypass | 11540 |
| Roll duration | CharacterMotorAbilities | public float get_RollDuration() | 0x1F4CF1C | hook / bypass | 11543 |
| Available run coins (dihapus) | RunSessionData | public int get_AvailableCoinsForUse() | 0x1FBD3B8 | tidak di-hook | 58937 |
| Available run keys (dihapus) | RunSessionData | public int get_AvailableKeysForUse() | 0x1FBD3AC | tidak di-hook | 58934 |
| Wallet write queue | WalletModel | public int GetCurrency(CurrencyType type) | 0x3DF9CAC | hook untuk antrean setter; meneruskan nilai asli | 698124 |
| Score Multiplier | CoreRunMultiplier | public int get_TotalValue() | 0x1FBC188 | hook / bypass | 58729 |
| Power Duration | PowerConfig | public float GetDuration(int level) | 0x1F346BC | hook / bypass | 6666 |
| Magnet / Jetpack / Sneakers / Board / Score Boost / 2x Score Time | PowerConfig subclasses | public float GetDuration(int level) | 0x1F346BC | hook / bypass, identifikasi kelas melalui API IL2CPP | 6666 |
| Jetpack Speed | JetpackPowerEffect | private float get_FlightSpeed() | 0x1F4D418 | hook / bypass | 42005 |
| Run Distance (Read) | RunSessionData | public float get_Distance() | 0x1FBD394 | hook / bypass | 58928 |
| FOV (dinonaktifkan) | CameraConfig | public float get_FieldOfView() | 0x1F5F940 | hook dihapus; entry berikutnya +8 byte | 44943 |
| Character Check | CharactersManager | public bool IsAvailable(string characterId, string skinId) | 0x23B6518 | hook / bypass | 187636 |
| Board Check | BoardsManager | public bool IsAvailable(string boardId, string upgrade) | 0x2396040 | hook / bypass | 185664 |
| Feature Check | FeatureUnlockManager | public bool IsFeatureUnlocked(FeatureKind featureKind) | 0x235010C | hook / bypass | 178104 |
| Time Scale | TimeScaleController | public static void Update(float unscaledDeltaTime) | 0x22D86A8 | hook; debug-key `GetTimeScale` / `ChangeTimeScale` | 164259 |
| Free Revive | MainReviveSystem | public int GetReviveCost(float runTime) | 0x22C0840 | hook / bypass, biaya saja | 161292 |
| Auto Revive (Keys) | RunReviveScreen | protected override void OnPrepare() | 0x217F118 | hook; memanggil ReviveWithKeys 0x218034C | 115772 |
| Mission Boost | MissionsManager | private void HandleObjectiveProgress(Objective objective, ChangeMode mode, int value) | 0x246D408 | hook / bypass; hanya nilai tambah positif | 202459 |
| Skip Interstitial | AdPlacementsManager | public bool ShouldShowInterstitial(string placementId) | 0x23814E4 | hook / bypass; bukan rewarded ads | 184066 |

Belum diverifikasi: kesesuaian dump terhadap binary game sebenarnya, keamanan panjang prologue dan alias RVA, ABI saat runtime, efek fitur, dan perpindahan scene. Repo tidak menyertakan libil2cpp.so target. Jangan menggunakan offset ini pada build lain.

## Sepuluh kandidat tambahan (bukan fitur yang sudah bekerja)

Semua pada `CharacterMotorAbilities`, kecuali disebut lain. Teknik float yang diusulkan adalah hook dengan bypass ke original; perilaku dan lokasi panggilan perlu diuji. Nilai di bawah adalah signature, bukan janji bahwa mengubahnya akan menghasilkan efek yang diinginkan.

| Kandidat | Metode | RVA | Baris | Teknik usulan |
|---|---|---|---:|---|
| Air jump height | float get_AirJumpHeight() | 0x1F48928 | 11519 | hook float, diimplementasikan |
| Collider height | float get_ColliderHeight() | 0x1F4A9E0 | 11531 | hook float |
| Dive speed | float get_DiveSpeed() | 0x1F48E60 | 11540 | hook float, diimplementasikan |
| Roll duration | float get_RollDuration() | 0x1F4CF1C | 11543 | hook float, diimplementasikan |
| Minimum speed | float get_MinSpeed() | 0x1F4CBD0 | 11467 | hook float |
| Maximum speed | float get_MaxSpeed() | 0x1F4CEEC | 11484 | hook float |
| Ability minimum speed | float get_MinSpeedAbilities() | 0x1F4CBE0 | 11476 | hook float |
| Ability maximum speed | float get_MaxSpeedAbilities() | 0x1F4CD64 | 11490 | hook float |
| Lower collision flag | bool get_NoLowerCollision() | 0x1F4BFDC | 11534 | patch, diimplementasikan |
| Corner collision flag | bool get_NoCornerCollision() | 0x1F4BBE8 | 11537 | patch, diimplementasikan |

Baris kandidat float harus diverifikasi ulang sebelum implementasi; lima kandidat tambahan (air jump height, dive speed, roll duration, dan kedua collision flag) kini diimplementasikan. `UserSettings.getSoftCurrencyAmount` dan dua RVA contoh `0xCB77D8` / `0x1F30D2C` tidak ditemukan di dump ini. Override coin/key run dan wallet mengubah hasil getter, bukan saldo tersimpan. Power Duration mengubah durasi yang diminta dari config dan dapat tidak mengubah power-up yang sudah aktif. Kontrol per item mengutamakan durasi spesifik dibanding toggle global, hanya mengenali enam kelas config di dump, dan dinonaktifkan jika API metadata IL2CPP tidak diekspor. Character Check dan Board Check hanya mem-bypass pemeriksaan, bukan menambahkan kepemilikan/aset. Feature Check mencakup overload `FeatureKind` dan `string`; hasil yang di-cache atau jalur lain belum tentu berubah. Time Scale memakai key Debug dan mencoba mengembalikan nilai sebelumnya saat OFF; efek pause dan pergantian scene belum diuji. Free Revive hanya mengubah getter biaya, bukan auto-revive. Mission Boost hanya mengalikan event progres penambahan positif; progres yang sudah tersimpan tidak bisa dibatalkan dengan mematikan toggle. Auto Revive (Keys) memanggil aksi revive biasa setelah OnPrepare dan tetap bergantung pada syarat game; belum diuji perangkat. Penyimpanan kosmetik, penyelesaian semua misi, skip rewarded ads, dan lead lainnya belum diimplementasikan. Skip Interstitial hanya memengaruhi pemeriksaan placement tersebut dan belum diuji saat runtime. Getter `ReviveStateContext.get_CanRevive()` ada, tetapi memaksakannya berisiko memintas penyiapan state revive, sehingga tidak digunakan.

## Build dan QA

Build memakai AGP 7.4.2, Gradle 7.6, JDK 11, compile SDK 33 dan NDK 25.2.9519653; target SDK tetap 29 dan ABI arm64-v8a. File Java launcher dan overlay dikembalikan ke implementasi semula. Karena `.so` prebuilt dan hasil ndkBuild memiliki nama yang sama, `jniLibs` tidak digunakan sebagai sumber packaging; file prebuilt tetap dilacak, dan APK menggunakan hasil kompilasi native terbaru.

Draft PR #2: run [50098158754](https://github.com/axellpemula/Mod-Void/actions/runs/50098158754) sukses pada commit `1bd06f8`, dengan artifact `Mod-Void-debug-11` (arsip 1.008.078 byte; bukan ukuran APK yang belum dikompresi). Unduh dari bagian Artifacts di halaman run tab Actions. Workflow mencatat ukuran APK pada annotation untuk run berikutnya.

`git diff --check` dijalankan. Pengguna melaporkan APK sebelumnya berjalan, tetapi belum ada bukti pengujian tiap toggle baru, perpindahan scene, tata letak, atau efek dan keamanan hook. Getter coin/key hanya mengubah nilai yang dibaca, bukan saldo permanen. Dump belum dicocokkan dengan binary game target sehingga fitur tidak boleh dianggap terverifikasi saat runtime.

### Tindak lanjut pemeriksaan dan perubahan selama run

Character Check kini juga mem-bypass `CharactersManager.IsLocked(CharacterOutfitIdentifier)` (0x23B60E8), dan Character/Board `IsAvailable` menerima outfit/upgrade null. Feature Check juga mem-bypass overload `IsFeatureUnlocked(string)` (0x2350010). Semua tetap hanya memengaruhi pemeriksaan berikutnya, tidak membuat data/ownership, dan tidak menjamin tampilan yang sudah di-cache diperbarui. Uji harness memeriksa forwarding OFF dan null; belum ada uji perangkat.

Tidak ada bukti dari dump bahwa memanggil `UpdateMovementAbilities()` berulang aman, atau bahwa mengubah durasi pada `Power` aktif dapat dibalik tanpa mengganggu lifecycle. Karena itu refresh paksa tidak diaktifkan: beberapa nilai masih bisa baru berlaku pada aksi atau run berikutnya. Hasil getter tidak menjamin UI/state yang telah disalin ikut berubah. Ini belum memenuhi permintaan real-time menyeluruh. FOV memiliki target berikutnya hanya 8 byte setelah entry; hook 20 byte yang sudah ada berisiko menimpa fungsi tetangga, dan perlu diaudit pada binary sebelum dianggap aman. Dump dan build tidak membuktikan keamanan hook pada perangkat.

### Percobaan Free Coin/Key Purchase

Kontrol tiga check lama dihapus beserta instalasi hook-nya; belum ada pengganti unlock fitur berbasis persyaratan. `Free Coin/Key Purchase` memakai `ShopManager.PurchaseWithCurrency(ProductData, Currency)` RVA `0x250B69C` dan `Currency.Clone()` RVA `0x3D9A550`. Bila aktif, biaya tipe Coins (1) atau Keys (2) disalin, lalu `Currency.Value` offset objek `0x14` pada salinan dijadikan nol untuk panggilan tersebut. Biaya asli tidak diubah. IAP (10), ads (13), dan mata uang lainnya diteruskan tanpa perubahan; OFF meneruskan biaya asli. Ini berlaku untuk seluruh produk yang melalui jalur tersebut, tidak khusus karakter/board. Game masih mungkin memeriksa biaya sebelum sampai ke hook, memakai jalur lain, mengabaikan nilai salinan, atau menolak biaya nol. UI harga tidak diubah, dan jika clone gagal metode asli menerima biaya normal. **Jangan menganggap transaksi gratis; saldo dapat terpotong.** Pembelian yang berhasil dapat tersimpan permanen/cloud, sekalipun toggle dimatikan. Dump tidak memverifikasi perilaku kode mesin, penggunaan clone oleh game, atau outcome. Harness lokal hanya menguji routing pada mock; pengujian perangkat diperlukan pada akun uji, dengan saldo dan harga dicatat sebelum/sesudah. Jangan gunakan untuk IAP.

### Audit lanjutan: interstitial dan FOV

`Skip Interstitial` sekarang juga menahan `InterstitialsHelper.TryShowInterstitial(InterstitialLocation)` RVA `0x1FDC15C`, selain `AdPlacementsManager.ShouldShowInterstitial`. OFF meneruskan panggilan asli. Ini hanya menargetkan interstitial dan tidak menjamin semua jalur iklan tercakup; rewarded ads tetap tidak dipalsukan. Harness menguji forwarding ON/OFF, bukan game.

Audit engine menunjukkan ia memilih cabang dekat 4 byte jika alokasi dekat berhasil, namun dapat jatuh kembali ke patch absolut 16/20 byte; metode FOV berikutnya hanya berjarak 8 byte. Engine menolak beberapa prolog pendek, tetapi tanpa binary target keamanan boundary tidak terverifikasi. Demi menghindari potensi penimpaan method tetangga saat startup, hook dan kontrol FOV lama dinonaktifkan, bukan diklaim sudah diperbaiki. Metode yang lain juga membutuhkan audit binary.

Belum ada implementasi menyeluruh untuk refresh real-time state yang disalin, saldo tersimpan, unlock persyaratan, menyelesaikan semua misi atau grant kosmetik massal. Dump menyatakan signature tetapi tidak menjelaskan validasi, lifecycle, transaksi atau efek cloud. Pembelian IAP dan hasil rewarded ads tidak dipalsukan. Tidak ada uji perangkat untuk perubahan ini.

### Percobaan real-time dan saldo tersimpan

`CharacterMotor.UpdateMovement()` (0x1F4A008) sementara mengganti backing field speed multiplier `0x78` dan gravity `0x7C` pada `_abilities` `0xB0` ketika toggle aktif, lalu mengembalikan nilai sebelumnya jika game tidak mengubahnya. `Power.UpdatePower()` (0x1F3526C) melakukan hal serupa untuk durasi `0x3C` saat status aktif, dengan prioritas pilihan durasi spesifik. Ini eksperimental dan tidak membuktikan bahwa semua jalur membaca field tersebut atau semua efek berlaku real-time. OFF tidak membatalkan power yang sudah expired, progres, atau durasi yang telah disalin sejak aktivasi; lifecycle, scene dan data balapan/NPC belum diuji.

Tombol Set Coins/Set Keys mengantre nilai bukan negatif; getter `WalletModel.GetCurrency` berikutnya untuk tipe terkait menggunakan instance yang sedang dipanggil untuk `WalletModel.SetCurrency` RVA 0x3DFA2D4, tanpa menyimpan pointer antar-scene. Tidak ada jaminan getter dipanggil pada main thread atau bahwa penulisan tersimpan/cloud; status antrean habis bukan konfirmasi saldo tersimpan. Nilai 0 atau lebih menggantikan saldo sebelumnya dan bisa permanen, fitur read override dapat menyamarkan hasil. Cancel hanya membatalkan antrean yang belum diambil; tidak membalik penulisan yang sudah dimulai. Uji dengan akun cadangan. Tes lokal hanya mock dan verifikasi signature; belum ada tes game. Pengguna menyetujui implementasi eksperimental walau berisiko. FOV, unlock feature, kosmetik massal, dan penyelesaian semua misi belum dilaksanakan; IAP tidak diubah.

### Perapihan Economy

Kontrol Run Coins, Run Keys, Wallet Coins (Read), dan Wallet Keys (Read) beserta override nilainya dihapus. Hook getter wallet tetap dibutuhkan hanya untuk memproses antrean Set Coins/Keys dan selalu meneruskan hasil getter asli. Fitur Set dan Free Coin/Key Purchase tetap tersedia.

### Login lisensi online

Menu terkunci sebelum respons `/api/validate` diverifikasi Ed25519 memakai public key yang diberikan; request meliputi slug, versi, hardware ID hash Android ID, dan nonce acak. Validasi dilakukan di worker menggunakan `HttpsURLConnection`, tanpa redirect; batas waktu koneksi dan baca masing-masing 10 detik. Library Ed25519 yang digunakan `net.i2p.crypto:eddsa:0.3.0`, dipilih untuk menghindari konflik paket Bouncy Castle bawaan Android. Hanya public key yang dibundel; key lisensi sesi di memori, tanpa penyimpanan persisten. Respons non-sukses, signature salah, mismatch, kedaluwarsa, dan gangguan jaringan saat revalidasi mengunci menu; revalidasi tiap lima menit. Tampilan tanggal mengikuti timezone perangkat. Override dimatikan dan patch aktif dicoba dipulihkan saat sesi berakhir; perubahan saldo/misi permanen dan efek yang sudah terjadi tidak bisa dibatalkan. Eksekusi yang sedang berlangsung dan Time Scale dapat baru berhenti pada callback game berikutnya.

Hardware ID dapat berubah setelah reset perangkat atau perubahan identitas aplikasi/OS. Saat dipasang sebagai overlay di aplikasi lain, permission INTERNET dan dependensi Java perlu disertakan di aplikasi host juga. Kode tidak mendekripsi modul menggunakan `secret_payload`; penguncian client-side tidak anti-patch. Belum ada pengujian login atau clipboard nyata di perangkat dan belum diuji terhadap panel produksi. Build Actions `50187375831` sukses untuk commit `d08cb51`, artifact `Mod-Void-debug-24`; 13 tes lokal lulus, tes wiring tidak memverifikasi transaksi jaringan/kriptografi end-to-end.
