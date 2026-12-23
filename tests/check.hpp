#pragma once
#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                              \
    }                                                                            \
  } while (0)

#define CHECK_EQ(a, b)                                                           \
  do {                                                                           \
    const auto ca_ = (a);                                                        \
    const auto cb_ = (b);                                                        \
    if (!(ca_ == cb_)) {                                                         \
      std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s (%lld vs %lld)\n",  \
                   __FILE__, __LINE__, #a, #b, (long long)ca_, (long long)cb_);  \
      std::abort();                                                              \
    }                                                                            \
  } while (0)
