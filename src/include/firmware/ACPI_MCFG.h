#pragma once 
#include "abi/base_types.h"
#include "gSTResloveAPIs.h"
namespace ACPI_MCFG
{
     struct MCFG_Table_Entry {
        u64 BaseAddress;
        u16 PciSegmentGroupNumber;
        u8 StartBusNumber;
        u8 EndBusNumber;
        u8 Reserved[4];
    };
}
