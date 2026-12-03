// test_pdf_writeback.cpp — fcc→PDF 写回测试(编辑闭环)
// 流程: gen_test_vector_pdf 生成矢量 PDF → extract → 模拟编辑(加曲线/删曲线/改色)
//   → objects 写回 → 重新 extract → 验证编辑生效(闭环)
// annot 模式: 原内容保留 + 批注计数验证
#define NOMINMAX   // fpdfview 头链引入 windows.h: 屏蔽 min/max 宏污染 std::max
#include "../src/pdf_writeback.h"
#include "../src/pdf_vec_internal.h"   // (#2944) setHostDecoder/HostDecodeFn 注入接口
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_fcc_format.h"
#include "../src/pdf_text_format.h"   // (#15332) 原生文本层 textboxes 构造
#include "../3rd/pdfium/include/fpdf_edit.h"   // (#2947) 页对象类型计数(TEXT 保留断言)
#include <cstdio>
#include <cmath>
#include <cstring>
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

// (#2968/#2983-R6 z序断言) 带锚层: 组内 objIdx 严格升序; **同类型**(curve/text)
// 跨层 objIdx 全局升序(重排并组只跨异类夹层, 同类型相对次序恒保持), IMAGE 同理;
// 跨类型层区间允许穿插(R6 不相交重排语义)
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
        else continue;
        if (l.objIdx[0] <= *prev) return false;
        *prev = l.objIdx.back();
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
    // (#2968 分段合并产层) fixture=[多 PATH/FORM][text 顶层] → 层栈 = [0]"P1 PDF 背景"
    // (残底,最底) + 连续 CURVE 对象分段 curve 层(文本在内容流末尾不夹中间 → 全部
    // PATH 对象合并为段) + TEXT 段层
    CHECK(proj.layers[0].type == "normal" && proj.layers[0].name == "P1 PDF 背景",
          "#2968 残底槽层位于层栈最底");
    size_t curveLayers = 0, textLayers = 0;
    const FccLayer* bgL = nullptr; const FccLayer* txL = nullptr;
    for (const auto& l : proj.layers) {
        if (l.type == "curve") curveLayers++;
        else if (l.type == "text") { textLayers++; txL = &l; }
        else if (!l.image) bgL = &l;
    }
    CHECK(curveLayers >= 1, "#2968 curve 段层(连续同类合并)");
    CHECK(bgL && bgL->name == "P1 PDF 背景", "bg layer");
    CHECK(txL && !txL->textboxes.empty(), "text layer (#2947)");
    CHECK(stackOrderedByObjIdx(proj.layers, 0), "#2968 z序断言: 组首objIndex升序→同类型层objIndex全局升序(#2983-R6)");
    // 段层带分段表 fcc_objsegs(段内对象数>1 时非空, 单对象段也写)
    bool segsOk = true;
    for (const auto& l : proj.layers)
        if (l.type == "curve" && l.objSegs.empty()) segsOk = false;
    CHECK(segsOk, "#2968 curve 段层带 fcc_objsegs 分段表");
    size_t fillCount0 = 0, strokeCount0 = 0, total0 = 0;
    for (const auto& l : proj.layers) {
        if (l.type != "curve") continue;
        for (const auto& c : l.curves) { (c.fill ? fillCount0 : strokeCount0)++; total0++; }
    }
    printf("  [info] 初始: curve段层=%zu text段层=%zu fill=%zu stroke=%zu total=%zu\n",
           curveLayers, textLayers, fillCount0, strokeCount0, total0);
    CHECK(fillCount0 >= 2 && strokeCount0 >= 2, "fill/stroke curves exist");

    // ---- 模拟编辑(#2968 段配对): 仅改红→青(曲线数不变 → 段结构对齐) ----
    // 段配对: 其余对象的段 hash 与页侧对象 hash 匹配 → **原地保留**(z 完美);
    // 被改对象段 hash 不匹配 → 仅该对象删原重建于末尾。pathsRemoved 恒=1
    // (旧聚合口径一次改动牵连整槽 = z 反转根因; #2968 段粒度根治)。
    int xIdx = -1;
    for (size_t i = 0; i < proj.layers.size(); i++) {
        if (proj.layers[i].type != "curve") continue;
        for (const auto& c : proj.layers[i].curves)
            if (c.fill == 1 && c.c1[0] == 255 && c.c1[1] == 0 && c.c1[2] == 0) { xIdx = (int)i; break; }
        if (xIdx >= 0) break;
    }
    CHECK(xIdx >= 0, "red-fill curve segment layer found");
    size_t redSegIdx = 0, redSegCurves = 0;
    if (xIdx >= 0) {
        auto& cx = proj.layers[xIdx].curves;
        bool cyanDone = false;
        size_t redAt = 0;
        for (size_t j = 0; j < cx.size(); j++) {
            if (!cyanDone && cx[j].fill == 1 && cx[j].c1[0] == 255 && cx[j].c1[1] == 0 &&
                cx[j].c1[2] == 0) {
                cx[j].c1[0] = 0; cx[j].c1[1] = 255; cx[j].c1[2] = 255;   // 红→青
                cx[j].c2[0] = 0; cx[j].c2[1] = 255; cx[j].c2[2] = 255;
                cx[j].line[0] = 0; cx[j].line[1] = 255; cx[j].line[2] = 255;
                cyanDone = true;
                redAt = j;
            }
        }
        CHECK(cyanDone, "fill curve recolored");
        // 该曲线所在段的序号+段曲线数(重建范围断言用; 段表 objIdx:cnt|...)
        {
            const std::string& s = proj.layers[xIdx].objSegs;
            size_t off = 0, si = 0;
            size_t q = 0;
            while (q < s.size()) {
                size_t bar = s.find('|', q);
                std::string item = s.substr(q, bar == std::string::npos ? std::string::npos : bar - q);
                size_t colon = item.find(':');
                size_t cnt = (size_t)atoi(item.c_str() + colon + 1);
                if (redAt >= off && redAt < off + cnt) { redSegIdx = si; redSegCurves = cnt; break; }
                off += cnt; si++;
                if (bar == std::string::npos) break;
                q = bar + 1;
            }
        }
    }
    size_t total1 = 0;
    for (const auto& l : proj.layers) if (l.type == "curve") total1 += l.curves.size();
    printf("  [info] 编辑后: total=%zu 被改段#%zu(段曲线数=%zu)\n",
           total1, redSegIdx, redSegCurves);

    auto fccPath = (tmp / "wb_test.fcc").string();
    CHECK(saveFccProject(fccPath, proj), "save edited project");

    // ---- hasPdfEditSource ----
    std::string src;
    int pg = -1;
    CHECK(hasPdfEditSource(fccPath, &src, &pg), "has edit source");
    CHECK(pg == 0, "edit source page");

    // ---- objects 写回(#2968 段配对): 仅被改对象段删除重建, 其余段对象原地保留 ----
    WritebackStats wb;
    std::string outPdf;
    CHECK(writebackFccToPdf(fccPath, "objects", "", &outPdf, &wb), "objects writeback");
    printf("  [info] objects 写回: pages=%d removed=%d written=%d unmodified=%d\n",
           wb.pagesWritten, wb.pathsRemoved, wb.objectsWritten, wb.pagesUnmodified);
    CHECK(wb.pagesWritten == 1, "1 page written");
    CHECK(wb.pagesUnmodified == 0, "0 pages unmodified (first write)");
    CHECK(wb.pathsRemoved == 1, "#2968 仅被改对象删除(段配对, 未编辑对象零牵连=z 完美)");
    CHECK(wb.objectsWritten == (int)redSegCurves, "#2968 written = 被改段曲线数(段粒度重建)");
    CHECK(std::filesystem::file_size(pdfPath) > 500, "pdf rewritten non-trivial");
    CHECK(!std::filesystem::exists(pdfPath + ".fccwb.tmp"), "tmp cleaned");

    // ---- 闭环: 重新提取验证编辑生效(#2968 分段层, 组首 objIndex 升序) ----
    FccProject proj2;
    ExtractStats st1;
    CHECK(extractPdfPage(pdfPath, 0, proj2, opt, &st1), "re-extract after writeback");
    std::vector<FccCurve> c2;
    size_t curveLayers2 = 0;
    for (const auto& l : proj2.layers)
        if (l.type == "curve") { curveLayers2++; c2.insert(c2.end(), l.curves.begin(), l.curves.end()); }
    printf("  [info] 重提取: curve段层=%zu total=%zu layers=%zu\n",
           curveLayers2, c2.size(), proj2.layers.size());
    CHECK(curveLayers2 >= 1, "#2968 重提取仍分段合并(未退化为聚合)");
    CHECK(stackOrderedByObjIdx(proj2.layers, 0), "#2968 z序断言: 重提取组首objIndex升序→同类型层objIndex全局升序(#2983-R6)");
    CHECK(c2.size() == total1, "curve count preserved");
    CHECK(hasFillColor(c2, 0, 255, 255), "edited cyan fill roundtrip");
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

    // ---- (#2968) 增删曲线 → 段结构失效 → 整层降级重建(内容零丢失) ----
    // 用户在宿主增/删层内曲线 → fcc_objsegs 总曲线数 != 层 curves.size() → 逐段配对
    // 失效 → 层覆盖对象全删 + 整层曲线按层序重建(保守降级: 无从定位被改对象段,
    // 但重建内容=层当前曲线 → 内容零丢失; z 序部分损失可接受, 幂等仍成立)。
    {
        auto pdfS = (tmp / "wb_segsize.pdf").string();
        std::error_code ecs;
        std::filesystem::copy_file("test_vector.pdf", pdfS, ecs);
        if (ecs) printf("[SKIP] test_vector.pdf 缺失\n");
        else {
            FccProject ps; ExtractStats sts;
            CHECK(extractPdfPage(pdfS, 0, ps, opt, &sts), "segsize extract");
            int segLayer = -1;
            size_t beforeCurves = 0, coveredObjs = 0;
            for (size_t i = 0; i < ps.layers.size(); i++) {
                if (ps.layers[i].type != "curve") continue;
                beforeCurves += ps.layers[i].curves.size();
                coveredObjs += ps.layers[i].objIdx.size();
                if (segLayer < 0) segLayer = (int)i;
            }
            CHECK(segLayer >= 0, "segsize: curve 段层 found");
            FccCurve mark;   // 新标记矩形(用户在 fcc 画的新框 = 增曲线)
            mark.isRect = true;
            mark.xs = {0.30f, 0.40f, 0.40f, 0.30f};
            mark.ys = {0.30f, 0.30f, 0.40f, 0.40f};
            mark.fill = 1;
            mark.c1[0] = 0; mark.c1[1] = 255; mark.c1[2] = 0;     // 绿色标记
            mark.c2[0] = 0; mark.c2[1] = 255; mark.c2[2] = 0;
            mark.line[0] = 0; mark.line[1] = 255; mark.line[2] = 0;
            ps.layers[segLayer].curves.push_back(mark);   // 曲线数+1 → 段对齐破坏
            auto fccS = (tmp / "wb_segsize.fcc").string();
            CHECK(saveFccProject(fccS, ps), "segsize save project");
            WritebackStats wbs;
            std::string outS;
            CHECK(writebackFccToPdf(fccS, "objects", "", &outS, &wbs), "segsize writeback");
            printf("  [info] 段失效写回: removed=%d written=%d (层对象=%zu 层曲线=%zu)\n",
                   wbs.pathsRemoved, wbs.objectsWritten, coveredObjs, beforeCurves + 1);
            CHECK(wbs.pathsRemoved == (int)coveredObjs,
                  "#2968 增曲线→段对齐破坏→整层对象删(降级重建)");
            CHECK(wbs.objectsWritten == (int)(beforeCurves + 1),
                  "#2968 written = 整层当前曲线数(内容零丢失)");
            // 闭环: 重提取曲线总数 = 原+1(新增 mark), 标记 roundtrip, z 序合法
            FccProject rs; ExtractStats str;
            CHECK(extractPdfPage(pdfS, 0, rs, opt, &str), "segsize re-extract");
            std::vector<FccCurve> c3;
            for (const auto& l : rs.layers)
                if (l.type == "curve") c3.insert(c3.end(), l.curves.begin(), l.curves.end());
            CHECK(c3.size() == beforeCurves + 1, "#2968 段失效重建后曲线数=原+新增");
            CHECK(hasFillColor(c3, 0, 255, 0), "segsize: new green mark roundtrip");
            CHECK(hasAnchor(c3, 0.30, 0.30, 6e-3), "segsize: new mark anchor");
            CHECK(stackOrderedByObjIdx(rs.layers, 0), "segsize: z序断言(重提取分段层)");
            // 幂等: 降级重建后未再编辑 → 0 页重写
            WritebackStats wbs2;
            std::string outS2;
            CHECK(writebackFccToPdf(fccS, "objects", "", &outS2, &wbs2), "segsize idempotent");
            CHECK(wbs2.pagesWritten == 0, "segsize idempotent: 0 pages rewritten");
        }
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
                // (#2968) 被改曲线所在**段**的曲线数(段表 "objIdx:cnt|..." 首段起算;
                // curves[0] 恒属首段 — 拼接序=objIndex 升序)
                const std::string& s = ep.layers[editLayer].objSegs;
                size_t colon = s.find(':');
                size_t bar = s.find('|');
                editCurves = (size_t)atoi(s.c_str() + colon + 1);
                (void)bar;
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
            CHECK(wbm.pathsRemoved == 1, "#2968 multi: 仅被改对象删除(段配对, 同页其余对象零牵连)");
            CHECK(wbm.objectsWritten == (int)editCurves, "#2968 multi: written = 被改段曲线数");
            // 闭环: 未改页内容不变(page0 曲线数一致) + 各页层栈组首 objIndex 升序
            FccProject rp; ExtractStats rst;
            CHECK(extractPdfAllPages(mp, 0, rp, opt, &rst), "multi re-extract");
            size_t p0a = 0, p0b = 0;
            for (const auto& l : ap.layers) if (l.page == 0 && l.type == "curve") p0a += l.curves.size();
            for (const auto& l : rp.layers) if (l.page == 0 && l.type == "curve") p0b += l.curves.size();
            CHECK(p0a == p0b && p0a > 0, "multi: untouched page content preserved");
            bool zOk = true;
            for (int p = 0; p < 5; p++) if (!stackOrderedByObjIdx(rp.layers, p)) zOk = false;
            CHECK(zOk, "#2968 z序断言: 多页重提取各页组首objIndex升序→同类型层objIndex全局升序(#2983-R6)");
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
    // (#15332) annot=派生工程叠加语义: 注入 fcc_edit_source 使其走派生路径
    // (原生无源工程另存为=新建整份重建, 会把叠加语义冲掉)
    {
        std::string ap = pdfPath2;
        for (auto& c : ap) if (c == '\\') c = '/';
        projA2.metadataJson = "{\"fcc_edit_source\":\"" + ap +
                              "\",\"pdf_page\":0,\"pdf_dpi\":96}";
    }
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

    // ---- (#15332) 原生工程(无 fcc_edit_source) → 新建 PDF 文档 ----
    // 多页+曲线/图像/文本层: 断言页数/页尺寸pt/对象数/矩阵摆放/再打开渲染非空/
    // 幂等(二存派生路径 0 页重写字节不动)/三次编辑重建/目标任意文件整份覆盖。
    {
        auto nd = (tmp / "native_out.pdf").string();
        auto ndFcc = (tmp / "native_src.fcc").string();
        // 目标预置任意垃圾文件 → 必须被整份覆盖不崩
        {
            FILE* gf = fopen(nd.c_str(), "wb");
            if (gf) { fwrite("NOT A PDF - garbage content for overwrite test", 1, 45, gf); fclose(gf); }
        }
        // 画布 600x450 @150dpi → 页 288x216pt; 3 页: p0=曲线+像素+文本, p1=曲线, p2=曲线
        FccProject np;
        np.canvasW = 600;
        np.canvasH = 450;
        np.metadataJson.clear();   // 原生工程: 无任何 metadata(条目可整缺)
        FccLayer c0;
        c0.name = "曲线层0";
        c0.type = "curve";
        c0.vectorMode = true;
        c0.page = 0;
        FccCurve fill0;
        fill0.isRect = true;
        fill0.xs = {0.10f, 0.30f, 0.30f, 0.10f};
        fill0.ys = {0.10f, 0.10f, 0.30f, 0.30f};
        fill0.fill = 1;
        fill0.c1[0] = 255; fill0.c1[3] = 255; fill0.c2[0] = 255; fill0.c2[3] = 255;
        c0.curves.push_back(fill0);
        FccCurve stroke0;
        stroke0.open = true;
        stroke0.xs = {0.50f, 0.60f, 0.70f};
        stroke0.ys = {0.50f, 0.60f, 0.50f};
        stroke0.size = 8.f;
        stroke0.line[2] = 255; stroke0.line[3] = 255;
        c0.curves.push_back(stroke0);
        np.layers.push_back(std::move(c0));
        FccLayer img0;
        img0.name = "原生图像层";
        img0.type = "normal";
        img0.page = 0;
        img0.w = 120; img0.h = 90;
        img0.offX = 350; img0.offY = 120;   // pt: (168, ...) 尺寸 57.6x43.2
        img0.rgba.assign((size_t)120 * 90 * 4, 0);
        for (size_t i = 0; i < (size_t)120 * 90; i++) {
            img0.rgba[i * 4 + 1] = 200; img0.rgba[i * 4 + 2] = 80;
            img0.rgba[i * 4 + 3] = 255;
        }
        np.layers.push_back(std::move(img0));
        FccLayer tx0;
        tx0.name = "原生文本层";
        tx0.type = "text";
        tx0.page = 0;
        {
            std::vector<pdftxt::TextBox> tbs(2);
            tbs[0].x = 0.05f; tbs[0].y = 0.60f; tbs[0].w = 0.40f; tbs[0].h = 0.08f;
            tbs[0].text = "Native PDF export";
            tbs[0].fontPath = "C:/Windows/Fonts/arial.ttf";
            tbs[0].fontSizePx = 24;
            tbs[1].x = 0.05f; tbs[1].y = 0.72f; tbs[1].w = 0.40f; tbs[1].h = 0.08f;
            tbs[1].text = "Second text box";
            tbs[1].fontPath = "C:/Windows/Fonts/arial.ttf";
            tbs[1].fontSizePx = 20;
            tx0.textboxes = pdftxt::encodeTextBoxesAttr(tbs);
        }
        np.layers.push_back(std::move(tx0));
        FccLayer c1;
        c1.name = "曲线层1";
        c1.type = "curve";
        c1.vectorMode = true;
        c1.page = 1;
        FccCurve stroke1;
        stroke1.open = true;
        stroke1.xs = {0.20f, 0.45f, 0.70f};
        stroke1.ys = {0.55f, 0.65f, 0.55f};
        stroke1.size = 6.f;
        stroke1.line[2] = 255; stroke1.line[3] = 255;
        c1.curves.push_back(stroke1);
        np.layers.push_back(std::move(c1));
        FccLayer c2;
        c2.name = "曲线层2";
        c2.type = "curve";
        c2.vectorMode = true;
        c2.page = 2;
        FccCurve fill2 = fill0;
        fill2.c1[0] = 0; fill2.c1[2] = 255; fill2.c2[0] = 0; fill2.c2[2] = 255;
        c2.curves.push_back(fill2);
        np.layers.push_back(std::move(c2));
        CHECK(saveFccProject(ndFcc, np), "native save project");
        CHECK(!hasPdfEditSource(ndFcc, nullptr, nullptr), "native: no edit source");
        WritebackStats wbN;
        std::string outN;
        CHECK(writebackFccToPdf(ndFcc, "objects", nd, &outN, &wbN), "native new-doc writeback");
        printf("  [info] 原生新建: pages=%d created=%d written=%d removed=%d\n",
               wbN.pagesWritten, wbN.pagesCreated, wbN.objectsWritten, wbN.pathsRemoved);
        CHECK(wbN.pagesWritten == 3, "native: 3 pages written");
        CHECK(wbN.pagesCreated == 3, "native: 3 pages created");
        CHECK(wbN.objectsWritten == 5, "native: 4 paths + 1 image objects");
        CHECK(wbN.pathsRemoved == 0, "native: nothing to remove");
        CHECK(wbN.pagesUnmodified == 0, "native: first export all rebuilt");
        // 再打开: 页数/页尺寸 pt/对象类型计数/图像矩阵(位置缩放实测)
        {
            FPDF_DOCUMENT d = FPDF_LoadDocument(nd.c_str(), nullptr);
            CHECK(d && FPDF_GetPageCount(d) == 3, "native reopen: 3 pages");
            if (d) {
                for (int pgi = 0; pgi < 3; pgi++) {
                    FPDF_PAGE p = FPDF_LoadPage(d, pgi);
                    if (!p) { CHECK(false, "native reopen: page load"); continue; }
                    CHECK(std::abs(FPDF_GetPageWidth(p) - 288.0) < 1.0,
                          "native: page width pt = 600*72/150");
                    CHECK(std::abs(FPDF_GetPageHeight(p) - 216.0) < 1.0,
                          "native: page height pt = 450*72/150");
                    if (pgi == 0) {
                        int paths = 0, imgs = 0, texts = 0;
                        for (int i = 0; i < FPDFPage_CountObjects(p); i++) {
                            FPDF_PAGEOBJECT o = FPDFPage_GetObject(p, i);
                            int ty = o ? FPDFPageObj_GetType(o) : -1;
                            if (ty == FPDF_PAGEOBJ_PATH) paths++;
                            else if (ty == FPDF_PAGEOBJ_IMAGE) {
                                imgs++;
                                FS_MATRIX m;
                                if (FPDFPageObj_GetMatrix(o, &m)) {
                                    CHECK(std::abs(m.a - 57.6) < 0.6,
                                          "native img: width pt = 120*72/150");
                                    CHECK(std::abs(m.d - 43.2) < 0.6,
                                          "native img: height pt = 90*72/150");
                                    CHECK(std::abs(m.e - 168.0) < 0.6,
                                          "native img: x pt = 350*72/150");
                                    CHECK(std::abs(m.f - 115.2) < 0.6,
                                          "native img: y pt = 216-120*72/150-43.2");
                                } else CHECK(false, "native img: matrix");
                            }
                            else if (ty == FPDF_PAGEOBJ_TEXT) texts++;
                        }
                        CHECK(paths == 2, "native p0: 2 path objects");
                        CHECK(imgs == 1, "native p0: 1 image object");
                        CHECK(texts == 2, "native p0: 2 text objects");
                    }
                    FPDF_ClosePage(p);
                }
                // 渲染非空: p0 光栅化含非白像素(红填充/蓝描边/绿图像/黑文本)
                FPDF_PAGE p = FPDF_LoadPage(d, 0);
                if (p) {
                    FPDF_BITMAP bmp = FPDFBitmap_Create(288, 216, 0);
                    if (bmp) {
                        FPDFBitmap_FillRect(bmp, 0, 0, 288, 216, 0xFFFFFFFF);
                        FPDF_RenderPageBitmap(bmp, p, 0, 0, 288, 216, 0, 0);
                        const uint8_t* px = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                        int nonWhite = 0;
                        for (size_t i = 0; i < (size_t)288 * 216; i++)
                            if (px[i * 4] != 255 || px[i * 4 + 1] != 255 ||
                                px[i * 4 + 2] != 255) nonWhite++;
                        CHECK(nonWhite > 200, "native p0 render non-empty");
                        FPDFBitmap_Destroy(bmp);
                    }
                    FPDF_ClosePage(p);
                }
                FPDF_CloseDocument(d);
            }
        }
        // 导出后不注入 fcc_edit_source(#3013 父定案: 快照语义, 工程不绑定目标,
        // 每次另存按工程整份重建; .fcc 保持宿主原样)
        CHECK(!hasPdfEditSource(ndFcc, nullptr, nullptr),
              "native: no edit source injected (snapshot semantics)");
        // 二次另存同一目标: 再次整份重建, 输出与首存一致(内容级: 页数/对象类型
        // 计数/图像矩阵/渲染像素计数; PDFium 字体子集前缀随机 → 字节级不保证)
        {
            auto readBytes = [](const std::string& p) {
                std::string s;
                FILE* f = fopen(p.c_str(), "rb");
                if (f) { char buf[65536]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n); fclose(f); }
                return s;
            };
            auto contentSummary = [](const std::string& p) -> std::string {
                std::string s;
                FPDF_DOCUMENT d = FPDF_LoadDocument(p.c_str(), nullptr);
                if (!d) return "ERR";
                s += "pages=" + std::to_string(FPDF_GetPageCount(d)) + ";";
                for (int pi = 0; pi < FPDF_GetPageCount(d); pi++) {
                    FPDF_PAGE pg = FPDF_LoadPage(d, pi);
                    if (!pg) { s += "p?;"; continue; }
                    int paths = 0, imgs = 0, texts = 0, other = 0;
                    double ia = 0, id = 0, ie = 0, imf = 0;
                    for (int i = 0; i < FPDFPage_CountObjects(pg); i++) {
                        FPDF_PAGEOBJECT o = FPDFPage_GetObject(pg, i);
                        int ty = o ? FPDFPageObj_GetType(o) : -1;
                        if (ty == FPDF_PAGEOBJ_PATH) paths++;
                        else if (ty == FPDF_PAGEOBJ_IMAGE) {
                            imgs++;
                            FS_MATRIX m;
                            if (FPDFPageObj_GetMatrix(o, &m)) {
                                ia = m.a; id = m.d; ie = m.e; imf = m.f;
                            }
                        }
                        else if (ty == FPDF_PAGEOBJ_TEXT) texts++;
                        else other++;
                    }
                    char buf[192];
                    snprintf(buf, sizeof buf,
                             "p%d:pw%.1f,ph%.1f,path%d,img%d,txt%d,oth%d,"
                             "ia%.2f,id%.2f,ie%.2f,if%.2f;",
                             pi, FPDF_GetPageWidth(pg), FPDF_GetPageHeight(pg),
                             paths, imgs, texts, other, ia, id, ie, imf);
                    s += buf;
                    FPDF_BITMAP bmp = FPDFBitmap_Create(144, 108, 0);
                    if (bmp) {
                        FPDFBitmap_FillRect(bmp, 0, 0, 144, 108, 0xFFFFFFFF);
                        FPDF_RenderPageBitmap(bmp, pg, 0, 0, 144, 108, 0, 0);
                        const uint8_t* px = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                        int nw = 0;
                        for (size_t i = 0; i < (size_t)144 * 108; i++)
                            if (px[i * 4] != 255 || px[i * 4 + 1] != 255 ||
                                px[i * 4 + 2] != 255) nw++;
                        s += "nw" + std::to_string(nw) + ";";
                        FPDFBitmap_Destroy(bmp);
                    }
                    FPDF_ClosePage(pg);
                }
                FPDF_CloseDocument(d);
                return s;
            };
            std::string before = readBytes(nd);
            const std::string sum1 = contentSummary(nd);
            WritebackStats wb2;
            std::string out2;
            CHECK(writebackFccToPdf(ndFcc, "objects", nd, &out2, &wb2), "native 2nd save ok");
            printf("  [info] 原生二存: pages=%d created=%d written=%d bytes %s\n",
                   wb2.pagesWritten, wb2.pagesCreated, wb2.objectsWritten,
                   readBytes(nd) == before ? "identical" : "differ(font-subset)");
            CHECK(wb2.pagesWritten == 3 && wb2.pagesCreated == 3,
                  "native 2nd: full rebuild (snapshot semantics)");
            CHECK(wb2.pagesUnmodified == 0, "native 2nd: no page skipping");
            CHECK(contentSummary(nd) == sum1, "native 2nd: content consistent");
        }
        // 三次: 编辑页1曲线颜色(宿主重存工程) → 整份重建, 编辑生效且其余内容一致
        {
            FccProject ep3 = np;   // 原工程(像素/曲线/文本) + 编辑
            bool edited = false;
            for (auto& l : ep3.layers) {
                if (l.page != 1 || l.type != "curve") continue;
                for (auto& c : l.curves) {
                    c.line[0] = 255; c.line[1] = 0; c.line[2] = 0;   // 蓝→红描边
                    edited = true;
                }
            }
            CHECK(edited, "native edit: p1 curve recolored");
            CHECK(saveFccProject(ndFcc, ep3), "native resave edited (host re-save)");
            WritebackStats wb3;
            std::string out3;
            CHECK(writebackFccToPdf(ndFcc, "objects", nd, &out3, &wb3), "native third writeback");
            printf("  [info] 原生三存: pages=%d created=%d removed=%d written=%d\n",
                   wb3.pagesWritten, wb3.pagesCreated, wb3.pathsRemoved, wb3.objectsWritten);
            CHECK(wb3.pagesWritten == 3 && wb3.pagesCreated == 3,
                  "native third: full rebuild reflects edit");
            // 闭环: 重提取页1 → 新颜色; 页0 对象计数不变(2path+1img+2text)
            FccProject rp1;
            ExtractOptions optN;
            optN.dpi = 150.0;
            ExtractStats stN;
            CHECK(extractPdfPage(nd, 1, rp1, optN, &stN), "native third: re-extract p1");
            std::vector<FccCurve> cn;
            for (const auto& l : rp1.layers)
                if (l.type == "curve") cn.insert(cn.end(), l.curves.begin(), l.curves.end());
            CHECK(hasStrokeColor(cn, 255, 0, 0), "native third: new color roundtrip");
            FPDF_DOCUMENT d = FPDF_LoadDocument(nd.c_str(), nullptr);
            if (d) {
                FPDF_PAGE p = FPDF_LoadPage(d, 0);
                int cnt = 0;
                if (p) {
                    for (int i = 0; i < FPDFPage_CountObjects(p); i++)
                        if (FPDFPage_GetObject(p, i)) cnt++;
                    FPDF_ClosePage(p);
                }
                CHECK(cnt == 5, "native third: p0 objects intact (2path+1img+2text)");
                FPDF_CloseDocument(d);
            }
        }
    }

    // ---- (#15332/#2944) webp/avif 风格像素条目: 宿主解码器注入路径 ----
    // 单测无宿主 → pdfvec::setHostDecoder 注入假解码器(lambda, 非 PNG 字节
    // 返回固定 RGBA 与尺寸) 模拟 host->decode_image_memory。断言: 原生新建
    // 导出该页生成 IMAGE 对象且矩阵尺寸按解码器返回尺寸计算; hostDecoder
    // 未注入(修复前现状) → 不产对象(现行为不变, 仅 stderr 多失败原因诊断)。
    {
        auto wfFcc = (tmp / "native_webp.fcc").string();
        auto wfOut = (tmp / "native_webp.pdf").string();
        // 画布 600x450 @150dpi → 页 288x216pt; 2 个原生像素层(先按 PNG 工程落盘,
        // 再改写 zip 像素条目为 webp/avif 字节 + stack.xml src 换扩展名 = 与宿主
        // 重存工程(data/layerN.webp|avif)同构)
        FccProject npw;
        npw.canvasW = 600;
        npw.canvasH = 450;
        npw.metadataJson.clear();   // 原生工程: 无 fcc_edit_source
        auto addPixLayer = [&npw](const char* name, int x, int y) {
            FccLayer l;
            l.name = name;
            l.type = "normal";
            l.page = 0;
            l.w = 64; l.h = 48;   // 落盘 PNG 占位尺寸(改写 webp/avif 后不再参与)
            l.offX = x; l.offY = y;
            l.rgba.assign((size_t)64 * 48 * 4, 0);
            for (size_t i = 0; i < (size_t)64 * 48; i++) {
                l.rgba[i * 4 + 1] = 200; l.rgba[i * 4 + 2] = 80;
                l.rgba[i * 4 + 3] = 255;
            }
            npw.layers.push_back(std::move(l));
        };
        addPixLayer("P1 native3p", 100, 50);   // → webp 条目
        addPixLayer("avif层", 300, 200);       // → avif 条目
        CHECK(saveFccProject(wfFcc, npw), "webp: save project");
        {
            std::string zip;
            FILE* f = fopen(wfFcc.c_str(), "rb");
            if (f) { char buf[65536]; size_t n; while ((n = fread(buf, 1, sizeof buf, f)) > 0) zip.append(buf, n); fclose(f); }
            CHECK(!zip.empty(), "webp: fcc bytes read");
            std::vector<pdffcc::ZipEntry> entries;
            CHECK(pdffcc::readZipStoreAll(zip, entries), "webp: zip entries parsed");
            // 含 \x00 字节串: char 数组+显式长度构造(字面量→const char* 隐式
            // 构造 std::string 会被 strlen 在首个 \x00 截断)
            const char webpRaw[] =
                "RIFF\x18\x00\x00\x00" "WEBPVP8 fake-webp-payload";
            const std::string webpBytes(webpRaw, sizeof webpRaw - 1);
            const char avifRaw[] =
                "\x00\x00\x00\x1C" "ftypavif\x00\x00\x00\x00" "avifmif1fake-avif";
            const std::string avifBytes(avifRaw, sizeof avifRaw - 1);
            bool wDone = false, aDone = false;
            for (auto& e : entries) {
                if (e.name == "data/layer0.png") {
                    e.name = "data/layer0.webp";
                    e.data = webpBytes;
                    e.crc = pdffcc::crc32Calc(e.data.data(), e.data.size());
                    wDone = true;
                } else if (e.name == "data/layer1.png") {
                    e.name = "data/layer1.avif";
                    e.data = avifBytes;
                    e.crc = pdffcc::crc32Calc(e.data.data(), e.data.size());
                    aDone = true;
                } else if (e.name == "stack.xml") {
                    size_t p;
                    while ((p = e.data.find("data/layer0.png")) != std::string::npos)
                        e.data.replace(p, 15, "data/layer0.webp");
                    while ((p = e.data.find("data/layer1.png")) != std::string::npos)
                        e.data.replace(p, 15, "data/layer1.avif");
                    e.crc = pdffcc::crc32Calc(e.data.data(), e.data.size());
                }
            }
            CHECK(wDone && aDone, "webp: pixel entries swapped");
            std::string zip2 = pdffcc::buildZipStore(entries);
            FILE* wf = fopen(wfFcc.c_str(), "wb");
            CHECK(wf != nullptr, "webp: fcc rewrite open");
            if (wf) { fwrite(zip2.data(), 1, zip2.size(), wf); fclose(wf); }
        }
        // 载入验证: src 指向 webp/avif 条目; 默认无宿主解码器
        {
            FccProjectIn pin;
            CHECK(pdffcc::loadFccProjectCurves(wfFcc, pin), "webp: project reload");
            CHECK(pin.layers.size() == 2, "webp: 2 layers loaded");
            CHECK(pin.layers[0].src == "data/layer0.webp" &&
                      pin.layers[1].src == "data/layer1.avif",
                  "webp: src entries point to webp/avif");
            CHECK(pin.layers[0].name == "P1 native3p" &&
                      pin.layers[0].type == "normal" && pin.layers[0].page == 0,
                  "webp: layer parsed (name/type/page)");
            CHECK(!pdfvec::hostDecoder(), "webp: hostDecoder null by default");
        }
        // 1) hostDecoder 未注入(修复前现状): webp/avif 条目不可解 → 不产对象
        WritebackStats wbW0;
        std::string outW0;
        CHECK(writebackFccToPdf(wfFcc, "objects", wfOut, &outW0, &wbW0),
              "webp: writeback null-decoder ok");
        CHECK(wbW0.pagesCreated == 1 && wbW0.objectsWritten == 0,
              "webp null: page created, 0 objects");
        {
            FPDF_DOCUMENT d = FPDF_LoadDocument(wfOut.c_str(), nullptr);
            CHECK(d && FPDF_GetPageCount(d) == 1, "webp null: 1 page");
            if (d) {
                FPDF_PAGE p = FPDF_LoadPage(d, 0);
                int imgs = 0;
                if (p) {
                    for (int i = 0; i < FPDFPage_CountObjects(p); i++)
                        if (FPDFPageObj_GetType(FPDFPage_GetObject(p, i)) ==
                            FPDF_PAGEOBJ_IMAGE) imgs++;
                    FPDF_ClosePage(p);
                }
                CHECK(imgs == 0, "webp null: no IMAGE object (现行为不变)");
                FPDF_CloseDocument(d);
            }
        }
        // 2) 注入假解码器: RIFF(webp)→80x60 / 其他非PNG(avif)→72x54 固定 RGBA
        pdfvec::HostDecodeFn fakeDecoder = +[](const uint8_t* data, int size, int,
                                                uint8_t** outBuf, int* outW, int* outH,
                                                int* oW, int* oH) -> bool {
            if (size >= 4 && !memcmp(data, "\x89PNG", 4)) return false;   // PNG 让位插件自解
            static std::vector<uint8_t> sbuf;   // 静态持有(契约: 下次调用前有效)
            const bool webp = size >= 4 && !memcmp(data, "RIFF", 4);
            const int w = webp ? 80 : 72, h = webp ? 60 : 54;
            sbuf.assign((size_t)w * h * 4, 0);
            for (size_t i = 0; i < (size_t)w * h; i++) {
                sbuf[i * 4 + 1] = 200; sbuf[i * 4 + 2] = 80; sbuf[i * 4 + 3] = 255;
            }
            *outBuf = sbuf.data();
            *outW = w; *outH = h;
            if (oW) *oW = w;
            if (oH) *oH = h;
            return true;
        };
        pdfvec::setHostDecoder(fakeDecoder);
        WritebackStats wbW1;
        std::string outW1;
        CHECK(writebackFccToPdf(wfFcc, "objects", wfOut, &outW1, &wbW1),
              "webp: writeback with decoder ok");
        CHECK(wbW1.pagesCreated == 1 && wbW1.objectsWritten == 2,
              "webp dec: 2 image objects written");
        {
            FPDF_DOCUMENT d = FPDF_LoadDocument(wfOut.c_str(), nullptr);
            CHECK(d && FPDF_GetPageCount(d) == 1, "webp dec: 1 page");
            if (d) {
                FPDF_PAGE p = FPDF_LoadPage(d, 0);
                int imgs = 0;
                double a[2] = {0, 0}, dd[2] = {0, 0}, e[2] = {0, 0}, ff[2] = {0, 0};
                if (p) {
                    for (int i = 0; i < FPDFPage_CountObjects(p); i++) {
                        FPDF_PAGEOBJECT o = FPDFPage_GetObject(p, i);
                        if (!o || FPDFPageObj_GetType(o) != FPDF_PAGEOBJ_IMAGE) continue;
                        FS_MATRIX m;
                        if (!FPDFPageObj_GetMatrix(o, &m)) continue;
                        if (imgs < 2) {
                            a[imgs] = m.a; dd[imgs] = m.d;
                            e[imgs] = m.e; ff[imgs] = m.f;
                        }
                        imgs++;
                    }
                    FPDF_ClosePage(p);
                }
                CHECK(imgs == 2, "webp dec: 2 IMAGE objects on page");
                // 对象序=层序: [0]=webp层(解码80x60, off 100,50) → a=80*72/150=38.4,
                // d=60*72/150=28.8, e=100*72/150=48, f=216-50*72/150-28.8=163.2
                // [1]=avif层(解码72x54, off 300,200) → a=34.56, d=25.92, e=144,
                // f=216-200*72/150-25.92=94.08 (矩阵尺寸来自解码器返回尺寸)
                CHECK(std::abs(a[0] - 38.4) < 0.3, "webp img: width pt = 80*72/150");
                CHECK(std::abs(dd[0] - 28.8) < 0.3, "webp img: height pt = 60*72/150");
                CHECK(std::abs(e[0] - 48.0) < 0.3, "webp img: x pt = 100*72/150");
                CHECK(std::abs(ff[0] - 163.2) < 0.3, "webp img: y pt = 216-50*72/150-28.8");
                CHECK(std::abs(a[1] - 34.56) < 0.3, "avif img: width pt = 72*72/150");
                CHECK(std::abs(dd[1] - 25.92) < 0.3, "avif img: height pt = 54*72/150");
                CHECK(std::abs(e[1] - 144.0) < 0.3, "avif img: x pt = 300*72/150");
                CHECK(std::abs(ff[1] - 94.08) < 0.3, "avif img: y pt = 216-200*72/150-25.92");
                FPDF_CloseDocument(d);
            }
        }
        pdfvec::setHostDecoder(nullptr);   // 复原(不污染后续测试)
    }

    // ---- (#15332) 原生空工程(无图层) → 1 页空画布; 无目标路径拒绝 ----
    {
        FccProject en;
        en.canvasW = 100;
        en.canvasH = 100;
        en.metadataJson.clear();
        auto ef = (tmp / "native_empty.fcc").string();
        CHECK(saveFccProject(ef, en), "native empty save");
        WritebackStats we;
        std::string oe;
        CHECK(!writebackFccToPdf(ef, "objects", "", &oe, &we),
              "native empty: no target rejected");
        auto ep = (tmp / "native_empty.pdf").string();
        CHECK(writebackFccToPdf(ef, "objects", ep, &oe, &we), "native empty: 1 blank page");
        CHECK(we.pagesWritten == 1 && we.pagesCreated == 1, "native empty: 1 page");
        FPDF_DOCUMENT d = FPDF_LoadDocument(ep.c_str(), nullptr);
        CHECK(d && FPDF_GetPageCount(d) == 1, "native empty: reopen 1 page");
        if (d) {
            FPDF_PAGE p = FPDF_LoadPage(d, 0);
            if (p) {
                CHECK(std::abs(FPDF_GetPageWidth(p) - 48.0) < 0.5, "native empty: 48pt width");
                CHECK(std::abs(FPDF_GetPageHeight(p) - 48.0) < 0.5, "native empty: 48pt height");
                CHECK(FPDFPage_CountObjects(p) == 0, "native empty: 0 objects");
                FPDF_ClosePage(p);
            }
            FPDF_CloseDocument(d);
        }
    }

    // ---- 失败路径 ----
    WritebackStats wbf;
    CHECK(!writebackFccToPdf(fccA, "objects", "no_such.pdf", nullptr, &wbf), "missing pdf rejected");
    CHECK(!writebackFccToPdf("no_such.fcc", "objects", "", nullptr, &wbf), "missing fcc rejected");

    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
