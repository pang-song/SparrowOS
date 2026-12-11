#pragma once
#include <stdint.h>

#include "boot_blob_praser.hpp"

// ════════════════════════════════════════════════════════════════
// boot_cfg_view — 去中心化旋钮访问的共享助手（boot_cfg_blob v1）
//
// 设计意图（Docs/boot_cfg_decentralize_draft.md §4.3）：
//   · 每个世界在**单线程 boot 点**构造一份已校验的 blob_praser，
//     之后多核共享只读（构造时机 / 发布纪律见 boot_blob_praser.hpp 并发契约）；
//   · 消费方要查旋钮时，现场拿字符串 key 查，默认值就地写在自己的读取处；
//   · 本头只提供「value 切片 → 类型化值」的三个薄助手，避免每个消费点
//     手写有界比较 / 越界判断。默认值不在这里——它属于消费点。
//
// 语义统一：key 缺失 / blob 未就绪（cfg == nullptr）/ 值语法非法 /
// 越界 → 返回 false，*out 不动（调用方保留自己的编译期默认）。
//
// 只读：全部吃 const blob_praser*，不写 blob、不持有可变状态、无锁。
// ════════════════════════════════════════════════════════════════

/// bool：只认 "0" / "1"（与旧 BOOT_CFG_VAL_BOOL / text_cfg_bool01 同口径）。
bool knob_bool(const blob_praser* cfg, const char* key, bool* out);

/// int：十进制有符号整数，收窄到 [lo, hi] 之外视为非法。
/// 覆盖旧 schema 的 U64 键（ymir.mode / kshell.frontend / panic.dump 等），
/// 由调用方按自己的语义给出 lo/hi。
bool knob_int(const blob_praser* cfg, const char* key, int lo, int hi, int* out);

/// token：在 allowed[]（大写字面量，共 n 个）里做 ASCII 大小写不敏感匹配。
/// 命中写 *out = 下标；未命中 / 值非 token 返回 false。
/// 用于旧的 TEXT 枚举键（SCREEN / UART / DBGCON / RESET / NONE）。
bool knob_token(const blob_praser* cfg, const char* key,
                const char* const* allowed, uint32_t n, uint32_t* out);

/// text：有界拷贝到 dst（NUL 结尾）。cap 是 dst 的字节数（含结尾 NUL）。
/// 值长度 >= cap（放不下）视为非法，返回 false 且 dst 不动——**不截断**，
/// 避免半截路径 / UUID 被当成合法值。空值（长度 0）= 成功写 dst[0]='\0'。
bool knob_text(const blob_praser* cfg, const char* key, char* dst, uint32_t cap);
