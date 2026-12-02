// ============================================================================
// fcc_pdf_plugin.dll — fcc PDF 文件格式插件
// 渲染引擎: PDFium 160.0.8179.0 (BSD-3-Clause, Chrome 同款引擎)
//
// 功能:
//   - register_format(".pdf", category=3 document) → 宿主将 PDF 纳入文件列表
//   - decode_image:        目标页 150 DPI 渲染为 RGBA (宿主解码管线调用)
//   - create_thumbnail:    (#2962 宿主已接线) maxDim∈(0,2048] 低清快路径 —
//                          宿主 decodeViaPlugin 优先本函数, Explorer 缩略图链
//                          FccThumb.dll → fcc.exe --gen-thumb 亦落到此处
//   - extract_page/page_count/get_metadata: API 完整性实现(宿主按需调用)
//   - 文档访问统一走 LazyPdf(#2965): FPDF_FILEACCESS 分块回调按需取字节,
//     禁止整档读入内存 — 扫描版几十 MB 档的缩略图/页数只付结构+目标页代价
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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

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

// ---------- 惰性文档加载 (#2965: FPDF_FILEACCESS 分块读, 禁止整档入内存) ----------
// PDFium 按结构需要取块(xref → 页树 → 目标页内容流/图像), 只有真正用到的字节
// 进内存; 文件句柄必须存活到 FPDF_CloseDocument 之后, 故 RAII 封装同生命周期。
// ⚠️ 调用方须已持 s_pdfiumMutex(PDFium 非线程安全, 取块回调也在锁内)。
class LazyPdf {
public:
    LazyPdf() = default;
    ~LazyPdf() { close(); }
    LazyPdf(const LazyPdf&) = delete;
    LazyPdf& operator=(const LazyPdf&) = delete;

    // 文件级失败(不存在/空/超 4GB) → false(readFailTag 非空时记读取失败日志);
    // 文档级失败(损坏/加密 PDF) → 恒记 err 日志(与旧 LoadMemDocument 同语义)
    bool open(const char* utf8Path, const char* readFailTag = nullptr) {
        close();
        FILE* f = _wfopen(utf8ToWide(utf8Path).c_str(), L"rb");
        if (!f) {
            if (readFailTag && s_fccHost) s_fccHost->log("[pdf] %s: %s", readFailTag, utf8Path);
            return false;
        }
        long long sz = 0;
        if (_fseeki64(f, 0, SEEK_END) == 0) sz = _ftelli64(f);
        _fseeki64(f, 0, SEEK_SET);
        if (sz <= 0 || sz > (long long)UINT32_MAX) {   // m_FileLen 为 32 位
            fclose(f);
            if (s_fccHost) s_fccHost->log("[pdf] 文件长度无效(%lld B, 分块读偏移上限 4GB): %s",
                                          sz, utf8Path);
            return false;
        }
        m_file = f;
        m_access.m_FileLen = (unsigned long)sz;
        m_access.m_GetBlock = readBlock;
        m_access.m_Param = this;
        m_doc = FPDF_LoadCustomDocument(&m_access, nullptr);
        if (!m_doc) {
            if (s_fccHost) s_fccHost->log("[pdf] 文档打开失败 err=%lu (损坏或加密PDF): %s",
                                          FPDF_GetLastError(), utf8Path);
            fclose(m_file);
            m_file = nullptr;
        }
        return m_doc != nullptr;
    }

    FPDF_DOCUMENT doc() const { return m_doc; }

    void close() {
        if (m_doc) { FPDF_CloseDocument(m_doc); m_doc = nullptr; }  // doc 先关(内部引用文件)
        if (m_file) { fclose(m_file); m_file = nullptr; }
    }

private:
    // PDFium 契约: 非 0 = 成功。返回实际读取字节数; 短读余部清零(输出确定)
    static int readBlock(void* param, unsigned long position,
                         unsigned char* pBuf, unsigned long size) {
        auto* self = static_cast<LazyPdf*>(param);
        if (!self->m_file || !pBuf || size == 0) return 0;
        if (_fseeki64(self->m_file, (long long)position, SEEK_SET) != 0) return 0;
        unsigned long got = 0;
        while (got < size) {
            const size_t n = fread(pBuf + got, 1, size - got, self->m_file);
            if (n == 0) break;   // EOF 或读错误
            got += (unsigned long)n;
        }
        if (got < size) memset(pBuf + got, 0, size - got);
        return got > (unsigned long)INT32_MAX ? INT32_MAX : (int)got;
    }

    FILE* m_file = nullptr;
    FPDF_FILEACCESS m_access = {};
    FPDF_DOCUMENT m_doc = nullptr;
};

// ---------- PDFium 渲染 (调用方须已持 s_pdfiumMutex) ----------
// maxDim > 0: 等比渲染使长边 <= maxDim, 且尺度不超过 dpi 等效(小页禁止放大超
//             dpi 口径 — #2962: 宿主快路径 maxDim 可达 2048, 放大会白烧像素)
// maxDim <= 0: 按 dpi 渲染页面
// 只加载/渲染 pageIndex 目标页。返回 malloc 分配的 RGBA 缓冲 (调用方 free),
// 失败返回 nullptr; doc 由调用方(LazyPdf)负责关闭
uint8_t* renderDocPage(FPDF_DOCUMENT doc, int pageIndex,
                       double dpi, int maxDim, int* outW, int* outH) {
    uint8_t* result = nullptr;
    FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
    if (page) {
        const double wPt = FPDF_GetPageWidth(page);   // 单位: point (1/72 inch)
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt > 0.0 && hPt > 0.0) {
            int w, h;
            if (maxDim > 0) {
                double scale = (double)maxDim / (wPt > hPt ? wPt : hPt);
                if (dpi > 0.0 && scale > dpi / 72.0) scale = dpi / 72.0;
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
    return result;
}

// 单一"打开文件 → 载入文档 → 渲染目标页"入口(惰性分块读)。失败返回 nullptr,
// 失败日志已在 LazyPdf/renderDocPage 内给出(readFailTag 仅补文件级失败)
uint8_t* renderFilePage(const char* utf8Path, int pageIndex, double dpi, int maxDim,
                        int* outW, int* outH, const char* readFailTag = nullptr) {
    LazyPdf pdf;
    if (!pdf.open(utf8Path, readFailTag)) return nullptr;
    return renderDocPage(pdf.doc(), pageIndex, dpi, maxDim, outW, outH);
}

// ---------- 多页翻页 (主线程) ----------

void clearOverrideIfActive() {
    if (s_overrideActive && s_fccHost) {
        s_fccHost->clear_display_override();  // 宿主 memcpy 拷贝像素, 无缓冲所有权问题
        s_overrideActive = false;
    }
}

// 打开新 PDF 时取页数: 惰性载入只解析结构(xref/页树), 不加载也不渲染任何页
void loadPageCount(const char* path) {
    s_pageCount = 0;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    LazyPdf pdf;
    if (!pdf.open(path)) return;
    s_pageCount = FPDF_GetPageCount(pdf.doc());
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

// 渲染线程: 取任务 → 持锁惰性载入并渲染目标页 → 结果入槽(过期即弃)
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
        int w = 0, h = 0;
        uint8_t* px = nullptr;
        {
            std::lock_guard<std::mutex> lk(s_pdfiumMutex);
            px = renderFilePage(task.path.c_str(), task.page, kDecodeDpi, 0, &w, &h,
                                "翻页读取文件失败");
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
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderFilePage(real.c_str(), page, kDecodeDpi, 0, outW, outH,
                                 "文件读取失败");
    if (!px) return false;
    *outPixels = px;
    if (outOrigW) *outOrigW = *outW;  // PDF 矢量无固有像素尺寸, 原始尺寸=渲染尺寸
    if (outOrigH) *outOrigH = *outH;
    return true;
}

void ffFreePixels(void* pixels) {
    free(pixels);  // 与 decode/extract 的 malloc 配对
}

// 宿主缩略图/低清快路径(#2962: decodeViaPlugin maxDim∈(0,2048] 优先本函数 —
// --gen-thumb[32,512]、预览条 256、displayQuickDim ~864-1500、enqueueQuickDecode
// 2048; Explorer 链 FccThumb.dll → fcc.exe --gen-thumb 亦落到这里):
// 惰性分块载入 + 只加载/渲染目标页(无页键=首页), 尺度不超过 kDecodeDpi 等效;
// 高清档(maxDim>2048)仍走 decode_image 全 DPI, 画质不变。
bool ffCreateThumbnail(const char* path, uint8_t** outPixels,
                       int* outW, int* outH, int maxDim) {
    if (!path || !outPixels || !outW || !outH || maxDim <= 0) return false;
    *outPixels = nullptr;
    std::string real;
    int page;
    splitPageKey(path, real, page);
    if (page < 0) page = 0;  // 无页键条目缩略图=首页
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);   // 全程持锁(取块回调也在锁内)
    uint8_t* px = renderFilePage(real.c_str(), page, kDecodeDpi, maxDim, outW, outH);
    if (!px) return false;
    *outPixels = px;  // malloc 输出, 宿主经 free_pixels(ffFreePixels)释放
    return true;
}

// 元数据: 惰性载入(结构分块读) + 只加载首页取尺寸, 不做光栅化
bool ffGetMetadata(const char* path, char* outBuf, int outBufSize) {
    if (!path || !outBuf || outBufSize <= 0) return false;
    outBuf[0] = '\0';
    std::string real;
    int pageIgnored;
    splitPageKey(path, real, pageIgnored);
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    LazyPdf pdf;
    if (!pdf.open(real.c_str())) return false;
    bool ok = false;
    const int pages = FPDF_GetPageCount(pdf.doc());
    FPDF_PAGE page = FPDF_LoadPage(pdf.doc(), 0);
    if (page) {
        const double w = FPDF_GetPageWidth(page);
        const double h = FPDF_GetPageHeight(page);
        snprintf(outBuf, (size_t)outBufSize,
                 "{\"pages\":%d,\"widthPt\":%.1f,\"heightPt\":%.1f,\"dpi\":%.0f}",
                 pages, w, h, kDecodeDpi);
        FPDF_ClosePage(page);
        ok = true;
    }
    return ok;  // LazyPdf 析构: 先 CloseDocument 再关文件
}

// 页数(宿主扫描期每个 PDF 调一次): 只解析结构(xref/页树), 不加载页不渲染
int ffPageCount(const char* path) {
    if (!path) return 0;
    if (s_fccHost) s_fccHost->log("[pdf][pg] ffPageCount called: %s", path);
    std::string real;
    int pageIgnored;
    splitPageKey(path, real, pageIgnored);
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    LazyPdf pdf;
    if (!pdf.open(real.c_str())) return 0;
    return FPDF_GetPageCount(pdf.doc());
}

// 指定页提取(看图/编辑入口): 惰性载入 + 只渲染该页, DPI/像素上限语义不变
bool ffExtractPage(const char* path, int pageIndex,
                   uint8_t** outPixels, int* outW, int* outH) {
    if (!path || !outPixels || !outW || !outH || pageIndex < 0) return false;
    *outPixels = nullptr;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderFilePage(path, pageIndex, kDecodeDpi, 0, outW, outH);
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
