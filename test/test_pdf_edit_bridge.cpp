// test_pdf_edit_bridge.cpp — v47 编辑桥集成测试
// makeEditProject: (#2960) 无后缀=懒提取仅入口页 → 单一工程落盘(源同目录
//   .fcc_cache/<stem>.fcc); "#pgN"=增量片段(.fcc_cache/<stem>_pgN.fcc) + 该页基线
//   并入主工程 sidecar; "#thN[:maxDim]"=单页缩略图 PNG。"#bg*" 惰性背景不变。
// saveBackToSource: 模式从工程 metadata fcc_writeback_mode 解析; 按图层 page 分发回各页
#define NOMINMAX   // fpdfview 头链引入 windows.h: 屏蔽 min/max 宏污染 std::max
#include "../src/pdf_edit_bridge.h"
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_vec_internal.h"   // (#2967) objExtractable/objIsImage: 每对象一层权威断言
#include "../src/pdf_fcc_format.h"
#include "../3rd/pdfium/include/fpdf_edit.h"   // (#2947) 页对象类型计数(TEXT 保留断言)
#include <cstdio>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <fstream>
#include <set>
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

// "P{n+1} "页 id 前缀与 layer.page 归宿一致(自动命名要求)
static bool nameMatchesPage(const std::string& name, int page) {
    std::string pfx = "P" + std::to_string(page + 1) + " ";
    return page >= 0 && name.compare(0, pfx.size(), pfx) == 0;
}

// (#2968/#2983-R6 z序断言) 带锚层: 组内 objIdx 严格升序; **同类型**(curve/text)
// 跨层 objIdx 全局升序(重排并组只跨异类夹层, 同类型相对次序恒保持), IMAGE 同理;
// 跨类型层的 objIdx 区间允许穿插(R6 不相交重排语义)。无锚层不参与。
static bool stackOrderedByObjIdx(const std::vector<pdffcc::FccLayerIn>& layers, int page) {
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

// 同断言(工程对象侧; 写回重提取产物为 FccLayer)
static bool stackOrderedByObjIdx(const std::vector<pdffcc::FccLayer>& layers, int page) {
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

// (#2968 分段产层权威断言): PDFium 枚举构造期望可成层序列(CURVE/IMAGE/TEXT)的
// 连续同类分段 → curve/text 层数=对应段数(IMAGE 逐对象一层)且各层 objIdx 组覆盖
// 对象集与逐对象版完全相同(合并只减层数不丢对象) — z 序与"组内对象数与层数"核心口径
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
            out.back().objs.push_back(i);   // 同类连续合并(IMAGE 除外=逐对象)
        else
            out.push_back({kind[i], {i}});
    }
    FPDF_ClosePage(pg);
    FPDF_CloseDocument(d);
}

// 分段层权威断言(FccLayerIn 工程读回侧): 层数=期望段数 + 组覆盖集=全部可成层对象
static void checkSegmentLayersIn(const std::vector<pdffcc::FccLayerIn>& layers, int page,
                                 const std::string& pdf, const char* tag) {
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
        if (page >= 0 && l.page != page) continue;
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
    printf("  [info] %s: 段数期望 curve=%zu text=%zu → 实际 curve=%zu text=%zu\n",
           tag, wantCurve, wantText, gotCurve, gotText);
    CHECK(stackOrderedByObjIdx(layers, page), tag);
}

// 读文件字节(UTF-8 路径转宽, 失败返回空)
static std::vector<uint8_t> readBytesLocal(const std::string& p) {
    std::ifstream is(std::filesystem::path(p), std::ios::binary);
    if (!is) return {};
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(is)),
                                std::istreambuf_iterator<char>());
}

// metadata 字符串键值提取(值无转义字符; 键缺失返回空串)
static std::string metaVal(const std::string& json, const char* key) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return {};
    size_t e = json.find('"', p + pat.size());
    if (e == std::string::npos) return {};
    return json.substr(p + pat.size(), e - p - pat.size());
}

// FccLayerIn → FccLayer 全字段(模拟宿主把片段图层铺进主工程; 像素不参与签名)
static pdffcc::FccLayer layerFromIn(const pdffcc::FccLayerIn& l) {
    pdffcc::FccLayer o;
    o.name = l.name; o.type = l.type; o.page = l.page;
    o.vectorMode = l.vectorMode; o.visible = l.visible; o.opacity = l.opacity;
    o.curves = l.curves;
    o.offX = l.offX; o.offY = l.offY; o.scaleX = l.scaleX; o.scaleY = l.scaleY;
    o.rotation = l.rotation;
    o.image = l.image; o.imgEdited = l.imgEdited; o.imgHash = l.imgHash;
    o.imgBaseOffX = l.imgBaseOffX; o.imgBaseOffY = l.imgBaseOffY;
    o.imgBaseScaleX = l.imgBaseScaleX; o.imgBaseScaleY = l.imgBaseScaleY;
    o.imgMat = l.imgMat;
    o.textboxes = l.textboxes;
    o.objIdx = l.objIdx;
    o.objSegs = l.objSegs;   // (#2968) 分段表随层保留(宿主铺层须透传)
    return o;
}

int main() {
    printf("=== pdf_edit_bridge 单测 ===\n");
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "fcc_bridge";
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    auto pdf = (tmp / "bridge_doc.pdf").string();
    std::error_code ec;
    std::filesystem::copy_file("test_vector.pdf", pdf, ec);
    if (ec) { printf("[SKIP] test_vector.pdf 缺失\n"); return 2; }

    // ---- makeEditProject(全页工程) ----
    setCurrentPage(0);
    const char* p1 = makeEditProject(pdf.c_str());
    CHECK(p1 && *p1, "makeEditProject returns path");
    // 静态缓冲语义: 调用方必须立即拷贝(后续调用覆盖缓冲) — 测试同样先拷贝
    std::string proj1 = p1 ? std::string(p1) : std::string();
    if (!proj1.empty()) {
        const std::string& proj = proj1;
        printf("  [info] project = %s\n", proj.c_str());
        auto expect = (tmp / ".fcc_cache" / "bridge_doc.fcc").string();
        CHECK(proj == expect, "project path convention (single project per pdf)");
        CHECK(std::filesystem::exists(proj), "project file exists");
        FccProjectIn in;
        CHECK(pdffcc::loadFccProjectCurves(proj, in), "reload project");
        // (#2968 分段合并产层) entry 页: [残底 "P1 PDF 背景"(最底)] + 可成层对象
        // objIndex 升序 z 序列的**同类连续分段**层(矢量→curve 段 / TEXT→text 段 /
        // IMAGE→normal 逐对象一层); 被 IMAGE/异类打断另起一组。
        size_t nCurve = 0, nBg = 0, nText = 0, nImg = 0;
        bool bgNamed = false, bgBottom = false;
        for (size_t i = 0; i < in.layers.size(); i++) {
            const auto& l = in.layers[i];
            if (l.type == "curve") nCurve++;
            else if (l.type == "text") nText++;
            else if (l.image) nImg++;
            else { nBg++; if (l.name == "P1 PDF 背景") { bgNamed = true; bgBottom = (i == 0); } }
        }
        CHECK(nBg == 1 && bgNamed && bgBottom, "#2968 残底槽层唯一且位于页组最底");
        CHECK(nText >= 1 && nCurve >= 1, "#2968 curve/text 段层(连续同类合并)");
        checkSegmentLayersIn(in.layers, 0, pdf, "#2968 z序断言: 组首objIndex升序→同类型层objIndex全局升序(#2983-R6)");
        // (#2968) curve 段层带分段表 fcc_objsegs(段内对象序:曲线数)
        bool segsOk = true;
        for (const auto& l : in.layers)
            if (l.type == "curve" && l.objSegs.empty()) segsOk = false;
        CHECK(segsOk, "#2968 curve 段层带 fcc_objsegs 分段表");
        size_t fillN = 0, strokeN = 0;
        // (#2966 颜色链路结论) 落盘工程 reload 后 fill 曲线仍携带真实填充色
        // (白底矩形=255,255,255,255 / 红矩形=255,0,0,255; 样式缺色或 alpha=0
        // = 宿主"白色标题空心轮廓"的第一嫌疑, 此处直接排除插件侧数据问题)
        bool hasWhiteFill = false, hasRedFill = false, allOpaque = true, tokCarried = true;
        for (const auto& l : in.layers) {
            if (l.type != "curve") continue;
            for (const auto& c : l.curves) {
                (c.fill ? fillN : strokeN)++;
                if (!c.fill) continue;
                if (c.c1[0] == 255 && c.c1[1] == 255 && c.c1[2] == 255 && c.c1[3] == 255)
                    hasWhiteFill = true;
                if (c.c1[0] == 255 && c.c1[1] == 0 && c.c1[2] == 0 && c.c1[3] == 255)
                    hasRedFill = true;
                if (c.c1[3] != 255 || c.c2[3] != 255 || c.line[3] != 255) allOpaque = false;
                if (!c.styleTok) tokCarried = false;
            }
        }
        CHECK(hasWhiteFill, "#2966 白色填充曲线颜色真实(白 255³)");
        CHECK(hasRedFill, "#2966 红色填充曲线颜色真实(255,0,0)");
        CHECK(allOpaque, "#2966 fill 曲线 c1/c2/line alpha 全 255");
        CHECK(tokCarried, "#2966 fill 曲线 S token 携带样式(宿主 token 优先解析)");
        CHECK(bgNamed, "bg layer name");
        CHECK(fillN == 4, "fill curves");
        CHECK(strokeN == 5, "stroke curves");
        CHECK(in.metadataJson.find("fcc_edit_source") != std::string::npos, "edit source key");
        // (#2944) 页归宿标注 + 命名含页 id
        bool allTagged = true, allNamed = true;
        for (const auto& l : in.layers) {
            if (l.page < 0) allTagged = false;
            if (!nameMatchesPage(l.name, l.page)) allNamed = false;
        }
        CHECK(allTagged, "every layer carries page attribution");
        CHECK(allNamed, "every layer name carries P{n} prefix");
        CHECK(in.metadataJson.find("\"pdf_all_pages\":1") != std::string::npos,
              "metadata marks all-page project");
        CHECK(in.metadataJson.find("\"pdf_pages\"") != std::string::npos,
              "metadata carries per-page geometry table");
    }
    // 静态缓冲稳定性(立即拷贝语义)
    setCurrentPage(0);
    const char* p2 = makeEditProject(pdf.c_str());
    CHECK(p2 && std::string(p2) == proj1, "static buffer stable");

    // ---- (#2944) 多页 PDF: 全页图层进同一工程, 各层归属其页 ----
    {
        auto pdfM = (tmp / "bridge_multi.pdf").string();
        std::filesystem::copy_file("test_multipage.pdf", pdfM, ec);
        if (ec) { printf("[SKIP] test_multipage.pdf 缺失\n"); }
        else {
            pdfvec::ensurePdfiumInit();
            setCurrentPage(0);
            const char* pm = makeEditProject(pdfM.c_str());
            CHECK(pm && *pm, "multi-page project created");
            std::string projM = pm ? std::string(pm) : std::string();   // 静态缓冲立即拷贝
            FccProjectIn in;
            if (!projM.empty()) CHECK(pdffcc::loadFccProjectCurves(projM, in), "reload multi project");
            int maxPage = -1, tagged = 0, curveLayers = 0;
            for (const auto& l : in.layers) {
                if (l.page >= 0) { tagged++; maxPage = std::max(maxPage, l.page); }
                if (!nameMatchesPage(l.name, l.page)) { g_fail++; printf("[FAIL] multi layer name/page mismatch: %s page=%d\n", l.name.c_str(), l.page); }
                if (l.type == "curve") curveLayers++;
            }
            CHECK(tagged == (int)in.layers.size() && tagged > 0, "multi: all layers page-tagged");
            // (#2960) 懒加载: 无后缀请求只提取入口页, 其他页不产图层
            CHECK(maxPage == 0, "#2960 multi lazy: layers only for entry page");
            printf("  [info] multi layers=%d curveLayers=%d maxPage=%d\n",
                   (int)in.layers.size(), curveLayers, maxPage);
            // 几何表须覆盖全部页(与页号无关的写回基准)
            int geomCount = 0;
            {
                size_t pos = in.metadataJson.find("\"pdf_pages\"");
                size_t lb = pos == std::string::npos ? std::string::npos : in.metadataJson.find('[', pos);
                size_t rb = lb == std::string::npos ? std::string::npos : in.metadataJson.find(']', lb);
                if (lb != std::string::npos && rb != std::string::npos)
                    for (size_t i = lb; i < rb; i++) if (in.metadataJson[i] == '{') geomCount++;
            }
            CHECK(geomCount >= 2, "multi: pdf_pages covers >1 page");
            // 背景位图只给 entryPage(画布尺寸页), 其余页仅曲线
            int bgCount = 0;
            for (const auto& l : in.layers) if (l.type == "normal") bgCount++;
            CHECK(bgCount == 1, "multi: single background layer (entry page only)");

            // ---- 按 page 写回: 给第2页(page=1)加一条描边矩形 → 只影响该页 ----
            pdffcc::FccProject proj;
            proj.canvasW = in.canvasW;
            proj.canvasH = in.canvasH;
            for (const auto& l : in.layers) {
                pdffcc::FccLayer wl;
                wl.name = l.name; wl.type = l.type; wl.page = l.page;
                wl.vectorMode = l.vectorMode; wl.visible = l.visible;
                wl.opacity = l.opacity; wl.curves = l.curves;
                proj.layers.push_back(std::move(wl));
            }
            int strokeOn1 = -1;
            size_t curvesOn1 = 0;
            for (size_t i = 0; i < proj.layers.size(); i++) {
                if (proj.layers[i].page == 1 && proj.layers[i].type == "curve") {
                    strokeOn1 = (int)i; curvesOn1 = proj.layers[i].curves.size();
                }
            }
            pdffcc::FccCurve mark;
            mark.isRect = true;
            mark.xs = {0.55f, 0.9f, 0.9f, 0.55f};
            mark.ys = {0.05f, 0.05f, 0.25f, 0.25f};
            mark.line[0] = 255; mark.line[1] = 0; mark.line[2] = 0;
            if (strokeOn1 >= 0) proj.layers[strokeOn1].curves.push_back(mark);
            else {
                pdffcc::FccLayer l;
                l.name = "P2 手写描边"; l.type = "curve"; l.page = 1; l.vectorMode = true;
                l.curves.push_back(mark);
                proj.layers.push_back(std::move(l));
            }
            proj.metadataJson = in.metadataJson;
            // (#14960) 锚点链: 插入页 id=99 → 锚定原第1页(index1)。写回必须把新页
            // 插到该页**之前**(新页最终 index=1, 原p1及其后各页整体后移一位)
            {
                auto rb = proj.metadataJson.rfind('}');
                if (rb != std::string::npos)
                    proj.metadataJson.insert(rb, ",\"fcc_insert_pages\":\"99:1\"");
            }
            // (#14960) 「插入的新页」归宿(page>=源页数): 写回时须在 PDF 中新建一页承载
            pdffcc::FccLayer ins;
            ins.name = "插入页手写描边";
            ins.type = "curve";
            ins.page = 99;                 // 远超源页数 → 新建页归宿
            ins.vectorMode = true;
            pdffcc::FccCurve imark;
            imark.isRect = true;
            imark.xs = {0.1f, 0.4f, 0.4f, 0.1f};
            imark.ys = {0.6f, 0.6f, 0.85f, 0.85f};
            imark.line[1] = 255;
            ins.curves.push_back(imark);
            proj.layers.push_back(std::move(ins));
            CHECK(pdffcc::saveFccProject(projM, proj), "save multi project");
            size_t curvesOn0 = 0;
            for (size_t i = 0; i < proj.layers.size(); i++)
                if (proj.layers[i].page == 0 && proj.layers[i].type == "curve")
                    curvesOn0 += proj.layers[i].curves.size();
            CHECK(saveBackToSource(pdfM.c_str(), projM.c_str()) == 1, "multi saveBackToSource objects");
            // 重提取全页: 新页必须落在锚点页之前 → 最终 index1=新页, 原p1内容位移到 index2
            pdfvec::ExtractOptions opt;
            opt.dpi = 96.0;
            pdffcc::FccProject re;
            pdfvec::ExtractStats rst;
            CHECK(pdfvec::extractPdfAllPages(pdfM, 0, re, opt, &rst), "multi re-extract all pages");
            size_t page0Curves = 0, newPageCurves = 0, shiftedP1Curves = 0;
            for (const auto& l : re.layers) {
                if (l.type != "curve") continue;
                if (l.page == 0) page0Curves += l.curves.size();
                else if (l.page == 1) newPageCurves += l.curves.size();
                else if (l.page == 2) shiftedP1Curves += l.curves.size();
            }
            printf("  [info] srcPages=%d → pagesExtracted=%d; p0 %zu→%zu, 新页@idx1=%zu, 原p1@idx2=%zu(写回前%zu)\n",
                   geomCount, rst.pagesExtracted, curvesOn0, page0Curves,
                   newPageCurves, shiftedP1Curves, curvesOn1);
            CHECK(rst.pagesExtracted == geomCount + 1, "总页数+1(插入新页)");
            CHECK(page0Curves == curvesOn0, "锚点之前的页内容不受影响");
            CHECK(newPageCurves >= 1 && newPageCurves <= 3, "新页按锚点落在原p1之前(idx1)并承载其曲线");
            CHECK(shiftedP1Curves >= curvesOn1, "原p1整体后移一位且保留自身内容+新增标记");
        }
    }

    // ---- (#2960) 懒加载协议: 仅入口页 / #pgN 增量片段 / sidecar 基线 / #thN 缩略图 ----
    {
        auto pdfL = (tmp / "bridge_lazy.pdf").string();
        std::filesystem::copy_file("test_multipage.pdf", pdfL, ec);
        if (ec) { printf("[SKIP] test_multipage.pdf 缺失\n"); }
        else {
            pdfvec::ensurePdfiumInit();
            setCurrentPage(0);

            // 1) 无后缀 = 懒提取(仅入口页图层; metadata 仍含全页几何)
            const char* pL = makeEditProject(pdfL.c_str());
            CHECK(pL && *pL, "#2960 lazy project path returned");
            std::string projL = pL ? std::string(pL) : "";
            FccProjectIn in;
            if (!projL.empty()) CHECK(pdffcc::loadFccProjectCurves(projL, in), "#2960 lazy reload");
            int maxPage = -1;
            for (const auto& l : in.layers) maxPage = std::max(maxPage, l.page);
            CHECK(maxPage == 0, "#2960 lazy: 仅入口页图层(未解析全部页)");
            std::vector<pdfvec::PageGeom> geoms;
            CHECK(pdfvec::pdfPageGeometries(pdfL, 150.0, 8192, geoms), "#2960 page geometries");
            int geomCount = 0;
            {
                size_t pos = in.metadataJson.find("\"pdf_pages\"");
                size_t lb = pos == std::string::npos ? std::string::npos : in.metadataJson.find('[', pos);
                size_t rb = lb == std::string::npos ? std::string::npos : in.metadataJson.find(']', lb);
                if (lb != std::string::npos && rb != std::string::npos)
                    for (size_t i = lb; i < rb; i++) if (in.metadataJson[i] == '{') geomCount++;
            }
            CHECK(geomCount == (int)geoms.size() && geomCount >= 2,
                  "#2960 metadata pdf_pages covers every page(宿主列页行)");
            {
                std::string sigs = metaVal(in.metadataJson, "pdf_page_sigs");
                CHECK(!sigs.empty() && sigs.find(',') == std::string::npos &&
                      sigs.rfind("0:", 0) == 0, "#2960 baseline covers entry page only");
            }

            // 2) #pgN = 该页全部图层对象片段(不含背景; canvas=主工程画布)
            const char* pf = makeEditProject((pdfL + "#pg1").c_str());
            CHECK(pf && *pf, "#2960 #pg1 returns fragment path");
            std::string frag = pf ? std::string(pf) : "";
            CHECK(!frag.empty() && std::filesystem::exists(frag), "#2960 fragment file exists");
            FccProjectIn fin;
            if (!frag.empty()) CHECK(pdffcc::loadFccProjectCurves(frag, fin), "#2960 fragment reload");
            CHECK(fin.canvasW == in.canvasW && fin.canvasH == in.canvasH,
                  "#2960 fragment canvas == main project canvas");
            bool allPage1 = true, hasBg = false, taggedFrag = true;
            for (const auto& l : fin.layers) {
                if (l.page != 1) allPage1 = false;
                if (l.name.find("PDF 背景") != std::string::npos) hasBg = true;
                if (!nameMatchesPage(l.name, l.page)) taggedFrag = false;
            }
            CHECK(allPage1 && taggedFrag, "#2960 fragment layers page-tagged to page 1");
            CHECK(!hasBg, "#2960 fragment carries no PDF background layer(#bg 管线建层)");
            CHECK(!metaVal(fin.metadataJson, "pdf_page_sigs").empty() &&
                  metaVal(fin.metadataJson, "pdf_page_sigs").rfind("1:", 0) == 0,
                  "#2960 fragment metadata carries page-1 baseline");
            printf("  [info] #pg1 fragment layers=%d canvas=%dx%d obj=%zu img=%zu text=%zu\n",
                   (int)fin.layers.size(), fin.canvasW, fin.canvasH,
                   metaVal(fin.metadataJson, "pdf_obj_sigs").size(),
                   metaVal(fin.metadataJson, "pdf_img_sigs").size(),
                   metaVal(fin.metadataJson, "pdf_text_sigs").size());

            // 3) 容器条目基线合并(#3036: 元数据唯一载体=工程内".fcc.json"条目)
            std::string scJson;
            {
                auto pzv = readBytesLocal(projL);
                std::string pz(pzv.begin(), pzv.end());
                CHECK(pdffcc::readZipStore(pz, ".fcc.json", scJson),
                      "#2960 container meta entry readable");
            }
            CHECK(metaVal(scJson, "pdf_page_sigs").find("1:") != std::string::npos,
                  "#2960 container merged page-1 page sig");
            CHECK(metaVal(scJson, "pdf_obj_sigs").find("1:") != std::string::npos,
                  "#2960 container merged page-1 obj baseline");
            CHECK(scJson.find("\"pdf_all_pages\"") != std::string::npos &&
                  scJson.find("\"fcc_edit_source\"") != std::string::npos &&
                  scJson.find("\"pdf_pages\"") != std::string::npos,
                  "#2960 container keeps full-project keys(合并非覆盖)");

            // 4) 幂等: 同页重复请求命中缓存(不重解析 → 文件 mtime 不变)
            {
                std::error_code e1, e2;
                auto m1 = std::filesystem::last_write_time(frag, e1);
                const char* pf2 = makeEditProject((pdfL + "#pg1").c_str());
                auto m2 = std::filesystem::last_write_time(frag, e2);
                CHECK(pf2 && std::string(pf2) == frag, "#2960 #pgN cache returns same path");
                CHECK(!e1 && !e2 && m1 == m2, "#2960 #pgN cache hit(无重复解析)");
            }

            // 5) #thN[:maxDim] 单页缩略图 PNG
            const char* pt = makeEditProject((pdfL + "#th1:64").c_str());
            CHECK(pt && *pt, "#2960 #th1 returns thumbnail path");
            if (pt) {
                auto png = readBytesLocal(pt);
                CHECK(png.size() > 24 && png[0] == 0x89 && png[1] == 'P' &&
                      png[2] == 'N' && png[3] == 'G', "#2960 thumbnail is PNG");
                if (png.size() > 24) {
                    int w = (png[16] << 24) | (png[17] << 16) | (png[18] << 8) | png[19];
                    int h = (png[20] << 24) | (png[21] << 16) | (png[22] << 8) | png[23];
                    CHECK(w > 0 && w <= 64 && h > 0 && h <= 64, "#2960 thumbnail honors maxDim");
                }
            }

            // 6) 片段图层并入主工程 + sidecar metadata → 写回: 全部页未编辑 →
            //    writeback pagesWritten=0(源 PDF 字节不动 = 基线判定正确)
            {
                auto before = readBytesLocal(pdfL);
                pdffcc::FccProject merged;
                merged.canvasW = in.canvasW;
                merged.canvasH = in.canvasH;
                for (const auto& l : in.layers) merged.layers.push_back(layerFromIn(l));
                for (const auto& l : fin.layers) merged.layers.push_back(layerFromIn(l));
                merged.metadataJson = scJson;
                CHECK(pdffcc::saveFccProject(projL, merged), "#2960 merged project saved");
                CHECK(saveBackToSource(pdfL.c_str(), projL.c_str()) == 1,
                      "#2960 writeback after lazy merge");
                auto after = readBytesLocal(pdfL);
                CHECK(before.size() == after.size() && before == after,
                      "#2960 未编辑增量合并写回跳过(源 PDF 字节不动)");
            }

            // 6b) #bgN / #bgntN 惰性背景(#2952 语义回归: 后缀分派重写后须不变)
            {
                const char* pb = makeEditProject((pdfL + "#bg2").c_str());
                CHECK(pb && *pb, "#2960 #bg2 returns PNG path");
                CHECK(pb && std::string(pb).find("_p2_bg.png") != std::string::npos,
                      "#2960 #bgN 缓存名含正确页号");
                auto bgBytes = pb ? readBytesLocal(pb) : std::vector<uint8_t>();
                CHECK(bgBytes.size() > 24 && bgBytes[0] == 0x89 && bgBytes[1] == 'P',
                      "#2960 #bg2 output is PNG");
                if (bgBytes.size() > 24 && geoms.size() > 2) {
                    int bw = (bgBytes[16] << 24) | (bgBytes[17] << 16) | (bgBytes[18] << 8) | bgBytes[19];
                    int bh = (bgBytes[20] << 24) | (bgBytes[21] << 16) | (bgBytes[22] << 8) | bgBytes[23];
                    CHECK(bw == geoms[2].cw && bh == geoms[2].ch,
                          "#2960 #bg2 尺寸=该页画布(页号错位=渲染错页)");
                }
                const char* pbn = makeEditProject((pdfL + "#bgnt2").c_str());
                CHECK(pbn && std::string(pbn).find("_p2_bgnt.png") != std::string::npos,
                      "#2960 #bgnt 去文字版缓存名(#2952 语义不变)");
                const char* prm = makeEditProject((pdfL + "#bgrm2:1,3").c_str());
                CHECK(prm && std::string(prm).find("_p2_rm") != std::string::npos &&
                      std::string(prm).find(".png") != std::string::npos,
                      "#2960 #bgrm 逐项去文字缓存名(删除集签名)");
            }

            // 7) 兼容: 既有工程含多页图层 → 无后缀请求不重提取(直返既有路径)
            {
                FccProjectIn keep;
                CHECK(pdffcc::loadFccProjectCurves(projL, keep), "#2960 merged project reload");
                int pagesWithLayers = 0;
                std::set<int> pset;
                for (const auto& l : keep.layers) if (l.page >= 0) pset.insert(l.page);
                pagesWithLayers = (int)pset.size();
                CHECK(pagesWithLayers >= 2, "#2960 merged project spans >1 page");
                const char* again = makeEditProject(pdfL.c_str());
                CHECK(again && std::string(again) == projL, "#2960 re-entry keeps multi-page project");
                FccProjectIn keep2;
                pdffcc::loadFccProjectCurves(projL, keep2);
                CHECK(keep2.layers.size() == keep.layers.size(),
                      "#2960 re-entry 未冲掉其他页图层");
            }
        }
    }

    // ---- (#2966) #bs<N>:<keepCsv> 分层stratum渲染(透明底像素层) ----
    {
        auto pdfS = (tmp / "bridge_stratum.pdf").string();
        std::filesystem::copy_file("test_image.pdf", pdfS, ec);
        if (ec) { printf("[SKIP] test_image.pdf 缺失\n"); }
        else {
            pdfvec::ensurePdfiumInit();
            setCurrentPage(0);
            // 主工程: 画布基准(全部 stratum 铺到该画布, 与 #pgN 同口径)
            const char* pj = makeEditProject(pdfS.c_str());
            CHECK(pj && *pj, "#2966 stratum main project");
            std::string projS = pj ? std::string(pj) : "";
            FccProjectIn inS;
            if (!projS.empty()) CHECK(pdffcc::loadFccProjectCurves(projS, inS), "#2966 main reload");
            CHECK(inS.canvasW > 0 && inS.canvasH > 0, "#2966 canvas valid");

            // p1 顶层对象序(FPDF 权威枚举, 与 #bgrm rmObjs/提取侧 objIndex 同源;
            // gen_test_image.pdf 生成序: text(0) rect-path(1) img-RED(2) img-BLUE(3))
            std::vector<int> textIdx;
            int nObjs = 0;
            {
                FPDF_DOCUMENT d = FPDF_LoadDocument(pdfS.c_str(), nullptr);
                FPDF_PAGE pg = d ? FPDF_LoadPage(d, 0) : nullptr;
                if (pg) {
                    nObjs = FPDFPage_CountObjects(pg);
                    for (int i = 0; i < nObjs; i++) {
                        FPDF_PAGEOBJECT o = FPDFPage_GetObject(pg, i);
                        if (o && FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) textIdx.push_back(i);
                    }
                }
                if (pg) FPDF_ClosePage(pg);
                if (d) FPDF_CloseDocument(d);
            }
            CHECK(nObjs == 4, "#2966 p1 top object count");
            CHECK(textIdx.size() == 1 && textIdx[0] == 0, "#2966 p1 text object index");
            // (#2968 分段产层) 每对象恰属一层(段可多对象但对象不重复不丢失):
            // p1 序列 text(0) path(1) img(2) img(3) → 段全部单对象(IMAGE 打断/异类切换)
            std::vector<int> layerObjs;
            int anchoredObjLayers = 0;
            for (const auto& l : inS.layers) {
                if (l.type == "curve" || l.type == "text" || l.image) {   // 对象层必须带锚
                    anchoredObjLayers++;
                    CHECK(!l.objIdx.empty(), "#2968 对象层带对象锚 fcc_objidx(段 csv)");
                }
                for (int oi : l.objIdx) layerObjs.push_back(oi);   // 残底无锚(合法)
            }
            std::sort(layerObjs.begin(), layerObjs.end());
            CHECK(layerObjs == (std::vector<int>{0, 1, 2, 3}),
                  "#2968 对象锚 == 全部顶层对象(text+path+images, 序号同源)");
            CHECK(anchoredObjLayers == 4 && layerObjs.size() == 4,
                  "#2968 p1 每对象恰一层(4 段层, 单对象段: IMAGE 打断+异类切换)");
            CHECK(stackOrderedByObjIdx(inS.layers, 0), "#2968 z序断言: 组首objIndex升序→同类型层objIndex全局升序(#2983-R6)");
            {
                bool perObjOk = true;
                for (const auto& l : inS.layers) {
                    if (l.objIdx.empty()) continue;   // 残底
                    const int oi = l.objIdx[0];
                    const char* want = oi == 0 ? "text" : (oi == 1 ? "curve" : "normal");
                    const char* got = l.type == "text" ? "text"
                                   : l.type == "curve" ? "curve" : "normal";
                    if (std::string(want) != got) perObjOk = false;
                    if (!l.image && l.type != "curve" && l.type != "text") perObjOk = false;
                    std::string wantName = "P1 " + std::string(oi == 0 ? "文本" :
                                                               oi == 1 ? "矢量" : "图像") +
                        std::to_string(oi + 1);
                    if (l.name != wantName) perObjOk = false;
                }
                CHECK(perObjOk, "#2968 层类型/名字与对象一一对应(单对象段名 P{n} 文本|矢量|图像<i>)");
            }

            // PNG 落盘产物解码(decodePngRgba 公共化; #bg/#bs 产物同域)
            auto decodePng = [](const std::string& p, std::vector<uint8_t>& rgba,
                                int& w, int& h) -> bool {
                auto b = readBytesLocal(p);
                if (b.empty()) return false;
                std::string s(b.begin(), b.end());
                return pdffcc::decodePngRgba(s, rgba, w, h);
            };
            // straight-alpha 复合白底(#bs 透明底 → 宿主铺白底后的等效画面)
            auto overWhite = [](const std::vector<uint8_t>& a) {
                std::vector<uint8_t> o(a.size());
                for (size_t i = 0; i < a.size(); i += 4) {
                    unsigned al = a[i + 3];
                    o[i]     = (uint8_t)((a[i]     * al + 255u * (255u - al) + 127u) / 255u);
                    o[i + 1] = (uint8_t)((a[i + 1] * al + 255u * (255u - al) + 127u) / 255u);
                    o[i + 2] = (uint8_t)((a[i + 2] * al + 255u * (255u - al) + 127u) / 255u);
                    o[i + 3] = 255;
                }
                return o;
            };
            // 逐像素 RGB 对照(容差内; 直方计数差值像素)
            auto diffCount = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                                int tol) -> long {
                if (a.size() != b.size() || a.empty()) return -1;
                long bad = 0;
                for (size_t i = 0; i < a.size(); i += 4)
                    for (int k = 0; k < 3; k++)
                        if (std::abs((int)a[i + k] - (int)b[i + k]) > tol) { bad++; break; }
                return bad;
            };

            // 1) keep=单图像对象(2=RED): PNG 只含该图像, 其余 alpha=0
            std::vector<uint8_t> rgbaK2;
            int wK2 = 0, hK2 = 0;
            {
                const char* ps = makeEditProject((pdfS + "#bs0:2").c_str());
                CHECK(ps && *ps, "#2966 #bs0:2 returns stratum PNG");
                std::string sp = ps ? std::string(ps) : "";
                CHECK(sp.find("_p0_bs") != std::string::npos &&
                      sp.find(".png") != std::string::npos,
                      "#2966 #bs 缓存名含 keep 集合签名");
                if (!sp.empty()) {
                    CHECK(decodePng(sp, rgbaK2, wK2, hK2), "#2966 stratum PNG decodable");
                    CHECK(wK2 == inS.canvasW && hK2 == inS.canvasH,
                          "#2966 stratum 画布 = 主工程画布(叠加不错位)");
                }
                if (!rgbaK2.empty()) {
                    size_t transparent = 0, redPx = 0, bluePx = 0;
                    for (size_t i = 0; i < rgbaK2.size(); i += 4) {
                        if (rgbaK2[i + 3] == 0) { transparent++; continue; }
                        if (rgbaK2[i] > 150 && rgbaK2[i + 1] < 80 &&
                            rgbaK2[i + 2] < 80 && rgbaK2[i + 3] > 200) redPx++;
                        if (rgbaK2[i] < 80 && rgbaK2[i + 1] < 80 &&
                            rgbaK2[i + 2] > 150 && rgbaK2[i + 3] > 200) bluePx++;
                    }
                    CHECK(transparent * 16 > rgbaK2.size() * 3,   // 像素数=size/4; >75%
                          "#2966 单图像层: 其余区域 alpha=0(>75% 透明)");
                    CHECK(redPx > 1000, "#2966 单图像层: 含 RED 图像像素");
                    CHECK(bluePx == 0, "#2966 单图像层: 不含 BLUE 图像像素");
                    // 幂等: 二次调用命中缓存(不重渲染 → mtime 不变)
                    std::error_code e1, e2;
                    auto m1 = std::filesystem::last_write_time(sp, e1);
                    const char* ps2 = makeEditProject((pdfS + "#bs0:2").c_str());
                    auto m2 = std::filesystem::last_write_time(sp, e2);
                    CHECK(ps2 && std::string(ps2) == sp, "#2966 #bs 缓存命中返同路径");
                    CHECK(!e1 && !e2 && m1 == m2, "#2966 #bs 二次调用不重渲染");
                    // keep 集合顺序无关签名("2,0"≈"0,2")
                    const char* psr = makeEditProject((pdfS + "#bs0:2,2").c_str());
                    CHECK(psr && std::string(psr) == sp,
                          "#2966 keep 集合语义(重复/排序归一)");
                }
            }

            // 2) keep=全部文本对象(0): 只含文字笔画, 无图像像素
            {
                const char* ps = makeEditProject((pdfS + "#bs0:0").c_str());
                CHECK(ps && *ps, "#2966 #bs0:0 text-only stratum");
                std::vector<uint8_t> rgba;
                int w = 0, h = 0;
                if (ps && decodePng(std::string(ps), rgba, w, h)) {
                    size_t transparent = 0, darkPx = 0, colorPx = 0;
                    for (size_t i = 0; i < rgba.size(); i += 4) {
                        if (rgba[i + 3] == 0) { transparent++; continue; }
                        if (rgba[i] < 120 && rgba[i + 1] < 120 &&
                            rgba[i + 2] < 120 && rgba[i + 3] > 200) darkPx++;
                        if ((rgba[i] > 150 || rgba[i + 2] > 150) &&
                            std::abs((int)rgba[i] - (int)rgba[i + 2]) > 60) colorPx++;
                    }
                    CHECK(transparent * 400 > rgba.size() * 95,   // 像素数=size/4; >95%
                          "#2966 文本层: 页面大部分透明(>95%)");
                    CHECK(darkPx > 50, "#2966 文本层: 含文字笔画像素");
                    CHECK(colorPx == 0, "#2966 文本层: 不含彩色图像像素");
                }
            }

            // 3) keep=补集{0,1,3} 复合白底 == #bgrm0:2 残底(删除集=补集同画面)
            {
                const char* pbs = makeEditProject((pdfS + "#bs0:0,1,3").c_str());
                const char* prm = makeEditProject((pdfS + "#bgrm0:2").c_str());
                CHECK(pbs && prm && *pbs && *prm, "#2966 #bs补集/#bgrm 均产 PNG");
                std::vector<uint8_t> bs, rm;
                int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
                bool okBs = pbs && decodePng(std::string(pbs), bs, w1, h1);
                bool okRm = prm && decodePng(std::string(prm), rm, w2, h2);
                CHECK(okBs && okRm, "#2966 补集/残底 PNG 可解码");
                if (okBs && okRm) {
                    CHECK(w1 == w2 && h1 == h2, "#2966 补集/残底同画布尺寸");
                    auto flat = overWhite(bs);
                    long bad = diffCount(flat, rm, 4);
                    CHECK(bad == 0, "#2966 keep=补集画面 == #bgrm 残底(容差4)");
                    if (bad != 0)
                        printf("  [info] #bs补集 vs #bgrm 差异像素=%ld / %d\n",
                               bad, w1 * h1);
                }
            }

            // 4) keep=全部对象 复合白底 == #bg0 完整渲染(与看图一致)
            {
                const char* pbs = makeEditProject((pdfS + "#bs0:0,1,2,3").c_str());
                const char* pbg = makeEditProject((pdfS + "#bg0").c_str());
                CHECK(pbs && pbg && *pbs && *pbg, "#2966 #bs全对象/#bg 均产 PNG");
                std::vector<uint8_t> bs, bg;
                int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
                bool okBs = pbs && decodePng(std::string(pbs), bs, w1, h1);
                bool okBg = pbg && decodePng(std::string(pbg), bg, w2, h2);
                CHECK(okBs && okBg, "#2966 全对象/整页 PNG 可解码");
                if (okBs && okBg) {
                    CHECK(w1 == w2 && h1 == h2, "#2966 全对象/整页同画布尺寸");
                    auto flat = overWhite(bs);
                    long bad = diffCount(flat, bg, 4);
                    CHECK(bad == 0, "#2966 全对象叠加 == 整页渲染(与看图一致, 容差4)");
                    if (bad != 0)
                        printf("  [info] #bs全对象 vs #bg 差异像素=%ld / %d\n",
                               bad, w1 * h1);
                }
            }

            // 5) keep=空集("#bsN:")→ 全透明 PNG(#2955 宿主语义: 该层无未偏离对象)
            {
                const char* pe = makeEditProject((pdfS + "#bs0:").c_str());
                CHECK(pe && *pe, "#2966 #bs0: 空集 → 全透明 PNG 路径");
                std::vector<uint8_t> rgba;
                int w = 0, h = 0;
                if (pe && decodePng(std::string(pe), rgba, w, h)) {
                    CHECK(w == inS.canvasW && h == inS.canvasH,
                          "#2966 空集层画布 = 主工程画布");
                    size_t nz = 0;
                    for (size_t i = 0; i < rgba.size(); i++) if (rgba[i]) nz++;
                    CHECK(nz == 0, "#2966 空集层全像素 RGBA=0(全透明)");
                }
            }

            // 6) 失败/越界 → nullptr
            CHECK(makeEditProject((pdfS + "#bs0:99").c_str()) == nullptr,
                  "#2966 keep 序号越界 → null");
            CHECK(makeEditProject((pdfS + "#bs7:0").c_str()) == nullptr,
                  "#2966 页号越界 → null");
            CHECK(makeEditProject((pdfS + "#bs0").c_str()) == nullptr,
                  "#2966 无冒号形态 → null");
            CHECK(makeEditProject((pdfS + "#bs0:1,").c_str()) == nullptr,
                  "#2966 尾逗号空项 → null");

            // 6b) (#3010) 缓存键并入渲染基准: 有主工程 → _c<canvasWxH> 段;
            //     无主工程(独立目录副本) → _auto 段, 兜底尺寸 = 该页 pt@150dpi
            //     (kEditDpi, 与 #bg/看图同口径)
            {
                const std::string want = "_c" + std::to_string(inS.canvasW) + "x" +
                                         std::to_string(inS.canvasH);
                const char* ps = makeEditProject((pdfS + "#bs0:2").c_str());
                CHECK(ps && std::string(ps).find(want) != std::string::npos,
                      "#3010 #bs 缓存键含渲染基准段 _c<canvasWxH>");
                std::filesystem::path dirA = tmp / "no_proj";
                ec.clear();
                std::filesystem::create_directories(dirA, ec);
                auto pdfA = (dirA / "bridge_auto.pdf").string();
                ec.clear();
                std::filesystem::copy_file(pdfS, pdfA, ec);
                const char* pa = ec ? nullptr
                        : makeEditProject((pdfA + "#bs0:2").c_str());
                CHECK(pa && *pa, "#3010 无主工程 #bs 可渲(auto 基准)");
                if (pa) {
                    const std::string sa(pa);
                    CHECK(sa.find("_auto") != std::string::npos,
                          "#3010 无主工程缓存键含 _auto 段");
                    std::vector<uint8_t> rgbaA;
                    int wA = 0, hA = 0;
                    if (decodePng(sa, rgbaA, wA, hA)) {
                        FPDF_DOCUMENT d = FPDF_LoadDocument(pdfA.c_str(), nullptr);
                        FPDF_PAGE pg = d ? FPDF_LoadPage(d, 0) : nullptr;
                        if (pg) {
                            const double wPt = FPDF_GetPageWidth(pg);
                            const double hPt = FPDF_GetPageHeight(pg);
                            FPDF_ClosePage(pg);
                            FPDF_CloseDocument(d);
                            CHECK(wA == (int)(wPt * 150.0 / 72.0 + 0.5) &&
                                  hA == (int)(hPt * 150.0 / 72.0 + 0.5),
                                  "#3010 auto 兜底尺寸 = 页pt@150dpi(#bg/看图口径)");
                        } else if (d) {
                            FPDF_CloseDocument(d);
                        }
                    }
                }
            }

            // 7) (#2983-R11) @<M> 分辨率档: 目标渲染长边 M 像素(矢量重光栅化放大
            //    保清晰); 缓存名含 _d<M> 段(不同分辨率独立缓存, 低清不命中高清请求)
            {
                const int M1 = 600, M2 = 1200;   // 两档独立验证
                const int canvasLong = std::max(inS.canvasW, inS.canvasH);
                const int canvasShort = std::min(inS.canvasW, inS.canvasH);
                // keep=全部对象: @档渲染长边=M, 宽等比(±2px 舍入容差)
                // (返回值是 thread_local 静态缓冲: 每次调用立即拷贝, 后续调用覆盖)
                std::string s600, s1200;
                {
                    const char* p = makeEditProject((pdfS + "#bs0:0,1,2,3@" +
                                                     std::to_string(M1)).c_str());
                    s600 = p ? std::string(p) : "";
                }
                {
                    const char* p = makeEditProject((pdfS + "#bs0:0,1,2,3@" +
                                                     std::to_string(M2)).c_str());
                    s1200 = p ? std::string(p) : "";
                }
                CHECK(!s600.empty() && !s1200.empty(),
                      "#2983-R11 #bs@M 两档均产 PNG");
                CHECK(s600.find("_d" + std::to_string(M1) + ".png") != std::string::npos &&
                      s1200.find("_d" + std::to_string(M2) + ".png") != std::string::npos,
                      "#2983-R11 #bs 缓存名含分辨率维度 _d<M>");
                CHECK(s600 != s1200, "#2983-R11 两档缓存文件独立(低清不命中高清)");
                std::vector<uint8_t> r600, r1200;
                int w600 = 0, h600 = 0, w1200 = 0, h1200 = 0;
                CHECK(!s600.empty() && decodePng(s600, r600, w600, h600),
                      "#2983-R11 @600 PNG 可解码");
                CHECK(!s1200.empty() && decodePng(s1200, r1200, w1200, h1200),
                      "#2983-R11 @1200 PNG 可解码");
                if (!r600.empty() && !r1200.empty()) {
                    const int long600 = std::max(w600, h600);
                    const int short600 = std::min(w600, h600);
                    const int long1200 = std::max(w1200, h1200);
                    const int short1200 = std::min(w1200, h1200);
                    CHECK(std::abs(long600 - M1) <= 2,
                          "#2983-R11 @600 渲染长边=600(±2 舍入)");
                    CHECK(std::abs(long1200 - M2) <= 2,
                          "#2983-R11 @1200 渲染长边=1200(±2 舍入)");
                    // 宽度按画布等比(与基准同比例, ±2px)
                    const double baseRatio = (double)canvasShort / canvasLong;
                    CHECK(std::abs(short600 - (int)(M1 * baseRatio + 0.5)) <= 2,
                          "#2983-R11 @600 宽度按画布等比");
                    CHECK(std::abs(short1200 - (int)(M2 * baseRatio + 0.5)) <= 2,
                          "#2983-R11 @1200 宽度按画布等比");
                    CHECK(r1200.size() > r600.size() * 3,
                          "#2983-R11 高档像素量 ≈ 4x 低档(2x 边长)");
                    // 两档均有对象内容(RED 图像像素, 高档更细=重光栅化非拉伸)
                    auto countRed = [](const std::vector<uint8_t>& a) -> long {
                        long red = 0;
                        for (size_t i = 0; i < a.size(); i += 4)
                            if (a[i] > 150 && a[i + 1] < 80 && a[i + 2] < 80 &&
                                a[i + 3] > 200) red++;
                        return red;
                    };
                    CHECK(countRed(r600) > 500, "#2983-R11 @600 含对象内容(RED 像素)");
                    CHECK(countRed(r1200) > countRed(r600) * 2,
                          "#2983-R11 @1200 内容像素 ≈ 4x @600(按比例细化)");
                    // 幂等: @档二次调用命中缓存不重渲染
                    std::error_code e1, e2;
                    auto m1 = std::filesystem::last_write_time(s600, e1);
                    const char* p600b = makeEditProject((pdfS + "#bs0:0,1,2,3@" +
                                                         std::to_string(M1)).c_str());
                    auto m2 = std::filesystem::last_write_time(s600, e2);
                    CHECK(p600b && std::string(p600b) == s600 && !e1 && !e2 && m1 == m2,
                          "#2983-R11 @档缓存命中不重渲染");
                }
                // @档与无@段(主工程画布基准)产物尺寸不同 → 档位语义生效
                {
                    std::string sdflt;
                    {
                        const char* p = makeEditProject((pdfS + "#bs0:0,1,2,3").c_str());
                        sdflt = p ? std::string(p) : "";
                    }
                    CHECK(!sdflt.empty(), "#2983-R11 无@段主画布档 PNG");
                    std::vector<uint8_t> rd;
                    int wd = 0, hd = 0;
                    if (!sdflt.empty() && decodePng(sdflt, rd, wd, hd))
                        CHECK(std::abs(std::max(wd, hd) - canvasLong) <= 2 &&
                              std::max(w600, h600) != std::max(wd, hd),
                              "#2983-R11 无@段=主画布档(与@M档尺寸不同, 旧缓存名兼容)");
                }
                // #bg@M 与同 M 的 #bs@M 渲染尺寸一致(宿主分层叠加对齐口径)
                {
                    const char* pbg6 = makeEditProject((pdfS + "#bg0@" +
                                                        std::to_string(M1)).c_str());
                    CHECK(pbg6 && *pbg6, "#2983-R11 #bg@600 产 PNG");
                    std::string sbg6 = pbg6 ? std::string(pbg6) : "";
                    CHECK(sbg6.find("_bg_d" + std::to_string(M1) + ".png") !=
                              std::string::npos,
                          "#2983-R11 #bg 缓存名含分辨率维度 _d<M>");
                    std::vector<uint8_t> rb;
                    int wb = 0, hb = 0;
                    if (!sbg6.empty() && decodePng(sbg6, rb, wb, hb)) {
                        CHECK(wb == w600 && hb == h600,
                              "#2983-R11 #bg@M 与 #bs@M 同尺寸(分层叠加对齐)");
                        CHECK(std::abs(std::max(wb, hb) - M1) <= 2,
                              "#2983-R11 #bg@600 渲染长边=600");
                    }
                    // #bg@M 幂等缓存
                    std::error_code e1, e2;
                    auto m1 = std::filesystem::last_write_time(sbg6, e1);
                    const char* pbg6b = makeEditProject((pdfS + "#bg0@" +
                                                         std::to_string(M1)).c_str());
                    auto m2 = std::filesystem::last_write_time(sbg6, e2);
                    CHECK(pbg6b && std::string(pbg6b) == sbg6 && !e1 && !e2 && m1 == m2,
                          "#2983-R11 #bg@M 缓存命中不重渲染");
                }
                // 非法 @段(@0/@x)→ 整串非 token → 物理路径(不存在) → null
                CHECK(makeEditProject((pdfS + "#bs0:1,2@0").c_str()) == nullptr,
                      "#2983-R11 @0 无效档 → 非协议");
                CHECK(makeEditProject((pdfS + "#bs0:1,2@x").c_str()) == nullptr,
                      "#2983-R11 @x 非数字 → 非协议");
                // keep 越界在 @档下同样拒绝
                CHECK(makeEditProject((pdfS + "#bs0:99@" +
                                       std::to_string(M1)).c_str()) == nullptr,
                      "#2983-R11 @档 keep 越界 → null");
            }
        }
    }

    // ---- (#2968/#2983-R6) test.pdf 重排合并降层数: P1 逐对象版 29 层(bg+28 对象)
    // → #2968 连续分段 8 层 → R6 跨夹层不相交重排 = bg + curve跨夹(16 对象) +
    // text跨夹(9 对象) + 3 图像 = 6 层; 组 objIndex 集合精确 ----
    {
        if (std::filesystem::exists("test.pdf")) {
            auto pdfT = (tmp / "bridge_layered.pdf").string();
            std::filesystem::copy_file("test.pdf", pdfT, ec);
            setCurrentPage(0);
            const char* pt = makeEditProject(pdfT.c_str());
            CHECK(pt && *pt, "#2968 test.pdf project created");
            std::string projT = pt ? std::string(pt) : "";
            FccProjectIn inT;
            if (!projT.empty())
                CHECK(pdffcc::loadFccProjectCurves(projT, inT), "#2968 test.pdf reload");
            size_t nBg = 0, nC = 0, nT = 0, nI = 0;
            std::vector<const pdffcc::FccLayerIn*> segs;
            for (const auto& l : inT.layers) {
                if (l.type == "curve") { nC++; segs.push_back(&l); }
                else if (l.type == "text") { nT++; segs.push_back(&l); }
                else if (l.image) nI++;
                else nBg++;
            }
            printf("  [info] #2983-R6 test.pdf P1: bg=%zu curve组=%zu text组=%zu image=%zu 总层=%zu\n",
                   nBg, nC, nT, nI, inT.layers.size());
            CHECK(inT.layers.size() == 6, "#2983-R6 P1 重排合并后 6 层(#2968 8 层, 逐对象版 29)");
            CHECK(nBg == 1 && nC == 1 && nT == 1 && nI == 3,
                  "#2983-R6 P1 = bg + curve跨夹合并 + text跨夹合并 + 3图像");
            CHECK(segs.size() == 2, "#2983-R6 分组层(curve/text)共 2 层");
            if (segs.size() == 2) {
                std::vector<int> s0 = {0,1,2,3,4,5,6,7,13,14,15,16,17,18,19,20},
                                 s1 = {8,9,10,11,23,24,25,26,27};
                CHECK(segs[0]->type == "curve" && segs[0]->objIdx == s0 &&
                      segs[0]->name == "P1 矢量1-21", "#2983-R6 curve 跨夹并组(16 对象)");
                CHECK(segs[1]->type == "text" && segs[1]->objIdx == s1 &&
                      segs[1]->name == "P1 文本9-28", "#2983-R6 text 跨夹并组(9 对象)");
                CHECK(segs[0]->objSegs.find("0:1|1:1|") == 0 &&
                      segs[0]->objSegs.find("13:1") != std::string::npos,
                      "#2983-R6 fcc_objsegs 跨夹分段表(逐对象曲线数)");
            }
            CHECK(stackOrderedByObjIdx(inT.layers, 0), "#2983-R6 z序断言: 同类型层objIndex全局升序");
            // 图像层锚: obj12/21/22(逐对象; 被 curve/text 组跨过但自身不成组)
            std::vector<int> imgAnchors;
            for (const auto& l : inT.layers) if (l.image) imgAnchors.push_back(l.objIdx[0]);
            CHECK(imgAnchors == (std::vector<int>{12, 21, 22}),
                  "#2983-R6 图像层逐对象锚 12/21/22(层位随重排上移)");
            // (#2983-R6) 端到端: 未编辑跨夹工程写回往返 — objsegs 与逐对象基线
            // 多重集配对全命中(整页未编辑跳过/对象原地保留), 页渲染逐位不变
            pdfvec::PageBg wbBgA, wbBgB;
            CHECK(pdfvec::renderPageBackgroundOnly(pdfT, 0, 96.0, wbBgA),
                  "#2983-R6 写回前基线渲染");
            CHECK(saveBackToSource(pdfT.c_str(), projT.c_str()) == 1,
                  "#2983-R6 跨夹合并工程写回成功");
            CHECK(pdfvec::renderPageBackgroundOnly(pdfT, 0, 96.0, wbBgB),
                  "#2983-R6 写回后渲染");
            CHECK(!wbBgA.rgba.empty() && wbBgA.rgba == wbBgB.rgba,
                  "#2983-R6 未编辑跨夹工程写回页像素逐位不变");
        } else {
            printf("[SKIP] test.pdf 不存在, 先运行 python test/gen_test_layered_pdf.py\n");
        }
    }

    // ---- saveBackToSource(objects 默认模式, 单页工程语义) ----
    if (!proj1.empty()) {
        FccProjectIn in;
        pdffcc::loadFccProjectCurves(proj1, in);
        pdffcc::FccProject proj;
        proj.canvasW = in.canvasW;
        proj.canvasH = in.canvasH;
        for (const auto& l : in.layers) {
            pdffcc::FccLayer wl;
            wl.name = l.name; wl.type = l.type; wl.page = l.page;
            wl.vectorMode = l.vectorMode; wl.visible = l.visible;
            wl.opacity = l.opacity; wl.curves = l.curves;
            wl.textboxes = l.textboxes;   // (#2947) 文本层内容随编辑保留
            wl.objIdx = l.objIdx;         // (#2968) 对象锚随工程保留
            wl.objSegs = l.objSegs;       // (#2968) 分段表随工程保留(写回段配对)
            proj.layers.push_back(std::move(wl));
        }
        pdffcc::FccCurve mark;
        mark.isRect = true;
        mark.xs = {0.6f, 0.9f, 0.9f, 0.6f};
        mark.ys = {0.05f, 0.05f, 0.25f, 0.25f};
        mark.line[0] = 255; mark.line[1] = 0; mark.line[2] = 0;
        // (#2968) 编辑首个 curve 段层(层内追加新曲线 → 段对齐破坏 → 整层降级重建,
        // 重建内容追加页末): 曲线总数 = 编辑前 + 1; mark 成为页内最上对象
        int editIdx = -1;
        size_t beforeTotal = 0, segObjs = 0;
        for (size_t i = 0; i < proj.layers.size(); i++) {
            if (proj.layers[i].type != "curve") continue;
            beforeTotal += proj.layers[i].curves.size();
            segObjs += proj.layers[i].objIdx.size();
            if (editIdx < 0) editIdx = (int)i;
        }
        CHECK(editIdx >= 0, "edited project curve layer present");
        if (editIdx >= 0) {
            CHECK(!proj.layers[editIdx].objSegs.empty(), "#2968 曲线段层带分段表 fcc_objsegs");
            proj.layers[editIdx].curves.push_back(mark);
        }
        (void)segObjs;
        proj.metadataJson = in.metadataJson;
        // (#2966) p1 为静态缓冲指针, 中途 makeEditProject 调用(#bs 失败路径会置
        // 空)已覆盖其内容 → 必须用首次立拷贝 proj1(与 84 行拷贝语义一致)
        CHECK(pdffcc::saveFccProject(proj1, proj), "save edited project");

        int rc = saveBackToSource(pdf.c_str(), proj1.c_str());
        CHECK(rc == 1, "saveBackToSource objects mode");
        // 重提取(#2967): 未编辑对象原地保留 + 被改对象追加重建(新建对象落末尾新流,
        // 渲染于保留内容之上) → 曲线总数 = 编辑前 + 1; 被改层 objIndex = 页内最大
        pdfvec::ExtractOptions opt;
        opt.dpi = 96.0;
        pdffcc::FccProject re;
        pdfvec::ExtractStats st;
        CHECK(pdfvec::extractPdfPage(pdf, 0, re, opt, &st), "re-extract");
        size_t afterTotal = 0;
        int topObj = -1, markObj = -1;
        for (const auto& l : re.layers) {
            if (l.type != "curve") continue;
            afterTotal += l.curves.size();
            if (!l.objIdx.empty()) topObj = std::max(topObj, l.objIdx[0]);
            for (const auto& c : l.curves) {
                if (!c.fill && c.isRect && c.xs.size() == 4 && c.line[0] == 255 &&
                    c.line[1] == 0 && std::fabs(c.xs[0] - 0.6f) < 0.02f &&
                    std::fabs(c.ys[0] - 0.05f) < 0.02f && !l.objIdx.empty()) {
                    markObj = l.objIdx[0];
                    break;
                }
            }
        }
        CHECK(afterTotal == beforeTotal + 1, "#2968 写回后曲线总数=编辑前+新增(未编辑对象零丢失)");
        CHECK(stackOrderedByObjIdx(re.layers, 0), "#2968 z序断言: 写回重提取组首objIndex升序→同类型层objIndex全局升序(#2983-R6)");
        CHECK(markObj >= 0 && markObj == topObj, "#2968 新增曲线重建为页最上层(段层降级重建于末尾)");
        printf("  [info] #2968 writeback: curves %zu→%zu, mark objIndex=%d(top=%d)\n",
               beforeTotal, afterTotal, markObj, topObj);
        // (#2947) 文本对象原样保留(直接数页内 TEXT 对象, 不再计 ignored)
        {
            FPDF_DOCUMENT d = FPDF_LoadDocument(pdf.c_str(), nullptr);
            FPDF_PAGE pg = d ? FPDF_LoadPage(d, 0) : nullptr;
            int textObjs = 0;
            if (pg)
                for (int i = 0; i < FPDFPage_CountObjects(pg); i++)
                    if (FPDFPageObj_GetType(FPDFPage_GetObject(pg, i)) == FPDF_PAGEOBJ_TEXT)
                        textObjs++;
            if (pg) FPDF_ClosePage(pg);
            if (d) FPDF_CloseDocument(d);
            CHECK(textObjs >= 1, "text preserved (未捕获对象原样保留)");
        }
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
            l.name = "P1 批注";
            l.type = "curve";
            l.page = 0;
            l.vectorMode = true;
            pdffcc::FccCurve r;
            r.isRect = true;
            r.xs = {0.2f, 0.5f, 0.5f, 0.2f};
            r.ys = {0.2f, 0.2f, 0.5f, 0.5f};
            r.line[0] = 255;
            l.curves.push_back(r);
            proj.layers.push_back(std::move(l));
            std::string p = pdfA;
            for (auto& c : p) if (c == '\\') c = '/';
            proj.metadataJson = "{\"fcc_edit_source\":\"" + p +
                "\",\"pdf_page\":0,\"fcc_writeback_mode\":\"annot\"}";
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
