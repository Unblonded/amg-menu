#include "transport/Elm327.h"
#include "util/Log.h"
#include "util/Hex.h"
#include <thread>
#include <chrono>
#include <cctype>
#include <algorithm>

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

std::string Elm327::at(const std::string& cmd, int timeoutMs) {
    if (!port_.isOpen()) return {};
    std::string line = cmd + "\r";
    port_.write(line);
    Log::instance().tx("AT> " + cmd);
    std::string reply = readUntilPrompt(timeoutMs);
    // Tidy: drop CRs and the trailing prompt for the log.
    std::string tidy = reply;
    tidy.erase(std::remove(tidy.begin(), tidy.end(), '\r'), tidy.end());
    std::replace(tidy.begin(), tidy.end(), '\n', ' ');
    for (auto& c : tidy) if (c == '>') c = ' ';
    while (!tidy.empty() && tidy.back() == ' ') tidy.pop_back();
    if (!tidy.empty()) Log::instance().rx("AT< " + tidy);
    return reply;
}

bool Elm327::connect(const std::string& device, int baud, const Config& cfg) {
    cfg_ = cfg;
    if (!port_.open(device, baud)) return false;

    // Standard ELM327 bring-up for an 11-bit 500k chassis-CAN diagnostic link.
    at("ATZ", 2500);          // reset
    at("ATE0");               // echo off
    at("ATL0");               // linefeeds off
    at("ATS0");               // spaces off
    at("ATH1");               // headers on (so we can see source ids)
    at("ATSP6");              // protocol 6: ISO 15765-4 CAN 11/500
    at("ATCAF1");             // CAN auto-formatting (ELM does ISO-TP)
    at("ATSH" + cfg_.txHeader);
    at("ATCRA" + cfg_.rxFilter);
    if (cfg_.useCanFlowControl) at("ATCFC1");
    std::string v = at("ATI");
    if (v.find("ELM") == std::string::npos && v.find("OBD") == std::string::npos) {
        Log::instance().warn("Adapter did not identify as ELM327 — continuing anyway.");
    } else {
        Log::instance().good("ELM327 adapter online.");
    }
    return true;
}

void Elm327::disconnect() {
    if (port_.isOpen()) {
        at("ATPC", 500); // protocol close
        port_.close();
        Log::instance().info("Adapter disconnected.");
    }
}

std::vector<uint8_t> Elm327::parseHexResponse(const std::string& raw) {
    // Each response line looks like: "<id> <hexbytes...>" when headers are on.
    // With ATCAF1 the ELM assembles multi-frame payloads and prints the full
    // service response. We concatenate hex digits from data lines, dropping the
    // CAN id prefix if present, and ignore status tokens.
    std::vector<uint8_t> best;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty()) return;
        // Strip a leading 3-hex-digit CAN id (headers on, 11-bit) if present.
        std::string line = cur;
        cur.clear();
        // Remove whitespace.
        std::string packed;
        for (char c : line) if (!std::isspace((unsigned char)c)) packed += c;
        if (packed.size() >= 3) {
            // Heuristic: with ATH1 the first 3 nibbles are the id.
            std::string idless = packed.substr(3);
            auto bytes = hexu::fromHex(idless);
            if (!bytes.empty() && bytes.size() > best.size()) best = bytes;
        }
    };
    for (char c : raw) {
        if (c == '\r' || c == '\n') { flush(); }
        else if (c == '>') { flush(); }
        else cur += c;
    }
    flush();
    return best;
}

std::vector<uint8_t> Elm327::request(const std::string& hexPdu, int timeoutMs) {
    if (!port_.isOpen()) return {};
    int to = timeoutMs > 0 ? timeoutMs : defaultTimeoutMs_;
    std::string line = hexPdu + "\r";
    port_.write(line);
    Log::instance().tx("UDS> " + hexPdu);
    std::string raw = readUntilPrompt(to);

    std::string up = raw;
    for (auto& c : up) c = std::toupper((unsigned char)c);
    if (up.find("NO DATA") != std::string::npos ||
        up.find("CAN ERROR") != std::string::npos ||
        up.find("BUFFER FULL") != std::string::npos ||
        up.find("?") != std::string::npos) {
        std::string tidy = raw;
        std::replace(tidy.begin(), tidy.end(), '\r', ' ');
        std::replace(tidy.begin(), tidy.end(), '\n', ' ');
        Log::instance().warn("Adapter: " + tidy);
        return {};
    }
    auto bytes = parseHexResponse(raw);
    if (!bytes.empty()) Log::instance().rx("UDS< " + hexu::toHex(bytes));
    return bytes;
}
