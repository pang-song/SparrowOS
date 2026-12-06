#include "arch/x86_64/PCIe/prased.h"
#include "log/printk.h"
#include "log/vprintkv2.h"

// NVMe 设备注册回调（由 NVMe 模块实现）
// 在 PCIe 枚举过程中对每个 NVMe 设备调用一次
void pcie_nvme_on_device(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, vaddr_t ecam_va);
ecams_container_t*global_container;
void pcie_bus_scan(ecam_node_t*node,uint8_t bus_num, uint32_t depth);
void pcie_an_ecam_print(vaddr_t vbase, uint32_t depth){//vbase为直接的底
    if(vbase == 0) return;

    // 读取header type字段 (偏移0x0E)
    uint8_t header_type = *(volatile uint8_t*)(vbase + 0x0E);
    bool is_multifunction = (header_type & PCI_HEADER_TYPE_MULTIFUNC) != 0;
    uint8_t type = header_type & PCI_HEADER_TYPE_MASK;

    pr_info("%*s[PCIe] ECAM Base: 0x%llx\n", (int)(depth * 4), "", (unsigned long long)vbase);
    pr_info("%*s[PCIe] Header Type: 0x%x%s\n", (int)(depth * 4), "", (uint32_t)type,
            is_multifunction ? " (Multi-function)" : "");

    if(type == PCI_HEADER_TYPE_ENDPOINT) {
        // Type 0: 端点设备
        pci_header_endpoint_t* header = reinterpret_cast<pci_header_endpoint_t*>(vbase);

        pr_info("%*s[PCIe] Device Type: Endpoint (Type 0)\n", (int)(depth * 4), "");
        pr_info("%*s[PCIe] Vendor ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->vendor_id);
        pr_info("%*s[PCIe] Device ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->device_id);
        pr_info("%*s[PCIe] Command: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->command);
        pr_info("%*s[PCIe] Status: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->status);
        pr_info("%*s[PCIe] Revision ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->revision_id);
        pr_info("%*s[PCIe] Class Code: 0x%x:%x:%x\n", (int)(depth * 4), "",
                (uint32_t)header->base_class, (uint32_t)header->sub_class, (uint32_t)header->prog_if);
        pr_info("%*s[PCIe] Cache Line Size: %u\n", (int)(depth * 4), "", (uint32_t)header->cache_line_size);
        pr_info("%*s[PCIe] Latency Timer: %u\n", (int)(depth * 4), "", (uint32_t)header->latency_timer);
        #ifdef USER_MODE
        // 打印BARs
        for(int i = 0; i < 6; i++) {
            if(header->bars[i] != 0) {
                // 检查是否为64位BAR
                if((header->bars[i] & 0x1) == 0) {  // 内存空间
                    uint8_t bar_type = (header->bars[i] >> 1) & 0x3;
                    if(bar_type == PCI_BAR_TYPE_64BIT) {
                        // 64位BAR: 需要组合下一个BAR
                        if(i + 1 < 6 && header->bars[i + 1] != 0) {
                            uint64_t full_addr = static_cast<uint64_t>(header->bars[i]) | 
                                               (static_cast<uint64_t>(header->bars[i + 1]) << 32);
                            pr_info("%*s[PCIe] BAR%d: 0x%llx (64-bit Memory, Full Address)\n",
                                    (int)(depth * 4), "", i, (unsigned long long)full_addr);
                            i++;  // 跳过下一个BAR,因为它已经被使用了
                        } else {
                            pr_info("%*s[PCIe] BAR%d: 0x%x (64-bit Memory, Incomplete)\n",
                                    (int)(depth * 4), "", i, (uint32_t)header->bars[i]);
                        }
                    } else {
                        pr_info("%*s[PCIe] BAR%d: 0x%x (32-bit Memory)\n",
                                (int)(depth * 4), "", i, (uint32_t)header->bars[i]);
                    }
                } else {
                    pr_info("%*s[PCIe] BAR%d: 0x%x (I/O Space)\n",
                            (int)(depth * 4), "", i, (uint32_t)header->bars[i]);
                }
            }
        }
        #endif
        #ifdef KERNEL_MODE
        // 枚举阶段不做破坏性 BAR 探测（不写 ~0）
        // 大小探测在 pre_init 或 kshell BDF --caps 中完成
        uint8_t bar_idx=0;
        while(bar_idx<6){
            bar_t bar={ .value=header->bars[bar_idx] };
            if(bar.io_field.identifier){
                uint32_t base=bar.value&~0x3;
                pr_info("%*s[PCIe] BAR%u: 0x%x (I/O Space)\n",
                        (int)(depth * 4), "", (uint32_t)bar_idx, base);
                bar_idx++; continue;
            }
            if(bar.mem_field.mem_type==0b10){
                bar_t bar_up={ .value=header->bars[bar_idx+1] };
                phyaddr_t bar_base=(bar.value&~0xf)|(uint64_t(bar_up.value)<<32);
                pr_info("%*s[PCIe] BAR%u: 0x%llx (64-bit Mem)\n",
                        (int)(depth * 4), "", (uint32_t)bar_idx, (unsigned long long)bar_base);
                bar_idx+=2; continue;
            }
            if(bar.mem_field.mem_type==0 && bar.value!=0){
                uint32_t base=bar.value&~0xF;
                pr_info("%*s[PCIe] BAR%u: 0x%x (32-bit Mem)\n",
                        (int)(depth * 4), "", (uint32_t)bar_idx, base);
                bar_idx++; continue;
            }
            bar_idx++;
        }
        #endif
        pr_info("%*s[PCIe] Subsystem Vendor ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->subsystem_vendor_id);
        pr_info("%*s[PCIe] Subsystem ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->subsystem_id);
        pr_info("%*s[PCIe] Expansion ROM Base: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->expansion_rom_base);
        pr_info("%*s[PCIe] Capabilities Pointer: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->capabilities_ptr);
        pr_info("%*s[PCIe] Interrupt Line: %u\n", (int)(depth * 4), "", (uint32_t)header->interrupt_line);
        pr_info("%*s[PCIe] Interrupt Pin: %u\n", (int)(depth * 4), "", (uint32_t)header->interrupt_pin);
        
    } else if(type == PCI_HEADER_TYPE_PCI_BRIDGE) {
        // Type 1: PCI-PCI桥
        pci_header_pci_bridge_t* header = reinterpret_cast<pci_header_pci_bridge_t*>(vbase);
        
        pr_info("%*s[PCIe] Device Type: PCI-PCI Bridge (Type 1)\n", (int)(depth * 4), "");
        pr_info("%*s[PCIe] Vendor ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->vendor_id);
        pr_info("%*s[PCIe] Device ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->device_id);
        pr_info("%*s[PCIe] Command: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->command);
        pr_info("%*s[PCIe] Status: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->status);
        pr_info("%*s[PCIe] Revision ID: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->revision_id);
        pr_info("%*s[PCIe] Class Code: 0x%x:%x:%x\n", (int)(depth * 4), "",
                (uint32_t)header->base_class, (uint32_t)header->sub_class, (uint32_t)header->prog_if);
        
        #ifdef USER_MODE
        // 打印BARs (PCI桥只有2个BAR)
        for(int i = 0; i < 2; i++) {
            if(header->bars[i] != 0) {
                // 检查是否为64位BAR
                if((header->bars[i] & 0x1) == 0) {  // 内存空间
                    uint8_t bar_type = (header->bars[i] >> 1) & 0x3;
                    if(bar_type == PCI_BAR_TYPE_64BIT) {
                        // 64位BAR: 需要组合下一个BAR
                        if(i + 1 < 2 && header->bars[i + 1] != 0) {
                            uint64_t full_addr = static_cast<uint64_t>(header->bars[i]) | 
                                               (static_cast<uint64_t>(header->bars[i + 1]) << 32);
                            pr_info("%*s[PCIe] BAR%d: 0x%llx (64-bit Memory, Full Address)\n",
                                    (int)(depth * 4), "", i, (unsigned long long)full_addr);
                            i++;  // 跳过下一个BAR,因为它已经被使用了
                        } else {
                            pr_info("%*s[PCIe] BAR%d: 0x%x (64-bit Memory, Incomplete)\n",
                                    (int)(depth * 4), "", i, (uint32_t)header->bars[i]);
                        }
                    } else {
                        pr_info("%*s[PCIe] BAR%d: 0x%x (32-bit Memory)\n",
                                (int)(depth * 4), "", i, (uint32_t)header->bars[i]);
                    }
                } else {
                    pr_info("%*s[PCIe] BAR%d: 0x%x (I/O Space)\n",
                            (int)(depth * 4), "", i, (uint32_t)header->bars[i]);
                }
            }
        }
        #endif
        
        #ifdef KERNEL_MODE
        // 枚举阶段不做破坏性 BAR 探测
        uint8_t bar_idx=0;
        while(bar_idx<2){
            bar_t bar={ .value=header->bars[bar_idx] };
            if(bar.io_field.identifier){
                pr_info("%*s[PCIe] BAR%u: 0x%x (I/O Space)\n",
                        (int)(depth * 4), "", (uint32_t)bar_idx, (uint32_t)(bar.value&~3));
                bar_idx++; continue;
            }
            if(bar.mem_field.mem_type==0b10){
                bar_t bar_up={ .value=header->bars[bar_idx+1] };
                phyaddr_t bar_base=(bar.value&~0xf)|(uint64_t(bar_up.value)<<32);
                pr_info("%*s[PCIe] BAR%u: 0x%llx (64-bit Mem)\n",
                        (int)(depth * 4), "", (uint32_t)bar_idx, (unsigned long long)bar_base);
                bar_idx+=2; continue;
            }
            if(bar.mem_field.mem_type==0 && bar.value!=0){
                pr_info("%*s[PCIe] BAR%u: 0x%x (32-bit Mem)\n",
                        (int)(depth * 4), "", (uint32_t)bar_idx, (uint32_t)(bar.value&~0xF));
                bar_idx++; continue;
            }
            bar_idx++;
        }
        #endif
        
        pr_info("%*s[PCIe] Primary Bus: %u\n", (int)(depth * 4), "", (uint32_t)header->primary_bus);
        pr_info("%*s[PCIe] Secondary Bus: %u\n", (int)(depth * 4), "", (uint32_t)header->secondary_bus);
        pr_info("%*s[PCIe] Subordinate Bus: %u\n", (int)(depth * 4), "", (uint32_t)header->subordinate_bus);
        
        pr_info("%*s[PCIe] I/O Base: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->io_base);
        pr_info("%*s[PCIe] I/O Limit: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->io_limit);
        pr_info("%*s[PCIe] Memory Base: 0x%x%x\n", (int)(depth * 4), "", (uint32_t)header->memory_base, (uint32_t)16);
        pr_info("%*s[PCIe] Memory Limit: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->memory_limit);
        pr_info("%*s[PCIe] Prefetchable Memory Base: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->prefetchable_memory_base);
        pr_info("%*s[PCIe] Prefetchable Memory Limit: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->prefetchable_memory_limit);
        
        pr_info("%*s[PCIe] Interrupt Line: %u\n", (int)(depth * 4), "", (uint32_t)header->interrupt_line);
        pr_info("%*s[PCIe] Interrupt Pin: %u\n", (int)(depth * 4), "", (uint32_t)header->interrupt_pin);
        pr_info("%*s[PCIe] Bridge Control: 0x%x\n", (int)(depth * 4), "", (uint32_t)header->bridge_control);
        
    } else {
        pr_info("%*s[PCIe] Unknown Header Type: 0x%x\n", (int)(depth * 4), "", (uint32_t)type);
    }
}

void pcie_text_praser(ecam_node_t*node)
{
    if(node==nullptr)return;
    if(node->bus_count==0)return;
    if(node->start_bus_num!=0)return;
    //默认从0开始扫描
    pcie_bus_scan(node, 0, 0);
    
}
void pcie_bus_scan(ecam_node_t* node, uint8_t bus_num, uint32_t depth)
{
    if(node == nullptr) return;
    if(bus_num < node->start_bus_num || bus_num >= node->start_bus_num + node->bus_count) return;
    
    vaddr_t vbase = node->vminterval.vbase() + ((bus_num - node->start_bus_num) * (ECAM_size << (func_bit_width + device_bit_num)));
    
    for(uint8_t device = 0; device < 32; device++) {
        for(uint8_t func = 0; func < 8; func++) {
            vaddr_t header = vbase + (device * (ECAM_size << func_bit_width)) + (func * ECAM_size);
            
            // 检查设备是否存在
            if(*(uint16_t*)header == 0xFFFF) {
                if(func == 0) break;  // function 0 不存在，跳出设备循环
                continue;              // function 0 存在但其他 func 不存在
            }
            
            // 打印BDF信息(带缩进)
            pr_info("%*s[PCIe] BUS: %u DEVICE: %u FUNC: %u\n",
                    (int)(depth * 4), "", (uint32_t)bus_num, (uint32_t)device, (uint32_t)func);
            pcie_an_ecam_print(header, depth + 1);

            // 检测 NVMe 设备 (Mass Storage: 01h, NVM Subsystem: 08h)
            uint8_t base_cls = *(volatile uint8_t*)(header + 0x0B);
            uint8_t sub_cls  = *(volatile uint8_t*)(header + 0x0A);
            if (base_cls == 0x01 && sub_cls == 0x08) {
                pcie_nvme_on_device(0, bus_num, device, func, header);
            }
            
            // 读取 Header Type
            uint8_t header_type = *(uint8_t*)(header + 0x0e);
            bool is_multi_function = (header_type & 0x80) != 0;  // bit7 表示多功能设备
            
            // 检查是否是 PCI-to-PCI 桥 (Header Type 0x01)
            if((header_type & 0x7f) == 0x01) {  // 去掉多功能标志位后比较
                pci_header_pci_bridge_t* bridge_header = reinterpret_cast<pci_header_pci_bridge_t*>(header);
                uint8_t start_bus = bridge_header->secondary_bus;
                uint8_t end_bus = bridge_header->subordinate_bus;
                
                // 安全检查
                if(start_bus == 0 || end_bus == 0) {
                    pr_warn("%*s[WARN] Invalid bus range: start=%u end=%u\n",
                            (int)((depth + 1) * 4), "", (uint32_t)start_bus, (uint32_t)end_bus);
                    continue;
                }
                
                if(start_bus > end_bus) {
                    pr_warn("%*s[WARN] start_bus > end_bus: %u > %u\n",
                            (int)((depth + 1) * 4), "", (uint32_t)start_bus, (uint32_t)end_bus);
                    continue;
                }
                
                // 防止无限递归：检查是否超出 node 范围
                if(start_bus < node->start_bus_num || end_bus >= node->start_bus_num + node->bus_count) {
                    pr_warn("%*s[WARN] Bus range out of ECAM range\n", (int)((depth + 1) * 4), "");
                    continue;
                }
                
                // 防止重复扫描：可以添加一个已扫描总线号的集合
                // 这里简单检查如果 start_bus == bus_num 则跳过
                if(start_bus <= bus_num && end_bus >= bus_num) {
                    pr_warn("%*s[WARN] Bridge loops back to current bus: %u\n",
                            (int)((depth + 1) * 4), "", (uint32_t)bus_num);
                    continue;
                }
                
                pr_info("%*s[PCIe] Bridge found, scanning buses %u -> %u\n",
                        (int)((depth + 1) * 4), "", (uint32_t)start_bus, (uint32_t)end_bus);
                
                for(uint8_t bus = start_bus; bus <= end_bus; bus++) {
                    pcie_bus_scan(node, bus, depth + 1);
                }
            }
            
            // 如果不是多功能设备且 func == 0，跳出 func 循环
            if(!is_multi_function && func == 0) {
                break;  // 单功能设备，只扫描 function 0
            }
        }
    }
}
void pcie_text_praser()
{
    if(global_container == nullptr) {
        pr_err("[PCIe] global_container is null\n");
        return;
    }
    
    pr_info("[PCIe] Starting PCIe enumeration...\n");
    
    // 遍历所有ECAM节点
    for(auto it = global_container->begin(); it != global_container->end(); ++it) {
        ecam_node_t& node = *it;
        
        pr_info("[PCIe] Processing ECAM segment group: %u, Bus range: %u - %u\n",
                (uint32_t)node.seg_group_number,
                (uint32_t)node.start_bus_num,
                (uint32_t)(node.start_bus_num + node.bus_count - 1));
        
        // 调用有参版本的pcie_text_praser处理每个节点
        pcie_text_praser(&node);
    }
    
    pr_info("[PCIe] PCIe enumeration completed\n");
    
    // 通知 NVMe 模块扫描完成，可以分配 node_array
    extern void pcie_nvme_scan_complete();
    pcie_nvme_scan_complete();
}
ecams_container_t::ecams_container_t(MCFG_Table* mcfg){
    if (mcfg == nullptr) return;
    if (mcfg->Header.Length < sizeof(MCFG_Table)) return;

    const uint64_t payload_bytes = static_cast<uint64_t>(mcfg->Header.Length) - sizeof(MCFG_Table);
    const uint64_t entry_count = payload_bytes / sizeof(ACPI_MCFG::MCFG_Table_Entry);
    auto* entries = reinterpret_cast<ACPI_MCFG::MCFG_Table_Entry*>(
        reinterpret_cast<uint8_t*>(mcfg) + sizeof(MCFG_Table)
    );

    for (uint64_t i = 0; i < entry_count; ++i) {
        const ACPI_MCFG::MCFG_Table_Entry& e = entries[i];
        if (e.EndBusNumber < e.StartBusNumber) continue;

        ecam_node_t node = {};
        node.seg_group_number = e.PciSegmentGroupNumber;
        node.start_bus_num = e.StartBusNumber;
        node.bus_count = e.EndBusNumber - e.StartBusNumber + 1;

        node.vminterval.ppn = e.BaseAddress >> 12;
        node.vminterval.npages = (static_cast<uint64_t>(node.bus_count) * 0x100000ULL) >> 12;
        node.vminterval.access = ecam_mem_access;
        node.vminterval.vpn = 0;

        KURD_t kurd = KURD_t();
        char ecam_name[64];
        klog::format_to(ecam_name, sizeof(ecam_name), "pcie%x_ecam",
                        (unsigned)e.PciSegmentGroupNumber);
        vaddr_t vbase = Kspace_pinterval_alloc_and_map(node.vminterval, &kurd, ecam_name);
        if (vbase == 0 || error_kurd(kurd)) {
            continue;
        }
        node.vminterval.vpn = vbase >> 12;
        (void)this->push_back(node);
    }
}
