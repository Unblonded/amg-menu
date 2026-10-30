#include "transport/Elm327.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <thread>
#include <chrono>
#include <cctype>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string Elm327::readUntilPrompt(int timeoutMs) {
    using namespace std::chrono;
    std::string acc;
    auto deadline = steady_clock::now() + milliseconds(timeoutMs);
    std::vector<uint8_t> buf;
    while (steady_clock::now() < deadline) {
        buf.clear();
        int n = port_.read(buf, 50);
        if (n > 0) {
            acc.append(reinterpret_cast<char*>(buf.data()), buf.size());
            if (acc.find('>') != std::string::npos) break;
        }
    }
    return acc;
}

void Elm327::drainInput() {
    std::vector<uint8_t> tmp;
    for (int i = 0; i < 50; ++i) {          // bounded: at most ~50 short reads
        tmp.clear();
        if (port_.read(tmp, 0) <= 0) break;
    }
}

std::string Elm327::at(const std::string& cmd, int timeoutMs, bool quiet) {
    std::lock_guard<std::recursive_mutex> lk(ioLock_);
    if (!port_.isOpen()) return {};
    drainInput();
    std::string line = cmd + "\r";
    port_.write(line);
    if (!quiet) Log::instance().tx("AT> " + cmd);
    std::string reply = readUntilPrompt(timeoutMs);
    if (quiet) return reply;
    // Tidy: drop CRs and the trailing prompt for the log.
    std::string tidy = reply;
    tidy.erase(std::remove(tidy.begin(), tidy.end(), '\r'), tidy.end());
    std::replace(tidy.begin(), tidy.end(), '\n', ' ');
    for (auto& c : tidy) if (c == '>') c = ' ';
    while (!tidy.empty() && tidy.back() == ' ') tidy.pop_back();
    if (!tidy.empty()) Log::instance().rx("AT< " + tidy);
    return reply;
}

bool Elm327::atOk(const std::string& cmd) {
    if (at(cmd).find("OK") != std::string::npos) return true;
    Log::instance().error("ELM327 refused " + cmd + " - not continuing.");
    return false;
}

bool Elm327::targetsCluster() const {
    char tx[8], rx[8];
    std::snprintf(tx, sizeof(tx), "%03X", kClusterTxId);
    std::snprintf(rx, sizeof(rx), "%03X", kClusterRxId);
    return cfg_.txHeader == tx && cfg_.rxFilter == rx;
}

std::optional<double> Elm327::parseVolts(const std::string& reply) {
    // Only "12.6V": a late reply must not be mistaken for a voltage.
    auto digit = reply.find_first_of("0123456789");
    if (digit == std::string::npos) return std::nullopt;
    char* end = nullptr;
    double v = std::strtod(reply.c_str() + digit, &end);
    if (*end != 'V' && *end != 'v') return std::nullopt;
    if (v <= 0.0 || v > 40.0) return std::nullopt;
    return v;
}

std::optional<double> Elm327::batteryVoltage() {
    std::lock_guard<std::recursive_mutex> lk(ioLock_);
    if (!port_.isOpen()) return std::nullopt;
    return parseVolts(at("ATRV", 1000, true));
}

bool Elm327::connect(const std::string& device, int baud, const Config& cfg) {
    std::lock_guard<std::recursive_mutex> lk(ioLock_);
    writesEnabled_ = false;   // every connection starts read-only
    cfg_ = cfg;
    if (!port_.open(device, baud)) return false;

    // Standard ELM327 bring-up for an 11-bit 500k chassis-CAN diagnostic link.
    // ATZ first: it also clears the adapter's "last command", which a bare CR
    // would otherwise repeat.
    at("ATZ", 2500);          // reset
    at("ATE0");               // echo off
    std::string v = at("ATI");
    if (v.find("ELM") == std::string::npos && v.find("OBD") == std::string::npos) {
        Log::instance().error("Adapter did not identify as an ELM327 - not continuing.");
        port_.close();
        return false;
    }
    // These must all take effect. If ATSH were refused the adapter would keep its
    // default header and send to every module on the bus, not just the cluster.
    if (!atOk("ATL0") ||      // linefeeds off
        !atOk("ATS0") ||      // spaces off
        !atOk("ATH1") ||      // headers on (so we can see source ids)
        !atOk("ATSP6") ||     // protocol 6: ISO 15765-4 CAN 11/500
        !atOk("ATCAF1") ||    // CAN auto-formatting (ELM does ISO-TP)
        !atOk("ATSH" + cfg_.txHeader) ||
        !atOk("ATCRA" + cfg_.rxFilter)) {
        port_.close();
        return false;
    }
    if (cfg_.useCanFlowControl) {
        at("ATCFC1");
        // Set flow control explicitly so it always goes to the cluster's request
        // id (FC: continue, block size 0, STmin 0) instead of an inferred one.
        at("ATFCSH" + cfg_.txHeader);
        at("ATFCSD300000");
        at("ATFCSM1");
    }
    // Supply voltage at the OBD port (pin 16). Reads don't change the cluster,
    // but a sagging battery can reset ECUs mid-session.
    double volts = parseVolts(at("ATRV")).value_or(0.0);
    if (volts > 1.0 && volts < 12.2) {
        char b[96];
        std::snprintf(b, sizeof(b), "Battery at %.1f V - connect a charger before reading.", volts);
        Log::instance().warn(b);
    }
    Log::instance().good("ELM327 adapter online.");
    return true;
}

void Elm327::disconnect() {
    std::lock_guard<std::recursive_mutex> lk(ioLock_);
    writesEnabled_ = false;
    if (port_.isOpen()) {
        at("ATPC", 500); // protocol close
        port_.close();
        Log::instance().info("Adapter disconnected.");
    }
}

std::vector<uint8_t> Elm327::parseHexResponse(const std::string& raw, const std::string& rxId) {
    // With ATH1 the ELM prints one CAN frame per line as "<3-hex id><PCI><data>",
    // PCI byte included, so ISO-TP is reassembled here: a single frame is a whole
    // message; a first frame gives the length and consecutive frames must follow
    // in sequence. If several messages arrive (e.g. 7F xx 78 and then the real
    // answer) the last complete one wins.
    std::vector<uint8_t> last, msg;
    std::string cur;
    size_t total = 0;
    int sn = 0;
    bool inMulti = false;
    auto flush = [&]() {
        if (cur.empty()) return;
        std::string packed;
        for (char c : cur) if (!std::isspace((unsigned char)c)) packed += c;
        cur.clear();
        if (packed.size() < 5) return;
        for (auto& c : packed) c = (char)std::toupper((unsigned char)c);
        if (packed.compare(0, 3, rxId) != 0) return;    // not the cluster's reply
        auto bytes = hexu::fromHex(packed.substr(3));   // drop the 11-bit id
        if (bytes.empty()) return;
        int pci = bytes[0] >> 4;
        if (pci == 0) {                                 // single frame
            size_t len = bytes[0] & 0x0F;
            if (len == 0 || len > bytes.size() - 1) return;
            last.assign(bytes.begin() + 1, bytes.begin() + 1 + len);
            inMulti = false;
        } else if (pci == 1 && bytes.size() >= 2) {     // first frame
            total = ((size_t)(bytes[0] & 0x0F) << 8) | bytes[1];
            msg.assign(bytes.begin() + 2, bytes.end());
            sn = 1;
            inMulti = true;
        } else if (pci == 2 && inMulti) {               // consecutive frame
            if ((bytes[0] & 0x0F) != sn) { inMulti = false; return; }
            msg.insert(msg.end(), bytes.begin() + 1, bytes.end());
            sn = (sn + 1) & 0x0F;
        }
        if (inMulti && msg.size() >= total) {
            msg.resize(total);
            last = msg;
            inMulti = false;
        }
    };
    for (char c : raw) {
        if (c == '\r' || c == '\n') { flush(); }
        else if (c == '>') { flush(); }
        else cur += c;
    }
    flush();
    return last;
}

std::vector<uint8_t> Elm327::request(const std::string& hexPdu, int timeoutMs) {
    std::lock_guard<std::recursive_mutex> lk(ioLock_);
    if (!port_.isOpen()) return {};
    auto pdu = hexu::fromHex(hexPdu);
    if (pdu.empty()) return {};
    if (!gate(pdu)) {
        char b[112];
        std::snprintf(b, sizeof(b),
                      "ELM327: SID 0x%02X refused at transport (not an allowed %s).",
                      pdu[0], writesEnabled_ ? "read or 0x1D0 coding write" : "read; writes are off");
        Log::instance().error(b);
        return {};
    }
    int to = timeoutMs > 0 ? timeoutMs : defaultTimeoutMs_;
    // Send the bytes the gate approved, not the caller's text: fromHex skips
    // whitespace, so the text could carry a CR and a second command.
    const std::string wire = hexu::toHex(pdu, false);
    auto bytes = exchange(wire, to);

    // 7F xx 78 = responsePending. The ELM returns to its prompt shortly after it
    // and drops the real answer that follows, so re-send the request with the
    // longest adapter wait instead. Never re-send a SecurityAccess key (27, even
    // subfunction): a repeat could count as a failed attempt and lock the cluster.
    // Never re-send a write either: the first may still be going into the EEPROM,
    // so report no answer and let the caller read back what actually happened.
    auto isPending = [](const std::vector<uint8_t>& r) {
        return r.size() >= 3 && r[0] == 0x7F && r[2] == 0x78;
    };
    bool isKeySend = pdu[0] == 0x27 && pdu.size() > 1 && (pdu[1] & 1) == 0;
    bool isWrite = pdu[0] == 0x3D;
    if (isPending(bytes) && !isKeySend && !isWrite) {
        at("ATAT0");                                  // adaptive timing off
        at("ATSTFF");                                 // max wait (~1 s per frame)
        for (int i = 0; i < kPendingRetries && isPending(bytes); ++i) {
            Log::instance().info("  7F .. 78 (pending) - re-sending with long timeout...");
            bytes = exchange(wire, std::max(to, 5000));
        }
        at("ATST32");                                 // back to defaults
        at("ATAT1");
    }
    if (isPending(bytes)) { Log::instance().warn("responsePending gave up."); return {}; }
    return bytes;
}

std::vector<uint8_t> Elm327::exchange(const std::string& hexPdu, int timeoutMs) {
    drainInput();
    std::string line = hexPdu + "\r";
    port_.write(line);
    Log::instance().tx("UDS> " + hexPdu);
    std::string raw = readUntilPrompt(timeoutMs);

    std::string up = raw;
    for (auto& c : up) c = std::toupper((unsigned char)c);
    bool adapterError = false;
    for (const char* e : {"NO DATA", "ERROR", "BUFFER FULL", "BUS BUSY", "STOPPED", "UNABLE",
                          "LV RESET", "ACT ALERT", "LP ALERT", "?"})
        if (up.find(e) != std::string::npos) adapterError = true;
    if (adapterError) {
        std::string tidy = raw;
        std::replace(tidy.begin(), tidy.end(), '\r', ' ');
        std::replace(tidy.begin(), tidy.end(), '\n', ' ');
        Log::instance().warn("Adapter: " + tidy);
        return {};
    }
    auto bytes = parseHexResponse(raw, cfg_.rxFilter);
    if (!bytes.empty()) Log::instance().rx("UDS< " + hexu::toHex(bytes));
    return bytes;
}
