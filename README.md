# amg-menu

A small Dear ImGui desktop tool for the Mercedes **IC204** instrument cluster.

**This build is read-only (probe + backup only).** It identifies the cluster,
backs up the full 16 KB EEPROM, and reports which bytes at `0x1D0` would need to
change for a given display preset. It does **not** write to the cluster — there
is no `WriteMemoryByAddress`/`WriteDataByIdentifier` path in the code, and both
transports (OpenPort and ELM327) additionally refuse any non-read service at the wire.

## What it does

- **Connect** over a **Tactrix OpenPort 2.0** (native `ar` protocol, direct CAN
  @ 500 kbit/s) or a generic **ELM327**.
- **Identify SW0** via `22 F121` (with fallbacks) — the 10-digit SW part number.
- **Load a CBF** description file (read-only) and cross-check the identified SW
  against the identifiers embedded in it.
- **Full EEPROM backup** → read twice, compared, then saved as a timestamped `.bin` under `./backups`.
- **Probe `0x1D0`**: read the live 9-byte coding window, classify it against a
  table of known display presets, and log exactly which byte offsets differ from
  a chosen target (e.g. `COLOR_3POT_AIR`).

Security unlock (`27 09` / `27 0D`) is required by the cluster before memory
reads. The **key is not computed by this app** — when the ECU returns a seed, the
UI shows it and waits for you to paste the 8-byte key from your own licensed key
tool. Implement `ISeedKeyProvider` if you want to automate that step.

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
- The full backup `.bin` is your safety net — keep it off the machine.
- `.bin` dumps are git-ignored; never commit a vehicle's EEPROM.

## Layout

```
src/transport/  SerialPort, Elm327, OpenPort (+parser), ITransport
src/uds/        UdsClient (10/22/23/27/3E/11 reads), SeedKeyProvider
src/cbf/        CbfFile (read-only identifier extraction)
src/flow/       Ic204Backup, CodingAnalyzer, ClusterVariants (reference table)
src/app/ ui/    App panels + theme
```
