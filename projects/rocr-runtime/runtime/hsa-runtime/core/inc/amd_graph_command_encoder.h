/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: 2026 Kaden Schutt <kaden@hipfire.dev>
 * SPDX-FileCopyrightText: 2026 Advanced Micro Devices, Inc.
 */

#ifndef HSA_RUNTIME_CORE_INC_AMD_GRAPH_COMMAND_ENCODER_H_
#define HSA_RUNTIME_CORE_INC_AMD_GRAPH_COMMAND_ENCODER_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "inc/hsa.h"
#include "inc/hsa_ven_amd_graph.h"

namespace rocr::graph {

struct GraphCommandCapability {
  hsa_ven_amd_graph_encoder_family_t family;
  bool compile_supported;
  bool runtime_qualified;
};

inline GraphCommandCapability GetGraphCommandCapability(uint32_t major, uint32_t minor,
                                                        uint32_t stepping) {
  if (major == 11) {
    return {HSA_VEN_AMD_GRAPH_ENCODER_GFX11, true, minor == 5 && stepping == 1};
  }
  return {HSA_VEN_AMD_GRAPH_ENCODER_NONE, false, false};
}

struct Gfx11KernelImage {
  uint64_t code_entry;
  uint32_t compute_pgm_rsrc1;
  uint32_t compute_pgm_rsrc2;
  uint32_t compute_pgm_rsrc3;
  uint16_t kernel_code_properties;
  uint16_t kernarg_preload_length;
};

// Encodes one collapsed graph batch as a PM4 command list executed by the command processor as a
// single AQL vendor packet. The per-dispatch register image follows rocclr/libhsakmt
// CmdUtil::BuildDispatch(), the only shipped ROCm AQL->PM4 compute translation on this stack, field
// by field; anything that cannot be reproduced that way is rejected so the caller keeps AQL.
class Gfx11CommandEncoder {
 public:
  Gfx11CommandEncoder() {
    AcquireSystem();
    EmitTmpRingPlaceholder();
  }

  bool Append(const hsa_kernel_dispatch_packet_t& packet, const Gfx11KernelImage& image,
              uint32_t kernel_flags, hsa_ven_amd_graph_dependency_t dependency) {
    if ((kernel_flags & HSA_VEN_AMD_GRAPH_KERNEL_DYNAMIC_CALLSTACK) != 0 ||
        (image.kernel_code_properties & ~kSupportedKernelProperties) != 0 ||
        (packet.private_segment_size != 0 &&
         (image.kernel_code_properties & kEnableSgprPrivateSegmentBuffer) != 0) ||
        image.kernarg_preload_length != 0 || image.code_entry == 0 ||
        (image.code_entry & 0xff) != 0) {
      return false;
    }
    // A dispatch the packet processor cannot retire has no end-of-pipe event, and the event write
    // that separates it from the next dispatch would then wait for it forever. Zero workgroups in
    // any dimension, and grids that are not a whole number of thread groups, fall in that class:
    // AQL never has to express them because the command processor derives the work-group count
    // from the packet itself.
    if (packet.workgroup_size_x == 0 || packet.workgroup_size_y == 0 ||
        packet.workgroup_size_z == 0 || packet.grid_size_x == 0 ||
        packet.grid_size_y == 0 || packet.grid_size_z == 0 ||
        packet.grid_size_x % packet.workgroup_size_x != 0 ||
        packet.grid_size_y % packet.workgroup_size_y != 0 ||
        packet.grid_size_z % packet.workgroup_size_z != 0) {
      return false;
    }

    const uint32_t lds_blocks = packet.group_segment_size / kLdsGranule +
                                (packet.group_segment_size % kLdsGranule != 0);
    if (lds_blocks > (kLdsSizeMask >> kLdsSizeShift)) {
      return false;
    }
    const uint32_t rsrc2 =
        (image.compute_pgm_rsrc2 & ~kLdsSizeMask) | (lds_blocks << kLdsSizeShift);

    if (dispatch_count_ != 0) {
      if (dependency == HSA_VEN_AMD_GRAPH_DEPENDENCY_SAME_AGENT_RMW) {
        DependencyRmwSameAgent();
      } else if (dependency == HSA_VEN_AMD_GRAPH_DEPENDENCY_VMEM_ONLY &&
                 (kernel_flags & HSA_VEN_AMD_GRAPH_KERNEL_VERIFIED_VMEM_ONLY) != 0) {
        DependencyRmwVmem();
      } else {
        return false;
      }
    }

    // Re-emit the whole per-dispatch register set for every dispatch, as CmdUtil::BuildDispatch
    // does. The compute register file is shared by every dispatch in the command list, so a value
    // written for an earlier dispatch is not a valid default for this one, and the packet processor
    // is free to rewrite parts of it between dispatches.
    const uint32_t pgm[] = {
        static_cast<uint32_t>(image.code_entry >> 8),
        static_cast<uint32_t>(image.code_entry >> 40),
    };
    SetShRegs(kComputePgmLo, pgm, 2);
    const uint32_t rsrc[] = {image.compute_pgm_rsrc1 | kPgmRsrc1Priv, rsrc2};
    SetShRegs(kComputePgmRsrc1, rsrc, 2);
    SetShRegs(kComputePgmRsrc3, &image.compute_pgm_rsrc3, 1);
    // COMPUTE_TMPRING_SIZE is queue state, so it is emitted once for the list (see
    // EmitTmpRingPlaceholder) and patched with the queue's value at materialization time instead of
    // being reprogrammed per dispatch.
    const uint32_t workgroup[] = {packet.workgroup_size_x, packet.workgroup_size_y,
                                  packet.workgroup_size_z};
    SetShRegs(kComputeNumThreadX, workgroup, 3);
    const uint32_t resource_limits = kResourceLimitsUnlimited;
    SetShRegs(kComputeResourceLimits, &resource_limits, 1);
    // COMPUTE_STATIC_THREAD_MGMT_SE0..7 are deliberately left alone: they carry the queue's CU
    // mask, are programmed by the kernel at MQD creation (all CUs enabled for a normal queue), and
    // the mask cannot be reconstructed here from a hsa CU mask without the kernel's SE mapping.
    // Overwriting them with all ones would silently widen a CU-masked queue.

    uint32_t user_sgprs[6] = {};
    size_t user_sgpr_count = 0;
    if ((image.kernel_code_properties & kEnableSgprPrivateSegmentBuffer) != 0) {
      user_sgpr_count += 4;
    }
    if ((image.kernel_code_properties & kEnableSgprKernargSegmentPtr) != 0) {
      if (packet.kernarg_address == nullptr) {
        return false;
      }
      const uint64_t kernarg = reinterpret_cast<uint64_t>(packet.kernarg_address);
      user_sgprs[user_sgpr_count++] = static_cast<uint32_t>(kernarg);
      user_sgprs[user_sgpr_count++] = static_cast<uint32_t>(kernarg >> 32);
    }
    if (user_sgpr_count != 0) {
      SetShRegs(kComputeUserData0, user_sgprs, user_sgpr_count);
    }

    const uint32_t workgroups[] = {
        packet.grid_size_x / packet.workgroup_size_x,
        packet.grid_size_y / packet.workgroup_size_y,
        packet.grid_size_z / packet.workgroup_size_z,
    };
    const uint32_t wave_mode =
        (image.kernel_code_properties & kEnableWavefrontSize32) != 0 ? kInitiatorCsW32En : 0;
    const uint32_t initiator = kInitiatorComputeShaderEn | kInitiatorForceStartAt000 |
                               kInitiatorOrderedAppendEnbl | wave_mode;
    words_.push_back(Packet3(kPacket3DispatchDirect, 4, true));
    words_.insert(words_.end(), workgroups, workgroups + 3);
    words_.push_back(initiator);
    ++dispatch_count_;
    return true;
  }

  void Finish() { WaitComputeIdle(); }
  const std::vector<uint32_t>& words() const { return words_; }
  size_t dispatch_count() const { return dispatch_count_; }
  size_t tmpring_patch_dword() const { return tmpring_patch_dword_; }

 private:
  static constexpr uint32_t kPacket3SetShReg = 0x76;
  static constexpr uint32_t kPacket3DispatchDirect = 0x15;
  static constexpr uint32_t kPacket3EventWrite = 0x46;
  static constexpr uint32_t kPacket3AcquireMem = 0x58;
  // Packed compute dispatch map: the raw COMPUTE_* register offset minus 0x19a0.
  static constexpr uint32_t kComputeNumThreadX = 0x207;
  static constexpr uint32_t kComputePgmLo = 0x20c;
  static constexpr uint32_t kComputePgmRsrc1 = 0x212;
  static constexpr uint32_t kComputeResourceLimits = 0x215;
  static constexpr uint32_t kComputeTmpRingSize = 0x218;
  static constexpr uint32_t kComputePgmRsrc3 = 0x228;
  static constexpr uint32_t kComputeUserData0 = 0x240;
  static constexpr uint32_t kLdsSizeMask = 0x00ff8000;
  static constexpr uint32_t kLdsSizeShift = 15;
  static constexpr uint32_t kLdsGranule = 512;
  // COMPUTE_PGM_RSRC1.PRIV. The compiler never sets it (llvm SIProgramInfo::Priv stays 0 for
  // compute kernels), while CmdUtil::BuildDispatch() sets it for every gfx11 dispatch.
  static constexpr uint32_t kPgmRsrc1Priv = 1u << 20;
  // COMPUTE_RESOURCE_LIMITS.WAVES_PER_SH: all ones, i.e. no occupancy throttle, as
  // CmdUtil::BuildDispatch() programs it.
  static constexpr uint32_t kResourceLimitsUnlimited = 0x3ff;
  static constexpr uint32_t kInitiatorComputeShaderEn = 1u << 0;
  static constexpr uint32_t kInitiatorForceStartAt000 = 1u << 2;
  // COMPUTE_DISPATCH_INITIATOR: compute shader enable, thread ids from 0, this bit, and wave32
  // select. `CmdUtil::BuildDispatch()` sets USE_THREAD_DIMENSIONS (bit 5) here instead; with this
  // project's work-item `DIM_*` encoding that makes the packet processor under-dispatch
  // (`Unit_hipGraph_SimpleGraphWithKernel` leaves the tail of the grid unwritten), so bit 5 stays
  // clear on gfx11.5 and this is the combination the graph suites validate.
  static constexpr uint32_t kInitiatorOrderedAppendEnbl = 1u << 3;
  static constexpr uint32_t kInitiatorCsW32En = 1u << 15;
  static constexpr uint16_t kEnableSgprPrivateSegmentBuffer = 1 << 0;
  static constexpr uint16_t kEnableSgprKernargSegmentPtr = 1 << 3;
  static constexpr uint16_t kEnableWavefrontSize32 = 1 << 10;
  static constexpr uint16_t kSupportedKernelProperties =
      kEnableSgprPrivateSegmentBuffer | kEnableSgprKernargSegmentPtr |
      kEnableWavefrontSize32;

  static uint32_t Packet3(uint32_t opcode, uint32_t body_dwords, bool compute) {
    return (3u << 30) | ((body_dwords - 1) << 16) | (opcode << 8) |
           (compute ? 1u << 1 : 0);
  }

  void AcquireSystem() {
    words_.insert(words_.end(), {
        Packet3(kPacket3AcquireMem, 7, false), 0, UINT32_MAX, 0xff, 0, 0, 4,
        (1u << 16) | (1u << 15) | (1u << 14) | (1u << 9) | (1u << 8) |
            (1u << 7) | (1u << 6) | (1u << 5) | (1u << 4) | 1u,
    });
  }

  // One placeholder for the whole list; CommandList copies the list per queue and patches this
  // dword with the queue's COMPUTE_TMPRING_SIZE, so a retained list neither zeroes the queue's
  // scratch configuration nor depends on it.
  void EmitTmpRingPlaceholder() {
    const uint32_t zero = 0;
    SetShRegs(kComputeTmpRingSize, &zero, 1);
    tmpring_patch_dword_ = words_.size() - 1;
  }

  void WaitComputeIdle() {
    words_.push_back(Packet3(kPacket3EventWrite, 1, false));
    words_.push_back(0x407);
  }

  void DependencyRmwSameAgent() {
    WaitComputeIdle();
    EmitAcquire(0x00380);
  }

  void DependencyRmwVmem() {
    WaitComputeIdle();
    EmitAcquire(0x00300);
  }

  void EmitAcquire(uint32_t gcr_cntl) {
    words_.insert(words_.end(), {
        Packet3(kPacket3AcquireMem, 7, false), 0, UINT32_MAX, 0x00ffffff, 0, 0, 10,
        gcr_cntl,
    });
  }

  void SetShRegs(uint32_t first, const uint32_t* values, size_t count) {
    size_t i = 0;
    while (i < count) {
      const size_t run_start = i;
      while (i < count && i - run_start < kMaxShRegRun) {
        ++i;
      }
      const size_t run_count = i - run_start;
      words_.push_back(Packet3(kPacket3SetShReg,
                               1 + static_cast<uint32_t>(run_count), true));
      words_.push_back(first + static_cast<uint32_t>(run_start));
      words_.insert(words_.end(), values + run_start, values + run_start + run_count);
    }
  }

  static constexpr size_t kMaxShRegRun = 16;
  static constexpr size_t kNoPatchDword = static_cast<size_t>(-1);

  std::vector<uint32_t> words_;
  size_t dispatch_count_ = 0;
  size_t tmpring_patch_dword_ = kNoPatchDword;
};

}  // namespace rocr::graph

#endif  // HSA_RUNTIME_CORE_INC_AMD_GRAPH_COMMAND_ENCODER_H_
