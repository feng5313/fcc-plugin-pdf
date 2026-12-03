// test_pdf_vector_extract.cpp — PDF→fcc 矢量转换测试
// 前置: python gen_test_vector_pdf.py 生成 test_vector.pdf(400x300pt)
// 验证: 对象提取计数/FORM 递归矩阵/cm 变换/矩形检测/坐标归一化/背景剥离渲染/
//       工程落盘→曲线重读闭环/metadata
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_vec_internal.h"    // (#2968) objIsImage/objExtractable: 分段权威断言
#include "../src/pdf_fcc_format.h"
#include "../3rd/pdfium/include/fpdf_edit.h"   // (#2968) 顶层对象枚举
#include <cstdio>
#include <cmath>
#include <algorithm>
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

// (#2968/#2983-R6 z序断言) 带锚层: 组内 objIdx 严格升序; **同类型**(curve/text)
// 跨层 objIdx 全局升序(重排并组只跨异类夹层, 同类型相对次序恒保持=连续区间),
// IMAGE 逐对象同理。跨类型层的 objIdx 区间允许穿插(R6 不相交重排语义)。
static bool stackOrderedByObjIdx(const std::vector<FccLayer>& layers, int page) {
    int prevC = -1, prevT = -1, prevI = -1;
    for (const auto& l : layers) {
        if (page >= 0 && l.page != page) continue;
        if (l.objIdx.empty()) continue;
        for (size_t i = 1; i < l.objIdx.size(); i++)
            if (l.objIdx[i] <= l.objIdx[i - 1]) return false;
        int* prev = nullptr;
        if (l.type == "curve") prev = &prevC;
        else if (l.type == "text") prev = &prevT;
        else if (l.image) prev = &prevI;
        else continue;   // 背景层不参与 z 序断言
        if (l.objIdx[0] <= *prev) return false;
        *prev = l.objIdx.back();
    }
    return true;
}
static bool stackOrderedByObjIdx(const std::vector<FccLayerIn>& layers, int page) {
    int prevC = -1, prevT = -1, prevI = -1;
    for (const auto& l : layers) {
        if (page >= 0 && l.page != page) continue;
        if (l.objIdx.empty()) continue;
        for (size_t i = 1; i < l.objIdx.size(); i++)
            if (l.objIdx[i] <= l.objIdx[i - 1]) return false;
        int* prev = nullptr;
        if (l.type == "curve") prev = &prevC;
        else if (l.type == "text") prev = &prevT;
        else if (l.image) prev = &prevI;
        else continue;
        if (l.objIdx[0] <= *prev) return false;
        *prev = l.objIdx.back();
    }
    return true;
}

// ---- (#2983-R6) 整页合成逐像素 hash(重排前后视觉等价口径) ----
static uint64_t hashRgba(const std::vector<uint8_t>& v) {
    uint64_t h = 14695986419422450485ULL;
    for (size_t i = 0; i < v.size(); i++) { h ^= v[i]; h *= 1099511628211ULL; }
    return h;
}
// straight-alpha "over" 逐像素叠加(8bit, 与宿主合成同数学)
static void alphaOver(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src) {
    size_t n = std::min(dst.size(), src.size());
    for (size_t i = 0; i < n; i += 4) {
        const unsigned sa = src[i + 3];
        if (sa == 0) continue;
        if (sa == 255) { dst[i] = src[i]; dst[i+1] = src[i+1]; dst[i+2] = src[i+2]; dst[i+3] = 255; continue; }
        const unsigned inv = 255 - sa;
        dst[i]   = (uint8_t)((src[i]   * sa + dst[i]   * inv + 127) / 255);
        dst[i+1] = (uint8_t)((src[i+1] * sa + dst[i+1] * inv + 127) / 255);
        dst[i+2] = (uint8_t)((src[i+2] * sa + dst[i+2] * inv + 127) / 255);
        dst[i+3] = (uint8_t)(sa + dst[i+3] * inv / 255);
    }
}
// 逐对象 stratum 按给定顺序叠加到残底(删全部顶层对象口径): order=可成层对象序
static bool compositeByOrder(const std::string& pdf, int page, int nTop, double dpi,
                             const std::vector<int>& order, std::vector<uint8_t>& out) {
    std::vector<int> all;
    for (int i = 0; i < nTop; i++) all.push_back(i);
    PageBg bg;
    if (!renderPageBackgroundOnly(pdf, page, dpi, bg, false, &all)) return false;
    out = bg.rgba;
    for (int obj : order) {
        PageBg st;
        std::vector<int> keep{obj};
        if (!renderPageStratum(pdf, page, keep, bg.w, bg.h, dpi, st)) return false;
        alphaOver(out, st.rgba);
    }
    return true;
}
// 重排前后逐像素一致验证: 旧序=objIndex 升序(#2968 分组的有效叠放序), 新序=层栈
// flatten(组序+组内 objIdx 序)。二者为同一对象集排列, 倒置对仅"异类不相交"
// (墨迹含 2pt 边距无交 ⇒ AA 像素亦无交 ⇒ 逐像素恒等); hash 不等=重排引入视觉差
static void checkReorderPixelEquivalence(const std::string& pdf, int page, double dpi,
                                         const char* tag) {
    FPDF_DOCUMENT d = FPDF_LoadDocument(pdf.c_str(), nullptr);
    FPDF_PAGE pg = d ? FPDF_LoadPage(d, page) : nullptr;
    if (!pg) { if (d) FPDF_CloseDocument(d); printf("[SKIP] %s 页载入失败\n", tag); return; }
    const int nTop = FPDFPage_CountObjects(pg);
    std::vector<int> layerable;   // 可成层对象(与 extract 侧同判定), objIndex 升序
    for (int i = 0; i < nTop; i++) {
        FPDF_PAGEOBJECT o = FPDFPage_GetObject(pg, i);
        if (!o) continue;
        if (pdfvec::objIsImage(o) || pdfvec::objExtractable(o) ||
            FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) layerable.push_back(i);
    }
    // 基线: 未重排的干净全页渲染(也验证 stratum Clean 复用后 doc 不污染 — 末尾复比)
    PageBg full0;
    CHECK(renderPageBackgroundOnly(pdf, page, dpi, full0, false, nullptr),
          "R6 基线全页渲染");
    FPDF_ClosePage(pg);
    FPDF_CloseDocument(d);

    ExtractOptions opt; opt.dpi = dpi;
    FccProject proj; ExtractStats stt;
    CHECK(extractPdfPage(pdf, page, proj, opt, &stt), "R6 提取(新分组)");
    std::vector<int> newOrder;
    for (const auto& l : proj.layers) {
        if (l.type == "curve" || l.type == "text" || l.image)
            newOrder.insert(newOrder.end(), l.objIdx.begin(), l.objIdx.end());
    }
    std::vector<int> sortedNew = newOrder;
    std::sort(sortedNew.begin(), sortedNew.end());
    CHECK(sortedNew == layerable, "R6 新序对象集=可成层集(不丢不重)");

    std::vector<uint8_t> cOld, cNew;
    CHECK(compositeByOrder(pdf, page, nTop, dpi, layerable, cOld), "R6 旧序合成");
    CHECK(compositeByOrder(pdf, page, nTop, dpi, newOrder, cNew), "R6 新序合成");
    const uint64_t hOld = hashRgba(cOld), hNew = hashRgba(cNew);
    size_t diffBytes = 0; int maxDiff = 0;
    if (cOld.size() == cNew.size())
        for (size_t i = 0; i < cOld.size(); i++)
            if (cOld[i] != cNew[i]) { diffBytes++; maxDiff = std::max(maxDiff, std::abs((int)cOld[i] - (int)cNew[i])); }
    printf("  [info] R6 %s: 对象=%zu 层=%zu 旧序hash=%s 新序hash=%s diffBytes=%zu maxDiff=%d\n",
           tag, layerable.size(), proj.layers.size(), sigToHex(hOld).c_str(),
           sigToHex(hNew).c_str(), diffBytes, maxDiff);
    CHECK(hOld == hNew, "R6 重排前后整页合成逐像素 hash 一致");

    // doc Clean 池复用完整性: 大量 stratum 删渲后全页渲染仍 == 基线
    PageBg full1;
    CHECK(renderPageBackgroundOnly(pdf, page, dpi, full1, false, nullptr), "R6 复渲全页");
    CHECK(hashRgba(full1.rgba) == hashRgba(full0.rgba),
          "R6 stratum(Clean 复用)不污染 doc(复渲 hash == 基线)");
}

// (#2968 分段产层权威断言): PDFium 枚举构造期望可成层序列(CURVE/IMAGE/TEXT)的
// 连续同类分段 → curve/text 层数=对应段数(IMAGE 逐对象一层)且各层 objIdx 组
// 覆盖对象集与逐对象版完全相同(合并只减层数, 不丢不重不穿插)
struct ExpSeg { int kind; std::vector<int> objs; };   // kind: 0=CURVE 1=IMAGE 2=TEXT
static void expectedSegments(const std::string& pdf, int page, std::vector<ExpSeg>& out) {
    out.clear();
    FPDF_DOCUMENT d = FPDF_LoadDocument(pdf.c_str(), nullptr);
    FPDF_PAGE pg = d ? FPDF_LoadPage(d, page) : nullptr;
    if (!pg) { if (d) FPDF_CloseDocument(d); return; }
    const int n = FPDFPage_CountObjects(pg);
    std::vector<int> kind(n, -1);
    for (int i = 0; i < n; i++) {
        FPDF_PAGEOBJECT o = FPDFPage_GetObject(pg, i);
        if (!o) continue;
        if (pdfvec::objIsImage(o)) kind[i] = 1;
        else if (FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) kind[i] = 2;
        else if (pdfvec::objExtractable(o)) kind[i] = 0;
    }
    for (int i = 0; i < n; i++) {
        if (kind[i] < 0) continue;   // 不可成层(杂 FORM/SHADING): 留残底不产层
        if (!out.empty() && out.back().kind == kind[i] && kind[i] != 1)
            out.back().objs.push_back(i);   // 同类连续合并(IMAGE 除外)
        else
            out.push_back({kind[i], {i}});
    }
    FPDF_ClosePage(pg);
    FPDF_CloseDocument(d);
}

// (#2968) 分段层公共断言: curve/text 层带锚 + 分段结构 == 期望段表
static void checkSegmentLayers(const std::vector<FccLayer>& layers, int page,
                               const std::string& pdf, const char* tag) {
    bool anchored = true;
    for (const auto& l : layers) {
        if (l.page != page) continue;
        if ((l.type == "curve" || l.type == "text") && l.objIdx.empty()) anchored = false;
    }
    CHECK(anchored, "curve/text 层带对象锚 fcc_objidx(段 csv)");
    CHECK(stackOrderedByObjIdx(layers, page), tag);
    // 层数=段数 + 组覆盖对象集=逐对象版
    std::vector<ExpSeg> want;
    expectedSegments(pdf, page, want);
    size_t wantCurve = 0, wantText = 0, wantImg = 0;
    std::vector<int> wantAll, gotAll;
    for (const auto& s : want) {
        if (s.kind == 0) wantCurve++;
        else if (s.kind == 2) wantText++;
        else wantImg++;
        wantAll.insert(wantAll.end(), s.objs.begin(), s.objs.end());
    }
    size_t gotCurve = 0, gotText = 0, gotImg = 0;
    for (const auto& l : layers) {
        if (l.page != page && page >= 0) continue;
        if (l.type == "curve") gotCurve++;
        else if (l.type == "text") gotText++;
        else if (l.image) gotImg++;
        if (l.type == "curve" || l.type == "text" || l.image)
            gotAll.insert(gotAll.end(), l.objIdx.begin(), l.objIdx.end());
    }
    CHECK(gotCurve <= wantCurve, "curve 层数 <= 连续 CURVE 段数(#2968 分段 + R6 跨夹层只增合并)");
    CHECK(gotText <= wantText, "text 层数 <= 连续 TEXT 段数(#2968 分段 + R6 跨夹层只增合并)");
    CHECK(gotImg == wantImg, "image 层数 = IMAGE 对象数(逐对象一层, R6 不合并)");
    std::sort(wantAll.begin(), wantAll.end());
    std::sort(gotAll.begin(), gotAll.end());
    CHECK(gotAll == wantAll, "层组覆盖对象集 = 全部可成层对象(与逐对象版一致, 不丢不重)");
    printf("  [info] %s: 段数期望 curve=%zu text=%zu → 实际 curve=%zu text=%zu(合并降 %zu+%zu)\n",
           tag, wantCurve, wantText, gotCurve, gotText,
           wantCurve - gotCurve, wantText - gotText);
    CHECK(stackOrderedByObjIdx(layers, page), tag);
}

int main() {
    printf("=== pdf_vector_extract 单测 ===\n");
    pdfvec::ensurePdfiumInit();   // (#2968) expectedSegments 直调 PDFium 枚举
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
    // (#2968 分段合并产层) 层栈(底→顶) = [残底 "P1 PDF 背景"] + 可成层对象 z 序列
    // 的分段层: 连续 CURVE → "P{n} 矢量<首+1>[-<尾+1>]"(多对象名带范围); 连续 TEXT
    // → "P{n} 文本<首+1>[-<尾+1>]"; IMAGE 逐对象一层
    CHECK(proj.layers[0].type == "normal" && !proj.layers[0].image &&
          proj.layers[0].name == "P1 PDF 背景", "#2968 残底槽层位于层栈最底");
    size_t nCurve = 0, nText = 0;
    const FccLayer* bgL = nullptr; const FccLayer* txL = nullptr;
    for (const auto& l : proj.layers) {
        if (l.type == "curve") nCurve++;
        else if (l.type == "text") { nText++; if (!txL) txL = &l; }
        else if (!l.image) bgL = &l;
    }
    CHECK(nCurve >= 1, "#2968 curve 段层(连续同类合并)");
    CHECK(nText >= 1, "#2968 text 段层(#2947 文本对象成层)");
    checkSegmentLayers(proj.layers, 0, pdf, "#2983-R6 z序断言: 同类型层 objIndex 全局升序");
    CHECK(bgL && bgL->name == "P1 PDF 背景", "transparent bg layer");
    CHECK(bgL && bgL->rgba.size() == (size_t)533 * 400 * 4, "bg rgba size");
    CHECK(txL && !txL->textboxes.empty() && txL->page == 0, "text layer present (#2947)");
    CHECK(txL && !txL->objIdx.empty(), "#2968 文本层带对象锚(段 csv)");
    // (#2944) 页归宿标注 + 命名含页 id 前缀
    bool pageOk = true, nameOk = true;
    for (const auto& l : proj.layers) {
        if (l.page != 0) pageOk = false;
        if (l.name.compare(0, 3, "P1 ") != 0) nameOk = false;
    }
    CHECK(pageOk, "layers carry page=0");
    CHECK(nameOk, "every layer name carries P1 prefix");

    // 计数(弹性: PDFium 对象划分可能合并相邻同状态路径)
    // (#2951 同源架构) 背景=完整整页渲染, 不删对象 → pathsRemoved 恒 0
    CHECK(stats.pathsExtracted >= 7, "paths extracted >= 7");
    CHECK(stats.pathsRemoved == 0, "background render strips nothing (#2951 same-source)");
    CHECK(stats.formObjects >= 1, "form recursed");
    size_t textLayers = nText;   // (#2947) TEXT 对象不再计入 ignored, 独立成文本层
    // (#2968) 曲线按段合并到 curve 段层 → 汇总供坐标/样式抽样(拼接序=对象序)
    std::vector<FccCurve> curves;
    for (const auto& l : proj.layers)
        if (l.type == "curve") curves.insert(curves.end(), l.curves.begin(), l.curves.end());
    size_t fillN = 0, strokeN = 0;
    for (const auto& c : curves) (c.fill ? fillN : strokeN)++;
    CHECK(fillN >= 4, "fill curves >= 4");
    CHECK(strokeN >= 5, "stroke curves >= 5");
    CHECK(stats.rects >= 4, "rects detected >= 4");
    printf("  [info] #2968 curve段层=%zu text段层=%zu 曲线: fill=%zu stroke=%zu (共%zu)\n",
           nCurve, nText, fillN, strokeN, curves.size());

    // ---- 坐标抽样(归一化, y 翻转; 填充+描边合并在 under 层) ----
    // 红填充矩形 (50,50)-(130,110) → (0.125, 0.8333)-(0.325, 0.6333)
    CHECK(hasAnchor(curves, 0.125, 1.0 - 50.0 / 300.0), "red rect anchor p0");
    CHECK(hasAnchor(curves, 0.325, 1.0 - 110.0 / 300.0), "red rect anchor p2");
    // cm 平移矩形 (300+20, 200+10) → (0.8, 0.3)
    CHECK(hasAnchor(curves, 320.0 / 400.0, 1.0 - 210.0 / 300.0), "cm-shifted rect anchor");
    // 蓝描边矩形 (200,50)
    CHECK(hasAnchor(curves, 0.5, 1.0 - 50.0 / 300.0), "blue rect anchor");
    // 折线 (200,150)→(250,200)→(300,150)
    CHECK(hasAnchor(curves, 200.0 / 400.0, 1.0 - 150.0 / 300.0), "polyline p0");
    CHECK(hasAnchor(curves, 0.625, 1.0 - 200.0 / 300.0), "polyline p1");
    // 贝塞尔 (50,250)→(200,250): 采样点存在
    CHECK(hasAnchor(curves, 0.125, 1.0 - 250.0 / 300.0), "bezier start");
    CHECK(hasAnchor(curves, 0.5, 1.0 - 250.0 / 300.0), "bezier end");
    // FORM 内线 (5,5)→(35,35) 矩阵 [2 0 0 2 50 220] → (60,230),(120,290)
    CHECK(hasAnchor(curves, 60.0 / 400.0, 1.0 - 230.0 / 300.0), "form line p0");
    CHECK(hasAnchor(curves, 120.0 / 400.0, 1.0 - 290.0 / 300.0), "form line p1");

    // ---- 样式抽样 ----
    bool foundBlueStroke = false, foundRedFill = false;
    for (const auto& c : curves) {
        if (c.fill == 0 && c.line[2] == 255 && c.line[1] == 0 && c.line[0] == 0 && c.size > 2.4f && c.size < 2.9f)
            foundBlueStroke = true;   // 2pt → 2*96/72 = 2.67px
        if (c.fill == 1 && c.c1[0] == 255 && c.c1[1] == 0 && c.c1[2] == 0)
            foundRedFill = true;
    }
    CHECK(foundBlueStroke, "blue stroke style (width 2pt)");
    CHECK(foundRedFill, "red fill style");

    // ---- (#2951 同源架构) 背景=完整整页 PDFium 渲染(与看图 decode 同源) ----
    // 矢量/文本像素照旧留在 bg(宿主按 pdfObjSkipRender/textItemUnedited 未编辑时
    // 不叠加自有层 → 画面无双叠); 提取侧曲线/文本层数据仍完整持久化。
    {
        std::vector<uint8_t> bgpx = bgL ? bgL->rgba : std::vector<uint8_t>();
        int bluePx = 0, inkPx = 0;
        for (size_t i = 0; i < bgpx.size(); i += 4) {
            if (bgpx[i + 3] > 0 && bgpx[i] == 0 && bgpx[i+1] == 0 && bgpx[i+2] == 255) bluePx++;
            if (bgpx[i + 3] > 0) inkPx++;
        }
        CHECK(bluePx > 0, "background carries vector pixels (same-source render)");
        CHECK(textLayers >= 1 && inkPx > bluePx,
              "background also carries text pixels (#2951 full page)");
        printf("  [info] bg px=%d blue=%d textLayers=%zu\n", inkPx, bluePx, textLayers);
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
    // (#2968) 分段层落盘→重读往返: 层数/对象锚/曲线总数/objIndex 升序全一致
    size_t inCurveLayers = 0, inCurveTotal = 0;
    const FccLayerIn* rtext = nullptr;
    bool modeOk = true;
    for (const auto& l : in.layers) {
        if (l.type == "curve") { inCurveLayers++; inCurveTotal += l.curves.size(); if (!l.vectorMode) modeOk = false; }
        else if (l.type == "text") rtext = &l;
    }
    CHECK(in.layers.size() == proj.layers.size(), "#2968 reload 层数一致(分段)");
    CHECK(inCurveLayers == nCurve && inCurveTotal == curves.size(),
          "#2968 reload 分段曲线总数一致");
    CHECK(modeOk, "reload vector mode");
    CHECK(stackOrderedByObjIdx(in.layers, 0), "#2968 z序断言: reload 层栈=组首objIndex升序(锚往返)");
    {   // (#2968) 对象锚+分段表往返: curve/text 层 objIdx/objSegs 序列两侧一致
        std::vector<int> a, b;
        std::vector<std::string> sa, sb;
        for (const auto& l : proj.layers) {
            if (l.type != "curve") continue;
            a.insert(a.end(), l.objIdx.begin(), l.objIdx.end());
            if (!l.objSegs.empty()) sa.push_back(l.objSegs);
        }
        for (const auto& l : in.layers) {
            if (l.type != "curve") continue;
            b.insert(b.end(), l.objIdx.begin(), l.objIdx.end());
            if (!l.objSegs.empty()) sb.push_back(l.objSegs);
        }
        CHECK(a == b && !a.empty(), "#2968 fcc_objidx 分段锚往返一致");
        CHECK(sa == sb && !sa.empty(), "#2968 fcc_objsegs 分段表往返一致(objIdx:cnt|...)");
    }
    CHECK(rtext && !rtext->textboxes.empty(), "reload text layer content (#2947)");
    // metadata(键名 fcc_edit_source — 宿主写回钩子识别键)
    CHECK(proj.metadataJson.find("fcc_edit_source") != std::string::npos, "metadata fcc_edit_source");
    CHECK(proj.metadataJson.find("\"pdf_page\":0") != std::string::npos, "metadata page");
    CHECK(in.metadataJson.find("fcc_edit_source") != std::string::npos, "reload metadata");
    // (#2944 写回基线) 页签名 + captured 对象 hash 元数据键
    CHECK(proj.metadataJson.find("\"pdf_page_sigs\"") != std::string::npos, "metadata page sigs");
    CHECK(proj.metadataJson.find("\"pdf_obj_sigs\"") != std::string::npos, "metadata obj sigs");
    CHECK(in.metadataJson.find("\"pdf_page_sigs\"") != std::string::npos, "reload page sigs");

    // ---- (#2944) extractPdfAllPages: 全页合并进单一工程 ----
    {
            std::error_code ec;
            auto mp = (std::filesystem::temp_directory_path() / "fcc_vec_extract" / "multi.pdf").string();
            std::filesystem::remove(mp, ec);          // 上轮残留(copy_file 目标存在会失败)
            std::filesystem::copy_file("test_multipage.pdf", mp, ec);
        if (ec) printf("[SKIP] test_multipage.pdf 缺失\n");
        else {
            FccProject ap; ExtractStats ast;
            CHECK(extractPdfAllPages(mp, 0, ap, opt, &ast), "all-pages extract ok");
            CHECK(ast.pagesExtracted >= 2, "all-pages: >=2 pages extracted");
            CHECK(ap.metadataJson.find("\"pdf_all_pages\":1") != std::string::npos,
                  "all-pages meta flag");
            CHECK(ap.metadataJson.find("\"pdf_page_sigs\"") != std::string::npos,
                  "all-pages page sigs");
            CHECK(ap.metadataJson.find("\"pdf_obj_sigs\"") != std::string::npos,
                  "all-pages obj sigs");
            int bg = 0, bad = 0, pgMax = -1;
            for (const auto& l : ap.layers) {
                if (l.type == "normal") bg++;
                if (l.page < 0) bad++;
                pgMax = std::max(pgMax, l.page);
                std::string pfx = "P" + std::to_string(l.page + 1) + " ";
                if (l.name.compare(0, pfx.size(), pfx) != 0) bad++;
            }
            CHECK(bad == 0, "all-pages: every layer page-tagged + P{n} prefix");
            CHECK(bg == 1, "all-pages: background bitmap only for entry page");
            CHECK(pgMax >= 1, "all-pages: layers from >1 page present");
            printf("  [info] all-pages layers=%zu pages=%d maxPage=%d fill=%d stroke=%d\n",
                   ap.layers.size(), ast.pagesExtracted, pgMax, ast.curvesFill, ast.curvesStroke);
        }
    }

    // ---- (#2960) 懒加载转换层: 几何摘要 / 仅入口页 / 单页片段 / 缩略图 ----
    {
        std::error_code ec;
        auto mp2 = (std::filesystem::temp_directory_path() / "fcc_vec_extract" / "lazy.pdf").string();
        std::filesystem::remove(mp2, ec);
        std::filesystem::copy_file("test_multipage.pdf", mp2, ec);
        if (ec) printf("[SKIP] test_multipage.pdf 缺失\n");
        else {
            // 几何摘要: 每页一条(不遍历对象), cw/ch 与提取同口径
            std::vector<pdfvec::PageGeom> geoms;
            CHECK(pdfvec::pdfPageGeometries(mp2, opt.dpi, opt.maxPixels, geoms),
                  "#2960 page geometries");
            CHECK(geoms.size() >= 2, "#2960 geometry covers every page");
            bool geomOk = !geoms.empty();
            for (size_t i = 0; i < geoms.size(); i++) {
                if (geoms[i].page != (int)i) geomOk = false;
                if (geoms[i].wPt > 0 && geoms[i].hPt > 0) {
                    int cw = (int)(geoms[i].wPt * opt.dpi / 72.0 + 0.5);
                    int ch = (int)(geoms[i].hPt * opt.dpi / 72.0 + 0.5);
                    if (geoms[i].cw != cw || geoms[i].ch != ch) geomOk = false;
                }
            }
            CHECK(geomOk, "#2960 geometry px canvas matches dpi formula");

            // 懒提取: 仅入口页图层 + 全页几何 metadata + 基线只含入口页
            FccProject lazyP; ExtractStats lst;
            CHECK(extractPdfLazy(mp2, 0, lazyP, opt, &lst), "#2960 lazy extract ok");
            CHECK(lazyP.canvasW > 0 && lazyP.canvasH > 0, "#2960 lazy canvas valid");
            int lazyMax = -1;
            for (const auto& l : lazyP.layers) lazyMax = std::max(lazyMax, l.page);
            CHECK(lazyMax == 0, "#2960 lazy: layers only entry page");
            CHECK(lazyP.metadataJson.find("\"pdf_all_pages\":1") != std::string::npos,
                  "#2960 lazy meta all-pages flag");
            CHECK(lazyP.metadataJson.find("\"pdf_page_sigs\":\"0:") != std::string::npos,
                  "#2960 lazy baseline entry page only");
            int geomJson = 0;
            {
                size_t pos = lazyP.metadataJson.find("\"pdf_pages\"");
                size_t lb = pos == std::string::npos ? std::string::npos : lazyP.metadataJson.find('[', pos);
                size_t rb = lb == std::string::npos ? std::string::npos : lazyP.metadataJson.find(']', lb);
                if (lb != std::string::npos && rb != std::string::npos)
                    for (size_t i = lb; i < rb; i++) if (lazyP.metadataJson[i] == '{') geomJson++;
            }
            CHECK(geomJson == (int)geoms.size(), "#2960 lazy pdf_pages entries == page count");

            // 增量片段: 画布基准换算 + 无背景层 + 基线与工程图层重算逐位一致
            FccProject frag; pdfvec::PageBaselines fb; ExtractStats fst;
            CHECK(pdfvec::extractPdfPageFragment(mp2, 1, 400, 300, frag, fb, opt, &fst),
                  "#2960 fragment extract page 1");
            CHECK(frag.canvasW == 400 && frag.canvasH == 300, "#2960 fragment canvas override");
            bool fragPageOk = true, fragNoBg = true, fragNamed = true;
            for (const auto& l : frag.layers) {
                if (l.page != 1) fragPageOk = false;
                if (l.type == "normal" && !l.image) fragNoBg = false;   // 背景由 #bgN
                std::string pfx = "P2 ";
                if (l.name.compare(0, pfx.size(), pfx) != 0) fragNamed = false;
            }
            CHECK(fragPageOk, "#2960 fragment layers归属 page 1");
            CHECK(fragNoBg, "#2960 fragment 不含背景层");
            CHECK(fragNamed, "#2960 fragment 层名带页 id 前缀");
            std::vector<const FccLayer*> gl;
            for (const auto& l : frag.layers) gl.push_back(&l);
            CHECK(frag.layers.empty() || fb.pageSig == pdffcc::fccPageSigFromLayers(gl),
                  "#2960 fragment page sig == 图层重算(写回未编辑判定依据)");
            printf("  [info] #2960 lazy layers=%zu frag layers=%zu sigs obj=%zu img=%zu text=%zu\n",
                   lazyP.layers.size(), frag.layers.size(),
                   fb.objSigs.size(), fb.imgSigs.size(), fb.textSigs.size());

            CHECK(!pdfvec::extractPdfPageFragment(mp2, 999, 0, 0, frag, fb, opt, nullptr),
                  "#2960 fragment 越界页拒绝");

            // 单页缩略图: 等比长边 <= maxDim
            std::vector<uint8_t> th; int tw = 0, thh = 0;
            CHECK(pdfvec::renderPageThumbnail(mp2, 1, 64, th, tw, thh), "#2960 thumbnail render");
            CHECK(tw > 0 && thh > 0 && std::max(tw, thh) <= 64 &&
                  th.size() == (size_t)tw * thh * 4, "#2960 thumbnail honors maxDim");
            printf("  [info] #2960 thumb=%dx%d\n", tw, thh);
        }
    }

    // ---- (#2968/#2983-R6) test.pdf 分层合并降层数断言: P1 逐对象版 29 层(bg+28
    // 对象) → #2968 连续分段 = 8 层 → R6 不相交重排跨夹层再合并 = bg + 1 curve +
    // 1 text + 3 image = 6 层(V{0-7}+V{13-20} 跨 T{8-11}/img12 并组; T{8-11}+T{23-27}
    // 跨 img12/V/img21/img22 并组 — 夹层与前后同类型层墨迹均无交) ----
    if (std::filesystem::exists("test.pdf")) {
        FccProject tp; ExtractStats tts;
        CHECK(extractPdfPage("test.pdf", 0, tp, opt, &tts), "#2968 test.pdf 提取");
        size_t nBg = 0, nC = 0, nT = 0, nI = 0;
        std::vector<const FccLayer*> segs;
        for (const auto& l : tp.layers) {
            if (l.type == "curve") { nC++; segs.push_back(&l); }
            else if (l.type == "text") { nT++; segs.push_back(&l); }
            else if (l.image) nI++;
            else nBg++;
        }
        printf("  [info] #2983-R6 test.pdf P1: bg=%zu curve组=%zu text组=%zu image=%zu 总层=%zu\n",
               nBg, nC, nT, nI, tp.layers.size());
        CHECK(tp.layers.size() == 6, "#2983-R6 P1 重排合并后 6 层(#2968 8 层, 逐对象版 29)");
        CHECK(nBg == 1 && nC == 1 && nT == 1 && nI == 3,
              "#2983-R6 P1 = bg + curve跨夹合并 + text跨夹合并 + 3图像");
        CHECK(segs.size() == 2, "#2983-R6 分组层(curve/text)共 2 层");
        if (segs.size() == 2) {
            std::vector<int> s0 = {0,1,2,3,4,5,6,7,13,14,15,16,17,18,19,20},
                             s1 = {8,9,10,11,23,24,25,26,27};
            CHECK(segs[0]->type == "curve" && segs[0]->objIdx == s0 &&
                  segs[0]->name == "P1 矢量1-21", "#2983-R6 curve 跨夹并组(16 对象, z 序保持)");
            CHECK(segs[1]->type == "text" && segs[1]->objIdx == s1 &&
                  segs[1]->name == "P1 文本9-28", "#2983-R6 text 跨夹并组(9 对象, z 序保持)");
            // curve 层带分段表(每对象 1 曲线): "0:1|1:1|..."
            CHECK(segs[0]->objSegs.find("0:1|1:1|") == 0 &&
                  segs[0]->objSegs.find("13:1") != std::string::npos,
                  "#2983-R6 fcc_objsegs 跨夹分段表(逐对象曲线数)");
            // 图像层锚: obj12/21/22(逐对象, 被 curve/text 组跨过但自身不成组)
            std::vector<int> imgAnchors;
            for (const auto& l : tp.layers) if (l.image) imgAnchors.push_back(l.objIdx[0]);
            CHECK(imgAnchors == (std::vector<int>{12, 21, 22}),
                  "#2983-R6 图像层逐对象锚 12/21/22(层位随重排上移)");
        }
        // ---- (#2983-R6) 逐像素视觉等价: 旧序(=objIndex 升序 #2968 有效叠放序) vs
        // 新序(重排层栈 flatten) 整页合成 hash 一致 ----
        checkReorderPixelEquivalence("test.pdf", 0, opt.dpi, "test.pdf P1");
    } else {
        printf("[SKIP] test.pdf 不存在, 先运行 python test/gen_test_layered_pdf.py\n");
    }

    // ---- (#2983-R6) test3.pdf(#2983 报告页, 72 页幻灯片)抽样页逐像素视觉等价 ----
    if (std::filesystem::exists("../temp/test3.pdf")) {
        checkReorderPixelEquivalence("../temp/test3.pdf", 0, opt.dpi, "test3.pdf P1");
        checkReorderPixelEquivalence("../temp/test3.pdf", 5, opt.dpi, "test3.pdf P6");
    } else {
        printf("[SKIP] ../temp/test3.pdf 不存在(2983 复现页, 可选)\n");
    }

    // ---- 空页/坏文件容错 ----
    FccProject bad;
    CHECK(!extractPdfPage("no_such_file.pdf", 0, bad, opt, nullptr), "missing file rejected");
    CHECK(!extractPdfPage(pdf, 99, bad, opt, nullptr), "bad page index rejected");

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
