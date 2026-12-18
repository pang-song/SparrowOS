# ready_queue 侵入式改造 设计草案

> 状态：draft（设计方 2026-12-10 拍板「先 ready_queue 再 block_queue」）
> 范围：**只换 `per_processor_scheduler::ready_queue`**；等待队列（`locked_list`
> 内层）留给第二笔，本文件不动它。

---

## 1. 结论

`ready_queue` 从 `Ktemplats::list_doubly<task*>`（容器拥有节点的指针链表）换成
`Ktemplats::ListIntrusive<task, task_ready_hooks>`（节点内嵌进 `task`）。

方向与仓库既有实践一致：`Ktemplats::ListIntrusive` / `RBTreeIntrusive` 已在 UMMU
与 `ktime::deadline_queue` 上使用，`Task::next_thread` 也是侵入式。

## 2. 动机（为什么值得换）

1. **删掉方案 C 的整套预分配补丁。** `sched_commit_area::ready_spare`、
   `prepare_node / prepared_set_value / link_prepared_back / discard_prepared`
   的存在理由只是「4 KiB 提交栈上不能分配」。节点内嵌后链接退化成两次指针赋值，
   提交栈上零分配这件事变成结构性事实，不再靠预分配纪律维持。
2. **调度热路径零 `new/delete`。** 今天 `try_take` 的延后循环在 `sched_lock`
   内 `pop_front()`（free）→ 判定拒绝 → `push_back()`（new）；侵入式下是
   unlink/link，不分配、不会失败。
3. **消灭一类失败分支。** `insert_ready_task` 的「分配失败」出口消失；
   唯一失败原因变成「节点已在某条链里」= 编程违约。
4. **为后续 O(1) 定点摘除铺路。** 指针链表按值摘除是 O(n)；将来 kill / 超时 /
   亲和迁移需要「把某个 task 从队列里摘掉」时，侵入式天然 O(1)。

## 3. 数据结构

```cpp
// 标准布局的“空基类”，只承载链钩子。
// task 有 public/private 混合数据成员，不是 standard-layout，
// 直接 offsetof(task, …) 会触发 -Winvalid-offsetof（-Wall 已开）。
// 把节点放在标准布局基类上，offsetof 落在基类；owner 再 static_cast 下转回 task。
struct task_sched_links {
    Ktemplats::ListIntrusiveNode ready_node{};   // 值初始化 = 未入链
    // 第二笔：wait_node 加在这里
};

class task : public task_sched_links { ... };

struct task_ready_hooks {
    static Ktemplats::ListIntrusiveNode& node(task& t) { return t.ready_node; }
    static task& owner(Ktemplats::ListIntrusiveNode& n) {
        auto* b = reinterpret_cast<task_sched_links*>(
            reinterpret_cast<char*>(&n) - offsetof(task_sched_links, ready_node));
        return static_cast<task&>(*b);
    }
};
using task_ready_list_t = Ktemplats::ListIntrusive<task, task_ready_hooks>;
```

`per_processor_scheduler::ready_queue` 类型改为 `task_ready_list_t`。

## 4. 行为契约变化

| 项 | 旧（list_doubly<task*>） | 新（ListIntrusive） |
|---|---|---|
| 入队失败 | 分配失败 → `INSERT_FAIL` KURD | 仅「重复 link」→ false；映射到 `INSERT_FAIL` |
| 节点分配 | 每次 push/new、每次 pop/delete | 零 |
| `front()` | `task**` | `task*` |
| 遍历判空 | `front()==nullptr`（含存了空指针的节点） | `front()==nullptr`（空链） |
| 拷贝 | 节点独立，无影响 | `prev/next/linked` 随 task memcpy 复制 |

**保持 KURD 形态不变**：`insert_ready_task` 仍返回 KURD，`false` 映射
`EVENT_CODE_INSERT_READY_TASK / INSERT_FAIL`，调用方零改动。

**提交栈发布路径**：`ready_queue.push_back(*prev)`；`false` 视为编排违约 →
`panic_with_kurd(make_insert_ready_fail_kurd())`（与旧「节点缺失」同一口径）。

## 5. 拷贝纪律（必须照 `timer_node` 的规矩）

`task_pool::spawn()`（`task tmp` → `m_tree.insert`）、`commit(src)`、
`get_by_tid()`（栈上 `task tmp`）都会 memcpy `task`，`ListIntrusiveNode` 的
`prev/next/linked` 会跟着复制。

- 现有所有拷贝源都是**默认构造、未入链**的临时量 → 复制出来也是未入链，语义正确；
- 在 `task.h` 的新字段注释里写死这条纪律（与 `timer_node` / `affinity` 同段）；
- 若将来出现「已入链状态下拷贝 task」，必须先对副本清 `linked`（提供
  `ready_node.linked=false` 的复位点或复用 ktime 的做法）。

## 6. 锁纪律

锁序不变（`sched_lock` 仍保护 `ready_queue`；`task_wait_queue::lock > task_lock >
sched_lock`）。本笔**不新增、不换、不移动任何锁**，`Docs/LockDiscipline.md`
无需改动。

## 7. 不做的事（第二笔）

- 不碰 `Ktemplats::locked_list` / `bq_system` / `sleep_sync` / `out_ring` /
  `i8042` / NVMe surface 的等待队列；
- `list_doubly` 的 `prepare_node` 系列 API 已在本跳之后的「历史清理」一笔删除
  （本跳当时留作后续纯清理，避免混「换容器」与「删库 API」）。

## 8. 验收

- `scripts/build_image.sh` 零错误（g++，`build/kernel/`）；
- TCG 末行 `RESULT=KSHELL` 且 `REASON=MATCH`（`##KSH_READY##`）；
- `dev_tools/kshell-ci/run-script.sh` 默认 SCRIPT 前端无 PANIC、`##SCRIPT_DONE##`。
