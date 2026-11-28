#pragma once
// Minimal zero-dependency test framework (so the repo builds offline).

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace t {

struct Case {
  const char* name;
  std::function<void()> fn;
};

inline std::vector<Case>& registry() {
  static std::vector<Case> r;
  return r;
}
inline int& failures() {
  static int f = 0;
  return f;
}
inline bool& current_failed() {
  static bool f = false;
  return f;
}

struct Registrar {
  Registrar(const char* n, std::function<void()> f) { registry().push_back({n, std::move(f)}); }
};

inline void fail(const char* file, int line, const std::string& msg) {
  std::fprintf(stderr, "    FAIL %s:%d: %s\n", file, line, msg.c_str());
  current_failed() = true;
}

template <class A, class B>
void check_eq(const A& a, const B& b, const char* ea, const char* eb, const char* file, int line) {
  if (!(a == b)) {
    std::ostringstream os;
    os << ea << " == " << eb << "  (got " << a << " vs " << b << ")";
    fail(file, line, os.str());
  }
}

inline int run_all() {
  int passed = 0;
  for (const Case& c : registry()) {
    current_failed() = false;
    c.fn();
    if (current_failed()) {
      ++failures();
      std::printf("[FAIL] %s\n", c.name);
    } else {
      ++passed;
      std::printf("[ ok ] %s\n", c.name);
    }
  }
  std::printf("\n%d passed, %d failed\n", passed, failures());
  return failures() == 0 ? 0 : 1;
}

}  // namespace t

#define TEST(name)                                         \
  static void name();                                      \
  static ::t::Registrar name##_registrar(#name, &name);    \
  static void name()

#define CHECK(cond)                                         \
  do {                                                      \
    if (!(cond)) ::t::fail(__FILE__, __LINE__, #cond);      \
  } while (0)

#define CHECK_EQ(a, b) ::t::check_eq((a), (b), #a, #b, __FILE__, __LINE__)
