# fcc PDF 插件（fcc-plugin-pdf）风景，须有风！
# fcc PDF Plugin (fcc-plugin-pdf) — A landscape needs wind!

[fcc（风吹吹 / Fan See See）](https://github.com/feng5313/fcc) 看图软件的 PDF 文件格式插件：
PDFium 渲染看图 + 多页翻页 + 系统级集成，让 fcc 像看图一样看 PDF。

A PDF file-format plugin for [fcc (Fan See See)](https://github.com/feng5313/fcc):
PDFium rendering, multi-page navigation and system-level integration —
view PDFs in fcc just like images.

- 插件：`fcc_pdf_plugin.dll`（标准 fcc 插件 C ABI，`FCC_CAT_FILE_FORMAT` 文件格式类）
- 渲染引擎：**PDFium 160.0.8179.0**（Chrome 同款引擎，预编译二进制随仓库分发）
- 多页翻页：PageDown / PageUp（可自定义键位），左下角页码角标（i18n 五语种）
- 系统集成：`.pdf` 文件类型注册（HKCU，无需管理员）+ 资源管理器缩略图（复用主工程 FccThumb.dll）

---

## 🛠️ 快速开始 / Quick Start

### 前置条件（Windows）/ Prerequisites (Windows)

- **Visual Studio** + C++ 工作负载（/MT 运行时，与主工程插件构建约定一致）
  **Visual Studio** + C++ workload (/MT runtime, same as the main project's plugin conventions)
- **CMake ≥ 3.16**、**tar / curl**（Windows 10+ 系统自带）
  **CMake ≥ 3.16**, **tar / curl** (bundled with Windows 10+)
- **Python3**（仅生成测试 PDF 需要）
  **Python3** (only for generating test PDFs)

### 构建与部署 / Build & Deploy

```bat
3rd\fetch_pdfium.bat                       :: 首次：下载 PDFium 到 3rd\pdfium\（仓库已含，一般无需执行）
build.bat                                  :: 编译并部署到默认 fcc 插件目录 D:\work\fcc\build\Release\plugins\
build.bat D:\path\to\plugins               :: 自定义 fcc 插件目录
```

构建基于 CMake 独立工程（`CMakeLists.txt`，参照主工程 `src/plugins/plugin_cmake.cmake`
约定：/MT + /utf-8 /W1 /EHa + NOMINMAX + 显式导出 `fcc_plugin_get_api`，多配置输出钉死到
plugins/ 根）。`build.bat` 封装 configure + build + 部署全流程，禁止直接调用 cmake。

部署产物（三件套，构建自动复制到 fcc `plugins/` 目录）：

| 产物 | 说明 |
|------|------|
| `fcc_pdf_plugin.dll` | 插件本体 |
| `pdfium.dll` | PDFium 运行时依赖（宿主加载插件前已 SetDllDirectory 覆盖搜索路径） |
| `LICENSE-pdfium.txt` | PDFium 许可证文本（合规义务：许可文本随发布物随附分发） |

### 测试 / Test

```bat
cd test
python gen_test_pdf.py test_multipage.pdf             :: 生成 5 页测试 PDF（纯 Python 手写 PDF 字节）
D:\work\fcc-plugin-pdf\build\Release\fcc_pdf_test.exe :: 独立单元测试（stub 宿主，不依赖 fcc.exe）
```

- 单元测试 15 项全过：导出/init/register_format(.pdf,cat=3)/can_handle 正反例/page_count=5/
  decode_image 1240x1754 + 像素验证（白底/黑边框/页码笔画）/extract_page 指定页+越界失败/
  create_thumbnail 181x256 精确等比/get_metadata JSON/翻页管线（连续翻页像素变化/越界忽略/
  切文件清 override）/shutdown。测试自动设 `FCC_PDF_SYSREG_DISABLE=1`（系统级集成在测试
  进程内静默跳过，避免真实写注册表）。
- 宿主集成验证：启动 fcc.exe（自动测试务必加 `--exit-sec 5`）后日志应出现
  `Loaded: fcc_pdf_plugin [8] OK`、`Registered format: .pdf (cat=3)`、
  `Scan complete, ... custom format(s) registered: .pdf .webm`；keybind 注册进宿主
  动作系统（/actions 可见 pdf_next_page/pdf_prev_page）。
- 缩略图 CLI：`fcc.exe --gen-thumb test\test_multipage.pdf` 走插件解码生成
  `test\.fcc_cache\` 缩略图缓存（运行期产物，已 gitignore）。

---

## 功能 / Features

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

## 渲染库选型说明

| 候选 | 许可证 | 结论 |
|------|--------|------|
| **PDFium** | **Apache-2.0**（Foxit 贡献 Google 开源；tgz 二进制遵循之，打包脚本仓库为 MIT） | ✅ **选定** |
| MuPDF | AGPL-3.0 / 商业双许可 | ❌ fcc 为闭源商业+付费体系（LICENSE），AGPL 要求开源整链或购买 Artifex 商业许可 |
| Poppler | GPL 传染 | ❌ 动态链接同样传染 GPL，闭源分发不合规 |

选定理由：无传染、允许商用/闭源/再分发/销售，与 fcc 付费体系完全兼容（父事务 #2923 已核验）。
合规义务执行：`3rd/pdfium/` 原样保留 LICENSE 与 licenses/ 全量组件许可；构建时随发布物复制
`LICENSE-pdfium.txt` 至 plugins/ 目录（许可文本随附分发）；使用官方预编译包未修改源码。

## 多页机制说明

fcc 通用 file-format 插件 API（`decode_image`/`free_pixels` 是宿主唯一调用面）不提供多页导航
（`extract_page`/`page_count` 已声明但宿主未接线；webm 动画走专用 facade，不适用于通用插件）。
本插件通过宿主已有能力（keybind v5 / set_display_override v4 / draw_text_screen v8 / add_translation v14）
在插件内实现完整翻页浏览，零主工程改动。

## 系统级集成 (#2929)

风主指示：**pdf 插件加载成功后，插件自身负责添加系统文件类型支持，并支持系统缩略图
创建和更新**。`pluginInit` 中 `register_format(".pdf")` 成功后自动执行
（`pdfsys::registerSystemIntegration`），幂等、失败仅记日志绝不阻断插件加载：

1. **文件类型注册**（仅 `HKCU\Software\Classes`，无需管理员，键结构与主工程
   `file_association.cpp writeProgIdTree` 完全一致）：
   - `fcc.pdf` ProgID 树：类型名（中文 UI「PDF 文件」）/ `DefaultIcon`=`fcc.exe,0` /
     `shell\open\command`=`"fcc.exe" "%1"`（宿主 fcc.exe 路径运行时推导，每次加载
     IfChanged 重写 → fcc.exe 移动后路径自动最新）
   - `.pdf` 默认值 = `fcc.pdf`（值级覆盖，保留既有子键；**不写 UserChoice 不抢默认** —
     用户默认应用由 Windows UserChoice 权威裁决）
   - `FileExts\.pdf\OpenWithProgids` 加 `fcc.pdf`（REG_NONE，进「打开方式」列表）
2. **系统缩略图**：`.pdf\shellex` 挂主工程 FccThumb.dll 现有 COM CLSID
   `{4E8A2C71-…}`（**复用现有 COM，不新建 COM 服务器**），镜像其 DllRegisterServer
   的每扩展名 4 键：IThumbnailProvider`{E357FCCD}` + IExtractImage`{BB2E617C}` 双
   契约键 ×（`.ext\shellex` + `SystemFileAssociations\.ext\ShellEx`）。CLSID 的
   InprocServer32：HKLM 已注册（主工程提升注册地盘）则只核对让路，否则按主工程
   hklm=false 回退路径写 HKCU（含 ThreadingModel=Apartment + Approved）。
3. **刷新与串行化**：有实际写入才 `SHChangeNotify(SHCNE_ASSOCCHANGED)`（避免每次
   启动的 Explorer 关联刷新风暴）；写前抢主工程同名互斥 `Local\FccAssocSerialize`
   （有界 2s + 泵消息，超时降级无锁直跑）。
4. **失败安全/可观测**：每步结果进 fcc 日志（`[pdf-sys]` 前缀，`--log` 可见）；
   环境变量 `FCC_PDF_SYSREG_DISABLE=1` 跳过全部注册（单元测试用，测试进程不是
   fcc.exe，避免把测试进程路径写进关联）。

实测证据（本机）：reg query 验证全部键值与路径正确、UserChoice=MSEdgePDF 及 Hash
原样未动、二次启动日志「registry already up-to-date — no SHChangeNotify」幂等成立。

**缩略图生成链路**：Explorer→FccThumb（已接管 .pdf，无扩展名门槛）→ 缓存 miss 时：
fcc.exe 在运行则等主程序写缓存；不在运行则派生 `fcc.exe --gen-thumb x.pdf`，普通图像
分支 CLI 已装载插件宿主（见下节主工程配合①），`.pdf` 经插件解码生成缓存。

## 主工程配合事项（通用改动，均已落地）

fcc 插件生态的既有模式：**扩展名的列表准入由主工程内建扩展表决定**（`image_list.cpp` 的
`imageExtensions`/`videoExtensions`——`.webm`/`.avif` 均已内建），插件只负责解码。本插件
所需的两项主工程配合均为通用 API 改动（零格式字样，风主令 #2923 原则），已在主工程落地：

1. **插件格式进列表准入**：`ImageList::isImageFile` 静态表未命中时追加查询插件已注册
   格式（`isPluginImageFormat(ext)`）——插件格式即可进入命令行/关联打开与浏览列表，
   任意文件格式插件通用受益。
2. **缩略图 CLI 装载插件宿主**：`thumb_gen_cli.cpp` 普通图像分支 CLI 模式同样
   `plugins().load(false)` + `waitPluginScanDone`（与视频/音乐分支同模式）——
   `--gen-thumb` 对插件注册格式生效。

## 目录结构

```
api/fcc_plugin_api.h    插件 C ABI 头（复制自 fcc 主工程 v46）
src/pdf_plugin.cpp      插件实现（渲染+翻页+页码角标）
src/pdf_system_integration.cpp/h  系统级集成（.pdf 文件类型注册 + 资源管理器缩略图 shellex）
3rd/pdfium/             PDFium 预编译包（bin/pdfium.dll + lib/pdfium.dll.lib + include/ + LICENSE + licenses/）
3rd/fetch_pdfium.bat    依赖获取脚本（可重现，直连失败自动走本地 SOCKS 代理）
test/gen_test_pdf.py    生成 5 页测试 PDF（纯 Python 手写 PDF 字节）
test/test_multipage.pdf 测试输入（上述脚本产物，已入库）
test/test_plugin_host.cpp  独立单元测试（stub 宿主 API，不依赖 fcc.exe）
CMakeLists.txt          独立 CMake 工程
build.bat               构建+部署脚本
LICENSE                 Apache-2.0（本插件开源许可）
AGENTS.md               AI 协作开发规范
```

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

---

## ⚖️ 许可证 / License

- **本插件：Apache-2.0 开源**，完整条款见 [LICENSE](./LICENSE)。
  **This plugin is open source under Apache-2.0** — full terms: [LICENSE](./LICENSE).
- **PDFium 依赖亦为 Apache-2.0**（发布物随附 `LICENSE-pdfium.txt`，全量组件许可原文见
  `3rd/pdfium/licenses/`）——依赖与本体许可同源，合规清晰。
- pdfium-binaries 打包脚本仓库为 MIT（仅覆盖打包脚本，tgz 二进制遵循 PDFium 自身许可）。

## ⚠️ 开发中 / Under development
