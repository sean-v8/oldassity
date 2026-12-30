// Standalone regression check: c++ -std=c++17 BlockPackingTest.cpp -lzstd -pthread
#include "../BlockPacking.h"
#include <cassert>
#include <cmath>
#include <cstring>
#include <future>
#include <random>

int main()
{
   using namespace BlockPacking;
   std::mt19937 generator(19);
   Bytes noise(1048576);
   for (auto &v : noise)
      v = static_cast<char>(generator());
   assert(Encode(noise.data(), noise.size()).empty());
   assert(Encode(noise.data(), 1020).empty());
   for (size_t length : {3072, 16388, 1048576}) {
      Bytes raw(length);
      for (size_t i = 0; i < length / 4; ++i) {
         const float x = 1.5f * std::sin(i * .021f);
         std::memcpy(raw.data() + 4 * i, &x, 4);
      }
      // Signed zero, infinity and a NaN payload must survive unchanged.
      const unsigned bits[] = {0x80000000, 0x7f800000, 0x7fc01234};
      std::memcpy(raw.data(), bits, sizeof bits);
      auto future = std::async(std::launch::async, Encode, raw.data(), length);
      auto packed = future.get();
      assert(!packed.empty() && packed.size() < length);
      const auto key = nextKey++;
      for (bool fine : {false, true}) {
         auto read = [&] { return Decode(key, fine, packed.data(), packed.size(), length); };
         auto result = read();
         assert(result && !std::memcmp(result, raw.data(), length));
         assert(read() == result);
         assert(!Decode(nextKey++, fine, packed.data(), packed.size(), length + 4));
         assert(!Decode(nextKey++, fine, packed.data(), packed.size() - 1, length));
         packed.back() ^= 1;
         assert(!Decode(nextKey++, fine, packed.data(), packed.size(), length));
         packed.back() ^= 1;
      }
   }
}
