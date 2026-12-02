// NVMe/TCP and NVMe wire constants (NVMe/TCP Transport Spec 1.0, NVMe Base 2.0,
// NVMe over Fabrics 1.1).  Only what this target uses.  All fields little-endian.
#pragma once
#include <cstdint>
#include <cstring>

namespace nvmf {

// ---- little-endian field access (x86 and ppc64le are both LE; memcpy avoids
// unaligned-access UB, which the fuzzer would otherwise trip over) ----
inline uint16_t get16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
inline uint32_t get32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t get64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline void put16(uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); }
inline void put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
inline void put64(uint8_t* p, uint64_t v) { std::memcpy(p, &v, 8); }
inline void putstr(uint8_t* p, size_t n, const char* s, char pad = ' ') {
  size_t l = std::strlen(s);
  for (size_t i = 0; i < n; i++) p[i] = i < l ? uint8_t(s[i]) : uint8_t(pad);
}

// ---- NVMe/TCP PDU types (spec 3.6.1) ----
enum PduType : uint8_t {
  kICReq = 0x00, kICResp = 0x01, kH2CTermReq = 0x02, kC2HTermReq = 0x03,
  kCapsuleCmd = 0x04, kCapsuleResp = 0x05, kH2CData = 0x06, kC2HData = 0x07,
  kR2T = 0x09,
};
// Common header flags
constexpr uint8_t kFlagHdgst = 0x01, kFlagDdgst = 0x02;
constexpr uint8_t kFlagLastPdu = 0x04, kFlagSuccess = 0x08;  // data PDUs
// Fixed header lengths
constexpr uint8_t kHlenIC = 128, kHlenCmd = 72, kHlenResp = 24, kHlenData = 24,
                  kHlenR2T = 24, kHlenTerm = 24;
constexpr uint32_t kTermMaxPlen = 152;   // term req: header + copy of the bad header
// Fatal error status for C2HTermReq
enum Fes : uint16_t {
  kFesInvalidHeader = 1, kFesPduSequence = 2, kFesHdrDigest = 3,
  kFesDataOutOfRange = 4, kFesDataLimit = 5, kFesUnsupported = 6,
};

// ---- SGL descriptor types seen on TCP (dptr, bytes 24..39 of the SQE) ----
constexpr uint8_t kSglInCapsule = 0x01;   // data block, offset subtype
constexpr uint8_t kSglTransport = 0x5A;   // transport data block, subtype A

// ---- Opcodes ----
enum AdminOp : uint8_t {
  kAdmGetLogPage = 0x02, kAdmIdentify = 0x06, kAdmAbort = 0x08,
  kAdmSetFeatures = 0x09, kAdmGetFeatures = 0x0a, kAdmAsyncEvent = 0x0c,
  kAdmKeepAlive = 0x18, kFabrics = 0x7f,
};
enum IoOp : uint8_t { kIoFlush = 0x00, kIoWrite = 0x01, kIoRead = 0x02 };
enum FabricsType : uint8_t { kFctPropSet = 0x00, kFctConnect = 0x01, kFctPropGet = 0x04 };

// Controller properties (fabrics replacement for BAR registers)
constexpr uint32_t kRegCap = 0x00, kRegVs = 0x08, kRegCc = 0x14, kRegCsts = 0x1c;

// ---- Status: (DNR | SCT << 8 | SC); shifted left by 1 into the CQE (bit 0 = phase) ----
constexpr uint16_t kScSuccess = 0x000, kScInvalidOpcode = 0x001, kScInvalidField = 0x002,
  kScDataXferError = 0x004, kScInternal = 0x006, kScCmdSeqError = 0x00c,
  kScSglInvalidLen = 0x00f, kScSglInvalidType = 0x011, kScInvalidNs = 0x00b,
  kScLbaRange = 0x080, kScInvalidLogPage = 0x109, kScConnectInvalidParam = 0x182,
  kScConnectInvalidHost = 0x184, kScInvalidQueue = 0x101, kScDnr = 0x4000;

constexpr const char* kDiscoveryNqn = "nqn.2014-08.org.nvmexpress.discovery";

}  // namespace nvmf
