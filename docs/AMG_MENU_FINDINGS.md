# IC204 AMG Menu — Findings from the Android app

Reverse-engineering notes for **"AMG Menu Coding – ELM327"** `com.mscsi.amgmenu`
v1.1.1 (versionCode 34), decompiled with jadx. This is the reference the
`amg-menu` tool is built from. It documents how the Android app enables the
hidden AMG menu on a Mercedes **IC204** cluster.

> **Scope / boundary.** This document describes the mechanism thoroughly. It
> intentionally does **not** reproduce the proprietary SecurityAccess key tables
> or a ready-to-run key generator — those stay in the APK. The `amg-menu` tool
> keeps the seed→key step pluggable (`ISeedKeyProvider`) by design. Everything
> else (addressing, UDS sequences, coding values, transports) is documented in
> full because it is needed to operate safely and is read-only.

---

## 1. App overview

| | |
|---|---|
| Package | `com.mscsi.amgmenu` |
| Title | AMG Menu Coding – ELM327 |
| Version | 1.1.1 (code 34), minSdk 24 |
| Permissions | BLUETOOTH / BLUETOOTH_CONNECT / BLUETOOTH_SCAN, INTERNET, `com.android.vending.BILLING`, CHECK_LICENSE |
| Transports | ELM327 (Bluetooth) **and** Tactrix OpenPort 2.0 (USB) |
| Licensing | Play Billing + license check gate the coding/unlock features |
| Authoring | Log/UI strings are **Turkish** |

Relevant packages: `flow/` (orchestration), `seedkey/` (security access),
`elm/` and `openport/` (transports), plus `MainActivity`, `BillingManager`,
`Prefs`, `SplashActivity`, `SettingsActivity`, `FileLogger`.

---

## 2. Cluster memory map (the important part)

The IC204 coding lives in a 16 KB EEPROM image read/written via UDS
**ReadMemoryByAddress (0x23)** / **WriteMemoryByAddress (0x3D)** with address
length format id **`0x14`** (4-byte address, 1-byte length).

| Name | Offset | Notes |
|---|---|---|
| EEPROM size | `0x4000` (16384) | full dump size |
| Base candidates | `0x10000000`, `0x80000000` | an addressing mirror base is prepended to the offset |
| Signature | `0x01C0` (448) | must read `09` followed by 15× `FF` to confirm base/cluster |
| **AMG coding** | **`0x01D0`** (464) | **9 bytes** — the AMG menu / display configuration |
| Diesel preheat | `0x0260` | read for display only; irrelevant on petrol cars |

So the live read of the coding window is:

```
request : 23 14 <base+0x01D0 as 4 bytes> 09      e.g. 23 14 10 00 01 D0 09
response: 63 <9 bytes>
```

A write (performed by the Android app; **not** by `amg-menu`) is:

```
3D 14 <base+0x01D0> 09 <9 bytes>     positive response 7D
```

`detectBase()` reads `0x01C0` with both base candidates and keeps whichever
returns the `09 + 15×FF` signature. `fullReadEeprom()` then dumps all 16 KB,
probing the largest block size the ECU will serve (240 → 128 → 64 → 32 → 16)
with a per-byte fallback, and issues `3E 00` keep-alive every 20 reads.

---

## 3. The AMG coding values (`ClusterVariant`)

`0x01D0` is **not a single on/off flag** — it is a 9-byte preset that encodes the
display type (mono vs colour), gauge layout (3-pot vs 5-pot), and suspension
(standard vs AIRMATIC) together with the AMG menu enable. `FF…` means **off**.

Eight-byte presets are compared as `[b0, b1, FF×6]` plus a trailing `FF`;
`COLOR_3POT*` use the full 9 bytes.

| # | Variant | 0x1D0 bytes |
|---|---|---|
| 1 | MONO_FULL_V1 | `10 20 FF FF FF FF FF FF FF` |
| 2 | MONO_FULL_V2 | `FC FF FF FF FF FF FF FF FF` |
| 3 | MONO_FULL_V3 | `60 FF FF FF FF FF FF FF FF` |
| 4 | MONO_MINI | `40 FF FF FF FF FF FF FF FF` |
| 5 | MONO_MINI_AIR | `20 FF FF FF FF FF FF FF FF` |
| 6 | COLOR_5POT_V1 | `60 FF FF FF FF FF FF FF FF` |
| 7 | COLOR_5POT_V2 | `10 20 FF FF FF FF FF FF FF` |
| 8 | COLOR_5POT_AIR1 | `20 10 FF FF FF FF FF FF FF` |
| 9 | COLOR_5POT_AIR2 | `20 30 FF FF FF FF FF FF FF` |
| 10 | COLOR_5POT_AIR3 | `20 40 FF FF FF FF FF FF FF` |
| 11 | COLOR_5POT_AIR4 | `20 60 FF FF FF FF FF FF FF` |
| 12 | **COLOR_3POT** | `60 E3 0A 64 78 40 A0 E0 00` |
| 13 | **COLOR_3POT_AIR** | `40 E3 0A 64 78 40 A0 E0 00` |

**Off / clear:** all `FF` for the preset's length.

**Classification logic (`matchOpen` / `isAllFf`):** read the 9 bytes; if all
`FF` → AMG off; else exact-match against the table → "ON – <variant>"; else
**unrecognised**. Note that some 8-byte presets collide (`MONO_FULL_V3` and
`COLOR_5POT_V1` are both `60 FF…`); the written bytes are identical, only the
label differs, so the operator's knowledge of mono-vs-colour hardware decides
the label, not the bytes.

### Target for this vehicle
W218 **CLS550, AIRMATIC, colour 3-pot cluster** → **`COLOR_3POT_AIR` =
`40 E3 0A 64 78 40 A0 E0 00`**. The only difference from non-AIRMATIC
`COLOR_3POT` is the first byte (`40` vs `60`).

---

## 4. The write/activate flow (context — `amg-menu` does NOT do this)

`AmgFlow.kt` is the orchestration. The safety-critical sequence:

1. `unlockBoth(sw)` — extended session, then SecurityAccess level 9 **and** 13.
2. `discoverBase()` — re-verify the `0x01C0` signature live before any write.
3. `activateVariant(sw, chosen)`:
   - read 9 bytes at `0x01D0`;
   - if **unrecognised** (not FF, not a known preset) → **abort, no write**
     ("0x01D0'da TANINMAYAN veri, güvenlik için YAZILMADI");
   - if already the chosen variant → no-op;
   - else write `chosen.open`, **read back and verify**; on mismatch **write the
     original back** (rollback); finally `11 01` ECU reset.
4. `closeAmg(sw)` writes all `FF` to disable.
5. `restoreFull(...)` restores from a 16 KB `.bin`: diffs into 8-byte blocks,
   shows a plan, writes only changed blocks with retries and per-block verify.

Phase tags (`PH_*`): `base`, `base_ok`, `unlock9/13`, `read`, `write`, `reread`,
`verified`, `reset`, `rollback`, `snapshot`, `compare`, `restore`, `restored`.
Constants: `EEPROM_SIZE=16384`, `SIG_OFFSET=448`.

The write (`3D`) uses an 8000 ms response timeout and expects `7D`.

---

## 5. SecurityAccess seed/key (`Ic204SeedKey`)

Memory reads/writes require the cluster to be unlocked at **two** levels.

| UDS request | Response | Internal level | Salt set |
|---|---|---|---|
| `27 09` (requestSeed) | `67 09 <8-byte seed>` | 9 → **5** | `SALT5` |
| `27 0A` (sendKey) | `67 0A` | — | — |
| `27 0D` (requestSeed) | `67 0D <8-byte seed>` | 13 → **7** | `SALT7` |
| `27 0E` (sendKey) | `67 0E` | — | — |

**Key routine (structure, not reproduced):** the 8-byte seed is permuted into a
working buffer; a per-SW 8-byte **salt vector** (selected by level: SALT5 or
SALT7) is folded in through a `saltTransform` of bitwise rotations and XOR
mixing; an **LFSR feedback** loop runs a seed-derived number of rounds; two
`half()` mixing passes apply 32-bit little-endian adds; a final permutation
yields the 8-byte key. `isSupported(sw)` ≡ the SW appears in `SALT5`.

The salt vectors and exact transform remain in `seedkey/Ic204SeedKey.java`; they
are the paid/licensed secret and are **not** copied here or into `amg-menu`.

**Negative responses handled:** `7F 27 35` invalidKey (usually wrong SW block),
`7F 27 36` exceedAttempts (lockout), `7F 27 37` requiredTimeDelay (~10 min wait),
`7F 27 22` conditionsNotCorrect.

### Supported SW blocks (compatibility list — `SALT5` keys, 42 entries)

```
1979021501 1979023801 1979025200 1979027000
2044420721 2044421121 2044421221 2044421521 2044421621 2044421921
2044422121 2044422221 2044422521 2044422621 2044422921 2044423021
2044423621 2044423721 2044423921
2049022403 2049022600 2049022602 2049022700 2049022702 2049022903
2049023401 2049024102 2049024301 2049024802 2049026403 2049026503
2049027103 2049027203 2049028303 2049028902
2124420721
2129021909 2129023005 2129026108
2189020500 2189021001 2189028400
```

Several SW numbers share an identical salt vector (e.g. the
`2049022903 / …26403 / …26503 / …28303` group, and the three `2129…` entries),
implying the same cluster hardware/firmware generation.

**This vehicle:** SW **`2049022903`** is present → supported.

---

## 6. SW identification (`SwIdentifier`)

Reads SW0 to pick the right salt set. Primary DID **`22 F121`**; if no 10-digit
match, it scans a fallback list and parses the ASCII payload, keeping the first
10 digits and matching against the known-SW set.

Fallback DIDs (`F1_DIDS`): `F121 F100 F10D F10E F10F F111 F150 F151 F153 F154
F155 F15A F15B F160 F161 F162 F170 F171 F172 F18C F190 F1A0`.

`AmgReadResult` carries: `swVersion`, `level9Ok`, `level13Ok`, `bytes01D0`,
`bytes0260`, `proposed01D0`, `variant` (auto-detected proposal).

---

## 7. Transports

Both implement a common `UdsLink` interface: `request(hex, pendingRetries)`,
`responseTimeoutMs`, `verbose`, `readOnly`.

### 7.1 ELM327 (`elm/`)
AT-command ELM clone over Bluetooth serial; ISO-TP auto-assembled by the
adapter. Standard bring-up (`ATZ/E0/S0/H1/SP6/CAF1`, `ATSH`, `ATCRA`).

### 7.2 Tactrix OpenPort 2.0 (`openport/`) — native protocol
| | |
|---|---|
| USB id | VID `0x0403` (FTDI), PID `0xCC4C` / `0xCC4D`, CDC-ACM |
| Line | 115200 8N1, DTR+RTS asserted |
| macOS device | `/dev/cu.usbmodem*` |
| Default CAN ids | **tx `0x60A`, rx `0x481`** (direct CAN) |
| CAN | 500 kbit/s |

Bring-up: write `\r\n\r\n`; `ati`→`ari` (version); `ata`→`aro`;
`ato5 0 500000 0`→`aro` (open CAN channel 5); `atf5 1 0 4` + 8-byte
mask `00 00 07 FF` / pattern `00 00 (rx>>8)&7 (rx&FF)` → `arf <id>`; then
`3E 00` ×3 to wake the gateway.

Framing: requests sent as ASCII `att5 <len> 0\r\n` followed by raw bytes
`00 00 (tx>>8)&7 (tx&FF)` + 8-byte CAN payload. **ISO-TP** done in software:
single frame `[len, data…]`; first frame `1x xx` + flow-control `30 00 00` +
consecutive frames `2n …`. Responses arrive as binary packets on channel 5,
type 0, with a 4-byte big-endian CAN id at payload offset 4 and CAN data from
offset 8; frames whose id ≠ rxId are dropped.

**Read-only allowlist (enforced in the OpenPort link):** only SIDs
`10` (subfn 1/3 only), `19`, `1A`, `21`, `22`, `23`, `27`, `3E` are allowed out;
any write service is refused before transmit. `amg-menu` replicates this.

Stream parser: resynchronises on ASCII `ar`; channel digit `'3'..'6'`; binary
packet is `ar <ch> <len> <type> <payload[len-1]>`, otherwise a `\n`-terminated
text line; error lines start `are`.

---

## 8. How `amg-menu` maps to these findings

| Finding | `amg-menu` location |
|---|---|
| 0x1D0 / 0x1C0 / 16 KB / base | `src/flow/Ic204Backup.*` |
| ClusterVariant table (§3) | `src/flow/ClusterVariants.h` |
| Coding classify + diff | `src/flow/CodingAnalyzer.*` |
| UDS 10/22/23/27/3E | `src/uds/UdsClient.*` |
| Seed/key (pluggable, not embedded) | `src/uds/SeedKeyProvider.h` |
| SW ident DIDs (§6) | `startIdentify()` in `src/app/App.cpp` |
| OpenPort protocol (§7.2) | `src/transport/OpenPort*.{h,cpp}` |
| ELM327 | `src/transport/Elm327.*` |

`amg-menu` is **read-only**: it implements §2 reads, §3 classification/diff, §5
unlock handshake (key pasted by operator), §6 identify, and §7 transports. It
omits every §4 write and the §5 key tables.

---

## 9. Open items / verification targets

- Confirm the OpenPort default ids (`0x60A`/`0x481`) are what the app passes at
  the call site vs. the `OpenPortUds` constructor defaults.
- Confirm `0x0260` semantics and whether reading it is useful on petrol cars.
- Validate the ISO-TP multi-frame TX path against a real OpenPort capture.
- Decode the meaning of the `COLOR_3POT` tail bytes (`E3 0A 64 78 40 A0 E0 00`).
