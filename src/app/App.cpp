#include "app/App.h"
#include "ui/Theme.h"
#include "ui/FileDialog.h"
#include "flow/ClusterVariants.h"
#include "flow/Ic204Coding.h"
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

App::App() {
    std::snprintf(backupDir_, sizeof(backupDir_), "%s/backups", exepath::dir().c_str());
    provider_ = std::make_unique<CallbackSeedKeyProvider>(
        [this](const SeedKeyRequest& r) { return onKeyRequest(r); });
    uds_.setSeedKeyProvider(provider_.get());
    devices_ = SerialPort::list();
    // Default target to the AIRMATIC 3-pot colour preset if present.
    const auto& t = variants::table();
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].label == "COLOR_3POT_AIR") { targetIdx_ = static_cast<int>(i); break; }
    Log::instance().info("amg-menu ready. Read-only by default; the 0x1D0 coding write is off until armed.");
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
    // Pasting a key takes longer than the cluster's ~5 s session timeout; keep
    // the diagnostic session alive meanwhile or it drops back to the default
    // session and the key is refused.
    while (!kx_.cv.wait_for(lk, std::chrono::seconds(2),
                            [this]{ return kx_.answered || kx_.cancelled; })) {
        lk.unlock();
        uds_.testerPresent();
        lk.lock();
    }
    kx_.pending = false;
    if (kx_.cancelled) return std::nullopt;
    return kx_.key;
}

bool App::unlockBoth() {
    const std::string& sw = identifiedSw_;
    uds_.enterExtendedSession();
    Log::instance().info("SecurityAccess level 9 (27 09)...");
    if (!uds_.securityAccess(0x09, 0x0A, 9, sw)) { Log::instance().error("Level 9 not opened - stopped."); return false; }
    Log::instance().info("SecurityAccess level 0D (27 0D)...");
    if (!uds_.securityAccess(0x0D, 0x0E, 13, sw)) { Log::instance().error("Level 0D not opened - stopped."); return false; }
    return true;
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

void App::startConnect() {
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
            if (op_.open(dev, cfg)) { active_ = &op_; uds_.setTransport(&op_); connected_.store(true); }
            else connected_.store(false);
        }, "Connect (OpenPort 2.0)");
    } else {
        Elm327::Config cfg;
        char b[8];
        std::snprintf(b, sizeof(b), "%03X", *tx); cfg.txHeader = b;
        std::snprintf(b, sizeof(b), "%03X", *rx); cfg.rxFilter = b;
        int baud = baud_;
        runOnWorker([this, dev, cfg, baud]() {
            if (elm_.connect(dev, baud, cfg)) { active_ = &elm_; uds_.setTransport(&elm_); connected_.store(true); }
            else connected_.store(false);
        }, "Connect (ELM327)");
    }
}

void App::startDisconnect() {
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

void App::startIdentify() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    runOnWorker([this]() {
        uds_.enterExtendedSession();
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
                identifiedSw_ = digits.substr(0, 10);
                char b[48]; std::snprintf(b, sizeof(b), "SW0 = %s (via 22 %04X)",
                                          identifiedSw_.c_str(), did);
                Log::instance().good(b);
                if (cbf_.loaded())
                    Log::instance().info(cbf_.hasIdentifier(identifiedSw_)
                        ? "  Matches an identifier in the loaded CBF."
                        : "  Not found among loaded CBF identifiers (informational).");
                return;
            }
        }
        Log::instance().warn("Could not identify a 10-digit SW0 from the usual DIDs.");
    }, "Identify SW");
}

void App::startBackup() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    runOnWorker([this]() {
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        progDone_.store(0); progTotal_.store(Ic204Backup::kEepromSize);
        auto dump = io.fullRead(
            [this](int d, int t){ progDone_.store(d); progTotal_.store(t); },
            cancel_);
        if (dump.empty()) { Log::instance().warn("Backup produced no data."); return; }
        try { fs::create_directories(backupDir_); } catch (...) {}
        std::string path = Ic204Backup::saveDump(dump, backupDir_, identifiedSw_);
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
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        auto bytes = io.readBytes(Ic204Backup::kCodingOff, 9);
        if (bytes.size() != 9) {
            Log::instance().error("Could not read the 9 bytes at 0x1D0.");
            return;
        }
        std::array<uint8_t, 9> arr{};
        std::copy(bytes.begin(), bytes.end(), arr.begin());
        try { fs::create_directories(dir); } catch (...) {}
        std::string path = Ic204Coding::saveOldBytes(arr, dir, swTag, "saved");
        if (path.empty()) { Log::instance().error("Failed to save the 9-byte backup."); return; }
        lastCodingBackupPath_ = path;
        Log::instance().info("Saved 0x1D0 (9 bytes): " + path);
    }, "Backup coding (0x1D0, 9 bytes)");
}

void App::startProbe() {
    if (!connected_.load()) { Log::instance().error("Not connected."); return; }
    if (!requireChecklist()) return;
    std::string target = variants::table()[targetIdx_].label;
    runOnWorker([this, target]() {
        Ic204Backup io(uds_);
        if (!openForReads(io)) return;
        CodingAnalyzer an(io);
        coding_ = an.probe(target);
    }, "Probe coding (0x1D0)");
}

void App::startWriteCoding() {
    // Preconditions are also enforced in the UI; re-checked here so the worker
    // never writes on a stale click.
    if (!connected_.load())      { Log::instance().error("Not connected."); return; }
    if (!requireChecklist())     return;
    if (!writeArmed_)            { Log::instance().error("Writing is not armed."); return; }
    if (lastBackupPath_.empty() && lastCodingBackupPath_.empty()) {
        Log::instance().error("Back up 0x1D0 (full EEPROM or the 9 bytes) before writing.");
        return;
    }
    if (!coding_.read)           { Log::instance().error("Probe 0x1D0 before writing."); return; }

    std::array<uint8_t, 9> target = writeTarget_;
    std::string label = writeTargetLabel_;
    std::string swTag = identifiedSw_;
    std::string dir   = backupDir_;
    Log::instance().info("Write target 0x1D0 = " +
                         hexu::toHex(std::vector<uint8_t>(target.begin(), target.end())) +
                         (label.empty() ? std::string() : "  (" + label + ")"));

    // Pick the key source for this write.
    bool autoKey = useAutoKey_;
    std::string exe = unlockExe_, db = unlockDb_;
    runOnWorker([this, target, swTag, dir, autoKey, exe, db]() {
        if (autoKey) {
            unlockProvider_ = std::make_unique<UnlockEcuProvider>(exe, db);
            uds_.setSeedKeyProvider(unlockProvider_.get());
        } else {
            uds_.setSeedKeyProvider(provider_.get());   // manual paste
        }
        struct Restore { UdsClient& u; CallbackSeedKeyProvider* p; ~Restore(){ u.setSeedKeyProvider(p); } }
            restore{uds_, provider_.get()};

        ITransport* t = active_.load();
        if (!t) { Log::instance().error("Write aborted: no active transport."); return; }
        if (!unlockBoth()) { Log::instance().error("Write aborted: cluster not unlocked."); return; }
        t->setWritesEnabled(true);
        struct Disarm { ITransport* t; ~Disarm(){ if (t) t->setWritesEnabled(false); } } disarm{t};

        Ic204Backup io(uds_);
        Ic204Coding coder(uds_, io);
        try { fs::create_directories(dir); } catch (...) {}
        lastWrite_ = coder.writeCoding(target, dir, swTag);
        haveWriteResult_ = true;
        uds_.enterDefaultSession();   // re-lock immediately after

        // refresh the on-screen coding view
        CodingAnalyzer an(io);
        coding_ = an.probe(variants::table()[targetIdx_].label);
    }, "Write AMG coding (0x1D0)");
}

void App::openRestoreDialog() {
    // Runs on the UI thread (blocks on the native dialog, like the CBF browse).
    auto picked = filedialog::openFile("Select a saved 0x1D0 backup (.bin)", "bin");
    if (!picked) return;  // cancelled / no dialog
    std::ifstream in(*picked, std::ios::binary);
    if (!in) { Log::instance().error("Could not open " + *picked); return; }
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
    if (buf.size() != 9) {
        Log::instance().error("Restore file must be exactly 9 bytes (got " +
                              std::to_string(buf.size()) + "): " + *picked);
        return;
    }
    std::copy(buf.begin(), buf.end(), writeTarget_.begin());
    std::string name = *picked;
    auto slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    writeTargetLabel_ = "restore from " + name;
    writeIsRestore_   = true;
    writeConfirm_[0]  = 0;
    ImGui::OpenPopup("Confirm coding write");
}

// ---------------------------------------------------------------- UI

static void sectionTitle(const char* s) {
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kAccent);
    ImGui::TextUnformatted(s);
    ImGui::PopStyleColor();
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 2));
}

void App::drawHeaderBar() {
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kAccent);
    ImGui::SetWindowFontScale(1.25f);
    ImGui::TextUnformatted("AMG-MENU");
    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextColored(theme::kMuted, "  IC204 EEPROM backup + coding probe");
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
                                  "Below 12.2 V: connect a charger before reading.");
        }
        ImGui::SameLine(0, 24);
        ImGui::TextColored(theme::kGood, "* connected");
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
    else if (!detecting && detectRan_ && !haveDevice)
        ImGui::TextColored(theme::kMuted, "  Plug the adapter in (pair it first if Bluetooth), "
                                          "then Re-detect - or set it under Manual settings.");

    ImGui::Dummy(ImVec2(0, 2));
    if (!connected_.load()) {
        ImGui::BeginDisabled(busy() || !haveDevice);
        if (ImGui::Button("Connect", ImVec2(120, 0))) startConnect();
        ImGui::EndDisabled();
    } else {
        if (ImGui::Button("Disconnect", ImVec2(120, 0))) startDisconnect();
        ImGui::SameLine();
        ImGui::BeginDisabled(busy() || !vehicleConfirmed_);
        if (ImGui::Button("Identify SW", ImVec2(120, 0))) startIdentify();
        ImGui::EndDisabled();
    }
    if (!busy() && !identifiedSw_.empty()) { // worker may be writing it while busy
        ImGui::SameLine();
        ImGui::TextColored(theme::kGood, "SW %s", identifiedSw_.c_str());
    }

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

void App::drawCbfPanel() {
    sectionTitle("CBF description file");
    ImGui::SetNextItemWidth(300);
    ImGui::InputTextWithHint("##cbf", "path to .cbf", cbfPath_, sizeof(cbfPath_));
    ImGui::SameLine();
    ImGui::BeginDisabled(busy());
    if (ImGui::Button("Browse...")) {
        if (auto path = filedialog::openFile("Choose a CBF description file", "cbf")) {
            std::snprintf(cbfPath_, sizeof(cbfPath_), "%s", path->c_str());
            cbf_.load(cbfPath_);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Load CBF")) { if (cbfPath_[0]) cbf_.load(cbfPath_); }
    ImGui::EndDisabled();

    if (cbf_.loaded()) {
        const auto& in = cbf_.info();
        ImGui::TextColored(theme::kMuted, "%s  -  %zu bytes,  %zu identifiers",
                           in.cbfName.c_str(), in.sizeBytes, in.identifiers.size());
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
    ImGui::Checkbox("Vehicle stationary, engine off, ignition on,\n"
                    "battery charger connected", &vehicleConfirmed_);
    ImGui::EndDisabled();
    ImGui::BeginDisabled(busy() || !connected_.load() || !vehicleConfirmed_);
    if (ImGui::Button("Full EEPROM backup", ImVec2(180, 34))) startBackup();
    ImGui::SameLine();
    if (ImGui::Button("Probe coding 0x1D0", ImVec2(180, 34))) startProbe();
    ImGui::EndDisabled();

    ImGui::SetNextItemWidth(250);
    ImGui::InputText("backup folder", backupDir_, sizeof(backupDir_));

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

void App::drawCodingPanel() {
    sectionTitle("Coding window  0x1D0");

    // Target preset selector.
    const auto& t = variants::table();
    ImGui::SetNextItemWidth(220);
    if (ImGui::BeginCombo("target preset", t[targetIdx_].label.c_str())) {
        for (int i = 0; i < (int)t.size(); ++i)
            if (ImGui::Selectable(t[i].label.c_str(), i == targetIdx_)) targetIdx_ = i;
        ImGui::EndCombo();
    }
    {
        const auto& tb = t[targetIdx_].bytes;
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
    if (ImGui::Button("Backup 0x1D0 (9 bytes)", ImVec2(200, 28))) startBackupCoding();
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

    // Preconditions. A write is allowed once a backup exists this session -
    // either the full EEPROM dump or at least the 9 coding bytes. Every write
    // also auto-saves the current bytes immediately before touching the cluster.
    bool haveBackup = !lastBackupPath_.empty() || !lastCodingBackupPath_.empty();
    bool probed     = coding_.read;
    bool recognized = probed && (coding_.stateLabel.rfind("UNRECOGNIZED", 0) != 0);
    auto req = [](bool ok, const char* label) {
        ImGui::TextColored(ok ? theme::kGood : theme::kWarn, ok ? "[x] %s" : "[ ] %s", label);
    };
    ImGui::Dummy(ImVec2(0, 2));
    req(connected_.load(), "connected");
    req(vehicleConfirmed_, "vehicle checklist ticked");
    req(haveBackup, "0x1D0 backed up this session (full EEPROM or the 9 bytes)");
    req(probed, "0x1D0 probed");
    if (probed) req(recognized, "current 0x1D0 is recognized (FF or a known preset)");

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::Checkbox("Use UnlockECU console for the key", &useAutoKey_);
    if (useAutoKey_) {
        ImGui::SetNextItemWidth(320);
        ImGui::InputTextWithHint("##uexe", "path to consoleunlockecu", unlockExe_, sizeof(unlockExe_));
        ImGui::SetNextItemWidth(320);
        ImGui::InputTextWithHint("##udb", "path to UnlockECU db.json", unlockDb_, sizeof(unlockDb_));
    } else {
        ImGui::TextColored(theme::kMuted, "Manual: the seed will be shown; paste the key yourself.");
    }

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::Checkbox("Arm writing (10-char gate below)", &writeArmed_);

    const auto& tgt = variants::table()[targetIdx_];
    bool canWrite = !busy() && writeArmed_ && connected_.load() && vehicleConfirmed_ &&
                    haveBackup && probed && recognized;
    ImGui::BeginDisabled(!canWrite);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::kError);
    if (ImGui::Button("Write preset 0x1D0...", ImVec2(200, 30))) {
        writeTarget_      = tgt.bytes;
        writeTargetLabel_ = tgt.label;
        writeIsRestore_   = false;
        writeConfirm_[0]  = 0;
        ImGui::OpenPopup("Confirm coding write");
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    // Restore writes bytes loaded from a saved file, through the same gated path.
    if (ImGui::Button("Restore 0x1D0 from file...", ImVec2(220, 30))) openRestoreDialog();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextColored(theme::kMuted, "preset: %s", tgt.label.c_str());

    drawWriteConfirmModal();

    if (haveWriteResult_ && !busy()) {
        ImGui::Dummy(ImVec2(0, 4));
        using S = Ic204Coding::Result::Status;
        ImVec4 c = lastWrite_.ok() ? theme::kGood
                 : (lastWrite_.status == S::VerifyFailedNotRestored ? theme::kError : theme::kWarn);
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
    ImGui::Dummy(ImVec2(0, 2));
    ImGui::Text("0x1D0 now : %s", cur.c_str());
    ImGui::Text("will write: %s", to.c_str());
    if (!writeTargetLabel_.empty())
        ImGui::TextColored(theme::kMuted, "            %s", writeTargetLabel_.c_str());
    float v = batteryV_.load();
    if (v >= 0.0f && v < 12.2f)
        ImGui::TextColored(theme::kWarn, "Battery %.2f V - a charger is strongly advised.", v);
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextUnformatted("Type WRITE to confirm:");
    ImGui::SetNextItemWidth(120);
    ImGui::InputText("##wc", writeConfirm_, sizeof(writeConfirm_));

    bool typed = std::string(writeConfirm_) == "WRITE";
    ImGui::BeginDisabled(!typed);
    ImGui::PushStyleColor(ImGuiCol_Button, theme::kError);
    if (ImGui::Button("Write now", ImVec2(130, 0))) {
        writeConfirm_[0] = 0;
        ImGui::CloseCurrentPopup();
        startWriteCoding();
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(110, 0))) { writeConfirm_[0] = 0; ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
}

void App::drawLogPanel() {
    sectionTitle("Log");
    if (ImGui::Button("Clear log")) Log::instance().clear();
    ImGui::SameLine();
    static bool autoscroll = true;
    ImGui::Checkbox("auto-scroll", &autoscroll);

    ImGui::BeginChild("logscroll", ImVec2(0, 0), true,
                      ImGuiWindowFlags_HorizontalScrollbar);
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
        ImGui::TextUnformatted((std::string(tag) + e.text).c_str());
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
        if (ImGui::Button("Abort unlock", ImVec2(130, 0))) {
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

    ImGui::BeginChild("left", ImVec2(leftW, 0), false);
    drawConnectionPanel();
    drawCbfPanel();
    drawActionsPanel();
    drawCodingPanel();
    drawWritePanel();
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("right", ImVec2(0, 0), false);
    drawLogPanel();
    ImGui::EndChild();

    drawKeyModal();

    ImGui::End();
}
