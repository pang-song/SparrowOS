// rbtree_insert_host_test.cpp — Ktemplats::RBTree::insert(const T&) 回归
//
// 背景（2026-12-24 根因）：RBTree::insert 曾按值接收 `const T value`；
// 对 task 这类拥有独占 `char* name` 的浅拷贝类型，插入时临时形参副本在
// 返回时析构 delete[] name，导致树节点 data.name 悬垂。本测试用最小的
// 拥有型浅拷贝类型复现同一生命周期契约，锁定 insert 不得产生额外临时副本。

#include "lib/Ktemplats.h"

#include <cstdio>
#include <cstring>

namespace {

int g_pass = 0;
int g_fail = 0;
int g_copies = 0;
int g_dtors = 0;

static void check(bool ok, const char* what)
{
    if (ok) ++g_pass;
    else { ++g_fail; std::printf("##RBTREE_INSERT_FAIL## %s\n", what); }
}

struct owned_item {
    int tid = 0;
    char* name = nullptr;

    owned_item() = default;
    owned_item(int t, const char* n) : tid(t)
    {
        if (n != nullptr) {
            const size_t len = std::strlen(n);
            name = new char[len + 1];
            std::memcpy(name, n, len + 1);
        }
    }
    /* 故意保持隐式浅拷贝语义（与 task 一致）：Node 持有 src 的 name，
     * 调用方随后把 src.name 置空完成所有权转移。 */
    owned_item(const owned_item& o) : tid(o.tid), name(o.name)
    {
        ++g_copies;
    }
    owned_item& operator=(const owned_item& o)
    {
        if (this != &o) { tid = o.tid; name = o.name; ++g_copies; }
        return *this;
    }
    ~owned_item()
    {
        if (name != nullptr) {
            delete[] name;
            name = nullptr;
            ++g_dtors;
        }
    }
};

static int item_cmp(const owned_item& a, const owned_item& b)
{
    if (a.tid > b.tid) return 1;
    if (a.tid < b.tid) return -1;
    return 0;
}

static void test_lvalue_insert_no_temp_copy()
{
    Ktemplats::RBTree<owned_item, item_cmp> tree;
    g_copies = 0;
    g_dtors = 0;

    /* 根为空分支 */
    owned_item a(1, "uthread:1");
    check(tree.insert(a), "lvalue root insert ok");
    check(g_copies == 1, "root insert copies only once (Node copy)");
    check(g_dtors == 0, "no temporary copy destroyed on insert");
    a.name = nullptr;   /* 所有权转给节点（与 task_pool::commit 同款） */

    /* bst_insert 分支 */
    owned_item b(2, "uthread:2");
    check(tree.insert(b), "lvalue bst insert ok");
    check(g_copies == 2, "bst insert copies only once per item");
    check(g_dtors == 0, "no temp destroyed on bst insert");
    b.name = nullptr;

    owned_item probe;
    probe.tid = 1;
    owned_item* hit = tree.find(probe);
    check(hit != nullptr && hit->name != nullptr &&
              std::strcmp(hit->name, "uthread:1") == 0,
          "node name survives insert (not freed by temp dtor)");
    probe.tid = 2;
    hit = tree.find(probe);
    check(hit != nullptr && hit->name != nullptr &&
              std::strcmp(hit->name, "uthread:2") == 0,
          "second node name survives insert");

    /* find/contains/erase 只读 const&，不得产生额外副本 */
    const int copies_before = g_copies;
    probe.tid = 1;
    check(tree.contains(probe), "contains const& no copy");
    check(tree.erase(probe), "erase const& ok");
    check(g_copies == copies_before, "find/entity/erase do not copy T");
    check(g_dtors == 1, "erase destructs node exactly once");
    tree.clear();
    check(g_dtors == 2, "clear destructs remaining node exactly once");
    check(tree.empty(), "tree empty after clear");
}

static void test_temporary_value_insert()
{
    /* 对平凡/POD T，const T& 可绑定临时量；Node 立即拷贝值，不保存引用。 */
    Ktemplats::RBTree<int, [](const int& a, const int& b) {
        return (a > b) - (a < b);
    }> tree;
    check(tree.insert(42), "temporary int insert ok");
    int probe = 42;
    int* hit = tree.find(probe);
    check(hit != nullptr && *hit == 42, "temporary value copied into node");
}

} // namespace

int main()
{
    test_lvalue_insert_no_temp_copy();
    test_temporary_value_insert();
    std::printf("pass=%d fail=%d\n", g_pass, g_fail);
    if (g_fail == 0) {
        std::printf("##RBTREE_INSERT_HOST_PASS##\n");
        return 0;
    }
    return 1;
}
