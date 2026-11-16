#pragma once 
#include <stdint.h>
/*
为什么要做这个是为了让外部模块环境注入的时候不要单ctx,而是分门别类
刻意用回调函数表，是为了c/cpp兼容
────────────────────────────────────────────────────────────
env 表的共同约定（所有 *_env_t 一致）
  · 只读能力表：状态一律进 ctx；构造后不改字段；字段只允许尾部追加，不重排。
  · 失败用值域哨兵，不另开错误通道：
      - 返回指针 / 页框号：NULL、全 1 = 失败
      - 无数据返回（log / delay / unmap / 时间）：不设失败码，
        实现不得 trap / halt / panic，失败自行记日志
  · 判失败必须在使用前（shift / 对齐 / 解引用之前）。
  · alloc 与 free 必须使用同一个 env 实例（同一个 ctx）。
  · 回调不承诺线程安全；串行化由调用方负责。
  · 头文件不得 include 任何世界头（printk / ktime / AddresSpace / wall_clock）。
*/
struct heap_env_t{//分配的是直接可用的线性地址
    void*ctx;
    void*(*alloc)(void*ctx,uint64_t size);
    void*(*alloc_alignlog2)(void*ctx,uint64_t size,uint8_t align_log2);
    void (*free)(void*ctx,void*ptr);
};
struct page_alloc_env_t{//分配的是物理地址
    void*ctx;
    uint8_t pg_size_log2;//页框大小通过1<<pg_size_log2获得
    uint64_t(*alloc)(void*ctx,uint64_t pgcount);//返回值是ppn,通过ppn<<pg_size_log2合成地址，返回全1失败
    uint64_t(*alloc_alignlog2)(void*ctx,uint64_t pgcount,uint8_t align_log2);//此处的align_log2是在ppn坐标上的对齐
    void (*free)(void*ctx,uint64_t base_ppn,uint64_t pgcount);
};
#if defined(__GNUC__) || defined(__clang__)
#  define ENV_PRINTF_LIKE(fmt_idx,arg_idx) __attribute__((format(printf,fmt_idx,arg_idx)))
#else
#  define ENV_PRINTF_LIKE(fmt_idx,arg_idx)
#endif
/*────────────────────────────────────────────────────────────
日志
  级别数值与 abi/os_error_definitions.h 的 level_code 一致（C 侧不能 include 那份
  C++ 头，故在此重复定义）；新增级别只在尾部追加，不改既有数值。
  FATAL 只用于"这个世界已经没救"，正常错误路径用 ERROR。 */
typedef uint8_t log_level_t;
#define LOG_LEVEL_INVALID 0
#define LOG_LEVEL_INFO    1
#define LOG_LEVEL_NOTICE  2
#define LOG_LEVEL_WARNING 3
#define LOG_LEVEL_ERROR   4
#define LOG_LEVEL_FATAL   5
struct log_env_t{//世界日志出口：init_printk / panic 控制台 / klog::printk / 宿主 printf
    void*ctx;
    /* 允许格式化，由实现负责落到自己的 sink。
       实现约束：不得分配内存、不得递归调用驱动、不得阻塞等待；
       单线程世界不要求可重入，多线程世界由实现自己串行化。 */
    void (*log)(void*ctx,log_level_t level,const char*fmt,...) ENV_PRINTF_LIKE(3,4);
};

/*────────────────────────────────────────────────────────────
单调时基
  只服务超时判定与忙等，不提供墙钟语义；要墙钟用 wall_clock_env_t。
  降级必须是显式信息：假时钟下的延迟读数不能当测量值引用。 */
struct monotonic_env_t{
    void*ctx;
    /* 单调递增微秒计数。允许起步值非 0，只比较差值。 */
    uint64_t (*now_us)(void*ctx);
    /* 忙等至少 us 微秒；不得睡眠、不得让出处理器。 */
    void (*delay_us)(void*ctx,uint64_t us);
    /* 1 = 假时钟：now_us 每次调用只递增固定值，delay_us 是假循环。
       此时延迟类读数只能当超时兜底，实现与调用方都必须把它带进日志。 */
    uint8_t degraded;
};

/*────────────────────────────────────────────────────────────
墙钟
  字段与语义对齐 util/wall_clock.h，但本头不 include 它，只使用那两个标量。
  一次调用 = 一个相干瞬间：秒与纳秒必须来自同一次采样，调用方不得自己拼两个源。 */
struct wall_clock_env_t{
    void*ctx;
    /* *posix_s == 0 → 本世界没有墙钟（RTC 读失败 / 未锚定），
       调用方写 0 即可，不要编"当前时间"，也不要把 1970 当合法值参与排序。
       *nanoseconds == 0 → 只有秒级精度，不是"正好整秒"。
       失败不设错误码：取不到就是 0，不因时间戳失败而回滚元数据。 */
    void (*now)(void*ctx,uint64_t*posix_s,uint32_t*nanoseconds);
};

/*────────────────────────────────────────────────────────────
MMIO 映射
  给设备寄存器、ECAM、BAR：建立新的 UC 映射。
  查既有物理访问窗（RAM）用 phys_window_env_t，两者别混。 */
struct mmio_env_t{
    void*ctx;
    /* [pa, pa+bytes) 映射为 UC，返回 pa 对应的 VA；失败 NULL。
       pa 未按页对齐时，返回值 = 映射起点 + 页内偏移（映射本身按页粒度）。 */
    volatile void*(*map)(void*ctx,uint64_t pa,uint64_t bytes);
    /* va 必须是 map 的原返回值（不是映射起点），bytes 必须与 map 时一致；
       实现内部自行按页对齐。失败不向调用方传播，由实现记日志。 */
    void (*unmap)(void*ctx,volatile void*va,uint64_t bytes);
};

/*────────────────────────────────────────────────────────────
物理访问窗
  查询"已经映射好的 RAM 窗口"，不建立新映射、不做 VA→PA 翻译。
  刻意不提供 va→pa：那会诱导调用方拿任意 VA 往返，把非物理连续的缓冲喂给设备
  （裁定见 nvme_platform.h）。 */
struct phys_window_env_t{
    void*ctx;
    /* RAM 物理地址 → 已在窗口内的可解引用 VA；窗口不覆盖该地址时返回 NULL。
       返回的只是 VA：是否物理连续、能读多少，由调用方按自己的分配账本保证。 */
    void*(*ram_va)(void*ctx,uint64_t pa);
};