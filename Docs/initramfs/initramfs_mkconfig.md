本文档为initramfs的构建配置文件规范文档，以指导构造器构建initramfs
配置文件使用json,其中有files数组，表项定义为{"dest_path","src_base","src_relative_path"}
可以有多个文本变量，以便弹入src_base
需要out_put_path{"src_base","src_relative_path"}输出的

---

## 命令行（2026-11-03 增加）

```
initramfs-builder [<config.json>] [options]

  <config.json>      位置参数；省略时用 cwd 下的 initramfs_config.json
  --config PATH      同上（显式写法，与位置参数二选一）
  --var KEY=VALUE    覆盖 config 的 variables，可重复
  --root DIR         等价 --var PROJECT_ROOT=DIR（两个都给时 --root 优先）
  --file DEST=SRC    替换 dest_path 为 DEST 的那一项的源文件，可重复
  --out PATH         覆盖 out_put_path，镜像直接写到 PATH（相对 cwd）
  -h, --help         帮助
```

**不带任何参数 = 加 CLI 之前的行为逐字节一致**（cwd 的 `initramfs_config.json`，
输出按配置的 `out_put_path`）。实机实验走的就是这条经典路径，`make initramfs`
也是以这个形态调用的。

### 为什么要有覆盖参数

AI / CI 管线经常需要：换一份 config、把 `boot.cfg` 换成测试变体、把镜像输出到
工作目录。以前的唯一手段是**改入库的 JSON**，代价是：

- 工作区变脏，且"打包内容"出现两个真相源（config 一份、实际镜像一份）；
- 把 config 复制到 `/tmp` 后，`PROJECT_ROOT` 缺省会变成 `/tmp`，不显式指定就会
  打包"别的树的 kernel.elf"，而且旧实现在未解析的 `${VAR}` 上**静默留字面量**，
  最后表现成"找不到文件"。

现在这三件事都不碰入库文件：

```sh
# 1) boot.cfg.blob 变体 + 输出到工作目录
#    （config 里 /boot.cfg.blob 的源是打包好的 blob；文本请先用
#      build_utils/boot_cfg_blob_builder 转换成 blob）
initramfs-builder initramfs_config.json \
    --file /boot.cfg.blob=/tmp/boot.ci.blob \
    --out /tmp/ci.img

# 2) 临时 config（放在别处）+ 明确 PROJECT_ROOT
initramfs-builder /tmp/cfg.json --root "$PWD" --out /tmp/ci.img

# 3) 变量覆盖
initramfs-builder --var PROJECT_ROOT=/path/to/tree --out /tmp/ci.img
```

### 纪律

- **不改入库 config**：变体一律走 CLI。事后改镜像内容（如
  `Tools/kshell-ci/initramfs_patch_bootcfg.py`）与本处改打包清单是两件事，
  前者改镜像字节、后者改来源，两者都不能退化成"改源文件"。
- `--file` 的 `DEST` 必须已存在于 config，打错直接报错（防"以为换了其实没换"）。
- `${VAR}` 展开后若仍残留 `${...}`，构建直接失败并打印变量名。
- 不给 `--out` 时输出落点完全由 config 决定；`make initramfs` 不带任何覆盖。
