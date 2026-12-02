// Unit tests: drive Queue with hand-built host PDUs, check the controller's
// answers byte by byte.  `unit --corpus DIR` also writes the sessions as fuzz seeds.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "../src/proto.h"
#include "../src/target.h"

using namespace nvmf;
using Bytes = std::vector<uint8_t>;

static int g_fail = 0, g_checks = 0;
static std::string g_corpus;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char* kNqn = "nqn.2026-12.io.github.other-now:nano-nvmeof";
static const char* kHost = "nqn.2014-08.org.nvmexpress:uuid:test-host";

// ---------------------------------------------------------------- PDU builders
static Bytes icreq() {
  Bytes b(128, 0);
  b[0] = kICReq; b[2] = 128; put32(&b[4], 128);
  put32(&b[12], 0);   // MAXR2T
  return b;
}
struct Sqe { uint8_t b[64] = {}; };
static Sqe sqe(uint8_t op, uint16_t cid, uint32_t nsid = 0) {
  Sqe s; s.b[0] = op; put16(s.b + 2, cid); put32(s.b + 4, nsid); return s;
}
static void sgl(Sqe& s, uint8_t type, uint32_t len) { put32(s.b + 32, len); s.b[39] = type; }
static void setcdw(Sqe& s, int n, uint32_t v) { put32(s.b + 4 * n, v); }
static Bytes capsule(const Sqe& s, const Bytes& data = {}) {
  Bytes b(72, 0);
  b[0] = kCapsuleCmd; b[2] = 72; b[3] = data.empty() ? 0 : 72;
  put32(&b[4], uint32_t(72 + data.size()));
  std::memcpy(&b[8], s.b, 64);
  b.insert(b.end(), data.begin(), data.end());
  return b;
}
static Bytes h2c(uint16_t cid, uint16_t ttag, uint32_t off, const uint8_t* d, uint32_t n, bool last) {
  Bytes b(24, 0);
  b[0] = kH2CData; b[1] = last ? kFlagLastPdu : 0; b[2] = 24; b[3] = 24;
  put32(&b[4], 24 + n); put16(&b[8], cid); put16(&b[10], ttag); put32(&b[12], off); put32(&b[16], n);
  b.insert(b.end(), d, d + n);
  return b;
}
static Sqe connect_sqe(uint16_t cid, uint16_t qid, uint16_t sqsize) {
  Sqe s = sqe(kFabrics, cid);
  s.b[4] = kFctConnect;
  put16(s.b + 42, qid); put16(s.b + 44, sqsize);
  sgl(s, kSglInCapsule, 1024);
  return s;
}
static Bytes connect_data(uint16_t cntlid, const char* subnqn, const char* host = kHost) {
  Bytes d(1024, 0);
  put16(&d[16], cntlid);
  std::memcpy(&d[256], subnqn, strlen(subnqn));
  std::memcpy(&d[512], host, strlen(host));
  return d;
}

// ---------------------------------------------------------------- host side
struct Rx { uint8_t type; Bytes hdr, data; };
struct Host {
  Queue q;
  Bytes sent, rx;
  std::vector<Rx> pdus;
  explicit Host(Target& t) : q(t, "127.0.0.1") {}
  void send(const Bytes& b, size_t chunk = 0) {
    sent.insert(sent.end(), b.begin(), b.end());
    if (!chunk) chunk = b.size();
    for (size_t i = 0; i < b.size(); i += chunk) q.feed(b.data() + i, std::min(chunk, b.size() - i));
    rx.insert(rx.end(), q.out().begin(), q.out().end());
    q.out().clear();
    while (rx.size() >= 8 && rx.size() >= get32(&rx[4])) {
      uint32_t plen = get32(&rx[4]), hlen = rx[2], pdo = rx[3];
      Rx r{rx[0], Bytes(rx.begin(), rx.begin() + hlen), {}};
      if (pdo) r.data.assign(rx.begin() + pdo, rx.begin() + plen);
      pdus.push_back(r);
      rx.erase(rx.begin(), rx.begin() + plen);
    }
  }
  Rx pop() { CHECK(!pdus.empty()); if (pdus.empty()) return {}; Rx r = pdus.front(); pdus.erase(pdus.begin()); return r; }
  // Pops a CapsuleResp; returns status (without phase), result in *res.
  uint16_t resp(uint16_t cid, uint64_t* res = nullptr) {
    Rx r = pop();
    CHECK(r.type == kCapsuleResp);
    if (r.type != kCapsuleResp) return 0xffff;
    CHECK(get16(&r.hdr[8 + 12]) == cid);
    if (res) *res = get64(&r.hdr[8]);
    return get16(&r.hdr[8 + 14]) >> 1;
  }
  // Fuzz seed: chunk byte 0, this connection's bytes, optionally a second
  // connection after the separator (see fuzz/fuzz_queue.cpp).
  void save(const char* name, const Host* second = nullptr) {
    if (g_corpus.empty()) return;
    Bytes f{0};
    f.insert(f.end(), sent.begin(), sent.end());
    if (second) {
      const uint8_t sep[4] = {0xff, 'Q', '2', 0xff};
      f.insert(f.end(), sep, sep + 4);
      f.insert(f.end(), second->sent.begin(), second->sent.end());
    }
    std::ofstream(g_corpus + "/" + name, std::ios::binary).write(reinterpret_cast<const char*>(f.data()), std::streamsize(f.size()));
  }
};

static TargetConfig cfg() { TargetConfig c; c.nqn = kNqn; c.icd = 8192; c.maxh2cdata = 16384; return c; }

// ICReq + admin Connect + CC.EN=1 + Number of Queues; returns cntlid.
static uint16_t bring_up_admin(Host& h, uint16_t nq = 4) {
  h.send(icreq());
  Rx ic = h.pop();
  CHECK(ic.type == kICResp);
  h.send(capsule(connect_sqe(1, 0, 31), connect_data(0xffff, kNqn)));
  uint64_t res = 0;
  CHECK(h.resp(1, &res) == 0);
  uint16_t cntlid = uint16_t(res);
  Sqe ps = sqe(kFabrics, 2); ps.b[4] = kFctPropSet; put32(ps.b + 44, kRegCc); put64(ps.b + 48, 1);
  h.send(capsule(ps));
  CHECK(h.resp(2) == 0);
  Sqe sf = sqe(kAdmSetFeatures, 3); setcdw(sf, 10, 0x07); setcdw(sf, 11, uint32_t(nq - 1) | (uint32_t(nq - 1) << 16));
  h.send(capsule(sf));
  CHECK(h.resp(3, &res) == 0);
  return cntlid;
}

static void bring_up_io(Host& h, uint16_t cntlid, uint16_t qid) {
  h.send(icreq());
  h.pop();
  h.send(capsule(connect_sqe(1, qid, 127), connect_data(cntlid, kNqn)));
  CHECK(h.resp(1) == 0);
}

// ---------------------------------------------------------------- tests
static void test_icresp() {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host h(t);
  h.send(icreq());
  Rx r = h.pop();
  CHECK(r.type == kICResp && r.hdr.size() == 128);
  CHECK(get32(&r.hdr[12]) == 16384);   // MAXH2CDATA
  CHECK(r.hdr[11] == 0);               // no digests
}

static void test_admin_bringup_and_identify() {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host h(t);
  uint16_t cntlid = bring_up_admin(h);
  CHECK(cntlid >= 1);
  Sqe pg = sqe(kFabrics, 4); pg.b[4] = kFctPropGet; pg.b[40] = 1; put32(pg.b + 44, kRegCap);
  h.send(capsule(pg));
  uint64_t cap = 0;
  CHECK(h.resp(4, &cap) == 0 && (cap & 0xffff) == 127);
  Sqe id = sqe(kAdmIdentify, 5); setcdw(id, 10, 1); sgl(id, kSglTransport, 4096);
  h.send(capsule(id));
  Rx d = h.pop();
  CHECK(d.type == kC2HData && d.data.size() == 4096 && (d.hdr[1] & kFlagLastPdu));
  CHECK(get16(&d.data[78]) == cntlid);
  CHECK(d.data[77] == 8);                                  // MDTS
  CHECK(std::string(reinterpret_cast<char*>(&d.data[768])) == kNqn);
  CHECK(get32(&d.data[1792]) == (64 + 8192) / 16);          // IOCCSZ
  CHECK(h.resp(5) == 0);
  Sqe ns = sqe(kAdmIdentify, 6, 1); setcdw(ns, 10, 0); sgl(ns, kSglTransport, 4096);
  h.send(capsule(ns));
  d = h.pop();
  CHECK(get64(&d.data[0]) == (1 << 20) / 512 && d.data[130] == 9);
  CHECK(h.resp(6) == 0);
  // Unknown opcode -> Invalid Opcode with DNR.
  h.send(capsule(sqe(0x55, 7)));
  CHECK(h.resp(7) == (kScInvalidOpcode | kScDnr));
  // AER is parked: no response at all.
  h.send(capsule(sqe(kAdmAsyncEvent, 8)));
  CHECK(h.pdus.empty());
  h.save("admin_bringup");
}

static void test_commands_before_enable_rejected() {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host h(t);
  h.send(icreq()); h.pop();
  h.send(capsule(connect_sqe(1, 0, 31), connect_data(0xffff, kNqn)));
  CHECK(h.resp(1) == 0);
  Sqe id = sqe(kAdmIdentify, 2); setcdw(id, 10, 1); sgl(id, kSglTransport, 4096);
  h.send(capsule(id));
  CHECK(h.resp(2) == (kScCmdSeqError | kScDnr));
}

static void test_io_inline_and_r2t(size_t chunk) {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host a(t);
  uint16_t cntlid = bring_up_admin(a);
  Host io(t);
  bring_up_io(io, cntlid, 1);

  // 4 KiB in-capsule write at LBA 8.
  Bytes w1(4096);
  for (size_t i = 0; i < w1.size(); i++) w1[i] = uint8_t(i * 7 + 1);
  Sqe s = sqe(kIoWrite, 10, 1); setcdw(s, 10, 8); setcdw(s, 12, 7); sgl(s, kSglInCapsule, 4096);
  io.send(capsule(s, w1), chunk);
  CHECK(io.resp(10) == 0);

  // 40 KiB write via R2T (> ICD), H2CData split into 16K+16K+8K (MAXH2CDATA = 16K),
  // with a read capsule interleaved between the R2T and the data.
  Bytes w2(40960);
  for (size_t i = 0; i < w2.size(); i++) w2[i] = uint8_t(i * 13 + 5);
  Sqe s2 = sqe(kIoWrite, 11, 1); setcdw(s2, 10, 100); setcdw(s2, 12, 79); sgl(s2, kSglTransport, 40960);
  io.send(capsule(s2), chunk);
  Rx r2t = io.pop();
  CHECK(r2t.type == kR2T && get16(&r2t.hdr[8]) == 11 && get32(&r2t.hdr[16]) == 40960);
  uint16_t ttag = get16(&r2t.hdr[10]);
  Sqe rd = sqe(kIoRead, 12, 1); setcdw(rd, 10, 8); setcdw(rd, 12, 7); sgl(rd, kSglTransport, 4096);
  io.send(capsule(rd), chunk);
  Rx d = io.pop();
  CHECK(d.type == kC2HData && d.data == w1);
  CHECK(io.resp(12) == 0);
  io.send(h2c(11, ttag, 0, w2.data(), 16384, false), chunk);
  io.send(h2c(11, ttag, 16384, w2.data() + 16384, 16384, false), chunk);
  CHECK(io.pdus.empty());
  io.send(h2c(11, ttag, 32768, w2.data() + 32768, 8192, true), chunk);
  CHECK(io.resp(11) == 0);
  Sqe rd2 = sqe(kIoRead, 13, 1); setcdw(rd2, 10, 100); setcdw(rd2, 12, 79); sgl(rd2, kSglTransport, 40960);
  io.send(capsule(rd2), chunk);
  d = io.pop();
  CHECK(d.data == w2);
  CHECK(io.resp(13) == 0);
  // Flush, LBA past the end, SGL length != NLB.
  io.send(capsule(sqe(kIoFlush, 14, 1)), chunk);
  CHECK(io.resp(14) == 0);
  Sqe bad = sqe(kIoRead, 15, 1); setcdw(bad, 10, 2047); setcdw(bad, 12, 1); sgl(bad, kSglTransport, 1024);
  io.send(capsule(bad), chunk);
  CHECK(io.resp(15) == (kScLbaRange | kScDnr));
  Sqe bad2 = sqe(kIoRead, 16, 1); setcdw(bad2, 10, 0); setcdw(bad2, 12, 0); sgl(bad2, kSglTransport, 4096);
  io.send(capsule(bad2), chunk);
  CHECK(io.resp(16) == (kScSglInvalidLen | kScDnr));
  CHECK(io.q.stats().r2t == 1 && io.q.stats().inline_writes == 1);
  if (chunk == 0) a.save("io_session", &io);
}

static void test_io_connect_rules() {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host a(t);
  uint16_t cntlid = bring_up_admin(a, 2);
  { Host io(t); io.send(icreq()); io.pop();   // unknown controller
    io.send(capsule(connect_sqe(1, 1, 127), connect_data(uint16_t(cntlid + 9), kNqn)));
    CHECK(io.resp(1) == (kScConnectInvalidParam | kScDnr)); }
  { Host io(t); io.send(icreq()); io.pop();   // qid beyond the granted 2
    io.send(capsule(connect_sqe(1, 3, 127), connect_data(cntlid, kNqn)));
    CHECK(io.resp(1) == (kScConnectInvalidParam | kScDnr)); }
  { Host io(t); io.send(icreq()); io.pop();   // different host NQN
    io.send(capsule(connect_sqe(1, 1, 127), connect_data(cntlid, kNqn, "nqn.other")));
    CHECK(io.resp(1) == (kScConnectInvalidParam | kScDnr)); }
  { Host io(t); io.send(icreq()); io.pop();   // sqsize above MQES
    io.send(capsule(connect_sqe(1, 1, 500), connect_data(cntlid, kNqn)));
    CHECK(io.resp(1) == (kScConnectInvalidParam | kScDnr)); }
  { Host io(t); io.send(icreq()); io.pop();   // wrong subsystem
    io.send(capsule(connect_sqe(1, 1, 127), connect_data(cntlid, "nqn.nope")));
    CHECK(io.resp(1) == (kScConnectInvalidParam | kScDnr)); }
}

static void test_discovery() {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host h(t);
  h.send(icreq()); h.pop();
  h.send(capsule(connect_sqe(1, 0, 31), connect_data(0xffff, kDiscoveryNqn)));
  CHECK(h.resp(1) == 0);
  Sqe ps = sqe(kFabrics, 2); ps.b[4] = kFctPropSet; put32(ps.b + 44, kRegCc); put64(ps.b + 48, 1);
  h.send(capsule(ps)); CHECK(h.resp(2) == 0);
  Sqe lp = sqe(kAdmGetLogPage, 3); setcdw(lp, 10, 0x70 | ((2048 / 4 - 1) << 16)); sgl(lp, kSglTransport, 2048);
  h.send(capsule(lp));
  Rx d = h.pop();
  CHECK(d.type == kC2HData && d.data.size() == 2048);
  CHECK(get64(&d.data[8]) == 1);                                    // NUMREC
  CHECK(d.data[1024] == 3 && d.data[1026] == 2);                    // TCP, NVM subsystem
  CHECK(std::string(reinterpret_cast<char*>(&d.data[1024 + 256])) == kNqn);         // SUBNQN
  CHECK(std::string(reinterpret_cast<char*>(&d.data[1024 + 512])) == "127.0.0.1");   // TRADDR, NUL-padded
  CHECK(h.resp(3) == 0);
  // Discovery controllers have no namespaces.
  Sqe ns = sqe(kAdmIdentify, 4, 1); sgl(ns, kSglTransport, 4096);
  h.send(capsule(ns));
  CHECK(h.resp(4) == (kScInvalidField | kScDnr));
  h.save("discovery");
}

// Malformed streams must end in a C2HTermReq with the right FES, then silence.
static void expect_term(const Bytes& stream, uint16_t fes, const char* what, bool skip_ic = false) {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host h(t);
  if (!skip_ic) { h.send(icreq()); h.pop(); }
  h.send(stream);
  static int n = 0;
  std::string name = "malformed_" + std::to_string(n++);
  h.save(name.c_str());
  bool ok = !h.pdus.empty() && h.pdus.back().type == kC2HTermReq && get16(&h.pdus.back().hdr[8]) == fes && h.q.closed();
  if (!ok) fprintf(stderr, "  term case: %s\n", what);
  CHECK(ok);
  h.send(icreq());           // ignored after close
  CHECK(h.pdus.empty() || h.pdus.back().type == kC2HTermReq);
}

static void test_malformed() {
  Bytes b = icreq(); b[0] = 0x07;                         // C2HData from a host
  expect_term(b, kFesInvalidHeader, "host sends a controller-only PDU type", true);
  b = capsule(sqe(kAdmKeepAlive, 1)); b[2] = 64;          // wrong HLEN
  expect_term(b, kFesInvalidHeader, "capsule hlen 64");
  b = capsule(sqe(kAdmKeepAlive, 1)); put32(&b[4], 0xffffffff);   // PLEN 4 GiB
  expect_term(b, kFesDataLimit, "plen 4 GiB");
  b = capsule(sqe(kAdmKeepAlive, 1)); b[1] = kFlagHdgst;  // digest not negotiated
  expect_term(b, kFesInvalidHeader, "unnegotiated header digest");
  b = capsule(sqe(kAdmKeepAlive, 1)); put32(&b[4], 60);   // PLEN < HLEN
  expect_term(b, kFesInvalidHeader, "plen < hlen");
  b = capsule(sqe(kAdmKeepAlive, 1), Bytes(16)); b[3] = 100;   // PDO beyond PLEN
  expect_term(b, kFesInvalidHeader, "pdo > plen");
  b = capsule(sqe(kAdmKeepAlive, 1));                     // capsule before ICReq
  expect_term(b, kFesPduSequence, "capsule before icreq", true);
  Bytes two = icreq(); Bytes ic2 = icreq(); two.insert(two.end(), ic2.begin(), ic2.end());
  expect_term(two, kFesPduSequence, "second icreq", true);
  uint8_t d[8] = {};
  expect_term(h2c(1, 0, 0, d, 8, true), kFesInvalidHeader, "h2cdata without r2t");
}

static void test_h2c_out_of_range() {
  Target t(cfg(), make_ram_backend(1 << 20));
  Host a(t);
  uint16_t cntlid = bring_up_admin(a);
  Host io(t);
  bring_up_io(io, cntlid, 1);
  Sqe s = sqe(kIoWrite, 20, 1); setcdw(s, 12, 31); sgl(s, kSglTransport, 16384);
  io.send(capsule(s));
  Rx r2t = io.pop();
  Bytes d(8192);
  io.send(h2c(20, get16(&r2t.hdr[10]), 12288, d.data(), 8192, true));   // ends past 16 KiB
  CHECK(!io.pdus.empty() && io.pdus.back().type == kC2HTermReq && get16(&io.pdus.back().hdr[8]) == kFesDataOutOfRange);
}

int main(int argc, char** argv) {
  if (argc == 3 && std::string(argv[1]) == "--corpus") g_corpus = argv[2];
  test_icresp();
  test_admin_bringup_and_identify();
  test_commands_before_enable_rejected();
  test_io_inline_and_r2t(0);
  test_io_inline_and_r2t(1);    // byte-at-a-time: same answers
  test_io_inline_and_r2t(7);
  test_io_connect_rules();
  test_discovery();
  test_malformed();
  test_h2c_out_of_range();
  printf("%d/%d checks passed\n", g_checks - g_fail, g_checks);
  return g_fail ? 1 : 0;
}
