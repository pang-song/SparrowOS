/*
 * userland/0.1/apps/ummap_kill/main.cpp —— mmap 负例 kill 多模式入口
 *
 * 历史：这些负例原先各自一个独立 app / 可执行文件；它们骨架相同，仅
 * 构造的映射/截断场景不同，且都依赖“独立进程被 #PF 斩杀”来判绿。
 * 现合并为单一二进制，按 argv[1] 选择场景（kshell `run` 传参）：
 *
 *   trunc               ummap_trunc_kill（MAP_PRIVATE 截断后访问未播种页）
 *   eof                 ummap_eof_kill（MAP_PRIVATE 越 EOF 整页）
 *   shared_eof          ummap_shared_eof_kill（MAP_SHARED 越 EOF 整页）
 *   shared_offset       ummap_shared_offset_kill（offset >= i_size）
 *   shared_trunc_reuse  ummap_shared_trunc_reuse_kill（截断后 FPA 帧复用）
 *   cow_trunc           ummap_cow_trunc_kill（只读借用页被源截断）
 *   mt_trunc            ummap_mt_trunc_kill（跨核 truncate 旧 VA）
 *   mt_mprotect         ummap_mt_mprotect_kill（跨核 mprotect RW→R 后远端写）
 *   mt_munmap           ummap_mt_munmap_kill（跨核 munmap 后远端访问）
 *
 * 每个场景仍须以独立进程运行（kill 类终点是进程被 #PF 斩杀，进程内无法
 * 继续）。本文件只做分发；场景实现见 cases/*.cpp。
 */

#include "user_runtime.h"

void ummap_kill_trunc();
void ummap_kill_eof();
void ummap_kill_shared_eof();
void ummap_kill_shared_offset();
void ummap_kill_shared_trunc_reuse();
void ummap_kill_cow_trunc();
void ummap_kill_mt_trunc();
void ummap_kill_mt_mprotect();
void ummap_kill_mt_munmap();

namespace {

bool str_eq(const char* a, const char* b)
{
    while (*a != '\0' && *b != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

[[noreturn]] void usage_fail()
{
    static const char kMsg[] =
        "UMMAP_KILL_FAIL usage: expected one of trunc|eof|shared_eof|"
        "shared_offset|shared_trunc_reuse|cow_trunc|mt_trunc|mt_mprotect|"
        "mt_munmap\n";
    (void)user_write(1, kMsg, sizeof(kMsg) - 1);
    user_exit(2);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) usage_fail();
    const char* c = argv[1];
    if (str_eq(c, "trunc")) ummap_kill_trunc();
    if (str_eq(c, "eof")) ummap_kill_eof();
    if (str_eq(c, "shared_eof")) ummap_kill_shared_eof();
    if (str_eq(c, "shared_offset")) ummap_kill_shared_offset();
    if (str_eq(c, "shared_trunc_reuse")) ummap_kill_shared_trunc_reuse();
    if (str_eq(c, "cow_trunc")) ummap_kill_cow_trunc();
    if (str_eq(c, "mt_trunc")) ummap_kill_mt_trunc();
    if (str_eq(c, "mt_mprotect")) ummap_kill_mt_mprotect();
    if (str_eq(c, "mt_munmap")) ummap_kill_mt_munmap();
    usage_fail();
}
