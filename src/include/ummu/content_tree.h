#pragma once
// content_tree —— 页元数据容器（H1-a：先从 proxy 抽出 pages；host/class 为后续占位）
#include <stdint.h>
#include "ummu/page_index.h"

struct content_host_t;   // 前向声明，H1-b 才定义

struct content_tree {
    uint64_t nr_chunks = 0;          // H1-a 暂不维护（保留字段）
    uint8_t  klass     = 0;          // 占位；H1-b 起用
    uint8_t  _pad[7]   = {};
    content_host_t* host = nullptr;  // 非拥有反指；H1-b 起用
    content_tree* reg_next = nullptr;  // 全局存活链注册表侵入指针（H1-b）
    page_index_t pages;   // H1.5-c1：接口固定，后端 RBTree 存 chunk*（entry 独立分配）
    content_tree() = default;
    content_tree(const content_tree&) = delete;
    content_tree& operator=(const content_tree&) = delete;
};
