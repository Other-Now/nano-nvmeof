#include "backend.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace nvmf {
namespace {

class RamBackend final : public Backend {
 public:
  explicit RamBackend(uint64_t n) : n_(n) {
    void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) throw std::runtime_error(std::string("mmap: ") + strerror(errno));
    mem_ = static_cast<uint8_t*>(p);
  }
  ~RamBackend() override { munmap(mem_, n_); }
  uint64_t size() const override { return n_; }
  // Overlapping I/O from different queues has no ordering guarantee in NVMe,
  // so plain memcpy is the whole story.  Callers have range-checked off/n.
  bool read(uint64_t off, void* dst, size_t n) override { std::memcpy(dst, mem_ + off, n); return true; }
  bool write(uint64_t off, const void* src, size_t n) override { std::memcpy(mem_ + off, src, n); return true; }
  bool flush() override { return true; }

 private:
  uint8_t* mem_;
  uint64_t n_;
};

class FileBackend final : public Backend {
 public:
  FileBackend(const std::string& path, uint64_t n) : n_(n) {
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0) throw std::runtime_error(path + ": " + strerror(errno));
    struct stat st{};
    fstat(fd_, &st);
    if (static_cast<uint64_t>(st.st_size) < n && ftruncate(fd_, static_cast<off_t>(n)) != 0)
      throw std::runtime_error(std::string("ftruncate: ") + strerror(errno));
  }
  ~FileBackend() override { close(fd_); }
  uint64_t size() const override { return n_; }
  bool read(uint64_t off, void* dst, size_t n) override {
    auto* p = static_cast<uint8_t*>(dst);
    while (n) {
      ssize_t r = pread(fd_, p, n, static_cast<off_t>(off));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) return false;
      p += r; off += static_cast<uint64_t>(r); n -= static_cast<size_t>(r);
    }
    return true;
  }
  bool write(uint64_t off, const void* src, size_t n) override {
    auto* p = static_cast<const uint8_t*>(src);
    while (n) {
      ssize_t r = pwrite(fd_, p, n, static_cast<off_t>(off));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) return false;
      p += r; off += static_cast<uint64_t>(r); n -= static_cast<size_t>(r);
    }
    return true;
  }
  bool flush() override { return fdatasync(fd_) == 0; }

 private:
  int fd_;
  uint64_t n_;
};

}  // namespace

std::unique_ptr<Backend> make_ram_backend(uint64_t bytes) { return std::make_unique<RamBackend>(bytes); }
std::unique_ptr<Backend> make_file_backend(const std::string& path, uint64_t bytes) {
  return std::make_unique<FileBackend>(path, bytes);
}

}  // namespace nvmf
