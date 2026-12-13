#pragma once
// content_tree —— 页元数据容器（H1-a：先从 proxy 抽出 pages；host/class 为后续占位）
//
// 所有权（2026-12-13 设计方拍板）：content_tree 由具体宿主**内联**（v0:
// pure_mem_t::tree），base content_host_t 不再存 tree 指针。它随宿主的构造/
// 析构存在；挂入全局分桶存活链的时序由宿主创建路径显式决定（host_publish），
// 不在分配瞬间就对外可见。
#include <stdint.h>
#include "ummu/page_index.h"

struct content_host_t;   // 前向声明，H1-b 才定义

struct content_tree {
    uint64_t nr_chunks = 0;          // H1-a 暂不维护（保留字段）
    uint8_t  klass     = 0;          // 占位；H1-b 起用
    uint8_t  _pad[7]   = {};
    content_host_t* host = nullptr;  // 非拥有反指；H1-b 起用
    content_tree* reg_next = nullptr;  // 存活链分桶注册表侵入指针（H1-b / 分桶 2026-12-13）
    uint32_t reg_bucket = 0;           // 所属分桶下标（删除时定位；插入后不可变）
    uint32_t _reg_pad   = 0;
    page_index_t pages;   // H1.5-d：接口固定，后端 XArray 存 chunk*（entry 独立分配）
    content_tree() = default;
    content_tree(const content_tree&) = delete;
    content_tree& operator=(const content_tree&) = delete;
};
