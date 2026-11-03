// Safety tests: what reaches the wire, and what the write flow does when the
// cluster or the bus misbehaves. Runs against a simulated cluster and simulated
// adapters (over a pty), so it needs no car.
#include "flow/ClusterVariants.h"
#include "flow/Ic204Backup.h"
#include "flow/Ic204Coding.h"
#include "flow/Ic204Lamp.h"
#include "flow/OriginalBytes.h"
#include "flow/WriteGate.h"
#include "transport/Elm327.h"
#include "transport/OpenPort.h"
#include "uds/UdsClient.h"
#include "uds/UnlockEcuProvider.h"
#include "util/ExePath.h"
#include "util/Hex.h"
#include "util/SafeFile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using Bytes9 = std::array<uint8_t, 9>;
using S      = Ic204Coding::Result::Status;

static int g_failed = 0, g_checks = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failed; \
    std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const Bytes9 kOff     = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
static const Bytes9 kMono    = {0x60,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
static const Bytes9 k3Pot    = {0x40,0xE3,0x0A,0x64,0x78,0x40,0xA0,0xE0,0x00};
static const Bytes9 kGarbage = {0xDE,0xAD,0xBE,0xEF,0x00,0x11,0x22,0x33,0x44};
static const Bytes9 kFactory = {0x12,0x34,0x56,0x78,0x9A,0xBC,0xDE,0xF0,0x01};  // not in the table

using Bytes10 = std::array<uint8_t, 10>;

static std::vector<uint8_t> pdu(const char* hex) { return hexu::fromHex(hex); }
static std::vector<uint8_t> writePdu(const Bytes9& v, uint32_t addr = ITransport::kCodingWriteAddr) {
    std::vector<uint8_t> p = {0x3D, 0x14, (uint8_t)(addr >> 24), (uint8_t)(addr >> 16),
                              (uint8_t)(addr >> 8), (uint8_t)addr, 9};
    p.insert(p.end(), v.begin(), v.end());
    return p;
}
static std::vector<uint8_t> writeLampPdu(const Bytes10& v, uint32_t addr = ITransport::kLampWriteAddr) {
    std::vector<uint8_t> p = {0x3D, 0x14, (uint8_t)(addr >> 24), (uint8_t)(addr >> 16),
                              (uint8_t)(addr >> 8), (uint8_t)addr, 10};
    p.insert(p.end(), v.begin(), v.end());
    return p;
}

static std::string freshDir() {
    std::string t = (fs::temp_directory_path() / "amg-safety-XXXXXX").string();
    return ::mkdtemp(t.data()) ? t : std::string();
}

// ---------------------------------------------------------------- fake cluster

class FakeCluster : public ITransport {
public:
    enum class Write {
        Normal,          // applied, 7D
        Rejected,        // not applied, 7F 3D 31
        LostNotApplied,  // not applied, no answer
        LostApplied,     // applied, but the answer never arrives
        AckNotApplied,   // 7D, but nothing changed
        TornOnce,        // first write corrupts, later ones work
        TornAlways,      // every write corrupts
        BusDies,         // applied, then nothing answers at all
        LateApplied,     // no answer, and old bytes served for a while before it lands
        TornThenDead,    // corrupts; the restore lands, then nothing answers
    };
    Write write = Write::Normal;
    std::vector<uint8_t> mem;
    std::vector<std::vector<uint8_t>> wire;      // everything that passed the gate
    int writes = 0, transientReadFails = 0, lateReads = 0, resets = 0, bootReads = 0, resetsAsked = 0;
    int nearFailsAfterWrite = 0, nearFailsLeft = 0;
    bool refuseReset = false, silentReset = false, loseOnReset = false;
    bool clobberNeighbour = false, flappingReads = false, cluster = true;

    explicit FakeCluster(const Bytes9& coding = kOff) : mem(16384, 0xFF) {
        mem[0x1C0] = 0x09;
        set(coding);
    }
    void set(const Bytes9& v) { std::copy(v.begin(), v.end(), mem.begin() + 0x1D0); }
    Bytes9 coding() const {
        Bytes9 b{};
        std::copy(mem.begin() + 0x1D0, mem.begin() + 0x1D9, b.begin());
        return b;
    }

    std::vector<uint8_t> request(const std::string& hex, int) override {
        auto p = hexu::fromHex(hex);
        if (!p.empty() && p[0] == 0x11) ++resetsAsked;       // even if the gate says no
        if (!gate(p)) return {};
        wire.push_back(p);
        if (dead_) return {};
        if (p[0] == 0x23) return read(p);
        if (p[0] == 0x3D) return applyWrite(p);
        if (p[0] == 0x10) return {0x50, p[1]};
        if (p[0] == 0x11) {
            if (refuseReset) return {0x7F, 0x11, 0x22};
            ++resets;
            transientReadFails = bootReads;
            if (loseOnReset) set(kOff);
            if (silentReset) return {};
            return {0x51, 0x01};
        }
        return {};
    }
    bool isConnected() const override { return true; }
    void disconnect() override {}
    const char* name() const override { return "fake"; }
    std::optional<double> batteryVoltage() override { return 13.1; }
    bool targetsCluster() const override { return cluster; }

private:
    bool dead_ = false;
    int  flip_ = 0, lateLeft_ = 0;
    Bytes9 late_{};

    std::vector<uint8_t> read(const std::vector<uint8_t>& p) {
        if (lateLeft_ > 0 && --lateLeft_ == 0) set(late_);
        if (transientReadFails > 0) { --transientReadFails; return {0x7F, 0x23, 0x22}; }
        uint32_t off = (((uint32_t)p[4] << 8) | p[5]);
        if (off == 0x1D9 && nearFailsLeft > 0) { --nearFailsLeft; return {0x7F, 0x23, 0x22}; }
        std::vector<uint8_t> out = {0x63};
        out.insert(out.end(), mem.begin() + off, mem.begin() + off + p[6]);
        if (flappingReads && off == 0x1D0) out[1] ^= (uint8_t)(flip_++ & 1);
        return out;
    }
    std::vector<uint8_t> applyWrite(const std::vector<uint8_t>& p) {
        ++writes;
        nearFailsLeft = nearFailsAfterWrite;
        // Apply the payload at the PDU's own offset, so both the 9-byte coding
        // window (0x1D0) and the 10-byte lamp window (0x0260) land correctly.
        uint32_t off = (((uint32_t)p[4] << 8) | p[5]);
        std::vector<uint8_t> data(p.begin() + 7, p.end());
        auto applyAt = [&] { std::copy(data.begin(), data.end(), mem.begin() + off); };
        Bytes9 v{};  // the torn-write corruption modes are coding-window (0x1D0) specific
        std::copy(data.begin(), data.begin() + std::min<size_t>(9, data.size()), v.begin());
        switch (write) {
            case Write::Rejected:       return {0x7F, 0x3D, 0x31};
            case Write::LostNotApplied: return {};
            case Write::AckNotApplied:  break;
            case Write::LostApplied:    applyAt(); return {};
            case Write::BusDies:        applyAt(); dead_ = true; return {};
            case Write::LateApplied:    late_ = v; lateLeft_ = lateReads; return {};
            case Write::TornThenDead:
                if (writes == 1) { set(kGarbage); return {0x7D}; }
                applyAt();
                dead_ = true;
                return {};
            case Write::TornOnce:
                if (writes == 1) { set(kGarbage); return {0x7D}; }
                applyAt();
                break;
            case Write::TornAlways:     set(kGarbage); break;
            case Write::Normal:         applyAt(); break;
        }
        if (clobberNeighbour) mem[0x1DA] = 0x12;
        return {0x7D};
    }
};

struct Rig {
    FakeCluster fake;
    UdsClient   uds;
    Ic204Backup io{uds};
    Ic204Coding coder{uds, io};
    std::string dir = freshDir();
    explicit Rig(const Bytes9& coding = kOff) : fake(coding) {
        uds.setTransport(&fake);
        fake.setWritesEnabled(true);
    }
    Ic204Coding::Result write(const Bytes9& target, bool restore = false) {
        Ic204Coding::Request r;
        r.target                   = target;
        r.expectedCurrent          = fake.coding();
        r.allowUnrecognizedCurrent = restore;
        r.dir                      = dir;
        r.swTag                    = "2049022903";
        r.settleMs                 = 0;
        r.restartWaitMs            = 0;
        return coder.writeCoding(r);
    }
    std::string journal() const {
        std::ifstream f(dir + "/ic204_write_journal.log");
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    int wireWrites() const {
        int n = 0;
        for (const auto& p : fake.wire) if (p[0] == 0x3D) ++n;
        return n;
    }
};

// Drives the lamp flow against the fake cluster. The 10-byte window lives at
// 0x0260; byte 9 (0x0269) is the selector. The flow itself arms the wire gate.
struct LampRig {
    FakeCluster              fake;
    UdsClient                uds;
    Ic204Backup              io{uds};
    Ic204Lamp                lamp{uds, io};
    std::string              dir = freshDir();
    Bytes10                  start;
    explicit LampRig(const Bytes10& s) : start(s) {
        std::copy(s.begin(), s.end(), fake.mem.begin() + 0x260);
        uds.setTransport(&fake);
        fake.setWritesEnabled(true);
    }
    Bytes10 lampMem() const {
        Bytes10 b{};
        std::copy(fake.mem.begin() + 0x260, fake.mem.begin() + 0x26A, b.begin());
        return b;
    }
    Ic204Lamp::Result write(uint8_t sel, const Bytes10* expected = nullptr) {
        Ic204Lamp::Request r;
        r.selector        = sel;
        r.expectedCurrent = expected ? *expected : start;
        r.dir             = dir;
        r.swTag           = "2049022903";
        r.settleMs        = 0;
        r.restartWaitMs   = 0;
        return lamp.writeLamp(r);
    }
    int wireWrites() const {
        int n = 0;
        for (const auto& p : fake.wire) if (p[0] == 0x3D) ++n;
        return n;
    }
};

// ---------------------------------------------------------------- wire gate

static void testWireGate() {
    FakeCluster t;
    auto allowed = [&](const std::vector<uint8_t>& p) { return ITransport::isAllowedReadOnly(p); };

    // the reads this tool really sends
    for (const char* ok : {"1001", "1003", "22F121", "2314100001C010", "2314100001D009",
                           "23141000000010", "23141000 3FF0 10", "2709", "270D", "3E00",
                           "270A0102030405060708", "270E0102030405060708"})
        CHECK(allowed(pdu(ok)));

    // dangerous or simply unused services never pass, armed or not
    t.setWritesEnabled(true);
    for (const char* no : {"1101", "1103", "1002", "1041", "2EF19001", "3101FF00", "3401", "3601",
                           "37", "1401", "14FFFFFF", "2803", "85", "8501", "3E80", "1902", "1A90",
                           "2101", "", "10", "1001FF", "22F1", "2709FF", "2701", "2703", "2702",
                           "2314000000000", "23141000400001", "23141000 3FFF 10", "23141000 0000 00",
                           "23240000100001", "2314FFFFFFFF10"}) {
        auto p = pdu(no);
        CHECK(!t.gate(p));
    }

    // the one write: exact window, known value, writes on
    CHECK(ITransport::isAllowedCodingWrite(writePdu(k3Pot)));
    CHECK(ITransport::isAllowedCodingWrite(writePdu(kOff)));
    CHECK(!ITransport::isAllowedCodingWrite(writePdu(kGarbage)));
    CHECK(!ITransport::isAllowedCodingWrite(writePdu(k3Pot, 0x100001D1)));
    CHECK(!ITransport::isAllowedCodingWrite(writePdu(k3Pot, 0x100001C0)));
    CHECK(!ITransport::isAllowedCodingWrite(writePdu(k3Pot, 0x000001D0)));
    auto shortLen = writePdu(k3Pot); shortLen[6] = 8;
    CHECK(!ITransport::isAllowedCodingWrite(shortLen));
    auto oneLess = writePdu(k3Pot); oneLess.pop_back();
    CHECK(!ITransport::isAllowedCodingWrite(oneLess));
    auto oneMore = writePdu(k3Pot); oneMore.push_back(0xFF);
    CHECK(!ITransport::isAllowedCodingWrite(oneMore));
    auto badAlfid = writePdu(k3Pot); badAlfid[1] = 0x24;
    CHECK(!ITransport::isAllowedCodingWrite(badAlfid));

    FakeCluster off;
    CHECK(!off.gate(writePdu(k3Pot)));                 // default: writes off

    FakeCluster other;
    other.cluster = false;
    other.setWritesEnabled(true);
    CHECK(!other.gate(writePdu(k3Pot)));               // CAN ids aren't the cluster's

    FakeCluster budget;
    budget.setWritesEnabled(true);
    for (int i = 0; i < ITransport::kWriteBudget; ++i) CHECK(budget.gate(writePdu(k3Pot)));
    CHECK(!budget.gate(writePdu(k3Pot)));              // spent
    CHECK(budget.gate(pdu("3E00")));                   // reads carry on
    FakeCluster elsewhere;
    elsewhere.cluster = false;
    CHECK(elsewhere.gate(pdu("22F121")));              // other ids may be read
    CHECK(!elsewhere.gate(pdu("2709")));               // but never asked to unlock
    CHECK(!elsewhere.gate(pdu("270A0102030405060708")));
    struct NoWrites : FakeCluster { bool supportsWrite() const override { return false; } } noWrites;
    noWrites.setWritesEnabled(true);
    CHECK(!noWrites.gate(writePdu(k3Pot)));            // adapter can't be trusted with it
    budget.setWritesEnabled(false);
    CHECK(!budget.gate(writePdu(k3Pot)));
}

// ---------------------------------------------------------------- lamp gate

// A plausible 10-byte lamp window; byte 9 is the selector (stock 0x20 here).
static const Bytes10 kLampStock = {0xFF,0xFF,0xFF,0xFF,0xFF,0x28,0xFF,0xFF,0x30,0x20};

static void testLampGate() {
    Bytes10 fix = kLampStock; fix[9] = 0x60;   // preheat-lamp fix

    // only the four vetted selectors are accepted by the flow's allowlist
    for (uint8_t b : {0x12, 0x20, 0x60, 0x82}) CHECK(ITransport::isAllowedLampSelector(b));
    for (uint8_t b : {0x00, 0x10, 0x62, 0x63, 0x80, 0x81, 0xFF}) CHECK(!ITransport::isAllowedLampSelector(b));

    // the lamp write shape: exactly 0x0260, length 10
    CHECK(ITransport::isLampWriteShape(writeLampPdu(fix)));
    CHECK(!ITransport::isLampWriteShape(writeLampPdu(fix, 0x10000261)));  // wrong address
    CHECK(!ITransport::isLampWriteShape(writeLampPdu(fix, 0x00000260)));  // missing base
    { auto p = writeLampPdu(fix); p.pop_back(); CHECK(!ITransport::isLampWriteShape(p)); }   // 9 bytes
    { auto p = writeLampPdu(fix); p.push_back(0xFF); CHECK(!ITransport::isLampWriteShape(p)); } // 11 bytes
    { auto p = writeLampPdu(fix); p[6] = 9; CHECK(!ITransport::isLampWriteShape(p)); }        // len byte lies
    CHECK(!ITransport::isLampWriteShape(writePdu(k3Pot)));  // the coding write is a different shape

    // a lamp write only ever passes as an exactly-armed value, once, writes on
    { FakeCluster t; t.setWritesEnabled(true);
      CHECK(!t.gate(writeLampPdu(fix)));            // not armed
      t.allowLampValueOnce(fix);
      CHECK(t.gate(writeLampPdu(fix)));             // armed, exact
      CHECK(!t.gate(writeLampPdu(fix))); }          // the arm is one-shot

    // a different value than the one armed is refused, and spends the arm
    { FakeCluster t; t.setWritesEnabled(true);
      t.allowLampValueOnce(fix);
      CHECK(!t.gate(writeLampPdu(kLampStock)));
      CHECK(!t.gate(writeLampPdu(fix))); }

    // writes off: even an armed value is refused
    { FakeCluster t; t.allowLampValueOnce(fix); CHECK(!t.gate(writeLampPdu(fix))); }

    // never to any other address, even armed
    { FakeCluster t; t.setWritesEnabled(true);
      t.allowLampValueOnce(fix);
      CHECK(!t.gate(writeLampPdu(fix, 0x10000261))); }

    // must be the cluster, and an adapter that can't do a proper write isn't trusted
    { FakeCluster t; t.cluster = false; t.setWritesEnabled(true);
      t.allowLampValueOnce(fix); CHECK(!t.gate(writeLampPdu(fix))); }
    { struct NoW : FakeCluster { bool supportsWrite() const override { return false; } } t;
      t.setWritesEnabled(true); t.allowLampValueOnce(fix); CHECK(!t.gate(writeLampPdu(fix))); }

    // turning writing off clears the arm
    { FakeCluster t; t.setWritesEnabled(true); t.allowLampValueOnce(fix);
      t.setWritesEnabled(false); t.setWritesEnabled(true);
      CHECK(!t.gate(writeLampPdu(fix))); }

    // coding and lamp arms are independent: neither opens the other's window
    { FakeCluster t; t.setWritesEnabled(true);
      t.allowExactValueOnce(kFactory);            // a coding arm
      CHECK(!t.gate(writeLampPdu(fix))); }        // doesn't allow a lamp write
    { FakeCluster t; t.setWritesEnabled(true);
      t.allowLampValueOnce(fix);                  // a lamp arm
      CHECK(!t.gate(writePdu(kFactory))); }       // doesn't allow an unrecognized coding write

    // lamp writes share the same small budget
    { FakeCluster t; t.setWritesEnabled(true);
      for (int i = 0; i < ITransport::kWriteBudget; ++i) {
          t.allowLampValueOnce(fix); CHECK(t.gate(writeLampPdu(fix)));
      }
      t.allowLampValueOnce(fix); CHECK(!t.gate(writeLampPdu(fix))); }   // spent
}

// ---------------------------------------------------------------- lamp flow

static void testLampFlow() {
    using LS = Ic204Lamp::Result::Status;

    // happy path: only byte 9 changes, the rest is preserved, a restart is sent
    { LampRig r(kLampStock);
      auto res = r.write(0x60);
      CHECK(res.status == LS::Ok);
      Bytes10 want = kLampStock; want[9] = 0x60;
      CHECK(r.lampMem() == want);
      for (int i = 0; i < 9; ++i) CHECK(r.lampMem()[i] == kLampStock[i]);  // bytes 0-8 untouched
      CHECK(res.resetSent);
      CHECK(r.wireWrites() == 1);
      CHECK(!res.oldBytesPath.empty()); }

    // already that selector: nothing written
    { LampRig r(kLampStock);
      CHECK(r.write(0x20).status == LS::NothingToDo);
      CHECK(r.wireWrites() == 0); }

    // an un-vetted selector is refused before anything is read or written
    { LampRig r(kLampStock);
      CHECK(r.write(0x63).status == LS::AbortedBadSelector);
      CHECK(r.lampMem() == kLampStock);
      CHECK(r.wireWrites() == 0); }

    // the window changed since the operator confirmed: refuse, write nothing
    { LampRig r(kLampStock);
      Bytes10 stale = kLampStock; stale[0] = 0x00;    // confirmed over different bytes
      CHECK(r.write(0x60, &stale).status == LS::AbortedChanged);
      CHECK(r.lampMem() == kLampStock);
      CHECK(r.wireWrites() == 0); }

    // the cluster rejects the write: reported as failed, window unchanged
    { LampRig r(kLampStock);
      r.fake.write = FakeCluster::Write::Rejected;
      CHECK(r.write(0x60).status == LS::WriteFailed);
      CHECK(r.lampMem() == kLampStock); }

    // signature missing: refuse to write
    { LampRig r(kLampStock);
      r.fake.mem[0x1C0] = 0x00;
      CHECK(r.write(0x60).status == LS::AbortedSignature);
      CHECK(r.lampMem() == kLampStock);
      CHECK(r.wireWrites() == 0); }
}

// ---------------------------------------------------------------- write flow

static void testWriteHappyPath() {
    Rig r;
    auto res = r.write(k3Pot);
    CHECK(res.status == S::Ok);
    CHECK(r.fake.coding() == k3Pot);
    CHECK(r.wireWrites() == 1);
    std::ifstream f(res.oldBytesPath, std::ios::binary);
    std::vector<char> saved((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(saved.size() == 9 && std::equal(kOff.begin(), kOff.end(), saved.begin(),
                                          [](uint8_t a, char b) { return a == (uint8_t)b; }));
    CHECK(res.oldBytesPath.find("2049022903") != std::string::npos);
    auto j = r.journal();
    CHECK(j.find("write:") != std::string::npos);
    CHECK(j.find("result:") != std::string::npos);
    CHECK(j.find("write:") < j.find("result:"));
}

static void testWriteRefusals() {
    { Rig r(k3Pot); CHECK(r.write(k3Pot).status == S::NothingToDo); CHECK(r.wireWrites() == 0); }
    { Rig r; CHECK(r.write(kGarbage).status == S::AbortedBadTarget); CHECK(r.wireWrites() == 0); }
    { Rig r(kGarbage);
      CHECK(r.write(k3Pot).status == S::AbortedUnrecognized);
      CHECK(r.wireWrites() == 0); CHECK(r.fake.coding() == kGarbage); }
    { Rig r; r.fake.mem[0x1C0] = 0x08;                     // not an IC204 layout
      CHECK(r.write(k3Pot).status == S::AbortedSignature); CHECK(r.wireWrites() == 0); }
    { Rig r; r.fake.flappingReads = true;                  // two reads never agree
      CHECK(r.write(k3Pot).status == S::AbortedReadCurrent); CHECK(r.wireWrites() == 0); }
    { Rig r;                                               // changed since the operator confirmed
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.swTag = "2049022903"; q.settleMs = 0;
      CHECK(r.coder.writeCoding(q).status == S::AbortedChanged);
      CHECK(r.wireWrites() == 0); }
    { Rig r; r.dir = r.dir + "/no/such/folder";            // can't save old bytes -> no write
      CHECK(r.write(k3Pot).status == S::AbortedOldBackupFailed); CHECK(r.wireWrites() == 0); }
    { Rig r;                                               // last-moment voltage/cancel check
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kOff; q.dir = r.dir; q.swTag = "2049022903"; q.settleMs = 0;
      q.interlock = [] { return std::string("battery at 11.40 V"); };
      auto res = r.coder.writeCoding(q);
      CHECK(res.status == S::AbortedInterlock); CHECK(r.wireWrites() == 0);
      CHECK(!res.oldBytesPath.empty()); }                  // and the abort is journalled
    { FakeCluster off; UdsClient u; u.setTransport(&off);  // caller forgot to enable writes
      Ic204Backup io(u); Ic204Coding c(u, io);
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kOff; q.dir = freshDir(); q.swTag = "2049022903"; q.settleMs = 0;
      auto res = c.writeCoding(q);
      CHECK(!res.ok()); CHECK(off.coding() == kOff); CHECK(off.writes == 0); }
}

static void testWriteFailureModes() {
    { Rig r; r.fake.write = FakeCluster::Write::Rejected;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::WriteFailed);
      CHECK(r.fake.coding() == kOff); CHECK(r.wireWrites() == 1); }
    // No answer must not be reported as "unchanged" without looking.
    { Rig r; r.fake.write = FakeCluster::Write::LostNotApplied;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::WriteFailed); CHECK(r.wireWrites() == 1);
      CHECK(res.message.find("read back") != std::string::npos); }
    // The write landed but its answer was lost: that is a success, not a failure.
    { Rig r; r.fake.write = FakeCluster::Write::LostApplied;
      CHECK(r.write(k3Pot).status == S::Ok);
      CHECK(r.fake.coding() == k3Pot); CHECK(r.wireWrites() == 1); }
    { Rig r; r.fake.write = FakeCluster::Write::AckNotApplied;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::WriteFailed);
      CHECK(res.message.find("acknowledged") != std::string::npos); }
    { Rig r(kMono); r.fake.write = FakeCluster::Write::TornOnce;
      CHECK(r.write(k3Pot).status == S::VerifyFailedRestored);
      CHECK(r.fake.coding() == kMono); CHECK(r.wireWrites() == 2); }
    { Rig r(kMono); r.fake.write = FakeCluster::Write::TornAlways;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::VerifyFailedNotRestored);
      CHECK(r.wireWrites() == ITransport::kWriteBudget);   // bounded, no hammering
      CHECK(res.message.find(res.oldBytesPath) != std::string::npos); }
    // Unreadable afterwards: state unknown, and no blind second write.
    { Rig r; r.fake.write = FakeCluster::Write::BusDies;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::VerifyUnknown); CHECK(r.wireWrites() == 1);
      CHECK(!res.ok());
      CHECK(r.journal().find("UNKNOWN") != std::string::npos); }
    // A cluster busy for a moment after the write is waited out.
    { struct BusyAfterWrite : FakeCluster {
          std::vector<uint8_t> request(const std::string& hex, int ms) override {
              auto out = FakeCluster::request(hex, ms);
              if (hex.rfind("3D", 0) == 0) transientReadFails = 5;
              return out;
          }
      } busy;
      UdsClient u; u.setTransport(&busy); busy.setWritesEnabled(true);
      Ic204Backup io(u); Ic204Coding c(u, io);
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kOff; q.dir = freshDir(); q.swTag = "2049022903"; q.settleMs = 0;
      CHECK(c.writeCoding(q).status == Ic204Coding::Result::Status::Ok); }
    // Old bytes right after a write with no answer aren't proof it failed.
    { Rig r; r.fake.write = FakeCluster::Write::LateApplied; r.fake.lateReads = 9;
      CHECK(r.write(k3Pot).status == S::Ok);
      CHECK(r.fake.coding() == k3Pot); CHECK(r.wireWrites() == 1); }
    // The restore can't be read back either: stop, don't send it again.
    { Rig r(kMono); r.fake.write = FakeCluster::Write::TornThenDead;
      CHECK(r.write(k3Pot).status == S::VerifyUnknown); CHECK(r.wireWrites() == 2); }
    { Rig r; r.fake.clobberNeighbour = true;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::NeighboursChanged); CHECK(!res.ok()); }
    // A restore may replace bad bytes, but only with good ones.
    { Rig r(kGarbage);
      CHECK(r.write(kMono, true).status == S::Ok); CHECK(r.fake.coding() == kMono); }
    { Rig r(kGarbage);
      CHECK(r.write(kGarbage, true).status == S::AbortedBadTarget); CHECK(r.wireWrites() == 0); }
}

// ---------------------------------------------------------------- preconditions

static writegate::State goodState() {
    writegate::State s;
    s.connected = s.checklist = s.swIdentified = s.backupCoversCoding = s.fullBackup = s.probed =
        s.currentRecognized = s.addressesCluster = s.adapterCanWrite = s.rehearsed = s.armed = true;
    s.volts = 13.2f;
    return s;
}

static void testOriginalBytes() {
    const std::string sw = "2049022903";
    {   // First sight records the current bytes, and they never change after.
        std::string dir = freshDir();
        CHECK(!original::readFile(original::pathFor(dir, sw)));
        CHECK(original::ensure(dir, sw, kFactory) == kFactory);
        CHECK(original::ensure(dir, sw, k3Pot) == kFactory);
        CHECK(original::readFile(original::pathFor(dir, sw)) == kFactory);
        CHECK(fs::file_size(original::pathFor(dir, sw)) == 9);
        CHECK(original::ensure(dir, "2049029999", kMono) == kMono);    // per SW
        CHECK(original::readFile(original::pathFor(dir, sw)) == kFactory);
    }
    {   // Already changed before this file existed: the oldest backup wins.
        std::string dir = freshDir();
        auto put = [&](const std::string& name, const Bytes9& b) {
            std::ofstream(dir + "/" + name, std::ios::binary)
                .write(reinterpret_cast<const char*>(b.data()), 9);
        };
        put("ic204_0x1D0_before_" + sw + "_20261030_090000.bin", k3Pot);
        put("ic204_0x1D0_before_" + sw + "_20261029_090000.bin", kFactory);
        put("ic204_0x1D0_saved_" + sw + "_20261030_080000.bin", kMono);
        put("ic204_0x1D0_before_2049029999_20260101_000000.bin", kGarbage);   // other SW
        CHECK(original::ensure(dir, sw, kOff) == kFactory);
    }
    {   // A damaged file isn't used, and isn't replaced by whatever is there now.
        std::string dir = freshDir();
        std::ofstream(original::pathFor(dir, sw)) << "bad";
        CHECK(!original::ensure(dir, sw, k3Pot).has_value());
        CHECK(fs::file_size(original::pathFor(dir, sw)) == 3);
    }
    {   // Nowhere to save it: says so.
        CHECK(!original::ensure("/no/such/folder", sw, kMono).has_value());
    }
    // Its file passes the restore rules, even when the bytes aren't in the table.
    CHECK(writegate::isOwnBackup("ic204_0x1D0_original_2049022903.bin", sw));
    CHECK(writegate::restoreFileProblem(kFactory, "ic204_0x1D0_original_2049022903.bin", sw).empty());
    // Writing it back works whatever it holds.
    { Rig r(k3Pot);
      Ic204Coding::Request q;
      q.target = kFactory; q.expectedCurrent = k3Pot; q.dir = r.dir; q.swTag = "2049022903";
      q.settleMs = 0; q.restartWaitMs = 0; q.restoreExact = true; q.allowUnrecognizedCurrent = true;
      CHECK(r.coder.writeCoding(q).status == S::Ok);
      CHECK(r.fake.coding() == kFactory); }
}

static void testOriginalBeforeWrite() {
    const std::string sw = "2049022903";
    // The original is on disk before the write goes out, and stays put afterwards.
    { Rig r(kMono);
      CHECK(r.write(k3Pot).status == S::Ok);
      CHECK(original::readFile(original::pathFor(r.dir, sw)) == kMono);
      CHECK(r.write(kOff).status == S::Ok);
      CHECK(original::readFile(original::pathFor(r.dir, sw)) == kMono); }
    { // It goes to its own folder when one is given, whatever the backup folder is.
      Rig r(kMono);
      std::string keep = freshDir();
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.originalDir = keep;
      q.swTag = sw; q.settleMs = 0; q.restartWaitMs = 0;
      CHECK(r.coder.writeCoding(q).status == S::Ok);
      CHECK(original::readFile(original::pathFor(keep, sw)) == kMono);
      CHECK(!original::readFile(original::pathFor(r.dir, sw))); }
    // No original, no write.
    { Rig r(kMono);
      std::ofstream(original::pathFor(r.dir, sw)) << "bad";
      CHECK(r.write(k3Pot).status == S::AbortedOldBackupFailed);
      CHECK(r.wireWrites() == 0); CHECK(r.fake.coding() == kMono); }
    { Rig r(kMono);                                   // nothing to file it under
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.settleMs = 0;
      CHECK(r.coder.writeCoding(q).status == S::AbortedOldBackupFailed);
      CHECK(r.wireWrites() == 0); }
    // But a damaged file never blocks getting back.
    { Rig r(kGarbage);
      std::ofstream(original::pathFor(r.dir, sw)) << "bad";
      CHECK(r.write(kMono, true).status == S::Ok);
      CHECK(r.fake.coding() == kMono); }
    // A rehearsal records it too, so it's there before arming.
    { Rig r(kMono);
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.swTag = sw;
      q.settleMs = 0; q.dryRun = true;
      CHECK(r.coder.writeCoding(q).status == S::Rehearsed);
      CHECK(original::readFile(original::pathFor(r.dir, sw)) == kMono); }
}

static void testNotTooStrict() {
    // A failed restore over unknown factory bytes can still put them back.
    { Rig r(kFactory); r.fake.write = FakeCluster::Write::TornOnce;
      auto res = r.write(kMono, true);
      CHECK(res.status == S::VerifyFailedRestored);
      CHECK(r.fake.coding() == kFactory); }
    // Those bytes can be restored later from the backup.
    { Rig r(kMono);
      Ic204Coding::Request q;
      q.target = kFactory; q.expectedCurrent = kMono; q.dir = r.dir; q.swTag = "2049022903";
      q.settleMs = 0; q.restartWaitMs = 0; q.restoreExact = true;
      CHECK(r.coder.writeCoding(q).status == S::Ok);
      CHECK(r.fake.coding() == kFactory); }
    { Rig r(kMono); CHECK(r.write(kFactory).status == S::AbortedBadTarget); }

    // At the wire the exception is that one value, once, and nothing else.
    FakeCluster t;
    t.allowExactValueOnce(kFactory);
    t.setWritesEnabled(true);
    CHECK(!t.gate(writePdu(kFactory)));               // needs writes on when granted
    t.allowExactValueOnce(kFactory);
    CHECK(!t.gate(writePdu(kGarbage)));               // a different value, and that spends it
    CHECK(!t.gate(writePdu(kFactory)));
    t.allowExactValueOnce(kFactory);
    CHECK(!t.gate(writePdu(kFactory, 0x100001C0)));   // never changes the address
    t.allowExactValueOnce(kFactory);
    CHECK(t.gate(writePdu(kFactory)));
    CHECK(!t.gate(writePdu(kFactory)));
    t.allowExactValueOnce(kFactory);
    t.setWritesEnabled(false);
    t.setWritesEnabled(true);
    CHECK(!t.gate(writePdu(kFactory)));               // doesn't survive a disarm

    using writegate::restoreFileProblem;
    const char* own = "ic204_0x1D0_before_2049022903_20261030_081500.bin";
    CHECK(restoreFileProblem(kFactory, own, "2049022903").empty());
    CHECK(!restoreFileProblem(kFactory, own, "2049029999").empty());
    CHECK(!restoreFileProblem(kFactory, "2049022903.bin", "2049022903").empty());
    CHECK(!restoreFileProblem(kFactory, "ic204_0x1D0_before_dump_20261030.bin", "2049022903").empty());

    // A missed reply while checking the neighbours isn't damage.
    { Rig r; r.fake.nearFailsAfterWrite = 3;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::Ok); CHECK(r.fake.resets == 1); }
    { Rig r; r.fake.nearFailsAfterWrite = 1000;       // permanent: still reported
      CHECK(r.write(k3Pot).status == S::NeighboursChanged); CHECK(r.fake.resets == 0); }

    // Only a real hang-up closes the link.
    CHECK(!SerialPort::linkGone(POLLIN, 0));          // an empty read is normal
    CHECK(!SerialPort::linkGone(POLLIN, 12));
    CHECK(!SerialPort::linkGone(POLLIN | POLLHUP, 12));
    CHECK(SerialPort::linkGone(POLLHUP, 0));
    CHECK(SerialPort::linkGone(POLLERR, 0));
    CHECK(SerialPort::linkGone(POLLNVAL, 0));
    CHECK(SerialPort::linkGone(POLLIN, -1));

    // The battery check runs before the write and never gets in the repair's way.
    { Rig r(kMono); r.fake.write = FakeCluster::Write::TornOnce; int calls = 0;
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.swTag = "2049022903"; q.settleMs = 0;
      q.interlock = [&calls] { return ++calls == 1 ? std::string() : std::string("battery low"); };
      CHECK(r.coder.writeCoding(q).status == S::VerifyFailedRestored);
      CHECK(calls == 1); CHECK(r.fake.coding() == kMono); }
}

static int wireResets(const FakeCluster& f) {
    int n = 0;
    for (const auto& p : f.wire) if (p[0] == 0x11) ++n;
    return n;
}

static void testRestart() {
    // A verified write restarts the cluster, once, after the write.
    { Rig r;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::Ok); CHECK(res.resetSent);
      CHECK(r.fake.resets == 1); CHECK(wireResets(r.fake) == 1);
      size_t wrote = 0, reset = 0;
      for (size_t i = 0; i < r.fake.wire.size(); ++i) {
          if (r.fake.wire[i][0] == 0x3D) wrote = i;
          if (r.fake.wire[i][0] == 0x11) reset = i;
      }
      CHECK(wrote < reset);
      CHECK(r.journal().find("restart:") < r.journal().find("result:")); }
    // A restore applies the same way.
    { Rig r(kGarbage); CHECK(r.write(kMono, true).status == S::Ok); CHECK(r.fake.resets == 1); }
    // A cluster may restart without answering, and take a while to come back.
    { Rig r; r.fake.silentReset = true; r.fake.bootReads = 5;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::Ok); CHECK(wireResets(r.fake) == 1);
      CHECK(res.message.find("still reads") != std::string::npos); }
    { Rig r; r.fake.bootReads = 100;                 // not back yet: Ok, but says so
      auto res = r.write(k3Pot);
      CHECK(res.status == S::Ok); CHECK(wireResets(r.fake) == 1);
      CHECK(res.message.find("probe again") != std::string::npos); }
    // The new bytes must survive it.
    { Rig r; r.fake.loseOnReset = true;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::LostAfterRestart); CHECK(!res.ok());
      CHECK(r.wireWrites() == 1); }                  // and no write follows it
    // Refused: the write still stands, no second try.
    { Rig r; r.fake.refuseReset = true;
      auto res = r.write(k3Pot);
      CHECK(res.status == S::Ok); CHECK(!res.resetSent); CHECK(wireResets(r.fake) == 1); }
    // Battery or cancel at the last moment: no restart.
    { Rig r; int calls = 0;
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kOff; q.dir = r.dir; q.swTag = "2049022903"; q.settleMs = 0; q.restartWaitMs = 0;
      q.interlock = [&calls] { return ++calls == 1 ? std::string() : std::string("cancelled."); };
      auto res = r.coder.writeCoding(q);
      CHECK(res.status == S::Ok); CHECK(wireResets(r.fake) == 0);
      CHECK(r.fake.coding() == k3Pot); }
    // Never after anything short of a fully verified write.
    using W = FakeCluster::Write;
    for (W w : {W::Rejected, W::LostNotApplied, W::AckNotApplied, W::TornOnce, W::TornAlways,
                W::BusDies, W::TornThenDead}) {
        Rig r(kMono); r.fake.write = w;
        auto res = r.write(k3Pot);
        CHECK(!res.ok()); CHECK(wireResets(r.fake) == 0);
    }
    { Rig r; r.fake.clobberNeighbour = true; r.write(k3Pot); CHECK(wireResets(r.fake) == 0); }
    { Rig r(k3Pot); r.write(k3Pot); CHECK(wireResets(r.fake) == 0); }      // nothing to apply
    { Rig r(kMono);                                                        // rehearsal
      Ic204Coding::Request q;
      q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.swTag = "2049022903"; q.settleMs = 0; q.dryRun = true;
      r.coder.writeCoding(q);
      CHECK(r.fake.resetsAsked == 0); }

    // At the wire: only 11 01, only once, only after a write went out.
    FakeCluster t;
    CHECK(!t.gate(pdu("1101")));                     // never by itself
    t.armReset();
    CHECK(!t.gate(pdu("1101")));                     // writes off: arming does nothing
    t.setWritesEnabled(true);
    t.armReset();
    CHECK(!t.gate(pdu("1101")));                     // no write sent yet
    CHECK(t.gate(writePdu(k3Pot)));
    CHECK(!t.gate(pdu("1101")));                     // sent, but not armed
    t.armReset();
    CHECK(!t.gate(pdu("1103")));                     // other resets stay refused
    CHECK(!t.gate(pdu("1102")));
    t.armReset();
    CHECK(t.gate(pdu("1101")));
    CHECK(!t.gate(pdu("1101")));                     // once
    t.armReset();
    t.setWritesEnabled(false);
    CHECK(!t.gate(pdu("1101")));                     // disarming clears it
    FakeCluster other;                               // a write went out, then the ids changed
    other.setWritesEnabled(true);
    CHECK(other.gate(writePdu(k3Pot)));
    other.cluster = false;
    other.armReset();
    CHECK(!other.gate(pdu("1101")));
    struct NoWrites : FakeCluster { bool supportsWrite() const override { return false; } } adapter;
    adapter.setWritesEnabled(true);
    adapter.armReset();
    CHECK(!adapter.gate(pdu("1101")));               // an ELM327 can't reach it either
}

static void testRehearsal() {
    Rig r(kMono);
    Ic204Coding::Request q;
    q.target = k3Pot; q.expectedCurrent = kMono; q.dir = r.dir; q.swTag = "2049022903"; q.settleMs = 0; q.dryRun = true;
    auto res = r.coder.writeCoding(q);
    CHECK(res.status == S::Rehearsed); CHECK(res.ok());
    CHECK(r.wireWrites() == 0); CHECK(r.fake.coding() == kMono);
    CHECK(r.journal().find("rehearsal:") != std::string::npos);
    CHECK(r.journal().find("write:") == std::string::npos);

    // It stops for everything a real write would stop for.
    Rig bad(kGarbage);
    q.expectedCurrent = kGarbage; q.dir = bad.dir; q.swTag = "2049022903";
    CHECK(bad.coder.writeCoding(q).status == S::AbortedUnrecognized);
    Rig volts(kMono);
    q.expectedCurrent = kMono; q.dir = volts.dir; q.swTag = "2049022903";
    q.interlock = [] { return std::string("low"); };
    CHECK(volts.coder.writeCoding(q).status == S::AbortedInterlock);
}

static void testWriteGate() {
    using writegate::blocker;
    CHECK(blocker(goodState()) == nullptr);
    for (bool writegate::State::*f : {&writegate::State::connected, &writegate::State::checklist,
                                      &writegate::State::swIdentified, &writegate::State::backupCoversCoding,
                                      &writegate::State::probed, &writegate::State::currentRecognized,
                                      &writegate::State::addressesCluster, &writegate::State::armed,
                                      &writegate::State::rehearsed,
                                      &writegate::State::adapterCanWrite}) {
        auto s = goodState();
        s.*f = false;
        CHECK(blocker(s) != nullptr);
    }
    {   // A full EEPROM backup is recommended but no longer required to write:
        // the 0x1D0 window is still backed up (backupCoversCoding stays required).
        auto s = goodState();
        s.fullBackup = false;
        CHECK(blocker(s) == nullptr);
    }
    auto bad = goodState();
    bad.currentRecognized = false;
    bad.restore = true;
    CHECK(blocker(bad) == nullptr);        // only a restore gets past unrecognized bytes
    bad.fullBackup = bad.rehearsed = false;
    CHECK(blocker(bad) == nullptr);        // recovery isn't held up by the extra steps
    bad.backupCoversCoding = false;
    CHECK(blocker(bad) != nullptr);        // and still needs everything else
    bad.backupCoversCoding = true;
    bad.adapterCanWrite = false;
    CHECK(blocker(bad) != nullptr);

    CHECK(writegate::voltsOk(writegate::kDefaultMinVolts));
    CHECK(writegate::voltsOk(12.8f));
    CHECK(writegate::voltsOk(14.4f));
    CHECK(writegate::voltsOk(15.5f));
    for (float v : {-1.0f, 0.0f, 0.1f, 5.0f, 12.2f, 12.6f, 12.79f, 15.51f, 28.0f}) {
        CHECK(!writegate::voltsOk(v));
        auto s = goodState();
        s.volts = v;
        CHECK(blocker(s) != nullptr);
    }

    // The operator can move the floor, but not under 12 V or past the ceiling.
    CHECK(!writegate::voltsOk(12.3f));                     // the default still holds
    CHECK(writegate::voltsOk(12.3f, 12.2f));
    CHECK(writegate::voltsOk(12.0f, 12.0f));
    CHECK(!writegate::voltsOk(11.9f, 12.0f));
    CHECK(!writegate::voltsOk(11.9f, 5.0f));               // can't be set below the limit
    CHECK(!writegate::voltsOk(12.9f, 13.0f));              // raising it is honoured
    CHECK(!writegate::voltsOk(15.6f, 12.0f));
    CHECK(!writegate::voltsOk(-1.0f, 12.0f));              // no reading is never OK
    auto low = goodState();
    low.volts = 12.3f;
    CHECK(blocker(low) != nullptr);
    low.minVolts = 12.2f;
    CHECK(blocker(low) == nullptr);
    CHECK(writegate::kLowestMinVolts >= 12.0f);

    CHECK(!writegate::expired(1000, 0, 2000));
    CHECK(writegate::expired(2000, 0, 2000));

    CHECK(writegate::swTagOf("ic204_0x1D0_before_2049022903_20261029_233700.bin") == "2049022903");
    CHECK(writegate::swTagOf("ic204_0x1D0_saved_dump_20261029_233700.bin").empty());
    CHECK(writegate::swTagOf("backup.bin").empty());
    using writegate::restoreFileProblem;
    CHECK(restoreFileProblem(kMono, "x_2049022903_y.bin", "2049022903").empty());
    CHECK(restoreFileProblem(kMono, "renamed.bin", "2049022903").empty());
    CHECK(!restoreFileProblem(kMono, "x_2049029999_y.bin", "2049022903").empty());
    CHECK(!restoreFileProblem(kGarbage, "x_2049022903_y.bin", "2049022903").empty());
    Bytes9 zero{};
    CHECK(!restoreFileProblem(zero, "renamed.bin", "2049022903").empty());

    Ic204Backup::Dump d;
    d.data.assign(Ic204Backup::kEepromSize, 0);
    d.readable.assign(Ic204Backup::kEepromSize / Ic204Backup::kChunk, true);
    CHECK(d.covers(0x1D0, 9));
    d.readable[0x1D0 / Ic204Backup::kChunk] = false;
    CHECK(!d.covers(0x1D0, 9));            // a partial backup that skipped the window
    CHECK(d.covers(0x1E0, 9));
    CHECK(!d.covers(0x3FFC, 9));
}

// ---------------------------------------------------------------- saved files

static void testSafeFile() {
    std::string dir = freshDir();
    const uint8_t a[3] = {1, 2, 3}, b[3] = {9, 9, 9};
    std::string p = dir + "/x.bin";
    CHECK(safefile::freshPath(dir + "/x", ".bin") == p);
    CHECK(safefile::writeNew(p, a, 3));
    CHECK(!safefile::writeNew(p, b, 3));                    // never replaces a backup
    std::ifstream f(p, std::ios::binary);
    std::vector<char> back((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(back.size() == 3 && back[0] == 1);
    CHECK(safefile::freshPath(dir + "/x", ".bin") == dir + "/x_2.bin");
    CHECK(!safefile::writeNew(dir + "/missing/x.bin", a, 3));
    struct stat st{};
    CHECK(::stat(p.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);   // backups stay private
    CHECK(safefile::appendLine(dir + "/j.log", "x"));
    CHECK(::stat((dir + "/j.log").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);

    // Undo files never live inside an app that can be deleted or replaced.
    CHECK(exepath::dataDirFor("/Applications/amg-menu.app/Contents/MacOS", "/Users/x") == "/Users/x/amg-menu");
    CHECK(exepath::dataDirFor("/opt/amg-menu", "/Users/x") == "/opt/amg-menu");
    CHECK(exepath::dataDirFor("/home/x/build", "/home/x") == "/home/x/build");

    // two saves inside one second must both survive
    auto one = Ic204Coding::saveOldBytes(kMono, dir, "2049022903");
    auto two = Ic204Coding::saveOldBytes(k3Pot, dir, "2049022903");
    CHECK(!one.empty()); CHECK(!two.empty()); CHECK(one != two);
    CHECK(fs::file_size(one) == 9); CHECK(fs::file_size(two) == 9);
}

// ---------------------------------------------------------------- SecurityAccess

class FakeKeys : public ITransport {
public:
    int keysSent = 0, seedsAsked = 0, testers = 0, seedLen = 8;
    bool answerKey = true, zeroSeed = false, ffSeed = false, accept = false;
    std::vector<uint8_t> next;
    std::vector<uint8_t> request(const std::string& hex, int) override {
        auto p = hexu::fromHex(hex);
        if (!gate(p)) return {};
        if (!next.empty()) { auto r = next; next.clear(); return r; }
        if (p[0] == 0x3E) { ++testers; return {0x7E, 0x00}; }
        if (p[0] != 0x27) return {};
        if (p[1] & 1) {
            ++seedsAsked;
            std::vector<uint8_t> r = {0x67, p[1]};
            r.insert(r.end(), seedLen, zeroSeed ? 0x00 : ffSeed ? 0xFF : (uint8_t)seedsAsked);
            return r;
        }
        ++keysSent;
        if (!answerKey) return {};
        if (accept) return {0x67, p[1]};
        return {0x7F, 0x27, 0x35};
    }
    bool isConnected() const override { return true; }
    void disconnect() override {}
    const char* name() const override { return "keys"; }
    std::optional<double> batteryVoltage() override { return 13.0; }
    bool targetsCluster() const override { return true; }
};

static void testSecurityAccess() {
    CallbackSeedKeyProvider keys([](const SeedKeyRequest&) {
        return std::optional<std::array<uint8_t, 8>>(std::array<uint8_t, 8>{1,2,3,4,5,6,7,8});
    });
    std::string lockFile = freshDir() + "/lock";
    {
        FakeKeys t; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        u.setLockoutFile(lockFile);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.keysSent == 1);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.keysSent == 1);                 // locked out
    }
    {   // restarting the app doesn't clear it
        FakeKeys t; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        u.setLockoutFile(lockFile);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.keysSent == 0);
    }
    {   // a key that got no answer may still have counted
        uint8_t n = 0;
        CallbackSeedKeyProvider fresh([&n](const SeedKeyRequest&) {   // a new key each time
            return std::optional<std::array<uint8_t, 8>>(std::array<uint8_t, 8>{++n,2,3,4,5,6,7,8});
        });
        FakeKeys t; t.answerKey = false; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&fresh);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.keysSent == 1);
    }
    {   // already unlocked: no key at all
        FakeKeys t; t.zeroSeed = true; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        CHECK(u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.keysSent == 0);
    }
    {   // late answers to other requests don't pass for this one
        FakeKeys t; UdsClient u; u.setTransport(&t);
        t.next = {0x7E, 0x00};
        auto r = u.readMemoryByAddress(0x100001D0, 9);
        CHECK(!r.ok);
        t.next = {0x63, 0xF1, 0x21, '1'};
        CHECK(!u.readDataByIdentifier(0xF121).ok);  // right echo, wrong service
        t.next = {0x7F, 0x3E, 0x12};
        r = u.readMemoryByAddress(0x100001D0, 9);
        CHECK(!r.ok); CHECK(r.nrc == 0); CHECK(r.note == "stale negative response");
    }
    {   // the session only counts if it really is the extended one
        FakeKeys t; UdsClient u; u.setTransport(&t);
        t.next = {0x50, 0x01};
        CHECK(!u.enterExtendedSession());
        t.next = {0x50, 0x03, 0x00, 0x32};
        CHECK(u.enterExtendedSession());
    }
    {   // another identifier's reply isn't this one's
        FakeKeys t; UdsClient u; u.setTransport(&t);
        t.next = {0x62, 0xF1, 0x50, '1'};
        CHECK(!u.readDataByIdentifier(0xF121).ok);
        t.next = {0x62, 0xF1, 0x21, '1'};
        CHECK(u.readDataByIdentifier(0xF121).ok);
    }
    {   // a seed that isn't 8 real bytes gets no key
        FakeKeys t; t.seedLen = 9; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903")); CHECK(t.keysSent == 0);
    }
    {
        FakeKeys t; t.ffSeed = true; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903")); CHECK(t.keysSent == 0);
    }
    {   // the level 9 key pasted again for level 13 is never sent
        FakeKeys t; t.accept = true; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        CHECK(u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(!u.securityAccess(0x0D, 0x0E, 13, "2049022903"));
        CHECK(t.keysSent == 1);
    }
    {   // nor a key that's plainly not one
        CallbackSeedKeyProvider zero([](const SeedKeyRequest&) {
            return std::optional<std::array<uint8_t, 8>>(std::array<uint8_t, 8>{});
        });
        FakeKeys t; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&zero);
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903")); CHECK(t.keysSent == 0);
    }
    {   // "wait" or "too many attempts" from the cluster stops further asking
        FakeKeys t; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&keys);
        t.next = {0x7F, 0x27, 0x37};
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(!u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.seedsAsked == 0);
    }
    {   // a slow key source doesn't let the session drop
        CallbackSeedKeyProvider slow([](const SeedKeyRequest&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2300));
            return std::optional<std::array<uint8_t, 8>>(std::array<uint8_t, 8>{1,2,3,4,5,6,7,8});
        });
        FakeKeys t; t.accept = true; UdsClient u; u.setTransport(&t); u.setSeedKeyProvider(&slow);
        CHECK(u.securityAccess(0x09, 0x0A, 9, "2049022903"));
        CHECK(t.testers >= 1);
    }
}

// The embedded IC204 key algorithm: known seed/key vectors (from UnlockECU's own
// IC204 test suite), plus the auto-detect behaviour of the in-process provider.
static void testUnlockTool() {
    struct V { const char* sw; int level; const char* seed; const char* key; };
    static const V vectors[] = {
        {"2049022600", 13, "AABBCCDD11223344", "78FB61DFBB7AEE66"},
        {"2049022600", 9,  "0000000000000000", "7FE64EA513E37FD5"},
        {"2049022600", 9,  "1122334455667788", "621AC552C1968E5D"},
        {"2049022600", 9,  "FEEDFACE0BAD1DEA", "6DFC86ECD8288A30"},
        {"2049022903", 13, "C1EBF4F94CA0A7A6", "49D4BE45A0B6DFF3"},
        {"2049022903", 9,  "5C97A0A552FB0205", "D8F169D68D5D17B6"},
        {"2049028902", 13, "AABBCCDD11223344", "DF47B87060F6DDBD"},
        {"2049028902", 9,  "0000000000000000", "9B61CBED072F82E9"},
        {"2129026108", 1,  "0000000000000000", "D632404B132FE12B"},
        {"2129026108", 13, "0000000000000000", "162FA93147161D00"},
        {"2129026108", 13, "28C1050F7B52C7CE", "AC12805D446FDF54"},
        {"2129026108", 13, "537C818A537C818A", "7FD7DCB083DCFB46"},
        {"2129026108", 3,  "0000000000000000", "6552C46251393265"},
        {"2129026108", 9,  "0000000000000000", "B83B5E73528197D3"},
        {"2129026108", 9,  "05E8242E8011F8FF", "B73353CD123F6837"},
        {"2129026108", 9,  "212A2F38F98A8BD7", "775588C8850CF244"},
    };
    for (const V& v : vectors) {
        UnlockEcuProvider prov;
        SeedKeyRequest req{};
        req.level = v.level;
        req.sw    = v.sw;
        auto sb = hexu::fromHex(v.seed);
        std::copy(sb.begin(), sb.end(), req.seed.begin());
        auto key = prov.computeKey(req);
        CHECK(key.has_value());
        if (key)
            CHECK(hexu::toHex(std::vector<uint8_t>(key->begin(), key->end()), false) ==
                  std::string(v.key));
    }
    // Auto-detect: an SW not in the embedded table yields no key (not a wrong one).
    {
        UnlockEcuProvider prov;
        SeedKeyRequest req{};
        req.level = 9;
        req.sw    = "0000000000";   // not a real IC204 SW
        CHECK(!prov.computeKey(req).has_value());
    }
    // A malformed SW is refused too.
    {
        UnlockEcuProvider prov;
        SeedKeyRequest req{};
        req.level = 9;
        req.sw    = "notdigits!";
        CHECK(!prov.computeKey(req).has_value());
    }
    // Pin the embedded table's advertised size so a regeneration that drops,
    // duplicates or mis-levels rows is caught here, not in the field. The counts
    // are derived from the data, so these also guard supportedSwCount() itself.
    CHECK(ic204::supportedSwCount() == 83);
    CHECK(ic204::saltEntryCount() == 332);
    CHECK(ic204::saltEntryCount() == 4 * ic204::supportedSwCount());
    // Every SW the write touches must carry all four levels, or the write would
    // open some levels and stall on a missing one. Check it on the sampled SWs.
    for (const char* sw : {"2049022600", "2049022903", "2049028902", "2129026108"}) {
        CHECK(ic204::isSupported(sw));
        for (int level : {1, 3, 9, 13})
            CHECK(ic204::findSalt(sw, level).has_value());
    }
}

// ---------------------------------------------------------------- serial link

static void testSerial() {
    int m = ::posix_openpt(O_RDWR | O_NOCTTY);
    ::grantpt(m);
    ::unlockpt(m);
    std::string path = ::ptsname(m);

    SerialPort a, b, c;
    CHECK(!c.open(path, 12345));          // a rate it can't set isn't quietly replaced
    CHECK(a.open(path, 115200));
    CHECK(!b.open(path, 115200));         // no second program on the same adapter
    a.close();
    CHECK(b.open(path, 115200));

    // An adapter that stops taking data: bounded, and nothing half-sent lingers.
    std::vector<uint8_t> big(1 << 20, 'x');
    auto t0 = std::chrono::steady_clock::now();
    CHECK(b.write(big.data(), big.size()) == -1);
    CHECK(!b.isOpen());
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));

    // Unplugged: reads say so, rather than quietly waiting out every timeout.
    char sink[4096];
    ::fcntl(m, F_SETFL, O_NONBLOCK);
    while (::read(m, sink, sizeof(sink)) > 0) {}
    SerialPort d;
    CHECK(d.open(path, 115200));
    ::close(m);
    std::vector<uint8_t> in;
    CHECK(d.read(in, 200) == -1);
    CHECK(!d.isOpen());
}

// ---------------------------------------------------------------- adapters over a pty

class FakePort {
public:
    using Fn = std::function<std::string(const std::string&)>;
    explicit FakePort(Fn reply, char end = '\r') : reply_(std::move(reply)), end_(end) {
        master_ = ::posix_openpt(O_RDWR | O_NOCTTY);
        ::grantpt(master_);
        ::unlockpt(master_);
        path_ = ::ptsname(master_);
        keep_ = ::open(path_.c_str(), O_RDWR | O_NOCTTY);  // master stays valid across reopens
        th_ = std::thread([this] { run(); });
    }
    ~FakePort() { stop_ = true; th_.join(); ::close(keep_); ::close(master_); }
    const std::string& path() const { return path_; }
    std::vector<std::string> seen() {
        std::lock_guard<std::mutex> lk(m_);
        return seen_;
    }
    int count(const std::string& prefix) {
        int n = 0;
        for (const auto& s : seen()) if (s.rfind(prefix, 0) == 0) ++n;
        return n;
    }
    std::string raw() { std::lock_guard<std::mutex> lk(m_); return raw_; }

private:
    void run() {
        std::string cur;
        while (!stop_) {
            pollfd p{master_, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            char buf[256];
            ssize_t n = ::read(master_, buf, sizeof(buf));
            if (n <= 0) continue;
            { std::lock_guard<std::mutex> lk(m_); raw_.append(buf, n); }
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == '\n' && end_ != '\n') continue;
                if (buf[i] == '\r' && end_ == '\n') continue;
                if (buf[i] != end_) { cur += buf[i]; continue; }
                { std::lock_guard<std::mutex> lk(m_); seen_.push_back(cur); }
                std::string r = reply_(cur);
                if (!r.empty()) (void)!::write(master_, r.data(), r.size());
                cur.clear();
            }
        }
    }
    Fn reply_;
    char end_;
    int master_ = -1, keep_ = -1;
    std::string path_, raw_;
    std::thread th_;
    std::atomic<bool> stop_{false};
    std::mutex m_;
    std::vector<std::string> seen_;
};

static std::string elmReply(const std::string& cmd,
                            const std::map<std::string, std::string>& over = {}) {
    auto it = over.find(cmd);
    if (it != over.end()) return it->second;
    if (cmd == "ATZ" || cmd == "ATI") return "ELM327 v2.1\r\r>";
    if (cmd == "ATRV") return "13.1V\r\r>";
    if (cmd.rfind("AT", 0) == 0) return "OK\r\r>";
    return "NO DATA\r\r>";
}

static std::string hex9Pdu(const Bytes9& v) { return hexu::toHex(writePdu(v), false); }

// An ELM327 is refused writes outright; this one isn't, to test the layers below.
class WriteElm : public Elm327 {
public:
    bool supportsWrite() const override { return true; }
};

static void testElm() {
    {   // A refused ATSH would leave the broadcast header in place.
        FakePort p([](const std::string& c) { return elmReply(c, {{"ATSH60A", "?\r\r>"}}); });
        Elm327 e;
        CHECK(!e.connect(p.path(), 115200, {}));
        CHECK(!e.isConnected());
    }
    {   // Same for the response filter and the protocol.
        FakePort p([](const std::string& c) { return elmReply(c, {{"ATCRA481", "?\r\r>"}}); });
        Elm327 e;
        CHECK(!e.connect(p.path(), 115200, {}));
    }
    {
        FakePort p([](const std::string& c) { return elmReply(c); });
        Elm327 e;
        CHECK(e.connect(p.path(), 115200, {}));
        CHECK(e.targetsCluster());
        CHECK(e.batteryVoltage().value_or(0) > 13.0);
        CHECK(!e.supportsWrite());
        e.setWritesEnabled(true);
        e.request(hex9Pdu(k3Pot), 300);                     // an ELM327 never carries a write
        CHECK(p.count("3D") == 0);
        e.setWritesEnabled(false);

        e.request(hex9Pdu(k3Pot), 300);                     // writes off: nothing goes out
        CHECK(p.count("3D") == 0);
        e.request("1101", 300);
        CHECK(p.count("11") == 0);
        e.request("3E00\r3D14100001D009FFFFFFFFFFFFFFFFFF", 300);
        CHECK(p.count("3D") == 0);                          // a CR can't smuggle a command
        e.request("3E\r00", 300);
        CHECK(p.count("3E00") == 1);                        // only the checked bytes are sent
        CHECK(p.count("00") == 0);
        e.disconnect();
    }
    {   // ids changed for reading: writes stay off the bus.
        FakePort p([](const std::string& c) { return elmReply(c); });
        WriteElm e;
        Elm327::Config cfg;
        cfg.txHeader = "7E0";
        CHECK(e.connect(p.path(), 115200, cfg));
        CHECK(!e.targetsCluster());
        e.setWritesEnabled(true);
        e.request(hex9Pdu(k3Pot), 300);
        CHECK(p.count("3D") == 0);
        e.disconnect();
    }
    {   // "pending" on a write: exactly one write leaves, however long the wait.
        FakePort p([](const std::string& c) {
            if (c.rfind("3D", 0) == 0) return std::string("481037F3D78\r\r>");
            return elmReply(c);
        });
        WriteElm e;
        CHECK(e.connect(p.path(), 115200, {}));
        e.setWritesEnabled(true);
        auto r = e.request(hex9Pdu(k3Pot), 500);
        CHECK(r.empty());
        CHECK(p.count("3D") == 1);
        e.disconnect();
    }
    {   // Reads may still retry after "pending".
        std::atomic<int> reads{0};
        FakePort p([&](const std::string& c) {
            if (c.rfind("22", 0) == 0)
                return std::string(++reads == 1 ? "481037F2278\r\r>" : "4810462F121AA\r\r>");
            return elmReply(c);
        });
        Elm327 e;
        CHECK(e.connect(p.path(), 115200, {}));
        auto r = e.request("22F121", 500);
        CHECK(r.size() == 4 && r[0] == 0x62);
        CHECK(reads.load() == 2);
        e.disconnect();
    }
    {   // A reply from any other module isn't the cluster's answer.
        FakePort p([](const std::string& c) {
            return c.rfind("22", 0) == 0 ? std::string("7E80462F121AA\r\r>") : elmReply(c);
        });
        Elm327 e;
        CHECK(e.connect(p.path(), 115200, {}));
        CHECK(e.request("22F121", 500).empty());
        e.disconnect();
    }
    // Only a real voltage reply counts as a reading.
    for (const char* junk : {"12.6\r\r>", "ELM327 v2.1\r\r>", "4810462\r\r>", "NO DATA\r\r>"}) {
        FakePort p([&](const std::string& c) { return elmReply(c, {{"ATRV", junk}}); });
        Elm327 e;
        CHECK(e.connect(p.path(), 115200, {}));
        CHECK(!e.batteryVoltage().has_value());
        e.disconnect();
    }
    // Adapter faults are failures, not data.
    for (const char* fault : {"CAN ERROR", "BUS BUSY", "STOPPED", "LV RESET", "UNABLE TO CONNECT",
                              "BUFFER FULL", "<RX ERROR"}) {
        std::string txt = std::string("4810462F121AA\r") + fault + "\r\r>";
        FakePort p([&](const std::string& c) {
            return c.rfind("22", 0) == 0 ? txt : elmReply(c);
        });
        Elm327 e;
        CHECK(e.connect(p.path(), 115200, {}));
        CHECK(e.request("22F121", 500).empty());
        e.disconnect();
    }
}

static int countOf(const std::string& hay, const std::string& needle) {
    int n = 0;
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) ++n;
    return n;
}

static void testOpenPort() {
    FakePort p([](const std::string& c) -> std::string {
        if (c.rfind("ati", 0) == 0)  return "ari OpenPort 2.0\r\n";
        if (c == "ata" || c.rfind("ato5", 0) == 0) return "aro\r\n";
        if (c.rfind("atf5", 0) == 0) return "arf 1\r\n";
        return {};
    }, '\n');
    OpenPort op;
    OpenPort::Config cfg;
    CHECK(op.open(p.path(), cfg));
    CHECK(op.targetsCluster());
    int before = countOf(p.raw(), "att5");
    op.request(hex9Pdu(k3Pot), 200);                         // writes off
    op.request("1101", 200);
    op.setWritesEnabled(true);
    op.request(hexu::toHex(writePdu(kGarbage), false), 200); // unknown value
    op.request(hexu::toHex(writePdu(k3Pot, 0x100001C0), false), 200); // wrong address
    op.request("1101", 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(countOf(p.raw(), "att5") == before);
    op.request(hex9Pdu(k3Pot), 200);                         // the one allowed write does go out
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(countOf(p.raw(), "att5") > before);
    op.disconnect();
    CHECK(!op.writesEnabled());                              // and disconnect turns it off
    OpenPort::Config other;
    other.txId = 0x7E0;
    FakePort p2([](const std::string& c) -> std::string {
        if (c.rfind("ati", 0) == 0)  return "ari OpenPort 2.0\r\n";
        if (c == "ata" || c.rfind("ato5", 0) == 0) return "aro\r\n";
        if (c.rfind("atf5", 0) == 0) return "arf 1\r\n";
        return {};
    }, '\n');
    OpenPort op2;
    CHECK(op2.open(p2.path(), other));
    CHECK(!op2.targetsCluster());
    op2.setWritesEnabled(true);
    int b2 = countOf(p2.raw(), "att5");
    op2.request(hex9Pdu(k3Pot), 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(countOf(p2.raw(), "att5") == b2);
    op2.disconnect();

    // A cluster that says "wait" for ever can't hold the write half-sent; after
    // too many, nothing more goes out, even if it then says go.
    auto canFrame = [](std::initializer_list<uint8_t> data) {
        std::string f = "ar5";
        f += (char)17;                                          // length
        f += (char)0;                                           // type
        f += std::string(4, '\0');                              // timestamp
        f += std::string("\x00\x00\x04\x81", 4);                // id 0x481
        for (uint8_t b : data) f += (char)b;
        f.resize(21, '\0');
        return f;
    };
    std::atomic<bool> stall{false};
    FakePort p3([&](const std::string& c) -> std::string {
        if (c.rfind("ati", 0) == 0)  return "ari OpenPort 2.0\r\n";
        if (c == "ata" || c.rfind("ato5", 0) == 0) return "aro\r\n";
        if (c.rfind("atf5", 0) == 0) return "arf 1\r\n";
        if (stall.exchange(false)) {
            std::string out;
            for (int i = 0; i < 20; ++i) out += canFrame({0x31, 0, 0});
            return out + canFrame({0x30, 0, 0});
        }
        return {};
    }, '\n');
    OpenPort op3;
    CHECK(op3.open(p3.path(), cfg));
    op3.setWritesEnabled(true);
    int b3 = countOf(p3.raw(), "att5");
    stall = true;
    op3.request(hex9Pdu(k3Pot), 300);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(countOf(p3.raw(), "att5") == b3 + 1);                 // the first frame, and no more
    op3.disconnect();
}

int main() {
    const std::pair<const char*, void (*)()> suites[] = {
        {"wire gate",             testWireGate},
        {"lamp gate",             testLampGate},
        {"lamp flow",             testLampFlow},
        {"write: happy path",     testWriteHappyPath},
        {"write: refusals",       testWriteRefusals},
        {"write: failure modes",  testWriteFailureModes},
        {"original bytes",        testOriginalBytes},
        {"original before write", testOriginalBeforeWrite},
        {"guards not too strict", testNotTooStrict},
        {"restart after write",   testRestart},
        {"rehearsal",             testRehearsal},
        {"write preconditions",   testWriteGate},
        {"saved files",           testSafeFile},
        {"SecurityAccess",        testSecurityAccess},
        {"UnlockECU tool",        testUnlockTool},
        {"serial link",           testSerial},
        {"ELM327 on the wire",    testElm},
        {"OpenPort on the wire",  testOpenPort},
    };
    for (const auto& s : suites) {
        int before = g_failed;
        std::printf("%s...\n", s.first);
        std::fflush(stdout);
        s.second();
        if (g_failed == before) std::printf("  ok\n");
    }
    std::printf("\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
