## 掌小读

> FOLOTOY 上的 TXT 与 EPUB 纯文字阅读器。

## 功能预览

<p align="center">
  <a href="photo/store/01-shelf.png"><img src="photo/store/01-shelf.png" width="49%" alt="离线书架与阅读进度"></a>
  <a href="photo/store/02-reading.png"><img src="photo/store/02-reading.png" width="49%" alt="热点传书、手机预排版与断线续传"></a>
</p>
<p align="center">
  <a href="photo/store/03-toc.png"><img src="photo/store/03-toc.png" width="32%" alt="原文书签与按全书百分比分组的页码"></a>
  <a href="photo/store/04-settings.png"><img src="photo/store/04-settings.png" width="32%" alt="七档字号、亮度与自动翻页"></a>
  <a href="photo/store/05-auto-dark.png"><img src="photo/store/05-auto-dark.png" width="32%" alt="亮色、深色、淡绿主题与沉浸阅读"></a>
</p>

## 特性

- **热点传书**：手机连设备热点，浏览器里选 `.txt` 或 `.epub` 即可传书，断线可续传；书名按原文件名显示。
- **七档字号**（12/13/14/15/16/18/20 px）精确分页，页脚实时显示 `已读 42% · 3/30`。
- **目录三路定位**：章节、书签、页码（默认每组占全书 10%）三个标签，进入即落在当前位置；长按上下快滚。
- **亮度 11 档**（5%–100%）与**自动翻页 5–60 秒**，都在各自的刻度页上直接调，阅读界面双击确定随时开关自动翻页。
- **三种阅读主题**，在设置中短按确定依次切换亮色、深色、淡绿。开启沉浸模式可把整屏留给正文。
- 书签（带原文摘录）、阅读进度、最近翻页记录都会持久化；存储页实时查看剩余空间。

## 书格式（.zdx）

内置书和上传书统一存成 `.zdx`：UTF-8 文本按 16 KiB 分块，每块独立 raw-deflate
压缩。`reader_store_read()` 对外仍按**原始**字节偏移读，所以分页、书签、目录跳转和
阅读进度与未压缩时完全一致。块大小同时是 deflate 的 LZ77 窗口：4 KiB 块只能压到原
大小的 55.3%，16 KiB 到 51.2%（32 KiB 是 50.6%，但要双倍字典缓冲）。旧固件写的 4 KiB
书仍能读，重新上传即按新块大小压缩。

二进制布局（小端；表中偏移是绝对文件偏移）：

| 范围 | 字段 | 含义 |
| --- | --- | --- |
| 0..3 | magic | `ZDX1` |
| 4 | version | `1` |
| 5 | flags | bit0 = raw deflate |
| 8..11 | chunk size | 16384（每块原始字节数，同时是 LZ77 窗口；解码器接受 1024–16384 的 2 的幂） |
| 12..15 | chunk count | deflate 流数量 |
| 16..19 | original size | 未压缩 UTF-8 字节数 |
| 20..23 | text chars | 非空白码点数（UI 提示用） |
| 24..31 | index | 可选 `ZXI1` 与索引起始绝对偏移（u32），无索引时全零 |
| 32.. | chunk table | `count` 个 `{u32 offset, u32 length}` |
| ... | chunk data | 依次拼接的 raw-deflate 流 |

- **EPUB 导入**：在手机本地按书脊顺序提取未加密的 UTF-8 XHTML 正文，保留标题和段落，略过非线性章节、图片、样式与脚本。目录优先使用 EPUB 3 导航或 EPUB 2 NCX，支持同一文档内的锚点，再回退至标题元素和 TXT 标题识别。支持普通 ZIP 的存储与 Deflate 两种方式，单个解压文档上限 32 MiB，累计读取上限 128 MiB。
- **转换在浏览器里完成**：热点没有外网，`assets/web/transfer.html` 用内联 pako
  （`raw: true, windowBits: 14, level: 9`，16 KiB 一块）分块压缩后上传。网页显示书库当前可上传
  的压缩包大小，设备在写入前重新检查剩余空间并预留文件系统开销。原始 `.txt` 可超过
  2 MB，转换速度和可处理的大小取决于浏览器及设备内存。
- **手机预排版**：选书后，本地浏览器显示字数、缺字、目录项数和索引占用。展开页数可看七档字号在普通与沉浸模式下的结果。使用内嵌 WebAssembly 运行与设备相同的 C 分页器，离线完成。目录按需读取，选中长标题时滚动显示，设备预览最多 255 个 UTF-8 字节。长书会自动调大页码索引间距，目录仍可按全书比例跳转。在「设置 → 页码分组」中用上下键调整 1%–100%，长按连续调整，确定保存。分组按当前排版的总页数计算，每组至少一页。
- **书库与书签**按可用空间扩展，进度和书签按书单独保存，兼容旧记录。旧版只保存了 64 项的目录会从正文重新识别。若要恢复 EPUB 原生目录，请从原书重新导入。
- **索引存储**：压缩正文后追加缺字报告、目录与 14 张页表。每条记录以三个小端 u32 表示键、载荷长度及前两项与载荷的 CRC32。键 1 对应正文 CRC32 和缺字报告，键 3 对应字数、章节位置表及变长标题，仍兼容旧版键 2。页表键沿用 `READER_LAYOUT_KEY`，稀疏页表另加 `0x40000000` 标志。页表先存总页数，首位置隐含为 0，其余按 UTF-8 字节差值做无符号 LEB128 编码。设备仍逐块解压校验，打开或切换字号时只读所需索引，不再另写一份目录和页表。
- **兼容性**：旧书无需重传。缺少索引、记录校验失败或排版版本不匹配时，设备使用本地缓存或重新计算。浏览器无法运行 WebAssembly 时仍可发送普通 ZDX。要让旧书使用手机预排版，需用新版传书页面重新上传。
- **维护**：修改分页规则时递增 `main/reader_layout.h` 的布局键高位。修改排版、字库或 WebAssembly 输入后，使用含 wasm32 和 wasm-ld 的 Clang 运行 `python3 tools/gen_web_index.py`。生成模块随网页提交，常规构建无需 Clang。`--static` 会检查模块是否过期，安装 Node.js 18+ 时还会逐项比对浏览器与设备的页表。
- **补字库**：保留七套主字形（12/13/14/15/16/18/20 px），共用文泉驿点阵宋体的 16 像素 GB2312 二级汉字补字库。
  缺字时按当前字号渲染，补字数据存于应用分区。上传仍缺字的书时，网页会列出部分字符及
  Unicode 码点。用 `tools/gen_reader_fallback.py` 和文泉驿的 `wenquanyi_12pt.bdf` 可重新生成。
- **内置书**：`assets/books/*.txt` 是唯一原文，`tools/gen_builtin_books.py` 生成
  `main/builtin_books_data.c`；设备用 `reader_zdx_open_mem()` 直接读 Flash 镜像，
  不占额外 RAM。字体生成器也扫描这些 `.txt`，保证内置书用到的字都有字形。
- **解码**：`components/uzlib/`（uzlib tinflate，zlib 许可）。无 PSRAM，每个解码器
  用固定缓冲（16 KiB 字典 / 4 KiB 回看窗口 / 2 KiB 压缩输入，约 22 KiB）。压缩输入
  按需从 Flash 流式补入，块内随机读从块首重新展开（一页约 8 KiB 的典型开销），所以
  书签与目录跳转仍然是「一个块」的代价，不是整本书。
- **参考实现与测试**：`tools/zdx_codec.py` 是字节布局的参考编解码器；
  `tests/test_reader_zdx.py` 用固件同一份 `main/reader_zdx.c` + uzlib 跑往返、跳转、
  头部和截断校验。

## 使用

从 Release 中下载烧录即可。合并镜像 `FoloToy-AI-Passport-full.bin` 从 `0x0` 烧录，
浏览器烧录工具：<https://ai-passport.folotoy.cn/tools/web-flasher/>。

## 界面复用

以 `main/reader_ui.c` 的设备界面为准。迁移到列表、工具或其他三键应用时，保留原来的对齐与焦点样式，替换数据、标题和按键动作。先选模板，再决定放哪些信息。

| 模板 | 实现入口 | 布局（240 × 320，单位 px） |
| --- | --- | --- |
| 双行列表 | `library_row` | 内容从 y=64 起排 4 行，步距 44，固定入口 y=240。主副文字相对行左上角分别为 (8,3)、(8,21) |
| 紧凑设置 | `reader_ui_render_settings` | 9 行，y=56+25i，高 24，左名称、右状态。进入子页的值后加 ` >` |
| 标签目录 | `reader_ui_render_toc` | 标签 x=18/90/162，y=58，宽 60。y=81 的下划线高 2，选标签时宽 60，进入列表后宽 24。4 行从 y=96 起，步距 44 |
| 数值调整 | `render_ruler_picker` | 居中数值 y=132，说明 y=172。刻度 y=242，直径 6，间隔 8，点亮至当前档 |
| 内容阅读 | `reader_ui_render_reader` | 正文 (18,68)，宽 204，高度预算 188。进度 y=256，进度条 y=276、高 2。沉浸从 y=16 开始，高度预算 272 |

画布去掉默认内边距、描边、阴影和滚动条。文字左边距 18，右边界 222。页头标题 (18,14)，副标题 (18,38)，电量右对齐、y=18。标题请求 17，按 `reader_layout_font_index()` 实际取 16。普通文字 15，辅助 12，数值 20。复用 `reader_font()` 与原点阵字库，正文行距和行数查 `main/reader_layout.c`。

| 颜色角色 | 亮色 | 深色 | 淡绿 |
| --- | --- | --- | --- |
| 纸面 paper | #FBF9F5 | #121110 | #D4EBD8 |
| 选中底色 surface | #EFEAE1 | #26221B | #B7DCC3 |
| 主文字 ink | #1D1B18 | #EDE7DD | #182F26 |
| 辅助文字 sub | #8B8378 | #8B8377 | #476655 |
| 焦点与进度 accent | #A6482E | #C8795F | #136247 |
| 功能入口 action | #3F6C93 | #8FB3D9 | #235B73 |
| 轨道与细线 line | #E5DED2 | #2E2A24 | #A6CBB2 |

普通行透明，只有选中行铺 surface（x=10、宽 220、圆角 9），主文字改 accent，辅助文字保持 sub。未选中的功能入口用 action。主题切换只换色并整页重绘。底部键提示从 y=288 起，高 22，圆角 8。用 12 号字实测宽度，两侧各加 9，块间隔 8，整组居中。短消息在相同位置显示约 2 秒。上下选项、确定进入、长按确定逐级返回，数值上增下减，删除单独确认。

网页沿用 `assets/web/transfer.html` 中的三套 CSS 变量，保留网页调过的辅助字色。宣传图用 `photo/store/posters.html` 排版，暖白留白，使用项目界面渲染图错位排布、局部放大或双屏对照，不给设备 UI 加宣传图装饰。

## 开发

板卡 ESP32-C3 / 8 MB Flash / ESP-IDF 5.5.3。构建与验证：

```bash
./tools/validate.sh --static    # 仓库检查 + host tests
./tools/validate.sh --firmware  # ESP-IDF 构建 + 合并镜像校验
./tools/validate.sh             # 完整门禁
```

工程规则（BSP 边界、LVGL 锁、中文字体、真机交付格式）见 `AGENTS.md`；AI 技能在
`skills/`。PR 和 `main` 推送只跑静态检查与主机测试。推送 `v*` 标签运行完整验证并
发布固件。在 Actions 手动运行 Release 工作流可构建未发版的固件包，上游同步也仅手动触发。
