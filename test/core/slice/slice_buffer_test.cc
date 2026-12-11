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

TEST(SliceBufferTest, MoveConstructAndAssignEdgeCases) {
  // Move-construct empty inlined buffer.
  {
    SliceBuffer empty;
    SliceBuffer moved(std::move(empty));
    EXPECT_EQ(moved.Count(), 0);
    EXPECT_EQ(moved.Length(), 0);
    EXPECT_EQ(empty.Count(), 0);   // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(empty.Length(), 0);  // NOLINT(bugprone-use-after-move)
  }
  // Move-construct inlined buffers of
  // counts 1..GRPC_SLICE_BUFFER_INLINE_ELEMENTS and heap-allocated buffers,
  // both with zero and non-zero take_first offset.
  for (size_t n :
       {size_t{1}, size_t{2}, size_t{GRPC_SLICE_BUFFER_INLINE_ELEMENTS},
        size_t{GRPC_SLICE_BUFFER_INLINE_ELEMENTS + 2}}) {
    for (bool pop_first : {false, true}) {
      SliceBuffer src;
      for (size_t i = 0; i < n; ++i) {
        src.AppendIndexed(MakeSlice(kNewSliceLength + i));
      }
      Slice popped;
      if (pop_first) {
        popped = src.TakeFirst();
      }
      const size_t expected_count = src.Count();
      const size_t expected_len = src.Length();
      SliceBuffer dst(std::move(src));
      EXPECT_EQ(src.Count(), 0);   // NOLINT(bugprone-use-after-move)
      EXPECT_EQ(src.Length(), 0);  // NOLINT(bugprone-use-after-move)
      EXPECT_EQ(dst.Count(), expected_count);
      EXPECT_EQ(dst.Length(), expected_len);
      if (pop_first) {
        dst.Prepend(std::move(popped));
        EXPECT_EQ(dst.Count(), n);
      }
      // Verify moved-from buffer remains reusable.
      src.AppendIndexed(
          MakeSlice(kNewSliceLength));  // NOLINT(bugprone-use-after-move)
      EXPECT_EQ(src.Count(), 1);        // NOLINT(bugprone-use-after-move)
      // Verify self-move-assignment is safe.
      auto& self_ref = dst;
      dst = std::move(self_ref);
      EXPECT_EQ(dst.Count(), n);
    }
  }
}

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
