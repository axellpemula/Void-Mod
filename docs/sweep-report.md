# Laporan Sweep - Void Mod untuk Stumble Guys (Scopely)

Repo: `axellpemula/Void-Mod`, branch `arena/019af3a5-void-mod`.
Sumber kebenaran target: `dump.cs` (Il2CppDumper, 1.200.505 baris, Image 0
`Stumble.Runtime`, Image 1 `quantum.code`, 212 image). Identitas game dibaca
dari header `// Image 0` - bukan dari ingatan.

Aturan yang dipatuhi di seluruh dokumen ini:

- RVA dikutip dengan nomor baris `dump.cs`; satu signature harus match
  **tepat 1 baris** di kelas yang disebut (diverifikasi `tests/test_dump_features.py`).
- Field = offset instance, **bukan** RVA, dan tidak pernah dicampur.
- Gap < 16 byte ke method berikutnya → hook (aman, prolog di-relocate);
  mod ini **hook saja** - tidak ada patch return konstan untuk game ini.

---

## Fase 0 - Audit arsitektur (fakta dump)

| Item | Hasil | Bukti |
|---|---|---|
| Runtime | Unity IL2CPP **arm64** + **Quantum ECS** (simulasi deterministik lokal) | Image 0/1; `Frame : FrameBase` dump.cs:304355 |
| Fixed-point | **FP = 8 byte** (`SIZE = 8`, `long RawValue`, `RAW_ONE = 65536`) | dump.cs:1006008 |
| Boolean | **QBoolean = 4 byte int** (`SIZE = 4`) | dump.cs:807838 |
| PlayerRef | 4 byte (`_index`) - passing by value di register | dump.cs:808090 |
| EntityRef | 8 byte (`Index`+`Version`, `Raw` overlap) | dump.cs:802698 |
| State permainan | `GameplayState`: Unknown 0 … LevelIntro 3, Countdown 4, RoundStarted 5, RoundEnded 6 | dump.cs:276928 |
| State pemain | `PlayerGameState`: Playing 0, **Winner 1**, Loser 2, … | dump.cs:277576 |
| Gerbang pemain lokal | `LocalUserGameplay` (EntityRef @0x20, PlayerRef @0x30) via `GameTargetManager._localUsers` @0x20 | dump.cs:203577, 41810 |
| Capture chain | `GameManager._gameTargetManager` @0x68 → GTM → list lokal | dump.cs:41643 |

## Fase 1 - Target hook (6, semuanya gap >= 16)

| Fitur | Kelas.signature | RVA | Baris | Gap | Teknik |
|---|---|---|---|---|---|
| State + drain + capture | `GameManager.OnGameplayStateChanged(EventOnGameplayStateChanged)` | 0x3130898 | 41670 | 156 | hook |
| Tick + field-sync + drain | `MovementSystem.Update(Frame, ref MovementFilter)` | 0x4A49270 | 333352 | 752 | hook |
| Capture + qualify call | `FallGirlPlayerData.SetGameState(PlayerGameState, Frame)` | 0x4B6CAC8 | 294499 | 80 | hook (+ direct call) |
| Capture | `FallGirlPlayerData.IsPlaying()` | 0x4B6CB18 | 294502 | 16 | hook |
| Capture | `MovementSystem.ShouldUseAiMovement(FallGirlPlayerData*)` | 0x4A4BB70 | 333403 | 24 | hook |
| Eliminate (direct) | `GameTargetManager.EliminatePlayer(PlayerRef)` | 0x3133B34 | 41910 | - | direct call, tidak di-hook |

Sentinel boot memakai RVA tertinggi `0x4B6CB18` (dump.cs:294501).

## Fase 2 - Field offset (bukan RVA)

Komponen `FallGirl` (class dump.cs:294252), ukuran 536 byte:

| Field | Offset | Baris dump | Dipakai untuk |
|---|---|---|---|
| `MaxSpeed` (FP8) | 0x118 | 294305 | Move Speed: pristine x slider |
| `Invincible` (QBoolean4) | 0x5C | 294286 | Godmode |
| `StunEffectActive` | 0x90 | 294328 | No Stun |
| `Stunned` | 0x94 | 294334 | No Stun |
| `StunEffectTimer` (FP8) | 0x158 | 294330 | No Stun |
| `StunTimer` (FP8) | 0x160 | 294333 | No Stun |
| `MovementFilter.fg` | 0x20 | 333323 | gerbang local player per tick |
| `FallGirlPlayerData.Player` | 0x20 | 294477 | snapshot PlayerRef |
| `FallGirlPlayerData.GameState` | 0x1C | 294469 | snapshot state |
| `FallGirl.JumpImpulse` (FP8) | 0x100 | 294298 | Jump Height |
| `FallGirl.JumpTimer` (FP8) | 0x108 | 294299 | Infinity Jump |
| `FallGirl.CoyoteFrame` (int) | 0x8 | 294267 | Infinity Jump |
| `FallGirl.DashPower` (FP8) | 0xD8 | 294271 | Dash Boost |
| `FallGirl.AllowDash`/`CanDash` (QBoolean4) | 0x48/0x4C | 294259/294262 | Dash Boost |
| `FallGirl.SpeedMultiplier` (FP8) | 0x140 | 294323 | Move Speed (slider sama) |
| `FallGirl.MaxSpeedMultiplier` (FP8) | 0x120 | 294306 | Move Speed (slider sama) |
| `FallGirl.Acceleration` (FP8) | 0xC0 | 294258 | Move Speed (slider sama) |
| `MovementFilter.b` (PhysicsBody3D*) | 0x10 | 333321 | gerbang body lokal |
| `PhysicsBody3D._gravityScaleRawInt` (int) | 0x10 | 806537 | Fly / Low Gravity |
| `PhysicsBody3D.Velocity.Y` (FP8) | 0x90 (Velocity 0x88) | 806548 + 1005828 | Fly / Slow Fall |
| `GameManager._gameTargetManager` | 0x68 | 41643 | capture GTM |
| `EventOnGameplayStateChanged.NewGameplayState` | 0x40 | 306742 | baca state dari event |

## Fase 3 - Desain fitur

1. **Move Speed / No Stun / Godmode** - field-sync di `MovementSystem.Update`
   (sebelum *dan* sesudah langkah simulasi), gerbang: `filter.e` (EntityRef 8B)
   == local EntityRef yang di-capture. Pristine disimpan saat pertama terlihat;
   restore hanya untuk field yang pernah ditulis mod (dirty-flag) - nilai yang
   diubah game sendiri saat toggle off tidak pernah ditimpa. Slot pristine
   di-reset di `GameplayState = LevelIntro` (ronde baru).
2. **Eliminate Opponents** - tombol → antrian atomik → drain di game thread →
   `EliminatePlayer(PlayerRef)` untuk semua snapshot kecuali pemain lokal.
3. **Instant Qualify** - tombol → antrian → `SetGameState(data, Winner=1, frame)`
   untuk data pemain lokal. **Best effort**: server (Scopely) bisa
   merekonsiliasi hasil round.
4. **Capture pemain (diperkuat)** - `TryCaptureLocal` kini **memvalidasi
   EntityRef kosong (raw 0, dump.cs:802714 EntityRef.None) dan me-refresh
   latch di setiap event state** - bug awal: latch diambil di lobby saat
   EntityRef belum ter-assign (0), sehingga gerbang `filter.e` selalu miss
   dan semua field-sync mati walau UI menampilkan "ready". Reset ronde juga
   membersihkan latch (EntityRef berubah tiap ronde). Halaman Match kini
   menampilkan diagnostik layar (hooks installed, sync gate hit/miss,
   nilai entity) karena logcat tidak selalu tersedia. Tiga jalur redundan
   (`SetGameState`, `IsPlaying`,
   `ShouldUseAiMovement`) meng-upsert snapshot (data ptr + PlayerRef), cap 32
   slot round-robin; gerbang lokal dari `_localUsers` list (layout il2cpp:
   List `_items` @0x10 `_size` @0x18, array data @+0x20).
5. **Drain** - `RunQueuedActions()` dipanggil dari hook state, tick, dan
   `SetGameState`; guard re-entry (thread-local) karena qualify memanggil
   `SetGameState` yang ikut di-hook; lisensi hilang → antrian dibuang.
6. **Move Speed lanjutan** - satu slider yang sama juga men-skala
   `SpeedMultiplier` (dump.cs:294323, 0x140), `MaxSpeedMultiplier`
   (dump.cs:294306, 0x120) dan `Acceleration` (dump.cs:294258, 0xC0) -
   tidak ada fitur speed kedua.
7. **Jump Height** - `JumpImpulse` x slider 1-5 (dump.cs:294298, 0x100),
   restore-once.
8. **Infinity Jump (varian coyote aman, tanpa hook baru)** - tahan
   `CoyoteFrame` (dump.cs:294267, 0x8) dan `JumpTimer` (dump.cs:294299,
   0x108) di nol saat aktif; restore sekali saat nonaktif.
9. **Fly + Low Gravity + Slow Fall** - lewat `MovementFilter.b`
   (PhysicsBody3D*, dump.cs:333321): tulis `Velocity.Y` (dump.cs:806548,
   Y +8 = 0x90; FPVector3 Y dump.cs:1005828) ke atas untuk fly, nol-kan
   `_gravityScaleRawInt` (dump.cs:806537, 0x10) untuk fly/low-gravity
   (restore-once - konfigurasi, bukan state), dan clamp kecepatan turun
   ke `kSlowFallCapRaw` untuk slow fall. Velocity = state simulasi: tidak
   direstore (sim menulis ulang tiap langkah).
10. **Dash Boost** - `DashPower` x slider (dump.cs:294271, 0xD8) + paksa
   `AllowDash`/`CanDash` (dump.cs:294259/294262, 0x48/0x4C) selama aktif;
   restore-once.
11. **Availability** - chain mentah `installed`: state hook + movement hook
   untuk ketiga toggle; tombol round di-gate runtime (capture tersedia).
   Install gagal → retry 20 ronde (pola lama dipertahankan).

## Fase 4 - Hasil verifikasi

- `python3 tests/test_dump_features.py` → **24/24** (6 target 1-match + gap
  >= 16, anti-fabrikasi RVA, offset terdokumentasi + bukti baris dump,
  retry/availability, menu + label bersih, kontrak queue/lisensi, wiring
  lisensi dex, 3 harness kompilasi asli: gerbang sinkronisasi, capture
  link/reset, queue license-gate).
- `g++ -fsyntax-only -Wall -Wextra` → 0 error/warning di kode mod.
- `git diff --check` bersih.

## Fase 5 - Asumsi & risiko (belum diverifikasi di perangkat)

| # | Asumsi / risiko | Dampak jika salah | Mitigasi |
|---|---|---|---|
| 1 | Simulasi Quantum jalan di main thread Unity (default) | race pada slot pristine/snapshot | atomik untuk state yang dibaca UI; perlu uji perangkat |
| 2 | `SetGameState`/`IsPlaying`/`ShouldUseAiMovement` dipanggil cukup sering per pemain per ronde | snapshot kosong → tombol Eliminate disabled + status "No players captured" | tiga jalur capture; status jelas di UI |
| 3 | Instant Qualify lewat `SetGameState(Winner)` diterima flow game | qualify tidak membuahkan hasil | best-effort; server bisa menolak - dilaporkan apa adanya |
| 4 | `EliminatePlayer` lokal mempengaruhi sim client | efek hilang setelah sinkron server | client-only; bisa direkonsiliasi |
| 5 | Offset cocok dengan base APK di `BASE_APK_URL` | hook/field salah sasaran | offset dikutip dari dump.cs yang sama dengan APK; audit ABI/Unity di job `merge` |
| 6 | `dump.cs` harus game yang sama dengan APK | anti-fabrikasi lolos tapi target salah | identitas dibaca dari header Image 0; jangan campur dump |

## Catatan transisi

- Versi sebelumnya (Tank Stars) sudah di-replace penul: tidak ada sisa
  `TankHealth`/`CheatProvider`/patch di `native_imgui.cpp` (dicek tes
  `test_no_tankstars_leftovers`).
- Currency/shop Stumble Guys **server-side** (Playgami/YooKassa, `SetBalance`
  hanya UI lootbox) → tidak ada fitur wallet di mod ini, disengaja.
- `docs/dump-inventory.tsv` dan dokumen ini ditulis ulang untuk game baru;
  referensi Tank Stars di commit lama sudah tidak berlaku.
- Lisensi memakai slug `stumble-guys` versi `0.1.0` (LicenseNative.cpp di
  balik OBFUSCATE; gate dex build.yml ikut memindai slug baru).
