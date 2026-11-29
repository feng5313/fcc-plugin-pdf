// test_pdf_writeback.cpp — fcc→PDF 写回测试(编辑闭环)
// 流程: gen_test_vector_pdf 生成矢量 PDF → extract → 模拟编辑(加曲线/删曲线/改色)
//   → objects 写回 → 重新 extract → 验证编辑生效(闭环)
// annot 模式: 原内容保留 + 批注计数验证
#include "../src/pdf_writeback.h"
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_fcc_format.h"
#include <cstdio>
#include <cmath>
#include <string>
#include <vector>
#include <filesystem>

using namespace pdfwb;
using namespace pdfvec;
using namespace pdffcc;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

static bool hasAnchor(const std::vector<FccCurve>& cs, double x, double y, double eps = 3e-3) {
    for (const auto& c : cs)
        for (size_t i = 0; i < c.xs.size(); i++)
            if (std::abs(c.xs[i] - x) <= eps && std::abs(c.ys[i] - y) <= eps) return true;
    return false;
}

// 曲线集中是否有指定填充色
static bool hasFillColor(const std::vector<FccCurve>& cs, uint8_t r, uint8_t g, uint8_t b) {
    for (const auto& c : cs)
        if (c.fill == 1 && c.c1[0] == r && c.c1[1] == g && c.c1[2] == b) return true;
    return false;
}
static bool hasStrokeColor(const std::vector<FccCurve>& cs, uint8_t r, uint8_t g, uint8_t b) {
    for (const auto& c : cs)
        if (c.fill == 0 && c.line[0] == r && c.line[1] == g && c.line[2] == b) return true;
    return false;
}

int main() {
    printf("=== pdf_writeback 单测 ===\n");
    // ---- 准备: 矢量 PDF → 工程副本(写回会改源, 用副本) ----
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "fcc_wb";
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    auto pdfPath = (tmp / "wb_test.pdf").string();
    {
        // 从 test 目录拷贝模板
        std::error_code ec;
        std::filesystem::copy_file("test_vector.pdf", pdfPath, ec);
        if (ec) { printf("[SKIP] test_vector.pdf 不存在\n"); return 2; }
    }
    ExtractOptions opt;
    opt.dpi = 96.0;
    FccProject proj;
    ExtractStats st0;
    CHECK(extractPdfPage(pdfPath, 0, proj, opt, &st0), "initial extract");
    size_t fillCount0 = proj.layers[1].curves.size();
    size_t strokeCount0 = proj.layers[2].curves.size();
    printf("  [info] 初始: fill=%zu stroke=%zu\n", fillCount0, strokeCount0);

    // ---- 模拟编辑 ----
    // 1. 填充层: 首条红色改青色; 追加一条新填充曲线(标记批注场景的"画框")
    auto& fills = proj.layers[1].curves;
    CHECK(fills.size() >= 2, "fills exist");
    if (fills.size() >= 2) {
        fills[1].c1[0] = 0; fills[1].c1[1] = 255; fills[1].c1[2] = 255;  // 红→青
        fills[1].c2[0] = 0; fills[1].c2[1] = 255; fills[1].c2[2] = 255;
        fills[1].line[0] = 0; fills[1].line[1] = 255; fills[1].line[2] = 255;
    }
    FccCurve mark;   // 新标记矩形(用户在 fcc 画的新框)
    mark.isRect = true;
    mark.xs = {0.30f, 0.40f, 0.40f, 0.30f};
    mark.ys = {0.30f, 0.30f, 0.40f, 0.40f};
    mark.fill = 1;
    mark.c1[0] = 0; mark.c1[1] = 255; mark.c1[2] = 0;     // 绿色标记
    mark.c2[0] = 0; mark.c2[1] = 255; mark.c2[2] = 0;
    mark.line[0] = 0; mark.line[1] = 255; mark.line[2] = 0;
    fills.push_back(mark);
    // 2. 描边层: 删 1 条(模拟用户删除)
    if (proj.layers[2].curves.size() > 1) proj.layers[2].curves.pop_back();
    size_t fillCount1 = fills.size();
    size_t strokeCount1 = proj.layers[2].curves.size();

    auto fccPath = (tmp / "wb_test.fcc").string();
    CHECK(saveFccProject(fccPath, proj), "save edited project");

    // ---- hasPdfEditSource ----
    std::string src;
    int pg = -1;
    CHECK(hasPdfEditSource(fccPath, &src, &pg), "has edit source");
    CHECK(pg == 0, "edit source page");

    // ---- objects 写回 ----
    WritebackStats wb;
    std::string outPdf;
    CHECK(writebackFccToPdf(fccPath, "objects", "", &outPdf, &wb), "objects writeback");
    printf("  [info] objects 写回: removed=%d written=%d\n", wb.pathsRemoved, wb.objectsWritten);
    CHECK(wb.pathsRemoved >= 7, "removed original paths");
    CHECK(wb.objectsWritten == (int)(fillCount1 + strokeCount1), "written = edited curves");
    CHECK(std::filesystem::file_size(pdfPath) > 500, "pdf rewritten non-trivial");
    CHECK(!std::filesystem::exists(pdfPath + ".fccwb.tmp"), "tmp cleaned");

    // ---- 闭环: 重新提取验证编辑生效 ----
    FccProject proj2;
    ExtractStats st1;
    CHECK(extractPdfPage(pdfPath, 0, proj2, opt, &st1), "re-extract after writeback");
    if (proj2.layers.size() == 3) {
        const auto& f2 = proj2.layers[1].curves;
        const auto& s2 = proj2.layers[2].curves;
        printf("  [info] 重提取: fill=%zu stroke=%zu\n", f2.size(), s2.size());
        CHECK(f2.size() == fillCount1, "fill count preserved");
        CHECK(s2.size() == strokeCount1, "stroke count preserved");
        CHECK(hasFillColor(f2, 0, 255, 255), "edited cyan fill roundtrip");
        CHECK(hasFillColor(f2, 0, 255, 0), "new green mark roundtrip");
        CHECK(hasAnchor(f2, 0.30, 0.30, 6e-3), "new mark anchor");
        CHECK(!hasFillColor(f2, 255, 0, 0), "original red replaced (重建语义)");
        // 原蓝描边矩形仍在(未删的描边保留)
        CHECK(hasStrokeColor(s2, 0, 0, 255), "blue stroke preserved");
    }
    // 文本仍在背景(ignored 计数)
    CHECK(st1.ignoredObjects >= 1, "text still in background");

    // ---- annot 模式: 原内容保留 + 批注叠加 ----
    // 用回原模板重新生成(内容未写回状态)
    auto pdfPath2 = (tmp / "wb_annot.pdf").string();
    {
        std::error_code ec;
        std::filesystem::copy_file("test_vector.pdf", pdfPath2, ec);
    }
    FccProject projA;
    CHECK(extractPdfPage(pdfPath2, 0, projA, opt, nullptr), "annot-mode base extract");
    // 只留 2 条曲线(小批注集): 一个矩形标记 + 一条开曲线墨迹
    FccProject projA2;
    projA2.canvasW = projA.canvasW;
    projA2.canvasH = projA.canvasH;
    FccLayer l;
    l.name = "标记";
    l.type = "curve";
    l.vectorMode = true;
    FccCurve r1;
    r1.isRect = true;
    r1.xs = {0.1f, 0.3f, 0.3f, 0.1f};
    r1.ys = {0.1f, 0.1f, 0.3f, 0.3f};
    r1.line[0] = 255; r1.line[3] = 255;
    l.curves.push_back(r1);
    FccCurve r2;   // 开曲线墨迹
    r2.open = true;
    r2.xs = {0.5f, 0.6f, 0.7f};
    r2.ys = {0.5f, 0.6f, 0.5f};
    r2.line[2] = 255;
    l.curves.push_back(r2);
    projA2.layers.push_back(std::move(l));
    auto fccA = (tmp / "wb_annot.fcc").string();
    CHECK(saveFccProject(fccA, projA2), "save annot project");
    WritebackStats wbA;
    CHECK(writebackFccToPdf(fccA, "annot", pdfPath2, &outPdf, &wbA), "annot writeback");
    CHECK(wbA.annotsWritten == 2, "2 annots written");
    CHECK(wbA.pathsRemoved == 0, "annot mode does not remove content");
    // 验证: 重新提取 — 原 8 PATH 仍在 + 批注存在(FPDFPage_GetAnnotCount)
    // extract 不删批注(只删 PATH) → 重提取 paths 应仍为 8
    FccProject projA3;
    ExtractStats stA;
    CHECK(extractPdfPage(pdfPath2, 0, projA3, opt, &stA), "re-extract annot pdf");
    CHECK(stA.pathsExtracted >= 7, "annot: original paths intact");

    // ---- 失败路径 ----
    WritebackStats wbf;
    CHECK(!writebackFccToPdf(fccA, "objects", "no_such.pdf", nullptr, &wbf), "missing pdf rejected");
    CHECK(!writebackFccToPdf("no_such.fcc", "objects", "", nullptr, &wbf), "missing fcc rejected");

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
