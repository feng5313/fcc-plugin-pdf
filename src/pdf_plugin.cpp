// ============================================================================
// fcc_pdf_plugin.dll — fcc PDF 文件格式插件
// 渲染引擎: PDFium 160.0.8179.0 (BSD-3-Clause, Chrome 同款引擎)
//
// 功能:
//   - register_format(".pdf", category=3 document) → 宿主将 PDF 纳入文件列表
//   - decode_image:        首页 150 DPI 渲染为 RGBA (宿主解码管线调用)
//   - create_thumbnail:    按 maxDim 等比低分辨率快速渲染
//   - extract_page/page_count/get_metadata: API 完整性实现 (宿主当前未接线)
//   - 多页翻页(#2933): 订阅宿主导航事件(FCC_EVENT_NAVIGATE) — "切换图片"
//     (next/prev/page/first/last_image 键位/滚轮/按钮)优先在 PDF 文档内翻页,
//     末页/首页放行宿主切下一/上一文件; 翻页渲染异步线程出图(#2941: 主线程
//     同步渲染遇预载锁风暴饥饿冻结), update 收割推送 set_display_override
//     + 页码角标; pdf_next_page/pdf_prev_page keybind action 保留供自定义绑定
//   - v47 编辑提供者(#2938): make_edit_project(当前页→fcc 矢量工程) +
//     save_back_to_source(工程→PDF 写回) — 宿主编辑模式/保存钩子调用
// ============================================================================

#include "../api/fcc_plugin_api.h"
#include "pdf_system_integration.h"
#include "pdf_edit_bridge.h"
#include "pdf_vector_extract.h"
#include "pdf_vec_internal.h"
#include "pdf_version.h"

// windows.h 瘦身: 不引入 winsock (其 #define s_fccHost 等访问宏会污染标识符)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <fpdfview.h>

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr double kDecodeDpi = 150.0;  // decode_image / 翻页渲染 DPI
constexpr int    kMaxPixels = 8192;   // 单边像素上限 (超大页面防内存爆)
constexpr const char* kPdfiumVer = "160.0.8179.0";

const FccHostApi* s_fccHost = nullptr;
bool s_pdfiumInited = false;
std::mutex s_pdfiumMutex;  // PDFium 非线程安全: 宿主解码池线程与主线程翻页全调用串行

// ---- 翻页状态 (仅主线程读写: update/keybind/ui 回调) ----
std::string s_curSource;   // 当前打开的 PDF 路径 (空 = 非当前文件非 PDF)
int  s_pageCount = 0;      // 总页数
int  s_curPage   = 0;      // 当前页 0-based (已推送 override 的页)
bool s_overrideActive = false;
std::atomic<int> s_logicalPage{0};  // 最新请求页(导航边界计算依据; 推送后与 s_curPage 一致)

// ---- 异步页渲染 (#2941) ----
// 旧实现: 102 回调内主线程同步 lock(s_pdfiumMutex) 渲染全页 — 宿主预载线程
// (4-16 个, 邻居 PDF 全量 150DPI 渲染持同一锁数秒) 出图后恢复排队, 主线程
// 在锁上排队饥饿冻结(拖动/换页/编辑全无响应, 显示冻结残缺)。修复: 渲染移
// 后台线程, override 推送收敛到主线程 update(每帧收割); 102 回调只投任务
// 立即返回。单槽任务(连续翻页覆盖=去抖); gen 代次使文件切换后旧结果失效。
struct PageTask {
    std::string path;
    int  page = -1;
    uint64_t gen = 0;
};
struct PageResult {
    uint8_t* pixels = nullptr;  // malloc, 收割线程 free
    int  w = 0, h = 0;
    int  page = -1;
    uint64_t gen = 0;
    bool valid = false;
};
std::thread s_pageThread;                // 页渲染线程
std::mutex s_taskMutex;                  // 保护 s_pageTask/s_taskGen/s_pageStop
std::condition_variable s_pageCV;
bool s_pageTaskValid = false;
PageTask s_pageTask;
uint64_t s_taskGen = 0;                  // 文件切换/清理时 +1 → 在飞任务/结果作废
bool s_pageStop = false;
std::mutex s_resultMutex;                // 保护 s_pageResult (渲染线程写, 主线程收割)
PageResult s_pageResult;

// ---------- 基础工具 ----------

std::wstring utf8ToWide(const char* s) {
    if (!s || !*s) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

bool readFileAll(const char* utf8Path, std::vector<uint8_t>& out) {
    FILE* f = _wfopen(utf8ToWide(utf8Path).c_str(), L"rb");
    if (!f) return false;
    bool ok = false;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz > 0 && fseek(f, 0, SEEK_SET) == 0) {
            out.resize((size_t)sz);
            ok = fread(out.data(), 1, out.size(), f) == out.size();
        }
    }
    fclose(f);
    return ok;
}

// ---------- PDFium 渲染 (调用方须已持 s_pdfiumMutex) ----------
// maxDim > 0: 等比渲染使长边 <= maxDim (缩略图模式, 忽略 dpi)
// maxDim <= 0: 按 dpi 渲染页面
// 返回 malloc 分配的 RGBA 缓冲 (调用方 free), 失败返回 nullptr
uint8_t* renderPdfPageEx(const uint8_t* data, int size, int pageIndex,
                         double dpi, int maxDim, int* outW, int* outH) {
    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(data, size, nullptr);
    if (!doc) {
        if (s_fccHost) s_fccHost->log("[pdf] 文档打开失败 err=%lu (损坏或加密PDF): ",
                                FPDF_GetLastError());
        return nullptr;
    }
    uint8_t* result = nullptr;
    FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
    if (page) {
        const double wPt = FPDF_GetPageWidth(page);   // 单位: point (1/72 inch)
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt > 0.0 && hPt > 0.0) {
            int w, h;
            if (maxDim > 0) {
                const double scale = (double)maxDim / (wPt > hPt ? wPt : hPt);
                w = (int)(wPt * scale + 0.5);
                h = (int)(hPt * scale + 0.5);
            } else {
                w = (int)(wPt * dpi / 72.0 + 0.5);
                h = (int)(hPt * dpi / 72.0 + 0.5);
            }
            if (w < 1) w = 1;
            if (h < 1) h = 1;
            if (w > kMaxPixels) w = kMaxPixels;
            if (h > kMaxPixels) h = kMaxPixels;
            FPDF_BITMAP bmp = FPDFBitmap_Create(w, h, 0);  // BGRx 无 alpha
            if (bmp) {
                FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);  // PDF 透明区衬白底
                FPDF_RenderPageBitmap(bmp, page, 0, 0, w, h, 0, FPDF_ANNOT);
                const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                const int stride = FPDFBitmap_GetStride(bmp);
                uint8_t* dst = (uint8_t*)malloc((size_t)w * (size_t)h * 4);
                if (dst && src) {
                    for (int y = 0; y < h; ++y) {
                        const uint8_t* s = src + (size_t)y * (size_t)stride;
                        uint8_t* d = dst + (size_t)y * (size_t)w * 4;
                        for (int x = 0; x < w; ++x) {  // BGRx → RGBA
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
        s_fccHost->log("[pdf] 页面加载失败 page=%d (共 %d 页)",
                    pageIndex, FPDF_GetPageCount(doc));
    }
    FPDF_CloseDocument(doc);
    return result;
}

// ---------- 多页翻页 (主线程) ----------

void clearOverrideIfActive() {
    if (s_overrideActive && s_fccHost) {
        s_fccHost->clear_display_override();  // 宿主 memcpy 拷贝像素, 无缓冲所有权问题
        s_overrideActive = false;
    }
}

void loadPageCount(const char* path) {
    s_pageCount = 0;
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) return;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(buf.data(), (int)buf.size(), nullptr);
    if (doc) {
        s_pageCount = FPDF_GetPageCount(doc);
        FPDF_CloseDocument(doc);
    }
}

// 主线程: 投递页渲染任务(覆盖旧任务=连续翻页去抖), 立即返回
void requestPageRender(const std::string& path, int pageIndex) {
    {
        std::lock_guard<std::mutex> lk(s_taskMutex);
        s_pageTask.path = path;
        s_pageTask.page = pageIndex;
        s_pageTask.gen = s_taskGen;
        s_pageTaskValid = true;
    }
    s_pageCV.notify_one();
}

// 渲染线程: 取任务 → 读文件 → 持锁渲染 → 结果入槽(过期即弃)
// 全程不调用宿主显示类 API(set_display_override 仅主线程 update 收割);
// log(dbgPrint) 为宿主多线程安全日志。锁序: s_taskMutex/s_resultMutex 各自
// 独立短临界区, 持 s_pdfiumMutex 期间不获取二者 → 与 makeEditProject
// (s_bridgeMutex→s_pdfiumMutex)、预载线程(仅 s_pdfiumMutex)无循环等待。
void pageRenderThreadMain() {
    while (true) {
        PageTask task;
        {
            std::unique_lock<std::mutex> lk(s_taskMutex);
            s_pageCV.wait(lk, [] { return s_pageStop || s_pageTaskValid; });
            if (s_pageStop) return;
            task = s_pageTask;
            s_pageTaskValid = false;
        }
        std::vector<uint8_t> buf;
        if (!readFileAll(task.path.c_str(), buf)) {
            if (s_fccHost) s_fccHost->log("[pdf] 翻页读取文件失败: %s", task.path.c_str());
            continue;
        }
        int w = 0, h = 0;
        uint8_t* px = nullptr;
        {
            std::lock_guard<std::mutex> lk(s_pdfiumMutex);
            px = renderPdfPageEx(buf.data(), (int)buf.size(), task.page,
                                  kDecodeDpi, 0, &w, &h);
        }
        {   // 文件已切换 → 丢弃(锁序固定: result 持有期不取 taskMutex 以外锁)
            std::lock_guard<std::mutex> lk(s_taskMutex);
            if (task.gen != s_taskGen) { free(px); continue; }
        }
        if (!px) continue;  // 渲染失败: 保持当前显示页
        std::lock_guard<std::mutex> lk(s_resultMutex);
        if (s_pageResult.pixels) free(s_pageResult.pixels);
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
        if (!s_pageResult.valid) return;
        r = s_pageResult;
        s_pageResult = PageResult();
    }
    {
        std::lock_guard<std::mutex> lk(s_taskMutex);
        if (r.gen != s_taskGen) { free(r.pixels); return; }  // 过期结果
    }
    if (s_fccHost && s_fccHost->set_display_override(r.pixels, r.w, r.h)) {
        s_curPage = r.page;
        s_overrideActive = true;
        pdfbridge::setCurrentPage(r.page);  // v47 编辑桥: 编辑当前页跟随翻页
        if (s_fccHost)
            s_fccHost->log("[pdf] page %d/%d shown (%dx%d)", r.page + 1,
                           s_pageCount, r.w, r.h);
    }
    free(r.pixels);  // 宿主已 memcpy, 立即释放
}

// 主线程: 使在飞任务/未收割结果作废(文件切换或关闭 PDF 时)
void invalidatePagePipeline() {
    {
        std::lock_guard<std::mutex> lk(s_taskMutex);
        s_taskGen++;
        s_pageTaskValid = false;
    }
    std::lock_guard<std::mutex> lk(s_resultMutex);
    if (s_pageResult.pixels) free(s_pageResult.pixels);
    s_pageResult = PageResult();
}

void onKeybindPage(const char* action_id, void* /*userdata*/) {
    if (s_curSource.empty() || s_pageCount <= 1) return;
    const int next = s_logicalPage.load() +
                     (strcmp(action_id, "pdf_next_page") == 0 ? 1 : -1);
    if (next < 0 || next >= s_pageCount) return;
    s_logicalPage.store(next);
    requestPageRender(s_curSource, next);
}

// (#2933→v49重构) 宿主导航事件(FCC_EVENT_NAVIGATE): 多页文件已由宿主
// 列表逐页虚拟条目原生导航(键盘/信息栏/右键菜单/循环列表全链生效),
// 插件不再接管翻页 — 一律放行(返回 false)。保留订阅仅作未来扩展点。
bool onHostInputEvent(int event_type, int key, int /*x*/, int /*y*/,
                      int /*mods*/, void* /*userdata*/) {
    (void)key;
    if (event_type != FCC_EVENT_NAVIGATE) return false;
    return false;  // 列表逐页条目模式: 导航全由宿主原生完成
}

// 页码角标 (ui_register_draw 回调, 每帧)
void drawOverlay(void* /*userdata*/) {
    if (!s_fccHost || s_curSource.empty() || s_pageCount <= 0) {
        if (s_fccHost && s_fccHost->version >= 33) s_fccHost->ui_draw_set_active(false);
        return;
    }
    int sw = 0, sh = 0;
    s_fccHost->viewer_get_screen_size(&sw, &sh);
    if (sw > 0 && sh > 0) {
        const char* tmpl = s_fccHost->tr("pdf.page_label");
        if (!tmpl || strcmp(tmpl, "pdf.page_label") == 0) tmpl = "Page %d / %d";
        char text[64];
        snprintf(text, sizeof(text), tmpl, s_curPage + 1, s_pageCount);
        const bool v26 = s_fccHost->version >= 26;
        const float size = v26 ? s_fccHost->ui_px(15.0f) : 15.0f;
        const float x = v26 ? s_fccHost->ui_px(16.0f) : 16.0f;
        s_fccHost->draw_text_screen(nullptr, x, (float)sh - size * 1.8f, size,
                                 1.0f, 1.0f, 1.0f, 0.85f, text);
    }
    if (s_fccHost->version >= 33) s_fccHost->ui_draw_set_active(true);
}

void pluginUpdate(double /*curTime*/) {
    if (!s_fccHost) return;
    const char* cur = s_fccHost->get_current_file_path();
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
        if (hp != std::string::npos) curPhys.resize(hp);
    }
    const char* dot = strrchr(curPhys.c_str(), '.');
    const bool isPdf = dot && _stricmp(dot, ".pdf") == 0;
    if (isPdf) {
        if (s_curSource != curPhys) {  // 打开新 PDF: 清旧页 override, 页码回首页
            invalidatePagePipeline();
            clearOverrideIfActive();
            s_curSource = curPhys;
            s_curPage = 0;
            s_logicalPage.store(0);
            pdfbridge::setCurrentPage(0);  // 编辑桥同步首页
            loadPageCount(curPhys.c_str());
        } else {
            harvestPageResult();  // 收割后台页渲染结果 → 推送 override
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

// 拆虚拟页条目键: "path#pN"(N=0-based页号) → 物理路径+页号; 无后缀页=-1。
// 宿主多页列表的条目 source 串带页键, 所有文件入口统一先拆。
static void splitPageKey(const char* pathKey, std::string& outReal, int& outPage) {
    outReal.clear();
    outPage = -1;
    if (!pathKey) return;
    outReal = pathKey;
    auto hp = outReal.find("#p");
    if (hp != std::string::npos) {
        outPage = atoi(outReal.c_str() + hp + 2);
        outReal.resize(hp);
    }
}

bool ffCanHandle(const char* ext) {
    return ext && _stricmp(ext, ".pdf") == 0;
}

bool ffDecodeImage(const char* path, uint8_t** outPixels,
                   int* outW, int* outH, int* outOrigW, int* outOrigH) {
    if (!path || !outPixels || !outW || !outH) return false;
    *outPixels = nullptr;
    std::string real;
    int page;
    splitPageKey(path, real, page);
    if (page < 0) page = 0;  // 无页键=物理条目=首页
    std::vector<uint8_t> buf;
    if (!readFileAll(real.c_str(), buf)) {
        if (s_fccHost) s_fccHost->log("[pdf] 文件读取失败: %s", real.c_str());
        return false;
    }
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderPdfPageEx(buf.data(), (int)buf.size(), page, kDecodeDpi, 0, outW, outH);
    if (!px) return false;
    *outPixels = px;
    if (outOrigW) *outOrigW = *outW;  // PDF 矢量无固有像素尺寸, 原始尺寸=渲染尺寸
    if (outOrigH) *outOrigH = *outH;
    return true;
}

void ffFreePixels(void* pixels) {
    free(pixels);  // 与 decode/extract 的 malloc 配对
}

bool ffCreateThumbnail(const char* path, uint8_t** outPixels,
                       int* outW, int* outH, int maxDim) {
    if (!path || !outPixels || !outW || !outH || maxDim <= 0) return false;
    *outPixels = nullptr;
    std::string real;
    int page;
    splitPageKey(path, real, page);
    if (page < 0) page = 0;  // 无页键条目缩略图=首页
    std::vector<uint8_t> buf;
    if (!readFileAll(real.c_str(), buf)) return false;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderPdfPageEx(buf.data(), (int)buf.size(), page, 72.0, maxDim, outW, outH);
    if (!px) return false;
    *outPixels = px;
    return true;
}

bool ffGetMetadata(const char* path, char* outBuf, int outBufSize) {
    if (!path || !outBuf || outBufSize <= 0) return false;
    outBuf[0] = '\0';
    std::string real;
    int pageIgnored;
    splitPageKey(path, real, pageIgnored);
    std::vector<uint8_t> buf;
    if (!readFileAll(real.c_str(), buf)) return false;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(buf.data(), (int)buf.size(), nullptr);
    if (!doc) return false;
    bool ok = false;
    const int pages = FPDF_GetPageCount(doc);
    FPDF_PAGE page = FPDF_LoadPage(doc, 0);
    if (page) {
        const double w = FPDF_GetPageWidth(page);
        const double h = FPDF_GetPageHeight(page);
        snprintf(outBuf, (size_t)outBufSize,
                 "{\"pages\":%d,\"widthPt\":%.1f,\"heightPt\":%.1f,\"dpi\":%.0f}",
                 pages, w, h, kDecodeDpi);
        FPDF_ClosePage(page);
        ok = true;
    }
    FPDF_CloseDocument(doc);
    return ok;
}

int ffPageCount(const char* path) {
    if (!path) return 0;
    if (s_fccHost) s_fccHost->log("[pdf][pg] ffPageCount called: %s", path);
    std::string real;
    int pageIgnored;
    splitPageKey(path, real, pageIgnored);
    std::vector<uint8_t> buf;
    if (!readFileAll(real.c_str(), buf)) return 0;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(buf.data(), (int)buf.size(), nullptr);
    if (!doc) return 0;
    const int n = FPDF_GetPageCount(doc);
    FPDF_CloseDocument(doc);
    return n;
}

bool ffExtractPage(const char* path, int pageIndex,
                   uint8_t** outPixels, int* outW, int* outH) {
    if (!path || !outPixels || !outW || !outH || pageIndex < 0) return false;
    *outPixels = nullptr;
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) return false;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderPdfPageEx(buf.data(), (int)buf.size(), pageIndex,
                                  kDecodeDpi, 0, outW, outH);
    if (!px) return false;
    *outPixels = px;
    return true;
}

const FccFileFormatPluginFuncs kFileFormatFuncs = {
    ffCanHandle,        // can_handle
    ffDecodeImage,      // decode_image
    ffFreePixels,       // free_pixels
    nullptr,            // encode_image: PDF 写出非 PDFium 能力, 不支持
    ffGetMetadata,      // get_metadata
    ffCreateThumbnail,  // create_thumbnail
    nullptr,            // decode_audio
    nullptr,            // free_audio
    nullptr,            // convert_file
    ffExtractPage,      // extract_page
    ffPageCount,        // page_count
    // v47(#2938): 通用编辑提供者协议
    pdfbridge::makeEditProject,    // make_edit_project
    pdfbridge::saveBackToSource,   // save_back_to_source
};

// ---------- 插件生命周期 ----------

bool pluginInit(const FccHostApi* host) {
    if (!host || host->version < FCC_PLUGIN_API_VERSION_MIN) return false;
    s_fccHost = host;
    {
        std::lock_guard<std::mutex> lk(s_pdfiumMutex);
        FPDF_InitLibrary();
        s_pdfiumInited = true;
    }
    // (#2941) PDFium 统一互斥: 编辑提取(pdf_vector_extract/writeback 原先
    // 用 pdfvec 内部独立锁)与渲染/预载解码共用 s_pdfiumMutex — 消除并发
    // 调用非线程安全 PDFium 的数据竞争(内部状态损坏可致死循环卡死)。
    // 加载期单线程写入, 后续只读。
    pdfvec::setPdfiumLock(&s_pdfiumMutex);
    pdfvec::markPdfiumInited();  // 上方已 Init, 防 ensurePdfiumInit 重复初始化

    // (#2941) 异步页渲染线程: 102 导航回调/翻页动作只投任务, 主线程 update
    // 收割推送 — 主线程不再同步等 s_pdfiumMutex(预载线程持锁渲染风暴时
    // 主线程锁饥饿冻结: 拖动/换页/编辑全无响应)。
    s_pageThread = std::thread(pageRenderThreadMain);
    if (host->register_format(".pdf", 3)) {  // category 3 = document/archive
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
                      "(0=fail 1=registered 2=already-fcc 3=skipped)", rc);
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

    // i18n (v14): 翻译模板与 keybind 标签
    host->add_translation("zh_CN", "pdf.page_label", "第 %d / %d 页");
    host->add_translation("en_US", "pdf.page_label", "Page %d / %d");
    host->add_translation("ja_JP", "pdf.page_label", "%d / %d ページ");
    host->add_translation("zh_TW", "pdf.page_label", "第 %d / %d 頁");
    host->add_translation("en_US", "PDF 下一页", "PDF: Next Page");
    host->add_translation("en_US", "PDF 上一页", "PDF: Previous Page");
    host->add_translation("ja_JP", "PDF 下一页", "PDF: 次のページ");
    host->add_translation("ja_JP", "PDF 上一页", "PDF: 前のページ");

    host->log("[pdf] fcc_pdf_plugin v%s init OK (PDFium %s, decode DPI %.0f)",
              PDF_PLUGIN_VERSION_STR, kPdfiumVer, kDecodeDpi);
    return true;
}

void pluginShutdown() {
    // 先停渲染线程(可能正等 s_pdfiumMutex — 预载持锁者终将释放, 无死锁),
    // 再清 override 与 PDFium 库
    {
        std::lock_guard<std::mutex> lk(s_taskMutex);
        s_pageStop = true;
    }
    s_pageCV.notify_all();
    if (s_pageThread.joinable()) s_pageThread.join();
    invalidatePagePipeline();
    clearOverrideIfActive();
    s_curSource.clear();
    s_curPage = 0;
    s_logicalPage.store(0);
    s_pageCount = 0;
    {
        std::lock_guard<std::mutex> lk(s_pdfiumMutex);
        if (s_pdfiumInited) {
            FPDF_DestroyLibrary();
            s_pdfiumInited = false;
        }
    }
    if (s_fccHost) s_fccHost->log("[pdf] fcc_pdf_plugin v%s shutdown",
                                  PDF_PLUGIN_VERSION_STR);
    s_fccHost = nullptr;
}

const FccPluginApi kPluginApi = {
    FCC_PLUGIN_API_VERSION,  // version
    FCC_CAT_FILE_FORMAT,     // category
    "fcc_pdf_plugin",        // name
    g_pdf_plugin_description,  // description (CMake 生成, 尾部带 v版本号)
    pluginInit,              // init
    pluginShutdown,          // shutdown
    pluginUpdate,            // update
    &kFileFormatFuncs,       // funcs
    nullptr,                 // handle_command
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
};

}  // namespace

extern "C" const FccPluginApi* fcc_plugin_get_api(void) { return &kPluginApi; }
#pragma comment(linker, "/export:fcc_plugin_get_api")
