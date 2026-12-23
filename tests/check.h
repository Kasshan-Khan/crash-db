#pragma once

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <source_location>
#include <string>
#include <utility>
#include <vector>

namespace check {

inline std::string context;  // printed with a failure, for example the seed

inline void that(bool ok, const std::string& what,
                 std::source_location at = std::source_location::current()) {
  if (!ok) {
    std::fprintf(stderr, "\n%s:%u: %s\n%s\n", at.file_name(), static_cast<unsigned>(at.line()),
                 what.c_str(), context.c_str());
    std::exit(1);
  }
}

template <class A, class B>
void equal(const A& actual, const B& expected,
           std::source_location at = std::source_location::current()) {
  if constexpr (requires { std::string(actual); }) {
    that(actual == expected,
         "expected: " + std::string(expected) + "\n   found: " + std::string(actual), at);
  } else if constexpr (requires { std::to_string(actual); }) {
    that(actual == expected,
         "expected " + std::to_string(expected) + ", found " + std::to_string(actual), at);
  } else {
    that(actual == expected, "the values differ", at);
  }
}

inline int run(const std::vector<std::pair<const char*, std::function<void()>>>& tests) {
  for (const auto& [name, test] : tests) {
    std::printf("%s ... ", name);
    std::fflush(stdout);
    context.clear();
    try {
      test();
    } catch (const std::exception& e) {
      std::fprintf(stderr, "\nunexpected exception: %s\n%s\n", e.what(), context.c_str());
      return 1;
    }
    std::printf("ok\n");
  }
  return 0;
}

}  // namespace check
