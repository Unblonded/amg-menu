# amg-menu

A small Dear ImGui desktop tool for the Mercedes **IC204** instrument cluster.

**Read-only by default.** It identifies the cluster, backs up the full 16 KB
EEPROM, and reports which bytes at `0x1D0` would need to change for a given
display preset. Writing the **9-byte AMG coding window at `0x1D0`** is possible
but **off until you turn it on**, and even then both transports refuse at the
wire any write that is not exactly that window — no other address, length, or
service can ever be written. See **Writing the AMG coding** below.

## What it does

- **Connect** over a **Tactrix OpenPort 2.0** (native `ar` protocol, direct CAN
  @ 500 kbit/s) or a generic **ELM327**.
- **Auto-detects the adapter** on startup (or with **Re-detect**): an OpenPort
  by its USB ids alone; an ELM327 (USB or Bluetooth) by a careful `ATI` probe
  that finds the baud rate too. Only ports that look like OBD adapters are
  probed, and the probe talks to the adapter, never to the car. You can still
  override everything under **Manual settings**.
- **Identify SW0** via `22 F121` (with fallbacks) — the 10-digit SW part number.
- **Load a CBF** description file (read-only) and cross-check the identified SW
  against the identifiers embedded in it.
- **Full EEPROM backup** → read twice, compared, then saved as a timestamped `.bin` under `./backups`.
  Some ranges (e.g. `0x0000`–`0x01BF`) are refused without SecurityAccess
  (`7F 23 33`). Those are mapped to 16-byte precision and skipped, and the rest
  is saved as `..._PARTIAL.bin` with a `..._PARTIAL.txt` listing the gaps (filled
  with `00`; never write a partial file back to a cluster).
- **Battery voltage** in the header, measured by the adapter at OBD pin 16
  (`atr 16` on OpenPort, `ATRV` on ELM327) every 3 s, also during a backup.
- **Probe `0x1D0`**: read the live 9-byte coding window, classify it against a
  table of known display presets, and log exactly which byte offsets differ from
  a chosen target (e.g. `COLOR_3POT_AIR`).
- **Back up `0x1D0` (9 bytes)**: a read-only one-click save of just the coding
  window to `ic204_0x1D0_saved_*.bin` (+ `.txt`), separate from a full dump —
  your undo file for any coding change.

Memory reads need **no security unlock**: backup and probe read straight away,
so no seed is requested and no key is ever sent. Only if a cluster refuses a
read with `7F 23 33` (securityAccessDenied) does the app fall back to the
`27 09` / `27 0D` unlock.

## Writing the AMG coding (optional, off by default)

Writing changes the cluster. The app keeps the risk as small as it can:

- **Only `0x1D0`, only 9 bytes.** The wire gate in both transports permits a
  single write PDU — `3D 14 10 00 01 D0 09` + 9 bytes — and nothing else, and
  only while writing is armed. A wrong address or length never reaches the bus.
- **Preconditions.** Connected, vehicle checklist ticked, `0x1D0` backed up this
  session (a full EEPROM backup **or** the standalone 9-byte backup), `0x1D0`
  probed, and the current bytes recognized (cleared `FF` or a known preset).
  Unrecognized bytes are never overwritten.
- **Before/after.** The current 9 bytes are saved to
  `ic204_0x1D0_before_*.bin` first; the new bytes are then written, read back,
  and compared. If the read-back is wrong, the old bytes are written back and
  re-verified.
- **Restore.** *Restore 0x1D0 from file…* loads a previously saved 9-byte `.bin`
  (exactly 9 bytes, or it's rejected) and writes it back through the very same
  gated, armed, read-back-verified path — the way to undo a coding change.
- **Arming.** You must tick *Arm writing* and type `WRITE` in the confirmation
  dialog. Writing re-locks the cluster (default session) as soon as it finishes,
  and every connect/disconnect starts with writing off again.

### SecurityAccess key

Writing needs the `27 09` / `27 0D` unlock. The key is **not** computed by this
app. Two options:

- **UnlockECU console** — point the app at a built
  [`consoleunlockecu`](https://github.com/jglim/UnlockECU) and its `db.json`.
  The app runs it as `consoleunlockecu -d db.json -n IC204_<sw> -l <level>
  -s <seed>` (via `fork`/`exec`, no shell) and reads the key back. The algorithm
  stays entirely inside UnlockECU.
- **Manual paste** — the app shows the seed; you compute the key yourself and
  paste it back.

Implement `ISeedKeyProvider` if you want a different source.

## Build

Requires CMake ≥ 3.16 and a C++17 compiler. GLFW and Dear ImGui are fetched
automatically.

```sh
cmake -S . -B build
cmake --build build -j
./build/amg-menu
```

macOS: the OpenPort 2.0 enumerates as `/dev/cu.usbmodem*` (install the Tactrix /
FTDI driver first). Linux: `/dev/ttyACM*`. Pick it in the **Connection** panel.

## Safety

- Run the car on a battery charger; a stable supply matters even for reads.
  The app won't touch the car until you tick the vehicle checklist (stationary,
  engine off, ignition on, charger connected). The header shows the live battery
  voltage, and the app warns before a backup or probe below 12.2 V.
- Both transports refuse every service except reads and — only while writing is
  armed — the one 9-byte `0x1D0` coding write (see above). Nothing else can be
  written, and the raw ELM327 AT-command path is private to the adapter setup code.
- Pick the right adapter type. The OpenPort bring-up never sends a bare CR,
  which an ELM327 treats as "repeat last command" (possibly a write left by
  another app). The ELM327 path refuses any device that doesn't identify as one.
- SecurityAccess (fallback only, see above): an all-zero seed (already unlocked) sends no key. After a
  rejected key, unlock is blocked for 10 minutes so wrong keys can't push the
  cluster's failed-attempt counter. While you paste a key, TesterPresent keeps the
  session open. Disconnecting returns the cluster to the default session.
- Memory reads are confined to the 16 KB EEPROM window, and the backup is read
  twice and compared before it's saved.
- The full backup `.bin` is your safety net — keep it off the machine.
- `.bin` dumps are git-ignored; never commit a vehicle's EEPROM.

## Layout

```
src/transport/  SerialPort, Elm327, OpenPort (+parser), AdapterDetect, ITransport
src/uds/        UdsClient (10/22/23/27/3E reads + scoped 3D write),
                SeedKeyProvider, UnlockEcuProvider
src/cbf/        CbfFile (read-only identifier extraction)
src/flow/       Ic204Backup, CodingAnalyzer, Ic204Coding (write), ClusterVariants
src/util/       Hex, Log, ExePath
src/app/ ui/    App panels + theme, FileDialog
```
