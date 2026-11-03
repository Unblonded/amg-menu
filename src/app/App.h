#pragma once
#include "transport/Elm327.h"
#include "transport/OpenPort.h"
#include "transport/AdapterDetect.h"
#include "uds/UdsClient.h"
#include "uds/SeedKeyProvider.h"
#include "cbf/CbfFile.h"
#include "flow/Ic204Backup.h"
#include "flow/CodingAnalyzer.h"
#include "flow/Ic204Coding.h"
#include "flow/Ic204Lamp.h"
#include "flow/WriteGate.h"

#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <array>
#include <memory>

// The application: owns device state and draws the ImGui panels. Long-running
// car operations run on a single worker thread; the manual seed/key handoff
// (only used if a cluster refuses reads without it) is marshalled back to the UI
// thread through KeyExchange.
//
// The app is READ-ONLY by default: identify, read/back-up EEPROM, probe coding.
// Writing the 9-byte AMG coding window at 0x1D0 is possible but off until the
// operator explicitly enables it, and even then the transport refuses any write
// that is not exactly that window.
class App {
public:
    App();
    ~App();

    void draw(); // called once per frame
    // False while a write is running. Quitting then would leave the window frozen
    // until it finishes, inviting a force-quit in the middle of the write.
    bool mayClose();

private:
    // ---- panels ----
    void drawHeaderBar();
    void drawBasicPanel();      // clean tab: dropdown + Check + Write
    void drawConnectionPanel();
    void drawCbfPanel();
    void drawActionsPanel();
    void drawCodingPanel();
    void drawWritePanel();
    void drawLogPanel();
    void drawKeyModal();
    void drawTargetCombo();     // the full preset dropdown (Advanced)
    void drawBasicTargetCombo();// ORIGINAL / AMG(remembered preset) only (Basic)
    void requestWriteConfirm(); // stage the write and open the confirm modal
    void drawWriteConfirmModal();

    // ---- worker actions (run off-thread) ----
    void startConnect();
    void startIdentify();
    void startBackup();
    void startBackupCoding();  // read-only: save just the 9 bytes at 0x1D0
    void startReadPreheat();   // read-only: sample the 0x0260 "diesel preheat" bytes
    void startProbeLamp();     // read-only: read the 10-byte lamp window + preview the change
    void startRehearseLamp();  // dry-run the lamp write (backs up + every check, no write)
    void startWriteLamp();     // the guarded 0x0269 lamp write
    void requestLampConfirm(); // stage the lamp write and open the confirm modal
    void drawLampPanel();      // the "Lamp fix (0x0269)" block
    void drawLampConfirmModal();
    const char* lampBlocker() const;  // lamp write preconditions
    uint8_t     lampChoiceValue() const;
    void startProbe();
    void startRehearsal();     // read-only: every check a write would do, then stop
    void startWriteCoding();   // the only action that changes the cluster
    void expireConfirmations(); // UI thread: un-tick what has gone stale
    void openRestoreDialog();  // UI thread: pick a saved 9-byte file, then confirm
    void startDisconnect();
    void startDetect();
    void applyDetect();   // UI thread: copy the worker's detection into the settings
    // Worker: record this cluster's original bytes the first time, and offer them.
    void rememberOriginal(Ic204Backup& io, const std::string& sw);
    // The selected target: a preset, or the saved original (UI thread).
    std::string                targetLabel() const;
    std::array<uint8_t, 9>     targetBytes() const;
    bool requireChecklist() const;
    // Forget everything learned about the cluster: a new connection may be a
    // different one. UI thread, worker idle.
    void resetConnectionState();
    // Current write preconditions, for the panel and the worker's start check.
    writegate::State writeState(bool restore) const;
    std::string readSwId();    // worker: the 10-digit SW, or "" if none answers
    bool unlockBoth(); // helper run inside worker
    void refreshAutoKeyCoverage(); // recompute autoKeyCovered_ from identifiedSw_
    void startPreflight(); // one click: 0x1D0 backup + probe + rehearse, in order
    void loadConfig();  // read config.txt: restore last CBF and chosen AMG preset
    void saveConfig();  // persist the CBF path and chosen AMG preset to config.txt
    // Worker: extended session + signature check. Reads need no SecurityAccess;
    // only if the cluster refuses with 7F 23 33 does this fall back to unlocking.
    bool openForReads(Ic204Backup& io);

    void runOnWorker(std::function<void()> fn, const char* name);
    bool busy() const { return busy_.load(); }

    // seed/key handoff (provider callback -> UI modal -> back)
    std::optional<std::array<uint8_t, 8>> onKeyRequest(const SeedKeyRequest& req);

    // ---- device / protocol ----
    enum class Transport { OpenPort2, Elm327 };
    Transport                      transport_ = Transport::OpenPort2;
    Elm327                         elm_;
    OpenPort                       op_;
    UdsClient                      uds_;
    std::atomic<ITransport*>       active_{nullptr};   // read by the voltage poller
    std::unique_ptr<CallbackSeedKeyProvider> provider_;

    // ---- adapter auto-detect (worker fills pendingDetect_, UI applies it) ----
    std::mutex                     detectMtx_;
    adapter_detect::Result         pendingDetect_;
    std::atomic<bool>              detectReady_{false};
    adapter_detect::Result         detected_;     // UI thread only
    bool                           detectRan_ = false;

    // ---- settings ----
    std::vector<std::string>       devices_;
    int                            deviceIdx_   = -1;
    // ELM327
    int                            baud_        = 115200;
    char                           elmTx_[8]    = "60A";
    char                           elmRx_[8]    = "481";
    // OpenPort 2.0 (direct CAN ids, hex)
    char                           opTx_[8]     = "60A";
    char                           opRx_[8]     = "481";
    int                            canBaud_     = 500000;

    // ---- state ----
    std::atomic<bool>              connected_{false};
    bool                           vehicleConfirmed_ = false; // operator safety checklist
    long long                      vehicleConfirmedAt_ = 0;
    std::atomic<bool>              linkLost_{false};   // adapter gone while "connected"
    std::string                    identifiedSw_;
    // Can the embedded IC204 table auto-key this SW? True only when it has salts
    // for every level the write actually unlocks (9 and 13), not just any level.
    // Cached when identifiedSw_ changes so the UI needn't rescan the table.
    bool                           autoKeyCovered_ = false;
    CbfFile                        cbf_;
    char                           cbfPath_[512] = {0};
    std::string                    configPath_;  // dataDir()/config.txt: remembers cbfPath_
    std::string                    lastBackupPath_;
    std::string                    lastCodingBackupPath_; // standalone 9-byte 0x1D0 backup
    std::vector<uint8_t>           lastDump_;
    bool                           backupCoversCoding_ = false; // this connection
    bool                           fullBackup_ = false;         // this connection
    CodingAnalyzer::Result         coding_;
    // Read-only study of the 0x0260 "diesel preheat" region (the "heatlamp"):
    // sampled bytes and whether a read has happened. No write path touches this.
    bool                           preheatRead_ = false;
    std::array<uint8_t, 16>        preheat_{};
    // ---- lamp fix (0x0260 window, 0x0269 selector) ----
    int                            lampSelIdx_   = 0;      // index into kLampChoices
    bool                           lampProbed_   = false;  // 10-byte window read this connection
    std::array<uint8_t, 10>        lampBefore_{};          // the probed current window
    bool                           lampRehearsed_ = false; // dry run passed for this exact change
    std::array<uint8_t, 10>        lampRehearsedCurrent_{};
    uint8_t                        lampRehearsedSel_ = 0;
    Ic204Lamp::Result              lastLampWrite_;
    bool                           haveLampResult_ = false;
    bool                           wantLampConfirm_ = false; // open the lamp confirm next frame
    uint8_t                        lampWriteSel_ = 0;        // staged selector for the confirmed write
    std::array<uint8_t, 10>        lampWriteExpected_{};     // bytes the confirm was shown over
    int                            targetIdx_   = 0; // index into variant table
    bool                           targetOriginal_ = false; // ORIGINAL chosen instead
    int                            selectTab_   = -1; // one-shot: force Basic(0)/Advanced(1)
    bool                           autoIdentify_ = true; // identify once a link comes up
    std::atomic<bool>              justConnected_{false}; // connect worker -> UI, one-shot
    std::optional<std::array<uint8_t, 9>> original_;     // UI thread
    std::mutex                     originalMtx_;
    std::optional<std::array<uint8_t, 9>> pendingOriginal_; // worker -> UI, in draw()
    std::atomic<bool>              originalReady_{false};
    char                           backupDir_[512];
    // Fixed, unlike backupDir_: a new backup folder mustn't mean a new "original".
    std::string                    originalDir_;

    // ---- write (AMG coding) ----
    bool                           writeArmed_ = false;      // operator toggled writing on
    float                          writeMinVolts_ = writegate::kDefaultMinVolts; // UI thread
    long long                      writeArmedAt_ = 0;
    std::atomic<bool>              writing_{false};          // a write is in progress
    // The exact change a passed rehearsal covers. Anything else needs its own.
    bool                           rehearsed_ = false;
    std::array<uint8_t, 9>         rehearsedTarget_{};
    std::array<uint8_t, 9>         rehearsedCurrent_{};
    bool                           useAutoKey_ = true;       // embedded UnlockECU algo vs manual paste
    char                           writeConfirm_[16] = {0};  // must type WRITE
    bool                           wantWriteConfirm_ = false; // open confirm next frame
    // The bytes the next confirmed write will put at 0x1D0, and a label for it.
    // Set when opening the confirm dialog: either the selected preset, or the
    // bytes loaded from a saved file for a restore.
    std::array<uint8_t, 9>         writeTarget_{};
    std::string                    writeTargetLabel_;
    bool                           writeIsRestore_ = false;
    bool                           writeFileUntagged_ = false; // restore file names no SW
    bool                           writeIsOriginal_ = false;   // the saved original bytes
    Ic204Coding::Result            lastWrite_;
    bool                           haveWriteResult_ = false;
    std::unique_ptr<ISeedKeyProvider> unlockProvider_;       // built per write

    // ---- battery voltage (adapter-measured, OBD pin 16) ----
    void                           pollVoltage();      // runs on voltThread_
    std::thread                    voltThread_;
    std::atomic<bool>              voltStop_{false};
    std::atomic<float>             batteryV_{-1.0f};   // < 0: unknown

    // ---- worker ----
    std::thread                    worker_;
    std::atomic<bool>              busy_{false};
    std::atomic<bool>              cancel_{false};
    std::atomic<int>               progDone_{0};
    std::atomic<int>               progTotal_{0};
    std::string                    currentAction_;
    std::mutex                     actionMtx_;

    // ---- key exchange ----
    struct KeyExchange {
        std::mutex                 m;
        std::condition_variable    cv;
        bool                       pending   = false; // worker waiting for key
        bool                       answered  = false;
        bool                       cancelled = false;
        SeedKeyRequest             req{};
        std::array<uint8_t, 8>     key{};
    } kx_;
    char                           keyInput_[64] = {0};
    std::string                    keyError_;
};
