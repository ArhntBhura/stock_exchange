#pragma once

#include <cstdio>
#include <cstdlib>
#include <source_location>

// Reports the failing check's location even when assertions are disabled.
inline void check(bool passed, std::source_location site =
                                   std::source_location::current()) {
  if (!passed) {
    std::fprintf(stderr, "%s:%u: check failed\n", site.file_name(), site.line());
    std::abort();
  }
}
