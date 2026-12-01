// test_pdf_image_extract.cpp — (#2944图像层) PDF 页内图像对象独立像素层测试
// 夹具: gen_test_image_pdf.py 生成 test_image.pdf(2页: p1=2图+文字+矢量,
//   p2=3图含旋转90°与同源重复)。注意 pymupdf 页坐标=左上原点 y↓(与画布一致)。
// 验证:
//   E1 全页提取: 每 IMAGE 对象=独立图像层(名 "P{n} 图像{k}"/page/原生尺寸/
//      摆放 off+scale+rotation/基线 hash/bbox/矩阵), bg 排除图像(透明)
//   E2 工程往返: saveFccProject → loadFccProjectCurves 属性齐备(fcc_img*/scale),
//      像素条目=原生尺寸, 层序 bottom-up 不反转
//   E3 幂等: 未编辑工程写回 → 0 页重写, 源文件字节不变
//   E4 移动重建: 改一层 offX → 仅该页重写, 位移生效+像素保留, 同页未动图像
//      对象 hash 不变(字节级保留), 其他页跳过; 二次保存幂等
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_vec_internal.h"
#include "../src/pdf_fcc_format.h"
#include "../src/pdf_writeback.h"
#include <cstdio>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <filesystem>

using namespace pdfvec;
using namespace pdffcc;
using namespace pdfwb;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

static std::vector<uint8_t> readAllBytes(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return {};
    std::vector<uint8_t> b; char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) b.insert(b.end(), buf, buf + n);
    fclose(f);
    return b;
}
static uint64_t fnvBytes(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ull;
    for (uint8_t c : b) { h ^= c; h *= 1099511628211ull; }
    return h;
}
// metadata 字符串键值(镜像 writeback jsonGetString)
static std::string metaStr(const std::string& json, const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    auto p = json.find(pat);
    if (p == std::string::npos) return "";
    auto c = json.find(':', p + pat.size());
    if (c == std::string::npos) return "";
    auto q1 = json.find('"', c + 1);
    if (q1 == std::string::npos) return "";
    auto q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return json.substr(q1 + 1, q2 - q1 - 1);
}

int main() {
    printf("=== pdf_image_extract 单测 ===\n");
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "fcc_img";
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    auto pdfPath = (tmp / "img_test.pdf").string();
    {
        std::error_code ec;
        std::filesystem::copy_file("test_image.pdf", pdfPath, ec);
        if (ec) { printf("[SKIP] test_image.pdf 不存在(先跑 gen_test_image_pdf.py)\n"); return 2; }
    }
    const double P = 96.0 / 72.0;   // pt → 画布 px

    // ---- E1: 全页提取 ----
    ExtractOptions opt;
    opt.dpi = 96.0;
    FccProject proj;
    ExtractStats st;
    CHECK(extractPdfAllPages(pdfPath, 0, proj, opt, &st), "extract all pages");
    CHECK(st.imagesExtracted == 5, "imagesExtracted == 5");
    CHECK(st.pagesExtracted == 2, "pagesExtracted == 2");
    int imgP1 = 0, imgP2 = 0;
    for (const auto& l : proj.layers) {
        if (!l.image) continue;
        if (l.page == 0) imgP1++;
        else if (l.page == 1) imgP2++;
    }
    CHECK(imgP1 == 2 && imgP2 == 3, "per-page image layers 2/3");
    const FccLayer* p1img1 = nullptr;   // 120x80 红 (Rect 80,200,320,320)
    const FccLayer* p1img2 = nullptr;   // 200x60 蓝 (Rect 80,400,460,480)
    const FccLayer* p2rot = nullptr;
    const FccLayer* p2dup = nullptr;
    for (const auto& l : proj.layers) {
        if (!l.image) continue;
        CHECK(!l.imgHash.empty() && l.imgBaseOffX >= 0 && !l.imgMat.empty(),
              "image own attrs present");
        CHECK(l.name.find("图像") != std::string::npos, "image layer name has 图像");
        CHECK(l.name.rfind("P" + std::to_string(l.page + 1) + " ", 0) == 0,
              "image layer name page prefix");
        if (l.page == 0) {
            if (l.w == 120 && l.h == 80) p1img1 = &l;
            else if (l.w == 200 && l.h == 60) p1img2 = &l;
        } else {
            if (std::fabs(std::fabs(l.rotation) - 90.0) < 3.0) p2rot = &l;
            if (l.w == 120 && l.h == 80) p2dup = &l;
        }
    }
    CHECK(p1img1 && p1img2, "p1 two image layers native 120x80 / 200x60");
    CHECK(p2rot, "p2 rotated image (|rot|~90)");
    CHECK(p2dup, "p2 duplicate-source image (120x80)");
    if (p1img1) {
        // pymupdf Rect(80,200,320,320)=240x120pt, 图像120x80(比例1.5) keep_proportion:
        // 高度受限 → 180x120pt 居中(x=110..290) → offX=110pt*4/3, dispW=240px
        CHECK(std::fabs(p1img1->offX - 110 * P) < 1.5, "p1 img1 offX ~146.7 (aspect-centered)");
        CHECK(std::fabs(p1img1->offY - 200 * P) < 1.5, "p1 img1 offY ~266.7 (y↓画布一致)");
        CHECK(std::fabs(p1img1->scaleX * p1img1->w - 180 * P) < 1.5, "p1 img1 dispW ~240px");
        CHECK(std::fabs(p1img1->scaleY * p1img1->h - 120 * P) < 1.5, "p1 img1 dispH ~160px");
        // 像素内容: 纯红
        const uint8_t* c = p1img1->rgba.data();
        CHECK(c[0] == 200 && c[1] == 30 && c[2] == 30, "p1 img1 pixel is RED");
    }
    if (p1img2) {
        // keep_proportion=False: rect 380x80pt 铺满 → dispW=380pt*4/3=506.7px
        CHECK(std::fabs(p1img2->scaleX * p1img2->w - 380 * P) < 1.5, "p1 img2 dispW ~507px");
        CHECK(std::fabs(p1img2->scaleX - p1img2->scaleY) > 0.2, "p1 img2 non-uniform scale");
    }
    // (#2951 同源架构) bg=完整整页渲染: 图像区域像素保留(alpha>0), 图像对象同时
    // 独立成像素层, 宿主未编辑时跳过自有层叠加; 文本成独立文本层(#2947)
    const FccLayer* p1bg = nullptr;
    const FccLayer* p1text = nullptr;
    for (const auto& l : proj.layers) {
        if (l.page != 0) continue;
        if (l.type == "text" && !l.textboxes.empty()) p1text = &l;
        else if (l.type == "normal" && !l.image) p1bg = &l;
    }
    CHECK(p1bg != nullptr, "p1 bg layer exists");
    CHECK(p1text != nullptr, "p1 text layer exists (text extracted to own layer)");
    if (p1text) {
        CHECK(p1text->name.rfind("P1 ", 0) == 0, "text layer name page prefix");
        CHECK(p1text->name.find("文本") != std::string::npos, "text layer name has 文本");
    }
    if (p1bg && p1bg->rgba.size() == (size_t)proj.canvasW * proj.canvasH * 4) {
        int cx = (int)(200 * P), cy = (int)(260 * P);   // 图1中心
        const uint8_t* px = p1bg->rgba.data() + ((size_t)cy * proj.canvasW + cx) * 4;
        CHECK(px[3] > 0, "bg carries image pixels (#2951 same-source render)");
    }
    // metadata 基线键: pdf_img_sigs 两页条目
    {
        std::string v = metaStr(proj.metadataJson, "pdf_img_sigs");
        CHECK(!v.empty(), "pdf_img_sigs key");
        int commas = 0;
        for (char c : v) if (c == ',') commas++;
        CHECK(commas == 1, "img sigs 2 pages");
        CHECK(v.find("0:") == 0, "img sigs starts p0");
        CHECK(v.find(",1:") != std::string::npos, "img sigs has p1");
        // p1 段 2 个 hash(; 分隔1)
        auto p0end = v.find(',');
        std::string seg = v.substr(2, p0end - 2);
        int semis = 0;
        for (char c : seg) if (c == ';') semis++;
        CHECK(semis == 1, "p1 img sigs 2 hashes");
    }
    // 记录基线 hash(E4 对照)
    std::string movedHash, keptHash, p2Hash[3];
    {
        int p2i = 0;
        for (const auto& l : proj.layers) {
            if (!l.image) continue;
            if (l.page == 0) {
                if (l.w == 120) movedHash = l.imgHash;
                else keptHash = l.imgHash;
            } else if (p2i < 3) p2Hash[p2i++] = l.imgHash;
        }
    }
    CHECK(!movedHash.empty() && !keptHash.empty() && !p2Hash[0].empty(), "baseline hashes recorded");

    // ---- E2: 工程往返 ----
    auto fccPath = (tmp / "img_test.fcc").string();
    CHECK(saveFccProject(fccPath, proj), "save fcc project");
    FccProjectIn in;
    CHECK(loadFccProjectCurves(fccPath, in), "load fcc project");
    CHECK(in.layers.size() == proj.layers.size(), "layer count preserved (no reversal)");
    int inImages = 0;
    const FccLayerIn* inImg1 = nullptr;
    for (const auto& l : in.layers) {
        if (!l.image) continue;
        inImages++;
        if (l.page == 0 && l.imgHash == movedHash) inImg1 = &l;
        CHECK(!l.imgHash.empty() && !l.imgMat.empty(), "round-trip img attrs");
        CHECK(l.scaleX > 0.05 && l.scaleY > 0.05, "round-trip scale");
    }
    CHECK(inImages == 5, "round-trip image count");
    if (inImg1) {
        std::vector<uint8_t> rawBytes = readAllBytes(fccPath);
        std::string zip(rawBytes.begin(), rawBytes.end());
        std::string ib;
        CHECK(readZipStore(zip, inImg1->src, ib) && !ib.empty(), "image pixel entry exists");
        if (!ib.empty() && ib.size() >= 24 && !memcmp(ib.data(), "\x89PNG", 4)) {
            int pw = (int)(((uint32_t)(uint8_t)ib[16] << 24) | ((uint32_t)(uint8_t)ib[17] << 16) |
                           ((uint32_t)(uint8_t)ib[18] << 8) | (uint32_t)(uint8_t)ib[19]);
            int ph = (int)(((uint32_t)(uint8_t)ib[20] << 24) | ((uint32_t)(uint8_t)ib[21] << 16) |
                           ((uint32_t)(uint8_t)ib[22] << 8) | (uint32_t)(uint8_t)ib[23]);
            CHECK(pw == 120 && ph == 80, "pixel entry native size 120x80");
        }
        CHECK(inImg1->imgBaseOffX > 0.5, "imgBaseOffX parsed");
        CHECK(std::fabs(inImg1->offX - inImg1->imgBaseOffX) < 1.01, "offX==baseline (unmoved)");
        CHECK(!inImg1->imgEdited, "imgEdited false");
    }
    printf("  [info] E1+E2 done (layers=%zu images=%d)\n", in.layers.size(), inImages);

    // ---- E3: 未编辑写回 → 字节不动 ----
    auto pdfNoEdit = (tmp / "noedit.pdf").string();
    {
        std::error_code ec;
        std::filesystem::copy_file(pdfPath, pdfNoEdit, ec);
        CHECK(!ec, "copy for noedit");
        for (auto& c : pdfNoEdit) if (c == '\\') c = '/';   // metadata JSON 转义安全
    }
    {
        FccProject p2c = proj;
        std::string oldSrc = metaStr(p2c.metadataJson, "fcc_edit_source");
        auto sp = p2c.metadataJson.find(oldSrc);
        CHECK(sp != std::string::npos, "surgery: old source found");
        p2c.metadataJson = p2c.metadataJson.substr(0, sp) + pdfNoEdit +
                           p2c.metadataJson.substr(sp + oldSrc.size());
        auto fccNoEdit = (tmp / "noedit.fcc").string();
        CHECK(saveFccProject(fccNoEdit, p2c), "save noedit project");
        auto before = fnvBytes(readAllBytes(pdfNoEdit));
        WritebackStats stN;
        std::string outN;
        CHECK(writebackFccToPdf(fccNoEdit, "objects", "", &outN, &stN), "noedit writeback ok");
        CHECK(stN.pagesWritten == 0 && stN.pagesUnmodified == 2,
              "noedit: 0 rewritten, 2 unmodified");
        CHECK(fnvBytes(readAllBytes(pdfNoEdit)) == before, "noedit: source bytes unchanged");
        printf("  [info] E3 done (pagesWritten=%d unmodified=%d)\n",
               stN.pagesWritten, stN.pagesUnmodified);
    }

    // ---- E4: 移动一层 → 仅该页重写, 位移生效, 他人字节保留, 二次保存幂等 ----
    auto pdfMove = (tmp / "move.pdf").string();
    {
        std::error_code ec;
        std::filesystem::copy_file(pdfPath, pdfMove, ec);
        CHECK(!ec, "copy for move");
        for (auto& c : pdfMove) if (c == '\\') c = '/';   // metadata JSON 转义安全
    }
    {
        FccProject pm = proj;
        {
            std::string oldSrc = metaStr(pm.metadataJson, "fcc_edit_source");
            auto sp = pm.metadataJson.find(oldSrc);
            CHECK(sp != std::string::npos, "surgery: old source found (move)");
            pm.metadataJson = pm.metadataJson.substr(0, sp) + pdfMove +
                              pm.metadataJson.substr(sp + oldSrc.size());
        }
        FccLayer* mv = nullptr;
        double oldOffX = 0;
        for (auto& l : pm.layers)
            if (l.image && l.page == 0 && l.w == 120) { mv = &l; oldOffX = l.offX; break; }
        CHECK(mv, "move target layer");
        if (mv) {
            mv->offX += 25.0;
            printf("  [info] E4 move %s: offX %.1f→%.1f\n", mv->name.c_str(), oldOffX, mv->offX);
        }
        auto fccMove = (tmp / "move.fcc").string();
        CHECK(saveFccProject(fccMove, pm), "save move project");
        WritebackStats stM;
        std::string outM;
        CHECK(writebackFccToPdf(fccMove, "objects", "", &outM, &stM), "move writeback ok");
        CHECK(stM.pagesWritten == 1 && stM.pagesUnmodified == 1,
              "move: only p1 rewritten, p2 unmodified");
        printf("  [info] E4 writeback pages=%d unmodified=%d removed=%d objects=%d\n",
               stM.pagesWritten, stM.pagesUnmodified, stM.pathsRemoved, stM.objectsWritten);
        // 重提取: p1 图像仍 2 个; 120x80 位移 +25 且像素仍红; 200x60 hash 不变
        FccProject re;
        ExtractStats str;
        CHECK(extractPdfAllPages(pdfMove, 0, re, opt, &str), "re-extract after move");
        CHECK(str.imagesExtracted == 5, "re-extract images == 5");
        const FccLayer* rMoved = nullptr;
        std::string rKept;
        std::string rP2[3];
        int p2i = 0;
        for (const auto& l : re.layers) {
            if (!l.image) continue;
            if (l.page == 0) {
                if (l.w == 120) rMoved = &l;
                else rKept = l.imgHash;
            } else if (p2i < 3) rP2[p2i++] = l.imgHash;
        }
        CHECK(rMoved, "moved image object survives");
        if (rMoved) {
            CHECK(std::fabs(rMoved->offX - oldOffX - 25.0) < 1.5, "moved bbox shifted ~25px");
            CHECK(rMoved->rgba.size() >= 4 && rMoved->rgba[0] == 200 && rMoved->rgba[1] == 30,
                  "moved pixels preserved (RED)");
        }
        CHECK(rKept == keptHash, "kept image object hash unchanged (byte-preserved)");
        CHECK(rP2[0] == p2Hash[0] && rP2[1] == p2Hash[1] && rP2[2] == p2Hash[2],
              "p2 image hashes unchanged (page untouched)");
        // 幂等: 移动后重存(无再编辑) → 0 页重写
        {
            auto before2 = fnvBytes(readAllBytes(pdfMove));
            // 用重提取的工程(基线已在新 metadata? move.fcc 的基线被 updateBaselines 更新过)
            FccProject re2 = re;
            auto fccMove2 = (tmp / "move2.fcc").string();
            CHECK(saveFccProject(fccMove2, re2), "save moved-state project");
            WritebackStats stM2;
            std::string outM2;
            CHECK(writebackFccToPdf(fccMove2, "objects", "", &outM2, &stM2), "re-save writeback");
            CHECK(stM2.pagesWritten == 0, "second save: 0 pages rewritten (idempotent)");
            CHECK(fnvBytes(readAllBytes(pdfMove)) == before2, "second save: bytes unchanged");
        }
    }

    printf("=== 结果: pass=%d fail=%d ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
