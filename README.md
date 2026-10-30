# amg-menu

A small Dear ImGui desktop tool for the Mercedes **IC204** instrument cluster.

**Read-only by default.** It identifies the cluster, backs up the full 16 KB
EEPROM, and reports which bytes at `0x1D0` would need to change for a given
display preset. Writing the **9-byte AMG coding window at `0x1D0`** is possible
but **off until you turn it on**, and even then both transports refuse at the
wire any write that is not exactly that window with a known value — no other
address, length, value or service can ever be written. See **Writing the AMG
coding** below.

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

Writing changes the cluster. The app keeps the risk as small as it can, but it
can't remove it: see **What the app can't protect you from** below.

**What can reach the bus.** Both transports use one wire gate, checked right
before anything is sent:

- Reads are allowed by exact shape, inside the 16 KB EEPROM window. Resets,
  routines, downloads, `2E` and every other service are refused.
- The only write is `3D 14 10 00 01 D0 09` + 9 bytes, and the 9 bytes must be
  cleared (`FF`) or a known preset. Any other address, length or value never
  reaches the bus, even from a bug.
- It passes only while writing is enabled, only to the cluster's CAN ids
  (`60A`/`481`), only over an OpenPort, and at most 3 times per attempt (the write
  + 2 tries at putting the old bytes back).
- Unlock requests only ever go to the cluster's CAN ids.

**Before a write starts**, all of these must hold (the panel lists them):

- Connected, vehicle checklist ticked, and the CAN ids are the cluster's.
- The adapter is an **OpenPort 2.0**. The write is too long for one CAN frame, and
  ELM327 adapters refuse or mangle that, so they're limited to reads and backups.
- SW identified, **full EEPROM backup** taken and `0x1D0` probed **on this
  connection**. Disconnecting forgets all of it, because the next connection may
  be a different car. A partial backup that skipped `0x1D0` doesn't count.
- Current bytes recognized (cleared `FF` or a known preset). Only a restore can
  replace unrecognized bytes.
- Battery between the **minimum battery** slider and 15.5 V at the adapter. This
  is a hard stop, and no reading counts as a fail. The slider runs from 12.0 to
  15.0 V and starts at 12.8 V. With the ignition on, a battery alone sits below
  12.8 V, so at that setting or higher the check shows a charger is really
  connected. Set it lower and the app warns you that it can no longer tell. A
  running engine can also reach it, so the engine-off check is still yours.
- **Rehearse** passed for this exact change. It runs every check a write would,
  saves the old bytes, then stops, with writes off at the wire. A different preset
  or different current bytes needs a new rehearsal, and each write uses one up.
- *Arm writing* ticked, then `WRITE` typed. Arming covers one attempt and lapses
  after 2 minutes. The vehicle checklist lapses after 15 minutes.

**During a write:**

- The battery is re-read, and the cluster must still report the same SW.
- `0x1C0` signature checked; current bytes read twice, and they must match what
  you confirmed on screen.
- The current bytes are saved to `ic204_0x1D0_before_*.bin` (never overwriting
  another file, and read back to prove it worked), and the attempt is recorded in
  `ic204_write_journal.log` before anything is sent.
- Battery and Cancel are checked one last time, then the write goes out **once**.
  It is never re-sent automatically.
- Once the write has gone out, nothing stops the app seeing it through: no battery
  check or Cancel can interrupt the read-back or putting the old bytes back.
- The bytes are always read back, whatever the reply said. A lost reply doesn't
  mean nothing changed, and an acknowledgement doesn't mean it worked. Unless the
  cluster flatly refused, the old bytes are watched for a few seconds more, in
  case the write is still going in.
- Once the bytes are verified and the bytes around them are unchanged, the cluster
  is restarted (`11 01`) so it takes up the change, and `0x1D0` is read again to
  prove it survived. The gauges may drop out for a moment. This happens only after
  a verified write or restore, is never retried, and the battery and Cancel are
  checked first. `11 01` is refused at the wire at any other time, and every other
  reset always.
- The app won't quit until the write has finished.

**Outcomes:**

| You see | Meaning | What to do |
|---|---|---|
| Write verified, cluster restarted | New bytes confirmed, before and after the restart | Nothing |
| Write verified, restart skipped or refused | New bytes confirmed, but not applied yet | Ignition off, lock the car, let it sleep |
| Write verified, not answering yet | The restart was sent; it hasn't come back | Probe again in a moment |
| Changed across the restart | The bytes didn't survive it | Don't retry. Use the old bytes file |
| Refused / unchanged | Read back: nothing changed | Fix the cause, try again |
| Original bytes restored | Wrong bytes appeared; old ones put back and confirmed | Don't retry until you know why |
| WRITE STATE UNKNOWN | Sent, but can't be read back. The app won't write blind | Keep ignition and charger on, reconnect, probe |
| RESTORE FAILED | Wrong bytes, and they couldn't be put back | Don't power-cycle. Use the old bytes file |
| Bytes around it changed | `0x1D0` is right but nearby bytes differ | Compare with your full backup before driving |

**ORIGINAL.** The first time the app sees a SW number, it saves the bytes at
`0x1D0` to `ic204_0x1D0_original_<sw>.bin`, and from then on **ORIGINAL** appears
at the top of the target list, once a backup, probe, identify or rehearsal has run
on this connection. The file is never replaced. If older 9-byte
backups for that SW exist, the oldest is used, so changes made before this feature
don't count as the original. It's kept per SW number because the app can't read
the car's identity, so another car with the same SW would share the file: check
the bytes shown before writing. Writing it counts as a restore.

A preset write can't go out without it: the file is checked as the last step before
anything is sent, and if it can't be saved the write is refused. A restore only
warns, so a damaged file can't block recovery. It always lives in the app's default
backups folder, so choosing another backup folder can't create a new "original".

**Restore.** *Restore 0x1D0 from file...* loads a saved 9-byte `.bin` and writes
it through the same path. So recovery isn't held up, it doesn't need a rehearsal
or a full backup, just the 9 bytes backed up on this connection. The file must be exactly 9 bytes and can't come from a different SW (read from
its name). It must hold `FF` or a known preset, unless it's this app's own backup
of this cluster, so you can always get back to bytes it started with. If the
cluster currently holds unrecognized bytes, a restore can still replace them: that
is what it's for. You must type `OVERWRITE` instead, and those bytes are saved first.

### What the app can't protect you from

No software can make this risk-free. These remain, and they're yours to manage:

- **It can't see the car.** Stationary and engine off are your word. Voltage shows
  a charger or alternator is connected, not which.
- **It can't tell which preset suits your car.** It only knows the value is a
  valid one. Picking the wrong display or suspension variant is on you, though
  *Restore* puts it back.
- **Power loss or a failing cluster during the write itself.** The write takes
  about a second, and software can't stop a battery, cable or EEPROM failing in
  that second. Don't let the laptop sleep, and keep it on mains power.
- **The preset table.** The values come from the Android app. Nothing here proves
  they're right for every cluster and SW version.
- **Everything here has only been tested against simulators.** The write has
  not been proven on a real cluster. Rehearse first, and keep the full backup off
  the machine.
- **Someone else's car.** Don't make your first write on a car you can't afford to
  have off the road, and only code a car you have the owner's permission to change.

### SecurityAccess key

Writing needs the `27 09` / `27 0D` unlock. Two options:

- **Compute automatically (default)** — the IC204 seed→key algorithm from
  [jglim/UnlockECU](https://github.com/jglim/UnlockECU) is **ported natively and
  built in**, together with the per-level salts for every IC204 SW in its
  `db.json` (83 SW part numbers, 332 salt entries). Nothing external is needed:
  the app picks the right salt automatically from the SW it identified (`22 F121`)
  and the access level, computes the key in-process, and sends it. SWs not in the
  embedded table fall back to manual paste, and the write panel says up front
  whether the connected cluster's SW is covered.
- **Manual paste** — the app shows the seed; you compute the key yourself and
  paste it back.

The native port is bit-exact against UnlockECU's own IC204 test vectors (checked
in the safety tests). Implement `ISeedKeyProvider` if you want a different source.

## Build

Requires CMake ≥ 3.16 and a C++17 compiler. GLFW and Dear ImGui are fetched
automatically.

```sh
cmake -S . -B build
cmake --build build -j
open build/amg-menu.app
```

On Linux, run `./build/amg-menu` instead. The macOS app keeps backups and its
lockout file in `~/amg-menu`, outside the app, so replacing it can't lose them.

macOS: the OpenPort 2.0 enumerates as `/dev/cu.usbmodem*` (install the Tactrix /
FTDI driver first). Linux: `/dev/ttyACM*`. Pick it in the **Connection** panel.

## Safety

- Run the car on a battery charger; a stable supply matters even for reads.
  The app won't touch the car until you tick the vehicle checklist (stationary,
  engine off, ignition on, charger connected). The header shows the live battery
  voltage, and the app warns before a backup or probe below 12.2 V. Writes are
  refused outright outside the limits set in the write panel.
- Everything goes through the wire gate described above. The raw ELM327
  AT-command path is private to the adapter setup code, and an ELM327 sends only
  the bytes the gate checked.
- Pick the right adapter type. The OpenPort bring-up never sends a bare CR,
  which an ELM327 treats as "repeat last command" (possibly a write left by
  another app). The ELM327 path refuses any device that doesn't identify as one,
  and refuses to connect if setup fails: a refused `ATSH` would otherwise send
  requests to every module on the bus.
- The serial port is locked to this app while open. A write that fails part-way
  closes the link, because the adapter would otherwise join the half-sent command
  to the next one. An unplugged adapter shows **LINK LOST** and blocks writing.
- SecurityAccess (fallback only, see above): an all-zero seed (already unlocked)
  sends no key. After a rejected or unanswered key, unlock is blocked for 10
  minutes so wrong keys can't push the cluster's failed-attempt counter, and the
  same goes if the cluster answers "wait" or "too many attempts". The block
  survives a restart (`.ic204_key_lockout` next to the app). A key that's all one
  byte, or the previous seed's key still on the clipboard, is never sent. While a
  key is being computed or pasted, TesterPresent keeps the session open. Every
  action ends in the default session.
- The key algorithm is computed in-process from embedded data: no external
  program is launched and no file is read, so nothing can be substituted on the
  PATH or inherit the link to the car. It only turns a seed into a key; a wrong
  key is simply rejected by the cluster over UDS.
- Late replies can't pass for the current answer: replies must match the request's
  service, session or identifier, must come from the cluster's CAN id, and `0x1D0`
  is only trusted when two reads agree.
- Memory reads are confined to the 16 KB EEPROM window, and the backup is read
  twice and compared before it's saved. Backups never overwrite an existing file,
  are flushed to disk, are read back, and are readable only by your user.
- The full backup `.bin` is your safety net — keep it off the machine.
- `.bin` dumps are git-ignored; never commit a vehicle's EEPROM.

## Testing

`safety-tests` runs the write path against a simulated cluster, and both adapters
against simulated hardware, including lost replies, half-applied writes and a dead
bus. It needs no car or GUI.

```sh
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Run it after any change to `src/transport`, `src/uds` or `src/flow`.

## Releases

Pushing a `v*` tag builds the app for macOS (Apple Silicon and Intel) and Linux
(x86-64), runs `safety-tests` on each, and publishes a GitHub release with the
programs as plain files, plus their SHA-256 checksums. If any test fails, nothing
is published.

```sh
git tag v0.1.0
```

```sh
git push origin v0.1.0
```

Running the **Release** workflow by hand from the Actions tab does the build and
tests only, and publishes nothing.

Releases hold plain programs, which aren't marked as runnable after downloading,
so run `chmod +x` on them first. The macOS one isn't signed with an Apple developer
ID, so clear its download flag too:

```sh
xattr -d com.apple.quarantine amg-menu-v0.1.4-macos-universal
```

GitHub can't host a `.app` because it's a folder. To get one, build it from source
as above: `build/amg-menu.app` can be dragged into Applications.

## Layout

```
src/transport/  SerialPort, Elm327, OpenPort (+parser), AdapterDetect, ITransport
src/uds/        UdsClient (10/22/23/27/3E reads + scoped 3D write),
                SeedKeyProvider, UnlockEcuProvider (embedded IC204 key),
                Ic204KeyAlgo (native port), Ic204SaltTable (embedded salts)
src/cbf/        CbfFile (read-only identifier extraction)
src/flow/       Ic204Backup, CodingAnalyzer, Ic204Coding (write), WriteGate,
                ClusterVariants
src/util/       Hex, Log, ExePath, SafeFile
src/app/ ui/    App panels + theme, FileDialog
tests/          safety-tests: simulated cluster and adapters
```
