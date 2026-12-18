# initramfs-builder-v2

新 initramfs 生产端打包工具，产出 `header.version == 1` 的镜像格式 v2。
旧 v0 builder 与旧格式头 `src/include/initramfs/fs_format.h` 已随 VFS 0.2.1 B6 退役并从仓库删除。

契约文档：

- `Docs/fs/initramfs_format/format_v2_draft.md`（镜像布局 / checksum / 树不变量）
- `Docs/fs/initramfs_format/builder_config_v2_draft.md`（JSON 配置 / 建树 / 原子落盘）

## 构建

依赖：GCC（g++，C++17）、系统 nlohmann-json 头文件、python3（仅测试）。

```sh
cmake --build build/kernel --target initramfs-builder-v2
# 产物：build/kernel/host_tools/initramfs_builder/initramfs-builder-v2
```

## 使用

```sh
./initramfs-builder-v2 --config /abs/config.json \
                       --root   /abs/PROJECT_ROOT \
                       --out    /abs/initramfs.img
```

- `--config` / `--root` / `--out` 三必填且必须绝对路径；无位置参数。
- JSON 顶层只允许 `files`；条目键仅 `dest_path` / `src` / 可选
  `permission`（3–4 位八进制字符串，默认 `0644`）、`uid` / `gid`
  （uint32，默认 0）。目录自动合成且固定 `0:0` / `0755`。
- 未知键、非法路径/权限/uid/gid、源文件不可读等均非 0 退出且不留下输出文件。
- 输出先写同目录临时文件，再 `rename` 原子替换 `--out`。

## 测试

```sh
python3 host_tools/initramfs_builder/tests/test_builder_v2.py \
    build/kernel/host_tools/initramfs_builder/initramfs-builder-v2
```

测试内嵌一个独立 Python 解析器，按草案校验 header、FNV-1a 64 checksum、
规范布局/对齐/填充、inode/dentry/name 树遍历与绝对偏移，并覆盖默认/显式元数据、
空 `files`、单字节篡改、重复/冲突路径、未知键、非法 permission/uid/gid/路径、
CLI 契约与原子失败不留半成品。
