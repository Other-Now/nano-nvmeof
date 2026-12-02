#include "target.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "proto.h"

namespace nvmf {

// ------------------------------------------------------------------ Target

Target::Target(TargetConfig cfg, std::unique_ptr<Backend> ns) : cfg_(std::move(cfg)), ns_(std::move(ns)) {}

std::shared_ptr<Controller> Target::create_ctrl(bool discovery, const std::string& hostnqn) {
  std::lock_guard<std::mutex> g(mu_);
  // Dynamic controller model: CNTLIDs 1..0xFFEF, skipping ones still alive.
  for (int tries = 0; tries < 0xFFEF; tries++) {
    uint16_t id = next_cntlid_;
    next_cntlid_ = next_cntlid_ >= 0xFFEF ? 1 : uint16_t(next_cntlid_ + 1);
    if (ctrls_.count(id)) continue;
    auto c = std::make_shared<Controller>();
    c->cntlid = id;
    c->discovery = discovery;
    c->hostnqn = hostnqn;
    ctrls_[id] = c;
    return c;
  }
  return nullptr;
}

std::shared_ptr<Controller> Target::find_ctrl(uint16_t cntlid) {
  std::lock_guard<std::mutex> g(mu_);
  auto it = ctrls_.find(cntlid);
  return it == ctrls_.end() ? nullptr : it->second;
}

void Target::remove_ctrl(uint16_t cntlid) {
  std::lock_guard<std::mutex> g(mu_);
  ctrls_.erase(cntlid);
}

// ------------------------------------------------------------------ Queue

namespace {
inline uint8_t sqe_op(const uint8_t* s) { return s[0]; }
inline uint16_t sqe_cid(const uint8_t* s) { return get16(s + 2); }
inline uint32_t sqe_nsid(const uint8_t* s) { return get32(s + 4); }
inline uint32_t cdw(const uint8_t* s, int n) { return get32(s + 4 * n); }   // cdw10 = cdw(s,10)
inline uint8_t sgl_type(const uint8_t* s) { return s[24 + 15]; }
inline uint64_t sgl_addr(const uint8_t* s) { return get64(s + 24); }
inline uint32_t sgl_len(const uint8_t* s) { return get32(s + 24 + 8); }

// Data direction: bits 1:0 of the opcode (of FCTYPE for fabrics commands).
// 01 = host to controller, 10 = controller to host.
inline int xfer_dir(const uint8_t* s) { return (s[0] == kFabrics ? s[4] : s[0]) & 3; }

size_t cstrnlen(const uint8_t* p, size_t max) {
  size_t n = 0;
  while (n < max && p[n]) n++;
  return n;
}
}  // namespace

Queue::Queue(Target& t, std::string local_addr)
    : t_(t), local_addr_(std::move(local_addr)),
      parser_(std::max<uint32_t>({8192u, t.cfg().icd, t.cfg().maxh2cdata})),
      pending_(t.cfg().mqes + 1u) {}

Queue::~Queue() {
  if (t_.cfg().verbose && connected_)
    fprintf(stderr, "queue cntlid=%u qid=%u closed: cmds=%llu reads=%llu writes=%llu (r2t=%llu inline=%llu) flush=%llu errors=%llu\n",
            ctrl_ ? ctrl_->cntlid : 0, qid_, (unsigned long long)st_.cmds, (unsigned long long)st_.reads,
            (unsigned long long)st_.writes, (unsigned long long)st_.r2t, (unsigned long long)st_.inline_writes,
            (unsigned long long)st_.flushes, (unsigned long long)st_.errors);
  // The admin queue owns the controller's lifetime (I/O queues hold refs).
  if (ctrl_ && qid_ == 0) t_.remove_ctrl(ctrl_->cntlid);
}

void Queue::feed(const uint8_t* p, size_t n) {
  if (closed_) return;
  parser_.push(p, n);
  Pdu pdu;
  while (!closed_) {
    ParseStatus s = parser_.next(pdu);
    if (s == ParseStatus::kNeedMore) break;
    if (s == ParseStatus::kError) {
      // Echo back whatever of the bad header we have (at most 8 bytes is
      // guaranteed: the parser stops at the common header).
      uint8_t hdr[8] = {};
      terminate(parser_.fes(), parser_.fei(), hdr, 0);
      break;
    }
    on_pdu(pdu);
  }
}

void Queue::on_pdu(const Pdu& p) {
  if (!ic_done_ && p.type != kICReq) return terminate(kFesPduSequence, 0, p.hdr, p.hlen);
  switch (p.type) {
    case kICReq: return on_icreq(p);
    case kH2CTermReq: closed_ = true; return;   // host gave up on the connection
    case kCapsuleCmd: return on_capsule(p);
    case kH2CData: return on_h2cdata(p);
  }
}

void Queue::on_icreq(const Pdu& p) {
  if (ic_done_) return terminate(kFesPduSequence, 0, p.hdr, p.hlen);
  const uint8_t* h = p.hdr;
  if (get16(h + 8) != 0) return terminate(kFesInvalidHeader, 8, h, p.hlen);   // PFV
  if (h[10] > 31) return terminate(kFesInvalidHeader, 10, h, p.hlen);         // HPDA
  // h[11] = requested digests.  We answer "none"; a host that insisted on
  // digests (nvme connect -g/-G) sees the mismatch and disconnects.
  uint8_t r[kHlenIC] = {};
  r[0] = kICResp; r[2] = kHlenIC; put32(r + 4, kHlenIC);
  put16(r + 8, 0);            // PFV 0
  r[10] = 0;                  // CPDA: data immediately follows the header
  r[11] = 0;                  // no digests
  put32(r + 12, t_.cfg().maxh2cdata);
  out_.insert(out_.end(), r, r + sizeof r);
  ic_done_ = true;
}

void Queue::respond(uint16_t cid, Status s) {
  uint8_t r[8 + 16] = {};
  r[0] = kCapsuleResp; r[2] = kHlenResp; put32(r + 4, sizeof r);
  uint8_t* cqe = r + 8;
  put64(cqe + 0, s.result);
  put16(cqe + 8, sqhd_);
  put16(cqe + 10, qid_);
  put16(cqe + 12, cid);
  put16(cqe + 14, uint16_t(s.sc << 1));
  out_.insert(out_.end(), r, r + sizeof r);
  if (s.sc != kScSuccess) {
    st_.errors++;
    if (t_.cfg().verbose) fprintf(stderr, "status qid=%u cid=%u opc=0x%02x cdw10=0x%x sc=0x%x\n", qid_, cid, last_opc_,
                                  last_cdw10_, s.sc);
  }
}

void Queue::terminate(uint16_t fes, uint32_t fei, const uint8_t* bad_hdr, size_t bad_len) {
  bad_len = std::min<size_t>(bad_len, kTermMaxPlen - kHlenTerm);
  uint8_t r[kTermMaxPlen] = {};
  r[0] = kC2HTermReq; r[2] = kHlenTerm; put32(r + 4, uint32_t(kHlenTerm + bad_len));
  put16(r + 8, fes);
  put32(r + 10, fei);
  if (bad_len) std::memcpy(r + kHlenTerm, bad_hdr, bad_len);
  out_.insert(out_.end(), r, r + kHlenTerm + bad_len);
  if (t_.cfg().verbose) fprintf(stderr, "qid=%u: C2HTermReq fes=%u fei=%u, closing\n", qid_, fes, fei);
  closed_ = true;
}

void Queue::on_capsule(const Pdu& p) {
  const uint8_t* sqe = p.hdr + 8;
  const uint16_t cid = sqe_cid(sqe);
  last_opc_ = sqe_op(sqe);
  last_cdw10_ = cdw(sqe, 10);
  st_.cmds++;
  // SQ head pointer reported in every completion (SQ flow control).
  if (connected_) sqhd_ = uint16_t((sqhd_ + 1) % (uint32_t(sqsize_) + 1));

  const int dir = xfer_dir(sqe);
  const uint32_t len = sgl_len(sqe);
  const uint8_t type = sgl_type(sqe);
  const uint32_t max_xfer = 4096u << t_.cfg().mdts;

  if (len == 0) {
    if (p.datalen) return respond(cid, {kScSglInvalidLen | kScDnr});
    // No data: async event requests are parked (completed only by an event).
    if (connected_ && qid_ == 0 && sqe_op(sqe) == kAdmAsyncEvent) {
      if (aer_outstanding_ >= 4) return respond(cid, {0x105 | kScDnr});   // AER limit exceeded
      aer_outstanding_++;
      return;
    }
    return respond(cid, exec(sqe, nullptr, nullptr, 0));
  }
  if (len > max_xfer || dir == 0 || dir == 3) return respond(cid, {kScInvalidField | kScDnr});

  if (dir == 1) {   // host -> controller
    if (type == kSglInCapsule) {
      // In-capsule data: offset 0 (ICDOFF is 0), length must match the PDU,
      // and stay within what we advertised (8 KiB on the admin queue).
      uint32_t limit = qid_ == 0 ? 8192 : t_.cfg().icd;
      if (sgl_addr(sqe) != 0 || len != p.datalen || len > limit)
        return respond(cid, {kScSglInvalidLen | kScDnr});
      if (sqe_op(sqe) == kIoWrite) st_.inline_writes++;
      return respond(cid, exec(sqe, p.data, nullptr, len));
    }
    if (type != kSglTransport || p.datalen) return respond(cid, {kScSglInvalidType | kScDnr});
    // Ask for the data: R2T with a transfer tag naming a pending slot.
    auto it = std::find_if(pending_.begin(), pending_.end(), [](const Pending& x) { return !x.used; });
    if (it == pending_.end()) return respond(cid, {kScInternal});
    it->used = true; it->cid = cid; it->got = 0;
    std::memcpy(it->sqe, sqe, 64);
    it->buf.resize(len);
    const uint16_t ttag = uint16_t(it - pending_.begin());
    uint8_t r[kHlenR2T] = {};
    r[0] = kR2T; r[2] = kHlenR2T; put32(r + 4, kHlenR2T);
    put16(r + 8, cid); put16(r + 10, ttag); put32(r + 12, 0); put32(r + 16, len);
    out_.insert(out_.end(), r, r + sizeof r);
    st_.r2t++;
    return;
  }

  // controller -> host: build C2HData header + payload in place, then the CQE.
  if (type != kSglTransport || p.datalen) return respond(cid, {kScSglInvalidType | kScDnr});
  const size_t at = out_.size();
  out_.resize(at + kHlenData + len);
  uint8_t* h = out_.data() + at;
  std::memset(h, 0, kHlenData);
  Status s = exec(sqe, nullptr, h + kHlenData, len);
  if (s.sc != kScSuccess) {
    out_.resize(at);
    return respond(cid, s);
  }
  h = out_.data() + at;
  h[0] = kC2HData; h[1] = kFlagLastPdu; h[2] = kHlenData; h[3] = kHlenData;
  put32(h + 4, kHlenData + len);
  put16(h + 8, cid); put32(h + 12, 0); put32(h + 16, len);
  respond(cid, s);
}

void Queue::on_h2cdata(const Pdu& p) {
  const uint8_t* h = p.hdr;
  const uint16_t cccid = get16(h + 8), ttag = get16(h + 10);
  const uint32_t datao = get32(h + 12), datal = get32(h + 16);
  if (ttag >= pending_.size() || !pending_[ttag].used || pending_[ttag].cid != cccid)
    return terminate(kFesInvalidHeader, 10, h, p.hlen);
  Pending& w = pending_[ttag];
  if (datal != p.datalen) return terminate(kFesInvalidHeader, 16, h, p.hlen);
  if (datal > t_.cfg().maxh2cdata) return terminate(kFesDataLimit, 16, h, p.hlen);
  // In order, inside the R2T window (we issue one R2T for the whole command).
  if (datao != w.got || uint64_t(datao) + datal > w.buf.size()) return terminate(kFesDataOutOfRange, 12, h, p.hlen);
  std::memcpy(w.buf.data() + datao, p.data, datal);
  w.got += datal;
  const bool last = p.flags & kFlagLastPdu;
  if (w.got < w.buf.size()) {
    if (last) return terminate(kFesInvalidHeader, 1, h, p.hlen);
    return;
  }
  if (!last) return terminate(kFesInvalidHeader, 1, h, p.hlen);
  Status s = exec(w.sqe, w.buf.data(), nullptr, uint32_t(w.buf.size()));
  w.used = false;
  if (w.buf.capacity() > (1u << 20)) std::vector<uint8_t>().swap(w.buf);
  respond(cccid, s);
}

Queue::Status Queue::exec(const uint8_t* sqe, const uint8_t* in, uint8_t* outbuf, uint32_t len) {
  if (sqe_op(sqe) == kFabrics) return exec_fabrics(sqe, in, len);
  if (!connected_) return {kScCmdSeqError | kScDnr};
  {
    std::lock_guard<std::mutex> g(ctrl_->mu);
    if (!(ctrl_->csts & 1)) return {kScCmdSeqError | kScDnr};   // controller not enabled
  }
  return qid_ == 0 ? exec_admin(sqe, outbuf, len) : exec_io(sqe, in, outbuf, len);
}

// ---- Fabrics: Connect / Property Get / Property Set
Queue::Status Queue::exec_fabrics(const uint8_t* sqe, const uint8_t* in, uint32_t len) {
  const uint8_t fct = sqe[4];
  if (fct == kFctConnect) return connect(sqe, in, len);
  if (!connected_) return {kScCmdSeqError | kScDnr};
  if (qid_ != 0) return {kScInvalidOpcode | kScDnr};   // properties live on the admin queue
  const bool eight = sqe[40] & 1;
  const uint32_t off = get32(sqe + 44);
  std::lock_guard<std::mutex> g(ctrl_->mu);
  if (fct == kFctPropGet) {
    switch (off) {
      case kRegCap: {
        if (!eight) return {kScInvalidField | kScDnr};
        uint64_t cap = t_.cfg().mqes;          // MQES
        cap |= 1ull << 16;                     // CQR: contiguous queues required
        cap |= 15ull << 24;                    // TO: 7.5 s
        cap |= 1ull << 37;                     // CSS: NVM command set
        return {kScSuccess, cap};              // MPSMIN = MPSMAX = 0 (4 KiB)
      }
      case kRegVs: return {kScSuccess, 0x00010300};   // NVMe 1.3
      case kRegCc: return {kScSuccess, ctrl_->cc};
      case kRegCsts: return {kScSuccess, ctrl_->csts};
      default: return {kScInvalidField | kScDnr};
    }
  }
  if (fct == kFctPropSet) {
    if (off != kRegCc || eight) return {kScInvalidField | kScDnr};
    const uint32_t cc = uint32_t(get64(sqe + 48));
    const bool was_en = ctrl_->cc & 1, en = cc & 1;
    ctrl_->cc = cc;
    if (en && !was_en) ctrl_->csts |= 1;       // RDY
    if (!en && was_en) ctrl_->csts = 0;        // reset
    if ((cc >> 14) & 3) ctrl_->csts = (ctrl_->csts & ~0xcu) | 0x8;   // SHST: shutdown complete
    return {kScSuccess};
  }
  return {kScInvalidOpcode | kScDnr};
}

Queue::Status Queue::connect(const uint8_t* sqe, const uint8_t* data, uint32_t len) {
  if (connected_) return {kScCmdSeqError | kScDnr};
  if (!data || len != 1024) return {kScSglInvalidLen | kScDnr};
  const uint16_t recfmt = get16(sqe + 40), qid = get16(sqe + 42), sqsize = get16(sqe + 44);
  if (recfmt != 0) return {kScConnectInvalidParam | kScDnr};
  // SQSIZE is 0-based and must allow at least 2 entries; MQES bounds it.
  if (sqsize < 1 || sqsize > t_.cfg().mqes) return {kScConnectInvalidParam | kScDnr, (1ull << 16) | 44};
  const uint16_t cntlid = get16(data + 16);
  const std::string subnqn(reinterpret_cast<const char*>(data + 256), cstrnlen(data + 256, 256));
  const std::string hostnqn(reinterpret_cast<const char*>(data + 512), cstrnlen(data + 512, 256));
  const bool disc = subnqn == kDiscoveryNqn;
  if (!disc && subnqn != t_.cfg().nqn) return {kScConnectInvalidParam | kScDnr, (1ull << 16) | 256};

  std::shared_ptr<Controller> c;
  if (qid == 0) {
    c = t_.create_ctrl(disc, hostnqn);
    if (!c) return {kScInternal};
    std::lock_guard<std::mutex> g(c->mu);
    c->kato = get32(sqe + 48);
  } else {
    // I/O queue: must name a live, enabled, non-discovery controller of the
    // same host, and a queue ID it was granted.
    c = t_.find_ctrl(cntlid);
    if (!c || c->discovery || c->hostnqn != hostnqn) return {kScConnectInvalidParam | kScDnr, (1ull << 16) | 16};
    std::lock_guard<std::mutex> g(c->mu);
    if (!(c->csts & 1) || qid > c->nr_io_queues) return {kScConnectInvalidParam | kScDnr, 42};
  }
  ctrl_ = c;
  qid_ = qid;
  sqsize_ = sqsize;
  sqhd_ = 1 % (sqsize_ + 1u);   // this Connect was the first entry consumed
  connected_ = true;
  if (t_.cfg().verbose)
    fprintf(stderr, "connect: %s qid=%u sqsize=%u cntlid=%u host=%s\n", disc ? "discovery" : "nvm", qid,
            sqsize, c->cntlid, hostnqn.c_str());
  return {kScSuccess, c->cntlid};
}

// ---- Admin
void Queue::identify_ctrl(uint8_t* b) {
  const auto& cfg = t_.cfg();
  const bool disc = ctrl_->discovery;
  put16(b + 0, 0);                              // VID (0: no host quirks apply)
  putstr(b + 4, 20, cfg.serial.c_str());
  putstr(b + 24, 40, "nano-nvmeof");
  putstr(b + 64, 8, "0.1");
  b[72] = 6;                                    // RAB
  b[77] = cfg.mdts;
  put16(b + 78, ctrl_->cntlid);
  put32(b + 80, 0x00010300);
  b[111] = disc ? 2 : 1;                        // CNTRLTYPE: discovery / I/O
  b[258] = 3;                                   // ACL
  b[259] = 3;                                   // AERL (4 outstanding)
  b[261] = 1 << 2;                              // LPA: extended Get Log Page (LPO/NUMDU)
  put16(b + 320, 10);                           // KAS: 100 ms units
  b[512] = 0x66;                                // SQES
  b[513] = 0x44;                                // CQES
  put16(b + 514, uint16_t(cfg.mqes + 1));       // MAXCMD
  put32(b + 516, disc ? 0 : 1);                 // NN
  b[525] = disc ? 0 : 1;                        // VWC: volatile write cache -> host sends Flush
  put32(b + 536, (1u << 0) | (1u << 20));       // SGLS: supported, offset (in-capsule) SGLs
  putstr(b + 768, 256, disc ? kDiscoveryNqn : cfg.nqn.c_str(), '\0');
  const uint32_t icd = disc ? 0 : cfg.icd;
  put32(b + 1792, (64 + icd) / 16);             // IOCCSZ
  put32(b + 1796, 1);                           // IORCSZ
  put16(b + 1800, 0);                           // ICDOFF
  b[1803] = 1;                                  // MSDBD
}

void Queue::discovery_log(std::vector<uint8_t>& page) {
  page.assign(1024 + 1024, 0);
  put64(page.data() + 0, t_.discovery_genctr());
  put64(page.data() + 8, 1);                    // NUMREC
  uint8_t* e = page.data() + 1024;
  e[0] = 3;                                     // TRTYPE: TCP
  e[1] = local_addr_.find(':') != std::string::npos ? 2 : 1;   // ADRFAM: IPv6 / IPv4
  e[2] = 2;                                     // SUBTYPE: NVM subsystem
  e[3] = 0;                                     // TREQ: not specified
  put16(e + 4, 1);                              // PORTID
  put16(e + 6, 0xffff);                         // CNTLID: dynamic
  put16(e + 8, 32);                             // ASQSZ
  putstr(e + 32, 32, std::to_string(t_.cfg().port).c_str(), '\0');
  // struct nvmf_disc_rsp_page_entry: SUBNQN at 256, TRADDR at 512 (NUL-padded).
  putstr(e + 256, 256, t_.cfg().nqn.c_str(), '\0');
  putstr(e + 512, 256, local_addr_.c_str(), '\0');
  // TSAS for TCP: SECTYPE 0 (none), already zero.
}

Queue::Status Queue::exec_admin(const uint8_t* sqe, uint8_t* outbuf, uint32_t len) {
  const uint32_t c10 = cdw(sqe, 10), c11 = cdw(sqe, 11);
  switch (sqe_op(sqe)) {
    case kAdmIdentify: {
      if (!outbuf) return {kScInvalidField | kScDnr};
      const uint8_t cns = c10 & 0xff;
      const uint32_t nsid = sqe_nsid(sqe);
      std::vector<uint8_t> b(4096, 0);
      if (cns == 0x01) {
        identify_ctrl(b.data());
      } else if (ctrl_->discovery) {
        return {kScInvalidField | kScDnr};
      } else if (cns == 0x00) {                 // Identify Namespace
        if (nsid != 1) return {kScInvalidNs | kScDnr};
        put64(b.data() + 0, t_.nlb());            // NSZE
        put64(b.data() + 8, t_.nlb());            // NCAP
        put64(b.data() + 16, t_.nlb());           // NUSE
        b[25] = 0;                                // NLBAF: one format
        b[26] = 0;                                // FLBAS: format 0
        b[130] = uint8_t(t_.cfg().lba_shift);     // LBAF0.LBADS
      } else if (cns == 0x02) {                 // Active namespace ID list
        if (nsid < 1) put32(b.data(), 1);
      } else if (cns == 0x03) {                 // Namespace identification descriptors
        if (nsid != 1) return {kScInvalidNs | kScDnr};
        b[0] = 3; b[1] = 16;                      // NIDT UUID, fixed per subsystem
        static const uint8_t uuid[16] = {0x6e, 0x61, 0x6e, 0x6f, 0x2d, 0x6e, 0x76, 0x6d,
                                         0x65, 0x6f, 0x66, 0x2d, 0x6e, 0x73, 0x30, 0x31};
        std::memcpy(b.data() + 4, uuid, 16);
      } else {
        return {kScInvalidField | kScDnr};
      }
      std::memcpy(outbuf, b.data(), std::min<uint32_t>(len, 4096));
      return {kScSuccess};
    }
    case kAdmGetLogPage: {
      if (!outbuf) return {kScInvalidField | kScDnr};
      const uint8_t lid = c10 & 0xff;
      const uint64_t numd = ((uint64_t(c11 & 0xffff) << 16) | (c10 >> 16)) + 1;
      const uint64_t off = cdw(sqe, 12) | (uint64_t(cdw(sqe, 13)) << 32);
      if (numd * 4 != len || (off & 3)) return {kScInvalidField | kScDnr};
      std::vector<uint8_t> page;
      if (lid == 0x70 && ctrl_->discovery) discovery_log(page);
      else if (!ctrl_->discovery && (lid == 0x01 || lid == 0x02 || lid == 0x03)) page.assign(512, 0);
      else return {kScInvalidLogPage | kScDnr};
      if (off > page.size()) return {kScInvalidField | kScDnr};
      const size_t n = std::min<uint64_t>(len, page.size() - off);
      std::memcpy(outbuf, page.data() + off, n);
      std::memset(outbuf + n, 0, len - n);
      return {kScSuccess};
    }
    case kAdmSetFeatures:
    case kAdmGetFeatures: {
      const bool set = sqe_op(sqe) == kAdmSetFeatures;
      const uint8_t fid = c10 & 0xff;
      std::lock_guard<std::mutex> g(ctrl_->mu);
      switch (fid) {
        case 0x07: {                            // Number of Queues
          if (ctrl_->discovery) return {kScInvalidField | kScDnr};
          if (set) {
            if ((c11 & 0xffff) == 0xffff || (c11 >> 16) == 0xffff) return {kScInvalidField | kScDnr};
            if (ctrl_->nr_io_queues) return {kScCmdSeqError | kScDnr};   // only once per controller
            uint32_t want = std::max(c11 & 0xffff, c11 >> 16) + 1;
            ctrl_->nr_io_queues = uint16_t(std::min<uint32_t>(want, t_.cfg().max_io_queues));
          }
          const uint32_t n = ctrl_->nr_io_queues ? ctrl_->nr_io_queues - 1u : t_.cfg().max_io_queues - 1u;
          return {kScSuccess, n | (n << 16)};
        }
        case 0x0f:                              // Keep Alive Timer
          if (set) ctrl_->kato = c11;
          return {kScSuccess, ctrl_->kato};
        case 0x06: return {kScSuccess, ctrl_->discovery ? 0u : 1u};   // Volatile Write Cache (always on)
        case 0x0b: return {kScSuccess, 0};      // Async Event Configuration (accepted, no events)
        default: return {kScInvalidField | kScDnr};
      }
    }
    case kAdmKeepAlive: return {kScSuccess};
    case kAdmAbort: return {kScSuccess, 1};     // bit 0 set: command not aborted
    default: return {kScInvalidOpcode | kScDnr};
  }
}

// ---- I/O
Queue::Status Queue::exec_io(const uint8_t* sqe, const uint8_t* in, uint8_t* outbuf, uint32_t len) {
  const uint8_t op = sqe_op(sqe);
  const uint32_t nsid = sqe_nsid(sqe);
  if (op == kIoFlush) {
    if (nsid != 1 && nsid != 0xffffffff) return {kScInvalidNs | kScDnr};
    st_.flushes++;
    return t_.ns().flush() ? Status{kScSuccess} : Status{kScInternal};
  }
  if (op != kIoRead && op != kIoWrite) return {kScInvalidOpcode | kScDnr};
  if (nsid != 1) return {kScInvalidNs | kScDnr};
  const uint64_t slba = cdw(sqe, 10) | (uint64_t(cdw(sqe, 11)) << 32);
  const uint64_t nlb = (cdw(sqe, 12) & 0xffff) + 1ull;
  const uint32_t shift = t_.cfg().lba_shift;
  if (slba >= t_.nlb() || nlb > t_.nlb() - slba) return {kScLbaRange | kScDnr};
  if ((nlb << shift) != len) return {kScSglInvalidLen | kScDnr};
  if (op == kIoWrite) {
    if (!in) return {kScInvalidField | kScDnr};
    st_.writes++;
    return t_.ns().write(slba << shift, in, len) ? Status{kScSuccess} : Status{kScInternal};
  }
  if (!outbuf) return {kScInvalidField | kScDnr};
  st_.reads++;
  return t_.ns().read(slba << shift, outbuf, len) ? Status{kScSuccess} : Status{kScInternal};
}

}  // namespace nvmf
