// Writes a synthetic NASDAQ ITCH 5.0 capture (same binary layout as the
// official sample files) for testing and benchmarking itch_replay.
//
// Usage: itch_gen OUT_FILE [messages=20000000] [symbols=100] [seed=1]

#include <cstdio>
#include <cstdlib>

#include "itch/synthetic.hpp"

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s OUT_FILE [messages=20000000] [symbols=100] [seed=1]\n", argv[0]);
    return 2;
  }
  const std::size_t n = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 20'000'000;
  const int symbols = argc > 3 ? std::atoi(argv[3]) : 100;
  const std::uint64_t seed = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 1;

  std::FILE* f = std::fopen(argv[1], "wb");
  if (!f) {
    std::perror("fopen");
    return 1;
  }
  itch::SyntheticFeed feed(symbols, seed);
  auto& buf = feed.buffer();
  auto flush = [&] {
    std::fwrite(buf.data(), 1, buf.size(), f);
    buf.clear();
  };
  feed.begin_day();
  for (std::size_t i = 0; i < n; ++i) {
    feed.step();
    if (buf.size() > (32u << 20)) flush();
  }
  feed.end_day();
  flush();
  std::fclose(f);
  std::printf("wrote %zu order messages for %d symbols to %s\n", n, symbols, argv[1]);
  return 0;
}
