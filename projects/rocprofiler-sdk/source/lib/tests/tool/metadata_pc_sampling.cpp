// MIT License
//
// Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "lib/output/metadata.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace
{
// Hardware can sample a wave retiring immediately past s_endpgm (the exact end
// of .text, still within [load_base, load_base + load_size)), where the
// disassembler returns nullptr.  get_instruction_index() must return -1 rather
// than dereferencing nullptr or corrupting the instruction cache.
TEST(MetadataPcSamplingTest, UndecodablePcReturnsMinusOne)
{
    rocprofiler::tool::metadata md{};

    const auto idx =
        md.get_instruction_index(rocprofiler_pc_t{.code_object_id = 2, .code_object_offset = 0x1d68});
    EXPECT_EQ(idx, -1);
    EXPECT_TRUE(md.get_pc_sample_instructions().empty());
    EXPECT_TRUE(md.get_pc_sample_comments().empty());
}

TEST(MetadataPcSamplingTest, ConcurrentUndecodableLookupsStaySafe)
{
    rocprofiler::tool::metadata md{};
    std::atomic<int>            failures{0};

    constexpr int            kThreads = 4;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for(int t = 0; t < kThreads; ++t)
    {
        workers.emplace_back([&md, &failures, t]() {
            for(uint64_t i = 0; i < 64; ++i)
            {
                const auto idx = md.get_instruction_index(rocprofiler_pc_t{
                    .code_object_id = static_cast<uint64_t>(t + 1), .code_object_offset = i * 4});
                if(idx != -1) failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for(auto& w : workers)
        w.join();

    EXPECT_EQ(failures.load(), 0);
    EXPECT_TRUE(md.get_pc_sample_instructions().empty());
    EXPECT_TRUE(md.get_pc_sample_comments().empty());
}
}  // namespace
