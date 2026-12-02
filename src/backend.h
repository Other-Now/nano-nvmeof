// Namespace storage: anonymous RAM, or a file (pread/pwrite, flush = fdatasync).
// The file backend survives a kill -9 of the target (acknowledged writes are
// in the page cache), which is what the reconnect test relies on.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace nvmf {

class Backend {
 public:
  virtual ~Backend() = default;
  virtual uint64_t size() const = 0;
  virtual bool read(uint64_t off, void* dst, size_t n) = 0;
  virtual bool write(uint64_t off, const void* src, size_t n) = 0;
  virtual bool flush() = 0;
};

std::unique_ptr<Backend> make_ram_backend(uint64_t bytes);
std::unique_ptr<Backend> make_file_backend(const std::string& path, uint64_t bytes);

}  // namespace nvmf
