// Ktemplats.h — 内核无 STL 通用容器（位图/双链表/红黑树/rb_map）
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "bitmap.h"
#include "util/OS_utils.h"
#ifdef KERNEL_MODE
#include "memory/kpoolmemmgr.h"
#endif
#ifdef USER_MODE
#include <new>
#endif

namespace Ktemplats {


/*
 * Kernel-owned bitmap wrapper
 * ---------------------------
 *  - RAII construction / destruction
 *  - Uses default_kernel_allocator
 *  - No std dependency
 *  - Intended for embedding in kernel structures
 */
class kernel_bitmap : public bitmap_t
{
public:
    kernel_bitmap(uint64_t bit_count);
    ~kernel_bitmap();
    kernel_bitmap(const kernel_bitmap&) = delete;
    kernel_bitmap& operator=(const kernel_bitmap&) = delete;
};

/*
 * Kernel generic doubly-linked list
 * --------------------------------
 * Design goals:
 *  - No dependency on std / STL
 *  - Intrusive-free (node owned by list)
 *  - Uses allocator from Ktemplats
 *  - Suitable for kernel object lists (VM_DESC, tasks, devices, etc.)
 *
 * ⚠️ 构造纪律（f3885a9 起，2026-11-18）：本类是**多态类型**（节点分配是
 *    虚钩子），实例 **必须真的被构造**（普通定义 / placement new）。
 *    「原始内存 + 清零」不再等价于构造：
 *      · FPA 页 + ksetmem / kalloc + memset 得到的 struct，内嵌本类成员时
 *        vptr 是 0，第一次 push_back/pop 就 #PF（cr2=0）；
 *      · BSS 全局对象同理——全局 C++ 构造函数在本项目不执行，需要在 bring-up
 *        时显式 `new (&g) T();`；
 *      · 值初始化临时量（`T{}` 后赋值）**不会**把 vptr 拷过去（隐式拷贝赋值
 *        不复制 vptr），只能用于已构造实例的数值复位。
 *    已知的 BSS / 原始内存站点（NVMe `sqs[]`、r8169 `g_tx` / `g_rx_door` 等）
 *    一律在 bring-up 时显式构造；新增站点照此办理。
 */
template<typename T>
class list_doubly
{
protected:
    struct node {
        node* prev;
        node* next;
        T     value;
    };

    node* m_head = nullptr;
    node* m_tail = nullptr;
    size_t m_size = 0;

    /* 节点分配钩子：与 RBTree::allocate_node / deallocate_node 同形。
     * 默认走全局 new/delete（宿主与既有内核用户不变）；需要环境注入的子类
     * 继承后覆写这两个虚函数，用自己持有的 heap 分配节点。
     *
     * 纪律：派生类若把节点内存换成 env heap，**必须在自己的析构函数里先
     * clear()**。因为基类析构期动态类型已回退，free_node 会解析到基类的 deallocate_node
     * delete，用它去释放 env heap 的指针是错的。 */
    virtual node* allocate_node(const T& val) {
        void* mem = new node();
        if (!mem) return nullptr;
        node* n = reinterpret_cast<node*>(mem);
        n->prev = nullptr;
        n->next = nullptr;
        new (&n->value) T(val);
        return n;
    }

    virtual void deallocate_node(node* n) {
        if (!n) return;
        n->value.~T();
        delete n;
    }

public:
    list_doubly() = default;

    virtual ~list_doubly() {
        clear();
    }

    /* ── 预分配节点（[FIX-H1 / 方案 C]）────────────────────────────────────
     * 把「分配节点」与「链接节点」拆成两步，供必须把分配挪出受限上下文
     * （例：调度交接的静态提交栈，只有 2 KB，栈上跑分配器会踩穿 iret 帧）
     * 的调用点使用：
     *     n = prepare_node(val);          // 分配并构造 value（走 allocate_node 钩子）
     *     prepared_set_value(n, …);       // 需要时重设待链接值（不入队）
     *     link_prepared_back(n);          // 只做尾部链接 + ++m_size，零分配
     *     discard_prepared(n);            // 释放「未链接」节点（调用点必须已回到
     *                                     // 可以正常分配的上下文）
     * 不变量：node_handle 同一时刻只属于「未链接」或「已链接」之一；
     *         link 成功后句柄归链表所有，调用方不得再持有/重复 link。
     * 既有 push / pop 系列语义不变（仍各自完成分配/释放）。 */
    using node_handle = node;

    node_handle* prepare_node(const T& val) {
        return allocate_node(val);
    }

    /* 仅覆盖 value；T 需可拷贝赋值（本项目实际用途为 task* 等指针）。 */
    void prepared_set_value(node_handle* n, const T& val) {
        if (n) n->value = val;
    }

    bool link_prepared_back(node_handle* n) {
        if (!n) return false;
        n->prev = m_tail;
        n->next = nullptr;
        if (m_tail)
            m_tail->next = n;
        else
            m_head = n;
        m_tail = n;
        ++m_size;
        return true;
    }

    void discard_prepared(node_handle* n) {
        if (n) deallocate_node(n);
    }

    size_t size() const {
        return m_size;
    }

    bool empty() const {
        return m_size == 0;
    }

    T* front() {
        return m_head ? &m_head->value : nullptr;
    }

    T* back() {
        return m_tail ? &m_tail->value : nullptr;
    }

    const T* front() const {
        return m_head ? &m_head->value : nullptr;
    }

    const T* back() const {
        return m_tail ? &m_tail->value : nullptr;
    }

    bool push_front(const T& val) {
        node* n = allocate_node(val);
        if (!n) return false;

        n->next = m_head;
        if (m_head)
            m_head->prev = n;
        else
            m_tail = n;

        m_head = n;
        ++m_size;
        return true;
    }

    bool push_back(const T& val) {
        node* n = allocate_node(val);
        if (!n) return false;

        n->prev = m_tail;
        if (m_tail)
            m_tail->next = n;
        else
            m_head = n;

        m_tail = n;
        ++m_size;
        return true;
    }

    void pop_front() {
        if (!m_head) return;
        node* n = m_head;
        m_head = n->next;
        if (m_head)
            m_head->prev = nullptr;
        else
            m_tail = nullptr;
        deallocate_node(n);
        --m_size;
    }
    T pop_front_value()
    {
        if (!m_head) return T{};
        node* n = m_head;
        m_head = n->next;
        if (m_head)
            m_head->prev = nullptr;
        else
            m_tail = nullptr;
        T val = n->value;
        deallocate_node(n);
        --m_size;
        return val;
    }
    void pop_back() {
        if (!m_tail) return;
        node* n = m_tail;
        m_tail = n->prev;
        if (m_tail)
            m_tail->next = nullptr;
        else
            m_head = nullptr;
        deallocate_node(n);
        --m_size;
    }
    T pop_back_value()
    {
        if (!m_tail) return;
        node* n = m_tail;
        m_tail = n->prev;
        if (m_tail)
            m_tail->next = nullptr;
        else
            m_head = nullptr;
        T val = n->value;
        deallocate_node(n);
        --m_size;
        return val;
    }
    void clear() {
        node* cur = m_head;
        while (cur) {
            node* next = cur->next;
            deallocate_node(cur);
            cur = next;
        }
        m_head = nullptr;
        m_tail = nullptr;
        m_size = 0;
    }

    class iterator {
        node* cur;
    public:
        explicit iterator(node* n) : cur(n) {}
        iterator& operator++() {
            if (cur) cur = cur->next;
            return *this;
        }
        bool operator!=(const iterator& other) const {
            return cur != other.cur;
        }
        T& operator*() {
            return cur->value;
        }
    };

    iterator begin() { return iterator(m_head); }
    iterator end()   { return iterator(nullptr); }
};

/* ════════════════════════════════════════════════════════════════════════
 * ListIntrusiveNode / ListIntrusive —— 侵入式双向链表（零分配）
 *
 * 与 list_doubly 的分工（两者互不影响，list_doubly 一行未改）：
 *   · list_doubly   —— 容器**拥有**节点：allocate_node/deallocate_node 可覆写
 *                      成池分配，push 自动建节点、clear 自动释放；
 *   · ListIntrusive —— 节点**嵌在调用方元素里**，轮子不分配、不释放、也没有任何
 *                      分配接口。同一元素可嵌多个 ListIntrusiveNode → 同时挂多
 *                      条链（UMMU 的 proxy_node_t 就同时挂「interval 有序链」和
 *                      「proxy 反查链」）。
 *
 * 成员判定：
 *   · 节点带 `linked` 哨兵位；memset 0 / 值初始化 `{}` 即「不在链中」，与
 *     RBIntrusiveNode::queued 同一口径。**不要**用 prev==nullptr 判成员——
 *     链表头元素的 prev 本来就是 nullptr，会和「未入链」撞车。
 *   · 元素被 memcpy 时 linked/prev/next 会跟着复制 ⇒ 拷贝后必须重新 link，
 *     或显式清 linked（link/insert 会拒已 linked 的节点，见返回值纪律）。
 *
 * 模板参数：
 *   T     —— 元素类型；
 *   Hooks —— 双向映射，两个 static 内联函数：
 *              static ListIntrusiveNode& node(T& v);
 *              static T& owner(ListIntrusiveNode& n);
 *            owner 一律写成
 *              `*reinterpret_cast<T*>((char*)&n - offsetof(T, hook))`（零成本）。
 *            为什么不做成员指针：成员指针→偏移只能取空指针成员地址（UB），
 *            offsetof(成员名) 才是这条链路上干净的口子（与 RBTreeIntrusive 一致）。
 *
 * 返回值纪律（与 RBTreeIntrusive 一致）：
 *   · link/push/insert/erase 一律 bool（true = 成功）；
 *   · push 一个已 linked 的元素 → false，链与元素都不改；
 *   · erase/erase_node 未命中或已摘 → false（幂等）；
 *   · pop_front/pop_back 返回被摘元素指针（nullptr = 空链），**内存不释放**。
 *
 * 纪律：
 *   · 元素存储与生命周期全归调用方；erase/pop 只摘链，不碰元素内存；
 *   · 单线程无锁；并发场景由调用方用 spinlock/spinrwlock 包住；
 *   · head_/tail_/count_ 显式维护（非环形哨兵）：O(1) size、空链 front()==nullptr
 *     直白；代价是每个 link/unlink 多一次边界判断（热路径可接受）。
 * ════════════════════════════════════════════════════════════════════════ */
struct ListIntrusiveNode {
    ListIntrusiveNode* prev;
    ListIntrusiveNode* next;
    bool               linked;   /* 在链中位；值初始化即 false */
};

template <typename T, typename Hooks>
class ListIntrusive {
public:
    using Node = ListIntrusiveNode;

    ListIntrusive() = default;
    ListIntrusive(const ListIntrusive&) = delete;
    ListIntrusive& operator=(const ListIntrusive&) = delete;

    /* ── 规模 ── */
    bool   empty() const { return head_ == nullptr; }
    size_t size()  const { return count_; }

    /* ── 首尾（空链 nullptr）── */
    T* front() { return head_ ? &Hooks::owner(*head_) : nullptr; }
    T* back()  { return tail_ ? &Hooks::owner(*tail_) : nullptr; }
    const T* front() const { return head_ ? &Hooks::owner(*head_) : nullptr; }
    const T* back()  const { return tail_ ? &Hooks::owner(*tail_) : nullptr; }

    bool is_linked(const T& v) const {
        return Hooks::node(const_cast<T&>(v)).linked;
    }

    /* ── 链接原语（全部 O(1)、不分配）──
     * 返回 false = 该元素已在某条链里（linked==true），链与元素都不改。 */
    bool push_front(T& v) { return link_before(head_, v); }
    bool push_back(T& v)  { return link_after(tail_, v); }

    bool insert_before(T& pos, T& v) {
        Node& p = Hooks::node(pos);
        if (!p.linked) return false;          /* pos 不在链里，链结构会坏 */
        return link_before(&p, v);
    }
    bool insert_after(T& pos, T& v) {
        Node& p = Hooks::node(pos);
        if (!p.linked) return false;
        return link_after(&p, v);
    }

    /* 按 Compare 升序插入（Compare(a,b)：a<b 返负，==0，a>b 返正）。
     * 等键返回 false（键唯一契约，链不动）。 */
    template <int (*Compare)(const T&, const T&)>
    bool insert_sorted(T& v) {
        Node& n = Hooks::node(v);
        if (n.linked) return false;
        Node* cur = head_;
        while (cur) {
            const int c = Compare(v, Hooks::owner(*cur));
            if (c < 0) break;
            if (c == 0) return false;         /* 等键：唯一 */
            cur = cur->next;
        }
        return link_before(cur, v);           /* cur==nullptr ⇒ 追加到尾部 */
    }

    /* ── 摘链（返回被摘元素，内存不释放）── */
    T* pop_front() {
        if (!head_) return nullptr;
        Node* n = head_;
        unlink_node(*n);
        return &Hooks::owner(*n);
    }
    T* pop_back() {
        if (!tail_) return nullptr;
        Node* n = tail_;
        unlink_node(*n);
        return &Hooks::owner(*n);
    }
    bool erase(T& v)         { return erase_node(Hooks::node(v)); }
    bool erase_node(Node& n) {
        if (!n.linked) return false;
        unlink_node(n);
        return true;
    }

    /* 摘掉全部：只清链接字段与计数，不释放、不回调。复用元素前需重新 link。 */
    void clear() {
        Node* cur = head_;
        while (cur) {
            Node* next = cur->next;
            cur->prev = nullptr;
            cur->next = nullptr;
            cur->linked = false;
            cur = next;
        }
        head_ = nullptr;
        tail_ = nullptr;
        count_ = 0;
    }

    /* ── 邻接查询（给「边遍历边摘」用；不改变链）── */
    T* next_of(T& v) { Node& n = Hooks::node(v); return n.next ? &Hooks::owner(*n.next) : nullptr; }
    T* prev_of(T& v) { Node& n = Hooks::node(v); return n.prev ? &Hooks::owner(*n.prev) : nullptr; }

    /* ── 前向迭代 ── */
    class iterator {
        Node* cur_;
    public:
        explicit iterator(Node* n) : cur_(n) {}
        T& operator*()  const { return Hooks::owner(*cur_); }
        T* operator->() const { return &Hooks::owner(*cur_); }
        iterator& operator++() { if (cur_) cur_ = cur_->next; return *this; }
        bool operator!=(const iterator& o) const { return cur_ != o.cur_; }
        bool operator==(const iterator& o) const { return cur_ == o.cur_; }
    };
    iterator begin() { return iterator(head_); }
    iterator end()   { return iterator(nullptr); }

private:
    Node*  head_  = nullptr;
    Node*  tail_  = nullptr;
    size_t count_ = 0;

    /* 把 v 链到 pos 之前（pos==nullptr ⇒ 追加到尾部）。 */
    bool link_before(Node* pos, T& v) {
        Node& n = Hooks::node(v);
        if (n.linked) return false;
        n.next = pos;
        n.prev = pos ? pos->prev : tail_;
        if (n.prev) n.prev->next = &n; else head_ = &n;
        if (pos)    pos->prev = &n;    else tail_ = &n;
        n.linked = true;
        ++count_;
        return true;
    }

    /* 把 v 链到 pos 之后（pos==nullptr ⇒ 插到头部）。 */
    bool link_after(Node* pos, T& v) {
        Node& n = Hooks::node(v);
        if (n.linked) return false;
        n.prev = pos;
        n.next = pos ? pos->next : head_;
        if (n.next) n.next->prev = &n; else tail_ = &n;
        if (pos)    pos->next = &n;    else head_ = &n;
        n.linked = true;
        ++count_;
        return true;
    }

    void unlink_node(Node& n) {
        if (n.prev) n.prev->next = n.next; else head_ = n.next;
        if (n.next) n.next->prev = n.prev; else tail_ = n.prev;
        n.prev = nullptr;
        n.next = nullptr;
        n.linked = false;
        --count_;
    }
};

template <typename T, int (*Compare)(const T&, const T&) = nullptr>
class RBTree {//int (*Compare)(const T& a, const T& b) a>b则大于0
    //a==b则等于0
    //a<b则小于0
public:
    struct Node {
        Node* parent;
        Node* left;
        Node* right;
        bool is_red;
        T data;  // 存储实际数据
        
        // 初始化顺序必须与声明顺序一致（parent/left/right/is_red/data）：
        // 否则 -Wreorder 会在内核构建里刷屏（rfs_alloc_core 实例化 RBTree 后
        // 首次进入 kernel.elf）。
        Node(const T& val) : parent(nullptr), left(nullptr), right(nullptr),
                              is_red(true), data(val) {}
    };
    
    
protected:
    Node* root;
    static Node* rotate_left(Node* old_root) { 
        Node*new_root=old_root->right;
        Node*old_rl=old_root->right->left;
        Node*old_root_parent=old_root->parent;
        new_root->left=old_root;
        old_root->right=old_rl;
        if(old_rl){
            old_rl->parent=old_root;
        }
        new_root->parent=old_root_parent;
        old_root->parent=new_root;
        return new_root;
    }
    static Node* rotate_right(Node* old_root) {
        Node*new_root=old_root->left;
        Node*old_lr=old_root->left->right;
        Node*old_root_parent=old_root->parent;
        new_root->right=old_root;
        old_root->parent=new_root;
        old_root->left=old_lr;
        if(old_lr){
            old_lr->parent=old_root;
        }
        new_root->parent=old_root_parent;
        
        return new_root;
    }
    virtual Node* allocate_node(const T& val)
    {
        return new Node(val);
    }
    virtual void deallocate_node(Node* node)
    {
        delete node;
    }
    Node* bst_insert(const T& val, Node*& subroot, Node* parent_node) {
        if (subroot == nullptr) {
            subroot = allocate_node(val);
            /* 池空/分配失败：整条 insert 返回 false，树一位不动（2026-11-15）。 */
            if (subroot == nullptr) return nullptr;
            subroot->parent = parent_node;  // 设置父节点指针
            return subroot;
        }
        
        int cmp = Compare(val, subroot->data);
        if (cmp == 0) return nullptr;  // 重复值
        else if (cmp < 0) {
            return bst_insert(val, subroot->left, subroot);
        }
        else {
            return bst_insert(val, subroot->right, subroot);
        }
    }
    void color_fix(Node* node) {
        if(node->is_red==false)return;
        if(node==root){node->is_red=false;return;}
        Node*parent=node->parent;
        if(parent==root){root->is_red=false;return;}
        if(parent->is_red==false)return;  
        Node*grandparent=parent->parent;
        Node*uncle=grandparent->left==parent?grandparent->right:grandparent->left;
        bool is_uncle_red=uncle?uncle->is_red:false;
        if(is_uncle_red){
            parent->is_red=false;
            uncle->is_red=false;
            grandparent->is_red=true;
            color_fix(grandparent);
        }else{
            enum four_case{
                LEFT_LEFT,
                LEFT_RIGHT,
                RIGHT_RIGHT,
                RIGHT_LEFT
            };
            Node*&new_root_ref=[&]()->Node*&{
                    if(grandparent==root)return root;
                    else{
                        if(grandparent==grandparent->parent->left)return grandparent->parent->left;
                        else return grandparent->parent->right;
                    }
                }();
            four_case case_=grandparent->left==parent?
                (parent->left==node?LEFT_LEFT:LEFT_RIGHT):
                (parent->right==node?RIGHT_RIGHT:RIGHT_LEFT);
            switch (case_)
            {
            case LEFT_LEFT:
                new_root_ref=rotate_right(grandparent);
                parent->is_red=false;
                break;
            case RIGHT_RIGHT:
                new_root_ref=rotate_left(grandparent);
                parent->is_red=false;
                break;
            case LEFT_RIGHT:
                grandparent->left=rotate_left(parent);
                new_root_ref=rotate_right(grandparent);
                node->is_red=false;
                break;
            case RIGHT_LEFT:
                grandparent->right=rotate_right(parent);
                new_root_ref=rotate_left(grandparent);
                node->is_red=false;
                break;
            }
            grandparent->is_red=true;
            
        }
    }
    static Node* subtree_min(Node* node)
    {
        Node* cur = node;
        while (cur && cur->left) cur = cur->left;
        return cur;
    }
    static const Node* subtree_min(const Node* node)
    {
        const Node* cur = node;
        while (cur && cur->left) cur = cur->left;
        return cur;
    }
    static Node* subtree_max(Node* node)
    {
        Node* cur = node;
        while (cur && cur->right) cur = cur->right;
        return cur;
    }
    static const Node* subtree_max(const Node* node)
    {
        const Node* cur = node;
        while (cur && cur->right) cur = cur->right;
        return cur;
    }
    static Node* successor(Node* node)
    {
        if (!node) return nullptr;
        if (node->right) return subtree_min(node->right);
        Node* cur = node;
        Node* p = cur->parent;
        while (p && cur == p->right) {
            cur = p;
            p = p->parent;
        }
        return p;
    }
    static const Node* successor(const Node* node)
    {
        if (!node) return nullptr;
        if (node->right) return subtree_min(node->right);
        const Node* cur = node;
        const Node* p = cur->parent;
        while (p && cur == p->right) {
            cur = p;
            p = p->parent;
        }
        return p;
    }
    static Node* predecessor(Node* node)
    {
        if (!node) return nullptr;
        if (node->left) return subtree_max(node->left);
        Node* cur = node;
        Node* p = cur->parent;
        while (p && cur == p->left) {
            cur = p;
            p = p->parent;
        }
        return p;
    }
    static const Node* predecessor(const Node* node)
    {
        if (!node) return nullptr;
        if (node->left) return subtree_max(node->left);
        const Node* cur = node;
        const Node* p = cur->parent;
        while (p && cur == p->left) {
            cur = p;
            p = p->parent;
        }
        return p;
    }
public:
    class iterator {
        friend class RBTree;
        Node* m_node;
        const RBTree* m_owner;

        iterator(Node* node, const RBTree* owner) : m_node(node), m_owner(owner) {}
    public:
        iterator() : m_node(nullptr), m_owner(nullptr) {}

        T& operator*() const { return m_node->data; }
        T* operator->() const { return &m_node->data; }

        iterator& operator++()
        {
            m_node = successor(m_node);
            return *this;
        }
        iterator operator++(int)
        {
            iterator tmp = *this;
            ++(*this);
            return tmp;
        }
        iterator& operator--()
        {
            if (m_node) m_node = predecessor(m_node);
            else if (m_owner) m_node = subtree_max(m_owner->root);
            return *this;
        }
        iterator operator--(int)
        {
            iterator tmp = *this;
            --(*this);
            return tmp;
        }
        bool operator==(const iterator& other) const { return m_node == other.m_node; }
        bool operator!=(const iterator& other) const { return m_node != other.m_node; }
    };

    class const_iterator {
        friend class RBTree;
        const Node* m_node;
        const RBTree* m_owner;

        const_iterator(const Node* node, const RBTree* owner) : m_node(node), m_owner(owner) {}
    public:
        const_iterator() : m_node(nullptr), m_owner(nullptr) {}
        const_iterator(const iterator& it) : m_node(it.m_node), m_owner(it.m_owner) {}

        const T& operator*() const { return m_node->data; }
        const T* operator->() const { return &m_node->data; }

        const_iterator& operator++()
        {
            m_node = successor(m_node);
            return *this;
        }
        const_iterator operator++(int)
        {
            const_iterator tmp = *this;
            ++(*this);
            return tmp;
        }
        const_iterator& operator--()
        {
            if (m_node) m_node = predecessor(m_node);
            else if (m_owner) m_node = subtree_max(m_owner->root);
            return *this;
        }
        const_iterator operator--(int)
        {
            const_iterator tmp = *this;
            --(*this);
            return tmp;
        }
        bool operator==(const const_iterator& other) const { return m_node == other.m_node; }
        bool operator!=(const const_iterator& other) const { return m_node != other.m_node; }
    };

    RBTree() : root(nullptr) {}
    // 清晰的返回值
    bool insert(const T value) // 返回是否成功插入（如已存在返回false）
    {
        if(root==nullptr){
            root=allocate_node(value);
            /* 2026-11-15：allocate_node 可返回 nullptr（池空/内存不足）。
             * 旧实现直接 root->is_red 会空指针解引用；现在失败即树不动。 */
            if(root==nullptr)return false;
            root->is_red=false;
            return true;
        }
        Node* new_node = bst_insert(value, root, nullptr);
        if(new_node==nullptr)return false;
        color_fix(new_node);
        return true;
    }
private:
    Node* find_node(const T& value) const
    {
        Node* cur = root;
        while (cur) {
            int cmp = Compare(value, cur->data);
            if (cmp == 0) return cur;
            cur = (cmp < 0) ? cur->left : cur->right;
        }
        return nullptr;
    }
    
    Node*& parent_link(Node* node)
    {
        if (node->parent == nullptr) return root;
        if (node->parent->left == node) return node->parent->left;
        return node->parent->right;
    }
    void transplant(Node* old_node, Node* new_node)
    {
        if (old_node->parent == nullptr) {
            root = new_node;
        } else if (old_node == old_node->parent->left) {
            old_node->parent->left = new_node;
        } else {
            old_node->parent->right = new_node;
        }
        if (new_node) {
            new_node->parent = old_node->parent;
        }
    }
    void erase_fixup(Node* fixup_node, Node* fixup_parent)
    {
        auto is_red = [](Node* n) { return n && n->is_red; };
        auto is_black = [&](Node* n) { return !is_red(n); };

        while (fixup_node != root && is_black(fixup_node)) {
            if (fixup_parent == nullptr) break;
            if (fixup_node == fixup_parent->left) {
                Node* sibling = fixup_parent->right;
                if (is_red(sibling)) {
                    sibling->is_red = false;
                    fixup_parent->is_red = true;
                    Node*& parent_slot = parent_link(fixup_parent);
                    Node* new_subroot = rotate_left(fixup_parent);
                    parent_slot = new_subroot;
                    sibling = fixup_parent->right;
                }
                if (!sibling || (is_black(sibling->left) && is_black(sibling->right))) {
                    if (sibling) sibling->is_red = true;
                    fixup_node = fixup_parent;
                    fixup_parent = fixup_node->parent;
                } else {
                    if (is_black(sibling->right)) {
                        if (sibling->left) sibling->left->is_red = false;
                        sibling->is_red = true;
                        Node*& parent_slot = parent_link(sibling);
                        Node* new_subroot = rotate_right(sibling);
                        parent_slot = new_subroot;
                        sibling = fixup_parent->right;
                    }
                    sibling->is_red = fixup_parent->is_red;
                    fixup_parent->is_red = false;
                    if (sibling->right) sibling->right->is_red = false;
                    Node*& parent_slot = parent_link(fixup_parent);
                    Node* new_subroot = rotate_left(fixup_parent);
                    parent_slot = new_subroot;
                    fixup_node = root;
                }
            } else {
                Node* sibling = fixup_parent->left;
                if (is_red(sibling)) {
                    sibling->is_red = false;
                    fixup_parent->is_red = true;
                    Node*& parent_slot = parent_link(fixup_parent);
                    Node* new_subroot = rotate_right(fixup_parent);
                    parent_slot = new_subroot;
                    sibling = fixup_parent->left;
                }
                if (!sibling || (is_black(sibling->left) && is_black(sibling->right))) {
                    if (sibling) sibling->is_red = true;
                    fixup_node = fixup_parent;
                    fixup_parent = fixup_node->parent;
                } else {
                    if (is_black(sibling->left)) {
                        if (sibling->right) sibling->right->is_red = false;
                        sibling->is_red = true;
                        Node*& parent_slot = parent_link(sibling);
                        Node* new_subroot = rotate_left(sibling);
                        parent_slot = new_subroot;
                        sibling = fixup_parent->left;
                    }
                    sibling->is_red = fixup_parent->is_red;
                    fixup_parent->is_red = false;
                    if (sibling->left) sibling->left->is_red = false;
                    Node*& parent_slot = parent_link(fixup_parent);
                    Node* new_subroot = rotate_right(fixup_parent);
                    parent_slot = new_subroot;
                    fixup_node = root;
                }
            }
        }
        if (fixup_node) {
            fixup_node->is_red = false;
        }
    }
public:
    bool erase(const T& value)   // 返回是否成功删除
    {
        Node* target = find_node(value);
        if (!target) return false;

        Node* node_to_remove = target;
        bool removed_was_red = node_to_remove->is_red;
        Node* fixup_node = nullptr;
        Node* fixup_parent = nullptr;

        if (target->left == nullptr) {
            fixup_node = target->right;
            fixup_parent = target->parent;
            transplant(target, target->right);
        } else if (target->right == nullptr) {
            fixup_node = target->left;
            fixup_parent = target->parent;
            transplant(target, target->left);
        } else {
            Node* successor = subtree_min(target->right);
            removed_was_red = successor->is_red;
            fixup_node = successor->right;
            if (successor->parent == target) {
                fixup_parent = successor;
                if (fixup_node) fixup_node->parent = successor;
            } else {
                fixup_parent = successor->parent;
                transplant(successor, successor->right);
                successor->right = target->right;
                successor->right->parent = successor;
            }
            transplant(target, successor);
            successor->left = target->left;
            successor->left->parent = successor;
            successor->is_red = target->is_red;
        }

        deallocate_node(target);
        if (!removed_was_red) {
            erase_fixup(fixup_node, fixup_parent);
        }
        return true;
    }
    
    // 安全的查找接口
    bool contains(const T& value) const  // 检查是否存在
    {
        return find_node(value) != nullptr;
    }
    T* find(const T& value)              // 返回指针，可为nullptr
    {
        Node* node = find_node(value);
        return node ? &node->data : nullptr;
    }
    const T* find(const T& value) const  // const版本
    {
        Node* node = find_node(value);
        return node ? &node->data : nullptr;
    }
    // 按裸键查找（不构造完整 T 值），cmp(T&) → <0 / =0 / >0
    // 2026-10-28 修正：cmp 是「当前节点 vs 目标键」的有序比较，cmp<0 = 当前节点更小
    // ⇒ 目标在右子树（与 bst_insert 的 Compare(val, node)<0 → 左 保持同一序）。
    // 旧实现在 ≥2 节点时方向相反，单节点用例（W4/W5 每次只开一个句柄）从未暴露。
    template<typename KeyCompare>
    T* find_by(KeyCompare cmp) {
        Node* cur = root;
        while (cur) {
            int c = cmp(cur->data);
            if (c == 0) return &cur->data;
            cur = (c < 0) ? cur->right : cur->left;
        }
        return nullptr;
    }
    template<typename KeyCompare>
    const T* find_by(KeyCompare cmp) const {
        const Node* cur = root;
        while (cur) {
            int c = cmp(cur->data);
            if (c == 0) return &cur->data;
            cur = (c < 0) ? cur->right : cur->left;
        }
        return nullptr;
    }

    /* 首个「严格大于目标键」的节点（2026-11-15，extent 翻译树用）。
     * cmp 与 find_by 同口径：cmp(cur->data) 返回「当前节点 vs 目标键」的序。
     *   cmp <= 0 → 当前 ≤ 目标，右寻；cmp > 0 → 当前是候选，记下后左寻更小。
     * 无候选返回 end()。 */
    template<typename KeyCompare>
    iterator upper_bound_by(KeyCompare cmp) {
        Node* cur = root;
        Node* best = nullptr;
        while (cur) {
            int c = cmp(cur->data);
            if (c <= 0) {
                cur = cur->right;
            } else {
                best = cur;
                cur = cur->left;
            }
        }
        return iterator(best, this);
    }
    template<typename KeyCompare>
    const_iterator upper_bound_by(KeyCompare cmp) const {
        const Node* cur = root;
        const Node* best = nullptr;
        while (cur) {
            int c = cmp(cur->data);
            if (c <= 0) {
                cur = cur->right;
            } else {
                best = cur;
                cur = cur->left;
            }
        }
        return const_iterator(best, this);
    }
    // 基本操作
    size_t size() const
    {
        size_t count = 0;
        auto inorder = [&](auto&& self, Node* n) -> void {
            if (!n) return;
            self(self, n->left);
            ++count;
            self(self, n->right);
        };
        inorder(inorder, root);
        return count;
    }
    bool empty() const
    {
        return root == nullptr;
    }
    void clear()
    {
        auto postorder = [&](auto&& self, Node* n) -> void {
            if (!n) return;
            self(self, n->left);
            self(self, n->right);
            deallocate_node(n);
        };
        postorder(postorder, root);
        root = nullptr;
    }
    iterator begin() { return iterator(subtree_min(root), this); }
    iterator end() { return iterator(nullptr, this); }
    const_iterator begin() const { return const_iterator(subtree_min(root), this); }
    const_iterator end() const { return const_iterator(nullptr, this); }
    const_iterator cbegin() const { return const_iterator(subtree_min(root), this); }
    const_iterator cend() const { return const_iterator(nullptr, this); }
    
private:
    // ...
};

/* ════════════════════════════════════════════════════════════════════════
 * RBIntrusiveNode / RBTreeIntrusive —— 侵入式红黑树（零分配）
 *
 * 与上面的 RBTree 分工（两者互不影响，RBTree 一行未改）：
 *   · RBTree           —— 容器**拥有**节点：allocate_node/deallocate_node 可覆写成
 *                         池分配，insert 自动建节点、clear 自动释放；
 *   · RBTreeIntrusive  —— 节点**嵌在调用方元素里**，轮子不分配、不释放、也不提供
 *                         任何分配接口。同一元素可嵌多个节点 → 同时挂多棵树
 *                         （分配器「主树 by_base + 从树 by_size」的地基）。
 *
 * 返回值纪律：**所有成功/失败一律 bool**（true = 成功），不再返回 errno / 结果码。
 *   · insert 等键 → false，树一位不动（key 唯一契约）；
 *   · insert 同一节点第二次 → false（节点带「在树中」位，重复插入会毁树，直接拒）；
 *   · erase  未命中 → false；erase_node 节点不在树中 → false（幂等）；
 *   · check  不变量被破坏 → false。
 *   查找类返回 T*（nullptr = 未命中）——那不是「成功/失败」，是「有没有」，与
 *   find/first/next 的家常写法一致。
 *
 * 模板参数：
 *   T       —— 元素类型（void* 到 T 的还原由 Hooks 负责）；
 *   Hooks   —— 双向映射，两个 static 内联函数：
 *                static RBIntrusiveNode& node(T& v);       // 值 → 节点
 *                static T& owner(RBIntrusiveNode& n);      // 节点 → 值
 *              两者必须互逆；owner 一律写成
 *              `*reinterpret_cast<T*>((char*)&n - offsetof(T, hook))`（零成本）。
 *              为什么不做成成员指针模板参数：成员指针 → 偏移只能靠取空指针
 *              成员地址（UB，UBSan 会报警），而 offsetof(成员名) 是编译器内建，
 *              是这条链路上唯一干净的口子。
 *   Compare —— int (*)(const T&, const T&)：a<b 返负、a==b 返 0、a>b 返正。
 *
 * 用法（一条区间同时挂两棵树）：
 *   struct run { uint64_t base, len; RBIntrusiveNode by_base, by_size; };
 *   struct hooks_base {
 *       static RBIntrusiveNode& node(run& r) { return r.by_base; }
 *       static run& owner(RBIntrusiveNode& n) {
 *           return *reinterpret_cast<run*>((char*)&n - offsetof(run, by_base));
 *       }
 *   };
 *   static int cmp_base(const run& a, const run& b) { ... }
 *   Ktemplats::RBTreeIntrusive<run, hooks_base, cmp_base> by_pos;
 *   by_pos.insert(r);                       // false = 等键
 *   run* lo = by_pos.lower_bound(probe);     // 首个 ≥ probe
 *   by_pos.erase(r);
 *
 * 纪律：
 *   · 元素存储与生命周期全归调用方；erase 只摘链，不碰元素内存；
 *   · clear() 清根与计数、清各节点 queued 位（不回调任何释放），复用元素前需自行 insert；
 *   · 元素被 memcpy 时 queued 位会跟着复制 ⇒ 拷贝后必须重新 insert（insert 会拒
 *     已 queued 的节点），或显式清零 queued；
 *   · cmp **不得**读 left/right/parent/is_red/queued（树内部字段）；
 *   · 单线程无锁；并发场景由调用方用 kmutex/krwlock 或 spinlock 包住。
 * ════════════════════════════════════════════════════════════════════════ */
struct RBIntrusiveNode {
    RBIntrusiveNode* left;
    RBIntrusiveNode* right;
    RBIntrusiveNode* parent;
    bool             is_red;   /* true = 红，false = 黑 */
    /* 「在树中」位（哨兵）。对齐 Linux 的 RB_EMPTY_NODE 意图，但用显式位而不是
     * parent==self：根节点的 parent 本来就是 nullptr，self 指针法在「根」上
     * 和「从没插入过」撞车。显式位无歧义、memset 0 即「不在树中」，且 sizeof
     * 不变（24B 指针 + 2B bool → 仍是 32B）。
     *   · insert 置 true；erase_node/erase/clear 置 false；
     *   · 与元素一起被 memcpy 时该位会跟着复制 → 拷贝后必须 RB_CLEAR/重新
     *     insert（与 task::affinity 同一条拷贝纪律）。 */
    bool             queued;
};

template <typename T, typename Hooks, int (*Compare)(const T&, const T&)>
class RBTreeIntrusive {
public:
    using Node = RBIntrusiveNode;

    RBTreeIntrusive() = default;
    RBTreeIntrusive(const RBTreeIntrusive&) = delete;
    RBTreeIntrusive& operator=(const RBTreeIntrusive&) = delete;

    /* ── 基本操作 ── */

    /* 插入（键唯一）：false = 等键已存在，树与 value 的节点均不改动。 */
    bool insert(T& value)
    {
        Node& node = Hooks::node(value);
        if (node.queued) return false;   /* 已在某棵树里：拒绝（重复插入会毁树） */
        Node** link = &root_;
        Node* parent = nullptr;

        while (*link) {
            parent = *link;
            const int c = Compare(value, Hooks::owner(*parent));
            if (c < 0)      link = &parent->left;
            else if (c > 0) link = &parent->right;
            else            return false;
        }
        node.parent = parent;
        node.left = nullptr;
        node.right = nullptr;
        node.is_red = true;
        node.queued = true;
        *link = &node;
        insert_fixup(&node);
        ++count_;
        if (leftmost_ == nullptr || Compare(value, Hooks::owner(*leftmost_)) < 0)
            leftmost_ = &node;
        return true;
    }

    /* 删除（按值查找）：false = 该键不在树中（不做任何改动）。 */
    bool erase(T& value)
    {
        Node* target = find_node(value);
        if (target == nullptr) return false;
        erase_node_impl(target);
        return true;
    }

    /* 删除（按节点）：false = 该节点本来就不在树里。
     * 定时器/唤醒路径手里已经有 `&task->timer_node`，不该再拿键查一遍；
     * 同时它必须对「已经被 ISR 摘走」的节点安全返回 false（哨兵位保证）。 */
    bool erase_node(Node& n)
    {
        if (!n.queued) return false;
        erase_node_impl(&n);
        return true;
    }

    /* 该节点当前是否在某棵树里（哨兵位）。 */
    bool is_queued(const Node& n) const { return n.queued; }

    /* 原地改键的**判据**（不改任何东西）：probe 里带着新键，value 是队列里的元素。
     * 返回 true = 把 value 的键改成 probe 的键之后，它仍严格落在中序相邻两节点
     * 之间 ⇒ 调用方可以直接改键，不必 erase + insert（省一次 rebalance）。
     * 成立性：BST 的中序前驱是「比它小的最大者」、后继是「比它大的最小者」，
     * 前驱 < 新键 < 后继 ⇒ 与左子树/右子树/祖先的序关系全部保持。
     * 缓存：能通过判据 ⇒ 新键不可能越过后继 ⇒ 最左节点若仍是它，它仍是最小，
     *       leftmost_ 无需重算。
     * 为什么只给判据、不代写键：容器不知道 T 的哪个字段是键；若先写键再判失败，
     * 树在「失败→erase」之间会处于逻辑不一致状态，任何按键操作都会踩到。 */
    bool key_fits_in_place(const T& value, const T& probe) const
    {
        Node& n = Hooks::node(const_cast<T&>(value));
        if (!n.queued) return false;
        Node* pv = predecessor(&n);
        Node* nx = successor(&n);
        if (pv != nullptr && Compare(Hooks::owner(*pv), probe) >= 0) return false;
        if (nx != nullptr && Compare(probe, Hooks::owner(*nx)) >= 0) return false;
        return true;
    }

    /* 摘掉全部节点：只清根与计数，**不释放、不改元素的链接字段**。
     * 但会把每个节点的 queued 位清掉 —— 否则复用元素时 insert 会被
     * 「已在树中」误拒。 */
    void clear()
    {
        clear_queued(root_);
        root_ = nullptr;
        leftmost_ = nullptr;
        count_ = 0;
    }

    /* ── 查找 ── */

    T* find(const T& probe)
    {
        Node* n = find_node(probe);
        return n ? &Hooks::owner(*n) : nullptr;
    }
    const T* find(const T& probe) const
    {
        const Node* n = find_node(probe);
        return n ? &Hooks::owner(const_cast<Node&>(*n)) : nullptr;
    }
    bool contains(const T& probe) const { return find_node(probe) != nullptr; }

    /* 首个 ≥ probe（lower_bound）/ 首个 > probe（upper_bound）；无则 nullptr。 */
    T* lower_bound(const T& probe)
    {
        Node* n = lower_bound_node(probe);
        return n ? &Hooks::owner(*n) : nullptr;
    }
    T* upper_bound(const T& probe)
    {
        Node* n = upper_bound_node(probe);
        return n ? &Hooks::owner(*n) : nullptr;
    }

    /* 最左 / 最右；空树 nullptr。first() 走 leftmost_ 缓存，O(1)。 */
    T* first()
    {
        if (leftmost_ == nullptr) return nullptr;
        return &Hooks::owner(*leftmost_);
    }
    T* last()
    {
        if (root_ == nullptr) return nullptr;
        return &Hooks::owner(*subtree_max(root_));
    }

    /* 中序后继 / 前驱；到头 nullptr。 */
    T* next(T& value)
    {
        Node* n = successor(&Hooks::node(value));
        return n ? &Hooks::owner(*n) : nullptr;
    }
    T* prev(T& value)
    {
        Node* n = predecessor(&Hooks::node(value));
        return n ? &Hooks::owner(*n) : nullptr;
    }

    /* ── 规模 ── */
    size_t size() const { return count_; }   /* O(1)（对比 RBTree::size() 是 O(n)） */
    bool   empty() const { return root_ == nullptr; }

    /* ── 不变量自检（O(n)）──
     * 校验：父子指针自洽（根 parent==nullptr）、颜色合法、红红不相邻、
     * 黑高一致、中序严格递增（cmp>0）、根为黑、节点计数与 count_ 一致。
     * 仅调试/单测使用（O(n) + 递归），热路径勿调。 */
    bool check() const
    {
        if (root_ != nullptr) {
            if (root_->parent != nullptr) return false;
            if (root_->is_red) return false;
        }
        const T* prev_value = nullptr;
        size_t visited = 0;
        int black_height = 0;
        if (root_ != nullptr && leftmost_ != subtree_min(root_)) return false;
        if (root_ == nullptr && leftmost_ != nullptr) return false;
        return check_rec(root_, nullptr, prev_value, visited, black_height) &&
               visited == count_;
    }

private:
    Node* root_ = nullptr;
    Node* leftmost_ = nullptr;   /* 最左节点缓存；insert/erase/clear 维护 */
    size_t count_ = 0;

    /* clear() 用：中序把 queued 位清掉（不碰 left/right/parent，元素可复用）。 */
    static void clear_queued(Node* n)
    {
        if (n == nullptr) return;
        clear_queued(n->left);
        clear_queued(n->right);
        n->queued = false;
    }

    static Node* subtree_min(Node* n)
    {
        while (n->left) n = n->left;
        return n;
    }
    static Node* subtree_max(Node* n)
    {
        while (n->right) n = n->right;
        return n;
    }
    static Node* successor(Node* n)
    {
        if (n->right) return subtree_min(n->right);
        Node* p = n->parent;
        while (p && n == p->right) { n = p; p = p->parent; }
        return p;
    }
    static Node* predecessor(Node* n)
    {
        if (n->left) return subtree_max(n->left);
        Node* p = n->parent;
        while (p && n == p->left) { n = p; p = p->parent; }
        return p;
    }

    Node* find_node(const T& probe) const
    {
        Node* cur = root_;
        while (cur) {
            const int c = Compare(probe, Hooks::owner(*cur));
            if (c == 0) return cur;
            cur = (c < 0) ? cur->left : cur->right;
        }
        return nullptr;
    }
    Node* lower_bound_node(const T& probe) const
    {
        Node* cur = root_;
        Node* best = nullptr;
        while (cur) {
            if (Compare(Hooks::owner(*cur), probe) < 0) {   /* cur < probe → 右寻 */
                cur = cur->right;
            } else {                                        /* cur ≥ probe → 记候选、左寻更小 */
                best = cur;
                cur = cur->left;
            }
        }
        return best;
    }
    Node* upper_bound_node(const T& probe) const
    {
        Node* cur = root_;
        Node* best = nullptr;
        while (cur) {
            if (Compare(Hooks::owner(*cur), probe) <= 0) {  /* cur ≤ probe → 右寻 */
                cur = cur->right;
            } else {
                best = cur;
                cur = cur->left;
            }
        }
        return best;
    }

    /* ── 旋转 ── */
    void rotate_left(Node* node)
    {
        Node* right = node->right;
        Node* parent = node->parent;

        node->right = right->left;
        if (right->left) right->left->parent = node;
        right->parent = parent;
        if (!parent)             root_ = right;
        else if (node == parent->left)  parent->left = right;
        else                            parent->right = right;
        right->left = node;
        node->parent = right;
    }
    void rotate_right(Node* node)
    {
        Node* left = node->left;
        Node* parent = node->parent;

        node->left = left->right;
        if (left->right) left->right->parent = node;
        left->parent = parent;
        if (!parent)             root_ = left;
        else if (node == parent->right) parent->right = left;
        else                            parent->left = left;
        left->right = node;
        node->parent = left;
    }

    /* 插入后修复：自 node 上溯处理红红冲突（CLRS 三种 case 的镜像版）。 */
    void insert_fixup(Node* node)
    {
        Node* parent;
        while ((parent = node->parent) && parent->is_red) {
            Node* gparent = parent->parent;   /* 父红 ⇒ 父非根 ⇒ 祖父存在 */
            Node* uncle;
            if (parent == gparent->left) {
                uncle = gparent->right;
                if (uncle && uncle->is_red) {             /* case 1：叔红 → 上推 */
                    parent->is_red = false;
                    uncle->is_red = false;
                    gparent->is_red = true;
                    node = gparent;
                    continue;
                }
                if (node == parent->right) {              /* case 2：折向 → 先左旋 */
                    rotate_left(parent);
                    node = parent;
                    parent = node->parent;
                }
                parent->is_red = false;                  /* case 3：直向 → 右旋 */
                gparent->is_red = true;
                rotate_right(gparent);
            } else {
                uncle = gparent->left;
                if (uncle && uncle->is_red) {
                    parent->is_red = false;
                    uncle->is_red = false;
                    gparent->is_red = true;
                    node = gparent;
                    continue;
                }
                if (node == parent->left) {
                    rotate_right(parent);
                    node = parent;
                    parent = node->parent;
                }
                parent->is_red = false;
                gparent->is_red = true;
                rotate_left(gparent);
            }
        }
        root_->is_red = false;   /* 根恒黑 */
    }

    void transplant(Node* u, Node* v)
    {
        if (!u->parent)                 root_ = v;
        else if (u == u->parent->left)  u->parent->left = v;
        else                            u->parent->right = v;
        if (v) v->parent = u->parent;
    }

    /* 双黑修复：x 处少一层黑（x 可 nullptr，parent 为 x 的父）。 */
    void erase_fixup(Node* x, Node* parent)
    {
        while (x != root_ && (!x || !x->is_red)) {
            Node* w;
            if (parent->left == x) {                       /* x 是左孩子 */
                w = parent->right;
                if (w == nullptr) {                        /* 防御：合法树不可达 */
                    x = parent;
                    parent = x->parent;
                    continue;
                }
                if (w->is_red) {                           /* case 1 */
                    w->is_red = false;
                    parent->is_red = true;
                    rotate_left(parent);
                    w = parent->right;
                }
                if ((!w->left || !w->left->is_red) &&
                    (!w->right || !w->right->is_red)) {
                    w->is_red = true;                      /* case 2 */
                    x = parent;
                    parent = x->parent;
                } else {
                    if (!w->right || !w->right->is_red) {
                        if (w->left) w->left->is_red = false;   /* case 3 */
                        w->is_red = true;
                        rotate_right(w);
                        w = parent->right;
                    }
                    w->is_red = parent->is_red;            /* case 4 */
                    parent->is_red = false;
                    if (w->right) w->right->is_red = false;
                    rotate_left(parent);
                    x = root_;
                    break;
                }
            } else {                                       /* 镜像 */
                w = parent->left;
                if (w == nullptr) {
                    x = parent;
                    parent = x->parent;
                    continue;
                }
                if (w->is_red) {
                    w->is_red = false;
                    parent->is_red = true;
                    rotate_right(parent);
                    w = parent->left;
                }
                if ((!w->right || !w->right->is_red) &&
                    (!w->left || !w->left->is_red)) {
                    w->is_red = true;
                    x = parent;
                    parent = x->parent;
                } else {
                    if (!w->left || !w->left->is_red) {
                        if (w->right) w->right->is_red = false;
                        w->is_red = true;
                        rotate_left(w);
                        w = parent->left;
                    }
                    w->is_red = parent->is_red;
                    parent->is_red = false;
                    if (w->left) w->left->is_red = false;
                    rotate_right(parent);
                    x = root_;
                    break;
                }
            }
        }
        if (x) x->is_red = false;
    }

    void erase_node_impl(Node* node)
    {
        Node* y = node;
        Node* x;
        Node* xparent;
        bool y_was_red = node->is_red;
        const bool was_leftmost = (leftmost_ == node);

        if (!node->left) {                                 /* ≤1 孩子 */
            x = node->right;
            xparent = node->parent;
            transplant(node, node->right);
        } else if (!node->right) {
            x = node->left;
            xparent = node->parent;
            transplant(node, node->left);
        } else {                                           /* 两个孩子 → 中序后继顶上 */
            y = subtree_min(node->right);
            y_was_red = y->is_red;
            x = y->right;
            if (y->parent == node) {
                xparent = y;
            } else {
                xparent = y->parent;
                transplant(y, y->right);
                y->right = node->right;
                y->right->parent = y;
            }
            transplant(node, y);
            y->left = node->left;
            y->left->parent = y;
            y->is_red = node->is_red;
        }
        if (!y_was_red) erase_fixup(x, xparent);

        node->queued = false;
        --count_;
        if (was_leftmost)
            leftmost_ = (root_ != nullptr) ? subtree_min(root_) : nullptr;
    }

    static bool check_rec(const Node* n, const Node* parent,
                          const T*& prev, size_t& visited, int& black_height)
    {
        if (n == nullptr) { black_height = 1; return true; }
        if (n->parent != parent) return false;
        if (!n->queued) return false;                              /* 可达节点必须在树中 */
        if (n->is_red && parent && parent->is_red) return false;   /* 红红不相邻 */
        ++visited;

        int left_height = 0;
        if (!check_rec(n->left, n, prev, visited, left_height)) return false;
        const T& value = Hooks::owner(const_cast<Node&>(*n));
        if (prev && Compare(*prev, value) >= 0) return false;      /* 中序严格递增 */
        prev = &value;
        int right_height = 0;
        if (!check_rec(n->right, n, prev, visited, right_height)) return false;
        if (left_height != right_height) return false;             /* 黑高一致 */
        black_height = left_height + (n->is_red ? 0 : 1);
        return true;
    }
};

} // namespace Ktemplats
