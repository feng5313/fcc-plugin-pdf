// test_pdf_writeback.cpp — fcc→PDF 写回测试(编辑闭环)
// 流程: gen_test_vector_pdf 生成矢量 PDF → extract → 模拟编辑(加曲线/删曲线/改色)
//   → objects 写回 → 重新 extract → 验证编辑生效(闭环)
// annot 模式: 原内容保留 + 批注计数验证
#define NOMINMAX   // fpdfview 头链引入 windows.h: 屏蔽 min/max 宏污染 std::max
#include "../src/pdf_writeback.h"
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_fcc_format.h"
#include "../3rd/pdfium/include/fpdf_edit.h"   // (#2947) 页对象类型计数(TEXT 保留断言)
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
    // (#2967 逐对象分层) fixture=[多 PATH/FORM][text 顶层] → 层栈 = [0]"P1 PDF 背景"
    // (残底,最底) + 每可提取对象一个 curve 层 + 每 TEXT 对象一个 text 层
    CHECK(proj.layers[0].type == "normal" && proj.layers[0].name == "P1 PDF 背景",
          "#2967 残底槽层位于层栈最底");
    size_t curveLayers = 0, textLayers = 0;
    const FccLayer* bgL = nullptr; const FccLayer* txL = nullptr;
    for (const auto& l : proj.layers) {
        if (l.type == "curve") curveLayers++;
        else if (l.type == "text") { textLayers++; txL = &l; }
        else if (!l.image) bgL = &l;
    }
    CHECK(curveLayers >= 2, "#2967 每矢量对象独立 curve 层(聚合单层已废除)");
    CHECK(bgL && bgL->name == "P1 PDF 背景", "bg layer");
    CHECK(txL && !txL->textboxes.empty(), "text layer (#2947)");
    size_t fillCount0 = 0, strokeCount0 = 0, total0 = 0;
    for (const auto& l : proj.layers) {
        if (l.type != "curve") continue;
        for (const auto& c : l.curves) { (c.fill ? fillCount0 : strokeCount0)++; total0++; }
    }
    printf("  [info] 初始: curve层=%zu text层=%zu fill=%zu stroke=%zu total=%zu\n",
           curveLayers, textLayers, fillCount0, strokeCount0, total0);
    CHECK(fillCount0 >= 2 && strokeCount0 >= 2, "fill/stroke curves exist");

    // ---- 模拟编辑(#2967 逐对象) ----
    // xIdx = 含红色填充曲线的层 → 改青色 + 追加绿色标记; yIdx = 另一含描边的层 →
    // 删一条描边。这两个对象被删除重建; **其余对象未编辑必须原地保留**(z 完美),
    // 故 pathsRemoved 恒=2(旧聚合口径整槽压顶, 一次改动牵连全部对象)。
    // yIdx = 含"非蓝描边"的层(删其一条非蓝描边; 蓝描边对象保持未编辑 → 可校验原地保留)
    int xIdx = -1, yIdx = -1;
    size_t yDel = 0;
    for (size_t i = 0; i < proj.layers.size(); i++) {
        if (proj.layers[i].type != "curve") continue;
        for (const auto& c : proj.layers[i].curves)
            if (c.fill == 1 && c.c1[0] == 255 && c.c1[1] == 0 && c.c1[2] == 0) { xIdx = (int)i; break; }
        if (xIdx >= 0) break;
    }
    CHECK(xIdx >= 0, "red-fill curve layer found");
    for (size_t i = 0; i < proj.layers.size(); i++) {
        if (proj.layers[i].type != "curve" || (int)i == xIdx) continue;
        for (size_t j = 0; j < proj.layers[i].curves.size(); j++) {
            const auto& c = proj.layers[i].curves[j];
            if (c.fill == 0 && !(c.line[0] == 0 && c.line[1] == 0 && c.line[2] == 255)) {
                yIdx = (int)i; yDel = j; break;
            }
        }
        if (yIdx >= 0) break;
    }
    CHECK(yIdx >= 0, "另一含描边的层存在(逐对象分层)");

    auto& cx = proj.layers[xIdx].curves;
    bool cyanDone = false;
    for (auto& c : cx) {
        if (!cyanDone && c.fill == 1 && c.c1[0] == 255 && c.c1[1] == 0 && c.c1[2] == 0) {
            c.c1[0] = 0; c.c1[1] = 255; c.c1[2] = 255;   // 红→青
            c.c2[0] = 0; c.c2[1] = 255; c.c2[2] = 255;
            c.line[0] = 0; c.line[1] = 255; c.line[2] = 255;
            cyanDone = true;
        }
    }
    CHECK(cyanDone, "fill curve recolored");
    FccCurve mark;   // 新标记矩形(用户在 fcc 画的新框)
    mark.isRect = true;
    mark.xs = {0.30f, 0.40f, 0.40f, 0.30f};
    mark.ys = {0.30f, 0.30f, 0.40f, 0.40f};
    mark.fill = 1;
    mark.c1[0] = 0; mark.c1[1] = 255; mark.c1[2] = 0;     // 绿色标记
    mark.c2[0] = 0; mark.c2[1] = 255; mark.c2[2] = 0;
    mark.line[0] = 0; mark.line[1] = 255; mark.line[2] = 0;
    cx.push_back(mark);
    // yIdx 层删指定那条描边(模拟用户删除)
    auto& cy = proj.layers[yIdx].curves;
    CHECK(yDel < cy.size(), "待删描边在位");
    cy.erase(cy.begin() + yDel);
    size_t total1 = 0;
    for (const auto& l : proj.layers) if (l.type == "curve") total1 += l.curves.size();
    const size_t rebuiltCurves = cx.size() + cy.size();
    printf("  [info] 编辑后: total=%zu 重建曲线=%zu (xIdx=%d yIdx=%d)\n",
           total1, rebuiltCurves, xIdx, yIdx);

    auto fccPath = (tmp / "wb_test.fcc").string();
    CHECK(saveFccProject(fccPath, proj), "save edited project");

    // ---- hasPdfEditSource ----
    std::string src;
    int pg = -1;
    CHECK(hasPdfEditSource(fccPath, &src, &pg), "has edit source");
    CHECK(pg == 0, "edit source page");

    // ---- objects 写回(#2967 逐对象): 仅被改对象删除重建, 未编辑对象原地保留 ----
    WritebackStats wb;
    std::string outPdf;
    CHECK(writebackFccToPdf(fccPath, "objects", "", &outPdf, &wb), "objects writeback");
    printf("  [info] objects 写回: pages=%d removed=%d written=%d unmodified=%d\n",
           wb.pagesWritten, wb.pathsRemoved, wb.objectsWritten, wb.pagesUnmodified);
    CHECK(wb.pagesWritten == 1, "1 page written");
    CHECK(wb.pagesUnmodified == 0, "0 pages unmodified (first write)");
    CHECK(wb.pathsRemoved == 2, "#2967 仅两个被改对象被删除(未编辑对象零牵连=z 完美)");
    CHECK(wb.objectsWritten == (int)rebuiltCurves, "#2967 written = 重建层曲线数(非全部)");
    CHECK(std::filesystem::file_size(pdfPath) > 500, "pdf rewritten non-trivial");
    CHECK(!std::filesystem::exists(pdfPath + ".fccwb.tmp"), "tmp cleaned");

    // ---- 闭环: 重新提取验证编辑生效(#2967 逐对象层, objIndex 升序) ----
    FccProject proj2;
    ExtractStats st1;
    CHECK(extractPdfPage(pdfPath, 0, proj2, opt, &st1), "re-extract after writeback");
    std::vector<FccCurve> c2;
    size_t curveLayers2 = 0;
    for (const auto& l : proj2.layers)
        if (l.type == "curve") { curveLayers2++; c2.insert(c2.end(), l.curves.begin(), l.curves.end()); }
    printf("  [info] 重提取: curve层=%zu total=%zu layers=%zu\n",
           curveLayers2, c2.size(), proj2.layers.size());
    CHECK(curveLayers2 >= 2, "#2967 重提取仍逐对象分层(未被写回退化为聚合)");
    CHECK(stackOrderedByObjIdx(proj2.layers, 0), "#2967 z序断言: 重提取层栈=objIndex升序");
    CHECK(c2.size() == total1, "curve count preserved");
    CHECK(hasFillColor(c2, 0, 255, 255), "edited cyan fill roundtrip");
    CHECK(hasFillColor(c2, 0, 255, 0), "new green mark roundtrip");
    CHECK(hasAnchor(c2, 0.30, 0.30, 6e-3), "new mark anchor");
    CHECK(!hasFillColor(c2, 255, 0, 0), "original red replaced (重建语义)");
    CHECK(hasStrokeColor(c2, 0, 0, 255), "blue stroke preserved");
    // (#2947) 文本独立成层, 不再计 ignored; 直接校验原文本对象仍在页内(未捕获保留)
    {
        FPDF_DOCUMENT d = FPDF_LoadDocument(pdfPath.c_str(), nullptr);
        FPDF_PAGE p = d ? FPDF_LoadPage(d, 0) : nullptr;
        int textObjs = 0;
        if (p)
            for (int i = 0; i < FPDFPage_CountObjects(p); i++)
                if (FPDFPageObj_GetType(FPDFPage_GetObject(p, i)) == FPDF_PAGEOBJ_TEXT)
                    textObjs++;
        if (p) FPDF_ClosePage(p);
        if (d) FPDF_CloseDocument(d);
        CHECK(textObjs >= 1, "text objects preserved in page (#2947 layer semantics)");
    }

    // ---- (#2944) 幂等: 未再编辑 → 第二次写回 0 页重写, 文件字节一致 ----
    {
        auto readBytes = [](const std::string& p) {
            std::string s;
            FILE* f = fopen(p.c_str(), "rb");
            if (f) { char buf[65536]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n); fclose(f); }
            return s;
        };
        std::string before = readBytes(pdfPath);
        WritebackStats wb2;
        std::string outPdf2;
        CHECK(writebackFccToPdf(fccPath, "objects", "", &outPdf2, &wb2), "idempotent writeback ok");
        CHECK(wb2.pagesWritten == 0, "idempotent: 0 pages rewritten");
        CHECK(wb2.pagesUnmodified == 1, "idempotent: page skipped by page sig");
        CHECK(readBytes(pdfPath) == before, "idempotent: file bytes identical");
        CHECK(!std::filesystem::exists(pdfPath + ".fccwb.tmp"), "idempotent: no tmp file");
    }

    // ---- (#2944) 多页未改页整页跳过: 改 1 页 → 其余 4 页 0 重写且内容不变 ----
    {
        auto mp = (tmp / "wb_multi.pdf").string();
        std::error_code ec;
        std::filesystem::copy_file("test_multipage.pdf", mp, ec);
        if (ec) printf("[SKIP] test_multipage.pdf 缺失\n");
        else {
            FccProject ap; ExtractStats ast;
            CHECK(extractPdfAllPages(mp, 0, ap, opt, &ast), "multi extract");
            CHECK(ast.pagesExtracted == 5, "multi: 5 pages extracted");
            FccProject ep = ap;   // 拷贝编辑(只改第 2 页 page=1 的**一个**对象层)
            int editLayer = -1;
            for (int i = 0; i < (int)ep.layers.size(); i++) {
                if (ep.layers[i].page == 1 && ep.layers[i].type == "curve" &&
                    !ep.layers[i].curves.empty()) { editLayer = i; break; }
            }
            CHECK(editLayer >= 0, "multi: page1 curve layer found");
            size_t editCurves = 0;
            if (editLayer >= 0) {
                ep.layers[editLayer].curves[0].line[0] = 255;
                ep.layers[editLayer].curves[0].line[1] = 0;
                ep.layers[editLayer].curves[0].line[2] = 0;
                editCurves = ep.layers[editLayer].curves.size();
            }
            auto fccM = (tmp / "wb_multi.fcc").string();
            CHECK(saveFccProject(fccM, ep), "multi save project");
            WritebackStats wbm;
            std::string outM;
            CHECK(writebackFccToPdf(fccM, "objects", "", &outM, &wbm), "multi writeback");
            printf("  [info] 多页写回: pages=%d unmodified=%d removed=%d written=%d\n",
                   wbm.pagesWritten, wbm.pagesUnmodified, wbm.pathsRemoved, wbm.objectsWritten);
            CHECK(wbm.pagesWritten == 1, "multi: only modified page rewritten");
            CHECK(wbm.pagesUnmodified == 4, "multi: 4 unmodified pages skipped");
            CHECK(wbm.pathsRemoved == 1, "#2967 multi: 仅被改对象删除(同页其余对象零牵连)");
            CHECK(wbm.objectsWritten == (int)editCurves, "#2967 multi: written = 被改层曲线数");
            // 闭环: 未改页内容不变(page0 曲线数一致) + 各页层栈 objIndex 升序
            FccProject rp; ExtractStats rst;
            CHECK(extractPdfAllPages(mp, 0, rp, opt, &rst), "multi re-extract");
            size_t p0a = 0, p0b = 0;
            for (const auto& l : ap.layers) if (l.page == 0 && l.type == "curve") p0a += l.curves.size();
            for (const auto& l : rp.layers) if (l.page == 0 && l.type == "curve") p0b += l.curves.size();
            CHECK(p0a == p0b && p0a > 0, "multi: untouched page content preserved");
            bool zOk = true;
            for (int p = 0; p < 5; p++) if (!stackOrderedByObjIdx(rp.layers, p)) zOk = false;
            CHECK(zOk, "#2967 z序断言: 多页重提取各页层栈=objIndex升序");
        }
    }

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
