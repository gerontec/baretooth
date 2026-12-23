/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md */
/* What the AAC tests share: checks, bits, test data. */
#ifndef TEST_AAC_UTIL_H
#define TEST_AAC_UTIL_H

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <vector>

/* A check that fails prints its line and what is streamed into it; ASSERT_ ones also leave the test. */
struct Failure {
  static int& count() {
    static int n = 0;
    return n;
  }
  std::ostringstream text;
  Failure(const char* file, const int line, const char* what) { text << file << ":" << line << ": " << what << " "; }
  template <typename V>
  Failure& operator<<(const V& v) {
    text << v;
    return *this;
  }
};
struct Report {
  void operator=(const Failure& f) const {
    Failure::count()++;
    std::cerr << "FAIL " << f.text.str() << "\n";
  }
};
#define EXPECT_TRUE(c) \
  if (static_cast<bool>(c)) { \
  } else \
    Report() = Failure(__FILE__, __LINE__, #c)
#define ASSERT_TRUE(c) \
  if (static_cast<bool>(c)) { \
  } else \
    return Report() = Failure(__FILE__, __LINE__, #c)
#define EXPECT_FALSE(c) EXPECT_TRUE(!(c))
#define EXPECT_EQ(a, b) EXPECT_TRUE((a) == (b))
#define EXPECT_GT(a, b) EXPECT_TRUE((a) > (b))
#define EXPECT_LT(a, b) EXPECT_TRUE((a) < (b))
#define EXPECT_LE(a, b) EXPECT_TRUE((a) <= (b))
#define ASSERT_EQ(a, b) ASSERT_TRUE((a) == (b))
#define ASSERT_NE(a, b) ASSERT_TRUE((a) != (b))
#define ASSERT_GT(a, b) ASSERT_TRUE((a) > (b))

/* TEST(group, name) { ... }: run in order by runTests(), which returns the exit code. */
struct Test {
  const char* name;
  void (*run)();
  static std::vector<Test>& all() {
    static std::vector<Test> tests;
    return tests;
  }
  Test(const char* n, void (*r)()) : name(n), run(r) { all().push_back(*this); }
};
#define TEST(group, name) \
  static void group##_##name(); \
  static const Test s_##group##_##name(#group "." #name, group##_##name); \
  static void group##_##name()

inline int runTests() {
  const std::vector<Test> tests = Test::all();
  for (const Test& t : tests) {
    const int before = Failure::count();
    t.run();
    std::printf("%s %s\n", Failure::count() == before ? "ok  " : "FAIL", t.name);
  }
  if (Failure::count() == 0) std::printf("ALL PASS\n");
  else std::printf("%d checks failed\n", Failure::count());
  return Failure::count() == 0 ? 0 : 1;
}

using Bytes = std::vector<uint8_t>;

inline Bytes operator+(Bytes a, const Bytes& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

struct BitWriter {
  Bytes out;
  size_t bits = 0;
  void put(const uint32_t value, const int n) {
    for (int i = n - 1; i >= 0; --i) {
      if (bits % 8 == 0) out.push_back(0);
      if ((value >> i) & 1u) out.back() |= static_cast<uint8_t>(0x80u >> (bits % 8));
      ++bits;
    }
  }
};

inline Bytes unitOf(const size_t len, const uint32_t seed) {
  Bytes u(len);
  for (size_t i = 0; i < len; ++i) u[i] = static_cast<uint8_t>(seed * 31u + i * 7u + (i >> 8));
  return u;
}

#endif
