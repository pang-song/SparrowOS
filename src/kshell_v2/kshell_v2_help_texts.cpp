// ════════════════════════════════════════════════════════════════
// kshell_v2_help_texts.cpp —— 命令【中文帮助文本】内容表（name → usage/detail）
//
// 契约见 shell/kshell_v2_help.h。`help <命令名>` 在命令红黑树里查到该命令后，
// 用这里的 usage/detail 打印“怎么用”。文本一律中文，多行用 '\n'，每行自带缩进。
//
// 内容来源：逐条读各命令 handler 的代码得出（参数解析 / 默认值 / 边界 / 危险点），
//   不是照抄注册表里那行英文 description。每行保持 < 512 字节（打印侧按行拆 record）。
// ════════════════════════════════════════════════════════════════
#include "abi/base_types.h"
#include "shell/kshell_v2_help.h"
#include "util/OS_utils.h"          // strcmp_in_kernel

namespace {

const kshell_v2_help_t g_help_texts[] = {
    // ── 内建 ──
    { "help",
      "help            列出所有已注册命令（名称 / 风险 / 需二次确认 / 英文简述）\n"
      "help <命令名>   查看该命令的 简述/风险/用法/说明",
      "不带参数：按字典序遍历命令红黑树，逐行打印「名称 风险 需二次确认 简述」。\n"
      "  风险列取注册表的枚举名（SAFE / WARNING / DANGEROUS）；需二次确认列是 yes/no。\n"
      "带参数：在树中精确查找该命令名（逐字节比较、大小写敏感），打印其简述、风险等级、用法与说明；\n"
      "  未找到则返回 NOT_FOUND，并提示「未知命令: xxx（输入 help 查看全部）」。\n"
      "命令名取自第 2 个 token，最长截取 63 字节。" },

    // ── 调度器诊断（sched_kshell_commands.cpp）──
    { "ps",
      "ps              列出每核当前任务 + task_pool 全量快照",
      "无参数。分两段输出：\n"
      "  · running per cpu：逐核打印每核 running 登记的任务 tid 与线程名；\n"
      "    (no registration) 表示该核尚无登记（启动早期）或当前无任务。\n"
      "  · tasks (N)：task_pool 红黑树的全量快照，列为\n"
      "    tid / state(init|ready|running|blocked|zombie|dead) / cpu / ctx(priv|u_ctx|vCPU) / name。\n"
      "  · 名字为分配时注入的线程名，未注入显示 (unnamed)；超长截断到 31 字节。\n"
      "  · 快照在池读锁内只拷贝字段，打印在锁外完成；两次遍历之间新建的任务\n"
      "    可能只计入总数而不再列出（尾部提示 appeared during snapshot）。\n"
      "  · 只读命令，不改任何调度状态。" },

    // ── kshell 会话环境表（kshell_env_commands.cpp）──
    { "env",
      "env              列出全部环境变量（KEY=VALUE，按 KEY 字典序升序）\n"
      "env <KEY>        读取单条环境变量；不存在报错",
      "查看 kshell 会话环境表（可读写，仅当前会话内有效，不回写 initramfs）。\n"
      "  · 无参数：逐行输出表内全部 KEY=VALUE；表按 KEY 的 ASCII 字典序升序维护，\n"
      "    因此输出天然有序。\n"
      "  · 带 KEY：精确匹配（大小写敏感）并输出该条 KEY=VALUE；不存在打印错误并返回失败。\n"
      "  · 表容量 256 条、单条 KEY=VALUE ≤256 字节（含结尾 NUL）；种子来自 initramfs\n"
      "    打包的 /etc/environment（空行与 # 注释忽略），启动时读入，缺失只告警不阻塞。\n"
      "  · 只读命令，SAFE，不改表。" },

    { "setenv",
      "setenv <KEY=VALUE>\n"
      "  示例: setenv FOO=bar\n"
      "  示例: setenv EMPTY=",
      "向 kshell 会话环境表新增或替换一条环境变量。\n"
      "  · 参数必须含 '='；第一个 '=' 前的 KEY 非空且不含 '='，值可为空；\n"
      "    值中的后续 '=' 原样保留（只按第一个 '=' 切分）。\n"
      "  · KEY 已存在：原位替换为新值（仍保持按 KEY 升序）；不存在：插入有序位置。\n"
      "  · 拒绝条件：格式非法 / 单条 >255 字符（含 NUL 超过 256 B）/ 表满 256 条\n"
      "    且为新 KEY；失败打印原因并返回失败。\n"
      "  · 成功静默。只改会话表，不影响已启动进程；后续 run 快照 envp 时生效\n"
      "    （envp 上限 32 条，超出由 run 侧拒绝）。SAFE。" },

    { "unsetenv",
      "unsetenv <KEY>\n"
      "  示例: unsetenv FOO",
      "按精确 KEY 从 kshell 会话环境表删除一条环境变量（大小写敏感）。\n"
      "  · KEY 必须非空、不含 '='；不存在打印错误并返回失败。\n"
      "  · 成功后后续条目保持原有升序；成功静默。\n"
      "  · 只改会话表，不影响已启动进程。SAFE。" },

    // ── kshell VFS 会话 cwd（kshell_fs_commands.cpp，跳 A）──
    { "pwd",
      "pwd\n"
      "  （无参数）",
      "打印当前 kshell 会话 cwd 的规范绝对路径（一行，以 '/' 开头）。\n"
      "  · 会话 cwd 初值为 view 根 `/`，可被 `cd` 修改；它同时是 `run` 与后续\n"
      "    相对路径命令的解析基准。\n"
      "  · 只读、SAFE；参数必须为空，否则报 usage。路径 token 不支持含空格/Tab。\n"
      "  · 所有岛与 kshell 共享同一个 view 命名空间。" },

    { "cd",
      "cd [path]\n"
      "  示例: cd /tests\n"
      "  示例: cd ..\n"
      "  示例: cd            # 回会话环境表 HOME",
      "修改 kshell 会话 cwd（等价 chdir，目标必须是目录）。\n"
      "  · 不带参数：取会话环境表 HOME 的值；无 HOME 或值为空时报错且不改 cwd。\n"
      "  · 带一个 path：可为绝对路径或相对当前 cwd 的路径，支持 `.`、`..` 与\n"
      "    符号链接（由 VFS walk 处理）；`cd -` 不支持。\n"
      "  · 路径长度 ≤4095；超长报 `cd: path too long`；路径不能含空格/Tab\n"
      "    （tokenizer 本轮无引号/转义，含空格路径不可达）。\n"
      "  · 不解析选项；成功静默，失败保持旧 cwd 并打印 `cd: <path>: <errno名>`。\n"
      "  · 只影响当前 kshell 会话；已启动子进程有自己的 cwd 副本。SAFE。" },

    // ── kshell VFS 日常命令（kshell_fs_commands.cpp，跳 B）──
    { "ls",
      "ls [-a] [-l] [-h] [path]\n"
      "  示例: ls /tests\n"
      "  示例: ls -a\n"
      "  示例: ls -lh /tests\n"
      "  示例: cd /a; ls -l",
      "列出目录项（不排序，保持后端顺序；按类型着色：目录蓝、软链接青、可执行绿等）。\n"
      "  · 不带 path：列出当前会话 cwd；带 path：相对/绝对路径均可（相对 cwd 解析）。\n"
      "  · 短选项可合并（-alh）：\n"
      "      -a  显示所有条目，包括 `.`、`..` 与 . 开头的隐藏文件；\n"
      "      -l  长格式：类型+权限、nlink、uid、gid、大小、mtime、名字（软链接附 -> 目标）；\n"
      "      -h  与 -l 合用，大小显示为 K/M/G/T/P/E 易读单位。\n"
      "  · `--` 结束选项解析；未知选项报 invalid option。\n"
      "  · 只接受目录：不存在 → ENOENT，普通文件 → ENOTDIR；输出走 INFO。\n"
      "  · 路径长度 ≤4095，不能含空格/Tab（tokenizer 本轮无引号/转义）。\n"
      "  · 所有岛与 kshell 共享同一个 view；只读 SAFE。" },

    { "mkdir",
      "mkdir <path>\n"
      "  示例: mkdir /a\n"
      "  示例: mkdir sub",
      "创建一个目录（mode 0755），不自动创建父目录（父缺失 → ENOENT）。\n"
      "  · 相对路径以当前会话 cwd 为基准；路径长度 ≤4095，不能含空格/Tab。\n"
      "  · 不支持任何选项（无 -p、无 -m）；已存在 → EEXIST。\n"
      "  · 共享 view 提醒：所有岛与 kshell 共享同一个 view，本命令会立即影响\n"
      "    运行中的用户进程可见的文件系统。成功静默；失败打印 `mkdir: <path>: <errno名>`。WARNING。" },

    { "rmdir",
      "rmdir <path>\n"
      "  示例: rmdir /a\n"
      "  示例: rmdir empty",
      "删除一个空目录（只能删空目录，不递归、无 -r）。\n"
      "  · 相对路径以当前会话 cwd 为基准；路径长度 ≤4095，不能含空格/Tab。\n"
      "  · 不支持任何选项；目标非空 → ENOTEMPTY，目标是文件 → ENOTDIR。\n"
      "  · 会话 cwd 守卫：目标解析后等于当前会话 cwd 时直接以 EBUSY 拒绝，防止删掉当前工作目录。\n"
      "  · 共享 view 提醒：所有岛与 kshell 共享同一个 view，删除会影响运行中用户进程可见的文件系统。\n"
      "  · 成功静默；失败打印 `rmdir: <path>: <errno名>`。WARNING。" },

    { "touch",
      "touch <path>\n"
      "  示例: touch /a/empty\n"
      "  示例: touch notes.txt",
      "使文件存在：不存在则创建（mode 0644），已存在则仅打开后关闭。\n"
      "  · 相对路径以当前会话 cwd 为基准；路径长度 ≤4095，不能含空格/Tab。\n"
      "  · 限制：不截断已有文件内容，也不更新已有文件的 mtime/atime（现有 VFS 无按路径\n"
      "    设置时间戳接口）；不支持任何选项。\n"
      "  · 共享 view 提醒：所有岛与 kshell 共享同一个 view，创建文件会影响运行中用户进程。\n"
      "  · 成功静默；失败打印 `touch: <path>: <errno名>`。WARNING。" },

    { "rm",
      "rm <path>\n"
      "  示例: rm /a/file.txt\n"
      "  示例: rm empty",
      "删除一个文件名（只能删文件/符号链接本身，不能删目录）。\n"
      "  · 相对路径以当前会话 cwd 为基准；路径长度 ≤4095，不能含空格/Tab。\n"
      "  · 不支持任何选项：无 -r/-f/glob；目录 → EISDIR（删目录请用 rmdir 且目录必须为空）。\n"
      "  · 共享 view 提醒：所有岛与 kshell 共享同一个 view，删除会影响运行中用户进程可见的文件系统。\n"
      "  · 成功静默；失败打印 `rm: <path>: <errno名>`。WARNING。" },

    { "cat",
      "cat <path>\n"
      "  示例: cat /tests/hello.txt",
      "读取文件内容并输出到会话日志（纯文本向；不解析转义，二进制/不可打印字节不保证可读）。\n"
      "  · 相对路径以当前会话 cwd 为基准；路径长度 ≤4095，不能含空格/Tab。\n"
      "  · 不支持任何选项；按行/块输出文本内容，文件不存在 → ENOENT，目录等打开失败按 errno 报错。\n"
      "  · 读错误打印 `cat: <path>: <errno名>` 并返回失败；路径无空格/Tab（tokenizer 本轮无引号）。\n"
      "  · 只读 SAFE；所有岛与 kshell 共享同一个 view。" },

    // ── 群岛进程容器（kshell_proc_commands.cpp，跳 3）──
    { "run",
      "run <path> [args...] [--mt_cpu_mask 0x<hex>]\n"
      "  示例: run /tests/stack_probe a b c\n"
      "  示例: run --mt_cpu_mask 0x3 /tests/uhello 7\n"
      "  示例: cd /tests; run stack_probe",
      "异步造岛：装载用户 ELF 并发布到目标核 ready_queue，立即返回\n"
      "  `RUN tid=.. path=..`，不等待、不收尸（收尸用 wait）。\n"
      "  · path 可为绝对路径（从 view 根解析）或相对路径（从当前会话 cwd 解析，\n"
      "    支持 `.`/`..`/符号链接）；长度 ≤4095；归一化后的规范绝对路径作为\n"
      "    argv[0]、pkg 路径与 marker 的 path，且长度须 ≤255（初始栈单串上限）；\n"
      "  · 创建子进程时把当前会话 cwd 快照为其初始 cwd（此后 kshell `cd` 不影响\n"
      "    已启动进程）；后续 token 依次为 args，argc 上限 16（含 argv[0]）、\n"
      "    单串含 NUL ≤256 B；\n"
      "  · envp 来自当前 kshell 会话环境表现场快照（env/setenv/unsetenv 之后生效，\n"
      "    不影响已启动进程）；表 >32 条时拒绝；\n"
      "  · 进程打 PROC_FLAG_KSH_SPAWNED（天子门生标记），stdio 按 leader tid 独立成\n"
      "    /stdout.<tid>.txt 与 /stderr.<tid>.txt；\n"
      "  · --mt_cpu_mask 可放在路径/参数前后、只能出现一次；值必须 0x/0X + 1..16 位\n"
      "    hex，0=不限制；高位超出在线核 → EINVAL；\n"
      "  · 路径不能含空格/Tab（tokenizer 本轮无引号/转义）；\n"
      "  · 失败打印原因并返回失败。WARNING。" },

    { "wait",
      "wait <tid> <max_us>\n"
      "  示例: wait 42 5000000\n"
      "  示例: wait 42 0",
      "收岛闭环（D3）：等 tid 死亡 → 打印证据 → 收尸 → dump 该岛 stdio。\n"
      "  · 必须正好 2 个参数（token_count==3）；max_us 必填无默认，单位微秒，\n"
      "    上限 600000000（10 min），超上限拒绝不钳位；0 = nop（只查一次不睡）；\n"
      "  · 轮询 zombie_observe + kthread_sleep_hres(min(1ms, remaining))，提前死亡\n"
      "    下一个轮询点返回，after_us 为实际等待时长；\n"
      "  · 用户进程按 leader tid 查登记树、打印 time_bank/termination/obs/threads\n"
      "    证据后 release_user_process，随后 dump /stdout.<tid>.txt、/stderr.<tid>.txt；\n"
      "    内核线程 / 无 PCB 线程走 release_kthread（-EBUSY 有界重试）；\n"
      "  · 超时打印 `WAIT timeout tid=.. after_us=..` 并返回失败，任务保留可再 wait；\n"
      "  · 已收尸/未知 tid 打印 TID_NOT_FOUND 并返回失败。SAFE。" },

    { "procs",
      "procs\n"
      "  （无参数）",
      "天子门生视角：中序遍历全局进程登记树（按 leader tid 升序），\n"
      "  只列带 PROC_FLAG_KSH_SPAWNED 的岛——tid / path / state / exit / elapsed_us。\n"
      "  · state: running（PCB zombie 未置位）或 zombie（等待 wait 收尸）；\n"
      "  · elapsed_us = 当前单调微秒 - launch_us；\n"
      "  · 区别于 ps（task_pool 全量快照，含内核线程与他人任务）；\n"
      "  · 快照在 process_registry_lock 内拷贝字段，锁外打印；只读 SAFE。" },

    { "logs",
      "logs <tid>\n"
      "  示例: logs 42",
      "按 tid 读取该岛的标准输出文件并 dump 到会话切片（运行中也能读）。\n"
      "  · 路径按 /stdout.<tid>.txt、/stderr.<tid>.txt 拼接（tag=leader tid）；\n"
      "  · 文件不存在打印 WARNING；空文件不打印头（与 wait dump 纪律一致）；\n"
      "  · wait 收尸后文件仍保留在 tmpfs 根，可随时再读历史。只读 SAFE。" },

    { "kill",
      "kill <tid>\n"
      "  示例: kill 42",
      "kshell 的强制停止权（D6，异步只发请求）：要求 tid 在进程登记树中且带\n"
      "  PROC_FLAG_KSH_SPAWNED，否则打印 TID_NOT_FOUND / EPERM 并返回失败。\n"
      "  · 在 PCB 上置进程级 kill_pending（threads_lock 保护），遍历线程组调用\n"
      "    send_pending(kind=killed)：置 SIGNAL_TERMINATE、唤醒 hres/futex 阻塞者、\n"
      "    对 running 线程发定向 resched IPI；\n"
      "  · 绝不远程 set_zombie / 拆 AS/VM / 释放栈 / 删除 PCB；victim 在安全点\n"
      "    （调度选主 / 阻塞唤醒）走组终止路径自裁，资源仍由 wait 收尸回收；\n"
      "  · 成功打印 `KILL tid=.. pending` 立返回（不带 max_us、不收尸、不 unlink\n"
      "    /stdout.<tid>.txt 或 /stderr.<tid>.txt）；\n"
      "  · 不可取消的阻塞（kmutex/IO）不强行拆栈，等其自然醒来/返回，wait 超时\n"
      "    如实报 WAIT timeout。WARNING。" },

    // ── 内存操作（mem_kshell_commands.cpp）──
    { "palloc",
      "palloc <size_bytes> [align_log2]\n"
      "  示例: palloc 0x4000           # 16KB，自然对齐\n"
      "  示例: palloc 0x1000 12        # 4KB，按 2^12=4KB 对齐",
      "从物理页分配器申请 size_bytes 的 kernel_pinned 物理页，成功打印首物理地址。\n"
      "  · size 必须 >0 且为 4KB 的整数倍（否则报错拒绝）；numa 固定 0。\n"
      "  · align_log2 可选：给定时必须是 12~30（2^12~2^30 对齐），越界即拒绝；不给默认 0（自然对齐）。\n"
      "  · 用法行里的第 3 个可选参数 [type] 代码并未解析（多余 token 被忽略），分配类型恒为 kernel_pinned。\n"
      "  · 副作用：占用物理页，需自行用 pfree 释放；失败时返回底层负 errno 并打印符号名。" },

    { "pfree",
      "pfree <phyaddr> <size_bytes>\n"
      "  示例: pfree 0x1a000000 0x4000",
      "释放从 phyaddr 起、大小为 size_bytes 的物理页（交给 FreePagesAllocator::free）。\n"
      "  · phyaddr/size 任一无法解析为数字即拒绝。\n"
      "  · 代码未校验 size 是否为 4KB 整数倍、也未校验地址合法性——直接透传后端；\n"
      "    参数写错可能破坏分配器元数据。\n"
      "  · 只应释放先前 palloc 所得的页，地址 + 大小需与分配时完全一致。" },

    { "valloc",
      "valloc <pages_count> [align_log2]\n"
      "  示例: valloc 4                # 4 页（16KB）\n"
      "  示例: valloc 0x100 12",
      "申请 pages_count 个内核虚拟页（kernel_pinned）并建立内核 VM 映射，成功打印起始 vaddr。\n"
      "  · pages 必须为 1~1048576（1~0x100000），否则拒绝。\n"
      "  · align_log2 可选：给定时必须 <=30（代码未校验下界），不给默认 0。\n"
      "  · 实质是 __wrapped_pgs_valloc（物理页 + 内核 VA 映射），需用 vfree（同 vaddr、同页数）释放。\n"
      "  · 用法行里第 3 个 [type] 未解析，类型恒为 kernel_pinned。" },

    { "vfree",
      "vfree <vaddr> <pages_count>\n"
      "  示例: vfree 0xffff800000200000 4",
      "释放 valloc 所得的虚拟页映射（__wrapped_pgs_vfree），vaddr 与 pages 需与分配时完全一致。\n"
      "  · 两参数任一无法解析为数字即拒绝。\n"
      "  · 代码未校验 vaddr 是否确为 valloc 起点、页数是否匹配——错配可能破坏 VM 表/页表。" },

    { "pread",
      "pread <phyaddr> <size_bytes> [hex|dec]\n"
      "  示例: pread 0x1000 4 dec\n"
      "  示例: pread 0x1000 8",
      "读取任意物理地址处 size_bytes 字节（小端组装为整数）并打印。\n"
      "  · size 只接受 1/2/4/8（否则拒绝）。\n"
      "  · 做法：把 pa 所在页补足两个页临时只读映射进内核，取偏移 pa&0xFFF 处读取，读完解除映射。\n"
      "  · 格式：仅识别 token[3]=='dec' 走十进制；其余任何 token（含 ascii）都按十六进制输出；\n"
      "    ascii 分支在代码里不可达，等于未实现。\n"
      "  · 危险点：读取未映射/非法物理地址可能映射失败，或读到设备 MMIO 而产生副作用。" },

    { "pwrite",
      "pwrite <phyaddr> <value> [size]\n"
      "  示例: pwrite 0x1000 0xdeadbeef\n"
      "  示例: pwrite 0x1000 0xFF 1",
      "向物理地址 phyaddr 写入 value（按 size 字节小端），成功打印写入值。\n"
      "  · size 可选，默认 4；必须是 1/2/4/8，否则拒绝；token[3] 非法字符串也按默认 4 处理。\n"
      "  · 做法：临时把 pa 所在两页可读写映射，写入后解除映射。\n"
      "  · 危险点：直接改写物理内存；写错地址可能破坏内核数据或设备寄存器。" },

    { "pmap",
      "pmap <phyaddr> <vaddr> <size_bytes> [R|RX|RW|RWX]\n"
      "  示例: pmap 0x100000 0xffff800000200000 0x1000 RW",
      "把物理区间 [phyaddr, +size) 直接映射到内核虚拟地址 vaddr（Kspace_phyaddr_direct_map）。\n"
      "  · 权限默认 PG_RW；token[4] 可取 R / RX（只读可执行）/ RW / RWX；无法识别则保持默认 RW。\n"
      "  · 按页计算：vpn=va>>12、ppn=pa>>12、npages=size>>12；size 非 4KB 整数倍时向下取整页。\n"
      "  · 底层要求 vaddr 落在内核地址区间且 npages>0，否则返回 BAD_INTERVAL 失败；用法行的 vaddr|0\n"
      "    未在代码中特判 —— 传 0 会被当作非内核地址而拒绝。\n"
      "  · 副作用：改动内核页表与 kspace_vm_table（勿与运行中的映射冲突）。" },

    { "punmap",
      "punmap <vaddr> <size_bytes>\n"
      "  示例: punmap 0xffff800000200000 0x1000",
      "解除 [vaddr, +size) 的内核直接映射（Kspace_phyaddr_direct_unmap）。\n"
      "  · npages=size>>12（非整页向下取整页）。\n"
      "  · 成功会打印 WARNING：此后访问该地址将触发缺页。\n"
      "  · 危险点：只应解除 pmap/dmap 建立的映射；误解除内核在用映射会立即崩溃。" },

    { "dmap",
      "dmap <phyaddr> <size_bytes>\n"
      "  示例: dmap 0x100000 0x4000",
      "为物理区间 [phyaddr, +size) 自动挑一段内核虚拟地址并建立可读写映射，打印得到的 vaddr。\n"
      "  · 与 pmap 的区别：pmap 由你指定 vaddr，dmap 由 VM 表 alloc_available_space 自动分配地址。\n"
      "  · npages=size>>12、ppn=pa>>12；access 固定 kernel RW（不可执行）。\n"
      "  · 失败（地址无效/空间不足）返回负 errno 并打印 'dmap failed'。" },

    { "stackalloc",
      "stackalloc <pages_count>\n"
      "  示例: stackalloc 8            # 32KB 栈",
      "分配一段内核栈（stack_alloc），成功打印 top/bottom/guard_page。\n"
      "  · pages 必须为 1~256（否则拒绝）。\n"
      "  · 布局（低→高）：guard 页 [bottom-4096, bottom) 未映射；可用区 [bottom, top)。\n"
      "    stack_alloc 返回 **bottom（低地址）**，top = bottom + pages*4096。\n"
      "  · 新线程初始 rsp = top - 64（见 kthread_init）；向低地址增长，触 bottom 即 #PF。\n"
      "  · 用途：为新建内核线程/测试准备栈空间。" },

    { "kvread",
      "kvread <vaddr> <size_bytes> [hex|dec|ascii]\n"
      "  示例: kvread 0xffff800000200000 8\n"
      "  示例: kvread 0xffff800000200000 4 ascii",
      "直接读取内核虚拟地址 vaddr 处 size_bytes 字节并打印（不做映射，假定地址已有效）。\n"
      "  · size 只接受 1/2/4/8（否则拒绝）。\n"
      "  · 格式：默认 hex；token[3]=='dec' 十进制；token[3]=='ascii' 按可打印 ASCII（0x20~0x7E，其余点号）。\n"
      "  · 危险点：本命令 DANGEROUS，执行前需二次确认；地址无效会立即缺页/崩溃。" },

    { "kvwrite",
      "kvwrite <vaddr> <value> [size]\n"
      "  示例: kvwrite 0xffff800000200000 0xdeadbeef\n"
      "  示例: kvwrite 0xffff800000200000 0xFF 1",
      "直接向内核虚拟地址 vaddr 写入 value（按 size 字节小端）。\n"
      "  · size 可选，默认 4；必须是 1/2/4/8，否则拒绝；token[3] 非法字符串也按默认 4 处理。\n"
      "  · 危险点：DANGEROUS，需二次确认；不校验地址可写性，写只读/无效地址会立即崩溃。" },

    { "phymem",
      "phymem\n"
      "  （无参数）",
      "打印 UEFI 汇报的物理内存段表（phymem_segments），每行：\n"
      "  [序号] base=<起始物理地址> size=<字节数> <类型>\n"
      "  类型含 Free RAM / Allocatable / Kernel Data·Code·Stack / Graphic Buf / Page Tables / Reserved /\n"
      "  Hole / EFI BSC·BSD·RTC·RTD / ACPI Recl·NVS / MMIO / Loader Code·Data；未识别显示 Other。\n"
      "  · 纯只读，无副作用。" },

    { "vminfo",
      "vminfo\n"
      "  （无参数）",
      "遍历内核 VM 区间红黑树（kspace_vm_table）中序打印实时映射，末尾给出区间总数。\n"
      "  每行字段：地址区间 0xstart-0xend、size、phys、name，以及 palloc（是否已落地物理区间）、\n"
      "  committed_full、权限位 K/U R/W/X/G、cache 策略。\n"
      "  · 逐批快照：每轮在短临界区内拷 32 条 kernel_vm_desc 到栈，出临界区后再打印，避免持锁/关中断进堆。\n"
      "  · 若 kspace_vm_table 尚未就绪，打印错误并原样返回。" },

    { "meminfo",
      "meminfo [-v]\n"
      "  示例: meminfo\n"
      "  示例: meminfo -v",
      "内存资源三本账快照（offline 前后对照用）：\n"
      "  · FPA：总预算 / 空闲 / 已用（占比），以及 alloc/free/fail/lock_try_fail 计数；\n"
      "    -v 追加逐 BCB 的 free_bytes。\n"
      "  · HEAP：在线堆数/容量、used/total 与占比、alloc/free/fail/oom 计数；\n"
      "    -v 追加逐堆明细（idx = HCB 数组下标）。\n"
      "  · MMU：gKernelSpace 已映射字节、VM 区间数与跨度、已落地物理区间字节，\n"
      "    以及 kernel.elf 侧页表页 live 数（自 pgtable_page_alloc 起算）。\n"
      "  · VM（阶段 7）：=== VM === 段打印 MemTotal/MemFree/SwapTotal/SwapFree/\n"
      "    SwapCached/Cached/Dirty/Writeback_pages（单位 4K 页，读 vm_stat 快照；\n"
      "    MemFree 与水位同源）。\n"
      "  · 口径：先采样后打印；堆 used 是无锁快照（输出带 '~'），\n"
      "    FPA free 为原子计数快照。纯只读。" },

    { "vmstat",
      "vmstat\n"
      "  （无参数）",
      "只读打印全局累计 VM/Swap 事件（0.2.3 阶段 7，R5）：\n"
      "  · 固定 key=<4K pages> 行：pswpin / pswpout / kswapd_steal。\n"
      "  · 数据源唯一 vm_stat_snapshot_read，不扫树、不分配。" },

    { "ummu",
      "ummu stat\n"
      "ummu inode [<ino>]\n"
      "ummu peek <tid> <va> [word]\n"
      "  示例: ummu stat\n"
      "  示例: ummu inode 42\n"
      "  示例: ummu peek 1234 0x7f0000000000\n"
      "  示例: ummu peek 1234 0x7f0000000000 216",
      "只读 UMMU 宿主/页树/失败现场诊断（0.2.3 阶段 9C，SAFE，不改 ABI/锁）：\n"
      "  · stat：经 content_tree 存活链短快照（ummu_tree_registry_scan 取宿主\n"
      "    临时引用）聚合各 klass(anon/private/inode/block) 的 host 数与 chunk\n"
      "    状态计数（resident/swapped/faulting/borrowed）及 pin/borrow/map/\n"
      "    on_dma/busy 合计；随后列出 INODE 中含 swapped 页或 nlink==0 的明细。\n"
      "  · inode [ino]：只列 INODE 明细；不带 ino 时过滤条件同 stat，带 ino 时\n"
      "    精确匹配该 inode（不满足异常条件也显示；找不到打印 not found）。\n"
      "  · 明细字段：ino/mode/nlink/i_count/i_size/host.refcount/dying/\n"
      "    private_files/resident/swapped/busy/faulting/borrowed/pin/borrow/map/on_dma。\n"
      "  · peek <tid> <va> [word]（失败现场取证）：按 tid 解析用户进程（打印\n"
      "    leader/pid），只读输出该 va 的 pml4e/pdpte/pde/pte 原始十六进制项、\n"
      "    present/large/page_size/bad_table 与 user/rw/nx/pwt/pcd/accessed/dirty/\n"
      "    global 位；present 时输出 pfn/pa/frame_pa/offset/word，并经内核主窗口\n"
      "    直映射读该物理帧：w0..w7、指定 word（默认 0，范围 0..511）的 64 位值\n"
      "    与整页 FNV-1a（u64 混合）；随后输出该 VA 命中的 iv/binding/chunk 只读\n"
      "    元数据（host_off/chunk_off/order/state/flags/map_count/pin_count/\n"
      "    borrow_count/real_address；SWAPPED 时附 swap_area/swap_slot）。\n"
      "    va 必须落在用户低半区；tid 不存在 -ESRCH，非用户任务/参数非法 -EINVAL。\n"
      "    每级页表读取与物理帧读取都先经 phymem_segments RAM 段判定，越界/\n"
      "    MMIO/洞不解引用（frame_read=unavailable 或 bad_table=1）。\n"
      "    页表缺项/大页如实打印 present=0 或 large=1 并返回 0，不崩溃不 panic。\n"
      "    严格只读：不改 PTE/TLB、不做临时映射、不分配、不唤醒 kswapd。\n"
      "    仅对存活 / 已 park 或 hold 中 tid 调用（依赖 kshell 串行收尸前提，\n"
      "    不保证与并发 reap 竞争安全；与 wait/kill 相同边界）。\n"
      "  · 锁纪律：遍历/快照持 host.lock 只拷字段，打印在锁外；i_lock 与 host.lock\n"
      "    不嵌套；peek 复用 vm.lock(read) > host.lock 既有锁序与 AS 读锁。\n"
      "    查询不修改任何状态，不睡眠。" },

    { "kswapd",
      "kswapd [start|stat]\n"
      "  示例: kswapd start\n"
      "  示例: kswapd stat",
      "kswapd 运行期控制/观测（0.2.3 阶段 7）：\n"
      "  · start：幂等拉起架构无关 kswapd 内核线程（creat_kthread）；\n"
      "    kshell `swapon` 成功后也会自动调用。\n"
      "  · stat（或省略参数）：只读打印 running/wakeups/rounds/batches/\n"
      "    host_calls/reclaimed_pages/empty_skips 与 low/high/total_pages。\n"
      "  · kswapd 低水位唤醒、高水位停、无压力不调用 mem_wiring。" },

    // ── PCIe ECAM 诊断（pcie_kshell_commands.cpp）──
    { "lspci",
      "lspci [-n] [-s <BDF>] [-f raw|parse|both[:len]] [-v|-vv|-vvv] [-B]\n"
      "  示例: lspci\n"
      "  示例: lspci -s 00:06.0 -f parse -vv\n"
      "  示例: lspci -s 00:06.0 -f both:4096\n"
      "  示例: lspci -s 00:06.0 -f raw:64",
      "只读遍历 ACPI MCFG 映射的 ECAM，打印 PCI 功能；不触发 NVMe 注册回调。\n"
      "  · 默认：一行一台功能（BDF / class / vendor:device / header type）。\n"
      "  · -s：过滤。接受 [seg:]bus:dev.func、[seg:]bus:dev、[seg:]bus:。\n"
      "  · -f raw[:len]：ECAM 原始十六进制；len 为十进制（也可写 0x..），\n"
      "    范围 4..4096 且 4 对齐，默认 256（例：raw:64 = 64 字节）。\n"
      "  · -f parse：把 256B 快照按 PCIe/base.h 结构体逐字段解码；-v 只看头字段，\n"
      "    -vv 加 PM/MSI/MSI-X/PCIe 标准能力，-vvv 再加 0x100+ 扩展能力（AER/DSN/ACS/SR-IOV）。\n"
      "  · -f both[:len]：先解析、后原始。raw/both 要求 -s 精确到 dev.func。\n"
      "  · -B：BAR 大小探测（写全 1 读掩码再恢复），会临时关闭 Command.MEM/IO 解码，\n"
      "    属破坏性操作，需二次确认；同样要求 -s 精确到 dev.func。\n"
      "  · 所有读取走 32 位 MMIO（ECAM 只保证 32 位访问）。" },

    // ── NVMe 控制器诊断（nvme_kshell_commands.cpp）──
    { "nvme",
      "nvme list\n"
      "nvme regs [idx]\n"
      "nvme regs [idx] raw <off_dword> <count>\n"
      "nvme online   <all|idx|[seg:]bus:dev.func>\n"
      "nvme offline  <all|idx|[seg:]bus:dev.func>\n"
      "nvme shutdown <all|idx|[seg:]bus:dev.func>\n"
      "nvme pin <idx>\n"
      "nvme unpin <idx>\n"
      "  示例: nvme list\n"
      "  示例: nvme regs 0\n"
      "  示例: nvme regs 0 raw 0 8\n"
      "  示例: nvme offline 3\n"
      "  示例: nvme online 00:05.0",
      "list/regs 只读；online/offline/shutdown 是生命周期操作（契约见\n"
      "Docs/Drivers/NVMe/ctrl_lifecycle_draft.md）。\n"
      "  · list：每台控制器的 BDF、软件状态（UNINIT/ENABLING/READY/OFFLINING/\n"
      "    SHUTTING_DOWN/SHUTDOWN）、sq/cq 数、namespace 数、BAR0 物理/虚拟地址、\n"
      "    Identify 得到的 vid:did/cntlid/model/serial，以及每个 gendisk 的名字与容量。\n"
      "  · regs：按 NVMe::head_regs_t（BAR0 0x0000-0x0FFF）解码 CAP/VS/INTMS/INTMC/\n"
      "    CC/CSTS/AQA/ASQ/ACQ/CMBLOC/CMBSZ/NSSD/CRTO，并打印软件侧队列计数与\n"
      "    shutdown 预算。\n"
      "  · regs raw：从 dword 偏移 off 起扫描 count 个 32 位寄存器（off<1024、\n"
      "    count<=256）。\n"
      "  · offline：READY → UNINIT。不写 SHN，排空/删队列/Controller Reset（EN=0 与\n"
      "    SHN=0 同笔）后释放 admin ring/buffer、sqs/cqs、gendisks、prp_table，\n"
      "    清 PCI BusMaster 并解除 BAR 映射；之后可再 online。会拆掉块设备，需确认。\n"
      "    注意：排空仍用 delete_io_sq 的逐槽 500ms 兜底（inflight 计数器尚未落地），\n"
      "    有在飞 I/O 时命令可能明显变慢，不是 5s 硬上限。\n"
      "  · shutdown：READY → SHUTDOWN。写 CC.SHN=01b，等 CSTS.SHST=10b && ST=0，\n"
      "    主机资源（ring/BAR/MSI-X）保留；kernel.elf 内是终态，不能再 online。需确认。\n"
      "  · online：UNINIT → device_init → READY（重建队列/namespace/BAR）。\n"
      "    READY 幂等 NOOP；SHUTDOWN 拒绝（跨映像复活归 panic.elf / 重启）。\n"
      "  · pin/unpin：诊断桩，模拟「有 FS 挂载钉住本控制器」。pin 成功后\n"
      "    offline/shutdown 会被拒绝（-EBUSY），直到 unpin；\n"
      "    与未来 rfs_trimmed 挂载共用同一本 fs_pin_count 账。\n"
      "  · idx 缺省为 0。OFFLINING/SHUTTING_DOWN 允许读，但会先提示瞬态。\n"
      "  · BAR0 未映射（head_regs 为空或 bar_intervals[0].vpn==0）时拒绝读寄存器；\n"
      "    offline 之后要看硬件状态请用 lspci（ECAM 不依赖 BAR 映射）。" },

    // ── i8042 键盘（i8042_kshell_v2.cpp）──
    { "i8042regs",
      "i8042regs\n"
      "  （无参数）",
      "读 i8042 控制器寄存器，用于验证初始化结果：\n"
      "  · STATUS(0x64)：逐位打印 OBF/IBF/SYS/A2/INH/TOUT/ERR/PERR。\n"
      "  · 经命令 0x20 读 CTR 控制字节，逐位打印 KBIE/MIE/SYS/ZERO/KBDDIS/AUXDIS/XLATE/RES；\n"
      "    读超时（约 20 万次轮询仍未就绪）则打印 'CTR read FAILED'。\n"
      "  · 末尾附 present=<i8042_present>。仅读，无写。" },

    { "kbdstatus",
      "kbdstatus\n"
      "  （无参数）",
      "打印键盘子系统计数器快照：present、已发布事件数、事件环溢出数、解析错误数、生成事件数、\n"
      "  LED 成功/失败次数，以及当前 LED 掩码（i8042_led_current）。\n"
      "  · 代码忽略任何参数（旧文档里的 brief/normal/full 并不存在）。纯只读。" },

    { "kbdmon",
      "kbdmon [count]\n"
      "  示例: kbdmon 32",
      "打印最近 count 条按键事件（默认 16，从发布序号尾部回溯）。\n"
      "  每条：序号 #s、key=扫描码、动作(MAKE/BREAK/REPEAT)、flags、mod 修饰键位。\n"
      "  · count 非数字则用默认 16；大于已发布事件数时从 0 起算。读取失败的序号会被跳过。纯只读。" },

    { "kbdled",
      "kbdled                          # 查看当前 LED 掩码 + 用法\n"
      "kbdled <0..7>                   # 直接下发 3 位 LED 掩码\n"
      "kbdled <caps|num|scroll> <on|off|toggle>\n"
      "  示例: kbdled caps toggle",
      "请求/设置键盘 LED。当前掩码由最新按键事件的修饰键推导（scroll→bit0、num→bit1、caps→bit2）。\n"
      "  · 无参数：只打印当前掩码与用法，不下发。\n"
      "  · 单参数 0~7：先 i8042_request_led，再同步 i8042_set_leds(掩码)。\n"
      "  · 三参数：按 caps/num/scroll 定位位，on 置位/off 清位/toggle 翻转，随后下发。\n"
      "  · 错误：led 键非 caps/num/scroll → 'unknown led key'；动作非 on/off/toggle → 'expected on/off/toggle'。\n"
      "  · 仅动键盘灯，无系统副作用。" },

    { "kbdinject",
      "kbdinject <scancode 0x00..0xFF>   # 例: kbdinject 0x1e   ('a' make)",
      "在 guest 内合成一个键盘扫描码并触发**真 IRQ1**（i8042 第 2 跳 CI 注入器）。\n"
      "  · 实现：outb 0xD2 → 0x64（QEMU 控制器命令 WRITE_OBUF，挂起 write_cmd），\n"
      "    紧接着 outb <scancode> → 0x60（字节入输出缓冲 → ps2_raise_irq → IRQ1）。\n"
      "  · 两写必须是同一条命令：分两条 kshell 命令会跨 magic-port STOP 窗口，实测偶发\n"
      "    挂起被抹掉（evt_pub 恒 0）。\n"
      "  · 回读 STATUS(0x64) 打印 OBF，仅作在环证据——IRQ handler 可能已抢先取走。\n"
      "  · 0x1E='a' make、0x9E='a' break、0x30='b' make。纯测试，无系统副作用。" },

    // ── x86 架构诊断（x86_kshell_commands.cpp）──
    { "cpuid",
      "cpuid <leaf> [subleaf]\n"
      "  示例: cpuid 0            # 取厂商串\n"
      "  示例: cpuid 0x80000002   # 取品牌串",
      "执行 CPUID(leaf, subleaf)（subleaf 默认 0）并打印 eax/ebx/ecx/edx 原始值。\n"
      "  · leaf/subleaf 解析失败即拒绝；数值超 32 位会被截断为 uint32。\n"
      "  · 附解码：leaf==0 打印 Vendor 串；leaf==1 打印 Stepping/Model/Family/ExtModel/ExtFamily；\n"
      "    leaf 0x80000002~0x80000004 分三次拼 Brand 串（读到 0x80000004 时打印）。纯只读。" },

    { "cpuinfo",
      "cpuinfo\n"
      "  （无参数）",
      "汇总 CPU 信息（一次读多个 CPUID 叶）：Vendor、Brand、Family/Model/Stepping、\n"
      "  逻辑 CPU 数、基础特性（TSC/CMOV/MMX/SSE 系列/AVX/FMA/RDRAND 等）、\n"
      "  扩展特性（VMX/x2APIC/AVX2/AVX512F），以及 APIC ID（query_apicid）。纯只读，无参数。" },

    { "rdmsr",
      "rdmsr <msr_addr>\n"
      "  示例: rdmsr 0x1B      # IA32_APIC_BASE",
      "读取 MSR（地址须 <=0xFFFFFFFF，否则拒绝），打印原始 64 位值。\n"
      "  · 常见 MSR 位域解码：0x1B（IA32_APIC_BASE）打印 BSP/x2APIC/xAPIC/Base；\n"
      "    0x3A（IA32_FEATURE_CONTROL）打印 Lock/VMXON/VMXSMX；0x3B（IA32_TSC_ADJUST）打印调整值。\n"
      "  · 危险：读**未实现**的 MSR 会触发 #GP，而内核没有 exception table，\n"
      "    这条 #GP 直接进 panic（2026-12-07 LpVice 实机：`rdmsr 0x60` 就是这么\n"
      "    打崩整机的）。因此本命令标 DANGEROUS、需要二次确认。\n"
      "  · 0x60 不是 IA32_POWER_CTL（那是 0x1FC），而是 LBR CORE_TO 区间，\n"
      "    只有 PMU/LBR 能力的型号才实现 —— 典型的地雷号。" },

    { "wrmsr",
      "wrmsr <msr_addr> <value>\n"
      "  示例: wrmsr 0x1B 0xfee00900",
      "写 MSR（地址须 <=0xFFFFFFFF）。写入前先 rdmsr 取旧值，写入后打印 old/new。\n"
      "  · 危险点：直接改写任意 MSR，可能改 APIC/定时器/电源等关键寄存器；写只读或不存在的 MSR 触发 #GP。\n"
      "  · 注意：注册表里本命令 2026-12-07 起标 DANGEROUS 并要求二次确认\n"
      "    （同 rdmsr 的 #GP 理由，且写坏关键 MSR 连转储都不一定有）。" },

    { "rdtsc",
      "rdtsc\n"
      "  （无参数）",
      "读时间戳计数器（TSC），打印十进制与十六进制。\n"
      "  · 若 is_tsc_reliable 且 tsc_fs_per_cycle>0，附带粗略「约 N ns since boot」与频率；\n"
      "    否则提示 TSC 不可靠或频率未知。纯只读。" },

    { "hpet",
      "hpet\n"
      "  （无参数）",
      "查询 HPET：打印当前时间戳（微秒与毫秒）。\n"
      "  · 若 readonly_timer==nullptr（HPET 不可用）则打印 'HPET not available'。纯只读。" },

    { "date",
      "date\n"
      "  （无参数）",
      "查询宏观墙钟，一行给三个量：\n"
      "  · epoch=  Unix 纪元秒（UTC），**跨机可比** —— 与另一台机器的 date +%s 直接对表；\n"
      "  · utc=    人读日历年月日时分秒（便于肉眼核对）；\n"
      "  · mono_us= 单调微秒，与本日志行首 [ts] 前缀**同一个钟**（now_ts_us）。\n"
      "  换算：日志里某行 ts 对应的墙钟 ≈ epoch - (mono_us - ts)/1e6。\n"
      "  · epoch 按 UTC 算（macro_tm_to_epoch_sec 不加时区偏移），前提是 CMOS 存 UTC；\n"
      "    若某台机器 CMOS 存本地时间，epoch 会整体偏移一个时区 —— 首次上机务必\n"
      "    与对端 date +%s 对表，对不上即此假设不成立。\n"
      "  · 精度只有秒级（CMOS 粒度，rtc_read_time 不填毫秒）；首读 millisecond 恒 0。\n"
      "  · RTC 读失败时 year<1970，只打 mono_us 并报错，**不**把 1970-01-01 当合法时间。\n"
      "  · 用途：给 kshell 脚本的每一轮打时间锚，让 SUT 与 tester 两侧日志能对齐。\n"
      "  纯只读。" },

    { "inb",
      "inb <port> [count]\n"
      "  示例: inb 0x64        # 读一个字节\n"
      "  示例: inb 0x60 8      # 连续读 8 个字节",
      "读端口 port 起连续 count 个字节（count 默认 1，上限 256，超出按 256 截断）。\n"
      "  · port 须 <=0xFFFF；可打印 ASCII 会附单引号原字符，否则只显示 0xNN。\n"
      "  · 一次最多读 256 字节（同一行拼接，超过缓冲自动截断）。\n"
      "  · 副作用：读未知 IO 口可能有硬件副作用（如读清状态位）。" },

    { "inw",
      "inw <port>\n"
      "  示例: inw 0x64",
      "读 16 位 IO 端口（port 须 <=0xFFFF），打印十六进制值。读某些端口有硬件副作用。" },

    { "inl",
      "inl <port>\n"
      "  示例: inl 0xCF8",
      "读 32 位 IO 端口（port 须 <=0xFFFF），打印十六进制值。读某些端口有硬件副作用。" },

    { "outb",
      "outb <port> <value>\n"
      "  示例: outb 0x64 0xFF",
      "向 8 位 IO 端口写 value。port 须 <=0xFFFF、value 须 <=0xFF，否则拒绝。\n"
      "  · 危险点：直接写硬件寄存器，错误端口/值可能导致设备异常；注册为 SAFE 且不确认。" },

    { "outw",
      "outw <port> <value>\n"
      "  示例: outw 0x3F8 0x1234",
      "向 16 位 IO 端口写 value。port 须 <=0xFFFF、value 须 <=0xFFFF，否则拒绝。危险点同 outb。" },

    { "outl",
      "outl <port> <value>\n"
      "  示例: outl 0xCF8 0x80000000",
      "向 32 位 IO 端口写 value。port 须 <=0xFFFF、value 须 <=0xFFFFFFFF，否则拒绝。危险点同 outb。" },

    { "apic",
      "apic\n"
      "  （无参数）",
      "打印 APIC 状态：模式（x2APIC/xAPIC）与 APIC ID。\n"
      "  · x2APIC 模式经 MSR 读 Version、SVR（附 [ENABLED]）、TPR 及 LVT Timer/Error/LINT0/LINT1。\n"
      "  · xAPIC 模式只提示 'use rdmsr 0x1B for xAPIC base'。纯只读。" },

    { "cr",
      "cr <0|2|3|4>\n"
      "  示例: cr 0        # CR0\n"
      "  示例: cr 3        # CR3（页表基址）",
      "读控制寄存器并解码：\n"
      "  · CR0：PE/MP/EM/TS/ET/NE 与 WP/AM/NW/CD/PG。\n"
      "  · CR2：页故障线性地址。\n"
      "  · CR3：页表基址（PML4 物理基址，低 12 位屏蔽）。\n"
      "  · CR4：VME/PVI/TSD/DE/PSE/PAE、MCE/PGE/PCE/OSFXSR/OSXMMEXCPT、SMEP/SMAP/PKE。\n"
      "  · 其它编号打印 'CRn not supported (use 0/2/3/4)'。纯只读。" },

    // ── 中断递送框架（interrupt_kshell_commands.cpp）──
    { "s_int_spec",
      "s_int_spec [--processor_id <id>] [vec]\n"
      "  示例: s_int_spec                    # 全局软中断表 + 所有处理器计数\n"
      "  示例: s_int_spec --processor_id 0   # 只打印处理器 0 的软中断计数\n"
      "  示例: s_int_spec 0x80               # 查向量 0x80（函数 + 所有处理器计数）",
      "查询软中断函数表 soft_interrupt_functions[256] 与每核软中断递送计数 soft_interrupt_count[256]。\n"
      "  · 函数表全局唯一；计数器在 gs_complex_t 中按处理器独立，命中软中断入口时自增。\n"
      "  · 不带 vec：打印全局函数表（向量 32~255 非空项），再逐个打印每个处理器的计数（默认全部处理器）。\n"
      "  · 带 vec（0~255）：打印该向量登记的函数地址与符号名，以及该向量的每核计数。\n"
      "  · --processor_id <id>：id 须 < logical_processor_count，否则报 'invalid processor_id (0-N)'；只打印该核计数。\n"
      "  · vec 解析失败或 >255 报 'invalid vector (0-255)'。纯只读。" },

    { "out_int_count",
      "out_int_count [proc_id] [vec]\n"
      "  示例: out_int_count        # 所有处理器 32~255 的函数表项与递送计数\n"
      "  示例: out_int_count 0 0x20 # 处理器 0 的向量 0x20 函数与计数",
      "查询每核硬件中断函数表 tokens[256] 与递送计数 out_interrupt_count[256]（原 out_int_spec 已合并）。\n"
      "  · 递送计数在公共 demux 点自增，含 IPI/spurious，不含 int N 软中断。\n"
      "  · 不带参数：遍历所有处理器，打印向量 32~255 中计数非零或已登记函数的项。\n"
      "  · 带 proc_id：须 < logical_processor_count，否则报 'invalid processor_id (0-N)'；只打印该核。\n"
      "  · 带 proc_id + vec：打印该核该向量的函数地址、符号名与计数（vec>255 报错）。\n"
      "  · 与 excstat（架构异常 0..31）独立；excstat reset 不清这张表。纯只读。" },

    { "x2apic_map",
      "x2apic_map\n"
      "  示例: x2apic_map    # 打印所有 processor_id -> x2apic_id",
      "只读打印每个逻辑处理器的 processor_id 到 x2APIC ID 的映射关系。\n"
      "  · 数据取自各核 gs_complex_t::slots[PROCESSOR_ID_GS_INDEX]（高 32 位为 x2APIC ID）。\n"
      "  · 逐核输出一行：processor_id / x2apic_id（十进制与十六进制）。" },

    // ── RavenFS 测试脚手架（fs/rfs_kshell）──
    { "rfs_trimmed",
      "rfs_trimmed list\n"
      "rfs_trimmed vol\n"
      "rfs_trimmed mount <gendisk>|<gendisk>p<N> [as X:]\n"
      "rfs_trimmed mount_uuid <uuid> [as X:]   # S1 diagnostic\n"
      "rfs_trimmed umount <X:> [--force]\n"
      "rfs_trimmed open <X:path>          # 不存在则创建 REGULAR\n"
      "rfs_trimmed close <h>\n"
      "rfs_trimmed handles\n"
      "rfs_trimmed stat <h>\n"
      "rfs_trimmed read <h> <len>\n"
      "rfs_trimmed pread <h> <off> <len>\n"
      "rfs_trimmed write <h> <len> [byte]\n"
      "rfs_trimmed pwrite <h> <off> <len> [byte]\n"
      "rfs_trimmed seek <h> <off> [set|cur|end]\n"
      "rfs_trimmed trunc <h> <size>\n"
      "rfs_trimmed punch <h> <off> <len>\n"
      "rfs_trimmed mkdir <X:path>\n"
      "rfs_trimmed sync <X:>\n"
      "rfs_trimmed dump <X:>              # 独立线程整卷转储，立即返回\n"
      "rfs_trimmed dump stats | log | stop\n"
      "  示例: rfs_trimmed mount nvme4n1\n"
      "  示例: rfs_trimmed open A:/m2.txt\n"
      "  示例: rfs_trimmed write 1025 4096 0x5A\n"
      "  示例: rfs_trimmed read 1025 4096\n"
      "  示例: rfs_trimmed stat 1025\n"
      "  示例: rfs_trimmed dump D:",
      "RavenFS 裁剪版核心的 kshell 测试脚手架（M2：句柄 + 读写动词）。\n"
      "  · 选择器只有两种拼法：<gendisk>（整盘）或 <gendisk>p<N>（GPT 第 N 项，N 从 1 起）；\n"
      "    不接受 :N 别名、不接受只给 p1，非法即 bad_device_spec。\n"
      "  · mount_uuid 是给日志层铺路的 S1 诊断动词：按 RavenFS volume UUID 枚举窗口并挂载，\n"
      "    命中后走与 mount 完全相同的挂载顺序；无命中报 no_such_uuid。\n"
      "  · 盘符 A:–Z: 是【本命令】自己的 26 个命名空间；不给 as 取最小空闲字母；\n"
      "    最多同时挂 4 个卷。\n"
      "  · 文件句柄是一个十进制 u64：handle = (generation << 10) | slot，slot 0–1023；\n"
      "    所有盘符共用 1024 槽（命令级配额，不扩容）。槽复用换代次，旧句柄报 stale_handle。\n"
      "  · open 语义 = RavenFS entity.open：存在则打开，不存在则在父目录创建 REGULAR\n"
      "    （root:root / 0744）；父目录必须已存在。同一 inode 重复 open 报 rc_BUSY。\n"
      "  · 路径是卷内绝对路径（必须以 '/' 开头），原样交给 FS；命令层不拼盘符、不做 VFS。\n"
      "  · 单次 read/pread/write/pwrite 的 len ≤ 64 KiB（静态 BSS 缓冲），超出报 too_large；\n"
      "    read/pread 的 hexdump 只打印前 4 KiB，完整内容用 write + read 回读比对。\n"
      "  · write/pwrite 的内容是确定性图案：默认 0x5A，可给 [byte]（1..255）换值。\n"
      "  · stat 的 size 由 lseek(cur)→lseek(end)→lseek(set) 换算，结束时游标还原。\n"
      "  · umount 有打开句柄会拒绝并列出句柄（handles_open）；--force 先 close 全部句柄再卸载。\n"
      "  · 卷可能被外部消费者（当前只有 kshell_log）持租约：此时 umount 普通/--force 都报\n"
      "    volume_held；被钉住的句柄 close 报 handle_held。vol / handles 输出带 hold= 字段。\n"
      "  · 控制器掉线后卷置 dead，动词一律报 dead_volume，只允许 umount --force 清场。\n"
      "  · dump <X:> 在独立 kthread 里写整机 DRAM（卷根 runtime_dump_<salt>.core），\n"
      "    启动前查可分配空闲块（不够 no_space，不建文件）；目标卷命中日志卷 UUID 直接拒绝。\n"
      "    dump 期间本卷 volume_busy（其它动词一律拒绝），日志卷零写（drain 推迟到收尸后）；\n"
      "    dump stats 看进度/NVMe 账，dump log 把线程私有环吐进 kshell 日志，dump stop 收尸。\n"
      "  · 需二次确认（CI 回 yes）：mount / umount / open / write / pwrite / trunc / punch；\n"
      "    dump 不弹确认（文件名带盐、空间闸门在 open 之前；一条命令即触发）；\n"
      "    list / vol / close / handles / stat / read / pread / seek / mkdir / sync 不需要。" },

    // ── 0.2.3 阶段 4：swapon / swapstat（bdev_kshell_commands.cpp）──
    { "swapon",
      "swapon <path>\n"
      "  示例: swapon /dev/nvme0n1p3",
      "按 VFS 路径启用一个 Linux 兼容 swap 分区（最小运行期入口，不自动回收）。\n"
      "  · 路径解析后 S_IFBLK 节点按 i_rdev 重定向到共享 bdev inode，由 bdev\n"
      "    inode 的 swapon 回调只读校验分区首 4096B：必须为 Linux swap\n"
      "    （\"SWAPSPACE2\" @4086、version==1 @1024、last_page 合理）；RavenFS v2.0 /\n"
      "    ext / ntfs / btrfs 等任何非 swap FS 与 tmpfs 普通文件一律拒绝。\n"
      "  · 成功后构造单 interval 链表调用 swap_storage_t::swapon：写/校验槽 0 的\n"
      "    8B 引擎头（位于 Linux bootbits 0..7，不碰 Linux 头字段）、分配 area_id、\n"
      "    向 global_swap_storages 发布并登记 gendisk 区间 claim；重叠/资源失败\n"
      "    整体回滚（-EBUSY/-EEXIST/-ENOMEM/-EIO/-EINVAL）。\n"
      "  · 只做启用，不启动自动换出/换入（kswapd 由命令层惰性拉起）。\n"
      "  · 失败返回负 errno（-ENOENT/-ENODEV/-EINVAL/-EOPNOTSUPP/-EBUSY/-EEXIST 等）。" },

    { "swapoff",
      "swapoff <path>\n"
      "  示例: swapoff /dev/nvme0n1p3",
      "按 VFS 路径停用一个 Linux 兼容 swap 分区（0.2.3 运行期入口）。\n"
      "  · 路径解析后 S_IFBLK 节点按 i_rdev 重定向到共享 bdev inode，由 bdev\n"
      "    inode 的 swapoff 回调定位该窗口已启用的 storage；校验 flags==0、\n"
      "    entry/disk/whole/LBS/capacity 后调用 swap_storage_t::swapoff 全量排干并\n"
      "    换入所有已换出页，成功后摘全局表/注销 gendisk claim/释放 storage。\n"
      "  · 成功输出 \"swapoff: <path>: disabled\"；失败输出 errno_name 并返回负\n"
      "    errno（-EINVAL 未启用/参数非法、-ENODEV 未登记、-EOPNOTSUPP 非块设备、\n"
      "    -EBUSY 并发 swapoff 或在途、-ENOMEM/-EIO 引擎回滚后可重试）。\n"
      "  · 失败保留原 storage，可重试；不停止 kswapd（无 active storage 时不再\n"
      "    唤醒）；保留分区上的 Linux swap 头，不做 TRIM/清零。" },

    { "swapstat",
      "swapstat\n"
      "  （无参数）",
      "只读打印 active swap storage 状态（0.2.3 阶段 4 最小观测）。\n"
      "  · 无 active storage：打印 active=0。\n"
      "  · 有 active：逐 area 打印\n"
      "    area_id=<n> active=1 total_slots=<n> free_slots=<n> swapped_chunks=<n>\n"
      "    swap_in_pages=<n> swap_out_pages=<n>（读取 global_swap_storages 指针快照，\n"
      "    再逐个 storage.lock 快照字段；不嵌套锁、不分配）。\n"
      "  · 全局累计 pswpin/pswpout/kswapd_steal 见 vmstat；槽/位图/计数对账见 swapcheck。" },

    { "swapcheck",
      "swapcheck\n"
      "  （无参数）",
      "只读对账检查（0.2.3 阶段 7）：\n"
      "  · 逐 active storage 核对 BCB 位图 btree_validation、free_slots_ 与位图\n"
      "    free_count 折算、in_storage_chunks_ <= 已用槽、inflight/io_pool 位图；\n"
      "  · 汇总与 vm_stat 对账 SwapTotal/SwapFree（精确相等）及 pswpin/pswpout；\n"
      "  · 输出 ok=1/0 与各字段，失败返回 -EIO 供脚本判红。" },

    // ── 0.2.3 阶段5：swaptest（src/tests/swap_runtime_test.cpp）──
    { "swaptest",
      "swaptest\n"
      "  （无参数）",
      "运行期阶段5自检（RAM gendisk 隔离夹具，不写真实磁盘）：\n"
      "  · 单岛 pure_mem 未映射 + 映射页（真实 AS/PTE/TLB）unmap-first\n"
      "    换出→换入校验和一致，映射页回收后 PTE 不在、重 fault 重装；\n"
      "  · 无 active storage 时用碎片化多 interval swap 夹具（故意切碎打乱\n"
      "    的 RAM gendisk 区间）自建 storage；有 active storage 则复用；\n"
      "  · bdev 窗口 clean drop / dirty sync+drop，重读背衬数据一致；\n"
      "  · 阶段6：多 AS 同页 unmap-first/换入轮次 + 共享 tmpfs 页多 AS/双\n"
      "    kthread island 并发换入（单 latch/page_wait 唤醒）多轮；\n"
      "  · 成功打印 SWAP_RUNTIME_ALL_OK；失败返回负 errno。" },

    { "kswapdtest",
      "kswapdtest\n"
      "  （无参数）",
      "运行期阶段 7 低压力回收自检（RAM gendisk 碎片化多 interval 夹具）：\n"
      "  · 惰性启动 kswapd，保存水位并把 low/high 调到当前 free 附近；\n"
      "  · 无压力窗口确认 kswapd 不调用 mem_wiring；两次 FPA alloc 触发低水位\n"
      "    唤醒 → 等待 free>=high（有界超时）并核对 wakeups/reclaimed/\n"
      "    kswapd_steal/pswpout；\n"
      "  · 校验 8 页数据（被换出页触发真实被动换入并验证 pswpin），清理时换回\n"
      "    临时 storage 全部 SWAPPED 页后 swapoff；成功打印 KSWAPD_LOW_PRESSURE_OK\n"
      "    与 SWAPTEST_KSWAPD_OK。" },

    { "swapstress",
      "swapstress\n"
      "  （无参数）",
      "运行期阶段 8 硬化/压力自检（RAM gendisk 碎片化多 interval 夹具）：\n"
      "  · 混合压力 3 轮：anon + tmpfs + bdev(clean/dirty) 同存并回收，\n"
      "    换出/重读校验和一致，计数器与 swap_global_reconcile 对账；\n"
      "  · swap 槽耗尽边界：49 槽用尽后剩余页保持 RESIDENT、无半换出、\n"
      "    计数零漂移，换入还槽后回收恢复；\n"
      "  · 被借用源页最后回收：撤 alias PTE/TLB、无悬空、校验和一致；\n"
      "  · 共享 tmpfs 多岛并发换入 + teardown 并发 3 轮；\n"
      "  · 多核并发读写 vs 持续换出/换入（不丢写、数据一致、无死锁）；\n"
      "  · 成功打印 SWAPSTRESS_*_OK / SWAPSTRESS_ALL_OK；失败返回负 errno。" },

    // ── kshell 日志卷（rfs_log_kshell.cpp）──
    { "log",
      "log status\n"
      "log mount\n"
      "  示例: log status\n"
      "  示例: log mount",
      "kshell 日志卷控制（M2：状态机 + 卷租约；文件 / 环落盘属 M3）。\n"
      "  · 配置键 kshell_log.target_uuid（/boot.cfg.blob，单键）：存在且 get_uuid 成功 = 启用；\n"
      "    缺失 / 空 / 非法 / blob 校验失败 = DISABLED（status 里给 reason 与 blob 状态）。\n"
      "  · 启动时自动探测一次（失败只落状态，不阻塞 kshell）；此后只有 log mount 能重试。\n"
      "  · 三 UUID 守卫：目标 UUID 等于 init.leave_with_log.target_partition_uuid 或\n"
      "    panic.dump.target_volume_uuid 任一 → REFUSED_SHARED_VOLUME（本 boot 终态，\n"
      "    零设备 I/O、零写入、log mount 重试也不放行）。\n"
      "  · 状态：DISABLED / NO_DEVICE / REFUSED_SHARED_VOLUME / MOUNT_FAILED / READY。\n"
      "    READY = 卷已按 UUID 挂载 + /sparrowOS_logs/ 就绪（失败退卷根并标 fallback）+\n"
      "    卷租约已取（hold=kshell_log）。\n"
      "  · 不提供 log umount：卷租约持有期间 rfs_trimmed umount 一律 volume_held；\n"
      "    卸载只发生在 reset 收尾（后续里程碑）。\n"
      "  · log status 在任何状态都可用；log mount 只读探测 + 正常挂载，不改写其他卷。" },

};

constexpr unsigned HELP_TEXT_COUNT = sizeof(g_help_texts) / sizeof(g_help_texts[0]);

}  // namespace

const kshell_v2_help_t* kshell_v2_help_lookup(const char* name)
{
    if (name == nullptr) return nullptr;
    for (unsigned i = 0; i < HELP_TEXT_COUNT; ++i)
        if (strcmp_in_kernel(g_help_texts[i].name, name) == 0)
            return &g_help_texts[i];
    return nullptr;
}

const kshell_v2_help_t* kshell_v2_help_table(unsigned* count)
{
    if (count) *count = HELP_TEXT_COUNT;
    return g_help_texts;
}
