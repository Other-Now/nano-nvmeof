// The NVMe-oF target: one subsystem with one namespace, a discovery controller,
// and per-connection queue state machines.
//
// Queue is transport-free: bytes in via feed(), bytes out via out().  The TCP
// server, the unit tests and the fuzzer all drive the same object.
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "backend.h"
#include "pdu.h"

namespace nvmf {

struct TargetConfig {
  std::string nqn = "nqn.2026-12.io.github.other-now:nano-nvmeof";
  std::string serial = "NANO0001";
  uint32_t lba_shift = 9;          // 512-byte LBAs
  uint32_t icd = 8192;             // in-capsule data accepted on I/O queues (0 = always R2T)
  uint32_t maxh2cdata = 128 * 1024;
  uint8_t mdts = 8;                // max transfer = 4 KiB << mdts = 1 MiB
  uint16_t max_io_queues = 8;
  uint16_t mqes = 127;             // max queue entries, 0-based
  uint16_t port = 4420;            // reported in the discovery log
  bool verbose = false;
};

struct Controller {
  uint16_t cntlid = 0;
  bool discovery = false;
  std::string hostnqn;
  std::mutex mu;                   // guards everything below
  uint32_t cc = 0, csts = 0, kato = 0;
  uint16_t nr_io_queues = 0;       // granted by Set Features (Number of Queues)
};

class Target {
 public:
  Target(TargetConfig cfg, std::unique_ptr<Backend> ns);
  const TargetConfig& cfg() const { return cfg_; }
  Backend& ns() { return *ns_; }
  uint64_t nlb() const { return ns_->size() >> cfg_.lba_shift; }

  std::shared_ptr<Controller> create_ctrl(bool discovery, const std::string& hostnqn);
  std::shared_ptr<Controller> find_ctrl(uint16_t cntlid);
  void remove_ctrl(uint16_t cntlid);
  uint64_t discovery_genctr() const { return 1; }

 private:
  TargetConfig cfg_;
  std::unique_ptr<Backend> ns_;
  std::mutex mu_;
  std::map<uint16_t, std::shared_ptr<Controller>> ctrls_;
  uint16_t next_cntlid_ = 1;
};

struct QueueStats {
  uint64_t cmds = 0, reads = 0, writes = 0, flushes = 0, r2t = 0, inline_writes = 0, errors = 0;
};

class Queue {
 public:
  Queue(Target& t, std::string local_addr);
  ~Queue();
  Queue(const Queue&) = delete;
  Queue& operator=(const Queue&) = delete;

  void feed(const uint8_t* p, size_t n);
  std::vector<uint8_t>& out() { return out_; }
  bool closed() const { return closed_; }
  uint16_t qid() const { return qid_; }
  const QueueStats& stats() const { return st_; }

 private:
  struct Status { uint16_t sc = 0; uint64_t result = 0; };
  struct Pending {                 // a write waiting for its H2CData after an R2T
    bool used = false;
    uint16_t cid = 0;
    uint8_t sqe[64];
    std::vector<uint8_t> buf;
    uint32_t got = 0;
  };

  void on_pdu(const Pdu& p);
  void on_icreq(const Pdu& p);
  void on_capsule(const Pdu& p);
  void on_h2cdata(const Pdu& p);
  // Runs a command.  For host->controller commands `in` holds `len` bytes; for
  // controller->host commands the result is written to `outbuf` (len bytes).
  Status exec(const uint8_t* sqe, const uint8_t* in, uint8_t* outbuf, uint32_t len);
  Status exec_fabrics(const uint8_t* sqe, const uint8_t* in, uint32_t len);
  Status exec_admin(const uint8_t* sqe, uint8_t* outbuf, uint32_t len);
  Status exec_io(const uint8_t* sqe, const uint8_t* in, uint8_t* outbuf, uint32_t len);
  Status connect(const uint8_t* sqe, const uint8_t* data, uint32_t len);
  void identify_ctrl(uint8_t* b);
  void discovery_log(std::vector<uint8_t>& page);

  void respond(uint16_t cid, Status s);
  void terminate(uint16_t fes, uint32_t fei, const uint8_t* bad_hdr, size_t bad_len);

  Target& t_;
  std::string local_addr_;
  PduParser parser_;
  std::vector<uint8_t> out_;
  bool closed_ = false, ic_done_ = false, connected_ = false;
  uint16_t qid_ = 0, sqsize_ = 0, sqhd_ = 0;
  uint32_t aer_outstanding_ = 0;
  uint8_t last_opc_ = 0;           // for the verbose error log
  uint32_t last_cdw10_ = 0;
  std::shared_ptr<Controller> ctrl_;
  std::vector<Pending> pending_;
  QueueStats st_;
};

}  // namespace nvmf
