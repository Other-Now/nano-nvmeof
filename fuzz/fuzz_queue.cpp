// libFuzzer target: arbitrary bytes into the Queue state machine.
//
// Input layout:  [chunk] [bytes for connection A] ( "\xffQ2\xff" [bytes for connection B] )
//   chunk  - feed size (0 = everything at once), so partial-PDU paths get
//            exercised as hard as whole-PDU ones;
//   A / B  - two TCP connections to one target: an admin queue and a second
//            queue that can Connect as an I/O queue of A's controller.
// Each input gets a fresh Target, so controller IDs in seeds are stable.
// Seeds come from the unit tests:  unit --corpus DIR.
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../src/target.h"

using namespace nvmf;

static void feed(Queue& q, const uint8_t* p, size_t n, size_t chunk) {
  if (!chunk) chunk = n ? n : 1;
  for (size_t i = 0; i < n; i += chunk) {
    q.feed(p + i, n - i < chunk ? n - i : chunk);
    q.out().clear();
  }
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 1) return 0;
  const size_t chunk = data[0];
  data++; size--;
  static const uint8_t sep[4] = {0xff, 'Q', '2', 0xff};
  size_t split = size;
  for (size_t i = 0; i + 4 <= size; i++)
    if (std::memcmp(data + i, sep, 4) == 0) { split = i; break; }

  TargetConfig c;
  c.icd = 8192;
  c.maxh2cdata = 16384;
  Target t(c, make_ram_backend(1 << 20));
  Queue a(t, "127.0.0.1");
  Queue b(t, "127.0.0.1");
  feed(a, data, split, chunk);
  if (split + 4 <= size) feed(b, data + split + 4, size - split - 4, chunk);
  return 0;
}
