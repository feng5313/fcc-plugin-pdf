# fcc-plugin-pdf

[fcc](../fcc) 看图软件的 PDF 文件格式插件 —— 使 fcc 支持打开浏览 PDF 文档。

- 插件: `fcc_pdf_plugin.dll`（标准 fcc 插件 C ABI, FCC_CAT_FILE_FORMAT）
- 渲染引擎: **PDFium 160.0.8179.0**（Chrome 同款引擎）
- 多页翻页: PageDown / PageUp（可自定义键位），左下角页码角标

## 渲染库选型说明

| 候选 | 许可证 | 结论 |
|------|--------|------|
| **PDFium** | **Apache-2.0**（Foxit 贡献 Google 开源；tgz 二进制遵循之，打包脚本仓库为 MIT） | ✅ **选定** |
| MuPDF | AGPL-3.0 / 商业双许可 | ❌ fcc 为闭源商业+付费体系（LICENSE），AGPL 要求开源整链或购买 Artifex 商业许可 |
| Poppler | GPL 传染 | ❌ 动态链接同样传染 GPL，闭源分发不合规 |

选定理由：无传染、允许商用/闭源/再分发/销售，与 fcc 付费体系完全兼容（父事务 #2923 已核验）。
合规义务执行：`3rd/pdfium/` 原样保留 LICENSE 与 licenses/ 全量组件许可；构建时随发布物复制
`LICENSE-pdfium.txt` 至 plugins/ 目录（Apache-2.0 文本随附分发）；使用官方预编译包未修改源码。

## 目录结构

```
api/fcc_plugin_api.h    插件 C ABI 头（复制自 fcc 主工程 v46）
src/pdf_plugin.cpp      插件实现（渲染+翻页+页码角标）
3rd/pdfium/             PDFium 预编译包（bin/pdfium.dll + lib/pdfium.dll.lib + include/ + LICENSE）
3rd/fetch_pdfium.bat    依赖获取脚本（可重现，直连失败自动走本地 SOCKS 代理）
test/gen_test_pdf.py    生成 5 页测试 PDF（纯 Python 手写 PDF 字节）
test/test_plugin_host.cpp  独立单元测试（stub 宿主 API，不依赖 fcc.exe）
build.bat               构建脚本
```

## 构建与部署

```bat
3rd\fetch_pdfium.bat                :: 首次: 下载 PDFium 到 3rd\pdfium\
build.bat                           :: 编译（默认部署到 D:\work\fcc\build\Release\plugins\）
build.bat D:\path\to\plugins        :: 自定义 fcc 插件目录
```

产物（部署到 fcc plugins/ 目录）：
- `fcc_pdf_plugin.dll` — 插件本体
- `pdfium.dll` — 运行时依赖（宿主加载插件前已 SetDllDirectory 覆盖搜索路径）
- `LICENSE-pdfium.txt` — Apache-2.0 许可证文本

## 功能

| 能力 | 实现 |
|------|------|
| 打开 PDF | `decode_image`：首页 150 DPI 渲染为 RGBA（A4 → 1240x1754） |
| 缩略图 | `create_thumbnail`：按 maxDim 精确等比低分辨率渲染 |
| 多页翻页 | 插件内实现：keybind（PageDown/PageUp）+ `set_display_override` 推送 + 左下角页码角标（i18n 五语种模板） |
| 元数据 | `get_metadata`：JSON（页数/页面尺寸/DPI） |
| 页提取 | `extract_page` / `page_count`（API 完整性，宿主当前未接线，供未来使用） |

设计细节：
- PDFium 非线程安全 → 全局互斥锁串行化（宿主解码池线程 + 主线程翻页）
- UTF-8 路径经 `MultiByteToWideChar` + `_wfopen` 读入内存，`FPDF_LoadMemDocument` 解析（规避 ANSI 路径中文问题）
- 翻页 override 像素由宿主 memcpy 拷贝（`PluginHost::setDisplayOverrideSrc`），推送后立即释放
- 页码角标每帧检测内容，无内容时 `ui_draw_set_active(false)` 让宿主空闲休眠优化生效
- `update()` 每帧检测当前文件切换：离开 PDF 时自动清除 override 恢复正常显示
- 已知编译坑：`WinSock2.h` 含 `#define s_host` 访问宏 → 插件静态变量命名避开 + `WIN32_LEAN_AND_MEAN` 瘦身 windows.h

## 多页机制说明

fcc 通用 file-format 插件 API（`decode_image`/`free_pixels` 是宿主唯一调用面）不提供多页导航
（`extract_page`/`page_count` 已声明但宿主未接线；webm 动画走专用 facade，不适用于通用插件）。
本插件通过宿主已有能力（keybind v5 / set_display_override v4 / draw_text_screen v8 / add_translation v14）
在插件内实现完整翻页浏览，零主工程改动。

## 已知限制（需主工程决策）

fcc 插件生态的既有模式：**扩展名的列表准入由主工程内建扩展表决定**（`image_list.cpp` 的
`imageExtensions`/`videoExtensions`——`.webm`/`.avif` 均已内建），插件只负责解码。
`.pdf` 目前仅靠插件 `register_format` 动态注册，而宿主启动时 `build()` 早于插件异步加载完成
（mpv 插件加载耗时使注册延迟），导致**命令行/文件关联直接打开 .pdf 会“未找到图片”退出**。
已运行实例中浏览（列表 addPluginFiles 补扫机制）正常。

**最小主工程改动建议**（由父事务决策）：`imageExtensions[]` 增加 `".pdf"` 一行即可对齐
webm/avif 的既有模式，命令行/关联打开即完整工作。插件加载后 `isPluginImageFormat` 动态查询
同样生效，两者不冲突。

## 测试

```bat
cd test
python gen_test_pdf.py test_multipage.pdf       :: 生成 5 页测试 PDF
D:\work\fcc-plugin-pdf\build\Release\fcc_pdf_test.exe   :: 独立单元测试（stub 宿主）
```

单元测试 15 项全过：导出/init/register_format(.pdf,cat=3)/can_handle 正反例/page_count=5/
decode_image 1240x1754 + 像素验证（白底/黑边框/页码笔画）/extract_page 指定页+越界失败/
create_thumbnail 181x256 精确等比/get_metadata JSON/翻页管线（连续翻页像素变化/越界忽略/
切文件清 override）/shutdown。

宿主集成验证（fcc 日志证据）：`Loaded: fcc_pdf_plugin [8] OK`、
`Registered format: .pdf (cat=3)`、keybind 注册进宿主动作系统（/actions 可见
pdf_next_page/pdf_prev_page）、`Scan complete, 2 custom format(s) registered: .pdf .webm`。

## 后续扩展方向

1. **PDF 保存**（PDFium 已具备 API，`3rd/pdfium/include` 已核对符号）：
   `fpdf_save.h` 的 `FPDF_SaveAsCopy`/`FPDF_SaveWithVersion`（写回修改后的文档）、
   `fpdf_edit.h` 的 `FPDF_CreateNewDocument`（新建文档）。
2. **矢量标记/批注**（API 已核对）：`fpdf_edit.h` 的 `FPDFPageObj_CreateNewPath`/
   `FPDFPageObj_CreateNewRect` + `FPDFPath_MoveTo/LineTo/BezierTo` +
   `FPDFPage_InsertObject`/`FPDFPage_GenerateContent`（永久内容流矢量对象）；
   `fpdf_annot.h` 的 `FPDFPage_CreateAnnot`（SQUARE/CIRCLE/LINE/INK/FREETEXT 标准批注，
   跨阅读器可识别）。
3. **PDF → fcc 矢量编辑桥接**（二阶段规划，风主令）：PDF 进入编辑模式时将 PDF 矢量图
   （路径/贝塞尔/矩阵/颜色，含 FORM XObject 递归与 OCG 图层）转换为 fcc 格式矢量图
   （`fcp_format` 矢量模式：fcc_vector/vectorMode/curve 锚点/fcc_vstyle 线框样式/图层树）。
   技术路线：PDFium 对象级 API（`FPDFPage_CountObjects`/`FPDFPage_GetObject`/
   `FPDFPageObj_GetType`/`FPDFPath_CountSegments`+segment 遍历/`FPDFPageObj_GetMatrix` CTM/
   颜色线型/`FPDFFormObj_CountObjects` 递归/`FPDFDoc_GetOCG*` 图层）→ 插件生成完整 `.fcc`
   工程 JSON 落盘 → 主程序打开原生进入编辑。编辑模式触发钩子若需主工程支持，评估后
   写入 report 由父事务决策。

## 许可证

- 本插件源码: 遵循 fcc 主工程 LICENSE（闭源商业，付费体系见 `src/pay/` 相关声明）
- PDFium: Apache-2.0（`3rd/pdfium/LICENSE`，随发布物分发 `LICENSE-pdfium.txt`）
- pdfium-binaries 打包脚本: MIT（上游仓库许可，仅覆盖打包脚本，二进制遵循 PDFium 的 Apache-2.0）
