// Copyright 2022 The gRPC Authors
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

#include "src/core/lib/slice/slice_buffer.h"

#include <grpc/slice.h>
#include <grpc/support/alloc.h>
#include <grpc/support/port_platform.h>
#include <string.h>

#include <array>
#include <memory>
#include <utility>

#include "src/core/lib/slice/slice.h"
#include "src/core/util/grpc_check.h"
#include "gtest/gtest.h"

using ::grpc_core::Slice;
using ::grpc_core::SliceBuffer;

static constexpr int kNewSliceLength = 100;

Slice MakeSlice(size_t len) {
  GRPC_CHECK_GT(len, 0);
  unsigned char* contents = static_cast<unsigned char*>(gpr_malloc(len));
  memset(contents, 'a', len);
  return Slice(grpc_slice_new(contents, len, gpr_free));
}

TEST(SliceBufferTest, AddAndRemoveTest) {
  SliceBuffer sb;
  Slice first_slice = MakeSlice(kNewSliceLength);
  Slice second_slice = MakeSlice(kNewSliceLength);
  Slice first_slice_copy = first_slice.Copy();
  sb.Append(std::move(first_slice));
  sb.Append(std::move(second_slice));
  ASSERT_EQ(sb.Count(), 2);
  ASSERT_EQ(sb.Length(), 2 * kNewSliceLength);
  Slice popped = sb.TakeFirst();
  ASSERT_EQ(popped, first_slice_copy);
  ASSERT_EQ(sb.Count(), 1);
  ASSERT_EQ(sb.Length(), kNewSliceLength);
  sb.Prepend(std::move(popped));
  ASSERT_EQ(sb.Count(), 2);
  ASSERT_EQ(sb.Length(), 2 * kNewSliceLength);
  sb.Clear();
  ASSERT_EQ(sb.Count(), 0);
  ASSERT_EQ(sb.Length(), 0);
}

TEST(SliceBufferTest, SliceRefTest) {
  SliceBuffer sb;
  Slice first_slice = MakeSlice(kNewSliceLength);
  Slice second_slice = MakeSlice(kNewSliceLength + 1);
  Slice first_slice_copy = first_slice.Copy();
  Slice second_slice_copy = second_slice.Copy();
  ASSERT_EQ(sb.AppendIndexed(std::move(first_slice)), 0);
  ASSERT_EQ(sb.AppendIndexed(std::move(second_slice)), 1);
  Slice first_reffed = sb.RefSlice(0);
  Slice second_reffed = sb.RefSlice(1);
  ASSERT_EQ(first_reffed, first_slice_copy);
  ASSERT_EQ(second_reffed, second_slice_copy);
  ASSERT_EQ(sb.Count(), 2);
  ASSERT_EQ(sb.Length(), 2 * kNewSliceLength + 1);
  sb.Clear();
}

TEST(SliceBufferTest, CopyAndMovePrefixAcrossSlices) {
  SliceBuffer sb;
  sb.AppendIndexed(Slice::FromCopiedString("ab"));
  sb.AppendIndexed(Slice());
  sb.AppendIndexed(Slice::FromCopiedString("cdefghijklmnopqrstuvwxyz"));
  sb.AppendIndexed(Slice::FromCopiedString("yz"));

  std::array<uint8_t, 5> buffer{};
  const std::array<uint8_t, 5> expected = {'a', 'b', 'c', 'd', 0};
  grpc_slice_buffer_copy_first_into_buffer(sb.c_slice_buffer(), 4,
                                           buffer.data());
  EXPECT_EQ(buffer, expected);
  EXPECT_EQ(sb.Count(), 4);
  EXPECT_EQ(sb.JoinIntoSlice().as_string_view(),
            "abcdefghijklmnopqrstuvwxyzyz");

  buffer.fill(0);
  grpc_slice_buffer_move_first_into_buffer(sb.c_slice_buffer(), 4,
                                           buffer.data());
  EXPECT_EQ(buffer, expected);
  EXPECT_EQ(sb.Count(), 2);
  EXPECT_EQ(sb.JoinIntoSlice().as_string_view(), "efghijklmnopqrstuvwxyzyz");
}

TEST(SliceBufferTest, MovePrefixAtSliceBoundary) {
  SliceBuffer sb;
  sb.AppendIndexed(Slice());
  sb.AppendIndexed(Slice::FromCopiedString("ab"));
  sb.AppendIndexed(Slice());

  grpc_slice_buffer_move_first_into_buffer(sb.c_slice_buffer(), 0, nullptr);
  EXPECT_EQ(sb.Count(), 3);

  std::array<uint8_t, 2> buffer;
  const std::array<uint8_t, 2> expected = {'a', 'b'};
  grpc_slice_buffer_move_first_into_buffer(sb.c_slice_buffer(), buffer.size(),
                                           buffer.data());
  EXPECT_EQ(buffer, expected);
  EXPECT_EQ(sb.Length(), 0);
  ASSERT_EQ(sb.Count(), 1);
  EXPECT_TRUE(sb[0].empty());
}

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
