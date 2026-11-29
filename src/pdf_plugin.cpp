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
//     末页/首页放行宿主切下一/上一文件; set_display_override 渲染 + 页码角标;
//     pdf_next_page/pdf_prev_page keybind action 保留供用户自定义绑定
// ============================================================================

#include "../api/fcc_plugin_api.h"
#include "pdf_system_integration.h"

// windows.h 瘦身: 不引入 winsock (其 #define s_fccHost 等访问宏会污染标识符)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <fpdfview.h>

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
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
int  s_curPage   = 0;      // 当前页 0-based
bool s_overrideActive = false;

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

// 渲染第 pageIndex 页并推送给宿主 override 显示
void renderPageOverride(int pageIndex) {
    std::vector<uint8_t> buf;
    if (!readFileAll(s_curSource.c_str(), buf)) {
        if (s_fccHost) s_fccHost->log("[pdf] 翻页读取文件失败: %s", s_curSource.c_str());
        return;
    }
    int w = 0, h = 0;
    uint8_t* px = nullptr;
    {
        std::lock_guard<std::mutex> lk(s_pdfiumMutex);
        px = renderPdfPageEx(buf.data(), (int)buf.size(), pageIndex, kDecodeDpi, 0, &w, &h);
    }
    if (!px) return;
    if (s_fccHost && s_fccHost->set_display_override(px, w, h)) {
        s_curPage = pageIndex;
        s_overrideActive = true;
    }
    free(px);  // 宿主已 memcpy, 立即释放
}

void onKeybindPage(const char* action_id, void* /*userdata*/) {
    if (s_curSource.empty() || s_pageCount <= 1) return;
    const int next = s_curPage + (strcmp(action_id, "pdf_next_page") == 0 ? 1 : -1);
    if (next < 0 || next >= s_pageCount) return;
    renderPageOverride(next);
}

// (#2933) 宿主导航事件(FCC_EVENT_NAVIGATE): 当前文件为多页 PDF 时
// 优先在文档内翻页并接管导航; 末页/首页边界返回 false 放行宿主切换
// 文件(与宿主目录循环浏览语义一致: 翻完整本接下一文件)。非 PDF/单页
// 返回 false 零干预。主线程同步回调: 只做渲染 + set_display_override,
// 禁止调用宿主导航 API(防递归)。
bool onHostInputEvent(int event_type, int key, int /*x*/, int /*y*/,
                      int /*mods*/, void* /*userdata*/) {
    if (event_type != FCC_EVENT_NAVIGATE) return false;
    if (s_curSource.empty() || s_pageCount <= 1) return false;
    int target = -1;
    switch (key) {
        case 1: case 2:   target = s_curPage + 1;   break;  // next_image / page_down
        case -1: case -2: target = s_curPage - 1;   break;  // prev_image / page_up
        case 3:           target = s_pageCount - 1; break;  // last_image
        case -3:          target = 0;               break;  // first_image
        default:          return false;
    }
    if (target < 0 || target >= s_pageCount) return false;  // 边界: 放行切文件
    if (target != s_curPage) renderPageOverride(target);
    if (s_fccHost)
        s_fccHost->log("[pdf] nav override: nav=%d -> page %d/%d%s", key,
                       target + 1, s_pageCount,
                       target == s_curPage ? " (already)" : "");
    return true;  // 已接管(渲染异常由插件状态机处理, 不放行误切文件)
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
        if (!s_curSource.empty()) clearOverrideIfActive();
        s_curSource.clear();
        s_curPage = 0;
        s_pageCount = 0;
        return;
    }
    const char* dot = strrchr(cur, '.');
    const bool isPdf = dot && _stricmp(dot, ".pdf") == 0;
    if (isPdf) {
        if (s_curSource != cur) {  // 打开新 PDF: 清旧页 override, 页码回首页
            clearOverrideIfActive();
            s_curSource = cur;
            s_curPage = 0;
            loadPageCount(cur);
        }
    } else if (!s_curSource.empty()) {
        clearOverrideIfActive();
        s_curSource.clear();
        s_curPage = 0;
        s_pageCount = 0;
    }
}

// ---------- FccFileFormatPluginFuncs ----------

bool ffCanHandle(const char* ext) {
    return ext && _stricmp(ext, ".pdf") == 0;
}

bool ffDecodeImage(const char* path, uint8_t** outPixels,
                   int* outW, int* outH, int* outOrigW, int* outOrigH) {
    if (!path || !outPixels || !outW || !outH) return false;
    *outPixels = nullptr;
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) {
        if (s_fccHost) s_fccHost->log("[pdf] 文件读取失败: %s", path);
        return false;
    }
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderPdfPageEx(buf.data(), (int)buf.size(), 0, kDecodeDpi, 0, outW, outH);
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
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) return false;
    std::lock_guard<std::mutex> lk(s_pdfiumMutex);
    uint8_t* px = renderPdfPageEx(buf.data(), (int)buf.size(), 0, 72.0, maxDim, outW, outH);
    if (!px) return false;
    *outPixels = px;
    return true;
}

bool ffGetMetadata(const char* path, char* outBuf, int outBufSize) {
    if (!path || !outBuf || outBufSize <= 0) return false;
    outBuf[0] = '\0';
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) return false;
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
    std::vector<uint8_t> buf;
    if (!readFileAll(path, buf)) return 0;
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
    if (host->register_format(".pdf", 3)) {  // category 3 = document/archive
        // (#2929 风主指示) 注册成功后插件自身负责系统级集成:
        // .pdf 文件类型注册 + 资源管理器缩略图 shellex (幂等, 失败仅日志不阻断加载)
        pdfsys::registerSystemIntegration(host);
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

    host->log("[pdf] fcc_pdf_plugin init OK (PDFium %s, decode DPI %.0f)",
              kPdfiumVer, kDecodeDpi);
    return true;
}

void pluginShutdown() {
    clearOverrideIfActive();
    s_curSource.clear();
    s_curPage = 0;
    s_pageCount = 0;
    {
        std::lock_guard<std::mutex> lk(s_pdfiumMutex);
        if (s_pdfiumInited) {
            FPDF_DestroyLibrary();
            s_pdfiumInited = false;
        }
    }
    if (s_fccHost) s_fccHost->log("[pdf] fcc_pdf_plugin shutdown");
    s_fccHost = nullptr;
}

const FccPluginApi kPluginApi = {
    FCC_PLUGIN_API_VERSION,  // version
    FCC_CAT_FILE_FORMAT,     // category
    "fcc_pdf_plugin",        // name
    "PDF 文档查看 (PDFium 渲染, 多页文档, 切换图片优先翻页)",  // description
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
