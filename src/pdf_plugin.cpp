// ============================================================================
// fcc_pdf_plugin.dll — fcc PDF 文件格式插件
// 渲染引擎: PDFium 160.0.8179.0 (BSD-3-Clause, Chrome 同款引擎)
//
// 功能:
//   - register_format(".pdf", category=3 document) → 宿主将 PDF 纳入文件列表
//   - decode_image:        目标页 150 DPI 渲染为 RGBA (宿主解码管线调用);
//                          (#2983-R11) path 含 "#dM" 段时按长边=M 像素目标档
//                          光栅化(矢量放大重光栅化保清晰), 无段=默认档不变
//   - create_thumbnail:    (#2962 宿主已接线) maxDim∈(0,2048] 低清快路径 —
//                          宿主 decodeViaPlugin 优先本函数, Explorer 缩略图链
//                          FccThumb.dll → fcc.exe --gen-thumb 亦落到此处
//   - extract_page/page_count/get_metadata: API 完整性实现(宿主按需调用)
//   - 文档访问统一走 pdfengine(#2971): 全档字节池(池 miss 才读盘) + 每 worker
//     常驻 FPDF_DOCUMENT 复用(免每请求全文档重复解析), N worker 并行渲染
//   - 多页翻页(#2933): 订阅宿主导航事件(FCC_EVENT_NAVIGATE) — "切换图片"
//     (next/prev/page/first/last_image 键位/滚轮/按钮)优先在 PDF 文档内翻页,
//     末页/首页放行宿主切下一/上一文件; 翻页渲染异步线程出图(#2941: 主线程
//     同步渲染遇预载锁风暴饥饿冻结), update 收割推送 set_display_override
//     + 页码角标; pdf_next_page/pdf_prev_page keybind action 保留供自定义绑定
//   - v47 编辑提供者(#2938): make_edit_project(当前页→fcc 矢量工程) +
//     save_back_to_source(工程→PDF 写回) — 宿主编辑模式/保存钩子调用
// ============================================================================

#include "../api/fcc_plugin_api.h"
#include "pdf_edit_bridge.h"
#include "pdf_paths.h"
#include "pdf_pdfium_engine.h"
#include "pdf_system_integration.h"
#include "pdf_vec_internal.h"
#include "pdf_vector_extract.h"
#include "pdf_version.h"

// windows.h 瘦身: 不引入 winsock (其 #define s_fccHost 等访问宏会污染标识符)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <fpdfview.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <windows.h>

namespace {

constexpr double kDecodeDpi = 150.0; // decode_image / 翻页渲染 DPI
constexpr int kMaxPixels = 8192;     // 单边像素上限 (超大页面防内存爆)
constexpr const char *kPdfiumVer = "160.0.8179.0";

const FccHostApi *s_fccHost = nullptr;
bool s_pdfiumInited = false;
// (#2971) s_pdfiumMutex 全局锁废除: 全部 PDFium 调用经 pdfengine 并行引擎
// (N worker 池 + 每 worker 私有 FPDF_DOCUMENT + 共享字节池; 见
// pdf_pdfium_engine.h)

// ---- 翻页状态 (仅主线程读写: update/keybind/ui 回调) ----
std::string s_curSource; // 当前打开的 PDF 路径 (空 = 非当前文件非 PDF)
int s_pageCount = 0;     // 总页数
int s_curPage = 0;       // 当前页 0-based (已推送 override 的页)
bool s_overrideActive = false;
std::atomic<int> s_logicalPage{
    0}; // 最新请求页(导航边界计算依据; 推送后与 s_curPage 一致)

// ---- 异步页渲染 (#2941) ----
// 旧实现: 102 回调内主线程同步 lock(s_pdfiumMutex) 渲染全页 — 宿主预载线程
// (4-16 个, 邻居 PDF 全量 150DPI 渲染持同一锁数秒) 出图后恢复排队, 主线程
// 在锁上排队饥饿冻结(拖动/换页/编辑全无响应, 显示冻结残缺)。修复: 渲染移
// 后台线程, override 推送收敛到主线程 update(每帧收割); 102 回调只投任务
// 立即返回。单槽任务(连续翻页覆盖=去抖); gen 代次使文件切换后旧结果失效。
struct PageTask {
  std::string path;
  int page = -1;
  uint64_t gen = 0;
};
struct PageResult {
  uint8_t *pixels = nullptr; // malloc, 收割线程 free
  int w = 0, h = 0;
  int page = -1;
  uint64_t gen = 0;
  bool valid = false;
};
std::thread s_pageThread; // 页渲染线程
std::mutex s_taskMutex;   // 保护 s_pageTask/s_taskGen/s_pageStop
std::condition_variable s_pageCV;
bool s_pageTaskValid = false;
PageTask s_pageTask;
uint64_t s_taskGen = 0; // 文件切换/清理时 +1 → 在飞任务/结果作废
bool s_pageStop = false;
std::mutex s_resultMutex; // 保护 s_pageResult (渲染线程写, 主线程收割)
PageResult s_pageResult;

// ---------- 基础工具 ----------

// ---------- (#2971) 惰性文档加载废除 → pdfengine 字节池+常驻 doc ----------
// 旧 LazyPdf(FPDF_FILEACCESS 分块读)每请求新建 FPDF_DOCUMENT; 现全档字节经
// engine 字节池常驻(池 miss 才读盘), FPDF_DOCUMENT 按 worker 常驻复用
// (Clean 不改 doc), 免除每请求全文档重复解析。

uint8_t *renderDocPage(FPDF_DOCUMENT doc, int pageIndex, double dpi, int maxDim,
                       int *outW, int *outH);

// 单一"打开文件 → 载入文档 → 渲染目标页"入口(engine 常驻 doc)。失败返回
// nullptr, 失败日志由 renderDocPage 内给出(readFailTag 仅文件级失败记日志)
uint8_t *renderFilePage(const char *utf8Path, int pageIndex, double dpi,
                        int maxDim, int *outW, int *outH,
                        const char *readFailTag = nullptr) {
  return pdfengine::runWithDoc(
      utf8Path, pdfengine::DocUse::Clean, [&](FPDF_DOCUMENT doc) -> uint8_t * {
        return renderDocPage(doc, pageIndex, dpi, maxDim, outW, outH);
      });
}

// ---------- PDFium 渲染 (纯函数: doc → RGBA; 经 pdfengine worker 执行)
// ---------- 尺寸语义 (#2983-R11):
//   maxDim <= 0: 按 dpi 渲染页面 (传统档, dpi>0 必需)
//   maxDim >  0: scale = maxDim/长边pt; dpi>0 时钳制 scale ≤ dpi/72 (宿主
//                create_thumbnail 的"不超过150DPI等效"上限档)
//   maxDim >  0 && dpi <= 0: 目标档 — 按长边=maxDim 光栅化, 无 DPI 钳制
//                (#dM 分辨率自适应请求: 矢量页放大重光栅化保持清晰)
// 单边像素仍受 kMaxPixels 保护。只加载/渲染 pageIndex 目标页。返回 malloc
// 分配的 RGBA 缓冲 (调用方 free), 失败返回 nullptr; doc 由调用方(pdfengine)负责
uint8_t *renderDocPage(FPDF_DOCUMENT doc, int pageIndex, double dpi, int maxDim,
                       int *outW, int *outH) {
  uint8_t *result = nullptr;
  if (dpi <= 0.0 && maxDim <= 0)
    return nullptr; // 防呆: 无 DPI 无目标尺寸
  FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
  pdfengine::statAddPageLoad();
  if (page) {
    const double wPt = FPDF_GetPageWidth(page); // 单位: point (1/72 inch)
    const double hPt = FPDF_GetPageHeight(page);
    if (wPt > 0.0 && hPt > 0.0) {
      int w, h;
      if (maxDim > 0) {
        double scale = (double)maxDim / (wPt > hPt ? wPt : hPt);
        if (dpi > 0.0 && scale > dpi / 72.0)
          scale = dpi / 72.0;
        w = (int)(wPt * scale + 0.5);
        h = (int)(hPt * scale + 0.5);
      } else {
        w = (int)(wPt * dpi / 72.0 + 0.5);
        h = (int)(hPt * dpi / 72.0 + 0.5);
      }
      if (w < 1)
        w = 1;
      if (h < 1)
        h = 1;
      if (w > kMaxPixels)
        w = kMaxPixels;
      if (h > kMaxPixels)
        h = kMaxPixels;
      FPDF_BITMAP bmp = FPDFBitmap_Create(w, h, 0); // BGRx 无 alpha
      if (bmp) {
        FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF); // PDF 透明区衬白底
        FPDF_RenderPageBitmap(bmp, page, 0, 0, w, h, 0, FPDF_ANNOT);
        pdfengine::statAddPageRender();
        const uint8_t *src = (const uint8_t *)FPDFBitmap_GetBuffer(bmp);
        const int stride = FPDFBitmap_GetStride(bmp);
        uint8_t *dst = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
        if (dst && src) {
          for (int y = 0; y < h; ++y) {
            const uint8_t *s = src + (size_t)y * (size_t)stride;
            uint8_t *d = dst + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; ++x) { // BGRx → RGBA
              d[0] = s[2];
              d[1] = s[1];
              d[2] = s[0];
              d[3] = 255;
              s += 4;
              d += 4;
            }
          }
          result = dst;
          *outW = w;
          *outH = h;
        } else {
          free(dst);
        }
        FPDFBitmap_Destroy(bmp);
      }
    } else if (s_fccHost) {
      s_fccHost->log("[pdf] 无效页面尺寸 (page %d wPt=%.1f hPt=%.1f)",
                     pageIndex, wPt, hPt);
    }
    FPDF_ClosePage(page);
  } else if (s_fccHost) {
    s_fccHost->log("[pdf] 页面加载失败 page=%d (共 %d 页)", pageIndex,
                   FPDF_GetPageCount(doc));
  }
  return result;
}

// (renderFilePage 已上移至 renderDocPage 前的定义, 走 pdfengine)

// ---------- 多页翻页 (主线程) ----------

void clearOverrideIfActive() {
  if (s_overrideActive && s_fccHost) {
    s_fccHost
        ->clear_display_override(); // 宿主 memcpy 拷贝像素, 无缓冲所有权问题
    s_overrideActive = false;
  }
}

// 打开新 PDF 时取页数: engine 常驻 doc 只解析结构(xref/页树), 不渲染任何页
void loadPageCount(const char *path) {
  s_pageCount = 0;
  s_pageCount = pdfengine::runWithDoc(
      path, pdfengine::DocUse::Clean,
      [](FPDF_DOCUMENT doc) { return FPDF_GetPageCount(doc); });
}

// 主线程: 投递页渲染任务(覆盖旧任务=连续翻页去抖), 立即返回
void requestPageRender(const std::string &path, int pageIndex) {
  {
    std::lock_guard<std::mutex> lk(s_taskMutex);
    s_pageTask.path = path;
    s_pageTask.page = pageIndex;
    s_pageTask.gen = s_taskGen;
    s_pageTaskValid = true;
  }
  s_pageCV.notify_one();
}

// 渲染线程: 取任务 → 经 pdfengine 惰性载入并渲染目标页(engine 常驻 doc 并行)
// → 结果入槽(过期即弃)。全程不调用宿主显示类 API(set_display_override 仅
// 主线程 update 收割); log(dbgPrint) 为宿主多线程安全日志。锁序:
// s_taskMutex/s_resultMutex 各自独立短临界区, engine 任务不持二者。
void pageRenderThreadMain() {
  while (true) {
    PageTask task;
    {
      std::unique_lock<std::mutex> lk(s_taskMutex);
      s_pageCV.wait(lk, [] { return s_pageStop || s_pageTaskValid; });
      if (s_pageStop)
        return;
      task = s_pageTask;
      s_pageTaskValid = false;
    }
    int w = 0, h = 0;
    uint8_t *px = renderFilePage(task.path.c_str(), task.page, kDecodeDpi, 0,
                                 &w, &h, "翻页读取文件失败");
    { // 文件已切换 → 丢弃
      std::lock_guard<std::mutex> lk(s_taskMutex);
      if (task.gen != s_taskGen) {
        free(px);
        continue;
      }
    }
    if (!px)
      continue; // 渲染失败: 保持当前显示页
    std::lock_guard<std::mutex> lk(s_resultMutex);
    if (s_pageResult.pixels)
      free(s_pageResult.pixels);
    s_pageResult.pixels = px;
    s_pageResult.w = w;
    s_pageResult.h = h;
    s_pageResult.page = task.page;
    s_pageResult.gen = task.gen;
    s_pageResult.valid = true;
  }
}

// 主线程(每帧 update): 收割渲染结果并推送宿主 override 显示
void harvestPageResult() {
  PageResult r;
  {
    std::lock_guard<std::mutex> lk(s_resultMutex);
    if (!s_pageResult.valid)
      return;
    r = s_pageResult;
    s_pageResult = PageResult();
  }
  {
    std::lock_guard<std::mutex> lk(s_taskMutex);
    if (r.gen != s_taskGen) {
      free(r.pixels);
      return;
    } // 过期结果
  }
  if (s_fccHost && s_fccHost->set_display_override(r.pixels, r.w, r.h)) {
    s_curPage = r.page;
    s_overrideActive = true;
    pdfbridge::setCurrentPage(r.page); // v47 编辑桥: 编辑当前页跟随翻页
    if (s_fccHost)
      s_fccHost->log("[pdf] page %d/%d shown (%dx%d)", r.page + 1, s_pageCount,
                     r.w, r.h);
  }
  free(r.pixels); // 宿主已 memcpy, 立即释放
}

// 主线程: 使在飞任务/未收割结果作废(文件切换或关闭 PDF 时)
void invalidatePagePipeline() {
  {
    std::lock_guard<std::mutex> lk(s_taskMutex);
    s_taskGen++;
    s_pageTaskValid = false;
  }
  std::lock_guard<std::mutex> lk(s_resultMutex);
  if (s_pageResult.pixels)
    free(s_pageResult.pixels);
  s_pageResult = PageResult();
}

void onKeybindPage(const char *action_id, void * /*userdata*/) {
  if (s_curSource.empty() || s_pageCount <= 1)
    return;
  const int next =
      s_logicalPage.load() + (strcmp(action_id, "pdf_next_page") == 0 ? 1 : -1);
  if (next < 0 || next >= s_pageCount)
    return;
  s_logicalPage.store(next);
  requestPageRender(s_curSource, next);
}

// (#2933→v49重构) 宿主导航事件(FCC_EVENT_NAVIGATE): 多页文件已由宿主
// 列表逐页虚拟条目原生导航(键盘/信息栏/右键菜单/循环列表全链生效),
// 插件不再接管翻页 — 一律放行(返回 false)。保留订阅仅作未来扩展点。
bool onHostInputEvent(int event_type, int key, int /*x*/, int /*y*/,
                      int /*mods*/, void * /*userdata*/) {
  (void)key;
  if (event_type != FCC_EVENT_NAVIGATE)
    return false;
  return false; // 列表逐页条目模式: 导航全由宿主原生完成
}

// 页码角标 (ui_register_draw 回调, 每帧)
void drawOverlay(void * /*userdata*/) {
  if (!s_fccHost || s_curSource.empty() || s_pageCount <= 0) {
    if (s_fccHost && s_fccHost->version >= 33)
      s_fccHost->ui_draw_set_active(false);
    return;
  }
  int sw = 0, sh = 0;
  s_fccHost->viewer_get_screen_size(&sw, &sh);
  if (sw > 0 && sh > 0) {
    const char *tmpl = s_fccHost->tr("pdf.page_label");
    if (!tmpl || strcmp(tmpl, "pdf.page_label") == 0)
      tmpl = "Page %d / %d";
    char text[64];
    snprintf(text, sizeof(text), tmpl, s_curPage + 1, s_pageCount);
    const bool v26 = s_fccHost->version >= 26;
    const float size = v26 ? s_fccHost->ui_px(15.0f) : 15.0f;
    const float x = v26 ? s_fccHost->ui_px(16.0f) : 16.0f;
    s_fccHost->draw_text_screen(nullptr, x, (float)sh - size * 1.8f, size, 1.0f,
                                1.0f, 1.0f, 0.85f, text);
  }
  if (s_fccHost->version >= 33)
    s_fccHost->ui_draw_set_active(true);
}

void pluginUpdate(double /*curTime*/) {
  if (!s_fccHost)
    return;
  const char *cur = s_fccHost->get_current_file_path();
  if (!cur || !*cur) {
    if (!s_curSource.empty()) {
      invalidatePagePipeline();
      clearOverrideIfActive();
    }
    s_curSource.clear();
    s_curPage = 0;
    s_logicalPage.store(0);
    s_pageCount = 0;
    return;
  }
  // 虚拟页条目 source 串带 "#pN" 页键: 剥后缀取物理路径判断格式
  // (列表逐页条目模式下导航由宿主原生完成, 插件仅跟踪文件切换清 override)
  std::string curPhys(cur);
  {
    auto hp = curPhys.find("#p");
    if (hp != std::string::npos)
      curPhys.resize(hp);
  }
  const char *dot = strrchr(curPhys.c_str(), '.');
  const bool isPdf = dot && _stricmp(dot, ".pdf") == 0;
  if (isPdf) {
    if (s_curSource != curPhys) { // 打开新 PDF: 清旧页 override, 页码回首页
      invalidatePagePipeline();
      clearOverrideIfActive();
      s_curSource = curPhys;
      s_curPage = 0;
      s_logicalPage.store(0);
      pdfbridge::setCurrentPage(0); // 编辑桥同步首页
      loadPageCount(curPhys.c_str());
    } else {
      harvestPageResult(); // 收割后台页渲染结果 → 推送 override
    }
  } else if (!s_curSource.empty()) {
    invalidatePagePipeline();
    clearOverrideIfActive();
    s_curSource.clear();
    s_curPage = 0;
    s_logicalPage.store(0);
    s_pageCount = 0;
  }
}

// ---------- FccFileFormatPluginFuncs ----------

// 拆虚拟页条目键+分辨率档 (#2983-R11): "path#pN#dM" → 物理路径 + 页号(N=0-based)
// + 目标渲染长边像素 M。无 #p 段页=-1; 无 #d 段档=0(=默认 kDecodeDpi 行为,
// 向后兼容)。#dM 语义: 页面等比光栅化到长边=M 像素(矢量重光栅化, 放大保
// 清晰), 不受 150DPI 钳制; M 由宿主按显示缩放需求拼入(宿主缓存键=path 含
// #dM, 不同分辨率天然独立缓存)。M 非法(<=0)视同无 #d 段。
// 解析顺序: 先剥 #d 段再剥 #p 段 — "#pN#dM" 形态下 #d 在 #p 之后, 先 resize
// #p 会连带截掉 #d(实测 #p2#d600 丢档回落默认); 协议段顺序宿主固定 #p→#d。
static void splitPageKey(const char *pathKey, std::string &outReal,
                         int &outPage, int &outReqDim) {
  outReal.clear();
  outPage = -1;
  outReqDim = 0;
  if (!pathKey)
    return;
  outReal = pathKey;
  auto hd = outReal.find("#d");
  if (hd != std::string::npos) {
    outReqDim = atoi(outReal.c_str() + hd + 2);
    outReal.resize(hd);
    if (outReqDim < 0)
      outReqDim = 0;
  }
  auto hp = outReal.find("#p");
  if (hp != std::string::npos) {
    outPage = atoi(outReal.c_str() + hp + 2);
    outReal.resize(hp);
  }
}

bool ffCanHandle(const char *ext) { return ext && _stricmp(ext, ".pdf") == 0; }

bool ffDecodeImage(const char *path, uint8_t **outPixels, int *outW, int *outH,
                   int *outOrigW, int *outOrigH) {
  if (!path || !outPixels || !outW || !outH)
    return false;
  *outPixels = nullptr;
  std::string real;
  int page, reqDim;
  splitPageKey(path, real, page, reqDim);
  if (page < 0)
    page = 0; // 无页键=物理条目=首页
  // #dM (#2983-R11): 目标渲染长边像素档 — 矢量重光栅化, 放大保清晰;
  // 无 #d 段=默认 150DPI 档 (向后兼容行为不变)
  uint8_t *px =
      reqDim > 0
          ? renderFilePage(real.c_str(), page, 0, reqDim, outW, outH,
                           "文件读取失败")
          : renderFilePage(real.c_str(), page, kDecodeDpi, 0, outW, outH,
                           "文件读取失败");
  if (!px)
    return false;
  *outPixels = px;
  if (outOrigW)
    *outOrigW = *outW; // PDF 矢量无固有像素尺寸, 原始尺寸=渲染尺寸
  if (outOrigH)
    *outOrigH = *outH;
  return true;
}

void ffFreePixels(void *pixels) {
  free(pixels); // 与 decode/extract 的 malloc 配对
}

// 宿主缩略图/低清快路径(#2962: decodeViaPlugin maxDim∈(0,2048] 优先本函数 —
// --gen-thumb[32,512]、预览条 256、displayQuickDim
// ~864-1500、enqueueQuickDecode 2048; Explorer 链 FccThumb.dll → fcc.exe
// --gen-thumb 亦落到这里): 惰性分块载入 + 只加载/渲染目标页(无页键=首页),
// 尺度不超过 kDecodeDpi 等效; 高清档(maxDim>2048)仍走 decode_image 全 DPI,
// 画质不变。
bool ffCreateThumbnail(const char *path, uint8_t **outPixels, int *outW,
                       int *outH, int maxDim) {
  if (!path || !outPixels || !outW || !outH || maxDim <= 0)
    return false;
  *outPixels = nullptr;
  std::string real;
  int page, reqDim;
  splitPageKey(path, real, page, reqDim);
  if (page < 0)
    page = 0; // 无页键条目缩略图=首页
  (void)reqDim; // #dM 档对缩略图无意义: maxDim 参数是宿主显式上限(钳150DPI)
  uint8_t *px =
      renderFilePage(real.c_str(), page, kDecodeDpi, maxDim, outW, outH);
  if (!px)
    return false;
  *outPixels = px; // malloc 输出, 宿主经 free_pixels(ffFreePixels)释放
  return true;
}

// 元数据: engine 常驻 doc(结构分块读) + 只加载首页取尺寸, 不做光栅化
bool ffGetMetadata(const char *path, char *outBuf, int outBufSize) {
  if (!path || !outBuf || outBufSize <= 0)
    return false;
  outBuf[0] = '\0';
  std::string real;
  int pageIgnored, dimIgnored;
  splitPageKey(path, real, pageIgnored, dimIgnored);
  return pdfengine::runWithDoc(
      real, pdfengine::DocUse::Clean, [&](FPDF_DOCUMENT doc) {
        bool ok = false;
        FPDF_PAGE page = FPDF_LoadPage(doc, 0);
        pdfengine::statAddPageLoad();
        if (page) {
          const double w = FPDF_GetPageWidth(page);
          const double h = FPDF_GetPageHeight(page);
          snprintf(
              outBuf, (size_t)outBufSize,
              "{\"pages\":%d,\"widthPt\":%.1f,\"heightPt\":%.1f,\"dpi\":%.0f}",
              FPDF_GetPageCount(doc), w, h, kDecodeDpi);
          FPDF_ClosePage(page);
          ok = true;
        }
        return ok;
      });
}

// 页数(宿主扫描期每个 PDF 调一次): engine 常驻 doc 只解析结构(xref/页树),
// 不加载页不渲染
int ffPageCount(const char *path) {
  if (!path)
    return 0;
  if (s_fccHost)
    s_fccHost->log("[pdf][pg] ffPageCount called: %s", path);
  std::string real;
  int pageIgnored, dimIgnored;
  splitPageKey(path, real, pageIgnored, dimIgnored);
  return pdfengine::runWithDoc(
      real, pdfengine::DocUse::Clean,
      [](FPDF_DOCUMENT doc) { return FPDF_GetPageCount(doc); });
}

// 指定页提取(看图/编辑入口): engine 常驻 doc 只渲染该页。path 含 #dM 段时
// (#2983-R11) 按目标长边像素档光栅化(宿主升档请求, 宿主缓存键含 #dM 天然
// 分辨率隔离); 无段=默认 150DPI 档(语义不变)
bool ffExtractPage(const char *path, int pageIndex, uint8_t **outPixels,
                   int *outW, int *outH) {
  if (!path || !outPixels || !outW || !outH || pageIndex < 0)
    return false;
  *outPixels = nullptr;
  std::string real;
  int pageIgnored, reqDim;
  splitPageKey(path, real, pageIgnored, reqDim); // 页号以参数为准, 剥#pN#dM
  uint8_t *px =
      reqDim > 0
          ? renderFilePage(real.c_str(), pageIndex, 0, reqDim, outW, outH)
          : renderFilePage(real.c_str(), pageIndex, kDecodeDpi, 0, outW, outH);
  if (!px)
    return false;
  *outPixels = px;
  return true;
}

const FccFileFormatPluginFuncs kFileFormatFuncs = {
    ffCanHandle,       // can_handle
    ffDecodeImage,     // decode_image
    ffFreePixels,      // free_pixels
    nullptr,           // encode_image: PDF 写出非 PDFium 能力, 不支持
    ffGetMetadata,     // get_metadata
    ffCreateThumbnail, // create_thumbnail
    nullptr,           // decode_audio
    nullptr,           // free_audio
    nullptr,           // convert_file
    ffExtractPage,     // extract_page
    ffPageCount,       // page_count
    // v47(#2938): 通用编辑提供者协议
    pdfbridge::makeEditProject,  // make_edit_project
    pdfbridge::saveBackToSource, // save_back_to_source
};

// ---------- 插件生命周期 ----------

bool pluginInit(const FccHostApi *host) {
  if (!host || host->version < FCC_PLUGIN_API_VERSION_MIN)
    return false;
  s_fccHost = host;
  // (#15332/#2944图像层) 宿主统一解码器注入: 写回侧 decodeLayerPixels 优先
  // 宿主解 webp/avif/png(宿主重存工程后像素条目为 AVIF/WebP, 插件仅自解
  // PNG)。契约(fcc_plugin_api.h v24): outBuf 宿主持有不可 free, 仅下次调用
  // 前有效 → 调用侧立即拷贝(decodeLayerPixels 已 rgba.assign 全量拷贝)。
  if (host->version >= 24 && host->decode_image_memory)
    pdfvec::setHostDecoder(host->decode_image_memory);
  // (#2971) PDFium 初始化+worker 池启动统一归 pdfengine(FPDF_InitLibrary
  // 在 worker 启动前主线程完成; 解码/预载/翻页/提取/stratum 全部经 engine
  // 并行派发, 废除旧全局串行锁)
  pdfengine::ensureEngine();
  s_pdfiumInited = true;

  // (#2941) 异步页渲染线程: 102 导航回调/翻页动作只投任务, 主线程 update
  // 收割推送 — 主线程不等待渲染(渲染在 engine worker 上并行)。
  s_pageThread = std::thread(pageRenderThreadMain);
  if (host->register_format(".pdf", 3)) { // category 3 = document/archive
    // (#2929 风主指示) 注册成功后插件自身负责系统级集成:
    // .pdf 文件类型注册 + 资源管理器缩略图 shellex (幂等, 失败仅日志不阻断加载)
    // (#2940) 集成完成后声明系统默认关联: 宿主走设置页勾选完全同链
    // (ProgID树→.ext默认→UserChoice+Hash 正式设默认); 「自动」总开关与
    // 用户意愿(已取消过的格式不再自动重关)由宿主内聚门控, 插件零配置
    // 知识。顺序: 自身集成先行建 ProgID 树(宿主设 UserChoice 前提),
    // kill-switch 生效时集成被跳过 → 本调用同样跳过。结果仅日志,
    // 任何返回值都不阻断插件加载。
    if (pdfsys::registerSystemIntegration(host) && host->version >= 48 &&
        host->register_system_association) {
      int rc = host->register_system_association(".pdf");
      host->log("[pdf] system default association rc=%d "
                "(0=fail 1=registered 2=already-fcc 3=skipped)",
                rc);
    }
  } else {
    host->log("[pdf] register_format(.pdf) rejected by host — skip system "
              "integration");
  }

  // 多页翻页 (v5 keybind action 保留供用户自定义绑定; 不再默认占用
  // PageDown/PageUp — #2927 曾与宿主 page_down_image 同键双触发(翻页+
  // 跳10%文件并存)。翻页现经导航事件统一接管, 见下方 input_register)
  host->keybind_register_action("pdf_next_page", "PDF 下一页", "PDF",
                                onKeybindPage, nullptr);
  host->keybind_register_action("pdf_prev_page", "PDF 上一页", "PDF",
                                onKeybindPage, nullptr);

  // (#2933) 订阅宿主导航事件: 多页 PDF 时接管"切换图片"导航优先在
  // 文档内翻页(→/←/PageDown/PageUp/Home/End/滚轮/infoBar 按钮等均
  // 生效); 末页/首页放行宿主切下一/上一文件
  host->input_register(onHostInputEvent, nullptr);

  // 页码角标 (v8 屏幕绘制)
  host->ui_register_draw(drawOverlay, nullptr);

  // i18n (v14): 翻译模板与 keybind 标签 — 六语言齐(zh_CN/en_US/ja_JP/fr_FR/
  // de_DE/es_ES); keybind 标签键=中文原文(宿主 keybind_system 经 _(description)
  // 显示, 缺失回退中文); page_label 译文保留两个 %d 占位符
  host->add_translation("zh_CN", "pdf.page_label", "第 %d / %d 页");
  host->add_translation("en_US", "pdf.page_label", "Page %d / %d");
  host->add_translation("ja_JP", "pdf.page_label", "%d / %d ページ");
  host->add_translation("fr_FR", "pdf.page_label", "Page %d / %d");
  host->add_translation("de_DE", "pdf.page_label", "Seite %d / %d");
  host->add_translation("es_ES", "pdf.page_label", "Página %d / %d");
  host->add_translation("zh_CN", "PDF 下一页", "PDF 下一页");
  host->add_translation("zh_CN", "PDF 上一页", "PDF 上一页");
  host->add_translation("en_US", "PDF 下一页", "PDF: Next Page");
  host->add_translation("en_US", "PDF 上一页", "PDF: Previous Page");
  host->add_translation("ja_JP", "PDF 下一页", "PDF: 次のページ");
  host->add_translation("ja_JP", "PDF 上一页", "PDF: 前のページ");
  host->add_translation("fr_FR", "PDF 下一页", "PDF : page suivante");
  host->add_translation("fr_FR", "PDF 上一页", "PDF : page précédente");
  host->add_translation("de_DE", "PDF 下一页", "PDF: Nächste Seite");
  host->add_translation("de_DE", "PDF 上一页", "PDF: Vorherige Seite");
  host->add_translation("es_ES", "PDF 下一页", "PDF: página siguiente");
  host->add_translation("es_ES", "PDF 上一页", "PDF: página anterior");

  host->log("[pdf] fcc_pdf_plugin v%s init OK (PDFium %s, decode DPI %.0f)",
            PDF_PLUGIN_VERSION_STR, kPdfiumVer, kDecodeDpi);
  return true;
}

void pluginShutdown() {
  // 先停渲染线程(可能正等 engine 任务返回 — engine 任务终将完成, 无死锁),
  // 再清 override, 最后停 engine(join 全部 worker + FPDF_DestroyLibrary)
  {
    std::lock_guard<std::mutex> lk(s_taskMutex);
    s_pageStop = true;
  }
  s_pageCV.notify_all();
  if (s_pageThread.joinable())
    s_pageThread.join();
  invalidatePagePipeline();
  clearOverrideIfActive();
  s_curSource.clear();
  s_curPage = 0;
  s_logicalPage.store(0);
  s_pageCount = 0;
  pdfengine::shutdownEngine();
  s_pdfiumInited = false;
  if (s_fccHost)
    s_fccHost->log("[pdf] fcc_pdf_plugin v%s shutdown", PDF_PLUGIN_VERSION_STR);
  s_fccHost = nullptr;
}

const FccPluginApi kPluginApi = {
    FCC_PLUGIN_API_VERSION,   // version
    FCC_CAT_FILE_FORMAT,      // category
    "fcc_pdf_plugin",         // name
    g_pdf_plugin_description, // description (CMake 生成, 尾部带 v版本号)
    pluginInit,               // init
    pluginShutdown,           // shutdown
    pluginUpdate,             // update
    &kFileFormatFuncs,        // funcs
    nullptr,                  // handle_command
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
};

} // namespace

extern "C" const FccPluginApi *fcc_plugin_get_api(void) { return &kPluginApi; }
#pragma comment(linker, "/export:fcc_plugin_get_api")
