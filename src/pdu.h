// Incremental parser for the host->controller NVMe/TCP PDU stream.
//
// The byte stream is cut into PDUs by the common header's PLEN.  Every header
// field is validated *before* the parser waits for (or allocates for) the rest
// of the PDU, so a hostile PLEN cannot make it buffer gigabytes, and a PDU
// that is wrong is reported with the NVMe/TCP fatal-error code the controller
// must send back in a C2HTermReq.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nvmf {

struct Pdu {
  uint8_t type = 0, flags = 0, hlen = 0, pdo = 0;
  uint32_t plen = 0;
  const uint8_t* hdr = nullptr;    // hlen bytes, starting with the common header
  const uint8_t* data = nullptr;   // payload (pdo..plen), nullptr if none
  uint32_t datalen = 0;
};

enum class ParseStatus { kPdu, kNeedMore, kError };

class PduParser {
 public:
  // max_payload: the largest data section any PDU may carry (in-capsule data
  // limit or MAXH2CDATA, whichever is larger).
  explicit PduParser(uint32_t max_payload) : max_payload_(max_payload) {}

  void push(const uint8_t* p, size_t n);
  // On kPdu, `out` points into the internal buffer and stays valid until the
  // next call to next() or push().  On kError, fes()/fei() say why.
  ParseStatus next(Pdu& out);

  uint16_t fes() const { return fes_; }
  uint32_t fei() const { return fei_; }   // byte offset of the offending field
  size_t buffered() const { return buf_.size() - pos_; }

 private:
  ParseStatus fail(uint16_t fes, uint32_t fei) { fes_ = fes; fei_ = fei; return ParseStatus::kError; }
  std::vector<uint8_t> buf_;
  size_t pos_ = 0;           // start of the first unconsumed byte
  size_t pending_ = 0;       // bytes of the PDU returned last time (consumed on next call)
  uint32_t max_payload_;
  uint16_t fes_ = 0;
  uint32_t fei_ = 0;
};

}  // namespace nvmf
