#pragma once
#include "abi/base_types.h"

namespace NVMe {
    namespace features {
        // Feature Identifiers (FID)
        constexpr u8 FID_NUMBER_OF_QUEUES            = 0x07;
        constexpr u8 FID_INTERRUPT_COALESCING        = 0x08;
        constexpr u8 FID_INTERRUPT_VECTOR_CONFIG     = 0x09;
        constexpr u8 FID_ASYNC_EVENT_CONFIG          = 0x0B;
        constexpr u8 FID_HOST_CTRL_THERMAL_MGMT      = 0x10;
        constexpr u8 FID_HOST_MEMORY_BUFFER          = 0x0D;

        // Get Features Select (SEL)
        constexpr u8 GET_SEL_CURRENT     = 0;
        constexpr u8 GET_SEL_DEFAULT     = 1;
        constexpr u8 GET_SEL_SAVED       = 2;
        constexpr u8 GET_SEL_SUPPORTED_CAPS = 3;
    }

    namespace features_detail {
        // Number of Queues (FID 07h)
        union nq_cdw11_t {
            u32 raw;
            struct {
                u32 nsqr : 16;  // Number of I/O Submission Queues Requested
                u32 ncqr : 16;  // Number of I/O Completion Queues Requested
            } __attribute__((packed));
        };

        union nq_cqe0_t {
            u32 raw;
            struct {
                u32 nsqr_minus_1 : 16;  // (NSQR - 1) allocated
                u32 ncqr_minus_1 : 16;  // (NCQR - 1) allocated
            } __attribute__((packed));
        };

        // Interrupt Coalescing (FID 08h)
        union int_coal_cdw11_t {
            u32 raw;
            struct {
                u32 thr : 8;   // Aggregation Threshold
                u32 time : 8;  // Aggregation Time (in 100us units)
                u32 : 16;
            } __attribute__((packed));
        };

        // Interrupt Vector Config (FID 09h)
        union iv_config_cdw11_t {
            u32 raw;
            struct {
                u32 iv : 16;   // Interrupt Vector
                u32 cd : 1;    // Coalescing Disable
                u32 : 15;
            } __attribute__((packed));
        };

        // Async Event Config (FID 0Bh)
        union aer_cfg_cdw11_t {
            u32 raw;
            struct {
                u32 sm : 1;    // SMART / Health
                u32 err : 1;   // Error Log
                u32 ns : 1;    // Namespace Attribute Notices
                u32 fw : 1;    // Firmware Activation Notices
                u32 tel : 1;   // Telemetry Log Notices
                u32 : 27;
            } __attribute__((packed));
        };

        // Host Memory Buffer (FID 0Dh)
        // CDW11: bits[31:16]=reserved, bits[3]=CTZ, bits[2]=HMNARE,
        //        bits[1]=MR, bits[0]=EHM (Figure 448)
        union hmb_cdw11_t {
            u32 raw;
            struct {
                u32 ehm    : 1;  // bit 0  Enable Host Memory
                u32 mr     : 1;  // bit 1  Memory Return
                u32 hmnare : 1;  // bit 2  Host Mem Non-op Access Restrict
                u32 ctz    : 1;  // bit 3  Cleared to Zero
                u32        : 28; // bits 31:04 reserved
            } __attribute__((packed));
        };

        // HMB Descriptor Entry (Figure 454): 16 bytes, physically contiguous
        struct __attribute__((packed)) hmb_descriptor_t {
            u64 baddr;   // Buffer Address (0-7), MPS-aligned
            u32 bsize;   // Buffer Size (8-11), in MPS units
            u32 rsvd;    // Reserved (12-15)
        };
        static_assert(sizeof(hmb_descriptor_t) == 16,
                      "hmb_descriptor_t must be 16 bytes");

        // Host Controller Thermal Management (FID 10h)
        // CDW11: bits[31:16] = TMT2, bits[15:0] = TMT1 (Figure 399)
        union hctm_cdw11_t {
            u32 raw;
            struct {
                u32 tmt1 : 16;  // bits[15:0] = Thermal Management Temperature 1
                u32 tmt2 : 16;  // bits[31:16] = Thermal Management Temperature 2
            } __attribute__((packed));
        };
    }
}
