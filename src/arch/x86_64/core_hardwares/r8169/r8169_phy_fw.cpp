// ── 隔离守卫（Docs/r8169/interrupt_test_draft.md §12）──────────────
// 本文件是共享核心：纯轮询、无锁、无线程、无中断，只依赖 r8169::platform。
#if defined(R8169_KERNEL_LAYER)
#  error "shared r8169 core must not be compiled as kernel layer"
#endif
#if !defined(R8169_CORE_TU)
#  error "shared r8169 core must be compiled with R8169_CORE_TU"
#endif

/**
 * r8169_phy_fw.cpp — rtl8168h-2.fw 的解释器（无硬件依赖）
 *
 * 契约与 page/reg 编码结论见 r8169_phy_fw.h 头注释。实现忠实地照搬
 * Linux 7.2.10 的三段：
 *   rtl_fw_format_ok()      → fw_header_ok()
 *   rtl_fw_data_ok()        → fw_ops_ok()
 *   rtl_fw_write_firmware() → run_phy_firmware() 的主循环
 *
 * 纪律：
 *   · 只用栈，不分配、不持锁、不睡眠（延时交给 ops.delay_ms）；
 *   · 所有下标先判界再动，绝不靠“固件一定合法”；
 *   · 回调指针为空 = 失败，不静默跳过。
 */
#include "arch/x86_64/core_hardwares/r8169/r8169_phy_fw.h"

namespace r8169 {
namespace {

// ── struct fw_info 的打包布局（r8169_firmware.c:32-38，__packed）────────
//   u32 magic; char version[32]; __le32 fw_start; __le32 fw_len; u8 chksum;
constexpr uint32_t kOffMagic = 0;
constexpr uint32_t kOffFwStart = 36;
constexpr uint32_t kOffFwLen = 40;
constexpr uint32_t kOffChksum = 44;
constexpr uint32_t kFwInfoSize = 45;   // sizeof(struct fw_info)，含 chksum 尾部

constexpr uint32_t kOpcodeBytes = 4;

// OCP_STD_PHY_BASE（r8169_main.c:81）。ocp_base 以地址为单位，page = base >> 4。
constexpr uint32_t kOcpStdPhyBase = 0xa400u;
constexpr uint32_t kOcpStdPhyPage = kOcpStdPhyBase >> 4;   // 0xa40

// PHY 分页寄存器的 page 选择寄存器（r8169_main.c:1251 / 1278）。
constexpr uint32_t kMiiPageSelectReg = 0x1f;

// enum rtl_fw_opcode（r8169_firmware.c:17-30）
enum fw_opcode : uint32_t {
    PHY_READ = 0x0,
    PHY_DATA_OR = 0x1,
    PHY_DATA_AND = 0x2,
    PHY_BJMPN = 0x3,
    PHY_MDIO_CHG = 0x4,
    PHY_CLEAR_READCOUNT = 0x7,
    PHY_WRITE = 0x8,
    PHY_READCOUNT_EQ_SKIP = 0x9,
    PHY_COMP_EQ_SKIPN = 0xa,
    PHY_COMP_NEQ_SKIPN = 0xb,
    PHY_WRITE_PREVIOUS = 0xc,
    PHY_SKIPN = 0xd,
    PHY_DELAY_MS = 0xe,
};

// 显式按小端取数（固件是 __le32；不依赖宿主字节序）
inline uint32_t rd_le32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint32_t action_data(uint32_t action) { return action & 0x0000ffffu; }
inline uint32_t action_regno(uint32_t action) { return (action >> 16) & 0x00000fffu; }
inline uint32_t action_opcode(uint32_t action) { return action >> 28; }

/// rtl_fw_format_ok() 的 magic == 0 分支（r8169_firmware.c:46-77）。
/// 只认带 fw_info 头的镜像；magic != 0 的“裸 opcode 流”变体本工程不使用。
bool fw_header_ok(const uint8_t* data, uint32_t bytes,
                  uint32_t* code_off, uint32_t* code_len)
{
    if (data == nullptr || code_off == nullptr || code_len == nullptr)
        return false;

    // Linux: fw->size < sizeof(*fw_info) → false（注意不是 FW_OPCODE_SIZE；
    // 头至少 45 字节，比一条 opcode 长，取严格的那个）。
    if (bytes < kFwInfoSize)
        return false;

    if (rd_le32(data + kOffMagic) != 0)
        return false;

    // 全镜像 8 位累加和必须为 0（r8169_firmware.c:57-61）。
    uint8_t checksum = 0;
    for (uint32_t i = 0; i < bytes; ++i)
        checksum = static_cast<uint8_t>(checksum + data[i]);
    if (checksum != 0)
        return false;

    const uint32_t start = rd_le32(data + kOffFwStart);
    if (start > bytes)
        return false;

    const uint32_t count = rd_le32(data + kOffFwLen);
    if (count > (bytes - start) / kOpcodeBytes)
        return false;

    *code_off = start;
    *code_len = count;
    return true;
}

/// rtl_fw_data_ok() 的逐条移植（r8169_firmware.c:88-135）。
/// 先整体验一遍再播放：宁可在开局拒绝，也不要播到一半才发现跳转越界。
bool fw_ops_ok(const uint8_t* code, uint32_t count)
{
    for (uint32_t index = 0; index < count; ++index) {
        const uint32_t action = rd_le32(code + index * kOpcodeBytes);
        const uint32_t data = action_data(action);
        const uint32_t regno = action_regno(action);

        switch (action_opcode(action)) {
        case PHY_READ:
        case PHY_DATA_OR:
        case PHY_DATA_AND:
        case PHY_CLEAR_READCOUNT:
        case PHY_WRITE:
        case PHY_WRITE_PREVIOUS:
        case PHY_DELAY_MS:
            break;

        case PHY_MDIO_CHG:
            if (data > 1)
                return false;
            break;

        case PHY_BJMPN:
            // 回跳目标 index - (regno + 1) 必须 >= 0
            if (regno > index)
                return false;
            break;

        case PHY_READCOUNT_EQ_SKIP:
            // 条件成立时 index 会连跳两格
            if (index + 2 >= count)
                return false;
            break;

        case PHY_COMP_EQ_SKIPN:
        case PHY_COMP_NEQ_SKIPN:
        case PHY_SKIPN:
            // 跳过 regno 条之后还要 ++index，落点必须仍在镜像内
            if (index + 1 + regno >= count)
                return false;
            break;

        default:
            return false;
        }
    }
    return true;
}

/// 播放器状态：唯一的两份状态就是 page 和通道（对应 Linux 的 tp->ocp_base
/// 与 fw_write/fw_read 指针），其余全是只读入参。
class player {
public:
    player(const phy_fw_ops& ops, void* ctx) : ops_(ops), ctx_(ctx) {}

    bool valid() const
    {
        return ops_.write != nullptr && ops_.read != nullptr &&
               ops_.delay_ms != nullptr;
    }

    bool write_reg(uint32_t regno, uint16_t val)
    {
        if (regno == kMiiPageSelectReg) {
            // 写 0x1f = 选页，不落到数据寄存器（r8169_main.c:1251-1255 / 1278-1281）。
            // 唯一的差别：PHY 通道写 0 表示回到标准 MII 基址；MAC 通道写 0 就是 0。
            if (channel_ == 0)
                page_ = (val == 0) ? kOcpStdPhyPage : val;
            else
                page_ = val;
            return true;
        }
        return ops_.write(ctx_, page_, regno, val);
    }

    bool read_reg(uint32_t regno, uint16_t* out)
    {
        if (out == nullptr)
            return false;
        if (regno == kMiiPageSelectReg) {
            // PHY 通道的 0x1f 读是「读回当前页」（r8169_main.c:1267-1268）；
            // MAC 通道 Linux 不特判（r8169_main.c:1286-1288），照原样下发。
            if (channel_ == 0) {
                *out = static_cast<uint16_t>(
                    page_ == kOcpStdPhyPage ? 0u : page_);
                return true;
            }
        }
        return ops_.read(ctx_, page_, regno, out);
    }

    void set_channel(uint32_t ch)
    {
        channel_ = ch;
        if (ops_.channel_chg != nullptr) ops_.channel_chg(ctx_, ch);
    }

    void delay(uint32_t ms) { ops_.delay_ms(ctx_, ms); }

private:
    const phy_fw_ops& ops_;
    void* ctx_;
    uint32_t page_ = kOcpStdPhyPage;   // tk->ocp_base 的 page 形式
    uint32_t channel_ = 0;             // 0 = GPHY_OCP，1 = MAC MCU OCP
};

} // namespace

bool run_phy_firmware(const uint8_t* data, uint32_t bytes,
                      const phy_fw_ops& ops, void* ctx)
{
    uint32_t code_off = 0;
    uint32_t code_len = 0;
    if (!fw_header_ok(data, bytes, &code_off, &code_len))
        return false;

    const uint8_t* code = data + code_off;
    if (!fw_ops_ok(code, code_len))
        return false;

    player phy(ops, ctx);
    if (!phy.valid())
        return false;

    uint32_t predata = 0;   // Linux: int predata = 0
    uint32_t count = 0;     // Linux: int count = 0

    // 循环形状与 rtl_fw_write_firmware() 一致：for (index = 0; index < size; index++)，
    // 跳转类 opcode 在体内加减 index，末尾仍统一 ++index。
    for (uint32_t index = 0; index < code_len; ++index) {
        const uint32_t action = rd_le32(code + index * kOpcodeBytes);
        const uint32_t d = action_data(action);
        const uint32_t regno = action_regno(action);

        switch (action_opcode(action)) {
        case PHY_READ: {
            uint16_t val = 0;
            if (!phy.read_reg(regno, &val))
                return false;
            predata = val;
            ++count;
            break;
        }
        case PHY_DATA_OR:
            predata |= d;
            break;
        case PHY_DATA_AND:
            predata &= d;
            break;
        case PHY_BJMPN:
            // 无符号回绕等价于 Linux size_t 行为：regno == index 时落到 0。
            if (regno > index)
                return false;
            index -= regno + 1;
            break;
        case PHY_MDIO_CHG:
            if (d > 1)
                return false;
            phy.set_channel(d);
            break;
        case PHY_CLEAR_READCOUNT:
            count = 0;
            break;
        case PHY_WRITE:
            if (!phy.write_reg(regno, static_cast<uint16_t>(d)))
                return false;
            break;
        case PHY_READCOUNT_EQ_SKIP:
            if (count == d) {
                if (index + 1 >= code_len)
                    return false;
                ++index;
            }
            break;
        case PHY_COMP_EQ_SKIPN:
            if (predata == d) {
                if (regno > code_len - index - 1)
                    return false;
                index += regno;
            }
            break;
        case PHY_COMP_NEQ_SKIPN:
            if (predata != d) {
                if (regno > code_len - index - 1)
                    return false;
                index += regno;
            }
            break;
        case PHY_WRITE_PREVIOUS:
            if (!phy.write_reg(regno, static_cast<uint16_t>(predata)))
                return false;
            break;
        case PHY_SKIPN:
            if (regno > code_len - index - 1)
                return false;
            index += regno;
            break;
        case PHY_DELAY_MS:
            phy.delay(d);
            break;
        default:
            return false;
        }
    }

    return true;
}

} // namespace r8169
