# Laporan Kandidat — Shadow Hunter: Lost World Free (`com.eapublishing.dhsw.free`)

**Fase:** riset kandidat SELESAI (BELUM implementasi — tidak ada perubahan kode, slug, atau menu).
**Konfirmasi user (tiga ambigu terpecahkan):**
1. **#16 "Orb Level 999" = Sphere** (sistem Core).
2. **#26 "Auto Tier/Ascended set" = naikkan grade equipment ke Ascended** (grade maksimal).
3. **#27 "Developer Mode / Hack Tool" = halaman Hack Tool di menu mod** (master toggle + tombol debug fitur mod).
**Sumber:** `dump_il2cpp.cs` (716.831 baris, FRIDA_Dumper, Image 0 Assembly-CSharp, TDI game 0–11646) sebagai kutipan utama; `dump_unity.cs` (551.560 baris, varian recovery, nama param `p0/p1`) untuk cross-check.
**Cross-check kelas kunci di `dump_unity.cs`:** HealthComponent 102484, DamageFormula 193203, GachaEventDrawLogic 212234, GachaEventRewardInfo 72611, UserDataUtils 88374, AbsCheckAndConsumeMaterialCmd 88735, OnAdventureWinCmd 202798, OnTowerWinCmd 164586, KeyData 91167, NodeProgress 109797, MainCharacterData 100024, SphereConfig 106423, EquipmentCollectData 146052, CostumeData 73202, Stats 51852 (51858), AttackSpeed 128379, CooldownBySecondModifier 81562, InvisibleSubAbilityCfg 117406, LevelUpEquipmentCmd 177432, UpgradeSpiritCmd 88685, CharacterLevelUpCmd 298834, ResourceData 181766, PlayTimeManager 212735, UnbanTowerCharacterRequest 180686.

## Arsitektur game (dari dump)

- Pola **Command / Signal** (`...Cmd : Command`, `...Signal`): alur menang, level-up, konsumsi material, unban → server-driven atau server-synced.
- **`ProtectedInt`** struct (`dump_il2cpp.cs:102892`, field `string v`) → nilai terenkripsi; menulis field harus via ctor/setter-nya, bukan raw.
- **`ResourceData`** (`dump_il2cpp.cs:102029`): punya `logAdd`/`logConsume` (Dictionary audit) + `Value` ProtectedInt (setter `dump_il2cpp.cs:102059`) → kemungkinan besar **audit server** untuk mata uang.
- Save lokal via `SaveAndLoadController`, pembelian via Firebase + Unity Purchasing → meta currency = **server-validated**.
- **Klasifikasi:** fitur battle (HP/damage/cooldown/invis) dihitung di client → kemungkinan work; fitur meta (level, unlock, currency, gacha, unban) = **client-only**, bisa di-revert/diaudit saat sync.

---

## 27 Kandidat

### 1. God mode
- **`HealthComponent`** `dump_il2cpp.cs:93842` — field `health` 0x10, `maxHealth` 0x14, `allowHealth` bool `dump_il2cpp.cs:93857`.
- **Hook:** `ReceiveDamage(DamageFromAttack)` `dump_il2cpp.cs:93905` — abaikan damage (atau clamp `health = maxHealth` di `set_Health`).
- **Teknik:** hook return (gap dicek saat eksekusi). Client-side battle → kemungkinan work.

### 2. High Damage
- **Hook utama:** `DamageFormula.Calculate(...)` static `dump_il2cpp.cs:93106` — scale hasil keluaran.
- Alternatif: `DamageFormula.CalculateElementalFinalDamage(...)` `dump_il2cpp.cs:93121`.
- Pendukung: `BakedStatsContainer.statsList` `dump_il2cpp.cs:164385`; `Stats.bakedFloatValue` (ProtectedDouble) `dump_il2cpp.cs:164538`; event `DungeonDataManager.OnDealDamage` `dump_il2cpp.cs:153710`.
- Client-side battle → kemungkinan work.

### 3. Instant Win
- **`OnAdventureWinCmd : Command`** `dump_il2cpp.cs:157366` — dispatch lokal = menang adventure; `LastDungeonClear()` `dump_il2cpp.cs:157582`.
- **`OnTowerWinCmd : Command`** `dump_il2cpp.cs:35302` (menang tower; juga memicu unlock costume — lihat #13).
- Penanda: `DungeonEffectGoNextStageSystem.isStageCleared` `dump_il2cpp.cs:154946`; UI `WinConditionView` `dump_il2cpp.cs:164299`.
- **Catatan:** Command menang membawa reward → server bisa audit; client-only.

### 4. Invisible / musuh tidak menyerang
- **Modifier invis:** `InvisibleSubAbilityCfg` `dump_il2cpp.cs:167174`; `InvisibleInfo` `dump_il2cpp.cs:74012`; `ModifierInfoFactory.CreateInvisibleInfo` `dump_il2cpp.cs:82656`.
- **Targeting AI:** `FoundTargetCondition.allowInvi` bool 0xAD `dump_il2cpp.cs:197859`; `BattleUtils.FindTarget(..., bool allowInvi = false)` `dump_il2cpp.cs:383916` (default false → paksa true / balik kondisi).
- Client-side battle → kemungkinan work.

### 5. Skill no cooldown
- **Kandidat hook:** `CooldownBySecondModifier` `dump_il2cpp.cs:63453`; `RecastModifier.cooldownRemaining` 0x100 (kelas `dump_il2cpp.cs:67259`); `MaxCooldownModifier` `dump_il2cpp.cs:65776`; `StoreRemainCooldownModifier` `dump_il2cpp.cs:68758`.
- Gate: `SkillCastingRequirement.resources/conditions` `dump_il2cpp.cs:83071`; base skill `Ability` `dump_il2cpp.cs:80951`; UI `CooldownButton` `dump_il2cpp.cs:19193`.
- Client-side battle → kemungkinan work.

### 6. Attack speed
- **`AttackSpeed`** `dump_il2cpp.cs:94787` — `baseSpeed` (Stats) 0x10 `dump_il2cpp.cs:94790`, `additionalSpeed` 0x18 `dump_il2cpp.cs:94791`; `ShowValue()` `dump_il2cpp.cs:94809`.
- Pendukung: `CastSpeedModifier` `dump_il2cpp.cs:62789`; nilai via `Stats` `dump_il2cpp.cs:164532`.
- Client-side battle → kemungkinan work.

### 7. UnBanned Menu — **SERVER-SIDE**
- `OnBannedByBlacklistCmd` `dump_il2cpp.cs:33517`; `ShowBannedPopupSignal` `dump_il2cpp.cs:33729`; `UnbanTowerCharacterRequest` `dump_il2cpp.cs:33162`; konstanta `TOWER_UNBAN_CHARACTER` `dump_il2cpp.cs:31807`.
- **Client-only** paling banget: intercept/sembunyikan popup ban. Unban sungguhan = server. Tandai di menu sebagai client-only.

### 8. Level max characters
- **`UserDataUtils.GetLevelWithCap`** `dump_il2cpp.cs:102873`; **`GetMaxLevel`** `dump_il2cpp.cs:102876`; cap `WorldRankUtils.GetLevelCap` `dump_il2cpp.cs:15853`.
- **`CharacterLevelUpCmd : Command`** `dump_il2cpp.cs:261744` + `LevelUpParameter` (LevelBefore/After) `dump_il2cpp.cs:261892`.
- Field: `MainCharacterData.level` (float) 0x10 `dump_il2cpp.cs:101132`; reward `CharacterLevelUpRewardInfo.level` ProtectedInt 0x28 `dump_il2cpp.cs:111157`.
- Client-only (Command level-up = sinkron server).

### 9. Level max semua set (equipment)
- **`LevelUpEquipmentCmd : AbsCheckAndConsumeMaterialCmd`** `dump_il2cpp.cs:320974`; **`LevelUpEquipmentLogic`** `dump_il2cpp.cs:324273`; harga `EquipmentLevelUpPrice` `dump_il2cpp.cs:112700`.
- Field simpan: **`EquipmentCollectData.level`** (ObscuredInt) 0x20 `dump_il2cpp.cs:323207`.
- Cap: `WorldRankUtils.GetEquipmentLevelCap` `dump_il2cpp.cs:15865`. Client-only.

### 10. Set playtimes
- Field: **`MainCharacterData.playTime`** int 0x7C `dump_il2cpp.cs:101147`; `UserData.playTime` 0x58 `dump_il2cpp.cs:102462`.
- Method: **`MainCharacterData.AddPlayTime(int)`** `dump_il2cpp.cs:101436`; `UserData.AddPlayTime` `dump_il2cpp.cs:102557`.
- Observer: `PlayTimeManager : SimTimeObserver` `dump_il2cpp.cs:101735`; sinkron server `OnUpdatingAccountPlayTimeCommand` `dump_il2cpp.cs:98944`. Client-only (server menerima update playtime).

### 11. Unlock semua peta 3 bintang
- **`WorldMapData`** `dump_il2cpp.cs:91748` — `nodeProgresses` 0x10 `dump_il2cpp.cs:91751`, `newMapUnlocked` 0x18 `dump_il2cpp.cs:91752`, `highestClearedDungeonId` 0x20 `dump_il2cpp.cs:91753`.
- **`NodeProgress`** `dump_il2cpp.cs:91498` — **`starCompleted` bool[] 0x38 `dump_il2cpp.cs:91507`** (+ `starRewardReceived` 0x40, `status` 0x10).
- Teknik: tulis `starCompleted = [true,true,true]` per node + `newMapUnlocked`. Client-only.

### 12. Unlock semua karakter
- **`UserDataUtils.CheckUnlockCharacterFree(UserData, ConfigManager)`** `dump_il2cpp.cs:102864` — paksa jalur free-unlock; `GetListCharacterAvailable` `dump_il2cpp.cs:102870`; `CheckMainCharacterDataAvailable` `dump_il2cpp.cs:102882`.
- Item process: `UnlockCharacterProcess : AbsItemProcess` `dump_il2cpp.cs:283978` (ItemType UnlockCharacter = 15).
- Client-only (karakter mungkin divalidasi server saat dipakai).

### 13. Unlock semua costume
- **`CostumeData`** `dump_il2cpp.cs:290351` — `colorUnlocked` dict 0x18 `dump_il2cpp.cs:290355`, `costumeUnlockedNotify` 0x28 `dump_il2cpp.cs:290357`.
- Unlock path: `OnTowerWinCmd.CheckUnlockCostume()` `dump_il2cpp.cs:35492`; profil `PlayerProfileCostumePackedData` `dump_il2cpp.cs:51142`.
- Client-only.

### 14. Core menu
- Hipotesis: **"Core" = sistem Sphere** (`ConvertCoreToEquipmentCmd` memakai `SphereCollectData`).
- **`SphereConfig`** `dump_il2cpp.cs:119796` (slot/rarity/socket/recycle); `SphereData` `dump_il2cpp.cs:218284`; `SphereCollectData` `dump_il2cpp.cs:218242`; profil `PlayerProfileSpherePackedData` `dump_il2cpp.cs:51399`; **`ConvertCoreToEquipmentCmd : Command`** `dump_il2cpp.cs:217982`.
- Buka halaman menu via bypass flag fitur: `FeatureUnlockedData.featuresUnlocked` `dump_il2cpp.cs:277868`. Client-only.

### 15. Core — semua elemen bisa equip
- **`SphereSocketTypeInfo`** `dump_il2cpp.cs:120019` — `type` 0x10, `maxCount` 0x18, `rate` 0x20 (tipe elemen socket).
- **`SphereEquippedData.sphereEquipped`** Dictionary 0x10 `dump_il2cpp.cs:218313` — tulis semua slot/elemen.
- Config rate: `SphereConfig.socketTypeRates` `dump_il2cpp.cs:119796`. Client-only.

### 16. Orb Level 999 — **DIKONFIRMASI = Sphere (sistem Core)**
- Token `Orb`/`sphereLevel` tidak ada di dump; level Sphere dipetakan ke tier/nilai int:
  - **`SphereGenerateSlotInfo.tier`** string 0x28 `dump_il2cpp.cs:119907` (kelas `dump_il2cpp.cs:119901`) — tier generasi sphere.
  - **`SphereEquippedData.sphereEquipped`** Dictionary<string,Dictionary<string,int>> 0x10 `dump_il2cpp.cs:218316` — nilai int per slot = kandidat "level" instance.
  - Config: `SphereConstants` `dump_il2cpp.cs:119873` (`maxSocketCount`, `initSphereIds`); `SphereRarityInfo` `dump_il2cpp.cs:119963`.
- **Teknik saat eksekusi:** tulis `tier`/nilai int → 999 (atau set rarity max). Client-only (save sync).

### 17. Change reward now dengan gacha
- **`GachaEventDrawLogic`** `dump_il2cpp.cs:272004` — **`PickItemId`** `dump_il2cpp.cs:272012`, **`PickRewardInfo`** `dump_il2cpp.cs:272018`, **`RandomPick`** static `dump_il2cpp.cs:272036`, `GetTotalRewardInfos`.
- Objek reward: **`GachaEventRewardInfo`** `dump_il2cpp.cs:272397` — `itemId` 0x10, `itemWeight` 0x18, **`itemTier` 0x20 `dump_il2cpp.cs:272402`**, `itemValue` 0x30.
- Teknik: hook `PickRewardInfo` → return reward pilihan. Client-only (server bisa re-roll via `GachaEventRandomSeedData` `dump_il2cpp.cs:272387`).

### 18. Free upgrade/ascend/evo ancient weapon & spirit
- **Konsumsi material (kunci gratis):** `AbsCheckAndConsumeMaterialCmd` `dump_il2cpp.cs:319365` (base `UpgradeSpiritCmd`/`LevelUpEquipmentCmd`) + `CheckAndConsumeResourcesCmd` `dump_il2cpp.cs:243806` / `CheckAndConsumeResourcesSignal` `dump_il2cpp.cs:244281` → hook selalu-lulus = gratis untuk semua alur upgrade.
- **Spirit:** `UpgradeSpiritCmd` `dump_il2cpp.cs:317267`; `SpiritArtifactUpgradeLogic : UpgradeItemLogic` `dump_il2cpp.cs:213494`; `GetUpgradeCost()` `dump_il2cpp.cs:247697`; naik tier: `AscendSpiritCmd` `dump_il2cpp.cs:316518`, `EvolveSpiritCmd` `dump_il2cpp.cs:316722`.
- **Ancient:** `AncientWeaponCollectData.level` ProtectedInt 0x20 `dump_il2cpp.cs:375339` (kelas; field di dalamnya); cap `WorldRankUtils.GetAncientLevelCap` `dump_il2cpp.cs:15877`, `GetAscendRarityCap` `dump_il2cpp.cs:15883`, `GetEvolveRarityCap` `dump_il2cpp.cs:15889`.
- Client-only (material di-audit via `ResourceData.logConsume`).

### 19. Free upgrade/ascend/evo set weapon & armor
- Sama seperti #18: **`LevelUpEquipmentCmd`** `dump_il2cpp.cs:320974` + `AbsCheckAndConsumeMaterialCmd` `dump_il2cpp.cs:319365` + `CheckAndConsumeResourcesSignal` `dump_il2cpp.cs:244281`.
- Ascend/evo set: `AscendEquipmentCmd` `dump_il2cpp.cs:319856`, `EvolveEquipmentCmd` `dump_il2cpp.cs:320608`.
- Level: `EquipmentCollectData.level` `dump_il2cpp.cs:323207`; logic `LevelUpEquipmentLogic` `dump_il2cpp.cs:324273`. Client-only.

### 20. Semua rarity pada gacha
- Pakai titik #17: paksa `GachaEventRewardInfo.itemTier` `dump_il2cpp.cs:272402` / filter `GetTotalRewardInfos` → semua tier termasuk tertinggi.
- Referensi rarity: `WorldRankUtils.GetAscendRarityCap` `dump_il2cpp.cs:15883`; rarity sphere `SphereConfig.rarityInfos` `dump_il2cpp.cs:119796`. Client-only (sama risiko re-roll server).

### 21. Stats scales
- **`Stats`** `dump_il2cpp.cs:164532` — `baseFloatValue` 0x18, **`bakedFloatValue` 0x28 `dump_il2cpp.cs:164538`**, `overriddenFloatValue` 0x60 (ProtectedDouble).
- Config scale: `StatScaleByGradeInfo` `dump_il2cpp.cs:123566`; `BonusStatScaleByLevelInfo` `dump_il2cpp.cs:123653`; `EquipmentLevelUpInfo` (statScale 0x20) `dump_il2cpp.cs:112671`; `UpgradeGemInfo` `dump_il2cpp.cs:114033`.
- Teknik: tulis `overriddenFloatValue`/scale di bake. Campuran: battle-side work, config yang di-save client-only.

### 22. Unlimited tickets
- **`GachaEventData.ticketData`** ResourceData 0x18 `dump_il2cpp.cs:272268`.
- Set saldo: **`ResourceData.set_Value(ProtectedInt)`** `dump_il2cpp.cs:102059`.
- Cmd: `AddGachaEventTicketCmd` `dump_il2cpp.cs:271494`, `ConsumeGachaEventTicketCmd` `dump_il2cpp.cs:271550`; beli `BuyFortuneBox2EventTicketLogic` `dump_il2cpp.cs:275140`.
- **Client-only** — `logAdd/logConsume` di ResourceData kemungkinan diaudit server.

### 23. Unlimited keys
- **`KeyData`** `dump_il2cpp.cs:150953` — `interval` 0x10 `dump_il2cpp.cs:150956`, `maxKey` 0x14 `dump_il2cpp.cs:150957`, **`curKey` float 0x18 `dump_il2cpp.cs:150958`**, `lastTimeRecovery` 0x20.
- Pemilik: `MainCharacterData.adventureKeyData` 0x80 `dump_il2cpp.cs:101148`.
- Teknik: tulis `curKey = maxKey` (atau `interval` → regen instan). Client-only.

### 24. Free shop Ancient Opals
- **`UserData.AncientOpalData`** ResourceData 0x80 `dump_il2cpp.cs:102468`.
- Belanja: `AncientOpalProcess : AbsItemProcess` `dump_il2cpp.cs:283467`; konversi `ConvertAncientOpalToGachaTicketLogic : AbsPurchaseCurrencyLogic` `dump_il2cpp.cs:271932` + `ConvertAncientOpalToGachaTicketCmd` `dump_il2cpp.cs:271625`; harga `ToOpalPrice` `dump_il2cpp.cs:103458`.
- Set saldo: `ResourceData.set_Value` `dump_il2cpp.cs:102059`.
- **Client-only, risiko tinggi** — purchase terkait IAP/Firebase (server-validated).

### 25. Pilih tipe substat dengan level maksimal
- **`AncientWeaponConfig.GetSubStatScale(Rarity, Grade)`** `dump_il2cpp.cs:108286`; `AncientWeaponUtils.GetSubStatScale(...)` static `dump_il2cpp.cs:373192`; info `AncientWeaponSubStatScaleInfo` `dump_il2cpp.cs:375855`.
- Reroll/bobot: `RerollSubstatWeightInfo` `dump_il2cpp.cs:116343`.
- Jumlah substat: `SkillShardRarityInfo.subStatCount` ProtectedInt[] 0x28 `dump_il2cpp.cs:117769`; `SpiritArtifactConfig.Constants.subStatCountMax` 0x40 `dump_il2cpp.cs:120497`.
- Client-only.

### 26. Auto Tier / Ascended set — **DIKONFIRMASI = naikkan grade ke Ascended**
- **Kunci:** `EquipmentConfigId` `dump_il2cpp.cs:323356` — field **`grade` (Grade) 0x40 `dump_il2cpp.cs:323364`**, `rarity` 0x14, dan method **`SetGrade(Grade)` `dump_il2cpp.cs:323388`** → hook/paksa Grade Ascended.
- **Command ascend/evolve (dispatch lokal):** `AscendEquipmentCmd` `dump_il2cpp.cs:319856`, `EvolveEquipmentCmd` `dump_il2cpp.cs:320608`, `AscendSpiritCmd` `dump_il2cpp.cs:316518`, `EvolveSpiritCmd` `dump_il2cpp.cs:316722`; UI `EvolveEquipmentButtonLogic` `dump_il2cpp.cs:323755`.
- Cap: `WorldRankUtils.GetAscendRarityCap` `dump_il2cpp.cs:15883`, `GetEvolveRarityCap` `dump_il2cpp.cs:15889`; `AncientWeaponConstant.maxRarity` `dump_il2cpp.cs:375380`.
- Konfigurasi set: `SetInfo` `dump_il2cpp.cs:113069`, `SetBonusInfo` `dump_il2cpp.cs:113143`, `SetAvailableInfo` `dump_il2cpp.cs:113196`.
- Client-only (Command = sinkron server).

### 27. Developer Mode / Hack Tool — **DIKONFIRMASI = halaman Hack Tool di menu mod**
- Game **tidak punya cheat menu built-in** (grep `cheat|godMode|debugMenu` = 0) — flag debug bawaan hanya pendukung: `AIAgent.debugMode` 0x40 `dump_il2cpp.cs:199373`, `DebugComponent` `dump_il2cpp.cs:59647`, `EntityDebug` `dump_il2cpp.cs:385496`.
- **Deliverable:** halaman "Hack Tool" di menu mod — master toggle + tombol debug untuk semua fitur #1–#26 (pola menu mod yang sudah ada).

---

## Ringkasan risiko

| Kelas fitur | Nomor | Sifat |
|---|---|---|
| Battle sim (HP, dmg, invis, cd, atkspd) | 1,2,4,5,6 | Client-side — kemungkinan work |
| Dispatch Command menang | 3 | Client-only, reward bisa diaudit |
| Meta/save (level, unlock, star, playtime, substat, set) | 8–13,15,18,19,21,25,26 | Client-only, risiko revert saat sync |
| Currency (ticket, key, opal) | 22,23,24 | Client-only, `logAdd/logConsume` audit |
| Gacha pick | 17,20 | Client-only, server bisa re-roll (seed) |
| Unban | 7 | **Server-side** — hanya sembunyikan popup |
| Sphere/"Orb" & grade Ascended | 16,26 | Client-only (konfirmasi user: Sphere; naik grade → Ascended) |
| Dev | 27 | **Halaman Hack Tool di menu mod** (konfirmasi user) |

**Status ambigu: TIDAK ADA SISA — 27/27 kandidat terpetakan.**

## Aturan fase eksekusi (diingat, belum dikerjakan)
- Slug lisensi saat eksekusi: **`shadow` / `0.1.5`** (literal hanya di `LicenseNative.cpp`, balik `OBFUSCATE`).
- Nama halaman UI menu diperbarui saat eksekusi.
- Gate tetap: `git diff --check`, gate lisensi dex, tanpa fabrikasi offset (gap <16 → hook, ≥16 → patch return konstan).
- Dump tidak diubah; kutipan baris wajib `dump_il2cpp.cs:<baris>` (atau `dump_unity.cs:` bila dipakai).
