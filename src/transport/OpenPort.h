#pragma once
#include "transport/ITransport.h"
#include "transport/SerialPort.h"
#include "transport/OpenPortParser.h"
#include <deque>
#include <string>
#include <vector>
#include <mutex>
#include <cstdint>

// Tactrix OpenPort 2.0 transport (native "ar" serial protocol over its FTDI/CDC
// link at 115200 8N1). Implements UDS-over-ISO-TP directly: opens CAN channel 5
// at 500 kbit/s, installs a receive filter on rxId, and frames requests as
// "att5 <len> 0\r\n" + raw CAN bytes.
//
// Always enforces a READ-ONLY service allowlist at the transport boundary
// (there is no switch to turn it off): only
// session control (subfn 1/3), ReadDTC/ReadData/ReadMemory, SecurityAccess and
// TesterPresent are allowed out. Any write service is refused before it reaches
// the wire — matching this tool's probe-only contract.
class OpenPort : public ITransport {
public:
    struct Config {
        int  txId     = 0x60A;    // physical request id to the IC204 (direct CAN)
        int  rxId     = 0x481;    // expected response id
        int  canBaud  = 500000;
    };

    bool open(const std::string& device, const Config& cfg);
    std::vector<uint8_t> request(const std::string& hexPdu, int timeoutMs = 3000) override;
    void disconnect() override;
    bool isConnected() const override { return port_.isOpen() && channelOpen_; }
    const char* name() const override { return "OpenPort 2.0"; }
    // "atr 16" -> "arr 16 <millivolts>". On USB power alone (not plugged into
    // the car) it reads about 0.1 V.
    std::optional<double> batteryVoltage() override;

private:
    // text command helpers
    void        sendLine(const std::string& cmd);
    std::string command(const std::string& cmd, const std::string& okPrefix, int timeoutMs = 2000);
    std::string commandWithData(const std::string& cmd, const std::vector<uint8_t>& data,
                                const std::string& okPrefix, int timeoutMs = 2000);
    std::string waitText(const std::string& okPrefix, int timeoutMs);

    // framing
    void                 sendFrame(const uint8_t* data8);
    void                 transmit(const std::vector<uint8_t>& data);
    bool                 waitFlowControl(int& bs, int& stmin);
    std::vector<uint8_t> receiveMessage(long long deadlineMs);
    std::vector<uint8_t> nextFrame(long long deadlineMs);
    void                 pumpOnce(int timeoutMs);
    void                 handlePacket(const OpenPortParser::Item& p);
    void                 drainRaw();

    SerialPort                       port_;
    OpenPortParser                   parser_{};
    std::deque<std::string>          textQ_;
    std::deque<std::vector<uint8_t>> frameQ_;
    uint8_t                          rbuf_[512];
    bool                             channelOpen_ = false;
    std::string                      filterId_;
    Config                           cfg_;
    int                              responseTimeoutMs_ = 3000;
    std::mutex                       ioLock_;
};
