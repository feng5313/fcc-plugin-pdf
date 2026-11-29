// test_pdf_edit_bridge.cpp — v47 编辑桥集成测试
// makeEditProject: 当前页→工程落盘(源同目录 _pageN.fcc)→静态缓冲
// saveBackToSource: 模式从工程 metadata fcc_writeback_mode 解析
#include "../src/pdf_edit_bridge.h"
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_fcc_format.h"
#include <cstdio>
#include <string>
#include <vector>
#include <filesystem>

using namespace pdfbridge;
using pdffcc::FccProjectIn;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

int main() {
    printf("=== pdf_edit_bridge 单测 ===\n");
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "fcc_bridge";
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    auto pdf = (tmp / "bridge_doc.pdf").string();
    std::error_code ec;
    std::filesystem::copy_file("test_vector.pdf", pdf, ec);
    if (ec) { printf("[SKIP] test_vector.pdf 缺失\n"); return 2; }

    // ---- makeEditProject ----
    setCurrentPage(0);
    const char* p1 = makeEditProject(pdf.c_str());
    CHECK(p1 && *p1, "makeEditProject returns path");
    if (p1) {
        std::string proj(p1);
        printf("  [info] project = %s\n", proj.c_str());
        auto expect = (tmp / "bridge_doc_page0.fcc").string();
        CHECK(proj == expect, "project path convention");
        CHECK(std::filesystem::exists(proj), "project file exists");
        // 工程内容: 3 层(背景+填充+描边)
        FccProjectIn in;
        CHECK(pdffcc::loadFccProjectCurves(proj, in), "reload project");
        CHECK(in.layers.size() == 3, "3 layers");
        CHECK(in.layers[1].curves.size() == 4, "fill curves");
        CHECK(in.layers[2].curves.size() == 5, "stroke curves");
        CHECK(in.metadataJson.find("fcc_edit_source") != std::string::npos, "edit source key");
    }
    // 静态缓冲稳定性(立即拷贝语义)
    setCurrentPage(0);
    const char* p2 = makeEditProject(pdf.c_str());
    CHECK(p2 && std::string(p2) == std::string(p1 ? p1 : ""), "static buffer stable");

    // ---- saveBackToSource(objects 默认模式) ----
    // 编辑工程: 加一条绿色标记矩形
    if (p1) {
        FccProjectIn in;
        pdffcc::loadFccProjectCurves(p1, in);
        // 重新组装可写工程(loadFccProjectCurves 只读曲线; 直接用写回原样数据+新层)
        // 简化: 手工构造带 metadata 的最小工程复用原曲线
        pdffcc::FccProject proj;
        proj.canvasW = in.canvasW;
        proj.canvasH = in.canvasH;
        for (const auto& l : in.layers) {
            pdffcc::FccLayer wl;
            wl.name = l.name;
            wl.type = l.type;
            wl.vectorMode = l.vectorMode;
            wl.visible = l.visible;
            wl.opacity = l.opacity;
            wl.curves = l.curves;
            proj.layers.push_back(std::move(wl));
        }
        // 新标记曲线(矩形描边)
        pdffcc::FccCurve mark;
        mark.isRect = true;
        mark.xs = {0.6f, 0.9f, 0.9f, 0.6f};
        mark.ys = {0.05f, 0.05f, 0.25f, 0.25f};
        mark.line[0] = 255; mark.line[1] = 0; mark.line[2] = 0;
        proj.layers[2].curves.push_back(mark);
        proj.metadataJson = in.metadataJson;
        CHECK(pdffcc::saveFccProject(p1, proj), "save edited project");

        int rc = saveBackToSource(pdf.c_str(), p1);
        CHECK(rc == 1, "saveBackToSource objects mode");
        // 重提取: stroke +1
        pdfvec::ExtractOptions opt;
        opt.dpi = 96.0;
        pdffcc::FccProject re;
        pdfvec::ExtractStats st;
        CHECK(pdfvec::extractPdfPage(pdf, 0, re, opt, &st), "re-extract");
        CHECK(re.layers.size() == 3 && re.layers[2].curves.size() == 6, "stroke+mark after writeback");
    }

    // ---- annot 模式(metadata fcc_writeback_mode) ----
    {
        auto pdfA = (tmp / "bridge_annot.pdf").string();
        std::filesystem::copy_file("test_vector.pdf", pdfA, ec);
        setCurrentPage(0);
        const char* pa = makeEditProject(pdfA.c_str());
        CHECK(pa && *pa, "annot-mode project");
        if (pa) {
            FccProjectIn in;
            pdffcc::loadFccProjectCurves(pa, in);
            pdffcc::FccProject proj;
            proj.canvasW = in.canvasW;
            proj.canvasH = in.canvasH;
            pdffcc::FccLayer l;
            l.name = "批注";
            l.type = "curve";
            l.vectorMode = true;
            pdffcc::FccCurve r;
            r.isRect = true;
            r.xs = {0.2f, 0.5f, 0.5f, 0.2f};
            r.ys = {0.2f, 0.2f, 0.5f, 0.5f};
            r.line[0] = 255;
            l.curves.push_back(r);
            proj.layers.push_back(std::move(l));
            // metadata: 源 + annot 模式
            std::string p = pdfA;
            for (auto& c : p) if (c == '\\') c = '/';
            proj.metadataJson = "{\"fcc_edit_source\":\"" + p +
                "\",\"fcc_writeback_mode\":\"annot\"}";
            CHECK(pdffcc::saveFccProject(pa, proj), "save annot project");
            int rc = saveBackToSource(pdfA.c_str(), pa);
            CHECK(rc == 1, "saveBackToSource annot mode");
            // 重提取: 原 8 PATH 保留(批注不删内容)
            pdffcc::FccProject re;
            pdfvec::ExtractStats st;
            pdfvec::ExtractOptions opt;
            opt.dpi = 96.0;
            CHECK(pdfvec::extractPdfPage(pdfA, 0, re, opt, &st), "annot re-extract");
            CHECK(st.pathsExtracted >= 7, "annot: original content intact");
        }
    }

    // ---- 失败路径 ----
    CHECK(makeEditProject("no_such.pdf") == nullptr, "missing file → null");
    CHECK(saveBackToSource("no_such.pdf", "no.fcc") == 0, "missing files → 0");
    CHECK(makeEditProject("") == nullptr, "empty path → null");

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
