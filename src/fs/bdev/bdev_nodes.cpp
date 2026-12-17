/* fs/bdev/bdev_nodes.cpp — S4 /dev 节点命名与 GPT 分区窗口范围纯 helper */

#include "fs/bdev/bdev_nodes.h"

namespace {

bool append_str(char* out, size_t cap, size_t* pos, const char* s)
{
    while (*s != '\0') {
        if (*pos + 1 >= cap) return false;
        out[(*pos)++] = *s++;
    }
    out[*pos] = '\0';
    return true;
}

bool append_dec(char* out, size_t cap, size_t* pos, uint32_t v)
{
    char tmp[10];
    uint32_t n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < sizeof(tmp)) {
            tmp[n++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (n > 0) {
        if (*pos + 1 >= cap) return false;
        out[(*pos)++] = tmp[--n];
    }
    out[*pos] = '\0';
    return true;
}

} // namespace

int bdev_devnode_path(const char* dev_name, char* out, size_t cap)
{
    if (dev_name == nullptr || dev_name[0] == '\0' || out == nullptr ||
        cap < 2) {
        return -1;
    }
    for (const char* p = dev_name; *p != '\0'; ++p) {
        if (*p == '/') return -1;
    }
    size_t pos = 0;
    out[0] = '\0';
    if (!append_str(out, cap, &pos, "/dev/")) return -1;
    if (!append_str(out, cap, &pos, dev_name)) return -1;
    return 0;
}

int bdev_partition_name(const char* base_name, uint32_t part_index,
                        char* out, size_t cap)
{
    if (base_name == nullptr || base_name[0] == '\0' || part_index == 0 ||
        out == nullptr || cap < 2) {
        return -1;
    }
    size_t pos = 0;
    out[0] = '\0';
    if (!append_str(out, cap, &pos, base_name)) return -1;
    if (!append_str(out, cap, &pos, "p")) return -1;
    if (!append_dec(out, cap, &pos, part_index)) return -1;
    return 0;
}

bool bdev_gpt_partition_span(uint64_t disk_capacity_lbas,
                             uint64_t first_lba, uint64_t last_lba,
                             uint32_t index, bdev_part_span_t* out)
{
    if (out == nullptr || index == 0 || disk_capacity_lbas == 0) return false;
    if (first_lba > last_lba || last_lba >= disk_capacity_lbas) return false;
    const uint64_t nr = last_lba - first_lba + 1ull;
    if (nr == 0) return false;
    out->index = index;
    out->start_lba = first_lba;
    out->nr_lbas = nr;
    return true;
}
