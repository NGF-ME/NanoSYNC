# NanoSYNC

iPod 上的 app 名为 **Music Sync**。

**在第七代 iPod nano 上，把磁盘模式里 `/Music` 文件夹的音乐同步进 iPod 自己的音乐资料库。**

不需要 iTunes / 访达：在电脑上打开 iPod 磁盘，把歌曲拷进 `Music` 文件夹，弹出后在 iPod 上打开 Music Sync，点 **SYNC**，歌曲就出现在"音乐"里。

运行在 [NanoApps](https://github.com/nfzerox/NanoApps) 上，只支持 RetailOS 1.1.2（39A10023），iPod 语言需设为 English（NanoApps 的要求）。

## 安装

前提：iPod 上已经装好 [NanoApps](https://github.com/nfzerox/NanoApps)。

1. 从 [Releases](../../releases/latest) 页面下载 `NanoSYNC-<版本>.zip` 并解压。
2. 把其中的 `Apps` 文件夹复制到 iPod 磁盘的根目录，与已有的 `Apps` 合并。安装包里已经带有中文字体，不需要另外安装 NanoNCM。
3. 推出 iPod。主屏幕上会出现 **Music Sync**。

升级时用新版本的 `Apps/MusicSync.nanoapp` 覆盖旧的即可。同步记录保存在 `/Music/MISC/`，升级后会保留。

## 用法

1. 在电脑上打开 iPod 磁盘，把音乐放进根目录的 `Music` 文件夹（可以有子文件夹）。第一次运行 app 时这个文件夹会自动创建。
2. 弹出 iPod，打开 Music Sync。app 会扫描 `/Music`，列出同步队列：

   | 标记 | 含义 |
   |---|---|
   | 待添加 | 新文件，同步时加入资料库 |
   | 待更新 | 之前同步过、文件已改变：替换资料库里的那首 |
   | 待删除 | 之前同步过、文件已从 `/Music` 删除：从资料库删除 |
   | 已存在 | 已经由本 app 同步进资料库 |
   | 已有 | 资料库里已有同名同歌手的歌曲（不是本 app 添加的），不重复添加 |
   | 不支持 | 格式不受支持，原因写在下面一行 |
   | 失败 | 上次同步时复制失败（如空间不足），下次同步会重试 |

3. 点 **SYNC**。完成后按提示重启 iPod（同时按住睡眠/唤醒键和主屏幕键，直到出现 Apple 标志），"音乐"里就是新的资料库。队列为空时点 SYNC（或右上角刷新按钮）会重新扫描。

**网易云下载：** iPod 上装了 [NanoNCM](https://github.com/NGF-ME/NanoNCM) 的 NetEase app 时，在 NetEase 里“下载到本地”、还没进资料库的歌也会列入队列（显示在“网易云下载/”下，摘要里标出“网易云 N”），点 SYNC 一起加入。它们只会被添加，不会因为在 NetEase 里删除了下载而从资料库删除；加过的歌记在 `/Data/NetEase/ipod_library.txt`（与 NanoNCM 的 `tools/ipod_import.py` 共用，两边都不会重复添加）。标题、歌手、专辑取自 NetEase 保存的歌曲信息。FLAC 下载在 iPod 上无法转换，标为"不支持"。NetEase 的"下载管理"页有 **加入 iPod"音乐"** 按钮：它写入 `/Data/NetEase/musicsync.request` 和 `/Apps/.autolaunch`，按 Home 键后 Music Sync 自动打开，扫描完立即开始同步。

一次最多处理 200 首（新增 + 更新），更多的歌会自动分成几轮依次同步，每一轮都完整写入并校验资料库。

支持的格式：MP3、AAC（.m4a，非 DRM）、Apple Lossless（.m4a）、WAV（8/16 位 PCM）、AIFF（.aif/.aiff/.aifc 未压缩）。
FLAC、OGG、Opus、WMA、APE、DSD、受保护的 .m4p、有声书 .m4b 等标为"不支持"，同时记在 `/Music/NOT_SYNCED.txt` 里。

文件名的已知问题：iPod 固件列目录时，个别长文件名会丢掉中间几个字节（例：`Soda纯白,帅比笙歌超可爱OvO,阿梓 - 汉江恋.mp3` 读成 `Soda纯白,?爱OvO,…`）。固件每次读出的结果一样，按这个名字也能打开文件，所以照常同步；队列里这一行会提示"文件名没有读全"，缺的部分显示为 `?`。歌曲没有标题标签时，标题取自文件名，缺的部分同样写成 `?`。在电脑上把文件改短或重命名通常就能避开。

### 安全规则

- **只删除本 app 添加的歌曲。** 添加过的歌记在 `/Music/MISC/synced.tsv`（pid、大小、iPod 内的位置、`/Music` 里的文件名）。只有当资料库里这首歌的 pid 和文件位置都与记录一致时才会删除；用 iTunes/访达或其他工具放进去的歌永远不会被删。
- **去重。** 资料库里已有同名同歌手的歌不会再添加；`/Music` 里两个相同的文件只添加一个。
- **先备份再写入。** 每次写入前，资料库（4 个 SQLite 数据库、签名文件和 iTunesCDB）备份到 `/Music/MISC/Backup/`；写入前在内存中自检（曲目数、完整性检查、签名校验），写入中任何一步失败都会从备份恢复。
- 同步过程中按 Home 也是安全的：同步会在后台完成，完成前 app 不会被卸载。

### `/Music/MISC/` 里的文件

| 文件 | 用途 |
|---|---|
| `synced.tsv` | 本 app 添加的歌曲清单（请勿编辑；删除它会让 app"忘记"这些歌，它们会留在资料库里） |
| `synced.new.tsv` | 写资料库前的临时清单，同步完成后删除 |
| `Backup/` | 最近一次同步前的资料库备份 |
| `last_sync.log` | 最近一次同步的日志 |
| `guid.txt` | 可选：iPod 的 FireWire GUID（16 位十六进制）。app 通常能自己找到，找不到时才需要 |
| `reload.try` | 可选，实验用：存在时下一次同步后尝试就地刷新"音乐"一次（尝试前先删除它）。目前在实机上会卡死或重启 iPod |

## 工作原理

歌曲被复制到 `iPod_Control/Music/Fxx/XXXX.ext`，再写进固件使用的两套资料库：

- `iPod_Control/iTunes/iTunes Library.itlp/` 下的 SQLite 数据库（Library / Locations / Dynamic / Extras），由内置的 SQLite 3.54 在内存中编辑；
- `iPod_Control/iTunes/iTunesCDB`（zlib 压缩的 mhbd）。

`Locations.itdb.cbk` 和 iTunesCDB 用 HashAB 和 iPod 的 FireWire GUID 签名（`common/ipodlib/hashab.c`）。GUID 从固件 RAM、SysInfo 或 `guid.txt` 中找，只采用能验证现有签名的那个。排序字段（title_order 等）按 iPod 的中文排序规则重新计算（`src/ms_tables.c` 由 macOS CoreFoundation 的 zh_CN 排序生成）。

**内存。** app 能用的堆只有 4～5 MB（OS 必须保留约 1.5 MB），也分不出明显超过 1 MB 的连续内存，而资料库文件每首歌约 1.2 KB、iTunesCDB 解压后约 1.4 KB。所以：

- 凡是随资料库变大的数据都按 64 KB 分段存放（`ms_cbuf_t`）：SQLite 通过自己的内存 VFS（`src/ms_memvfs.c`）读写分段的数据库文件；备份/恢复是文件到文件的流式复制。
- iTunesCDB 解压后，歌曲（mhit）和播放列表条目（mhip）整块保留、不拆成小节点；重建时直接从树流式压缩（64 KB 滑动窗口），不生成完整的未压缩副本。
- 中文字体（1.4 MB）只常驻字形索引（190 KB）。启动时载入 app 自身文字的字形（构建时由 `tools/mkcharset.py` 从源码提取）；歌名等其他文字的字形在首次显示时载入，且只在后台没有同步任务时读取字体文件。
- 每轮最多 200 首，限制一次同步的内存增长。

528 首的资料库同步时堆峰值约 2 MB（Mac 上测量）。在 Mac 上测试时把每次分配限制在 512 KB 以内（`build/mstest_cap`），并报告峰值。资料库越大越接近上限：大约 1500 首以上可能在 iPod 上内存不足（此时同步失败，资料库不会被修改）。

写完后需要重启 iPod，"音乐"才会读入新的资料库（开机后还没打开过"音乐"时不用重启）。`src/ms_fw.c` 里保留了 NanoSync 的就地刷新（卸载音乐模型数据、重新打开固件 SQLite 连接的数据库文件、重建 DBAccess、重新载入），但它在实机上三次都失败：两次卡死界面，一次（先把同步用过的内存还给系统，空闲 7 MB）让 iPod 自动重启。所以默认不用，只有 `/Music/MISC/reload.try` 存在时试一次。

资料库逻辑移植自本仓库的 `tools/ipod_import.py`（LibraryDb、CdbEditor）和 iPodSync 的 `Core/LibraryDb.cs`（删除曲目）。

## 目录

```
apps/musicsync/   NanoApp：LVGL 界面、工作线程
src/              同步引擎（与平台无关）
  ms_sync.c       扫描 /Music、生成队列、执行同步、状态文件
  ms_lib.c        SQLite 资料库编辑（添加/删除/排序/聚合）
  ms_cdb.c        iTunesCDB 编辑
  ms_song.c       标签和时长解析：ID3v1/v2、MP4、WAV、AIFF
  ms_sig.c        cbk / iTunesCDB 签名
  ms_zlib.c       inflate / deflate
  ms_collate.c    排序
  ms_plat_hb.c    iPod 文件读写（固件文件对象）
  ms_plat_host.c  Mac 上测试用的 POSIX 实现
  ms_fw.c         GUID、资料库就地刷新（实验，固件地址）
  ms_sqlite_os.c  SQLite 的最小 OS 层
  ms_memvfs.c     SQLite 内存 VFS（分段文件）
test/             Mac 上的引擎测试
tools/mktables.py 生成排序表
tools/mkcharset.py 提取界面文字的字符（构建时）
```

## 构建与测试

本仓库放在 nano7 工作区里（`nano7/NanoSYNC`），构建时用到工作区里的其他部分：

| 路径（相对 nano7） | 用途 |
|---|---|
| `NanoNET/` | libc、LVGL 和 NanoApp 构建规则（`platform/mk/nano.mk`） |
| `third_party/sqlite/` | SQLite 合并源码 |
| `third_party/NanoApps/` | 打包和安装用的 Python 环境 |
| `common/ipodlib/` | 资料库签名（hashab） |
| `tools/` | `deploy.py`（安装）、`ipod_import.py`（测试校验） |
| `NanoNCM/assets/build/cjk16.bin` | 中文字体（`make deploy` 一起装到 iPod） |


```bash
make            # 构建 app（需要 arm-none-eabi-gcc 和 NanoApps）
make deploy     # 打包并安装到 iPod（附带中文字体 cjk16.bin）
make dist       # 生成发布包 packages/NanoSYNC-<版本>.zip
```

在 Mac 上测试引擎（不需要 iPod）：准备一个包含 `iPod_Control/`（资料库和 iTunesCDB 的副本）和测试用 `Music/` 的文件夹，然后

```bash
make test VOL=/path/to/volume GUID=000A27XXXXXXXXXX
```

大资料库测试（生成 2000 首不同标签的 MP3，每次内存分配限制在 512 KB，加入后再删除一半）：

```bash
make stress VOL=/path/to/volume GUID=000A27XXXXXXXXXX MP3=/path/to/any.mp3
```

测试覆盖：首次同步、重复同步无变化、删除/更新/重复提升、在每一个写入的文件上模拟写入失败（资料库必须完整回滚或完整写入、状态不丢失）、状态文件丢失时不删除任何歌曲，文件名只差大小写时视为同一个文件（FAT 不区分大小写），空资料库（先全部删掉、再加入、再删空），以及分轮同步（每轮 3 首直到完成、结果与一次同步相同；推迟到下一轮的更新不会先删掉旧版本）。每一步都用 `tools/ipod_import.py` 的 Python 实现独立校验签名、SQLite 完整性、曲目数和排序。

## 许可

Apache License 2.0，见 [LICENSE](LICENSE) 和 [NOTICE](NOTICE)。

本项目与 Apple Inc. 无关，也未获其认可。iPod 和 iTunes 是 Apple Inc. 的商标。
