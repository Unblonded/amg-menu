#include "transport/OpenPort.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <chrono>
#include <thread>
#include <algorithm>
#include <cstdio>

static long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static constexpr int kMaxFlowWaits = 10;

// ---------------------------------------------------------------- open/close

bool OpenPort::open(const std::string& device, const Config& cfg) {
    cfg_ = cfg;
    // reset any state left over from a previous connection
    parser_ = OpenPortParser{};
    textQ_.clear();
    frameQ_.clear();
    filterId_.clear();
    channelOpen_ = false;
    writesEnabled_ = false;   // every connection starts read-only
    if (!port_.open(device, 115200)) return false;

    Log::instance().info("OpenPort: bringing up link (read-only)...");
    // Flush any half-typed line in the adapter with a harmless command. Never
    // send a bare CR here: if the selected port is actually an ELM327, a bare CR
    // repeats its last command, which could be a write left by another app.
    port_.write("ati\r\n");
    sleepMs(50);
    drainRaw();

    std::string ver = command("ati", "ari");
    if (ver.empty()) {
        Log::instance().error("OpenPort did not answer 'ati' - is this an OpenPort 2.0? "
                              "(For an ELM327, choose ELM327 as the adapter.)");
        port_.close();
        return false;
    }
    Log::instance().good("OpenPort version: " + ver);

    if (command("ata", "aro").empty()) { Log::instance().error("OpenPort 'ata' -> 'aro' failed."); port_.close(); return false; }

    char ch[48];
    std::snprintf(ch, sizeof(ch), "ato5 0 %d 0", cfg_.canBaud);
    if (command(ch, "aro").empty()) { Log::instance().error("CAN channel open failed (ato5)."); port_.close(); return false; }
    channelOpen_ = true;

    // Filter: mask {00 00 07 FF} + pattern {00 00 (rx>>8)&7 (rx&FF)}.
    std::vector<uint8_t> f = {0x00, 0x00, 0x07, 0xFF,
                              0x00, 0x00,
                              (uint8_t)((cfg_.rxId >> 8) & 7),
                              (uint8_t)(cfg_.rxId & 0xFF)};
    std::string fr = commandWithData("atf5 1 0 4", f, "arf");
    if (fr.empty()) { Log::instance().error("CAN filter setup failed (atf5)."); disconnect(); return false; }
    // filter id follows the first space
    auto sp = fr.find(' ');
    filterId_ = (sp != std::string::npos) ? fr.substr(sp + 1) : "";
    while (!filterId_.empty() && (filterId_.back() == '\r' || filterId_.back() == ' ')) filterId_.pop_back();
    char msg[80];
    std::snprintf(msg, sizeof(msg), "Filter set on 0x%03X (id=%s)", cfg_.rxId,
                  filterId_.empty() ? "?" : filterId_.c_str());
    Log::instance().good(msg);

    // wake gateway / confirm the IC answers
    for (int i = 0; i < 3; ++i) {
        auto r = request("3E00", 1000);
        if (!r.empty()) { Log::instance().good("IC204 responds (gateway awake)."); return true; }
        if (i < 2) sleepMs(300);
    }
    Log::instance().warn("IC204 did not answer TesterPresent - check adapter/bus/segment.");
    return true; // link is up even if the wake probe was quiet
}

void OpenPort::disconnect() {
    std::lock_guard<std::mutex> lk(ioLock_);
    writesEnabled_ = false;
    if (!port_.isOpen()) return;
    try {
        if (channelOpen_) {
            if (!filterId_.empty()) sendLine("atk5 " + filterId_);
            sendLine("atc5");
            waitText("aro", 300);
        }
        sendLine("atz");
        sleepMs(50);
    } catch (...) {}
    channelOpen_ = false;
    port_.close();
    Log::instance().info("OpenPort disconnected.");
}

// ---------------------------------------------------------------- voltage

std::optional<double> OpenPort::batteryVoltage() {
    std::lock_guard<std::mutex> lk(ioLock_);
    if (!port_.isOpen()) return std::nullopt;
    port_.write("atr 16\r\n");          // read-only: atr reads a pin, atv (never sent) drives one
    std::string r = waitText("arr", 1000);
    unsigned pin = 0, mv = 0;
    if (r.empty() || std::sscanf(r.c_str(), "arr %u %u", &pin, &mv) != 2 || pin != 16)
        return std::nullopt;
    return mv / 1000.0;
}

// ---------------------------------------------------------------- text cmds

void OpenPort::sendLine(const std::string& cmd) {
    Log::instance().tx("OP< " + cmd);
    port_.write(cmd + "\r\n");
}

std::string OpenPort::command(const std::string& cmd, const std::string& okPrefix, int timeoutMs) {
    sendLine(cmd);
    return waitText(okPrefix, timeoutMs);
}

std::string OpenPort::commandWithData(const std::string& cmd, const std::vector<uint8_t>& data,
                                      const std::string& okPrefix, int timeoutMs) {
    Log::instance().tx("OP< " + cmd + " | " + hexu::toHex(data));
    std::string line = cmd + "\r\n";
    std::vector<uint8_t> out(line.begin(), line.end());
    out.insert(out.end(), data.begin(), data.end());
    port_.write(out.data(), out.size());
    return waitText(okPrefix, timeoutMs);
}

std::string OpenPort::waitText(const std::string& okPrefix, int timeoutMs) {
    long long deadline = nowMs() + timeoutMs;
    while (true) {
        if (!textQ_.empty()) {
            std::string s = textQ_.front(); textQ_.pop_front();
            if (s.rfind(okPrefix, 0) == 0) return s;
            if (s.rfind("are", 0) == 0) { Log::instance().warn("OpenPort error: " + s); return {}; }
        } else {
            long long rem = deadline - nowMs();
            if (rem <= 0) return {};
            pumpOnce((int)std::min<long long>(rem, 50));
        }
    }
}

// ---------------------------------------------------------------- framing

void OpenPort::sendFrame(const uint8_t* data8) {
    uint8_t frame[12];
    frame[0] = 0; frame[1] = 0;
    frame[2] = (uint8_t)((cfg_.txId >> 8) & 7);
    frame[3] = (uint8_t)(cfg_.txId & 0xFF);
    for (int i = 0; i < 8; ++i) frame[4 + i] = data8[i];
    char hdr[32];
    std::snprintf(hdr, sizeof(hdr), "att5 %d 0\r\n", 12);
    std::vector<uint8_t> out(hdr, hdr + std::char_traits<char>::length(hdr));
    out.insert(out.end(), frame, frame + 12);
    port_.write(out.data(), out.size());
}

void OpenPort::transmit(const std::vector<uint8_t>& data) {
    if (data.size() <= 7) {
        uint8_t f[8] = {0};
        f[0] = (uint8_t)data.size();
        for (size_t i = 0; i < data.size(); ++i) f[1 + i] = data[i];
        sendFrame(f);
        return;
    }
    // multi-frame (first + consecutive) — present for completeness; reads here
    // are short, but EEPROM identify responses can exceed a single frame.
    uint8_t ff[8] = {0};
    ff[0] = (uint8_t)(((data.size() >> 8) & 0x0F) | 0x10);
    ff[1] = (uint8_t)(data.size() & 0xFF);
    for (int i = 0; i < 6; ++i) ff[2 + i] = data[i];
    sendFrame(ff);
    int bs = 0, stmin = 0;
    if (!waitFlowControl(bs, stmin)) return;
    size_t idx = 6; int sn = 1, sent = 0;
    while (idx < data.size()) {
        uint8_t cf[8] = {0};
        cf[0] = (uint8_t)((sn & 0x0F) | 0x20);
        int n = (int)std::min<size_t>(7, data.size() - idx);
        for (int i = 0; i < n; ++i) cf[1 + i] = data[idx + i];
        idx += n;
        sendFrame(cf);
        sn = (sn + 1) & 0x0F;
        // ISO 15765-2: a reserved STmin means use the longest, not none at all.
        if (stmin > 0 && stmin <= 127) sleepMs(stmin);
        else if (stmin > 0xF9 || (stmin > 127 && stmin < 0xF1)) sleepMs(127);
        if (idx < data.size() && bs != 0 && ++sent == bs) {
            if (!waitFlowControl(bs, stmin)) return;
            sent = 0;
        }
    }
}

bool OpenPort::waitFlowControl(int& bs, int& stmin) {
    long long deadline = nowMs() + 1000;
    int waits = 0;
    while (true) {
        auto f = nextFrame(deadline);
        if (f.empty()) { Log::instance().error("No Flow Control (30) after FF."); return false; }
        int pci = f[0] & 0xFF;
        if (pci == 0x30) {
            bs    = f.size() > 1 ? f[1] : 0;
            stmin = f.size() > 2 ? f[2] : 0;
            return true;
        } else if (pci == 0x31) {        // wait
            if (++waits > kMaxFlowWaits) { Log::instance().error("Too many Flow Control waits."); return false; }
            deadline = nowMs() + 1000;
            continue;
        } else if (pci == 0x32) {
            Log::instance().error("ECU Flow Control overflow (32)."); return false;
        }
    }
}

std::vector<uint8_t> OpenPort::receiveMessage(long long deadlineMs) {
    while (true) {
        auto f = nextFrame(deadlineMs);
        if (f.empty()) return {};
        int b0 = f[0] & 0xFF;
        int typ = b0 & 0xF0;
        if (typ == 0x00) {                       // single frame
            int len = b0 & 0x0F;
            if (len == 0 || len > (int)f.size() - 1) continue;
            return std::vector<uint8_t>(f.begin() + 1, f.begin() + 1 + len);
        } else if (typ == 0x10) {                // first frame
            if (f.size() < 2) continue;
            int total = ((b0 & 0x0F) << 8) | (f[1] & 0xFF);
            std::vector<uint8_t> out(total);
            int got = std::min<int>((int)f.size() - 2, total);
            for (int i = 0; i < got; ++i) out[i] = f[2 + i];
            uint8_t fc[8] = {0x30, 0, 0, 0, 0, 0, 0, 0};
            sendFrame(fc);
            int sn = 1;
            long long frameDeadline = nowMs() + 5000;     // for the whole message
            while (got < total) {
                auto cf = nextFrame(std::min(frameDeadline, nowMs() + 1000));
                if (cf.empty()) { Log::instance().error("Missing consecutive frame."); return {}; }
                if ((cf[0] & 0xF0) != 0x20) continue;
                // a lost/duplicated frame would otherwise shift data silently
                if ((cf[0] & 0x0F) != sn) {
                    char b[64];
                    std::snprintf(b, sizeof(b), "ISO-TP sequence error (got %X, want %X).",
                                  cf[0] & 0x0F, sn);
                    Log::instance().error(b);
                    return {};
                }
                int got2 = std::min<int>((int)cf.size() - 1, total - got);
                for (int i = 0; i < got2; ++i) out[got + i] = cf[1 + i];
                got += got2;
                sn = (sn + 1) & 0x0F;
            }
            return out;
        }
        // 0x30 (stray FC) or other — ignore and keep reading
    }
}

std::vector<uint8_t> OpenPort::nextFrame(long long deadlineMs) {
    while (frameQ_.empty()) {
        long long rem = deadlineMs - nowMs();
        if (rem <= 0) return {};
        pumpOnce((int)std::max<long long>(1, std::min<long long>(rem, 20)));
    }
    auto f = frameQ_.front();
    frameQ_.pop_front();
    return f;
}

void OpenPort::pumpOnce(int timeoutMs) {
    std::vector<uint8_t> in;
    int n = port_.read(in, timeoutMs);
    if (n > 0) parser_.feed(in.data(), (int)in.size());
    while (true) {
        auto item = parser_.poll();
        if (item.kind == OpenPortParser::Item::Kind::None) return;
        if (item.kind == OpenPortParser::Item::Kind::Text) {
            if (item.line.rfind("aro", 0) != 0 && item.line.rfind("arr", 0) != 0)
                Log::instance().rx("OP> " + item.line);
            textQ_.push_back(item.line);
        } else {
            handlePacket(item);
        }
    }
}

void OpenPort::handlePacket(const OpenPortParser::Item& p) {
    if (p.channel != 5 || p.type != 0) return;
    const auto& pl = p.payload;
    if (pl.size() < 9) return;
    uint32_t id = ((uint32_t)pl[4] << 24) | ((uint32_t)pl[5] << 16) |
                  ((uint32_t)pl[6] << 8) | (uint32_t)pl[7];
    if ((id & 0x1FFFFFFF) != (uint32_t)cfg_.rxId) return;
    frameQ_.emplace_back(pl.begin() + 8, pl.end());
}

void OpenPort::drainRaw() {
    long long deadline = nowMs() + 100;
    std::vector<uint8_t> tmp;
    while (nowMs() < deadline) {
        tmp.clear();
        if (port_.read(tmp, 20) <= 0) break;
    }
}

// ---------------------------------------------------------------- request

std::vector<uint8_t> OpenPort::request(const std::string& hexPdu, int timeoutMs) {
    std::lock_guard<std::mutex> lk(ioLock_);
    auto pdu = hexu::fromHex(hexPdu);
    if (pdu.empty()) return {};

    if (!gate(pdu)) {
        char b[112];
        std::snprintf(b, sizeof(b),
                      "OpenPort: SID 0x%02X refused at transport (not an allowed %s).",
                      pdu[0], writesEnabled_ ? "read or 0x1D0 coding write" : "read; writes are off");
        Log::instance().error(b);
        return {};
    }

    int to = timeoutMs > 0 ? timeoutMs : responseTimeoutMs_;
    Log::instance().tx("UDS> " + hexu::toHex(pdu));

    // flush any stale frames, then send
    pumpOnce(1);
    frameQ_.clear();
    textQ_.clear();
    transmit(pdu);

    long long deadline = nowMs() + to;
    const int kPendingRetries = 12;
    int pending = 0;
    while (true) {
        auto resp = receiveMessage(deadline);
        if (resp.empty()) { Log::instance().warn("No response within timeout."); return {}; }
        // 7F xx 78 = responsePending -> keep waiting
        if (resp.size() >= 3 && resp[0] == 0x7F && resp[2] == 0x78) {
            if (++pending > kPendingRetries) { Log::instance().warn("responsePending gave up."); return {}; }
            Log::instance().info("  7F .. 78 (pending, extending)...");
            deadline = nowMs() + std::max(5000, to);
            continue;
        }
        Log::instance().rx("UDS< " + hexu::toHex(resp));
        return resp;
    }
}
