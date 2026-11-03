#include "app/App.h"
#include "ui/Theme.h"
#include "ui/FileDialog.h"
#include "flow/ClusterVariants.h"
#include "flow/Ic204Coding.h"
#include "flow/OriginalBytes.h"
#include "uds/UnlockEcuProvider.h"
#include "util/Log.h"
#include "util/Hex.h"
#include "util/ExePath.h"

#include "imgui.h"
#include <functional>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

static long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

namespace {
// Back to the default session on every way out, so no action leaves the cluster
// unlocked or in a diagnostic session.
struct Relock {
    UdsClient& uds;
    ~Relock() { uds.enterDefaultSession(); }
};
} // namespace

App::App() {
    std::string dataDir = exepath::dataDir();
    std::snprintf(backupDir_, sizeof(backupDir_), "%s/backups", dataDir.c_str());
    originalDir_ = dataDir + "/backups";
    configPath_  = dataDir + "/config.txt";   // next to the app's data, remembers the CBF
    std::error_code dirEc;
    fs::create_directories(dataDir, dirEc);   // the lockout file below lives here
    provider_ = std::make_unique<CallbackSeedKeyProvider>(
        [this](const SeedKeyRequest& r) { return onKeyRequest(r); });
    uds_.setSeedKeyProvider(provider_.get());
    uds_.setLockoutFile(dataDir + "/.ic204_key_lockout");
    devices_ = SerialPort::list();
    // Default the Basic "AMG" target to COLOR_5POT_AIR4 (20 60) — the value
    // confirmed on-car to give the airmatic display (byte0 0x20). A stored
    // amg_preset in config.txt still overrides this in loadConfig() below.
    const auto& t = variants::table();
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].label == "COLOR_5POT_AIR4") { targetIdx_ = static_cast<int>(i); break; }
    Log::instance().info("amg-menu ready. Read-only by default; the 0x1D0 coding write is off until armed.");
    loadConfig();   // restore and auto-load the last CBF used, if it still exists
    voltThread_ = std::thread([this] { pollVoltage(); });
    startDetect();
}

void App::pollVoltage() {
    // Every 3 s while connected, including during a backup: the transports lock
    // each call, so a voltage read slots in between two car requests.
    long long next = 0;
    bool wasConnected = false;
    while (!voltStop_.load()) {
        if (!connected_.load()) {
            batteryV_.store(-1.0f);
            wasConnected = false;
        } else if (!wasConnected || nowMs() >= next) {
            ITransport* t = active_.load();
            auto v = t ? t->batteryVoltage() : std::nullopt;
            if (t && !t->isConnected()) linkLost_.store(true);
            if (connected_.load()) batteryV_.store(v ? static_cast<float>(*v) : -1.0f);
            next = nowMs() + 3000;
            wasConnected = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

App::~App() {
    voltStop_.store(true);
    if (voltThread_.joinable()) voltThread_.join();
    cancel_.store(true);
    { // release a worker that might be blocked on a key
        std::lock_guard<std::mutex> lk(kx_.m);
        kx_.cancelled = true;
        kx_.cv.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    if (connected_.load() && active_.load()) uds_.enterDefaultSession(); // re-lock the cluster
    elm_.disconnect();
    op_.disconnect();
}

// ---------------------------------------------------------------- worker glue

void App::runOnWorker(std::function<void()> fn, const char* name) {
    if (busy_.load()) { Log::instance().warn("Busy - finish the current action first."); return; }
    if (worker_.joinable()) worker_.join();
    cancel_.store(false);
    busy_.store(true);
    { std::lock_guard<std::mutex> lk(actionMtx_); currentAction_ = name; }
    worker_ = std::thread([this, fn, name]() {
        Log::instance().info(std::string("> ") + name);
        try { fn(); }
        catch (const std::exception& e) { Log::instance().error(std::string("Exception: ") + e.what()); }
        catch (...) { Log::instance().error("Unknown exception in worker."); }
        busy_.store(false);
        { std::lock_guard<std::mutex> lk(actionMtx_); currentAction_.clear(); }
    });
}

std::optional<std::array<uint8_t, 8>> App::onKeyRequest(const SeedKeyRequest& req) {
    std::unique_lock<std::mutex> lk(kx_.m);
    if (cancel_.load()) return std::nullopt; // app shutting down / action cancelled
    kx_.req       = req;
    kx_.pending   = true;
    kx_.answered  = false;
    kx_.cancelled = false;
    // Polled as well as notified: cancel_ is set without taking this lock.
    while (!kx_.answered && !kx_.cancelled && !cancel_.load())
        kx_.cv.wait_for(lk, std::chrono::milliseconds(200));
    kx_.pending = false;
    if (!kx_.answered) return std::nullopt;
    return kx_.key;
}

bool App::unlockBoth() {
    const std::string& sw = identifiedSw_;
    if (!uds_.enterExtendedSession()) { Log::instance().error("No extended session - stopped."); return false; }
    Log::instance().info("SecurityAccess level 9 (27 09)...");
    if (!uds_.securityAccess(0x09, 0x0A, 9, sw)) { Log::instance().error("Level 9 not opened - stopped."); return false; }
    Log::instance().info("SecurityAccess level 0D (27 0D)...");
    if (!uds_.securityAccess(0x0D, 0x0E, 13, sw)) { Log::instance().error("Level 0D not opened - stopped."); return false; }
    return true;
}

void App::refreshAutoKeyCoverage() {
    // Auto-key needs a salt for every level unlockBoth() actually opens (9 and
    // 13). A SW present for only some levels can't be auto-keyed, so checking
    // mere presence (ic204::isSupported) would let a write start and then fail
    // mid-unlock. Computed here, not per frame, since identifiedSw_ rarely changes.
    autoKeyCovered_ = !identifiedSw_.empty() &&
                      ic204::findSalt(identifiedSw_, 9).has_value() &&
                      ic204::findSalt(identifiedSw_, 13).has_value();
}

bool App::openForReads(Ic204Backup& io) {
    float v = batteryV_.load();
    if (v >= 5.0f && v < 12.2f) {
        char b[96];
        std::snprintf(b, sizeof(b), "Battery at %.1f V - connect a charger; the cluster may reset mid-read.", v);
        Log::instance().warn(b);
    }
    uds_.enterExtendedSession();
    if (io.verifySignature()) return true;
    if (io.lastNrc() != 0x33) {
        Log::instance().error("Signature check at 0x01C0 failed - stopped.");
        return false;
    }
    Log::instance().warn("Cluster refused the read without SecurityAccess (7F 23 33) - "
                         "falling back to unlock.");
    return unlockBoth() && io.verifySignature();
}

// ---------------------------------------------------------------- actions

bool App::requireChecklist() const {
    if (vehicleConfirmed_) return true;
    Log::instance().error("Confirm the vehicle checklist (Actions panel) first.");
    return false;
}

void App::rememberOriginal(Ic204Backup& io, const std::string& sw) {
    if (sw.empty()) return;
    const std::string& dir = originalDir_;
    std::error_code ec;
    fs::create_directories(dir, ec);
    Ic204Coding coder(uds_, io);
    auto current = coder.readStable(4, 50);
    if (!current) return;
    bool isNew = !original::readFile(original::pathFor(dir, sw));
    auto saved = original::ensure(dir, sw, *current);
    if (!saved) { Log::instance().warn("Could not save this cluster's original 0x1D0 bytes."); return; }
    if (isNew) Log::instance().good("Original 0x1D0 bytes saved: " + original::pathFor(dir, sw));
    std::lock_guard<std::mutex> lk(originalMtx_);
    pendingOriginal_ = saved;
    originalReady_.store(true);
}

std::string App::targetLabel() const {
    return targetOriginal_ && original_ ? "ORIGINAL" : variants::table()[targetIdx_].label;
}

std::array<uint8_t, 9> App::targetBytes() const {
    return targetOriginal_ && original_ ? *original_ : variants::table()[targetIdx_].bytes;
}

void App::resetConnectionState() {
    vehicleConfirmed_   = false;
    writeArmed_         = false;
    rehearsed_          = false;
    targetOriginal_     = false;
    original_.reset();
    linkLost_.store(false);
    identifiedSw_.clear();
    refreshAutoKeyCoverage();
    lastBackupPath_.clear();
    lastCodingBackupPath_.clear();
    lastDump_.clear();
    backupCoversCoding_ = false;
    fullBackup_         = false;
    coding_             = {};
    preheatRead_        = false;
    lampProbed_         = false;
    lampRehearsed_      = false;
    haveLampResult_     = false;
    haveWriteResult_    = false;
}

writegate::State App::writeState(bool restore) const {
    ITransport* t = active_.load();
    writegate::State s;
    s.connected          = connected_.load() && !linkLost_.load() && t && t->isConnected();
    s.checklist          = vehicleConfirmed_;
    s.swIdentified       = !identifiedSw_.empty();
    s.backupCoversCoding = backupCoversCoding_;
    s.fullBackup         = fullBackup_;
    s.rehearsed          = rehearsed_ && rehearsedCurrent_ == coding_.current &&
                           rehearsedTarget_ == targetBytes();
    s.probed             = coding_.read;
    s.currentRecognized  = coding_.read && variants::isRecognized(coding_.current);
    s.addressesCluster   = t && t->targetsCluster();
    s.adapterCanWrite    = t && t->supportsWrite();
    s.volts              = batteryV_.load();
    s.minVolts           = writeMinVolts_;
    s.armed              = writeArmed_;
    s.restore            = restore;
    return s;
}

void App::expireConfirmations() {
    if (busy()) return;
    long long now = nowMs();
    if (writeArmed_ && writegate::expired(now, writeArmedAt_, writegate::kArmTtlMs)) {
        writeArmed_ = false;
        Log::instance().warn("Writing was armed for 2 minutes without a write - disarmed.");
    }
    if (vehicleConfirmed_ && writegate::expired(now, vehicleConfirmedAt_, writegate::kChecklistTtlMs)) {
        vehicleConfirmed_ = false;
        Log::instance().warn("Vehicle checklist is 15 minutes old - check the car and tick it again.");
    }
}

bool App::mayClose() {
    if (!writing_.load()) return true;
    Log::instance().warn("A write is in progress - the app will stay open until it finishes.");
    return false;
}

void App::startConnect() {
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    resetConnectionState();
    if (deviceIdx_ < 0 || deviceIdx_ >= (int)devices_.size()) {
        Log::instance().error("Select a serial device first."); return;
    }
    std::string dev = devices_[deviceIdx_];
    bool op = transport_ == Transport::OpenPort2;
    auto tx = hexu::parseCanId(op ? opTx_ : elmTx_);
    auto rx = hexu::parseCanId(op ? opRx_ : elmRx_);
    if (!tx || !rx || *tx == *rx) {
        Log::instance().error("CAN ids must be distinct 3-digit hex values between 001 and 7FF.");
        return;
    }
    if (op) {
        OpenPort::Config cfg;
        cfg.txId    = *tx;
        cfg.rxId    = *rx;
        cfg.canBaud = canBaud_;
        runOnWorker([this, dev, cfg]() {
            if (op_.open(dev, cfg)) { active_ = &op_; uds_.setTransport(&op_); connected_.store(true); justConnected_.store(true); }
            else connected_.store(false);
        }, "Connect (OpenPort 2.0)");
    } else {
        Elm327::Config cfg;
        char b[8];
        std::snprintf(b, sizeof(b), "%03X", *tx); cfg.txHeader = b;
        std::snprintf(b, sizeof(b), "%03X", *rx); cfg.rxFilter = b;
        int baud = baud_;
        runOnWorker([this, dev, cfg, baud]() {
            if (elm_.connect(dev, baud, cfg)) { active_ = &elm_; uds_.setTransport(&elm_); connected_.store(true); justConnected_.store(true); }
            else connected_.store(false);
        }, "Connect (ELM327)");
    }
}

void App::startDisconnect() {
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    resetConnectionState();
    runOnWorker([this]() {
        connected_.store(false);                 // stop the voltage poller first
        if (ITransport* t = active_.load()) { uds_.enterDefaultSession(); t->disconnect(); }
        active_ = nullptr; uds_.setTransport(nullptr);
    }, "Disconnect");
}

void App::startDetect() {
    runOnWorker([this]() {
        auto r = adapter_detect::detect(cancel_);
        std::lock_guard<std::mutex> lk(detectMtx_);
        pendingDetect_ = r;
        detectReady_.store(true);
    }, "Auto-detect adapter");
}

void App::applyDetect() {
    { std::lock_guard<std::mutex> lk(detectMtx_); detected_ = pendingDetect_; }
    detectRan_ = true;
    devices_ = SerialPort::list();
    if (detected_.kind == adapter_detect::Result::Kind::None) return;
    auto it = std::find(devices_.begin(), devices_.end(), detected_.device);
    if (it == devices_.end()) { devices_.push_back(detected_.device); it = devices_.end() - 1; }
    deviceIdx_ = static_cast<int>(it - devices_.begin());
    if (detected_.kind == adapter_detect::Result::Kind::OpenPort) {
        transport_ = Transport::OpenPort2;
    } else {
        transport_ = Transport::Elm327;
        baud_      = detected_.baud;
    }
}

std::string App::readSwId() {
    // SW0 identification: try the primary DID then a short fallback set.
    const uint16_t dids[] = {0xF121, 0xF153, 0xF150, 0xF17C, 0xF111};
    for (uint16_t did : dids) {
        auto r = uds_.readDataByIdentifier(did);
        if (!r.ok || r.data.size() < 2) continue;
        // data = [DID_hi, DID_lo, payload...]
        std::string digits;
        for (size_t i = 2; i < r.data.size(); ++i) {
            uint8_t c = r.data[i];
            if (c >= '0' && c <= '9') digits.push_back((char)c);
        }
        if (digits.size() >= 10) {
            digits.resize(10);
            char b[48]; std::snprintf(b, sizeof(b), "SW0 = %s (via 22 %04X)", digits.c_str(), did);
            Log::instance().good(b);
            return digits;
        }
    }
    return {};
}

void App::startIdentify() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    runOnWorker([this]() {
        Relock relock{uds_};
        uds_.enterExtendedSession();
        identifiedSw_ = readSwId();
        refreshAutoKeyCoverage();
        if (identifiedSw_.empty()) {
            Log::instance().warn("Could not identify a 10-digit SW0 from the usual DIDs.");
            return;
        }
        Ic204Backup io(uds_);
        rememberOriginal(io, identifiedSw_);
        if (cbf_.loaded())
            Log::instance().info(cbf_.hasIdentifier(identifiedSw_)
                ? "  Matches an identifier in the loaded CBF."
                : "  Not found among loaded CBF identifiers (informational).");
    }, "Identify SW");
}

void App::startBackup() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    std::string swTag = identifiedSw_;
    std::string dir   = backupDir_;
    runOnWorker([this, swTag, dir]() {
        Relock relock{uds_};
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        progDone_.store(0); progTotal_.store(Ic204Backup::kEepromSize);
        auto dump = io.fullRead(
            [this](int d, int t){ progDone_.store(d); progTotal_.store(t); },
            cancel_);
        if (dump.empty()) { Log::instance().warn("Backup produced no data."); return; }
        try { fs::create_directories(dir); } catch (...) {}
        std::string path = Ic204Backup::saveDump(dump, dir, swTag);
        // A partial backup can skip 0x1D0, and a failed save holds nothing.
        if (!path.empty() && dump.covers(Ic204Backup::kCodingOff, 9)) {
            backupCoversCoding_ = true;
            fullBackup_         = true;
        }
        lastDump_       = std::move(dump.data);
        lastBackupPath_ = path;
    }, "Full EEPROM backup");
}

void App::startBackupCoding() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    std::string swTag = identifiedSw_;
    std::string dir   = backupDir_;
    runOnWorker([this, swTag, dir]() {
        Relock relock{uds_};
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        Ic204Coding coder(uds_, io);
        auto bytes = coder.readStable(4, 50);     // an undo file must not hold a late reply
        if (!bytes) {
            Log::instance().error("Could not read the 9 bytes at 0x1D0 reliably.");
            return;
        }
        try { fs::create_directories(dir); } catch (...) {}
        std::string path = Ic204Coding::saveOldBytes(*bytes, dir, swTag, "saved");
        if (path.empty()) { Log::instance().error("Failed to save the 9-byte backup."); return; }
        lastCodingBackupPath_ = path;
        backupCoversCoding_   = true;
        Log::instance().info("Saved 0x1D0 (9 bytes): " + path);
        rememberOriginal(io, swTag);
    }, "Backup coding (0x1D0, 9 bytes)");
}

void App::startReadPreheat() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    runOnWorker([this]() {
        Relock relock{uds_};
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        auto bytes = io.readBytes(Ic204Backup::kPreheatOff, Ic204Backup::kPreheatLen);
        if ((int)bytes.size() < Ic204Backup::kPreheatLen) {
            Log::instance().error("Could not read 0x0260 (diesel preheat).");
            return;
        }
        for (int i = 0; i < Ic204Backup::kPreheatLen; ++i) preheat_[i] = bytes[i];
        preheatRead_ = true;
        Log::instance().good("0x0260 (diesel preheat window, 16 bytes): " + hexu::toHex(bytes));
        char b[80];
        std::snprintf(b, sizeof(b), "  byte 0x0269 (lamp selector) = 0x%02X", bytes[9]);
        Log::instance().info(b);
    }, "Read 0x0260 (diesel preheat)");
}

// The selectable lamp-fix values (byte 0x0269). 0x12 is the 3-pot ESP/brightness
// fix with the best evidence for restoring the traction/ESP telltale; 0x60/0x82
// are the app's preheat/CNG options; 0x20 writes the stock value back.
namespace {
struct LampChoice { uint8_t value; const char* label; };
const LampChoice kLampChoices[] = {
    {0x12, "0x12  -  3-pot ESP / brightness fix"},
    {0x60, "0x60  -  preheat-lamp fix"},
    {0x82, "0x82  -  CNG-lamp fix"},
    {0x20, "0x20  -  stock (no fix)"},
};
} // namespace

uint8_t App::lampChoiceValue() const {
    int n = (int)(sizeof(kLampChoices) / sizeof(kLampChoices[0]));
    return (lampSelIdx_ >= 0 && lampSelIdx_ < n) ? kLampChoices[lampSelIdx_].value : 0x20;
}

const char* App::lampBlocker() const {
    ITransport* t = active_.load();
    if (!(connected_.load() && !linkLost_.load() && t && t->isConnected())) return "Not connected.";
    if (!vehicleConfirmed_)         return "Confirm the vehicle checklist first.";
    if (!(t && t->targetsCluster())) return "Writing needs the cluster's CAN ids (60A/481).";
    if (!(t && t->supportsWrite()))  return "Writing needs an OpenPort 2.0: an ELM327 can't be "
                                            "trusted to send it intact.";
    if (identifiedSw_.empty())      return "Identify the SW on this connection first.";
    if (!lampProbed_)               return "Probe the lamp window (0x0260) first.";
    if (!writegate::voltsOk(batteryV_.load(), writeMinVolts_))
                                    return "Battery is outside the limits (connect a charger; "
                                           "ignition on).";
    if (!(lampRehearsed_ && lampRehearsedCurrent_ == lampBefore_ &&
          lampRehearsedSel_ == lampChoiceValue()))
                                    return "Rehearse this exact lamp fix first.";
    return nullptr;
}

void App::startProbeLamp() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    uint8_t want = lampChoiceValue();
    runOnWorker([this, want]() {
        Relock relock{uds_};
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        Ic204Lamp lamp(uds_, io);
        auto cur = lamp.readStable(4, 50);
        if (!cur) { Log::instance().error("Could not read the 0x0260 lamp window reliably."); return; }
        lampBefore_  = *cur;
        lampProbed_  = true;
        lampRehearsed_ = false;   // a fresh read invalidates any earlier rehearsal
        Log::instance().good("Lamp 0x0260: " +
                             hexu::toHex(std::vector<uint8_t>(cur->begin(), cur->end())));
        char b[96];
        std::snprintf(b, sizeof(b), "  0x0269 now 0x%02X -> would write 0x%02X (%s change)",
                      (*cur)[9], want, (*cur)[9] == want ? "no" : "1-byte");
        Log::instance().info(b);
    }, "Probe lamp (0x0260)");
}

void App::startRehearseLamp() {
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    if (!lampProbed_) { Log::instance().error("Probe the lamp window first."); return; }
    // Everything a write needs except the rehearsal itself.
    const char* why = lampBlocker();
    if (why && std::string(why) != "Rehearse this exact lamp fix first.") {
        Log::instance().error(why); return;
    }
    if (useAutoKey_ && !autoKeyCovered_) {
        Log::instance().error("No embedded key for SW " +
                              (identifiedSw_.empty() ? std::string("(none)") : identifiedSw_) +
                              "; switch to manual key entry.");
        return;
    }
    Ic204Lamp::Request req;
    req.selector        = lampChoiceValue();
    req.expectedCurrent = lampBefore_;
    req.dir             = backupDir_;
    req.swTag           = identifiedSw_;
    req.dryRun          = true;
    uint8_t sel         = req.selector;
    auto    expected    = lampBefore_;
    float   minVolts    = writeMinVolts_;
    lampRehearsed_      = false;
    runOnWorker([this, req, sel, expected, minVolts]() mutable {
        ITransport* t = active_.load();
        if (!t) { Log::instance().error("Rehearsal stopped: no active transport."); return; }
        Relock relock{uds_};
        uds_.enterExtendedSession();
        if (std::string sw = readSwId(); sw != req.swTag) {
            Log::instance().error("Rehearsal stopped: the cluster now reports SW '" + sw +
                                  "', not " + req.swTag + ".");
            return;
        }
        req.interlock = [t, minVolts]() -> std::string {
            auto v = t->batteryVoltage();
            if (v && writegate::voltsOk(static_cast<float>(*v), minVolts)) return {};
            return "battery outside the limits in the write panel, or no reading.";
        };
        Ic204Backup io(uds_);
        Ic204Lamp lamp(uds_, io);
        try { fs::create_directories(req.dir); } catch (...) {}
        lastLampWrite_ = lamp.writeLamp(req);     // dry run: nothing goes out at the wire
        haveLampResult_ = true;
        if (lastLampWrite_.status == Ic204Lamp::Result::Status::Rehearsed) {
            lampRehearsedCurrent_ = expected;
            lampRehearsedSel_     = sel;
            lampRehearsed_        = true;
        }
    }, "Rehearse lamp fix (sends no write)");
}

void App::requestLampConfirm() {
    lampWriteSel_      = lampChoiceValue();
    lampWriteExpected_ = lampBefore_;
    wantLampConfirm_   = true;   // draw() opens the modal at the shared scope
}

void App::startWriteLamp() {
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    if (const char* why = lampBlocker()) { Log::instance().error(why); return; }
    if (useAutoKey_ && !autoKeyCovered_) {
        Log::instance().error("No embedded key for SW " +
                              (identifiedSw_.empty() ? std::string("(none)") : identifiedSw_) +
                              "; switch to manual key entry.");
        return;
    }
    Ic204Lamp::Request req;
    req.selector        = lampWriteSel_;
    req.expectedCurrent = lampWriteExpected_;
    req.dir             = backupDir_;
    req.swTag           = identifiedSw_;
    Log::instance().info("Lamp write 0x0269 <- " +
                         hexu::toHex(std::vector<uint8_t>(1, lampWriteSel_)));
    lampRehearsed_ = false;      // one rehearsal, one write
    writing_.store(true);
    bool autoKey   = useAutoKey_;
    float minVolts = writeMinVolts_;
    runOnWorker([this, req, autoKey, minVolts]() mutable {
        struct Done { std::atomic<bool>& f; ~Done() { f.store(false); } } done{writing_};
        ITransport* t = active_.load();
        if (!t) { Log::instance().error("Lamp write aborted: no active transport."); return; }

        auto voltsFault = [t, minVolts]() -> std::string {
            auto v = t->batteryVoltage();
            for (int i = 0; !v && i < 2; ++i) v = t->batteryVoltage();
            if (v && writegate::voltsOk(static_cast<float>(*v), minVolts)) return {};
            char b[80];
            if (v) std::snprintf(b, sizeof(b), "battery at %.2f V (needs %.1f-%.1f V).", *v,
                                 minVolts, writegate::kMaxVolts);
            else   std::snprintf(b, sizeof(b), "the adapter gave no battery reading.");
            return b;
        };
        if (std::string fault = voltsFault(); !fault.empty()) {
            Log::instance().error("Lamp write aborted: " + fault);
            return;
        }

        if (autoKey) {
            unlockProvider_ = std::make_unique<UnlockEcuProvider>();
            uds_.setSeedKeyProvider(unlockProvider_.get());
        } else {
            uds_.setSeedKeyProvider(provider_.get());
        }
        struct Restore { UdsClient& u; CallbackSeedKeyProvider* p; ~Restore(){ u.setSeedKeyProvider(p); } }
            restore{uds_, provider_.get()};

        Ic204Backup io(uds_);
        Relock relock{uds_};
        uds_.enterExtendedSession();
        if (std::string sw = readSwId(); sw != req.swTag) {
            Log::instance().error("Lamp write aborted: the cluster now reports SW '" + sw +
                                  "', not " + req.swTag + ".");
            return;
        }
        if (!unlockBoth()) { Log::instance().error("Lamp write aborted: cluster not unlocked."); return; }

        req.interlock = [this, voltsFault]() -> std::string {
            if (cancel_.load()) return "cancelled.";
            return voltsFault();
        };
        t->setWritesEnabled(true);
        struct Disarm { ITransport* t; ~Disarm(){ if (t) t->setWritesEnabled(false); } } disarm{t};

        Ic204Lamp lamp(uds_, io);
        try { fs::create_directories(req.dir); } catch (...) {}
        lastLampWrite_ = lamp.writeLamp(req);
        haveLampResult_ = true;

        // Refresh the on-screen lamp view.
        auto cur = lamp.readStable(4, req.settleMs);
        if (cur) { lampBefore_ = *cur; lampProbed_ = true; }
    }, "Write lamp fix (0x0269)");
}

void App::startProbe() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    std::string target = targetLabel();
    auto targetValue   = targetBytes();
    std::string swTag  = identifiedSw_;
    runOnWorker([this, target, targetValue, swTag]() {
        Relock relock{uds_};
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        CodingAnalyzer an(io);
        coding_ = an.probe(target, targetValue);
        rememberOriginal(io, swTag);
    }, "Probe coding (0x1D0)");
}

// One button that does the whole pre-write check in order: back up the 0x1D0
// address, probe it against the chosen target, then rehearse the write (dry run).
// Each step's own safeguards still apply, and it stops at the first failure.
void App::startPreflight() {
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    // Everything a write needs must already hold, except the steps this action
    // performs itself (backup / probe / current-recognized / rehearse), which are
    // forced true here so the gate only checks the genuine prerequisites.
    writegate::State s = writeState(false);
    s.backupCoversCoding = s.probed = s.currentRecognized = s.rehearsed = s.armed = true;
    if (const char* why = writegate::blocker(s)) { Log::instance().error(why); return; }
    if (useAutoKey_ && !autoKeyCovered_) {
        Log::instance().error("The embedded UnlockECU table has no key for SW " +
                              (identifiedSw_.empty() ? std::string("(none identified)") : identifiedSw_) +
                              "; switch to manual key entry.");
        return;
    }

    std::string swTag    = identifiedSw_;
    std::string dir      = backupDir_;
    std::string origDir  = originalDir_;
    auto        target   = targetBytes();
    std::string tlabel   = targetLabel();
    float       minVolts = writeMinVolts_;
    rehearsed_           = false;
    runOnWorker([this, swTag, dir, origDir, target, tlabel, minVolts]() {
        ITransport* t = active_.load();
        if (!t) { Log::instance().error("Pre-flight stopped: no active transport."); return; }
        Relock relock{uds_};
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        Ic204Coding coder(uds_, io);

        // 1) Back up the 0x1D0 address (9 bytes) and record the original.
        auto bytes = coder.readStable(4, 50);
        if (!bytes) { Log::instance().error("Pre-flight stopped: couldn't read 0x1D0 reliably."); return; }
        try { fs::create_directories(dir); } catch (...) {}
        std::string path = Ic204Coding::saveOldBytes(*bytes, dir, swTag, "saved");
        if (path.empty()) { Log::instance().error("Pre-flight stopped: couldn't save the 9-byte backup."); return; }
        lastCodingBackupPath_ = path;
        backupCoversCoding_   = true;
        Log::instance().info("  saved 0x1D0 (9 bytes): " + path);
        rememberOriginal(io, swTag);

        // 2) Probe: compare the live bytes against the chosen target.
        CodingAnalyzer an(io);
        coding_ = an.probe(tlabel, target);

        // 3) Rehearse the write (dry run - nothing goes out at the wire).
        uds_.enterExtendedSession();
        if (std::string sw = readSwId(); sw != swTag) {
            Log::instance().error("Pre-flight stopped: the cluster now reports SW '" + sw +
                                  "', not " + swTag + ".");
            return;
        }
        Ic204Coding::Request req;
        req.target          = target;
        req.expectedCurrent = coding_.current;
        req.dir             = dir;
        req.swTag           = swTag;
        req.originalDir     = origDir;
        req.dryRun          = true;
        req.interlock = [t, minVolts]() -> std::string {
            auto v = t->batteryVoltage();
            if (v && writegate::voltsOk(static_cast<float>(*v), minVolts)) return {};
            return "battery outside the limits in the write panel, or no reading.";
        };
        lastWrite_ = coder.writeCoding(req);      // writes stay off at the wire throughout
        haveWriteResult_ = true;
        if (lastWrite_.status == Ic204Coding::Result::Status::Rehearsed) {
            rehearsedTarget_  = target;
            rehearsedCurrent_ = coding_.current;
            rehearsed_        = true;
            Log::instance().good("Pre-flight passed: 0x1D0 backed up, probed, and rehearsal OK - "
                                 "you can arm and write.");
        } else {
            Log::instance().warn("Pre-flight stopped at the rehearsal - see the result above; "
                                 "nothing was written.");
        }
    }, "Pre-flight (backup + probe + rehearse)");
}

void App::startRehearsal() {
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    writegate::State s = writeState(false);
    s.rehearsed = s.armed = true;             // the two things a rehearsal leads to
    if (const char* why = writegate::blocker(s)) { Log::instance().error(why); return; }
    if (useAutoKey_ && !autoKeyCovered_) {
        Log::instance().error("The embedded UnlockECU table has no key for SW " +
                              (identifiedSw_.empty() ? std::string("(none identified)") : identifiedSw_) +
                              "; switch to manual key entry.");
        return;
    }

    Ic204Coding::Request req;
    req.target          = targetBytes();
    req.expectedCurrent = coding_.current;
    req.dir             = backupDir_;
    req.swTag           = identifiedSw_;
    req.originalDir     = originalDir_;
    req.dryRun          = true;
    rehearsed_          = false;
    float minVolts      = writeMinVolts_;
    runOnWorker([this, req, minVolts]() mutable {
        ITransport* t = active_.load();
        if (!t) { Log::instance().error("Rehearsal stopped: no active transport."); return; }
        Relock relock{uds_};
        uds_.enterExtendedSession();
        if (std::string sw = readSwId(); sw != req.swTag) {
            Log::instance().error("Rehearsal stopped: the cluster now reports SW '" + sw +
                                  "', not " + req.swTag + ".");
            return;
        }
        req.interlock = [t, minVolts]() -> std::string {
            auto v = t->batteryVoltage();
            if (v && writegate::voltsOk(static_cast<float>(*v), minVolts)) return {};
            return "battery outside the limits in the write panel, or no reading.";
        };
        Ic204Backup io(uds_);
        Ic204Coding coder(uds_, io);
        try { fs::create_directories(req.dir); } catch (...) {}
        rememberOriginal(io, req.swTag);
        lastWrite_ = coder.writeCoding(req);      // writes stay off at the wire throughout
        haveWriteResult_ = true;
        if (lastWrite_.status == Ic204Coding::Result::Status::Rehearsed) {
            rehearsedTarget_  = req.target;
            rehearsedCurrent_ = req.expectedCurrent;
            rehearsed_        = true;
        }
    }, "Rehearse write (sends no write)");
}

void App::startWriteCoding() {
    // Preconditions are also enforced in the UI; re-checked here so the worker
    // never writes on a stale click.
    if (busy()) { Log::instance().warn("Busy - finish the current action first."); return; }
    if (const char* why = writegate::blocker(writeState(writeIsRestore_))) {
        Log::instance().error(why);
        return;
    }
    if (useAutoKey_ && !autoKeyCovered_) {
        Log::instance().error("The embedded UnlockECU table has no key for SW " +
                              (identifiedSw_.empty() ? std::string("(none identified)") : identifiedSw_) +
                              "; switch to manual key entry.");
        return;
    }

    Ic204Coding::Request req;
    req.target                   = writeTarget_;
    req.expectedCurrent          = coding_.current;
    req.originalDir              = originalDir_;
    req.allowUnrecognizedCurrent = writeIsRestore_;
    req.restoreExact             = writeIsRestore_ && !variants::isRecognized(writeTarget_);
    req.dir                      = backupDir_;
    req.swTag                    = identifiedSw_;
    std::string label = writeTargetLabel_;
    std::string probeTarget = targetLabel();
    auto probeValue = targetBytes();
    Log::instance().info("Write target 0x1D0 = " +
                         hexu::toHex(std::vector<uint8_t>(req.target.begin(), req.target.end())) +
                         (label.empty() ? std::string() : "  (" + label + ")"));

    writeArmed_ = false;   // one arming, one write attempt, whatever happens next
    rehearsed_  = false;   // and one rehearsal
    writing_.store(true);

    // Pick the key source for this write.
    bool autoKey = useAutoKey_;
    float minVolts = writeMinVolts_;
    runOnWorker([this, req, autoKey, probeTarget, probeValue, minVolts]() mutable {
        struct Done { std::atomic<bool>& f; ~Done() { f.store(false); } } done{writing_};
        ITransport* t = active_.load();
        if (!t) { Log::instance().error("Write aborted: no active transport."); return; }

        // A fresh reading: the header's can be 3 s old, and no reading means no car.
        auto voltsFault = [t, minVolts]() -> std::string {
            auto v = t->batteryVoltage();
            // A missed reply isn't a low battery: ask again before giving up.
            for (int i = 0; !v && i < 2; ++i) v = t->batteryVoltage();
            if (v && writegate::voltsOk(static_cast<float>(*v), minVolts)) return {};
            char b[80];
            if (v) std::snprintf(b, sizeof(b), "battery at %.2f V (needs %.1f-%.1f V).", *v,
                                 minVolts, writegate::kMaxVolts);
            else   std::snprintf(b, sizeof(b), "the adapter gave no battery reading.");
            return b;
        };
        if (std::string fault = voltsFault(); !fault.empty()) {
            Log::instance().error("Write aborted: " + fault);
            return;
        }

        if (autoKey) {
            unlockProvider_ = std::make_unique<UnlockEcuProvider>();
            uds_.setSeedKeyProvider(unlockProvider_.get());
        } else {
            uds_.setSeedKeyProvider(provider_.get());   // manual paste
        }
        struct Restore { UdsClient& u; CallbackSeedKeyProvider* p; ~Restore(){ u.setSeedKeyProvider(p); } }
            restore{uds_, provider_.get()};

        Ic204Backup io(uds_);
        {
            Relock relock{uds_};

            // Same cluster as the one everything above was checked against?
            uds_.enterExtendedSession();
            if (std::string sw = readSwId(); sw != req.swTag) {
                Log::instance().error("Write aborted: the cluster now reports SW '" + sw +
                                      "', not " + req.swTag + ".");
                return;
            }
            if (!unlockBoth()) { Log::instance().error("Write aborted: cluster not unlocked."); return; }

            req.interlock = [this, voltsFault]() -> std::string {
                if (cancel_.load()) return "cancelled.";
                return voltsFault();
            };
            t->setWritesEnabled(true);
            struct Disarm { ITransport* t; ~Disarm(){ if (t) t->setWritesEnabled(false); } } disarm{t};

            Ic204Coding coder(uds_, io);
            try { fs::create_directories(req.dir); } catch (...) {}
            lastWrite_ = coder.writeCoding(req);
            haveWriteResult_ = true;
        }

        // refresh the on-screen coding view
        CodingAnalyzer an(io);
        coding_ = an.probe(probeTarget, probeValue);
    }, "Write AMG coding (0x1D0)");
}

void App::openRestoreDialog() {
    // Runs on the UI thread (blocks on the native dialog, like the CBF browse).
    auto picked = filedialog::openFile("Select a saved 0x1D0 backup (.bin)", "bin");
    if (!picked) return;  // cancelled / no dialog
    std::error_code sizeEc;
    if (auto size = fs::file_size(*picked, sizeEc); sizeEc || size != 9) {
        Log::instance().error("Restore file must be exactly 9 bytes: " + *picked);
        return;
    }
    std::ifstream in(*picked, std::ios::binary);
    if (!in) { Log::instance().error("Could not open " + *picked); return; }
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
    if (buf.size() != 9) {
        Log::instance().error("Restore file must be exactly 9 bytes (got " +
                              std::to_string(buf.size()) + "): " + *picked);
        return;
    }
    std::array<uint8_t, 9> bytes{};
    std::copy(buf.begin(), buf.end(), bytes.begin());
    std::string name = *picked;
    auto slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string problem = writegate::restoreFileProblem(bytes, name, identifiedSw_);
    if (!problem.empty()) { Log::instance().error(problem); return; }
    writeTarget_       = bytes;
    writeTargetLabel_  = "restore from " + name;
    writeIsRestore_    = true;
    writeIsOriginal_   = false;
    writeFileUntagged_ = writegate::swTagOf(name).empty();
    writeConfirm_[0]   = 0;
    ImGui::OpenPopup("Confirm coding write");
}

// ---------------------------------------------------------------- UI

static void sectionTitle(const char* s) {
    ImGui::Dummy(ImVec2(0, 2));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kAccent);
    ImGui::SetWindowFontScale(1.08f);
    ImGui::TextUnformatted(s);
    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleColor();
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 3));
}

// The Affalterbach slash cluster, drawn as vector art so it matches the real
// emblem: a solid leading block, then slashes graduating thin -> thick, all with
// the logo's forward italic shear. Returns the horizontal width it consumed.
// Display only; never touches the bytes.
static constexpr float kAmgSlant = 0.55f;     // shear, as a fraction of height
static float drawAmgSlashes(ImDrawList* dl, ImVec2 o, float h, ImU32 col) {
    float x = o.x, y0 = o.y, y1 = o.y + h;
    const float slant = h * kAmgSlant;        // forward lean
    auto bar = [&](float w) {
        dl->AddQuadFilled(ImVec2(x + slant, y0), ImVec2(x + slant + w, y0),
                          ImVec2(x + w, y1), ImVec2(x, y1), col);
        x += w;
    };
    struct WG { float w, g; };               // bar width, trailing gap (x h)
    static const WG seq[] = {                 // 5 bars, thick -> thin
        {0.62f, 0.14f},                       // thick solid leading block
        {0.30f, 0.14f},                       // then slashes step thinner ->
        {0.22f, 0.13f},
        {0.15f, 0.13f},
        {0.10f, 0.0f},
    };
    for (const WG& e : seq) { bar(e.w * h); x += e.g * h; }
    return (x - o.x) + slant;
}

// Draw a string in a given font with manual letter-spacing (tracking), the way
// the car's rear badge letters sit apart. One layout item; SameLine works after.
static void trackedText(ImFont* font, const char* s, const ImVec4& col,
                        float scale, float track) {
    if (font) ImGui::PushFont(font);
    ImGui::SetWindowFontScale(scale);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::BeginGroup();
    bool first = true;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (!first) ImGui::SameLine(0, track);
        first = false;
        char buf[2] = { (char)*p, 0 };
        ImGui::TextUnformatted(buf);
    }
    ImGui::EndGroup();
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(1.0f);
    if (font) ImGui::PopFont();
}

// The "/////AMG ..." wordmark: the vector slash emblem followed by the preset /
// model name in the badge display font. Display only; never touches the bytes.
static void amgWordmark(const std::string& nice, float scale = 1.25f) {
    // Measure the name's "A" so the emblem matches its cap height and baseline.
    ImFont* bf = theme::gBadgeFont;
    if (bf) ImGui::PushFont(bf);
    ImGui::SetWindowFontScale(scale);
    float lh = ImGui::GetTextLineHeight();
    float k  = ImGui::GetFontSize() / ImGui::GetFont()->FontSize;
    const ImFontGlyph* a = ImGui::GetFont()->FindGlyph('A');
    float capTop = a->Y0 * k, h = (a->Y1 - a->Y0) * k;
    ImGui::SetWindowFontScale(1.0f);
    if (bf) ImGui::PopFont();

    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float emblemW = drawAmgSlashes(dl, ImVec2(p.x, p.y + capTop), h, ImGui::GetColorU32(theme::kAccent));
    // Tuck the "A" under the last slash, its leg running parallel to the shear,
    // with a clear gap after it. Other letters have no leg to tuck under.
    if (!nice.empty() && nice[0] == 'A') emblemW -= h * kAmgSlant;
    ImGui::Dummy(ImVec2(emblemW, lh));
    ImGui::SameLine(0, h * 0.30f);
    trackedText(bf, nice.c_str(), theme::rgb(0xF6, 0xF7, 0xFB), scale, 2.0f);
}

void App::drawHeaderBar() {
    trackedText(theme::gBadgeFont, "AMG-MENU", theme::kAccent, 1.2f, 2.0f);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(theme::kMuted, "   IC204 EEPROM backup + coding probe");
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - 330);
    if (connected_.load()) {
        // Battery at OBD pin 16, measured by the adapter.
        float v = batteryV_.load();
        if (v < 0.0f) {
            ImGui::TextColored(theme::kMuted, "Battery  --.- V");
        } else if (v < 5.0f) {
            ImGui::TextColored(theme::kMuted, "Battery: no OBD power");
        } else {
            ImVec4 col = v < 11.8f ? theme::kError : v < 12.2f ? theme::kWarn : theme::kGood;
            ImGui::TextColored(col, "Battery %5.2f V", v);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Measured by the adapter at OBD pin 16, every 3 s.\n"
                                  "Below 12.2 V: connect a charger before reading.\n"
                                  "Writing needs %.1f-%.1f V.",
                                  writeMinVolts_, writegate::kMaxVolts);
        }
        ImGui::SameLine(0, 24);
        if (linkLost_.load()) ImGui::TextColored(theme::kError, "LINK LOST - disconnect");
        else ImGui::TextColored(theme::kGood, "* connected");
    } else {
        ImGui::TextColored(theme::kMuted, "o offline");
    }
    ImGui::Dummy(ImVec2(0, 2));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kMuted);
    ImGui::TextWrapped("Read-only by default: identify, back up the 16 KB EEPROM, probe 0x1D0. "
                       "Writing the 9-byte 0x1D0 coding window is possible but off until armed.");
    ImGui::PopStyleColor();
    ImGui::Separator();
}

void App::drawConnectionPanel() {
    sectionTitle("Connection");

    // Auto-detected adapter (type, port and baud), with manual override below.
    bool detecting = false;
    { std::lock_guard<std::mutex> lk(actionMtx_); detecting = currentAction_ == "Auto-detect adapter"; }
    bool haveDevice = deviceIdx_ >= 0 && deviceIdx_ < (int)devices_.size();
    ImGui::TextUnformatted("Adapter:");
    ImGui::SameLine();
    if (detecting) {
        ImGui::TextColored(theme::kAccent, "detecting...");
    } else if (haveDevice) {
        char line[320];
        if (transport_ == Transport::OpenPort2)
            std::snprintf(line, sizeof(line), "OpenPort 2.0 on %s", devices_[deviceIdx_].c_str());
        else
            std::snprintf(line, sizeof(line), "ELM327 on %s @ %d", devices_[deviceIdx_].c_str(), baud_);
        ImGui::TextColored(theme::kGood, "%s", line);
    } else {
        ImGui::TextColored(theme::kWarn, detectRan_ ? "none found" : "not detected yet");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(busy() || connected_.load());
    if (ImGui::SmallButton("Re-detect")) startDetect();
    ImGui::EndDisabled();
    if (!detecting && detected_.kind != adapter_detect::Result::Kind::None)
        ImGui::TextColored(theme::kMuted, "  auto-detected: %s", detected_.description.c_str());
    else if (!detecting && detectRan_ && !haveDevice) {
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kMuted);
        ImGui::TextWrapped("Plug the adapter in (pair it first if Bluetooth), "
                           "then Re-detect - or set it under Manual settings.");
        ImGui::PopStyleColor();
    }

    ImGui::Dummy(ImVec2(0, 2));
    if (!connected_.load()) {
        ImGui::BeginDisabled(busy() || !haveDevice);
        if (ImGui::Button("Connect", ImVec2(150, 0))) startConnect();
        ImGui::EndDisabled();
    } else {
        if (ImGui::Button("Disconnect", ImVec2(150, 0))) startDisconnect();
        ImGui::SameLine();
        ImGui::BeginDisabled(busy() || !vehicleConfirmed_);
        if (ImGui::Button("Identify SW", ImVec2(150, 0))) startIdentify();
        ImGui::EndDisabled();
    }
    if (!busy() && !identifiedSw_.empty()) { // worker may be writing it while busy
        ImGui::SameLine();
        ImGui::TextColored(theme::kGood, "SW %s", identifiedSw_.c_str());
    }
    ImGui::Checkbox("Auto-identify on connect", &autoIdentify_);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Read the cluster SW0 automatically once a link comes up.\n"
                          "Read-only; the write path keeps its own checks.");

    if (!ImGui::TreeNode("Manual settings")) { ImGui::Dummy(ImVec2(0, 6)); return; }
    ImGui::BeginDisabled(busy() || connected_.load());

    // Transport selector.
    const char* tnames[] = {"OpenPort 2.0", "ELM327"};
    int tsel = (transport_ == Transport::OpenPort2) ? 0 : 1;
    ImGui::SetNextItemWidth(160);
    if (ImGui::BeginCombo("adapter", tnames[tsel])) {
        if (ImGui::Selectable(tnames[0], tsel == 0)) transport_ = Transport::OpenPort2;
        if (ImGui::Selectable(tnames[1], tsel == 1)) transport_ = Transport::Elm327;
        ImGui::EndCombo();
    }

    std::string preview = (deviceIdx_ >= 0 && deviceIdx_ < (int)devices_.size())
                            ? devices_[deviceIdx_] : "<no device>";
    ImGui::SetNextItemWidth(230);
    if (ImGui::BeginCombo("##dev", preview.c_str())) {
        for (int i = 0; i < (int)devices_.size(); ++i) {
            bool sel = (i == deviceIdx_);
            if (ImGui::Selectable(devices_[i].c_str(), sel)) deviceIdx_ = i;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) { devices_ = SerialPort::list(); if (deviceIdx_ >= (int)devices_.size()) deviceIdx_ = devices_.empty() ? -1 : 0; }

    if (transport_ == Transport::OpenPort2) {
        ImGui::SetNextItemWidth(70); ImGui::InputText("tx id", opTx_, sizeof(opTx_));
        ImGui::SameLine(); ImGui::SetNextItemWidth(70); ImGui::InputText("rx id", opRx_, sizeof(opRx_));
        ImGui::SameLine(); ImGui::TextColored(theme::kMuted, "(hex, CAN 500k)");
    } else {
        ImGui::SetNextItemWidth(110);
        const int bauds[] = {9600, 38400, 57600, 115200, 230400};
        char bbuf[16]; std::snprintf(bbuf, sizeof(bbuf), "%d", baud_);
        if (ImGui::BeginCombo("baud", bbuf)) {
            for (int b : bauds) {
                char l[16]; std::snprintf(l, sizeof(l), "%d", b);
                if (ImGui::Selectable(l, b == baud_)) baud_ = b;
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(); ImGui::SetNextItemWidth(70); ImGui::InputText("tx id", elmTx_, sizeof(elmTx_));
        ImGui::SameLine(); ImGui::SetNextItemWidth(70); ImGui::InputText("rx id", elmRx_, sizeof(elmRx_));
    }
    ImGui::TextColored(theme::kMuted, "CAN ids are the cluster's (60A/481), not the adapter's.");

    ImGui::EndDisabled();
    ImGui::TreePop();
    ImGui::Dummy(ImVec2(0, 6));
}

void App::loadConfig() {
    std::ifstream in(configPath_);
    if (!in) return;
    auto trim = [](std::string v) {
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
        return v;
    };
    std::string line, amg;
    while (std::getline(in, line)) {
        if (line.rfind("cbf_path=", 0) == 0)
            std::snprintf(cbfPath_, sizeof(cbfPath_), "%s", trim(line.substr(9)).c_str());
        else if (line.rfind("amg_preset=", 0) == 0)
            amg = trim(line.substr(11));
    }
    // Restore the remembered AMG preset (the Basic tab's single "AMG" choice).
    if (!amg.empty()) {
        const auto& t = variants::table();
        for (int i = 0; i < (int)t.size(); ++i)
            if (t[i].label == amg) { targetIdx_ = i; targetOriginal_ = false; break; }
    }
    // Only auto-load the CBF if the remembered file is still there.
    std::error_code ec;
    if (cbfPath_[0] && fs::is_regular_file(cbfPath_, ec)) cbf_.load(cbfPath_);
}

void App::saveConfig() {
    std::ofstream out(configPath_, std::ios::trunc);
    if (!out) return;
    out << "cbf_path=" << cbfPath_ << "\n";
    const auto& t = variants::table();
    if (targetIdx_ >= 0 && targetIdx_ < (int)t.size())
        out << "amg_preset=" << t[targetIdx_].label << "\n";
}

void App::drawCbfPanel() {
    sectionTitle("CBF description file");
    ImGui::SetNextItemWidth(-250);
    ImGui::InputTextWithHint("##cbf", "path to .cbf", cbfPath_, sizeof(cbfPath_));
    ImGui::SameLine();
    ImGui::BeginDisabled(busy());
    if (ImGui::Button("Browse...")) {
        if (auto path = filedialog::openFile("Choose a CBF description file", "cbf")) {
            std::snprintf(cbfPath_, sizeof(cbfPath_), "%s", path->c_str());
            cbf_.load(cbfPath_);
            if (cbf_.loaded()) saveConfig();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Load CBF")) { if (cbfPath_[0]) { cbf_.load(cbfPath_); if (cbf_.loaded()) saveConfig(); } }
    ImGui::EndDisabled();

    if (cbf_.loaded()) {
        const auto& in = cbf_.info();
        ImGui::TextColored(theme::kMuted, "%s", in.summary.c_str());
        if (!in.identifiers.empty() && ImGui::TreeNode("Part-number identifiers")) {
            for (const auto& id : in.identifiers) ImGui::BulletText("%s", id.c_str());
            ImGui::TreePop();
        }
    }
    ImGui::Dummy(ImVec2(0, 6));
}

void App::drawActionsPanel() {
    sectionTitle("Actions  (read-only)");
    ImGui::BeginDisabled(busy());
    if (ImGui::Checkbox("Vehicle stationary, engine off, ignition on,\n"
                        "battery charger connected", &vehicleConfirmed_))
        vehicleConfirmedAt_ = nowMs();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(busy() || !connected_.load() || !vehicleConfirmed_);
    if (ImGui::Button("Full EEPROM backup", ImVec2(0, 34))) startBackup();
    ImGui::SameLine();
    if (ImGui::Button("Probe coding 0x1D0", ImVec2(0, 34))) startProbe();
    if (ImGui::Button("Read 0x0260 (diesel preheat)", ImVec2(0, 34))) startReadPreheat();
    ImGui::EndDisabled();
    if (preheatRead_ && !busy()) {
        ImGui::TextColored(theme::kMuted, "0x0260 window:");
        ImGui::SameLine();
        ImGui::TextColored(theme::kRx, "%s",
            hexu::toHex(std::vector<uint8_t>(preheat_.begin(), preheat_.end())).c_str());
        // Byte 0x0269 (index 9) is the lamp selector the app patches. Display only.
        uint8_t sel = preheat_[9];
        const char* meaning =
            sel == 0x20 ? "stock / unpatched" :
            sel == 0x60 ? "preheat-lamp fix" :
            sel == 0x82 ? "CNG-lamp fix" :
            sel == 0x12 ? "community ESP/brightness fix" :
            sel == 0x63 ? "3-pot diesel variant" :
            sel == 0x80 ? "variant (clock stops)" : "unknown value";
        ImGui::TextColored(theme::kMuted, "byte 0x0269 (lamp selector):");
        ImGui::SameLine();
        ImGui::TextColored(theme::kAccent, "0x%02X", sel);
        ImGui::SameLine();
        ImGui::TextColored(theme::kMuted, "- %s", meaning);
    }

    ImGui::BeginDisabled(busy());
    ImGui::SetNextItemWidth(250);
    ImGui::InputText("backup folder", backupDir_, sizeof(backupDir_));
    ImGui::EndDisabled();

    if (busy()) {
        int d = progDone_.load(), t = progTotal_.load();
        float frac = (t > 0) ? (float)d / (float)t : 0.0f;
        std::string act; { std::lock_guard<std::mutex> lk(actionMtx_); act = currentAction_; }
        ImGui::Dummy(ImVec2(0, 2));
        ImGui::TextColored(theme::kAccent, "%s...", act.c_str());
        if (t > 0) {
            char ov[32]; std::snprintf(ov, sizeof(ov), "%d / %d", d, t);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, theme::kAccent);
            ImGui::ProgressBar(frac, ImVec2(-1, 0), ov);
            ImGui::PopStyleColor();
        }
        if (ImGui::Button("Cancel")) cancel_.store(true);
    }
    if (!lastBackupPath_.empty() && !busy()) {
        ImGui::TextColored(theme::kGood, "Saved: %s", lastBackupPath_.c_str());
    }
    ImGui::Dummy(ImVec2(0, 6));
}

void App::drawTargetCombo() {
    const auto& t = variants::table();
    std::string lab = (targetIdx_ >= 0 && targetIdx_ < (int)t.size())
                          ? t[targetIdx_].label : std::string("none");
    std::string preview = targetOriginal_
        ? std::string("ORIGINAL  -  stock (all FF)")
        : (lab + "  -  " + variants::friendlyName(lab));
    ImGui::SetNextItemWidth(-170);
    if (ImGui::BeginCombo("target preset", preview.c_str())) {
        if (original_ && ImGui::Selectable("ORIGINAL  -  stock (all FF)", targetOriginal_))
            targetOriginal_ = true;
        for (int i = 0; i < (int)t.size(); ++i) {
            std::string opt = t[i].label + "  -  " + variants::friendlyName(t[i].label);
            if (ImGui::Selectable(opt.c_str(), !targetOriginal_ && i == targetIdx_)) {
                targetIdx_ = i;
                targetOriginal_ = false;
                saveConfig();   // remember this as the Basic tab's "AMG" preset
            }
        }
        ImGui::EndCombo();
    }
}

// Basic tab: just ORIGINAL and the one remembered AMG preset. Which preset "AMG"
// means is chosen in the Advanced tab's full list and persisted in config.txt.
void App::drawBasicTargetCombo() {
    const auto& t = variants::table();
    std::string amgLabel = (targetIdx_ >= 0 && targetIdx_ < (int)t.size())
                               ? t[targetIdx_].label : std::string("none set");
    std::string amgNice = variants::friendlyName(amgLabel);
    std::string preview = targetOriginal_ ? std::string("ORIGINAL  -  stock (all FF)") : amgNice;
    ImGui::SetNextItemWidth(300);
    if (ImGui::BeginCombo("target", preview.c_str())) {
        if (original_ && ImGui::Selectable("ORIGINAL  -  stock (all FF)", targetOriginal_))
            targetOriginal_ = true;
        if (ImGui::Selectable(amgNice.c_str(), !targetOriginal_)) targetOriginal_ = false;
        ImGui::EndCombo();
    }
    ImGui::TextColored(theme::kMuted, "Pick which AMG preset this is in the Advanced tab.");
}

void App::requestWriteConfirm() {
    writeTarget_       = targetBytes();
    writeTargetLabel_  = targetLabel();
    writeIsRestore_    = targetOriginal_;
    writeIsOriginal_   = targetOriginal_;
    writeFileUntagged_ = false;
    writeConfirm_[0]   = 0;
    wantWriteConfirm_  = true;   // draw() opens the modal at the shared scope
}

// The clean, two-button tab: select a target, Check (one-click backup + probe +
// rehearse), then Write. Setup (connect, identify, CBF, full backup) lives in
// Advanced; this tab assumes it's done and keeps every write safeguard intact.
void App::drawBasicPanel() {
    bool idle = !busy();
    sectionTitle("AMG coding  0x1D0");

    bool connected = connected_.load() && !linkLost_.load();
    bool haveDevice = deviceIdx_ >= 0 && deviceIdx_ < (int)devices_.size();
    if (!connected) {
        if (haveDevice)
            ImGui::TextColored(theme::kMuted, "Adapter: %s", devices_[deviceIdx_].c_str());
        else
            ImGui::TextColored(theme::kWarn, "No adapter detected.");
        ImGui::BeginDisabled(busy());
        if (ImGui::SmallButton("Re-detect")) startDetect();
        ImGui::SameLine();
        ImGui::EndDisabled();
        ImGui::BeginDisabled(busy() || !haveDevice);
        if (ImGui::Button("Connect", ImVec2(150, 0))) {
            transport_ = Transport::OpenPort2;
            startConnect();
        }
        ImGui::EndDisabled();
    } else if (identifiedSw_.empty()) {
        ImGui::TextColored(theme::kWarn, "Connected - click Identify to read the cluster.");
        ImGui::BeginDisabled(busy());
        if (ImGui::Button("Identify", ImVec2(150, 0))) {
            vehicleConfirmed_ = true;              // attestation folded into this action
            vehicleConfirmedAt_ = nowMs();
            startIdentify();
        }
        ImGui::SameLine();
        if (ImGui::Button("Disconnect", ImVec2(150, 0))) startDisconnect();
        ImGui::EndDisabled();
    } else {
        ImGui::TextColored(theme::kGood, "Connected  -  SW %s %s", identifiedSw_.c_str(),
                           autoKeyCovered_ ? "(key ready)" : "(SW not in key table)");
        ImGui::BeginDisabled(busy());
        if (ImGui::Button("Disconnect", ImVec2(150, 0))) startDisconnect();
        ImGui::EndDisabled();
    }
    float v = batteryV_.load();
    if (v > 0.0f) {
        bool vok = writegate::voltsOk(v, writeMinVolts_);
        ImGui::TextColored(vok ? theme::kGood : theme::kWarn, "Battery %.2f V%s", v,
                           vok ? "" : "  (outside write limits)");
    }
    ImGui::Checkbox("Auto-identify on connect", &autoIdentify_);

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::TextColored(theme::kMuted, "WHAT TO WRITE");
    ImGui::Dummy(ImVec2(0, 6));

    // Branded headline for the selected target (display only).
    const auto& bt = variants::table();
    std::string amgLabelBasic = (targetIdx_ >= 0 && targetIdx_ < (int)bt.size())
                                    ? bt[targetIdx_].label : std::string("none set");
    if (targetOriginal_) {
        ImGui::SetWindowFontScale(1.5f);
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kMuted);
        ImGui::TextUnformatted("STOCK");
        ImGui::PopStyleColor();
        ImGui::SetWindowFontScale(1.0f);
        ImGui::TextColored(theme::kMuted, "original coding, all FF");
    } else {
        amgWordmark(variants::friendlyName(amgLabelBasic));
        ImGui::TextColored(theme::kMuted, "preset  %s", amgLabelBasic.c_str());
    }
    ImGui::Dummy(ImVec2(0, 8));

    drawBasicTargetCombo();
    {
        auto tb = targetBytes();
        std::string hx = hexu::toHex(std::vector<uint8_t>(tb.begin(), tb.end()));
        ImGui::TextColored(theme::kMuted, "bytes  "); ImGui::SameLine(0, 0);
        ImGui::TextColored(theme::kRx, "%s", hx.c_str());
    }
    if (idle && coding_.read) {
        std::string cur = hexu::toHex(std::vector<uint8_t>(coding_.current.begin(),
                                                           coding_.current.end()));
        ImGui::TextColored(theme::kMuted, "now:   %s  (%s)", cur.c_str(),
                           coding_.stateLabel.c_str());
    }

    ImGui::Dummy(ImVec2(0, 10));

    ImGui::TextColored(theme::kMuted,
        "Before Check: car stationary, ignition on, engine running or charger on.");

    // 1. Check: one-click backup + probe + rehearse. Pressing it is also the
    // operator attesting to the conditions on the line above.
    writegate::State ps = idle ? writeState(false) : writegate::State{};
    ps.backupCoversCoding = ps.probed = ps.currentRecognized =
        ps.rehearsed = ps.armed = ps.checklist = true;
    bool checkReady = idle && writegate::blocker(ps) == nullptr && (!useAutoKey_ || autoKeyCovered_);
    ImGui::BeginDisabled(!checkReady);
    ImGui::PushStyleColor(ImGuiCol_Button,        theme::kAccentDim);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kAccent);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  theme::kAccent);
    ImGui::PushStyleColor(ImGuiCol_Text,          theme::rgb(0x14, 0x12, 0x0A));
    if (ImGui::Button("1.  Check", ImVec2(160, 46))) {
        vehicleConfirmed_ = true;              // attestation folded into Check
        vehicleConfirmedAt_ = nowMs();
        startPreflight();
    }
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextColored(theme::kMuted, "backs up 0x1D0, probes,\nthen rehearses the write");

    ImGui::Dummy(ImVec2(0, 6));

    // 2. Write: pressing it arms the write; the typed confirm is the real gate.
    writegate::State ws = idle ? writeState(false) : writegate::State{};
    ws.armed = true;
    writegate::State rs = ws; rs.restore = true;
    bool canRestore = idle && writegate::blocker(rs) == nullptr;
    bool canWrite = targetOriginal_ ? canRestore : (idle && writegate::blocker(ws) == nullptr);
    ImGui::BeginDisabled(!canWrite);
    float wbtnW = targetOriginal_ ? 230.0f : 160.0f;
    ImGui::PushStyleColor(ImGuiCol_Button,        theme::kError);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::rgb(0xD8, 0x55, 0x49));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  theme::rgb(0xC2, 0x46, 0x3B));
    if (ImGui::Button(targetOriginal_ ? "2.  Write ORIGINAL" : "2.  Write", ImVec2(wbtnW, 46))) {
        writeArmed_ = true; writeArmedAt_ = nowMs();
        requestWriteConfirm();
    }
    ImGui::PopStyleColor(3);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (idle && !canWrite && !targetOriginal_)
        ImGui::TextColored(theme::kMuted, "run Check first,\nthen Write unlocks");
    else
        ImGui::TextColored(theme::kMuted, "sends the write after one\nconfirm click");

    if (haveWriteResult_ && !busy()) {
        ImGui::Dummy(ImVec2(0, 8));
        using S = Ic204Coding::Result::Status;
        bool severe = lastWrite_.status == S::VerifyFailedNotRestored ||
                      lastWrite_.status == S::VerifyUnknown ||
                      lastWrite_.status == S::NeighboursChanged ||
                      lastWrite_.status == S::LostAfterRestart;
        ImVec4 c = lastWrite_.ok() ? theme::kGood : (severe ? theme::kError : theme::kWarn);
        ImGui::PushStyleColor(ImGuiCol_Text, c);
        ImGui::TextWrapped("%s", lastWrite_.message.c_str());
        ImGui::PopStyleColor();
    }
    if (busy()) {
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::TextColored(theme::kAccent, "Working...");
    }

    ImGui::Dummy(ImVec2(0, 10));
    ImGui::TextColored(theme::kMuted,
        "Load a CBF, change the AMG preset or take a full backup in the Advanced tab.");
}

void App::drawCodingPanel() {
    sectionTitle("Coding window  0x1D0");

    // Target preset selector.
    drawTargetCombo();
    {
        auto tb = targetBytes();
        std::string hx = hexu::toHex(std::vector<uint8_t>(tb.begin(), tb.end()));
        ImGui::TextColored(theme::kMuted, "target bytes: %s", hx.c_str());
    }

    if (!busy() && coding_.read) {
        ImGui::Dummy(ImVec2(0, 4));
        std::string cur = hexu::toHex(std::vector<uint8_t>(coding_.current.begin(), coding_.current.end()));
        ImGui::Text("current:"); ImGui::SameLine();
        ImGui::TextColored(theme::kRx, "%s", cur.c_str());
        ImGui::Text("state:  "); ImGui::SameLine();
        ImVec4 col = coding_.matchedPreset ? theme::kGood
                    : (coding_.stateLabel == "OFF (clean FF)" ? theme::kMuted : theme::kWarn);
        ImGui::TextColored(col, "%s", coding_.stateLabel.c_str());

        ImGui::Dummy(ImVec2(0, 2));
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kAccent);
        ImGui::TextWrapped("%s", CodingAnalyzer::summarize(coding_).c_str());
        ImGui::PopStyleColor();

        if (coding_.diffCount > 0) {
            ImGui::Dummy(ImVec2(0, 2));
            ImGui::TextColored(theme::kMuted, "per-byte diff (offset: cur -> target):");
            for (int off : coding_.diffOffsets)
                ImGui::BulletText("0x1D0+%d : %02X -> %02X", off,
                                  coding_.current[off], coding_.target[off]);
        }
    } else if (!busy() && !coding_.read) {
        ImGui::TextColored(theme::kMuted, "Run \"Probe coding 0x1D0\" to read the live bytes.");
    }

    // Standalone read-only backup of just the 9 coding bytes.
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::BeginDisabled(busy() || !connected_.load() || !vehicleConfirmed_);
    if (ImGui::Button("Backup 0x1D0 (9 bytes)", ImVec2(0, 28))) startBackupCoding();
    ImGui::EndDisabled();
    if (!lastCodingBackupPath_.empty() && !busy())
        ImGui::TextColored(theme::kGood, "Saved: %s", lastCodingBackupPath_.c_str());

    ImGui::Dummy(ImVec2(0, 6));
}

void App::drawWritePanel() {
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
    ImGui::TextUnformatted("Write AMG coding  0x1D0   (DANGER)");
    ImGui::PopStyleColor();
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 2));

    ImGui::TextWrapped("Writing changes the cluster. Only the 9 bytes at 0x1D0 can ever be "
                       "written; the old bytes are saved first and the result is read back "
                       "and verified. Keep a charger on the battery.");

    // Preconditions, as the worker will re-check them. The worker owns this state
    // while it runs, so it is only looked at when idle.
    bool idle = !busy();
    writegate::State ws = idle ? writeState(false) : writegate::State{};
    auto req = [](bool ok, const char* label) {
        ImGui::TextColored(ok ? theme::kGood : theme::kWarn, ok ? "[x] %s" : "[ ] %s", label);
    };
    ImGui::Dummy(ImVec2(0, 2));
    req(ws.connected, "connected");
    req(ws.checklist, "vehicle checklist ticked");
    req(ws.addressesCluster, "talking to the cluster (CAN ids 60A/481)");
    req(ws.adapterCanWrite, "adapter is an OpenPort 2.0");
    req(ws.swIdentified, "SW identified on this connection");
    req(ws.backupCoversCoding, "0x1D0 backed up on this connection");
    if (!ws.fullBackup)
        ImGui::TextColored(theme::kMuted, "full EEPROM backup optional but recommended");
    req(ws.probed, "0x1D0 probed");
    if (ws.probed) req(ws.currentRecognized, "current 0x1D0 is recognized (FF or a known preset)");
    {
        char label[64];
        std::snprintf(label, sizeof(label), "battery %.1f-%.1f V at the adapter",
                      writeMinVolts_, writegate::kMaxVolts);
        req(writegate::voltsOk(ws.volts, writeMinVolts_), label);
    }
    ImGui::BeginDisabled(!idle);
    ImGui::SetNextItemWidth(200);
    ImGui::SliderFloat("minimum battery", &writeMinVolts_, writegate::kLowestMinVolts,
                       writegate::kHighestMinVolts, "%.1f V", ImGuiSliderFlags_AlwaysClamp);
    ImGui::EndDisabled();
    if (writeMinVolts_ < writegate::kDefaultMinVolts - 0.05f)
        ImGui::TextColored(theme::kWarn, "Below %.1f V the app can't tell a charger is connected.",
                           writegate::kDefaultMinVolts);
    req(ws.rehearsed, "write rehearsed for this preset");
    req(idle && original_.has_value(), "original bytes saved (rehearsing saves them)");

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::Checkbox("Compute the key automatically (embedded UnlockECU)", &useAutoKey_);
    if (useAutoKey_) {
        if (identifiedSw_.empty()) {
            ImGui::TextColored(theme::kMuted,
                               "Run Identify first; the SW selects the key automatically.");
        } else if (autoKeyCovered_) {
            ImGui::TextColored(theme::kGood, "SW %s recognised - key computed in-process.",
                               identifiedSw_.c_str());
        } else {
            ImGui::TextColored(theme::kWarn,
                               "SW %s not covered by the embedded table - use manual key entry.",
                               identifiedSw_.c_str());
        }
    } else {
        ImGui::TextColored(theme::kMuted, "Manual: the seed will be shown; paste the key yourself.");
    }

    ImGui::Dummy(ImVec2(0, 6));
    writegate::State ds = ws;
    ds.rehearsed = ds.armed = true;
    ImGui::BeginDisabled(!idle || writegate::blocker(ds) != nullptr);
    if (ImGui::Button("Rehearse (sends no write)", ImVec2(0, 28))) startRehearsal();
    ImGui::EndDisabled();
    ImGui::TextColored(theme::kMuted, "Runs every check a write would, then stops. "
                       "(The Basic tab does backup + probe + rehearse in one click.)");

    ImGui::Dummy(ImVec2(0, 4));
    if (ImGui::Checkbox("Arm writing (one write; lapses after 2 minutes)", &writeArmed_))
        writeArmedAt_ = nowMs();

    ws.armed = writeArmed_;
    writegate::State rs = ws;
    rs.restore = true;     // a restore can also fix bytes we don't recognize
    bool canRestore = idle && writegate::blocker(rs) == nullptr;
    // Going back to the original is a restore: recovery isn't held up.
    bool canWrite = targetOriginal_ ? canRestore : idle && writegate::blocker(ws) == nullptr;
    ImGui::BeginDisabled(!canWrite);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::kError);
    if (ImGui::Button(targetOriginal_ ? "Write original 0x1D0..." : "Write preset 0x1D0...",
                      ImVec2(0, 30)))
        requestWriteConfirm();
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    ImGui::SameLine();
    // Restore writes bytes loaded from a saved file, through the same gated path.
    ImGui::BeginDisabled(!canRestore);
    if (ImGui::Button("Restore 0x1D0 from file...", ImVec2(0, 30))) openRestoreDialog();
    ImGui::EndDisabled();
    ImGui::TextColored(theme::kMuted, "preset: %s", targetLabel().c_str());

    if (haveWriteResult_ && !busy()) {
        ImGui::Dummy(ImVec2(0, 4));
        using S = Ic204Coding::Result::Status;
        bool severe = lastWrite_.status == S::VerifyFailedNotRestored ||
                      lastWrite_.status == S::VerifyUnknown ||
                      lastWrite_.status == S::NeighboursChanged ||
                      lastWrite_.status == S::LostAfterRestart;
        ImVec4 c = lastWrite_.ok() ? theme::kGood : (severe ? theme::kError : theme::kWarn);
        ImGui::PushStyleColor(ImGuiCol_Text, c);
        ImGui::TextWrapped("%s", lastWrite_.message.c_str());
        ImGui::PopStyleColor();
        if (!lastWrite_.oldBytesPath.empty())
            ImGui::TextColored(theme::kMuted, "old bytes: %s", lastWrite_.oldBytesPath.c_str());
    }
    ImGui::Dummy(ImVec2(0, 6));
}

void App::drawWriteConfirmModal() {
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Confirm coding write", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;

    std::string cur = hexu::toHex(std::vector<uint8_t>(coding_.current.begin(), coding_.current.end()));
    std::string to  = hexu::toHex(std::vector<uint8_t>(writeTarget_.begin(), writeTarget_.end()));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
    ImGui::TextUnformatted(writeIsRestore_ ? "This restores saved bytes to the instrument cluster."
                                           : "This writes to the instrument cluster.");
    ImGui::PopStyleColor();
    if (!writeIsRestore_)
        ImGui::TextColored(theme::kWarn, "The app can't tell which preset suits this car. "
                                         "Be sure this is the right one.");
    if (writeIsOriginal_)
        ImGui::TextColored(theme::kWarn, "Saved per SW number: another car with this SW would "
                                         "share this file. Check the bytes.");
    if (writeFileUntagged_)
        ImGui::TextColored(theme::kWarn, "This file's name has no SW number, so it can't be "
                                         "checked against this cluster.");
    ImGui::Dummy(ImVec2(0, 2));
    ImGui::Text("0x1D0 now : %s", cur.c_str());
    ImGui::Text("will write: %s", to.c_str());
    if (!writeTargetLabel_.empty())
        ImGui::TextColored(theme::kMuted, "            %s", writeTargetLabel_.c_str());
    // Replacing bytes we don't understand gets its own, harder-to-type word.
    bool overUnknown = !variants::isRecognized(coding_.current) ||
                       !variants::isRecognized(writeTarget_);
    const char* word = overUnknown ? "OVERWRITE" : "WRITE";
    if (writeMinVolts_ < writegate::kDefaultMinVolts - 0.05f)
        ImGui::TextColored(theme::kWarn, "Minimum battery is set to %.1f V, so a charger isn't "
                                         "proven connected.", writeMinVolts_);
    if (overUnknown)
        ImGui::TextColored(theme::kError, "These bytes match no known preset. The current ones "
                                          "will be saved to a file first.");
    ImGui::TextColored(theme::kMuted, "After a verified write the cluster restarts by itself: "
                                      "gauges may drop out for a moment.");
    ImGui::Dummy(ImVec2(0, 6));
    // Confirmation is this single, deliberate click on the red button (it used to
    // require typing the word out). Every write precondition was already checked
    // before this modal opened, and startWriteCoding() re-checks the gate on the
    // worker; only the typed-confirm step changed here.
    std::string confirmLabel = std::string("Confirm  -  ") + word;
    ImGui::PushStyleColor(ImGuiCol_Button,        theme::kError);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::rgb(0xD8, 0x55, 0x49));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  theme::rgb(0xC2, 0x46, 0x3B));
    if (ImGui::Button(confirmLabel.c_str(), ImVec2(0, 42))) {
        writeConfirm_[0] = 0;
        ImGui::CloseCurrentPopup();
        startWriteCoding();
    }
    ImGui::PopStyleColor(3);
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 42))) { writeConfirm_[0] = 0; ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
}

void App::drawLampPanel() {
    sectionTitle("Lamp fix  0x0269  (DANGER)");
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kMuted);
    ImGui::TextWrapped("For when the AMG menu is enabled and the glow/preheat symbol takes the "
                       "ESP/traction telltale's place. Writes ONLY byte 0x0269 of the 10-byte "
                       "0x0260 window; bytes 0-8 are preserved. Same backup/verify/rollback as "
                       "the 0x1D0 write.");
    ImGui::PopStyleColor();

    int n = (int)(sizeof(kLampChoices) / sizeof(kLampChoices[0]));
    int idx = (lampSelIdx_ >= 0 && lampSelIdx_ < n) ? lampSelIdx_ : 0;
    ImGui::SetNextItemWidth(320);
    if (ImGui::BeginCombo("value", kLampChoices[idx].label)) {
        for (int i = 0; i < n; ++i)
            if (ImGui::Selectable(kLampChoices[i].label, i == lampSelIdx_)) {
                lampSelIdx_ = i;
                lampRehearsed_ = false;    // a new target needs its own rehearsal
            }
        ImGui::EndCombo();
    }
    ImGui::TextColored(theme::kMuted, "No W218-verified value exists; 0x12 best-restores the ESP "
                                      "telltale on a 3-pot. Try it, watch the dash, revert if wrong.");

    if (lampProbed_) {
        ImGui::TextColored(theme::kMuted, "current:"); ImGui::SameLine();
        ImGui::TextColored(theme::kRx, "%s",
            hexu::toHex(std::vector<uint8_t>(lampBefore_.begin(), lampBefore_.end())).c_str());
        ImGui::TextColored(theme::kMuted, "0x0269 now 0x%02X  ->  write 0x%02X",
                           lampBefore_[9], lampChoiceValue());
    }

    bool idle = !busy();
    ImGui::BeginDisabled(!idle || !connected_.load() || !vehicleConfirmed_);
    if (ImGui::Button("Probe lamp", ImVec2(0, 34))) startProbeLamp();
    ImGui::SameLine();
    if (ImGui::Button("Check (rehearse)", ImVec2(0, 34))) startRehearseLamp();
    ImGui::EndDisabled();

    const char* why = lampBlocker();
    ImGui::BeginDisabled(!(idle && why == nullptr));
    ImGui::PushStyleColor(ImGuiCol_Button,        theme::kError);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::rgb(0xD8, 0x55, 0x49));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  theme::rgb(0xC2, 0x46, 0x3B));
    if (ImGui::Button("Write lamp fix", ImVec2(0, 40))) requestLampConfirm();
    ImGui::PopStyleColor(3);
    ImGui::EndDisabled();
    if (idle && why) ImGui::TextColored(theme::kMuted, "%s", why);

    if (haveLampResult_ && !busy()) {
        ImGui::Dummy(ImVec2(0, 2));
        ImGui::TextWrapped("%s", lastLampWrite_.message.c_str());
        if (!lastLampWrite_.oldBytesPath.empty())
            ImGui::TextColored(theme::kMuted, "old bytes: %s", lastLampWrite_.oldBytesPath.c_str());
    }
    ImGui::Dummy(ImVec2(0, 6));
}

void App::drawLampConfirmModal() {
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Confirm lamp write", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    std::array<uint8_t, 10> tgt = lampWriteExpected_;
    tgt[9] = lampWriteSel_;
    ImGui::TextUnformatted("This changes the instrument-cluster lamp layout (byte 0x0269).");
    ImGui::Text("0x0260 now : %s",
                hexu::toHex(std::vector<uint8_t>(lampWriteExpected_.begin(),
                                                 lampWriteExpected_.end())).c_str());
    ImGui::Text("will write : %s",
                hexu::toHex(std::vector<uint8_t>(tgt.begin(), tgt.end())).c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kWarn);
    ImGui::TextWrapped("No W218-verified value. Afterwards check ESP / ESP-off, clock, brightness "
                       "knob, sidelight and rear-fog telltales. A bad read-back auto-rolls-back.");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::PushStyleColor(ImGuiCol_Button,        theme::kError);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::rgb(0xD8, 0x55, 0x49));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  theme::rgb(0xC2, 0x46, 0x3B));
    if (ImGui::Button("Confirm  -  WRITE LAMP", ImVec2(230, 42))) {
        ImGui::CloseCurrentPopup();
        startWriteLamp();
    }
    ImGui::PopStyleColor(3);
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 42))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void App::drawLogPanel() {
    sectionTitle("Log");
    if (ImGui::Button("Clear log")) Log::instance().clear();
    ImGui::SameLine();
    static bool autoscroll = true;
    ImGui::Checkbox("auto-scroll", &autoscroll);

    ImGui::BeginChild("logscroll", ImVec2(0, 0), true);
    auto entries = Log::instance().snapshot();
    for (const auto& e : entries) {
        ImVec4 c = theme::kMuted;
        const char* tag = "";
        switch (e.level) {
            case Log::Level::Info:  c = ImGui::GetStyleColorVec4(ImGuiCol_Text); break;
            case Log::Level::Good:  c = theme::kGood;  break;
            case Log::Level::Warn:  c = theme::kWarn;  tag = "! "; break;
            case Log::Level::Error: c = theme::kError; tag = "x "; break;
            case Log::Level::Rx:    c = theme::kRx;    break;
            case Log::Level::Tx:    c = theme::kTx;    break;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, theme::kMuted);
        ImGui::Text("%7.2f", e.t);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, c);
        ImGui::PushTextWrapPos(0.0f);   // wrap long lines at the panel's right edge
        ImGui::TextUnformatted((std::string(tag) + e.text).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (autoscroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 40)
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

void App::drawKeyModal() {
    bool pending;
    SeedKeyRequest req;
    { std::lock_guard<std::mutex> lk(kx_.m); pending = kx_.pending; req = kx_.req; }

    if (pending && !ImGui::IsPopupOpen("SecurityAccess key"))
        ImGui::OpenPopup("SecurityAccess key");

    // Center it.
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("SecurityAccess key", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(theme::kAccent, "ECU requested a key (level %d)", req.level);
        ImGui::TextColored(theme::kMuted, "SW context: %s",
                           req.sw.empty() ? "(unidentified)" : req.sw.c_str());
        ImGui::Dummy(ImVec2(0, 4));
        std::string seedHex = hexu::toHex(std::vector<uint8_t>(req.seed.begin(), req.seed.end()));
        ImGui::Text("seed:"); ImGui::SameLine();
        ImGui::TextColored(theme::kRx, "%s", seedHex.c_str());
        if (ImGui::SmallButton("copy seed")) ImGui::SetClipboardText(seedHex.c_str());

        ImGui::Dummy(ImVec2(0, 4));
        ImGui::TextWrapped("Compute the 8-byte key for this seed with your own licensed "
                           "key tool, then paste it below (16 hex chars). This app does not "
                           "compute keys itself.");
        ImGui::SetNextItemWidth(260);
        ImGui::InputText("key (hex)", keyInput_, sizeof(keyInput_));
        if (!keyError_.empty()) ImGui::TextColored(theme::kError, "%s", keyError_.c_str());

        ImGui::Dummy(ImVec2(0, 4));
        if (ImGui::Button("Submit", ImVec2(110, 0))) {
            auto bytes = hexu::fromHex(keyInput_);
            if (bytes.size() != 8) {
                keyError_ = "Key must be exactly 8 bytes (16 hex chars).";
            } else {
                keyError_.clear();
                std::lock_guard<std::mutex> lk(kx_.m);
                for (int i = 0; i < 8; ++i) kx_.key[i] = bytes[i];
                kx_.answered = true;
                kx_.cv.notify_all();
                keyInput_[0] = 0;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Abort unlock", ImVec2(170, 0))) {
            keyError_.clear();
            std::lock_guard<std::mutex> lk(kx_.m);
            kx_.cancelled = true;
            kx_.cv.notify_all();
            keyInput_[0] = 0;
            ImGui::CloseCurrentPopup();
        }
        // If the worker gave up while the modal was open, close it.
        if (!pending) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void App::draw() {
    if (detectReady_.exchange(false)) applyDetect();
    if (originalReady_.exchange(false)) {
        std::lock_guard<std::mutex> lk(originalMtx_);
        original_ = pendingOriginal_;
    }
    expireConfirmations();
    // Auto-identify: once a connection has come up and the connect worker is idle,
    // run the read-only Identify by itself. It folds in the vehicle attestation the
    // same way the Basic "Identify" button does; the write path keeps its own gates
    // (fresh checklist, rehearsal, arm, volts) regardless.
    if (justConnected_.load() && !busy()) {
        justConnected_.store(false);
        if (autoIdentify_ && connected_.load() && identifiedSw_.empty()) {
            if (!vehicleConfirmed_) { vehicleConfirmed_ = true; vehicleConfirmedAt_ = nowMs(); }
            Log::instance().info("Auto-identify: reading the cluster SW0...");
            startIdentify();
        }
    }
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("##main", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                 ImGuiWindowFlags_NoBringToFrontOnFocus);

    drawHeaderBar();

    float leftW = ImGui::GetContentRegionAvail().x * 0.46f;
    if (leftW < 380) leftW = 380;

    ImGui::BeginChild("left", ImVec2(leftW, 0), true);
    ImGui::PushTextWrapPos(0.0f);  // the wide font would run past the panel edge
    if (ImGui::BeginTabBar("tabs")) {
        ImGuiTabItemFlags bf = selectTab_ == 0 ? ImGuiTabItemFlags_SetSelected : 0;
        ImGuiTabItemFlags af = selectTab_ == 1 ? ImGuiTabItemFlags_SetSelected : 0;
        selectTab_ = -1; // one-shot
        if (ImGui::BeginTabItem("Basic", nullptr, bf)) {
            drawBasicPanel();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Advanced", nullptr, af)) {
            drawConnectionPanel();
            drawCbfPanel();
            drawActionsPanel();
            drawCodingPanel();
            drawWritePanel();
            drawLampPanel();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    // The confirm popup is opened at this (left-child) scope so a Write button in
    // either tab triggers the same modal; the buttons only set wantWriteConfirm_.
    if (wantWriteConfirm_) { wantWriteConfirm_ = false; ImGui::OpenPopup("Confirm coding write"); }
    drawWriteConfirmModal();
    if (wantLampConfirm_) { wantLampConfirm_ = false; ImGui::OpenPopup("Confirm lamp write"); }
    drawLampConfirmModal();
    ImGui::PopTextWrapPos();
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("right", ImVec2(0, 0), true);
    drawLogPanel();
    ImGui::EndChild();

    drawKeyModal();

    ImGui::End();
}
