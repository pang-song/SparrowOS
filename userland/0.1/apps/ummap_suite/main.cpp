/*
 * userland/0.1/apps/ummap_suite/main.cpp —— 文件背衬 mmap 非 kill 验收多模式入口
 *
 * 历史：S1~S4 收口矩阵各自一个独立 app；它们共享同一套“用户态主通过
 * 程序、打印 *_OK 后 exit 0”骨架，现合并为单一二进制，按 argv[1] 选择：
 *
 *   file            ummap_file（MAP_PRIVATE/MAP_SHARED 非 kill 主通过全项）
 *   private_borrow  ummap_private_borrow（S3a 只读借用罩 + excstat 观测）
 *   cow_smoke       ummap_cow_smoke（S3b 写时 CoW 主通过）
 *   s4_smoke        ummap_s4_smoke（S4 mprotect/punch/多 VMA/partial/计数）
 *   s4_exit         ummap_s4_exit（保留映射直接退出，进程收尸释放）
 *   shared_premap   ummap_shared_premap（S1 提前映射 + excstat 观测）
 *
 * 仍由脚本逐条独立 uexec 调用（excstat 观测要求每次只跑一个场景）。
 */

#include "user_runtime.h"

void ummap_suite_file();
void ummap_suite_private_borrow();
void ummap_suite_cow_smoke();
void ummap_suite_s4_smoke();
void ummap_suite_s4_exit();
void ummap_suite_shared_premap();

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
        "UMMAP_SUITE_FAIL usage: expected one of file|private_borrow|"
        "cow_smoke|s4_smoke|s4_exit|shared_premap\n";
    (void)user_write(1, kMsg, sizeof(kMsg) - 1);
    user_exit(2);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) usage_fail();
    const char* c = argv[1];
    if (str_eq(c, "file")) ummap_suite_file();
    if (str_eq(c, "private_borrow")) ummap_suite_private_borrow();
    if (str_eq(c, "cow_smoke")) ummap_suite_cow_smoke();
    if (str_eq(c, "s4_smoke")) ummap_suite_s4_smoke();
    if (str_eq(c, "s4_exit")) ummap_suite_s4_exit();
    if (str_eq(c, "shared_premap")) ummap_suite_shared_premap();
    usage_fail();
}
