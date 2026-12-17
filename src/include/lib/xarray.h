#pragma once

/* ────────────────────────────────────────────────────────────────────────
 * lib/xarray.h — Ktemplats::XArray，64 叉基数树（Linux XArray 剪枝版）
 *
 * 定位：
 *   · 键 = uint64_t 索引，取值 [0, 2^64)
 *   · 64 槽/节点，节点 shift 以 6 位递减；叶子 shift = 0
 *   · 支持多 index entry：entry 覆盖 [key, key + 2^order)，按 Linux 的
 *     「order 对齐层多槽 + sibling」表示；首槽真指针，后续槽 sibling 编码
 *   · 空节点剪枝 + 根收缩；不做 Patricia 前缀压缩
 *
 * 并发：
 *   · 本容器**不自带锁**；调用方负责所有读写互斥
 *   · 节点 shift 发布后不可变；结构变化只通过父槽单指针发布
 *   · 无 RCU；节点即时 new/delete，释放统一走 retire_node()（H1.5-d 单入口）
 *
 * 遍历：
 *   · for_each / for_each_range 的回调签名 fn(uint64_t entry_start_key, T&)，
 *     返回 bool：false = 提前停止；key 为 entry 起始索引（多 order 为起点）
 *   · 回调内可 delete entry（容器不拥有）；返回后 walk 不再解引用该 entry
 *
 * 所有权：
 *   · 槽位存 T*，容器**不拥有** entry；erase/clear 只摘链，不 delete T
 *
 * 显式 key 约定：
 *   · insert(entry, key, order) 由调用方显式给出 key（键单位为树索引）
 *   · entry 进树后其 key 不可变（要改 order/key 必须先 erase 再 insert）
 * ──────────────────────────────────────────────────────────────────────── */

#include <stdint.h>
#include <stddef.h>

namespace Ktemplats {

template <typename T>
class XArray {
public:
    static constexpr unsigned kChunkShift = 6;
    static constexpr uint64_t kChunkSize = 1ull << kChunkShift;
    static constexpr uint64_t kChunkMask = kChunkSize - 1;

    XArray() = default;
    ~XArray() { clear(); }

    XArray(const XArray&) = delete;
    XArray& operator=(const XArray&) = delete;

    /* 返回覆盖 index 的 entry；没有返回 nullptr。 */
    T* find(uint64_t index) const
    {
        return find_with_key(index, nullptr);
    }

    /* 查找覆盖 index 的 entry；out_key 返回该 entry 的起始 key（多 order
     * 为起点）。找不到返回 nullptr 且不修改 *out_key；调用方不得依赖 miss
     * 时的值。 */
    T* find_with_key(uint64_t index, uint64_t* out_key) const
    {
        Node* n = root_;
        if (n == nullptr) return nullptr;
        if ((index >> n->shift) > kChunkMask) return nullptr;

        uint64_t base = 0;
        for (;;) {
            const unsigned off = slot_index(index, n);
            void* e = n->slots[off];
            if (e == nullptr) return nullptr;
            if (is_node(e)) {
                base += static_cast<uint64_t>(off) << n->shift;
                n = to_node(e);
                continue;
            }
            unsigned head = off;
            if (is_sibling(e)) {
                head = to_sibling(e);
                e = n->slots[head];
                /* 合法树里 sibling 只指向真 entry；防御性检查。 */
                if (e == nullptr || is_node(e) || is_sibling(e)) return nullptr;
            }
            if (out_key != nullptr) {
                *out_key = base + (static_cast<uint64_t>(head) << n->shift);
            }
            return static_cast<T*>(e);
        }
    }

    /* [key, key + 2^order) 内是否已有 entry。 */
    bool find_conflict(uint64_t key, unsigned order) const
    {
        if (!valid_order(key, order)) return true;
        Node* n = root_;
        if (n == nullptr) return false;
        if ((key >> n->shift) > kChunkMask) return false;

        const unsigned target_shift = order - (order % kChunkShift);
        const unsigned sibs = (1u << (order % kChunkShift)) - 1;

        while (n != nullptr) {
            if (n->shift > target_shift) {
                void* e = n->slots[slot_index(key, n)];
                if (e == nullptr) return false;
                if (!is_node(e)) return true;
                n = to_node(e);
                continue;
            }

            if (n->shift == target_shift) {
                const unsigned head = slot_index(key, n);
                for (unsigned i = head; i <= head + sibs; ++i) {
                    if (n->slots[i] != nullptr) return true;
                }
                return false;
            }

            /* n->shift < target_shift：本范围至少覆盖该节点的整个尾段；
             * 任一非空 slot 都意味着范围内已有 entry（node 非空即 count>0）。 */
            const unsigned head = slot_index(key, n);
            for (unsigned i = head; i < kChunkSize; ++i) {
                if (n->slots[i] != nullptr) return true;
            }
            return false;
        }
        return false;
    }

    /* 插入 entry，覆盖 [key, key + 2^order)。key 必须 order 对齐。
     * 冲突返回 false，树不变。 */
    bool insert(T* entry, uint64_t key, unsigned order)
    {
        if (entry == nullptr) return false;
        if (!valid_order(key, order)) return false;

        const uint64_t size = 1ull << order;
        const uint64_t end = (size - 1 > UINT64_MAX - key)
                               ? UINT64_MAX : key + size - 1;

        if (find_conflict(key, order)) return false;

        const unsigned target_shift = order - (order % kChunkShift);
        const unsigned sibs = (1u << (order % kChunkShift)) - 1;

        if (!ensure_root_for(end, target_shift)) return false;

        Node* n = root_;
        while (n->shift > target_shift) {
            const unsigned off = slot_index(key, n);
            void* e = n->slots[off];
            if (e == nullptr) {
                Node* child = alloc_node(n->shift - kChunkShift, n, off);
                if (child == nullptr) return false;
                n->slots[off] = mk_node(child);
                ++n->count;
                n = child;
            } else if (is_node(e)) {
                n = to_node(e);
            } else {
                /* 与 find_conflict 的结论矛盾，说明树被并发破坏。 */
                return false;
            }
        }

        const unsigned head = slot_index(key, n);
        if (head + sibs >= kChunkSize) return false;
        for (unsigned i = head; i <= head + sibs; ++i) {
            if (n->slots[i] != nullptr) return false;
        }

        n->slots[head] = entry;
        for (unsigned i = head + 1; i <= head + sibs; ++i) {
            n->slots[i] = mk_sibling(head);
        }
        n->count = static_cast<uint16_t>(n->count + sibs + 1);
        ++nr_entries_;
        return true;
    }

    /* 删除覆盖 index 的整块 entry；返回被删 entry。 */
    T* erase(uint64_t index)
    {
        Node* n = root_;
        if (n == nullptr) return nullptr;
        if ((index >> n->shift) > kChunkMask) return nullptr;

        for (;;) {
            const unsigned off = slot_index(index, n);
            void* e = n->slots[off];
            if (e == nullptr) return nullptr;
            if (is_node(e)) {
                n = to_node(e);
                continue;
            }

            unsigned head = off;
            if (is_sibling(e)) {
                head = to_sibling(e);
                e = n->slots[head];
                if (e == nullptr || is_node(e) || is_sibling(e)) return nullptr;
            }

            /* 从首槽向后清到 sibling 链结束。 */
            unsigned last = head;
            while (last + 1 < kChunkSize) {
                void* next = n->slots[last + 1];
                if (!is_sibling(next) || to_sibling(next) != head) break;
                ++last;
            }
            for (unsigned i = head; i <= last; ++i) n->slots[i] = nullptr;
            const unsigned cleared = last - head + 1;
            n->count = static_cast<uint16_t>(n->count - cleared);
            --nr_entries_;

            prune_from(n);
            shrink_root();
            return static_cast<T*>(e);
        }
    }

    /* 摘链并释放全部节点；不 delete entry。 */
    void clear()
    {
        free_subtree(root_);
        root_ = nullptr;
        nr_entries_ = 0;
    }

    uint64_t nr_entries() const { return nr_entries_; }
    bool empty() const { return nr_entries_ == 0; }

    /* 空树 0；否则根 shift / 6 + 1（诊断/测试用）。 */
    unsigned height() const
    {
        if (root_ == nullptr) return 0;
        return static_cast<unsigned>(root_->shift / kChunkShift) + 1;
    }

    /* 按索引升序访问每条 entry（多 index entry 只访问一次）。
     * 回调返回 bool：false = 提前停止，true = 继续。 */
    template <typename Fn>
    void for_each(Fn fn) const
    {
        walk(root_, 0, 0, UINT64_MAX, fn);
    }

    /* 访问与 [start, start+len) 相交的 entry；len==0 不访问。
     * 回调返回 bool：false = 提前停止，true = 继续。 */
    template <typename Fn>
    void for_each_range(uint64_t start, uint64_t len, Fn fn) const
    {
        if (len == 0) return;
        const uint64_t end = (len - 1 > UINT64_MAX - start)
                               ? UINT64_MAX : start + len - 1;
        walk(root_, 0, start, end, fn);
    }

private:
    struct Node {
        Node* parent;
        uint8_t shift;
        uint8_t offset;
        uint16_t count;
        uint32_t _pad;
        void* slots[kChunkSize];
    };

    /* 入口编码（沿用 Linux XArray）：
     *   普通 entry : T*，低 2 位 00
     *   node       : (uintptr_t)node | 2，值 > 4096
     *   sibling    : (offset << 2) | 2，offset 0..63，值 <= 254
     */
    static constexpr uintptr_t kMaxSibling =
        (static_cast<uintptr_t>(kChunkSize - 1) << 2) | 2u;

    static bool is_internal(const void* e)
    {
        return (reinterpret_cast<uintptr_t>(e) & 3u) == 2u;
    }
    static bool is_node(const void* e)
    {
        return is_internal(e) &&
               reinterpret_cast<uintptr_t>(e) > 4096u;
    }
    static bool is_sibling(const void* e)
    {
        return is_internal(e) &&
               reinterpret_cast<uintptr_t>(e) <= kMaxSibling;
    }
    static Node* to_node(const void* e)
    {
        return reinterpret_cast<Node*>(
            reinterpret_cast<uintptr_t>(e) & ~static_cast<uintptr_t>(3u));
    }
    static unsigned to_sibling(const void* e)
    {
        return static_cast<unsigned>(reinterpret_cast<uintptr_t>(e) >> 2);
    }
    static void* mk_node(Node* n)
    {
        return reinterpret_cast<void*>(
            reinterpret_cast<uintptr_t>(n) | static_cast<uintptr_t>(2u));
    }
    static void* mk_sibling(unsigned offset)
    {
        return reinterpret_cast<void*>(
            (static_cast<uintptr_t>(offset) << 2) | static_cast<uintptr_t>(2u));
    }

    static unsigned slot_index(uint64_t index, const Node* n)
    {
        return static_cast<unsigned>((index >> n->shift) & kChunkMask);
    }

    static uint64_t max_index_shift(unsigned shift)
    {
        if (shift >= 58) return UINT64_MAX;      /* 64 << 58 == 2^64 */
        return (kChunkSize << shift) - 1;
    }

    static uint64_t max_index(const Node* n)
    {
        return max_index_shift(n->shift);
    }

    static bool valid_order(uint64_t key, unsigned order)
    {
        if (order >= 64) return false;
        const uint64_t mask = (1ull << order) - 1;
        return (key & mask) == 0 && key <= UINT64_MAX - mask;
    }

    static Node* alloc_node(uint8_t shift, Node* parent, uint8_t offset)
    {
        Node* n = new Node{};
        if (n == nullptr) return nullptr;
        n->shift = shift;
        n->parent = parent;
        n->offset = offset;
        n->count = 0;
        return n;
    }

    /* 根不存在时建 target_shift 根；否则扩到 target_shift 且覆盖 end。 */
    bool ensure_root_for(uint64_t end, unsigned target_shift)
    {
        if (root_ == nullptr) {
            /* 空树：直接建足够高的根，避免先建 target_shift 再围绕空链扩展，
             * 那会在 slot 0 留下永远为空的幽灵链。 */
            unsigned shift = target_shift;
            while (end > max_index_shift(shift)) shift += kChunkShift;
            root_ = alloc_node(static_cast<uint8_t>(shift), nullptr, 0);
            return root_ != nullptr;
        }

        while (root_->shift < target_shift || end > max_index(root_)) {
            if (root_->shift >= 60) return false;
            const uint8_t new_shift =
                static_cast<uint8_t>(root_->shift + kChunkShift);
            Node* n = alloc_node(new_shift, nullptr, 0);
            if (n == nullptr) return false;

            n->slots[0] = mk_node(root_);
            n->count = 1;
            root_->parent = n;
            root_->offset = 0;
            root_ = n;
        }
        return true;
    }

    /* H1.5-d 起节点释放的唯一入口：未来 RCU 化只改这里
     * （加 rcu_head / retired 链接），不引入任何 RCU 字段；
     * H1.5 内部仍是即时 delete。 */
    void retire_node(Node* n) { delete n; }

    /* count == 0 的节点摘除并上溯；调用方保证 node 已从 entry 清空。 */
    void prune_from(Node* n)
    {
        while (n != nullptr && n->count == 0) {
            Node* parent = n->parent;
            if (parent == nullptr) {
                root_ = nullptr;
                retire_node(n);
                return;
            }
            const uint8_t off = n->offset;
            parent->slots[off] = nullptr;
            if (parent->count > 0) --parent->count;
            retire_node(n);
            n = parent;
        }
    }

    /* 根只剩 slot 0 一个子节点时根下沉一层；不改任何已发布子树内部。 */
    void shrink_root()
    {
        while (root_ != nullptr && root_->shift > 0 &&
               root_->count == 1 && is_node(root_->slots[0])) {
            Node* child = to_node(root_->slots[0]);
            child->parent = nullptr;
            child->offset = 0;
            retire_node(root_);
            root_ = child;
        }
    }

    void free_subtree(Node* n)
    {
        if (n == nullptr) return;
        for (unsigned i = 0; i < kChunkSize; ++i) {
            void* e = n->slots[i];
            if (is_node(e)) free_subtree(to_node(e));
        }
        retire_node(n);
    }

    /* base = 本节点 slot 0 覆盖的起始索引。
     * 返回 false = 回调要求提前停止；空子树视为继续。 */
    template <typename Fn>
    bool walk(const Node* n, uint64_t base, uint64_t range_start,
              uint64_t range_end, Fn& fn) const
    {
        if (n == nullptr) return true;

        for (unsigned i = 0; i < kChunkSize; ++i) {
            void* e = n->slots[i];
            if (e == nullptr) continue;

            if (is_node(e)) {
                const uint64_t child_base =
                    base + (static_cast<uint64_t>(i) << n->shift);
                if (!walk(to_node(e), child_base, range_start, range_end, fn)) {
                    return false;
                }
                continue;
            }
            if (is_sibling(e)) continue;   /* 首槽已经访问过 */

            const uint64_t entry_start =
                base + (static_cast<uint64_t>(i) << n->shift);
            unsigned last = i;
            while (last + 1 < kChunkSize) {
                void* next = n->slots[last + 1];
                if (!is_sibling(next) || to_sibling(next) != i) break;
                ++last;
            }
            const uint64_t slots = static_cast<uint64_t>(last + 1 - i);
            const uint64_t entry_end =
                add_sat(entry_start, (slots << n->shift) - 1);

            if (entry_end >= range_start && entry_start <= range_end) {
                /* 回调可能在内部 delete entry（release 路径调用 retire_chunk）；
                 * 返回后只推进 slot 下标，不再解引用 entry。key 按值传递，
                 * 删除 entry 不影响 key。 */
                if (!fn(entry_start, *static_cast<T*>(e))) return false;
            }
        }
        return true;
    }

    static uint64_t add_sat(uint64_t a, uint64_t b)
    {
        return (b > UINT64_MAX - a) ? UINT64_MAX : a + b;
    }

    Node* root_ = nullptr;
    uint64_t nr_entries_ = 0;

    static_assert(alignof(T) >= 4, "XArray entry pointer must be 4-byte aligned");
    static_assert(sizeof(void*) == 8, "XArray assumes 64-bit pointers");
};

}  // namespace Ktemplats
