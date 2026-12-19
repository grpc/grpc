//
//
// Copyright 2015 gRPC authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
//

#include "src/core/util/useful.h"

#include <grpc/support/port_platform.h>
#include <stdint.h>

#include <cstddef>
#include <limits>
#include <memory>
#include <type_traits>

#include "gtest/gtest.h"

namespace grpc_core {

TEST(UsefulTest, ClampWorks) {
  EXPECT_EQ(Clamp(1, 0, 2), 1);
  EXPECT_EQ(Clamp(0, 0, 2), 0);
  EXPECT_EQ(Clamp(2, 0, 2), 2);
  EXPECT_EQ(Clamp(-1, 0, 2), 0);
  EXPECT_EQ(Clamp(3, 0, 2), 2);
}

TEST(UsefulTest, ClampToNonNegativeIntWorks) {
  // Verifies ClampToNonNegativeInt clamps signed and unsigned values to
  // [0, INT_MAX].
  constexpr int kMaxInt = std::numeric_limits<int>::max();

  // Return type must always be int regardless of input integer type.
  static_assert(
      std::is_same_v<decltype(ClampToNonNegativeInt(int8_t{0})), int>);
  static_assert(std::is_same_v<decltype(ClampToNonNegativeInt(0)), int>);
  static_assert(
      std::is_same_v<decltype(ClampToNonNegativeInt(int64_t{0})), int>);
  static_assert(
      std::is_same_v<decltype(ClampToNonNegativeInt(ptrdiff_t{0})), int>);
  static_assert(
      std::is_same_v<decltype(ClampToNonNegativeInt(uint8_t{0u})), int>);
  static_assert(std::is_same_v<decltype(ClampToNonNegativeInt(0u)), int>);
  static_assert(
      std::is_same_v<decltype(ClampToNonNegativeInt(uint64_t{0u})), int>);
  static_assert(
      std::is_same_v<decltype(ClampToNonNegativeInt(size_t{0u})), int>);

  // Compile-time constexpr evaluation for signed and unsigned boundaries.
  static_assert(ClampToNonNegativeInt(-5) == 0);
  static_assert(ClampToNonNegativeInt(0) == 0);
  static_assert(ClampToNonNegativeInt(1) == 1);
  static_assert(ClampToNonNegativeInt(kMaxInt - 1) == kMaxInt - 1);
  static_assert(ClampToNonNegativeInt(kMaxInt) == kMaxInt);
  static_assert(ClampToNonNegativeInt(std::numeric_limits<int64_t>::min()) ==
                0);
  static_assert(ClampToNonNegativeInt(static_cast<int64_t>(kMaxInt) + 1) ==
                kMaxInt);
  static_assert(ClampToNonNegativeInt(std::numeric_limits<int64_t>::max()) ==
                kMaxInt);
  static_assert(ClampToNonNegativeInt(0u) == 0);
  static_assert(ClampToNonNegativeInt(1u) == 1);
  static_assert(ClampToNonNegativeInt(42u) == 42);
  static_assert(ClampToNonNegativeInt(static_cast<uint64_t>(kMaxInt) + 1u) ==
                kMaxInt);
  static_assert(ClampToNonNegativeInt(std::numeric_limits<uint64_t>::max()) ==
                kMaxInt);

  // Signed 32-bit bounds: negative values clamp to zero.
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int>::min()), 0);
  EXPECT_EQ(ClampToNonNegativeInt(-1), 0);
  EXPECT_EQ(ClampToNonNegativeInt(0), 0);
  EXPECT_EQ(ClampToNonNegativeInt(1), 1);
  EXPECT_EQ(ClampToNonNegativeInt(42), 42);
  EXPECT_EQ(ClampToNonNegativeInt(kMaxInt - 1), kMaxInt - 1);
  EXPECT_EQ(ClampToNonNegativeInt(kMaxInt), kMaxInt);

  // Signed 64-bit bounds: extremes clamp to 0 and INT_MAX.
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int64_t>::min()), 0);
  EXPECT_EQ(ClampToNonNegativeInt(int64_t{-1}), 0);
  EXPECT_EQ(ClampToNonNegativeInt(int64_t{0}), 0);
  EXPECT_EQ(ClampToNonNegativeInt(int64_t{1}), 1);
  EXPECT_EQ(ClampToNonNegativeInt(int64_t{42}), 42);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int64_t>(kMaxInt) - 1),
            kMaxInt - 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int64_t>(kMaxInt)), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int64_t>(kMaxInt) + 1), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int64_t>::max()),
            kMaxInt);

  // Signed ptrdiff_t bounds clamp to 0 and INT_MAX.
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<ptrdiff_t>::min()), 0);
  EXPECT_EQ(ClampToNonNegativeInt(ptrdiff_t{-1}), 0);
  EXPECT_EQ(ClampToNonNegativeInt(ptrdiff_t{0}), 0);
  EXPECT_EQ(ClampToNonNegativeInt(ptrdiff_t{1}), 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<ptrdiff_t>(kMaxInt) - 1),
            kMaxInt - 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<ptrdiff_t>(kMaxInt)), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<ptrdiff_t>::max()),
            kMaxInt);

  // Unsigned 32-bit bounds: values above INT_MAX clamp to INT_MAX.
  EXPECT_EQ(ClampToNonNegativeInt(0u), 0);
  EXPECT_EQ(ClampToNonNegativeInt(1u), 1);
  EXPECT_EQ(ClampToNonNegativeInt(42u), 42);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint32_t>(kMaxInt) - 1u),
            kMaxInt - 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint32_t>(kMaxInt)), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint32_t>(kMaxInt) + 1u),
            kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<uint32_t>::max()),
            kMaxInt);

  // Unsigned 64-bit bounds, including bit-63 wrap boundary.
  EXPECT_EQ(ClampToNonNegativeInt(uint64_t{0u}), 0);
  EXPECT_EQ(ClampToNonNegativeInt(uint64_t{1u}), 1);
  EXPECT_EQ(ClampToNonNegativeInt(uint64_t{42u}), 42);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint64_t>(kMaxInt) - 1u),
            kMaxInt - 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint64_t>(kMaxInt)), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint64_t>(kMaxInt) + 1u),
            kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint64_t>(kMaxInt) + 100u),
            kMaxInt);
  EXPECT_EQ(
      ClampToNonNegativeInt(
          static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1u),
      kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<uint64_t>::max()),
            kMaxInt);

  // size_t bounds clamp oversized values to INT_MAX.
  EXPECT_EQ(ClampToNonNegativeInt(size_t{0u}), 0);
  EXPECT_EQ(ClampToNonNegativeInt(size_t{1u}), 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<size_t>(kMaxInt) - 1u),
            kMaxInt - 1);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<size_t>(kMaxInt)), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<size_t>(kMaxInt) + 1u), kMaxInt);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<size_t>::max()), kMaxInt);

  // Narrow integer types preserve non-negative values and clamp negatives.
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int8_t>::min()), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int8_t>(-1)), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int8_t>(0)), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int8_t>(1)), 1);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int8_t>::max()), 127);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint8_t>(0u)), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint8_t>(1u)), 1);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<uint8_t>::max()), 255);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int16_t>::min()), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int16_t>(-1)), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int16_t>(0)), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<int16_t>(1)), 1);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<int16_t>::max()), 32767);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint16_t>(0u)), 0);
  EXPECT_EQ(ClampToNonNegativeInt(static_cast<uint16_t>(1u)), 1);
  EXPECT_EQ(ClampToNonNegativeInt(std::numeric_limits<uint16_t>::max()), 65535);
}

TEST(UsefulTest, ArraySize) {
  int four[4];
  int five[5];

  EXPECT_EQ(GPR_ARRAY_SIZE(four), 4);
  EXPECT_EQ(GPR_ARRAY_SIZE(five), 5);
}

TEST(UsefulTest, BitOps) {
  uint32_t bitset = 0;

  EXPECT_EQ(SetBit(&bitset, 3), 8);
  EXPECT_EQ(GetBit(bitset, 3), 1);
  EXPECT_EQ(SetBit(&bitset, 1), 10);
  EXPECT_EQ(ClearBit(&bitset, 3), 2);
  EXPECT_EQ(GetBit(bitset, 3), 0);
}

TEST(UsefulTest, RoundUpToPowerOf2) {
  EXPECT_EQ(RoundUpToPowerOf2(0), 0);
  EXPECT_EQ(RoundUpToPowerOf2(1), 1);
  EXPECT_EQ(RoundUpToPowerOf2(2), 2);
  EXPECT_EQ(RoundUpToPowerOf2(3), 4);
  EXPECT_EQ(RoundUpToPowerOf2(4), 4);
  EXPECT_EQ(RoundUpToPowerOf2(5), 8);
  EXPECT_EQ(RoundUpToPowerOf2(6), 8);
  EXPECT_EQ(RoundUpToPowerOf2(7), 8);
  EXPECT_EQ(RoundUpToPowerOf2(8), 8);
}

TEST(UsefulTest, LowestOneBit8) {
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(0)), 0);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(1)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(2)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(3)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(4)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(5)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(6)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(7)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(8)), 8);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(9)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(10)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(11)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(12)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(13)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(14)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(15)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(16)), 16);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(127)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint8_t>(128)), 128);
}

TEST(UsefulTest, LowestOneBit16) {
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(0)), 0);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(1)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(2)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(3)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(4)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(5)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(6)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(7)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(8)), 8);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(9)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(10)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(11)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(12)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(13)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(14)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(15)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(16)), 16);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(32767)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint16_t>(32768)), 32768);
}

TEST(UsefulTest, LowestOneBit32) {
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(0)), 0);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(1)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(2)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(3)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(4)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(5)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(6)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(7)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(8)), 8);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(9)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(10)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(11)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(12)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(13)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(14)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(15)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(16)), 16);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(2147483647)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint32_t>(2147483648)), 2147483648);
}

TEST(UsefulTest, LowestOneBit64) {
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(0)), 0);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(1)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(2)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(3)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(4)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(5)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(6)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(7)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(8)), 8);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(9)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(10)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(11)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(12)), 4);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(13)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(14)), 2);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(15)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(16)), 16);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(9223372036854775807)), 1);
  EXPECT_EQ(LowestOneBit(static_cast<uint64_t>(9223372036854775808U)),
            9223372036854775808U);
}

}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
