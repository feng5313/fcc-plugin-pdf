// pdf_edit_bridge.cpp — v47 编辑桥实现
// makeEditProject: extractPdfPage(当前页)→工程落盘(源同目录 <stem>_pageN.fcc,
//   不可写回退 %TEMP%)→静态缓冲返回
// saveBackToSource: writebackFccToPdf(工程 metadata 定源/模式)
#include "pdf_edit_bridge.h"
#include "pdf_vector_extract.h"
#include "pdf_writeback.h"
#include <cstdio>
#include <cstring>
#include <string>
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
    int page = s_curPage;
    // 工程路径: 源目录 .fcc_cache\<stem>_pageN.fcc (与宿主编辑缓存目录惯例一致,
    // 不在源目录留可见文件); 目录不可写/创建失败 → %TEMP% 回退
    std::filesystem::path src(sourcePath);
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
        proj = cacheDir / (stem + "_page" + std::to_string(page) + ".fcc");
    } else {
        auto tmp = std::filesystem::temp_directory_path(ec);
        if (ec) return nullptr;
        proj = tmp / (stem + "_page" + std::to_string(page) + ".fcc");
    }
    // 转换
    pdfvec::ExtractOptions opt;
    opt.dpi = 96.0;
    pdffcc::FccProject projData;
    pdfvec::ExtractStats stats;
    if (!pdfvec::extractPdfPage(sourcePath, page, projData, opt, &stats)) {
        fprintf(stderr, "[pdf-bridge] 提取失败: %s page=%d\n", sourcePath, page);
        return nullptr;
    }
    if (!pdffcc::saveFccProject(proj.string(), projData)) {
        fprintf(stderr, "[pdf-bridge] 工程落盘失败: %s\n", proj.string().c_str());
        return nullptr;
    }
    fprintf(stderr, "[pdf-bridge] 编辑工程: %s (fill=%d stroke=%d removed=%d)\n",
            proj.string().c_str(), stats.curvesFill, stats.curvesStroke, stats.pathsRemoved);
    if (proj.string().size() >= sizeof s_projectBuf) return nullptr;
    strncpy(s_projectBuf, proj.string().c_str(), sizeof s_projectBuf - 1);
    s_projectBuf[sizeof s_projectBuf - 1] = '\0';
    return s_projectBuf;
}

int saveBackToSource(const char* sourcePath, const char* projectPath) {
    if (!sourcePath || !projectPath) return 0;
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
    bool ok = pdfwb::writebackFccToPdf(projectPath, mode, sourcePath, &outPdf, &st);
    fprintf(stderr, "[pdf-bridge] 写回 %s(%s): %s (removed=%d objects=%d annots=%d)\n",
            sourcePath, mode.c_str(), ok ? "成功" : "失败",
            st.pathsRemoved, st.objectsWritten, st.annotsWritten);
    return ok ? 1 : 0;
}

} // namespace pdfbridge
