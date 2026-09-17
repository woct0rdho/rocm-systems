// Copyright © Advanced Micro Devices, Inc., or its affiliates.
// SPDX-License-Identifier: MIT

#include <gtest/gtest.h>

#include <climits>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <type_traits>

#define private public
#include "lib/aqlprofile/core/pm4_factory.h"
#undef private
#include "lib/aqlprofile/core/gfx11_factory.h"
#include "lib/aqlprofile/def/gfx11_def.h"
#include "lib/aqlprofile/pm4/cmd_builder.h"
#include "lib/aqlprofile/pm4/sqtt_builder.h"

using namespace aql_profile;

namespace
{
// Helper to create a valid agent info struct
aqlprofile_agent_info_v1_t
makeTestAgentInfo(const char* gfxip = "gfx900")
{
    aqlprofile_agent_info_v1_t info{};
    info.agent_gfxip          = strdup(gfxip);
    info.cu_num               = 64;
    info.se_num               = 4;
    info.xcc_num              = 1;
    info.shader_arrays_per_se = 2;
    info.domain               = 0;
    info.location_id          = 0x1234;
    return info;
}

}  // namespace

// Test: Register agent and retrieve info (happy path)
TEST(Pm4FactoryTest, RegisterAgentAndGetAgentInfo)
{
    auto                      agentInfo = makeTestAgentInfo();
    aqlprofile_agent_handle_t handle    = RegisterAgent(&agentInfo);
    const AgentInfo*          info      = GetAgentInfo(handle);
    ASSERT_NE(info, nullptr) << "AgentInfo should not be null";
    EXPECT_EQ(info->cu_num, 64u);
    EXPECT_EQ(info->se_num, 4u);
    EXPECT_EQ(info->xcc_num, 1u);
    EXPECT_EQ(info->shader_arrays_per_se, 2u);
}

TEST(Pm4FactoryTest, Gfx1151SqEventCountUsesPhysicalWgpSpan)
{
    AgentInfo agentInfo{};
    strcpy(agentInfo.name, "gfx1151");
    strcpy(agentInfo.gfxip, "gfx1151");
    agentInfo.cu_num               = 20;
    agentInfo.se_num               = 2;
    agentInfo.xcc_num              = 1;
    agentInfo.shader_arrays_per_se = 2;
    agentInfo.cu_bitmap = {
        0x03,  // SE0 SA0: 1 active WGP
        0x0f,  // SE0 SA1: 2 active WGPs
        0x3f,  // SE1 SA0: 3 active WGPs
        0xff,  // SE1 SA1: 4 active WGPs
    };

    Pm4Factory::Destroy();
    Pm4Factory* factory = Pm4Factory::Create(&agentInfo, GFX115X_GPU_ID, false);
    ASSERT_NE(factory, nullptr);

    // Upstream's harvested-WGP path preserves physical slots and zero-fills
    // harvested WGPs, so sizing uses the highest active WGP plus one per SA.
    EXPECT_EQ(factory->GetNumEvents(HSA_VEN_AMD_AQLPROFILE_BLOCK_NAME_SQ), 16u);
    EXPECT_EQ(factory->GetBytesNeeded(HSA_VEN_AMD_AQLPROFILE_BLOCK_NAME_SQ),
              16u * sizeof(uint64_t));
    EXPECT_EQ(factory->GetNumEvents(AQLPROFILE_BLOCK_NAME_SQG), 2u);
    EXPECT_EQ(factory->GetBytesNeeded(AQLPROFILE_BLOCK_NAME_SQG), 2u * sizeof(uint64_t));
    EXPECT_EQ(factory->GetNumWGPs(), 4);

    Pm4Factory::Destroy();
}

TEST(Pm4FactoryTest, Gfx1151MapsToGfx115xAndGfx11Behavior)
{
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1151"), GFX115X_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1150"), GFX115X_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1100"), GFX11_GPU_ID);
    EXPECT_TRUE((std::is_base_of<Gfx11Factory, Gfx115xFactory>::value));
}

TEST(Pm4FactoryTest, Gfx1151FactoryUsesGfx115xSqttStatus2Masks)
{
    aqlprofile_agent_info_v1_t agentInfo{};
    agentInfo.agent_gfxip          = "gfx1151";
    agentInfo.cu_num               = 32;
    agentInfo.se_num               = 4;
    agentInfo.xcc_num              = 1;
    agentInfo.shader_arrays_per_se = 2;
    agentInfo.domain               = 0;
    agentInfo.location_id          = 0x1234;
    Pm4Factory::Destroy();

    aqlprofile_agent_handle_t handle  = RegisterAgent(&agentInfo);
    Pm4Factory*               factory = Pm4Factory::Create(handle);
    ASSERT_NE(factory, nullptr);
    EXPECT_EQ(factory->GetGpuId(), GFX115X_GPU_ID);
    EXPECT_TRUE(factory->IsGFX11());
    ASSERT_NE(factory->GetSqttBuilder(), nullptr);
    EXPECT_EQ(factory->GetSqttBuilder()->GetBufferFullMask(),
              SQ_THREAD_TRACE_STATUS2__BUF0_FULL_MASK | SQ_THREAD_TRACE_STATUS2__BUF1_FULL_MASK);
    EXPECT_EQ(factory->GetSqttBuilder()->GetLockDownFailMask(),
              SQ_THREAD_TRACE_STATUS2__PACKET_LOST_BUF_NO_LOCKDOWN_MASK);
    Pm4Factory::Destroy();
}

namespace
{
struct RecordedRegWrite
{
    Register reg;
    uint32_t value;
};

struct RecordedRegCopy
{
    Register    reg;
    const void* dst;
};

struct RecordingSqttCmdBuilder
{
    explicit RecordingSqttCmdBuilder(const reg_base_offset_table*) {}

    void BuildWriteUConfigRegPacket(pm4_builder::CmdBuffer*, const Register& reg, uint32_t val)
    {
        writes.push_back({reg, val});
    }
    void BuildWritePConfigRegPacket(pm4_builder::CmdBuffer*, const Register& reg, uint32_t val)
    {
        writes.push_back({reg, val});
    }
    void BuildWriteConfigRegPacket(pm4_builder::CmdBuffer*, const Register& reg, uint32_t val)
    {
        writes.push_back({reg, val});
    }
    void BuildWriteShRegPacket(pm4_builder::CmdBuffer*, const Register& reg, uint32_t val)
    {
        writes.push_back({reg, val});
    }
    void BuildCopyRegDataPacket(pm4_builder::CmdBuffer*,
                                const Register& reg,
                                const void*     dst,
                                uint32_t,
                                bool)
    {
        copies.push_back({reg, dst});
    }
    void BuildPredExecPacket(pm4_builder::CmdBuffer*, uint32_t, uint32_t) {}
    void BuildPrimeL2(pm4_builder::CmdBuffer*, uint64_t) {}
    void BuildCacheFlushPacket(pm4_builder::CmdBuffer*, size_t, size_t) {}
    void BuildWaitRegMemCommand(
        pm4_builder::CmdBuffer*, bool, const Register&, bool, uint32_t, uint32_t)
    {}
    void BuildThreadTraceEventFinish(pm4_builder::CmdBuffer*) {}
    void BuildGPUClockPacket(pm4_builder::CmdBuffer*, uint64_t*, const Register&, uint32_t) {}
    void BuildReadGPUClockPacket(pm4_builder::CmdBuffer*, uint64_t*) {}

    static std::vector<RecordedRegWrite> writes;
    static std::vector<RecordedRegCopy>  copies;
};

std::vector<RecordedRegWrite> RecordingSqttCmdBuilder::writes;
std::vector<RecordedRegCopy>  RecordingSqttCmdBuilder::copies;

int
findWriteIndex(const std::vector<RecordedRegWrite>& writes, const Register& reg)
{
    for(size_t i = 0; i < writes.size(); ++i)
        if(writes[i].reg == reg) return static_cast<int>(i);
    return -1;
}
}  // namespace

// Test the real GpuSqttBuilder<..., gfx115x_sqtt_prim> register-programming invariants:
//   - BASE is written before SIZE for BUF0 and BUF1 in Begin() and Swapbuffer()
//     (gfx11 latches BUF_BASE when BUF_SIZE is written, so writing SIZE first after
//     End() zeroes BASE faults at (BASE_HI << 44)).
//   - CTRL is programmed after BUF1 so double-buffer trace cannot start against stale BUF1.
//   - End()/ReadValues() and GetStatusPacket() read STATUS2 on gfx115x.
TEST(Pm4FactoryTest, Gfx115xSqttBuilderOrderingAndStatus2Invariants)
{
    using Prim = gfxip::gfx11::gfx115x_sqtt_prim;

    AgentInfo agentInfo{};
    strcpy(agentInfo.name, "gfx1151");
    strcpy(agentInfo.gfxip, "gfx1151");
    agentInfo.cu_num               = 16;
    agentInfo.se_num               = 1;
    agentInfo.xcc_num              = 1;
    agentInfo.shader_arrays_per_se = 2;

    pm4_builder::GpuSqttBuilder<RecordingSqttCmdBuilder, Prim> builder(&agentInfo);
    pm4_builder::TraceControl                                  control{};
    pm4_builder::CmdBuffer                                     cmd_buffer;

    pm4_builder::TraceConfig config{};
    config.se_number                = 1;
    config.xcc_number               = 1;
    config.se_mask                  = 1;
    config.targetCu                 = 1;
    config.target_cu_per_se[0]      = 1;
    config.capacity_per_se          = 0x100000;
    config.capacity_per_disabled_se = 0x1000;
    config.data_buffer_ptr          = reinterpret_cast<void*>(0x00007f0000100000ULL);
    config.data_buffer_size         = 0x100000;
    config.control_buffer_ptr       = &control;
    config.control_buffer_size      = sizeof(control);
    config.buffer_data[0]           = {reinterpret_cast<void*>(0x00007f0000200000ULL),
                                       reinterpret_cast<void*>(0x00007f0000100000ULL)};

    RecordingSqttCmdBuilder::writes.clear();
    RecordingSqttCmdBuilder::copies.clear();
    builder.Begin(&cmd_buffer, &config);

    const int buf0_base =
        findWriteIndex(RecordingSqttCmdBuilder::writes, Prim::SQ_THREAD_TRACE_BASE_ADDR);
    const int buf0_size =
        findWriteIndex(RecordingSqttCmdBuilder::writes, Prim::SQ_THREAD_TRACE_SIZE_ADDR);
    const int buf1_base =
        findWriteIndex(RecordingSqttCmdBuilder::writes, Prim::SQ_THREAD_TRACE_BUF1_BASE_LO_ADDR);
    const int buf1_size =
        findWriteIndex(RecordingSqttCmdBuilder::writes, Prim::SQ_THREAD_TRACE_BUF1_SIZE_ADDR);
    const int ctrl =
        findWriteIndex(RecordingSqttCmdBuilder::writes, Prim::SQ_THREAD_TRACE_CTRL_ADDR);

    ASSERT_GE(buf0_base, 0);
    ASSERT_GE(buf0_size, 0);
    ASSERT_GE(buf1_base, 0);
    ASSERT_GE(buf1_size, 0);
    ASSERT_GE(ctrl, 0);
    EXPECT_LT(buf0_base, buf0_size);
    EXPECT_LT(buf1_base, buf1_size);
    EXPECT_GT(ctrl, buf0_size);
    EXPECT_GT(ctrl, buf1_size);

    for(bool buf1 : {false, true})
    {
        RecordingSqttCmdBuilder::writes.clear();
        builder.Swapbuffer(&cmd_buffer,
                           &config,
                           reinterpret_cast<void*>(0x00007f0000400000ULL),
                           reinterpret_cast<void*>(0x00007f0000100000ULL),
                           0,
                           buf1);
        const auto reg_base =
            buf1 ? Prim::SQ_THREAD_TRACE_BUF1_BASE_LO_ADDR : Prim::SQ_THREAD_TRACE_BASE_ADDR;
        const auto reg_size =
            buf1 ? Prim::SQ_THREAD_TRACE_BUF1_SIZE_ADDR : Prim::SQ_THREAD_TRACE_SIZE_ADDR;
        const int base_idx = findWriteIndex(RecordingSqttCmdBuilder::writes, reg_base);
        const int size_idx = findWriteIndex(RecordingSqttCmdBuilder::writes, reg_size);
        ASSERT_GE(base_idx, 0);
        ASSERT_GE(size_idx, 0);
        EXPECT_LT(base_idx, size_idx);
    }

    RecordingSqttCmdBuilder::copies.clear();
    builder.End(&cmd_buffer, &config);
    ASSERT_EQ(RecordingSqttCmdBuilder::copies.size(), 4u);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[0].reg, Prim::SQ_THREAD_TRACE_STATUS_ADDR);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[0].dst, &control.status);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[1].reg, Prim::SQ_THREAD_TRACE_CNTR_ADDR);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[2].reg, Prim::SQ_THREAD_TRACE_WPTR_ADDR);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[3].reg, Prim::SQ_THREAD_TRACE_STATUS2_ADDR);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[3].dst, &control.status2);

    RecordingSqttCmdBuilder::copies.clear();
    builder.GetStatusPacket(&cmd_buffer, control, 0);
    ASSERT_EQ(RecordingSqttCmdBuilder::copies.size(), 1u);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[0].reg, Prim::SQ_THREAD_TRACE_STATUS2_ADDR);
    EXPECT_EQ(RecordingSqttCmdBuilder::copies[0].dst, &control.status_double_buffer);
}

// Test: GetAgentInfo returns nullptr for invalid handle
TEST(Pm4FactoryTest, GetAgentInfoInvalidHandleReturnsNull)
{
    aqlprofile_agent_handle_t invalidHandle{};
    invalidHandle.handle  = 99999;  // unlikely to exist
    const AgentInfo* info = GetAgentInfo(invalidHandle);
    EXPECT_EQ(info, nullptr);
}

// Test: gfx117X resolves to the dedicated factory id rather than falling back
// to the generic GFX11 id.
TEST(Pm4FactoryTest, GetGpuIdGfx117x)
{
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1170"), GFX117X_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1171"), GFX117X_GPU_ID);
}

// Test: the gfxip table is matched by ordered prefix, so adding "gfx117" must
// not shadow the neighbouring entries matched by shorter or longer prefixes.
TEST(Pm4FactoryTest, GetGpuIdPrefixOrderingIsPreserved)
{
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1100"), GFX11_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1151"), GFX115X_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1200"), GFX12_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx1250"), MI450_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx942"), MI300_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfx950"), MI350_GPU_ID);
    EXPECT_EQ(Pm4Factory::GetGpuId("gfxJunk"), INVAL_GPU_ID);
}

// Test: the enumerator sits between GFX11 and GFX12, which the relational
// comparisons used for PM4 dispatch and data collection rely on.
TEST(Pm4FactoryTest, Gfx117xGpuIdOrdering)
{
    EXPECT_GT(GFX117X_GPU_ID, GFX11_GPU_ID);
    EXPECT_LT(GFX117X_GPU_ID, GFX12_GPU_ID);
    EXPECT_GT(GFX117X_GPU_ID, MI350_GPU_ID);
}
