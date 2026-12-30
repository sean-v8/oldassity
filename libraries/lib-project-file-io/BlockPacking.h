#pragma once

#include <zstd.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

namespace BlockPacking {
using Bytes = std::vector<char>;
using Clock = std::chrono::steady_clock;
constexpr size_t maxBytes = 16 * 1024 * 1024;
struct Counters {
   std::atomic<unsigned long long> input{}, stored{}, decoded{}, encodeUs{}, decodeUs{};
};
inline Counters totals;
inline std::atomic<unsigned long long> nextKey{1};

inline unsigned long long Elapsed(Clock::time_point start)
{
   return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}

// Move the four byte lanes together without any floating-point arithmetic.
// A raw fallback is indicated by an empty result.
inline Bytes Encode(const char *src, size_t n)
{
   if (!src || n < 1024 || n > maxBytes || n % 4)
      return {};
   const auto start = Clock::now();
   thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)>
      ctx{ZSTD_createCCtx(), ZSTD_freeCCtx};
   if (!ctx || ZSTD_isError(ZSTD_CCtx_setParameter(ctx.get(), ZSTD_c_compressionLevel, 1)) ||
       ZSTD_isError(ZSTD_CCtx_setParameter(ctx.get(), ZSTD_c_checksumFlag, 1)))
      return {};
   Bytes shuffled(n), result(ZSTD_compressBound(n));
   for (size_t i = 0; i < n / 4; ++i)
      for (size_t j = 0; j < 4; ++j)
         shuffled[j * (n / 4) + i] = src[4 * i + j];
   const auto size = ZSTD_compress2(ctx.get(), result.data(), result.size(), shuffled.data(), n);
   if (ZSTD_isError(size) || size >= n - n / 20)
      result.clear();
   else
      result.resize(size);
   totals.input += n;
   totals.stored += result.empty() ? n : result.size();
   totals.encodeUs += Elapsed(start);
   return result;
}

// Single-entry caches per reader for PCM and summary slices. Unique object
// keys cannot alias SQLite row IDs reused across undo, deletion or projects.
inline const char *Decode(unsigned long long key, bool fine, const char *src,
   size_t bytes, size_t n)
{
   struct Page { unsigned long long key{}; Bytes samples; };
   thread_local Page pages[2];
   auto &page = pages[fine];
   if (!src || !key || !n || n > maxBytes || n % 4 || bytes >= n)
      return nullptr;
   if (page.key == key && page.samples.size() == n)
      return page.samples.data();
   const auto start = Clock::now();
   if (ZSTD_getFrameContentSize(src, bytes) != n)
      return nullptr;
   Bytes shuffled(n);
   if (ZSTD_decompress(shuffled.data(), n, src, bytes) != n)
      return nullptr;
   page.key = 0;
   page.samples.resize(n);
   for (size_t i = 0; i < n / 4; ++i)
      for (size_t j = 0; j < 4; ++j)
         page.samples[4 * i + j] = shuffled[j * (n / 4) + i];
   page.key = key;
   totals.decoded += n;
   totals.decodeUs += Elapsed(start);
   return page.samples.data();
}
}
