// test_pdf_edit_bridge.cpp — v47 编辑桥集成测试
// makeEditProject: (#2960) 无后缀=懒提取仅入口页 → 单一工程落盘(源同目录
//   .fcc_cache/<stem>.fcc); "#pgN"=增量片段(.fcc_cache/<stem>_pgN.fcc) + 该页基线
//   并入主工程 sidecar; "#thN[:maxDim]"=单页缩略图 PNG。"#bg*" 惰性背景不变。
// saveBackToSource: 模式从工程 metadata fcc_writeback_mode 解析; 按图层 page 分发回各页
#define NOMINMAX   // fpdfview 头链引入 windows.h: 屏蔽 min/max 宏污染 std::max
#include "../src/pdf_edit_bridge.h"
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_fcc_format.h"
#include "../3rd/pdfium/include/fpdf_edit.h"   // (#2947) 页对象类型计数(TEXT 保留断言)
#include <cstdio>
#include <cstring>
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
        // (#2944 z序/#2947 文本层) entry 页: [底层矢量(填充+描边混合)][PDF背景(透明)][文本层...]
        size_t nCurve = 0, nBg = 0, nText = 0;
        int curveIdx = -1;
        bool bgNamed = false;
        for (size_t i = 0; i < in.layers.size(); i++) {
            const auto& l = in.layers[i];
            if (l.type == "curve") { nCurve++; if (curveIdx < 0) curveIdx = (int)i; }
            else if (l.type == "text") nText++;
            else if (!l.image) { nBg++; if (l.name == "P1 PDF 背景") bgNamed = true; }
        }
        CHECK(nCurve == 1 && nBg == 1 && nText >= 1,
              "under-vector + transparent bg + text layers (#2947)");
        size_t fillN = 0, strokeN = 0;
        if (curveIdx >= 0) {
            for (const auto& c : in.layers[curveIdx].curves) (c.fill ? fillN : strokeN)++;
            CHECK(in.layers[curveIdx].name == "P1 底层矢量", "under layer name");
        }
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

            // 3) sidecar 基线合并(宿主保存时 collectFcpMetadata 原样嵌入 metadata.json)
            std::string sc = pdffcc::fccSidecarPath(projL);
            auto scBytes = readBytesLocal(sc);
            std::string scJson(scBytes.begin(), scBytes.end());
            CHECK(!scJson.empty(), "#2960 sidecar readable");
            CHECK(metaVal(scJson, "pdf_page_sigs").find("1:") != std::string::npos,
                  "#2960 sidecar merged page-1 page sig");
            CHECK(metaVal(scJson, "pdf_obj_sigs").find("1:") != std::string::npos,
                  "#2960 sidecar merged page-1 obj baseline");
            CHECK(scJson.find("\"pdf_all_pages\"") != std::string::npos &&
                  scJson.find("\"fcc_edit_source\"") != std::string::npos &&
                  scJson.find("\"pdf_pages\"") != std::string::npos,
                  "#2960 sidecar keeps full-project keys(合并非覆盖)");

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
            proj.layers.push_back(std::move(wl));
        }
        pdffcc::FccCurve mark;
        mark.isRect = true;
        mark.xs = {0.6f, 0.9f, 0.9f, 0.6f};
        mark.ys = {0.05f, 0.05f, 0.25f, 0.25f};
        mark.line[0] = 255; mark.line[1] = 0; mark.line[2] = 0;
        int underIdx = -1;
        for (size_t i = 0; i < proj.layers.size(); i++)
            if (proj.layers[i].type == "curve") { underIdx = (int)i; break; }
        CHECK(underIdx >= 0, "edited project under layer present");
        if (underIdx >= 0)
            proj.layers[underIdx].curves.push_back(mark);   // (#2944) 唯一曲线层=底层矢量
        proj.metadataJson = in.metadataJson;
        CHECK(pdffcc::saveFccProject(p1, proj), "save edited project");

        int rc = saveBackToSource(pdf.c_str(), p1);
        CHECK(rc == 1, "saveBackToSource objects mode");
        // 重提取: (#2944 V5) 重建曲线渲染于保留内容之上 → 重提取层序=[bg][矢量]
        pdfvec::ExtractOptions opt;
        opt.dpi = 96.0;
        pdffcc::FccProject re;
        pdfvec::ExtractStats st;
        CHECK(pdfvec::extractPdfPage(pdf, 0, re, opt, &st), "re-extract");
        const pdffcc::FccLayer* cv = nullptr;
        for (const auto& l : re.layers) if (l.type == "curve") { cv = &l; break; }
        CHECK(cv && cv->curves.size() == 10, "rebuilt curves +mark after writeback");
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
