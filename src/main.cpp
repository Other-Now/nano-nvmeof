// nano-nvmeof: user-space NVMe/TCP target.  One thread per TCP connection
// (= one NVMe queue); each thread reads, feeds the Queue state machine, and
// writes back everything it produced in one send.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "target.h"

using namespace nvmf;

namespace {

uint64_t parse_size(const char* s) {
  char* end;
  uint64_t v = strtoull(s, &end, 0);
  switch (*end) {
    case 'G': case 'g': v <<= 30; break;
    case 'M': case 'm': v <<= 20; break;
    case 'K': case 'k': v <<= 10; break;
  }
  return v;
}

[[noreturn]] void usage() {
  fprintf(stderr,
          "usage: nano-nvmeof [--addr 0.0.0.0] [--port 4420] [--nqn NQN]\n"
          "                   [--ram SIZE | --file PATH --size SIZE] [--icd BYTES] [--queues N] [-v]\n");
  exit(2);
}

bool send_all(int fd, const uint8_t* p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    p += w; n -= size_t(w);
  }
  return true;
}

std::string local_addr(int fd) {
  sockaddr_storage ss{};
  socklen_t sl = sizeof ss;
  char host[INET6_ADDRSTRLEN] = "0.0.0.0";
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &sl) == 0) {
    if (ss.ss_family == AF_INET)
      inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&ss)->sin_addr, host, sizeof host);
    else if (ss.ss_family == AF_INET6)
      inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(&ss)->sin6_addr, host, sizeof host);
  }
  return host;
}

void serve(Target& t, int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  {
    Queue q(t, local_addr(fd));
    std::vector<uint8_t> buf(256 * 1024);
    for (;;) {
      ssize_t n = recv(fd, buf.data(), buf.size(), 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      q.feed(buf.data(), size_t(n));
      auto& out = q.out();
      if (!out.empty()) {
        if (!send_all(fd, out.data(), out.size())) break;
        out.clear();
        if (out.capacity() > (4u << 20)) std::vector<uint8_t>().swap(out);
      }
      if (q.closed()) break;
    }
  }
  close(fd);
}

}  // namespace

int main(int argc, char** argv) {
  TargetConfig cfg;
  std::string addr = "0.0.0.0", file;
  uint64_t size = 512ull << 20;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto val = [&]() -> const char* { if (i + 1 >= argc) usage(); return argv[++i]; };
    if (a == "--addr") addr = val();
    else if (a == "--port") cfg.port = uint16_t(atoi(val()));
    else if (a == "--nqn") cfg.nqn = val();
    else if (a == "--ram" || a == "--size") size = parse_size(val());
    else if (a == "--file") file = val();
    else if (a == "--icd") cfg.icd = uint32_t(parse_size(val()));
    else if (a == "--queues") cfg.max_io_queues = uint16_t(atoi(val()));
    else if (a == "-v") cfg.verbose = true;
    else usage();
  }
  if (cfg.icd % 16 || cfg.icd > 65536 || cfg.max_io_queues == 0) usage();
  size &= ~((1ull << cfg.lba_shift) - 1);

  std::unique_ptr<Backend> ns = file.empty() ? make_ram_backend(size) : make_file_backend(file, size);
  Target target(cfg, std::move(ns));

  signal(SIGPIPE, SIG_IGN);
  // Numeric address only (inet_pton, not getaddrinfo: the binary is static).
  sockaddr_storage ss{};
  socklen_t sl;
  if (auto* a4 = reinterpret_cast<sockaddr_in*>(&ss); inet_pton(AF_INET, addr.c_str(), &a4->sin_addr) == 1) {
    a4->sin_family = AF_INET; a4->sin_port = htons(cfg.port); sl = sizeof *a4;
  } else if (auto* a6 = reinterpret_cast<sockaddr_in6*>(&ss); inet_pton(AF_INET6, addr.c_str(), &a6->sin6_addr) == 1) {
    a6->sin6_family = AF_INET6; a6->sin6_port = htons(cfg.port); sl = sizeof *a6;
  } else {
    usage();
  }
  int ls = socket(ss.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (bind(ls, reinterpret_cast<sockaddr*>(&ss), sl) != 0 || listen(ls, 128) != 0) {
    perror("bind/listen");
    return 1;
  }
  fprintf(stderr, "nano-nvmeof: %s:%u nqn=%s ns=%s %llu MiB icd=%u\n", addr.c_str(), cfg.port, cfg.nqn.c_str(),
          file.empty() ? "ram" : file.c_str(), (unsigned long long)(size >> 20), cfg.icd);
  for (;;) {
    int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      perror("accept");
      return 1;
    }
    std::thread(serve, std::ref(target), fd).detach();
  }
}
