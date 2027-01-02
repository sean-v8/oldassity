#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <vector>

// Single file writer -> UI. Never wait for painting or allocate on the writer.
// If the UI stalls, merge pending extrema until there is space again.
class RecordingEnvelope final
{
   struct Bin {
      uint64_t end;
      float low, high;

      void Merge(const Bin &other) noexcept
      {
         end = other.end;
         low = std::min(low, other.low);
         high = std::max(high, other.high);
      }
   };
   std::array<Bin, 4096> queue{};
   std::atomic<size_t> read{0}, write{0};
   Bin pending{};
   uint64_t published{};
   std::deque<Bin> recent;
   std::vector<Bin> history;
   uint64_t stride = 256;

public:
   RecordingEnvelope(double start, double rate) : start(start), rate(rate) {}
   const double start, rate;

   void Append(const float *data, size_t count) noexcept
   {
      while (count) {
         const auto n = std::min<size_t>(count, 256 - pending.end % 256);
         const auto bounds = std::minmax_element(data, data + n);
         Bin bin{pending.end + n, *bounds.first, *bounds.second};
         if (pending.end == published)
            pending = bin;
         else
            pending.Merge(bin);
         count -= n;
         data += n;
         if (pending.end % 256)
            continue;
         const auto i = write.load(std::memory_order_relaxed);
         const auto next = (i + 1) % queue.size();
         if (next != read.load(std::memory_order_acquire)) {
            queue[i] = pending;
            published = pending.end;
            write.store(next, std::memory_order_release);
         }
      }
   }

   // UI only. Bound storage even for unattended, multi-hour takes.
   void Update()
   {
      auto i = read.load(std::memory_order_relaxed);
      const auto stop = write.load(std::memory_order_acquire);
      while (i != stop) {
         recent.push_back(queue[i]);
         // Keep the leading edge at full preview resolution throughout the take.
         if (recent.size() > 32768) {
            const auto &bin = recent.front();
            if (history.size() == 65536 && history.back().end % stride == 0) {
               for (size_t j = 0; j < history.size() / 2; ++j) {
                  history[j] = history[2*j];
                  history[j].Merge(history[2*j+1]);
               }
               history.resize(history.size() / 2);
               stride *= 2;
            }
            if (!history.empty() && history.back().end % stride)
               history.back().Merge(bin);
            else
               history.push_back(bin);
            recent.pop_front();
         }
         i = (i + 1) % queue.size();
      }
      read.store(i, std::memory_order_release);
   }

   template<typename Draw>
   void Visit(double left, double right, int width, Draw draw) const
   {
      if (width <= 0 || right <= left)
         return;
      const double first = (left - start) * rate;
      const double step = (right - left) * rate / width;
      const auto after = [first](const auto &bins) {
         return std::upper_bound(bins.begin(), bins.end(), first,
            [](double frame, const Bin &bin) { return frame < bin.end; });
      };
      auto old = after(history);
      auto live = after(recent);
      const auto current = [&]() -> const Bin * {
         if (old != history.end())
            return &*old;
         return live != recent.end() ? &*live : nullptr;
      };
      const auto advance = [&] {
         if (old != history.end())
            ++old;
         else
            ++live;
      };
      for (int x = 0; x < width && current(); ++x) {
         const double end = first + (x + 1) * step;
         if (end <= 0)
            continue;
         auto range = *current();
         while (current() && current()->end < end) {
            advance();
            if (current())
               range.Merge(*current());
         }
         draw(x, range.low, range.high);
         if (current() && current()->end == end)
            advance();
      }
   }
};
