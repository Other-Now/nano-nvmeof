#include "pdu.h"

#include "proto.h"

namespace nvmf {

void PduParser::push(const uint8_t* p, size_t n) {
  // Drop what has been consumed before growing; keeps the buffer bounded by
  // one PDU plus one read.
  pos_ += pending_;
  pending_ = 0;
  if (pos_ > 0 && (pos_ == buf_.size() || pos_ > (1u << 20))) {
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
    pos_ = 0;
  }
  buf_.insert(buf_.end(), p, p + n);
}

ParseStatus PduParser::next(Pdu& out) {
  pos_ += pending_;
  pending_ = 0;
  const size_t avail = buf_.size() - pos_;
  if (avail < 8) return ParseStatus::kNeedMore;
  const uint8_t* h = buf_.data() + pos_;
  Pdu p;
  p.type = h[0]; p.flags = h[1]; p.hlen = h[2]; p.pdo = h[3]; p.plen = get32(h + 4);

  // 1. Type: only the four PDUs a host may send.
  uint8_t want_hlen;
  switch (p.type) {
    case kICReq: want_hlen = kHlenIC; break;
    case kH2CTermReq: want_hlen = kHlenTerm; break;
    case kCapsuleCmd: want_hlen = kHlenCmd; break;
    case kH2CData: want_hlen = kHlenData; break;
    default: return fail(kFesInvalidHeader, 0);
  }
  // 2. Digests are never negotiated by this target, so a PDU claiming one is
  //    malformed (and its length arithmetic would be off by 4).
  if (p.flags & (kFlagHdgst | kFlagDdgst)) return fail(kFesInvalidHeader, 1);
  // 3. HLEN is fixed per type.
  if (p.hlen != want_hlen) return fail(kFesInvalidHeader, 2);
  // 4. PLEN: at least the header; data limits checked before buffering.
  if (p.plen < p.hlen) return fail(kFesInvalidHeader, 4);
  if (p.type == kICReq && p.plen != kHlenIC) return fail(kFesInvalidHeader, 4);
  if (p.type == kH2CTermReq && p.plen > kTermMaxPlen) return fail(kFesInvalidHeader, 4);
  if (p.plen - p.hlen > max_payload_) return fail(kFesDataLimit, 4);
  // 5. PDO: zero when there is no data; otherwise inside [hlen, plen).
  if (p.type == kCapsuleCmd || p.type == kH2CData) {
    if (p.plen == p.hlen) {
      if (p.pdo != 0 || p.type == kH2CData) return fail(kFesInvalidHeader, 3);
    } else if (p.pdo < p.hlen || p.pdo >= p.plen) {
      return fail(kFesInvalidHeader, 3);
    }
  } else if (p.pdo != 0) {
    return fail(kFesInvalidHeader, 3);
  }

  if (avail < p.plen) return ParseStatus::kNeedMore;
  p.hdr = h;
  if (p.pdo) { p.data = h + p.pdo; p.datalen = p.plen - p.pdo; }
  pending_ = p.plen;
  out = p;
  return ParseStatus::kPdu;
}

}  // namespace nvmf
