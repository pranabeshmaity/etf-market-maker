// Cuts a smaller ITCH 5.0 capture out of a full day: keeps system events
// plus every message for a chosen set of symbols, from the start of the day
// up to an optional cut-off time. Keeping everything from the start of the
// day (not just a window) guarantees every order referenced in the slice was
// added in the slice, so the books rebuild exactly.
//
// Usage:
//   gunzip -c 07302019.NASDAQ_ITCH50.gz | itch_filter - OUT_FILE SYM1,SYM2,... [--until HH:MM]
//   itch_filter IN_FILE OUT_FILE SYM1,SYM2,... [--until HH:MM]

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "itch/mapped_file.hpp"
#include "itch/messages.hpp"

namespace {

std::unordered_set<std::string> split(const std::string& s) {
  std::unordered_set<std::string> out;
  std::size_t start = 0;
  while (start <= s.size()) {
    const std::size_t end = s.find(',', start);
    const std::string tok = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!tok.empty()) out.insert(tok);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return out;
}

struct Filter {
  std::unordered_set<std::string> symbols;
  std::array<bool, 65536> keep{};
  std::uint64_t until_ns = ~0ULL;
  bool done = false;
  std::uint64_t in_msgs = 0, out_msgs = 0;
  std::vector<std::uint8_t> out;
  std::FILE* f = nullptr;

  // Processes complete records in buf; returns bytes consumed.
  std::size_t run(const std::uint8_t* buf, std::size_t len) {
    std::size_t off = 0;
    while (off + 2 <= len && !done) {
      const std::size_t mlen = itch::be16(buf + off);
      if (off + 2 + mlen > len) break;
      const std::uint8_t* m = buf + off + 2;
      if (mlen >= 11) {
        ++in_msgs;
        const char type = static_cast<char>(m[0]);
        const std::uint16_t locate = itch::be16(m + 1);
        const std::uint64_t ts = itch::be48(m + 5);
        if (ts > until_ns && type != 'R') {
          done = true;
          break;
        }
        bool k = false;
        if (type == 'S') {
          k = true;
        } else if (type == 'R' && mlen >= itch::StockDirectory::kSize) {
          const std::string sym(itch::read_symbol(m + 11).view());
          if (symbols.count(sym)) keep[locate] = k = true;
        } else {
          k = keep[locate];
        }
        if (k) {
          out.insert(out.end(), buf + off, buf + off + 2 + mlen);
          ++out_msgs;
          if (out.size() > (32u << 20)) flush();
        }
      }
      off += 2 + mlen;
    }
    return off;
  }
  void flush() {
    std::fwrite(out.data(), 1, out.size(), f);
    out.clear();
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: %s IN_FILE|- OUT_FILE SYM1,SYM2,... [--until HH:MM]\n", argv[0]);
    return 2;
  }
  Filter flt;
  flt.symbols = split(argv[3]);
  for (int i = 4; i < argc; ++i) {
    if (std::strcmp(argv[i], "--until") == 0 && i + 1 < argc) {
      int hh = 0, mm = 0;
      if (std::sscanf(argv[++i], "%d:%d", &hh, &mm) != 2) {
        std::fprintf(stderr, "bad --until, expected HH:MM\n");
        return 2;
      }
      flt.until_ns = (static_cast<std::uint64_t>(hh) * 3600 + static_cast<std::uint64_t>(mm) * 60) * 1'000'000'000ULL;
    }
  }
  flt.f = std::fopen(argv[2], "wb");
  if (!flt.f) {
    std::perror("output");
    return 1;
  }

  const std::string in = argv[1];
  if (in == "-") {
    std::vector<std::uint8_t> buf(16u << 20);
    std::size_t have = 0;
    while (!flt.done) {
      const std::size_t got = std::fread(buf.data() + have, 1, buf.size() - have, stdin);
      have += got;
      const std::size_t used = flt.run(buf.data(), have);
      std::memmove(buf.data(), buf.data() + used, have - used);
      have -= used;
      if (got == 0) break;
    }
  } else {
    itch::MappedFile file(in);
    flt.run(file.data(), file.size());
  }
  flt.flush();
  std::fclose(flt.f);
  std::printf("kept %llu of %llu messages for %zu symbols -> %s\n", static_cast<unsigned long long>(flt.out_msgs),
              static_cast<unsigned long long>(flt.in_msgs), flt.symbols.size(), argv[2]);
  return 0;
}
