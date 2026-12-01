// pdf_edit_bridge.cpp — v47 编辑桥实现
// makeEditProject: (#2944) 全页提取(extractPdfAllPages: 所有页面数据进同一工程, 每图层
//   标注 page 归宿 + "P{n+1} "页 id 名称前缀)→工程落盘(源同目录 .fcc_cache/<stem>.fcc,
//   不可写回退 %TEMP%)→静态缓冲返回
// saveBackToSource: writebackFccToPdf(工程 metadata 定源/模式; 按图层 page 分发回各页)
#include "pdf_edit_bridge.h"
#include "pdf_vector_extract.h"
#include "pdf_vec_internal.h"
#include "pdf_writeback.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <mutex>
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfbridge {

static std::mutex s_bridgeMutex;
static int s_curPage = 0;

void setCurrentPage(int page) {
    std::lock_guard<std::mutex> lk(s_bridgeMutex);
    s_curPage = page;
}
int currentPage() {
    std::lock_guard<std::mutex> lk(s_bridgeMutex);
    return s_curPage;
}

// 静态结果缓冲(宿主立即拷贝; 锁保护串行调用)
static char s_projectBuf[1024];

const char* makeEditProject(const char* sourcePath) {
    if (!sourcePath || !*sourcePath) return nullptr;
    std::lock_guard<std::mutex> lk(s_bridgeMutex);
    s_projectBuf[0] = '\0';
    std::string pathStr(sourcePath);
    // (#2944/#2952) 惰性背景请求后缀:
    //   "#bg<N>"         → 完整整页背景(不删对象, 与看图 decode 完全同源)
    //   "#bgnt<N>"       → 去文字版(删全部顶层 TEXT; 兜底)
    //   "#bgrm<N>:<csv>" → 逐项去文字(#2952 单一显示谓词状态机: 只删 csv 所列
    //                      顶层 TEXT objIndex, 会话背景=原文−被编辑项, 画面=
    //                      背景∪文本层烘焙项; 未编辑项恒由 PDFium 渲染不重排)
    // PNG 落盘 → 路径返回(宿主解码建/回填 "P{N+1} PDF 背景"层;
    // 持锁序 bridge→pdfium 与全页提取一致无死锁)
    {
        auto bgPos = pathStr.find("#bg");
        if (bgPos != std::string::npos) {
            bool removeAllText = pathStr.compare(bgPos + 3, 2, "nt") == 0;
            bool rmMode = pathStr.compare(bgPos + 3, 2, "rm") == 0;
            size_t numOff = bgPos + 3 + ((removeAllText || rmMode) ? 2 : 0);
            int bgPage = atoi(pathStr.c_str() + numOff);
            std::string tag = "_bg.png";
            std::vector<int> rmObjs;
            if (rmMode) {
                size_t colon = pathStr.find(':', numOff);
                if (colon != std::string::npos) {
                    size_t q = colon + 1;
                    while (q < pathStr.size()) {
                        size_t comma = pathStr.find(',', q);
                        rmObjs.push_back(atoi(pathStr.c_str() + q));
                        if (comma == std::string::npos) break;
                        q = comma + 1;
                    }
                }
                // 缓存名含删除集签名: 不同删除集不得复用同一 PNG(陈旧=重影/消失)
                uint64_t h = 14695986419422450485ULL;
                for (int v : rmObjs) { h ^= (uint64_t)(unsigned)v; h *= 1099511628211ULL; }
                char tb[32];
                snprintf(tb, sizeof tb, "_rm%llx.png", (unsigned long long)h);
                tag = tb;
            } else if (removeAllText) {
                tag = "_bgnt.png";
            }
            pathStr.resize(bgPos);
            auto hashPos = pathStr.find("#p");       // 混合后缀防御剥离
            if (hashPos != std::string::npos) pathStr.resize(hashPos);
            if (bgPage < 0 || pathStr.empty()) return nullptr;
            pdfvec::PageBg bg;
            // (#15007) 编辑画布DPI与看图渲染kDecodeDpi(150)统一: 画布像素=看图位图分辨率, 编辑显示不再放大模糊
            if (!pdfvec::renderPageBackgroundOnly(pathStr, bgPage, 150.0, bg, removeAllText,
                                                  rmMode ? &rmObjs : nullptr)) {
                fprintf(stderr, "[pdf-bridge] 惰性背景渲染失败%s: %s p%d\n",
                        (removeAllText || rmMode) ? "(去文字)" : "", pathStr.c_str(), bgPage);
                return nullptr;
            }
            std::string png = pdffcc::encodePngRgba(bg.rgba, bg.w, bg.h);
            if (png.empty()) return nullptr;
            std::filesystem::path src(pathStr);
            std::error_code ec;
            auto cacheDir = src.parent_path() / ".fcc_cache";
            std::filesystem::create_directories(cacheDir, ec);
            std::filesystem::path out = cacheDir /
                (src.stem().string() + "_p" + std::to_string(bgPage) + tag);
            FILE* f = nullptr;
#ifdef _WIN32
            std::wstring wp(out.wstring());
            f = _wfopen(wp.c_str(), L"wb");
#else
            f = fopen(out.string().c_str(), "wb");
#endif
            if (!f) {   // 缓存目录不可写 → %TEMP% 回退
                out = std::filesystem::temp_directory_path(ec) /
                    (src.stem().string() + "_p" + std::to_string(bgPage) + tag);
                if (ec) return nullptr;
#ifdef _WIN32
                std::wstring wp2(out.wstring());
                f = _wfopen(wp2.c_str(), L"wb");
#else
                f = fopen(out.string().c_str(), "wb");
#endif
            }
            if (!f) return nullptr;
            size_t wn = fwrite(png.data(), 1, png.size(), f);
            fclose(f);
            if (wn != png.size()) return nullptr;
            if (out.string().size() >= sizeof s_projectBuf) return nullptr;
            strncpy(s_projectBuf, out.string().c_str(), sizeof s_projectBuf - 1);
            s_projectBuf[sizeof s_projectBuf - 1] = '\0';
            return s_projectBuf;
        }
    }
    // 页号来源: 宿主虚拟条目 source 串的 "#pN" 后缀(0-based, 翻页/预览条依赖的约定);
    // 无后缀 → 回退翻页同步页号(s_curPage, 本函数已持锁故直读变量不可调 currentPage())
    int entryPage = -1;
    {
        auto hashPos = pathStr.find("#p");
        if (hashPos != std::string::npos) {
            entryPage = atoi(pathStr.c_str() + hashPos + 2);
            pathStr.resize(hashPos);
        }
    }
    if (entryPage < 0) entryPage = s_curPage;
    std::filesystem::path src(pathStr);
    std::error_code ec;
    auto dir = src.parent_path();
    auto stem = src.stem().string();
    auto cacheDir = dir / ".fcc_cache";
    std::filesystem::path proj;
    bool cacheOk = std::filesystem::exists(dir, ec);
    if (cacheOk) {
        std::filesystem::create_directories(cacheDir, ec);
        if (ec) cacheOk = false;
    }
    if (cacheOk) {
        // 探测: 缓存目录可写(临时文件写删)
        auto probe = cacheDir / ".fcc_probe.tmp";
        FILE* f = nullptr;
#ifdef _WIN32
        std::wstring wp(probe.wstring());
        f = _wfopen(wp.c_str(), L"wb");
#else
        f = fopen(probe.string().c_str(), "wb");
#endif
        if (!f) cacheOk = false;
        else { fclose(f); std::filesystem::remove(probe, ec); }
    }
    if (cacheOk) {
        // (#2944) 全页工程: 一个 PDF 一个工程文件(页号只决定画布/背景, 不再入名)
        proj = cacheDir / (stem + ".fcc");
    } else {
        auto tmp = std::filesystem::temp_directory_path(ec);
        if (ec) return nullptr;
        proj = tmp / (stem + ".fcc");
    }
    // 转换(物理路径 + entryPage; 全页提取, 每图层带 page 归宿)
    pdfvec::ExtractOptions opt;
    opt.dpi = 150.0;   // (#15007) 与看图渲染kDecodeDpi(150)统一: 编辑画布=PDF页原生渲染分辨率
    pdffcc::FccProject projData;
    pdfvec::ExtractStats stats;
    if (!pdfvec::extractPdfAllPages(pathStr, entryPage, projData, opt, &stats)) {
        fprintf(stderr, "[pdf-bridge] 全页提取失败: %s entry=%d\n", pathStr.c_str(), entryPage);
        return nullptr;
    }
    if (!pdffcc::saveFccProject(proj.string(), projData)) {
        fprintf(stderr, "[pdf-bridge] 工程落盘失败: %s\n", proj.string().c_str());
        return nullptr;
    }
    fprintf(stderr, "[pdf-bridge] 编辑工程: %s entry=P%d pages=%d/%d "
                    "(fill=%d stroke=%d removed=%d failed=%d)\n",
            proj.string().c_str(), entryPage + 1, stats.pagesExtracted,
            stats.pagesExtracted + stats.pagesFailed,
            stats.curvesFill, stats.curvesStroke, stats.pathsRemoved, stats.pagesFailed);
    if (proj.string().size() >= sizeof s_projectBuf) return nullptr;
    strncpy(s_projectBuf, proj.string().c_str(), sizeof s_projectBuf - 1);
    s_projectBuf[sizeof s_projectBuf - 1] = '\0';
    return s_projectBuf;
}

int saveBackToSource(const char* sourcePath, const char* projectPath) {
    if (!sourcePath || !projectPath) return 0;
    // 剥离虚拟页后缀 #pN: 写回按物理 PDF 文件操作(工程 metadata + 图层 page 定页)
    std::string real(sourcePath);
    {
        auto hashPos = real.find("#p");
        if (hashPos != std::string::npos) real.resize(hashPos);
    }
    // 写回模式: 工程 metadata fcc_writeback_mode(默认 objects)
    std::string mode = "objects";
    {
        pdffcc::FccProjectIn in;
        if (pdffcc::loadFccProjectCurves(projectPath, in)) {
            auto pos = in.metadataJson.find("\"fcc_writeback_mode\"");
            if (pos != std::string::npos) {
                auto colon = in.metadataJson.find(':', pos);
                if (colon != std::string::npos) {
                    auto q1 = in.metadataJson.find('\"', colon);
                    auto q2 = q1 == std::string::npos ? std::string::npos
                            : in.metadataJson.find('\"', q1 + 1);
                    if (q1 != std::string::npos && q2 != std::string::npos)
                        mode = in.metadataJson.substr(q1 + 1, q2 - q1 - 1);
                }
            }
        }
    }
    pdfwb::WritebackStats st;
    std::string outPdf;
    bool ok = pdfwb::writebackFccToPdf(projectPath, mode, real.c_str(), &outPdf, &st);
    fprintf(stderr, "[pdf-bridge] 写回 %s(%s): %s (pages=%d created=%d skipped=%d unmodified=%d "
                    "removed=%d objects=%d annots=%d)\n",
            sourcePath, mode.c_str(), ok ? "成功" : "失败",
            st.pagesWritten, st.pagesCreated, st.pagesSkipped, st.pagesUnmodified,
            st.pathsRemoved, st.objectsWritten, st.annotsWritten);
    return ok ? 1 : 0;
}

} // namespace pdfbridge
