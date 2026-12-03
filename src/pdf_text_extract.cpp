// pdf_text_extract.cpp — (#2947) PDFium 文本提取实现
// ⚠️ 对象句柄存活期纪律: FPDFText_GetTextObject 返回句柄在 FPDFText_ClosePage
//   之后悬垂(实测随机 AV) — 全部对象侧 API 在 tp 存活期内完成。
#include "pdf_text_extract.h"
#include "pdf_vector_extract.h"
#include "pdf_pdfium_engine.h"
#include "pdf_paths.h"
#include "fpdf_text.h"
#include "fpdf_edit.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace pdftxt {

// ---------------------------------------------------------------- 签名
static uint64_t fnv(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
static uint64_t fnvI(uint64_t h, long long v) { return fnv(h, &v, sizeof v); }
static uint64_t fnvF(uint64_t h, float v) {   // ×1e4 量化取整
    long long q = (long long)((double)v * 10000.0 + (v >= 0 ? 0.5 : -0.5));
    return fnvI(h, q);
}

uint64_t runQuantHash(const ExtractedRun& r) {
    uint64_t h = 14695986419422450485ULL;
    h = fnvI(h, r.renderMode);
    h = fnvF(h, r.fontSizePt);
    h = fnv(h, r.fill, 4);
    h = fnv(h, r.stroke, 4);
    h = fnvF(h, r.strokeWidth);
    h = fnvF(h, r.angleRad);
    h = fnvI(h, r.weight);
    h = fnvI(h, r.italic ? 1 : 0); h = fnvI(h, r.bold ? 1 : 0);
    { // baseFontName
        h = fnvI(h, (long long)r.baseFontName.size());
        h = fnv(h, r.baseFontName.data(), r.baseFontName.size());
    }
    h = fnvI(h, (long long)r.cps.size());
    for (uint32_t cp : r.cps) h = fnvI(h, cp);
    for (size_t i = 0; i < r.ox.size(); i++) { h = fnvF(h, r.ox[i]); h = fnvF(h, r.oy[i]); }
    // objIndex/包围盒 不参与(派生量; 写回侧由内容匹配)
    return h;
}

// ---------------------------------------------------------------- UTF-8
std::string cpsToUtf8(const std::vector<uint32_t>& cps) {
    std::string s;
    s.reserve(cps.size() * 2);
    for (uint32_t cp : cps) {
        if (cp == 0) continue;
        if (cp < 0x80) s += (char)cp;
        else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            if (cp >= 0xD800 && cp < 0xE000) continue;   // 孤代理(过滤)
            s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F));
        } else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
    }
    return s;
}

// ---------------------------------------------------------------- 单页提取
// 顶层 TEXT 对象 ptr→z 序索引表; 提取字符流按对象分组(FORM 内文字跳过留背景)
static void extractRuns(FPDF_PAGE page, FPDF_TEXTPAGE tp, PageText& out, TextExtractStats* st) {
    std::map<FPDF_PAGEOBJECT, int> topIdx;
    {
        int nObj = FPDFPage_CountObjects(page);
        for (int i = 0; i < nObj; i++) {
            FPDF_PAGEOBJECT o = FPDFPage_GetObject(page, i);
            if (o && FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) topIdx[o] = i;
        }
    }
    std::map<FPDF_PAGEOBJECT, int> runOf;
    std::vector<ExtractedRun> runs;
    int n = FPDFText_CountChars(tp);
    for (int i = 0; i < n; i++) {
        if (FPDFText_IsGenerated(tp, i)) { if (st) st->generatedSkipped++; continue; }
        FPDF_PAGEOBJECT o = FPDFText_GetTextObject(tp, i);
        if (!o) continue;
        auto ti = topIdx.find(o);
        if (ti == topIdx.end()) { if (st) st->runsInFormSkipped++; continue; }   // FORM 内
        int ri;
        auto rr = runOf.find(o);
        if (rr == runOf.end()) {
            ri = (int)runs.size();
            runOf[o] = ri;
            runs.push_back(ExtractedRun{});
            ExtractedRun& r = runs.back();
            r.objIndex = ti->second;
            r.liveObj = FPDFPage_GetObject(page, ti->second);   // 删除用指针(先集后删)
            // run 首字符: 对象级样式快照(字体/字号/颜色/描边/渲染模式)
            // (#2983-R12) 有效字号 = Tf × Tm矩阵垂直缩放: FPDFText_GetFontSize
            // 只回报 Tf 操作符字号(text space, 不含 Tm 矩阵缩放 — 源码口径
            // CPDF_TextObject::GetFontSize() = text_state().GetFontSize()); 矩阵
            // 缩放字体(Word/CID 排版常见 Tf=1 + Tm=9.5 等)回报严重失真。Tm 矩
            // 阵 y 轴方向矢量 = (m.c, m.d), 其模长即字形高度缩放因子(对旋转/
            // 非等比矩阵同义)。GetCharBox/GetCharOrigin 已含 Tm(实际渲染口径),
            // 乘上 yScale 后字号与几何同口径。矩阵缺失/奇异 → 保持 Tf 原值
            // (<4pt 失真场景由 effSizePt 的 ink 兜底覆盖)。
            r.fontSizePt = (float)FPDFText_GetFontSize(tp, i);
            {
                FS_MATRIX tm = {};
                if (FPDFText_GetMatrix(tp, i, &tm)) {
                    const double ys = std::hypot((double)tm.c, (double)tm.d);
                    if (std::isfinite(ys) && ys > 1e-4)
                        r.fontSizePt = (float)((double)r.fontSizePt * ys);
                }
            }
            unsigned R = 0, G = 0, B = 0, A = 0;
            if (FPDFText_GetFillColor(tp, i, &R, &G, &B, &A)) {
                r.fill[0] = (uint8_t)R; r.fill[1] = (uint8_t)G; r.fill[2] = (uint8_t)B; r.fill[3] = (uint8_t)A;
            }
            if (FPDFText_GetStrokeColor(tp, i, &R, &G, &B, &A)) {
                r.stroke[0] = (uint8_t)R; r.stroke[1] = (uint8_t)G; r.stroke[2] = (uint8_t)B; r.stroke[3] = (uint8_t)A;
            }
            r.angleRad = FPDFText_GetCharAngle(tp, i);
            r.weight = FPDFText_GetFontWeight(tp, i);
            if (r.weight <= 0) r.weight = 400;
            char name[256] = {}; int flags = 0;
            if (FPDFText_GetFontInfo(tp, i, name, sizeof name, &flags) > 0) r.baseFontName = name;
            FPDF_FONT f = FPDFTextObj_GetFont(o);
            if (f) {
                char fam[256] = {};
                if (FPDFFont_GetFamilyName(f, fam, sizeof fam) > 0) r.familyName = fam;
                int w = FPDFFont_GetWeight(f);
                if (w > 0) r.weight = w;
            }
            r.renderMode = (int)FPDFTextObj_GetTextRenderMode(o);
            if (r.renderMode < 0) r.renderMode = 0;
            float sw = 0.f;
            FPDFPageObj_GetStrokeWidth(o, &sw);
            r.strokeWidth = sw;
            // 字形启发: 名称/字重
            std::string ln = r.baseFontName;
            for (auto& c : ln) c = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
            r.italic = ln.find("italic") != std::string::npos || ln.find("oblique") != std::string::npos;
            r.bold = ln.find("bold") != std::string::npos || r.weight >= 600;
        } else {
            ri = rr->second;
        }
        ExtractedRun& r = runs[ri];
        double l = 0, rr_ = 0, bb = 0, tt = 0;
        if (!FPDFText_GetCharBox(tp, i, &l, &rr_, &bb, &tt)) continue;
        double x = 0, y = 0;
        FPDFText_GetCharOrigin(tp, i, &x, &y);
        r.cps.push_back(FPDFText_GetUnicode(tp, i));
        r.ox.push_back((float)x);
        r.oy.push_back((float)y);
        if (r.cps.size() == 1) { r.l = l; r.r = rr_; r.b = bb; r.t = tt; }
        else {
            if (l < r.l) r.l = l;
            if (rr_ > r.r) r.r = rr_;
            if (bb < r.b) r.b = bb;
            if (tt > r.t) r.t = tt;
        }
    }
    for (auto& r : runs) {
        if (r.cps.empty()) continue;   // 空对象不产出
        r.hash = runQuantHash(r);
        if (st) { st->runsCaptured++; st->charsCaptured += (int)r.cps.size(); }
        out.runs.push_back(std::move(r));
    }
}

// ---------------------------------------------------------------- 载入与页级提取
// (#2971) 文档载入走 pdfengine 常驻 doc(字节池+解析复用, 废旧"全量读+每请求
// 新建 doc"与全局锁; readFileBytes/OwnedDoc/loadDoc 废除)

static bool extractOne(FPDF_DOCUMENT doc, int page, PageText& out, TextExtractStats* st) {
    FPDF_PAGE pg = FPDF_LoadPage(doc, page);
    if (!pg) { if (st) st->pagesFailed++; return false; }
    out.page = page;
    out.wPt = FPDF_GetPageWidth(pg);
    out.hPt = FPDF_GetPageHeight(pg);
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
    bool ok = false;
    if (tp) {
        extractRuns(pg, tp, out, st);
        ok = !out.runs.empty();
        FPDFText_ClosePage(tp);   // ⚠️ 之后对象句柄全部失效
    }
    FPDF_ClosePage(pg);
    if (ok && st) st->pagesOk++;
    return ok;
}

bool extractPageTexts(const std::string& pdfPath, int page, PageText& out, TextExtractStats* st) {
    return pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) { return extractOne(doc, page, out, st); });
}

// 已载入页直接提取(写回侧新基线重提; 调用方已在 worker/doc 上下文)
bool extractLoadedPageText(FPDF_PAGE page, FPDF_TEXTPAGE tp, PageText& out, TextExtractStats* st) {
    if (!page || !tp) return false;
    out.page = -1;   // 页号由调用方上下文可知
    out.wPt = FPDF_GetPageWidth(page);
    out.hPt = FPDF_GetPageHeight(page);
    extractRuns(page, tp, out, st);
    return true;
}

bool extractAllPagesTexts(const std::string& pdfPath, std::vector<PageText>& out, TextExtractStats* st) {
    return pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    int n = FPDF_GetPageCount(doc);
    out.clear();
    int okPages = 0;
    for (int p = 0; p < n; p++) {
        PageText pt;
        if (extractOne(doc, p, pt, st)) { out.push_back(std::move(pt)); okPages++; }
        else { PageText empty; empty.page = p; empty.wPt = 0; empty.hPt = 0; out.push_back(std::move(empty)); }
    }
    return okPages > 0;
        });
}

// ---------------------------------------------------------------- run → TextBox
TextBox runToTextBox(const ExtractedRun& r, double wPt, double hPt, double dpi) {
    TextBox b;
    if (wPt <= 0 || hPt <= 0) return b;
    b.x = (float)(r.l / wPt);
    b.y = (float)(1.0 - r.t / hPt);          // PDF y↑ → 画布 y↓
    b.w = (float)((r.r - r.l) / wPt);
    b.h = (float)((r.t - r.b) / hPt);
    b.text = cpsToUtf8(r.cps);
    b.fontFamily = r.familyName.empty() ? r.baseFontName : r.familyName;
    b.fontSizePx = (float)((double)r.fontSizePt * dpi / 72.0);
    memcpy(b.color, r.fill, 4);
    b.italic = r.italic ? 1 : 0;
    b.bold = r.bold ? 1 : 0;
    b.weight = r.weight;
    // 加边(描边渲染模式): 宽度/颜色还原
    if (r.renderMode == 1 || r.renderMode == 2 || r.renderMode == 5 || r.renderMode == 6) {
        b.outlineWidthPx = (float)((double)r.strokeWidth * dpi / 72.0);
        memcpy(b.outlineColor, r.stroke, 4);
    }
    // 3D 预留槽: 字符旋转进 4x4(绕 z)
    if (std::abs(r.angleRad) > 1e-6f) {
        float c = std::cos(r.angleRad), s = std::sin(r.angleRad);
        float m[16] = {c, -s, 0, 0, s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(b.transform, m, sizeof m);
    }
    // (#2985) 首字符 origin 锚(仅轴向文本, PDF y↑ → 画布 y↓ 翻转); 不参与 originHash
    if (!r.ox.empty() && !r.oy.empty() && std::abs(r.angleRad) < 1e-6f) {
        b.originX = (float)(r.ox[0] / wPt);
        b.baselineY = (float)(1.0 - r.oy[0] / hPt);
    }
    TextRunSrc src;
    src.objIndex = r.objIndex;
    src.hash = r.hash;
    b.srcRuns.push_back(src);
    b.originHash = textBoxQuantHash(b);   // 提取基线(未编辑判定: 签名未变)
    return b;
}

// ---------------------------------------------------------------- (#2995) 行级聚合
namespace {

// D 断开的标点跟随例外: next 首字符=后随标点(，。、；：！？）》」』】"’…—) /
// cur 末字符=前引标点(（《「『【"') — 大间隙但语义连续不断开
bool isTrailPunct(uint32_t cp) {
    switch (cp) {
        case 0xFF0C: case 0x3002: case 0x3001: case 0xFF1B: case 0xFF1A:
        case 0xFF01: case 0xFF1F: case 0xFF09: case 0x300B: case 0x300D:
        case 0x300F: case 0x3011: case 0x201D: case 0x2019: case 0x2026:
        case 0x2014: return true;
        default: return false;
    }
}
bool isLeadPunct(uint32_t cp) {
    switch (cp) {
        case 0xFF08: case 0x300A: case 0x300C: case 0x300E:
        case 0x3010: case 0x201C: case 0x2018: return true;
        default: return false;
    }
}
// E 空格插入条件字符域: 可见 ASCII(0x21-0x7E)
bool isAsciiVisible(uint32_t cp) { return cp >= 0x21 && cp <= 0x7E; }

// (#2995) 有效字号(pt): 提取时 fontSizePt 已含 Tm 矩阵缩放(#2983-R12), 矩阵
// 缺失/奇异时 Tf 失真回报仍可能 <4pt(Type0 常见 Tf=1) — 回报 ≥4pt 视为可信;
// 否则用 run ink 高度兜底(全角字 ≈ em, 行内阈值足够稳)。
// 只用于聚合阈值与框 fontSizePx(渲染尺寸)。
double effSizePt(const ExtractedRun& r) {
    const double ink = r.t - r.b;
    if ((double)r.fontSizePt >= 4.0) return (double)r.fontSizePt;
    return ink > 0 ? ink : (double)r.fontSizePt;
}

// C: 相邻两 run 样式一致才可并(不一致=断开)
bool styleJoinable(const ExtractedRun& a, const ExtractedRun& b) {
    if (a.familyName != b.familyName || a.baseFontName != b.baseFontName) return false;
    if (std::abs((double)a.fontSizePt - (double)b.fontSizePt) > 0.6) return false;
    if (memcmp(a.fill, b.fill, 4) != 0) return false;
    if (a.italic != b.italic || a.bold != b.bold || a.weight != b.weight) return false;
    if (a.renderMode != b.renderMode) return false;
    if (std::abs((double)a.strokeWidth - (double)b.strokeWidth) > 1e-6) return false;
    return true;
}

} // namespace

std::vector<TextBox> runsToTextBoxes(const std::vector<ExtractedRun>& runs,
                                     double wPt, double hPt, double dpi) {
    std::vector<TextBox> out;
    if (wPt <= 0 || hPt <= 0) return out;

    // 分流: 旋转(|angleRad|>1e-6)/缺 origin 的 run 独立成框不参与聚合(runToTextBox
    // 同款: 旋转 transform 保留/无 OG 锚); 轴向含 origin 的入池按行聚合
    std::vector<const ExtractedRun*> indep, pool;
    for (const auto& r : runs) {
        const bool aggregable = !r.cps.empty() && !r.ox.empty() && !r.oy.empty() &&
                                std::abs(r.angleRad) < 1e-6f;
        (aggregable ? pool : indep).push_back(&r);
    }

    // A: 行分组 — 首字符基线 oy[0] 升序, 相邻 |Δoy| <= 0.15*min(两 run 有效字号)(pt) 同组
    std::stable_sort(pool.begin(), pool.end(),
                     [](const ExtractedRun* a, const ExtractedRun* b) {
                         return a->oy[0] < b->oy[0];
                     });
    std::vector<std::vector<const ExtractedRun*>> lines;
    for (const ExtractedRun* r : pool) {
        if (!lines.empty()) {
            const ExtractedRun* prev = lines.back().back();
            const double d = std::abs((double)r->oy[0] - (double)prev->oy[0]);
            if (d <= 0.15 * std::min(effSizePt(*r), effSizePt(*prev))) {
                lines.back().push_back(r);
                continue;
            }
        }
        lines.push_back(std::vector<const ExtractedRun*>{r});
    }

    // 段(一框) = 行内排序 + C/D 切分 + E 拼接
    struct Seg { std::vector<const ExtractedRun*> m; std::string text; };
    std::vector<Seg> segs;
    for (auto& ln : lines) {
        // B: 行内按 ink 左缘 l 升序
        std::stable_sort(ln.begin(), ln.end(),
                         [](const ExtractedRun* a, const ExtractedRun* b) { return a->l < b->l; });
        Seg cur;
        cur.m.push_back(ln[0]);
        cur.text = cpsToUtf8(ln[0]->cps);
        for (size_t q = 1; q < ln.size(); q++) {
            const ExtractedRun* prev = cur.m.back();   // 相邻 = 当前段末成员
            const ExtractedRun* nxt = ln[q];
            const double fsMin = std::min(effSizePt(*prev), effSizePt(*nxt));
            const double gap = nxt->l - prev->r;
            // C: 样式一致才可并
            bool join = styleJoinable(*prev, *nxt);
            if (join && gap > 2.0 * fsMin) {   // D: 大间隙断开(标点跟随例外)
                join = gap <= 4.0 * fsMin &&
                       (isTrailPunct(nxt->cps.front()) || isLeadPunct(prev->cps.back()));
            }
            if (!join) {   // 断开 → 当前段收口, next 另起新段
                segs.push_back(std::move(cur));
                cur.m.clear();
                cur.text.clear();
                cur.m.push_back(nxt);
                cur.text = cpsToUtf8(nxt->cps);
                continue;
            }
            // E: 段内拼接(边界两字符均为可见 ASCII 且间隙明显 → 补一空格)
            if (gap > 0.30 * fsMin && isAsciiVisible(prev->cps.back()) &&
                isAsciiVisible(nxt->cps.front()))
                cur.text += ' ';
            cur.text += cpsToUtf8(nxt->cps);
            cur.m.push_back(nxt);
        }
        segs.push_back(std::move(cur));
    }

    // 独立框: runToTextBox 同款(旋转 transform / 无 OG 锚)
    for (const ExtractedRun* r : indep)
        out.push_back(runToTextBox(*r, wPt, hPt, dpi));

    // 行框(段=一行): 换算/描边与 runToTextBox 同款; 样式取首成员(段内样式一致);
    // OG 锚 = x 最小成员(行序首 = l 最小); first=行首成员(段落④样式比对源)
    struct LineBox { TextBox box; const ExtractedRun* first; };
    std::vector<LineBox> lbs;
    for (const Seg& s : segs) {
        TextBox b;
        const ExtractedRun* og = s.m[0];
        double lMin = s.m[0]->l, rMax = s.m[0]->r, bMin = s.m[0]->b, tMax = s.m[0]->t;
        for (const ExtractedRun* r : s.m) {
            if (r->l < lMin) { lMin = r->l; og = r; }
            if (r->r > rMax) rMax = r->r;
            if (r->b < bMin) bMin = r->b;
            if (r->t > tMax) tMax = r->t;
        }
        b.x = (float)(lMin / wPt);
        b.y = (float)(1.0 - tMax / hPt);          // PDF y↑ → 画布 y↓
        b.w = (float)((rMax - lMin) / wPt);
        b.h = (float)((tMax - bMin) / wPt);
        b.text = s.text;
        const ExtractedRun& fr = *s.m[0];   // 首成员样式
        b.fontFamily = fr.familyName.empty() ? fr.baseFontName : fr.familyName;
        {
            // 渲染字号: fontSizePt 已含 Tm 缩放(#2983-R12); 矩阵缺失的失真回报
            // (<4pt)用段 union ink 高兜底(单字符 ink≈0.72em 偏小, 段级含高矮字
            // 并集更接近 em)
            const double fsPt = (double)fr.fontSizePt >= 4.0
                ? (double)fr.fontSizePt : (tMax - bMin);
            b.fontSizePx = (float)(fsPt * dpi / 72.0);
        }
        memcpy(b.color, fr.fill, 4);
        b.italic = fr.italic ? 1 : 0;
        b.bold = fr.bold ? 1 : 0;
        b.weight = fr.weight;
        // 加边(描边渲染模式): 宽度/颜色还原(runToTextBox 同款)
        if (fr.renderMode == 1 || fr.renderMode == 2 || fr.renderMode == 5 || fr.renderMode == 6) {
            b.outlineWidthPx = (float)((double)fr.strokeWidth * dpi / 72.0);
            memcpy(b.outlineColor, fr.stroke, 4);
        }
        // OG 锚(段内成员全轴向含 origin → 恒有效; runToTextBox 口径)
        b.originX = (float)(og->ox[0] / wPt);
        b.baselineY = (float)(1.0 - og->oy[0] / hPt);
        // srcRuns 按成员 objIndex 升序(写回逐对象配对锚)
        std::vector<const ExtractedRun*> byObj(s.m);
        std::sort(byObj.begin(), byObj.end(),
                  [](const ExtractedRun* a, const ExtractedRun* b) {
                      return a->objIndex < b->objIndex;
                  });
        for (const ExtractedRun* r : byObj) {
            TextRunSrc src;
            src.objIndex = r->objIndex;
            src.hash = r->hash;
            b.srcRuns.push_back(src);
        }
        b.originHash = textBoxQuantHash(b);   // 提取基线(未编辑判定)
        lbs.push_back(LineBox{std::move(b), s.m[0]});
    }

    // (#2995 风主#15216) 段落聚合: 行框先归并为**视觉行**(基线差 <= 0.15*min
    // 有效字号 → 同行; 行内多段=样式C/大间隙D断开产物, 段间基线同/ink顶抖动),
    // 段落链以视觉行为单位(段级(y,x)链会把"上一行右段"对"下一行左段"产生假性
    // 左缘差 → 误断)。规则: ①垂直 gap=下行框顶y-当前行框底y ∈[0.05,0.75]×
    // 当前行高(行高=框高)可并入, 负或>0.75×行高断开(空行/段间); ②左缘 x 差>
    // 2.5×min字号断开(列/表格); ③行高变化>15%断开; ④样式不同断开; ⑤单段行数
    // 上限 40
    std::vector<size_t> byBase(lbs.size());
    for (size_t q = 0; q < lbs.size(); q++) byBase[q] = q;
    std::stable_sort(byBase.begin(), byBase.end(), [&](size_t a, size_t b) {
        return lbs[a].box.baselineY < lbs[b].box.baselineY;
    });
    struct Row { std::vector<size_t> segs; };   // 视觉行(段索引, 组内 x 升序)
    std::vector<Row> rows;
    for (size_t qi : byBase) {
        if (!rows.empty()) {
            const size_t pi = rows.back().segs.back();
            // 基线差归一化 → pt(与字号阈值同单位)
            const double d = std::fabs((double)lbs[qi].box.baselineY -
                                       (double)lbs[pi].box.baselineY) * hPt;
            if (d <= 0.15 * std::min(effSizePt(*lbs[qi].first), effSizePt(*lbs[pi].first))) {
                rows.back().segs.push_back(qi);
                continue;
            }
        }
        rows.push_back(Row{{qi}});
    }
    for (auto& r : rows)
        std::stable_sort(r.segs.begin(), r.segs.end(), [&](size_t a, size_t b) {
            return lbs[a].box.x < lbs[b].box.x;
        });
    // 行内再按 x 间隙切子行(D 同口径 2×有效字号): 页边距页码/列分隔/宽字距
    // 标题 → 独立子行(不混入行文本; ①负间隙使边界元素自成框)
    {
        std::vector<Row> split;
        for (auto& r : rows) {
            size_t start = 0;
            for (size_t si = 1; si < r.segs.size(); si++) {
                const TextBox& p = lbs[r.segs[si - 1]].box;
                const TextBox& t = lbs[r.segs[si]].box;
                const double gPt = ((double)t.x - ((double)p.x + (double)p.w)) * wPt;
                const double fsMin = std::min(effSizePt(*lbs[r.segs[si]].first),
                                              effSizePt(*lbs[r.segs[si - 1]].first));
                if (gPt > 2.0 * fsMin) {
                    Row nr;
                    nr.segs.assign(r.segs.begin() + start, r.segs.begin() + si);
                    split.push_back(std::move(nr));
                    start = si;
                }
            }
            Row nr;
            nr.segs.assign(r.segs.begin() + start, r.segs.end());
            split.push_back(std::move(nr));
        }
        rows = std::move(split);
    }
    // 视觉行几何(段 union)+样式源(左缘段首成员)+基线(左缘段口径)
    struct RowBox {
        double x = 0, y = 0, x2 = 0, y2 = 0;    // union 边界(归一化, y↓)
        const ExtractedRun* first = nullptr;    // 左缘段首成员(④样式/字号比对源)
        float baseline = 0;                     // 行基线
    };
    std::vector<RowBox> rb(rows.size());
    for (size_t k = 0; k < rows.size(); k++) {
        RowBox& o = rb[k];
        const TextBox& f0 = lbs[rows[k].segs[0]].box;
        o.x = f0.x; o.y = f0.y; o.x2 = f0.x + f0.w; o.y2 = f0.y + f0.h;
        o.first = lbs[rows[k].segs[0]].first;
        o.baseline = f0.baselineY;
        for (size_t si : rows[k].segs) {
            const TextBox& t = lbs[si].box;
            if (t.x < o.x) o.x = t.x;
            if (t.y < o.y) o.y = t.y;
            if (t.x + t.w > o.x2) o.x2 = t.x + t.w;
            if (t.y + t.h > o.y2) o.y2 = t.y + t.h;
        }
    }
    // 段落 = 视觉行链(①②③④⑤ 逐对判定)
    std::vector<std::vector<size_t>> paras;
    for (size_t k = 0; k < rows.size(); k++) {
        bool join = false;
        if (!paras.empty() && paras.back().size() < 40) {   // ⑤ 行数上限
            const RowBox& a = rb[paras.back().back()];      // 当前行(段末)
            const RowBox& c = rb[k];                        // 下一行
            const double aH = a.y2 - a.y, cH = c.y2 - c.y;
            const double gap = c.y - a.y2;
            const double xDiffPt = std::abs(c.x - a.x) * wPt;
            const double fsMinPt = std::min(effSizePt(*a.first), effSizePt(*c.first));
            join = gap >= 0.05 * aH && gap <= 0.75 * aH &&       // ①
                   xDiffPt <= 2.5 * fsMinPt &&                   // ②
                   (c.x - a.x) * wPt <= 0.6 * fsMinPt &&         // ②b 首行缩进=新段起点
                   std::abs(cH - aH) <= 0.15 * aH &&             // ③
                   styleJoinable(*a.first, *c.first);            // ④
        }
        if (join) paras.back().push_back(k);
        else paras.push_back(std::vector<size_t>{k});
    }

    // ASCII 可见字符判定(UTF-8: 多字节任意字节 >= 0x80 → 非 ASCII)
    auto asciiVis = [](unsigned char c) { return c >= 0x21 && c <= 0x7E; };
    for (const auto& para : paras) {
        if (para.size() == 1) {   // 单视觉行(无可并行): 维持行聚合结果(段原样)
            for (size_t si : rows[para[0]].segs)
                out.push_back(std::move(lbs[si].box));
            continue;
        }
        // 段落框: x/y/w/h=全段 union; text=行间 \n 连接(行内段拼接, 段间明显
        // 间隙且边界字符均 ASCII 可见 → 补一空格, 同 E 口径); 样式取首行左缘段;
        // OG 锚=首行左缘段首字符(x 最小)origin; srcRuns=全部行段成员 objIndex
        // 升序; LH=实测行高(相邻行基线差均值 px)/字号 px(精确值, 钳制镜像宿主解析域)
        TextBox b;
        const RowBox& f = rb[para[0]];
        const TextBox& f0 = lbs[rows[para[0]].segs[0]].box;   // 首行左缘段(样式/OG)
        double xMin = f.x, xMax = f.x2, yMin = f.y, yMax = f.y2;
        std::string text;
        double pitchSum = 0;   // 相邻行基线差(y↓, 下方行为正)累计
        for (size_t ri = 0; ri < para.size(); ri++) {
            const auto& segs = rows[para[ri]].segs;
            if (ri) {
                text += '\n';
                pitchSum += (double)rb[para[ri]].baseline - (double)rb[para[ri - 1]].baseline;
            }
            for (size_t si = 0; si < segs.size(); si++) {
                const TextBox& t = lbs[segs[si]].box;
                if (si) {   // 行内段间拼接(空格判定同 E 口径)
                    const TextBox& p = lbs[segs[si - 1]].box;
                    const double gPt = ((double)t.x - ((double)p.x + (double)p.w)) * wPt;
                    const double fsMin = std::min(effSizePt(*lbs[segs[si]].first),
                                                  effSizePt(*lbs[segs[si - 1]].first));
                    if (gPt > 0.30 * fsMin && !p.text.empty() && !t.text.empty() &&
                        asciiVis((unsigned char)p.text.back()) &&
                        asciiVis((unsigned char)t.text.front()))
                        text += ' ';
                }
                text += t.text;
            }
            const RowBox& o = rb[para[ri]];
            if (o.x < xMin) xMin = o.x;
            if (o.x2 > xMax) xMax = o.x2;
            if (o.y < yMin) yMin = o.y;
            if (o.y2 > yMax) yMax = o.y2;
        }
        b.x = (float)xMin;
        b.y = (float)yMin;
        b.w = (float)(xMax - xMin);
        b.h = (float)(yMax - yMin);
        b.text = std::move(text);
        b.fontFamily = f0.fontFamily;
        {
            // 段落渲染字号: fontSizePt 已含 Tm 缩放(#2983-R12); 矩阵缺失的失真
            // 回报(<4pt)用首行 union ink 高兜底(单字符 ink≈0.72em 偏小 — 行级
            // 并集更近)
            const ExtractedRun& pfr = *lbs[rows[para[0]].segs[0]].first;
            const double fsPt = (double)pfr.fontSizePt >= 4.0
                ? (double)pfr.fontSizePt
                : (rb[para[0]].y2 - rb[para[0]].y) * hPt;
            b.fontSizePx = (float)(fsPt * dpi / 72.0);
        }
        memcpy(b.color, f0.color, 4);
        b.italic = f0.italic;
        b.bold = f0.bold;
        b.weight = f0.weight;
        b.outlineWidthPx = f0.outlineWidthPx;
        memcpy(b.outlineColor, f0.outlineColor, 4);
        {
            const double pitchPx =
                pitchSum / (double)(para.size() - 1) * (hPt * dpi / 72.0);
            double lh = b.fontSizePx > 1e-3f ? pitchPx / (double)b.fontSizePx : 1.25;
            if (lh < 0.5) lh = 0.5;
            if (lh > 10.0) lh = 10.0;
            b.lineHeightMul = (float)lh;
        }
        b.originX = f0.originX;
        b.baselineY = f0.baselineY;
        for (size_t ri : para)
            for (size_t si : rows[ri].segs)
                for (const auto& src : lbs[si].box.srcRuns)
                    b.srcRuns.push_back(src);
        std::stable_sort(b.srcRuns.begin(), b.srcRuns.end(),
                         [](const TextRunSrc& a, const TextRunSrc& s) {
                             return a.objIndex < s.objIndex;
                         });
        b.originHash = textBoxQuantHash(b);   // 提取基线(未编辑判定)
        out.push_back(std::move(b));
    }


    // 输出框序: 首成员 objIndex 升序(srcRuns[0] = 段最小 objIndex)
    std::stable_sort(out.begin(), out.end(), [](const TextBox& a, const TextBox& b) {
        if (a.srcRuns.empty() || b.srcRuns.empty()) return false;
        return a.srcRuns[0].objIndex < b.srcRuns[0].objIndex;
    });
    return out;
}

// ---------------------------------------------------------------- 背景剥离
int removeTopLevelTextObjects(FPDF_PAGE page) {
    if (!page) return 0;
    std::vector<FPDF_PAGEOBJECT> doomed;
    int nObj = FPDFPage_CountObjects(page);
    for (int i = 0; i < nObj; i++) {
        FPDF_PAGEOBJECT o = FPDFPage_GetObject(page, i);
        if (o && FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) doomed.push_back(o);
    }
    int removed = 0;
    for (FPDF_PAGEOBJECT o : doomed)
        if (FPDFPage_RemoveObject(page, o)) removed++;
    return removed;
}

} // namespace pdftxt

