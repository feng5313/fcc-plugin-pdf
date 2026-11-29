// test_pdf_vector_extract.cpp — PDF→fcc 矢量转换测试
// 前置: python gen_test_vector_pdf.py 生成 test_vector.pdf(400x300pt)
// 验证: 对象提取计数/FORM 递归矩阵/cm 变换/矩形检测/坐标归一化/背景剥离渲染/
//       工程落盘→曲线重读闭环/metadata
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_fcc_format.h"
#include <cstdio>
#include <cmath>
#include <string>
#include <vector>
#include <filesystem>

using namespace pdfvec;
using namespace pdffcc;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)
static bool feq(float a, float b, float eps = 2e-3f) { return std::abs(a - b) <= eps; }

// 在曲线集中找锚点(归一化容差匹配)
static bool hasAnchor(const std::vector<FccCurve>& cs, double x, double y, double eps = 3e-3) {
    for (const auto& c : cs)
        for (size_t i = 0; i < c.xs.size(); i++)
            if (std::abs(c.xs[i] - x) <= eps && std::abs(c.ys[i] - y) <= eps) return true;
    return false;
}

int main() {
    printf("=== pdf_vector_extract 单测 ===\n");
    std::string pdf = "test_vector.pdf";
    if (!std::filesystem::exists(pdf)) {
        printf("[SKIP] %s 不存在, 先运行 python test/gen_test_vector_pdf.py\n", pdf.c_str());
        return 2;
    }
    // ---- 提取 ----
    FccProject proj;
    ExtractStats stats;
    ExtractOptions opt;
    opt.dpi = 96.0;
    bool ok = extractPdfPage(pdf, 0, proj, opt, &stats);
    CHECK(ok, "extract ok");
    if (!ok) { printf("结果: 提取失败\n"); return 1; }

    printf("  [stats] paths=%d removed=%d fill=%d stroke=%d rects=%d forms=%d ignored=%d\n",
           stats.pathsExtracted, stats.pathsRemoved, stats.curvesFill, stats.curvesStroke,
           stats.rects, stats.formObjects, stats.ignoredObjects);

    // 画布: 400x300pt @96dpi → 533x400px
    CHECK(proj.canvasW == 533 && proj.canvasH == 400, "canvas 533x400");
    CHECK(proj.layers.size() == 3, "3 layers (bg+fill+stroke)");
    CHECK(proj.layers[0].type == "normal" && proj.layers[0].name == "PDF 背景", "bg layer");
    CHECK(proj.layers[0].rgba.size() == (size_t)533 * 400 * 4, "bg rgba size");
    CHECK(proj.layers[1].name == "矢量填充" && proj.layers[1].vectorMode, "fill layer");
    CHECK(proj.layers[2].name == "矢量描边" && proj.layers[2].vectorMode, "stroke layer");

    // 计数(弹性: PDFium 对象划分可能合并相邻同状态路径)
    CHECK(stats.pathsExtracted >= 7, "paths extracted >= 7");
    CHECK(stats.pathsRemoved >= 7, "paths removed >= 7");
    CHECK(stats.formObjects >= 1, "form recursed");
    CHECK(stats.ignoredObjects >= 1, "text ignored (in background)");
    const auto& fills = proj.layers[1].curves;
    const auto& strokes = proj.layers[2].curves;
    CHECK(fills.size() >= 4, "fill curves >= 4");
    CHECK(strokes.size() >= 5, "stroke curves >= 5");
    CHECK(stats.rects >= 4, "rects detected >= 4");

    // ---- 坐标抽样(归一化, y 翻转) ----
    // 红填充矩形 (50,50)-(130,110) → (0.125, 0.8333)-(0.325, 0.6333)
    CHECK(hasAnchor(fills, 0.125, 1.0 - 50.0 / 300.0), "red rect anchor p0");
    CHECK(hasAnchor(fills, 0.325, 1.0 - 110.0 / 300.0), "red rect anchor p2");
    // cm 平移矩形 (300+20, 200+10) → (0.8, 0.3)
    CHECK(hasAnchor(fills, 320.0 / 400.0, 1.0 - 210.0 / 300.0), "cm-shifted rect anchor");
    // 蓝描边矩形 (200,50)
    CHECK(hasAnchor(strokes, 0.5, 1.0 - 50.0 / 300.0), "blue rect anchor");
    // 折线 (200,150)→(250,200)→(300,150)
    CHECK(hasAnchor(strokes, 200.0 / 400.0, 1.0 - 150.0 / 300.0), "polyline p0");
    CHECK(hasAnchor(strokes, 0.625, 1.0 - 200.0 / 300.0), "polyline p1");
    // 贝塞尔 (50,250)→(200,250): 采样点存在
    CHECK(hasAnchor(strokes, 0.125, 1.0 - 250.0 / 300.0), "bezier start");
    CHECK(hasAnchor(strokes, 0.5, 1.0 - 250.0 / 300.0), "bezier end");
    // FORM 内线 (5,5)→(35,35) 矩阵 [2 0 0 2 50 220] → (60,230),(120,290)
    CHECK(hasAnchor(strokes, 60.0 / 400.0, 1.0 - 230.0 / 300.0), "form line p0");
    CHECK(hasAnchor(strokes, 120.0 / 400.0, 1.0 - 290.0 / 300.0), "form line p1");

    // ---- 样式抽样 ----
    bool foundBlueStroke = false, foundRedFill = false;
    for (const auto& c : strokes) {
        if (c.fill == 0 && c.line[2] == 255 && c.line[1] == 0 && c.line[0] == 0 && c.size > 2.4f && c.size < 2.9f)
            foundBlueStroke = true;   // 2pt → 2*96/72 = 2.67px
    }
    for (const auto& c : fills) {
        if (c.fill == 1 && c.c1[0] == 255 && c.c1[1] == 0 && c.c1[2] == 0)
            foundRedFill = true;
    }
    CHECK(foundBlueStroke, "blue stroke style (width 2pt)");
    CHECK(foundRedFill, "red fill style");

    // ---- 背景剥离验证: 背景应只有文本+白底(无矢量色块) ----
    // 检查背景中蓝色像素(RGB 0,0,255)应不存在(蓝矩形已剥离)
    {
        const auto& bg = proj.layers[0].rgba;
        int bluePx = 0, nonWhite = 0;
        for (size_t i = 0; i < bg.size(); i += 4) {
            if (bg[i] == 0 && bg[i+1] == 0 && bg[i+2] == 255) bluePx++;
            if (bg[i] < 250 || bg[i+1] < 250 || bg[i+2] < 250) nonWhite++;
        }
        CHECK(bluePx == 0, "background has no blue rect (stripped)");
        CHECK(nonWhite > 10, "background has text pixels");
        printf("  [info] bg nonWhite px = %d\n", nonWhite);
    }

    // ---- 落盘+重读闭环 ----
    auto tmp = std::filesystem::temp_directory_path() / "fcc_vec_extract";
    std::filesystem::create_directories(tmp);
    auto fccPath = (tmp / "vector_test.fcc").string();
    CHECK(saveFccProject(fccPath, proj), "save fcc project");
    printf("  [info] fcc size = %zu\n", std::filesystem::file_size(fccPath));
    FccProjectIn in;
    CHECK(loadFccProjectCurves(fccPath, in), "reload project");
    CHECK(in.canvasW == 533 && in.canvasH == 400, "reload canvas");
    CHECK(in.layers.size() == 3, "reload 3 layers");
    if (in.layers.size() == 3) {
        CHECK(in.layers[1].curves.size() == fills.size(), "reload fill curves count");
        CHECK(in.layers[2].curves.size() == strokes.size(), "reload stroke curves count");
        CHECK(hasAnchor(in.layers[2].curves, 60.0 / 400.0, 1.0 - 230.0 / 300.0), "reload form line anchor");
        CHECK(in.layers[1].vectorMode && in.layers[2].vectorMode, "reload vector mode");
    }
    // metadata
    CHECK(proj.metadataJson.find("pdf_edit_source") != std::string::npos, "metadata pdf_edit_source");
    CHECK(proj.metadataJson.find("\"pdf_page\":0") != std::string::npos, "metadata page");
    CHECK(in.metadataJson.find("pdf_edit_source") != std::string::npos, "reload metadata");

    // ---- 空页/坏文件容错 ----
    FccProject bad;
    CHECK(!extractPdfPage("no_such_file.pdf", 0, bad, opt, nullptr), "missing file rejected");
    CHECK(!extractPdfPage(pdf, 99, bad, opt, nullptr), "bad page index rejected");

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
