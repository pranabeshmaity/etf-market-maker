// Replays a NASDAQ TotalView-ITCH 5.0 capture, rebuilds every order book and
// reports throughput, message statistics and the books of chosen symbols.
//
// Real data: NASDAQ publishes full-day sample files at
//   https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/   (e.g. 07302019.NASDAQ_ITCH50.gz)
// Either decompress to disk and mmap it (fastest):
//   gunzip -k 07302019.NASDAQ_ITCH50.gz && itch_replay 07302019.NASDAQ_ITCH50
// or stream it through stdin with FILE = "-" (no 10+ GB file on disk):
//   gunzip -c 07302019.NASDAQ_ITCH50.gz | itch_replay - --watch AAPL,QQQ
//
// Usage:
//   itch_replay FILE|- [--parse-only] [--watch AAPL,SPY,QQQ] [--bbo-csv bbo.csv]
//                      [--top 10] [--depth 5]

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>
#include <string>
#include <vector>

#include "itch/book_builder.hpp"
#include "itch/mapped_file.hpp"
#include "itch/parser.hpp"

namespace {

struct CountOnly {};  // parse-only mode: the parser just counts message types

struct CsvBbo {
  std::FILE* f = nullptr;
  std::uint64_t rows = 0;
  void operator()(std::uint64_t ts, const itch::StockState& s, const lob::TopOfBook& t) {
    if (!f) return;
    ++rows;
    const auto px = [](const std::optional<lob::Price>& p) { return p ? static_cast<double>(*p) / 1e4 : 0.0; };
    std::fprintf(f, "%llu,%s,%.4f,%lld,%.4f,%lld\n", static_cast<unsigned long long>(ts), s.symbol.c_str(), px(t.bid),
                 static_cast<long long>(t.bid_qty), px(t.ask), static_cast<long long>(t.ask_qty));
  }
};

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= s.size()) {
    const std::size_t end = s.find(sep, start);
    const std::string tok = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!tok.empty()) out.push_back(tok);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return out;
}

void print_speed(std::size_t bytes, std::uint64_t msgs, double secs) {
  std::printf("  %llu messages, %.2f GB in %.3f s\n", static_cast<unsigned long long>(msgs), bytes / 1e9, secs);
  std::printf("  %.1f M msg/s, %.2f GB/s, %.1f ns/msg\n", msgs / secs / 1e6, bytes / secs / 1e9, secs * 1e9 / msgs);
}

void print_types(const itch::ParseStats& st) {
  std::vector<std::pair<std::uint64_t, int>> v;
  for (int c = 0; c < 256; ++c)
    if (st.by_type[c]) v.push_back({st.by_type[c], c});
  std::sort(v.rbegin(), v.rend());
  std::printf("\nMessage types:\n");
  for (auto [n, c] : v) std::printf("  '%c' %12llu  (%5.2f%%)\n", c, static_cast<unsigned long long>(n), 100.0 * n / st.messages);
  if (st.malformed) std::printf("  malformed: %llu\n", static_cast<unsigned long long>(st.malformed));
}

std::string fmt_px(const std::optional<lob::Price>& p) {
  if (!p) return "    -    ";
  char b[32];
  std::snprintf(b, sizeof b, "%9.4f", static_cast<double>(*p) / 1e4);
  return b;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: %s FILE [--parse-only] [--watch SYM1,SYM2] [--bbo-csv out.csv] [--top N] [--depth N]\n",
                 argv[0]);
    return 2;
  }
  const std::string path = argv[1];
  bool parse_only = false;
  std::vector<std::string> watch;
  std::string csv_path;
  int top_n = 10, depth = 5;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--parse-only") parse_only = true;
    else if (a == "--watch" && i + 1 < argc) watch = split(argv[++i], ',');
    else if (a == "--bbo-csv" && i + 1 < argc) csv_path = argv[++i];
    else if (a == "--top" && i + 1 < argc) top_n = std::atoi(argv[++i]);
    else if (a == "--depth" && i + 1 < argc) depth = std::atoi(argv[++i]);
    else {
      std::fprintf(stderr, "unknown argument: %s\n", a.c_str());
      return 2;
    }
  }

  using Clock = std::chrono::steady_clock;
  const bool from_stdin = path == "-";
  std::unique_ptr<itch::MappedFile> file;
  if (from_stdin) {
    std::printf("Input: stdin (streaming)\n");
  } else {
    file = std::make_unique<itch::MappedFile>(path);
    std::printf("File: %s (%.2f GB)\n", path.c_str(), file->size() / 1e9);
  }

  // Runs the parser over the whole input: one call over the mapped file, or
  // 16 MB reads from stdin with incomplete records carried to the next read.
  auto run = [&](auto& parser) -> std::pair<std::size_t, std::size_t> {
    if (!from_stdin) return {parser.parse(file->data(), file->size()), file->size()};
    std::vector<std::uint8_t> buf(16u << 20);
    std::size_t have = 0, total_in = 0, total_used = 0;
    while (true) {
      const std::size_t got = std::fread(buf.data() + have, 1, buf.size() - have, stdin);
      total_in += got;
      have += got;
      const std::size_t used = parser.parse(buf.data(), have);
      total_used += used;
      std::memmove(buf.data(), buf.data() + used, have - used);
      have -= used;
      if (got == 0) break;
    }
    return {total_used, total_in};
  };

  if (parse_only) {
    CountOnly h;
    itch::Parser<CountOnly> p(h);
    const auto t0 = Clock::now();
    const std::size_t used = run(p).first;
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("\nParse only:\n");
    print_speed(used, p.stats().messages, secs);
    print_types(p.stats());
    return 0;
  }

  CsvBbo csv;
  if (!csv_path.empty()) {
    csv.f = std::fopen(csv_path.c_str(), "w");
    if (!csv.f) {
      std::perror("bbo csv");
      return 1;
    }
    std::fprintf(csv.f, "ts_ns,symbol,bid,bid_size,ask,ask_size\n");
  }
  auto bb = std::make_unique<itch::BookBuilder<CsvBbo&>>(csv);
  for (const auto& s : watch) bb->watch(s);

  itch::Parser<itch::BookBuilder<CsvBbo&>> p(*bb);
  const auto t0 = Clock::now();
  const auto [used, input_bytes] = run(p);
  const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
  if (csv.f) std::fclose(csv.f);

  std::printf("\nParse + full-depth book build%s:\n", from_stdin ? " (includes waiting on the decompressor)" : "");
  print_speed(used, p.stats().messages, secs);
  if (used != input_bytes) std::printf("  warning: %zu trailing bytes not parsed\n", input_bytes - used);
  print_types(p.stats());

  std::printf("\nBook state at end of file:\n");
  std::printf("  live orders: %zu, executions: %llu, unknown order refs: %llu\n", bb->live_orders(),
              static_cast<unsigned long long>(bb->stats().executions),
              static_cast<unsigned long long>(bb->stats().unknown_refs));
  if (csv.f) std::printf("  BBO updates written to %s: %llu\n", csv_path.c_str(), static_cast<unsigned long long>(csv.rows));

  // Most active instruments.
  std::vector<const itch::StockState*> active;
  for (const auto& s : bb->stocks())
    if (s.messages) active.push_back(&s);
  std::sort(active.begin(), active.end(), [](auto* a, auto* b) { return a->messages > b->messages; });
  std::printf("\nMost active symbols:\n  %-8s %12s %14s %10s %10s %10s\n", "symbol", "messages", "volume", "last",
              "bid", "ask");
  for (int i = 0; i < top_n && i < static_cast<int>(active.size()); ++i) {
    const auto* s = active[i];
    const lob::TopOfBook t = s->book ? s->book->top() : lob::TopOfBook{};
    std::printf("  %-8s %12llu %14llu %10.4f %s %s\n", s->symbol.c_str(), static_cast<unsigned long long>(s->messages),
                static_cast<unsigned long long>(s->volume), s->last_price / 1e4, fmt_px(t.bid).c_str(),
                fmt_px(t.ask).c_str());
  }

  // Depth of watched symbols.
  for (const auto& sym : watch) {
    const itch::StockState* s = bb->find_symbol(sym);
    if (!s || !s->book) {
      std::printf("\n%s: not found in file\n", sym.c_str());
      continue;
    }
    std::printf("\n%s book (top %d levels):\n  %12s %10s | %-10s %-12s\n", sym.c_str(), depth, "bid size", "bid", "ask",
                "ask size");
    std::vector<lob::Level> bids, asks;
    s->book->for_each_level(lob::Side::Buy, [&](const lob::Level& l) { bids.push_back(l); }, depth);
    s->book->for_each_level(lob::Side::Sell, [&](const lob::Level& l) { asks.push_back(l); }, depth);
    for (int i = 0; i < depth; ++i) {
      const bool hb = i < static_cast<int>(bids.size()), ha = i < static_cast<int>(asks.size());
      if (!hb && !ha) break;
      std::printf("  %12s %10s | %-10s %-12s\n", hb ? std::to_string(bids[i].total).c_str() : "",
                  hb ? fmt_px(bids[i].price).c_str() : "", ha ? fmt_px(asks[i].price).c_str() : "",
                  ha ? std::to_string(asks[i].total).c_str() : "");
    }
  }
  return 0;
}
