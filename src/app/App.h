#pragma once
#include "transport/Elm327.h"
#include "transport/OpenPort.h"
#include "transport/AdapterDetect.h"
#include "uds/UdsClient.h"
#include "uds/SeedKeyProvider.h"
#include "cbf/CbfFile.h"
#include "flow/Ic204Backup.h"
#include "flow/CodingAnalyzer.h"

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
// Everything this app does on the vehicle is READ-ONLY: identify, read/back-up
// EEPROM, and probe the coding window. No write service is wired.
class App {
public:
    App();
    ~App();

    void draw(); // called once per frame

private:
    // ---- panels ----
    void drawHeaderBar();
    void drawConnectionPanel();
    void drawCbfPanel();
    void drawActionsPanel();
    void drawCodingPanel();
    void drawLogPanel();
    void drawKeyModal();

    // ---- worker actions (run off-thread) ----
    void startConnect();
    void startIdentify();
    void startBackup();
    void startProbe();
    void startDisconnect();
    void startDetect();
    void applyDetect();   // UI thread: copy the worker's detection into the settings
    bool requireChecklist() const;
    bool unlockBoth(); // helper run inside worker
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
    std::string                    identifiedSw_;
    CbfFile                        cbf_;
    char                           cbfPath_[512] = {0};
    std::string                    lastBackupPath_;
    std::vector<uint8_t>           lastDump_;
    CodingAnalyzer::Result         coding_;
    int                            targetIdx_   = 0; // index into variant table
    char                           backupDir_[512];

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
