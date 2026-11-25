本文档定义 initramfs 构建配置（JSON）与 `initramfs-builder` 的命令行契约。

---

## 配置文件

```json
{
  "files": [
    { "dest_path": "/kernel.elf", "src": "${PROJECT_ROOT}/build-gcc/kernel.elf" }
  ]
}
```

规则：

- 顶层只允许 `files`，必须是数组；
- 每个表项只允许 `dest_path` 与 `src`：
  - `dest_path`：镜像内绝对路径，必须以 `/` 开头，不能含 `..`，不能重复；
  - `src`：源文件路径；唯一支持的变量是 `${PROJECT_ROOT}`，由 `--root` 展开；
    展开后必须是绝对路径；
- 输出路径**不在配置里**，只认命令行 `--out`；
- 未知 key 直接报错（防止拼错后静默忽略）。

## 命令行

```
initramfs-builder --config <abs config.json> \
                  --root   <abs PROJECT_ROOT> \
                  --out    <abs output image>
```

- `--config` / `--root` / `--out` 三必填，且都必须是绝对路径；
- 没有位置参数、没有缺省值；除 `-h/--help` 外不接受其它选项；
- 少一个必填项、路径非绝对、未知选项 → 直接报错。

## 由谁调用

- 人类 / CI / 实机的常规入口是 `scripts/build_image.sh`；它负责：
  解析 `configs/` 与 `var/`、物化默认配置、合成绝对路径、创建输出目录、
  生成 `/boot.cfg.blob`、调用本 builder、发布三大件。
- 外部管线若直接调用本 builder，必须自己合成绝对路径，并保证配置里
  `/boot.cfg.blob` 指向的源文件已经生成。

## 纪律

- **不改入库 config**：变体请提供一份完整 config（`--initramfs-config`），
  或改 `var/initramfs_config.json`（本机覆盖，gitignore）。
- `src` 展开后非绝对、或残留 `${...}`，构建直接失败。
- 镜像内 `/boot.cfg.blob` 由 `boot_cfg_blob_builder` 预先生成；本 builder
  只负责把它装进镜像，不做文本规范化。
