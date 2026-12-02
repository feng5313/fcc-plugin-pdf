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

// (#2967 z序断言) 带对象锚的层必须 fcc_objidx 单值且严格升序(=顶层 objIndex 升序)
static bool stackOrderedByObjIdx(const std::vector<FccLayer>& layers, int page) {
    int prev = -1;
    for (const auto& l : layers) {
        if (page >= 0 && l.page != page) continue;
        if (l.objIdx.empty()) continue;
        if (l.objIdx.size() != 1 || l.objIdx[0] <= prev) return false;
        prev = l.objIdx[0];
    }
    return true;
}
static bool stackOrderedByObjIdx(const std::vector<FccLayerIn>& layers, int page) {
    int prev = -1;
    for (const auto& l : layers) {
        if (page >= 0 && l.page != page) continue;
        if (l.objIdx.empty()) continue;
        if (l.objIdx.size() != 1 || l.objIdx[0] <= prev) return false;
        prev = l.objIdx[0];
    }
    return true;
}

// (#2967) 逐对象层公共断言: curve/text 层单对象锚 + 层栈 objIndex 升序
static void checkPerObjectLayers(const std::vector<FccLayer>& layers, int page,
                                 const char* tag) {
    bool anchorsOk = true;
    for (const auto& l : layers) {
        if (l.page != page) continue;
        if ((l.type == "curve" || l.type == "text") && l.objIdx.size() != 1) anchorsOk = false;
    }
    CHECK(anchorsOk, "逐对象层单对象锚 fcc_objidx");
    CHECK(stackOrderedByObjIdx(layers, page), tag);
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
    // (#2967 逐对象分层) 层栈(底→顶) = [残底 "P1 PDF 背景"] + 每可提取对象一层
    // (矢量→"P1 矢量<i>" / TEXT→"P1 文本<i>", i=objIndex+1); 聚合"底层矢量/矢量"已废除
    CHECK(proj.layers[0].type == "normal" && !proj.layers[0].image &&
          proj.layers[0].name == "P1 PDF 背景", "#2967 残底槽层位于层栈最底");
    size_t nCurve = 0, nText = 0;
    const FccLayer* bgL = nullptr; const FccLayer* txL = nullptr;
    for (const auto& l : proj.layers) {
        if (l.type == "curve") nCurve++;
        else if (l.type == "text") { nText++; if (!txL) txL = &l; }
        else if (!l.image) bgL = &l;
    }
    CHECK(nCurve >= 2, "#2967 每矢量对象独立 curve 层(聚合单层已废除)");
    CHECK(nText >= 1, "#2967 每 TEXT 对象独立文本层(#2947)");
    checkPerObjectLayers(proj.layers, 0, "#2967 z序断言: 层栈顺序=objIndex升序");
    CHECK(bgL && bgL->name == "P1 PDF 背景", "transparent bg layer");
    CHECK(bgL && bgL->rgba.size() == (size_t)533 * 400 * 4, "bg rgba size");
    CHECK(txL && !txL->textboxes.empty() && txL->page == 0, "text layer present (#2947)");
    CHECK(txL && txL->objIdx.size() == 1, "#2967 文本层单对象锚");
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
    // (#2967) 曲线按对象分散在各 curve 层 → 汇总供坐标/样式抽样
    std::vector<FccCurve> curves;
    for (const auto& l : proj.layers)
        if (l.type == "curve") curves.insert(curves.end(), l.curves.begin(), l.curves.end());
    size_t fillN = 0, strokeN = 0;
    for (const auto& c : curves) (c.fill ? fillN : strokeN)++;
    CHECK(fillN >= 4, "fill curves >= 4");
    CHECK(strokeN >= 5, "stroke curves >= 5");
    CHECK(stats.rects >= 4, "rects detected >= 4");
    printf("  [info] #2967 curve层=%zu text层=%zu 曲线: fill=%zu stroke=%zu (共%zu)\n",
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
    // (#2967) 逐对象层落盘→重读往返: 层数/单对象锚/曲线总数/objIndex 升序全一致
    size_t inCurveLayers = 0, inCurveTotal = 0;
    const FccLayerIn* rtext = nullptr;
    bool modeOk = true;
    for (const auto& l : in.layers) {
        if (l.type == "curve") { inCurveLayers++; inCurveTotal += l.curves.size(); if (!l.vectorMode) modeOk = false; }
        else if (l.type == "text") rtext = &l;
    }
    CHECK(in.layers.size() == proj.layers.size(), "#2967 reload 层数一致(逐对象)");
    CHECK(inCurveLayers == nCurve && inCurveTotal == curves.size(),
          "#2967 reload 逐对象曲线总数一致");
    CHECK(modeOk, "reload vector mode");
    CHECK(stackOrderedByObjIdx(in.layers, 0), "#2967 z序断言: reload 层栈=objIndex升序(锚往返)");
    {   // (#2967) 逐对象锚往返: curve/text 层 objIdx 序列两侧一致
        std::vector<int> a, b;
        for (const auto& l : proj.layers) if (l.type == "curve" || l.type == "text")
            for (int v : l.objIdx) a.push_back(v);
        for (const auto& l : in.layers) if (l.type == "curve" || l.type == "text")
            for (int v : l.objIdx) b.push_back(v);
        CHECK(a == b && !a.empty(), "#2967 fcc_objidx 逐对象锚往返一致");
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

    // ---- 空页/坏文件容错 ----
    FccProject bad;
    CHECK(!extractPdfPage("no_such_file.pdf", 0, bad, opt, nullptr), "missing file rejected");
    CHECK(!extractPdfPage(pdf, 99, bad, opt, nullptr), "bad page index rejected");

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
