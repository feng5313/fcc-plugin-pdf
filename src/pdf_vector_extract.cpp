// pdf_vector_extract.cpp — PDF→fcc 矢量转换实现
// PDFium 对象遍历(PATH/FORM 递归) → 贝塞尔锚点采样 → fcc 曲线(填充/描边双层)
// → 删除已提取对象 GenerateContent → 背景位图渲染(剥离矢量)
#include "pdf_vector_extract.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <mutex>
#include <algorithm>
#define NOMINMAX               // fpdfview.h → windows.h min/max 宏与 std::max 冲突
#include "fpdfview.h"
#include "fpdf_edit.h"
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfvec {

// PDFium 全局锁(默认内部锁; pdf_plugin.cpp 注入统一锁)
static std::mutex s_defaultLock;
static std::mutex* s_lock = &s_defaultLock;
void setPdfiumLock(std::mutex* m) { s_lock = m ? m : &s_defaultLock; }
// PDFium 懒初始化
static bool s_pdfiumInitedLocal = false;
void ensurePdfiumInit() {
    if (!s_pdfiumInitedLocal) { FPDF_InitLibrary(); s_pdfiumInitedLocal = true; }
}
void markPdfiumInited() { s_pdfiumInitedLocal = true; }

namespace {

// ------------------------------------------------ 矩阵(double 精度)
struct Mat {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;  // x'=a x+c y+e; y'=b x+d y+f
    static Mat fromFs(const FS_MATRIX& m) {
        Mat r; r.a = m.a; r.b = m.b; r.c = m.c; r.d = m.d; r.e = m.e; r.f = m.f;
        return r;
    }
    // 组合: 先 this 后 r (this ∘ r)
    Mat mul(const Mat& r) const {
        Mat o;
        o.a = a * r.a + c * r.b;
        o.b = b * r.a + d * r.b;
        o.c = a * r.c + c * r.d;
        o.d = b * r.c + d * r.d;
        o.e = a * r.e + c * r.f + e;
        o.f = b * r.e + d * r.f + f;
        return o;
    }
    void apply(double x, double y, double& ox, double& oy) const {
        ox = a * x + c * y + e;
        oy = b * x + d * y + f;
    }
};

// ------------------------------------------------ 提取中间结构
struct SubPath {
    std::vector<double> xs, ys;    // 页面空间(pt, y↑)
    bool closed = false;
};

struct StyleInfo {
    bool hasStroke = false;
    unsigned sR = 0, sG = 0, sB = 0, sA = 255;
    bool hasFill = false;
    unsigned fR = 0, fG = 0, fB = 0, fA = 255;
    float strokeWidthPt = 1.f;
    int drawMode = 0;              // FPDF_FILLMODE_*
    bool stroked = false;          // PDFium 权威 stroke 标志
};

// 待删除对象记录(句柄删除, 容器区分)
struct RemoveRec {
    FPDF_PAGEOBJECT obj;
    FPDF_PAGEOBJECT form;   // null = 顶层
};

// ------------------------------------------------ 子路径提取
// BEZIERTO: PDFium 中立方贝塞尔=3 连续 BEZIERTO 段(cp1,cp2,ep), 每段一点
void extractSubPaths(FPDF_PAGEOBJECT path, const Mat& total, std::vector<SubPath>& out) {
    int segCount = FPDFPath_CountSegments(path);
    if (segCount <= 0) return;
    SubPath cur;
    bool hasCur = false;
    double curX = 0, curY = 0;      // 当前点(页面空间)
    int i = 0;
    while (i < segCount) {
        FPDF_PATHSEGMENT seg = FPDFPath_GetPathSegment(path, i);
        if (!seg) { i++; continue; }
        int type = FPDFPathSegment_GetType(seg);
        float x = 0, y = 0;
        FPDFPathSegment_GetPoint(seg, &x, &y);
        double px, py;
        total.apply((double)x, (double)y, px, py);
        bool closeFlag = FPDFPathSegment_GetClose(seg) != 0;
        if (type == FPDF_SEGMENT_MOVETO) {
            if (hasCur) {
                out.push_back(std::move(cur));
                cur = SubPath();
            }
            cur.xs.push_back(px); cur.ys.push_back(py);
            cur.closed = closeFlag;
            hasCur = true;
            curX = px; curY = py;
            i++;
        } else if (type == FPDF_SEGMENT_LINETO) {
            if (!hasCur) {  // 容错: 无 MOVETO 前的 LINETO 自起子路径
                cur = SubPath();
                cur.xs.push_back(px); cur.ys.push_back(py);
                hasCur = true;
            } else {
                cur.xs.push_back(px); cur.ys.push_back(py);
            }
            if (closeFlag) cur.closed = true;
            curX = px; curY = py;
            i++;
        } else if (type == FPDF_SEGMENT_BEZIERTO) {
            // 收集 3 连 BEZIERTO: cp1(cp 已读), cp2, ep
            float x2 = 0, y2 = 0, x3 = 0, y3 = 0;
            bool triple = false;
            if (i + 2 < segCount) {
                FPDF_PATHSEGMENT s2 = FPDFPath_GetPathSegment(path, i + 1);
                FPDF_PATHSEGMENT s3 = FPDFPath_GetPathSegment(path, i + 2);
                if (s2 && s3 &&
                    FPDFPathSegment_GetType(s2) == FPDF_SEGMENT_BEZIERTO &&
                    FPDFPathSegment_GetType(s3) == FPDF_SEGMENT_BEZIERTO) {
                    FPDFPathSegment_GetPoint(s2, &x2, &y2);
                    FPDFPathSegment_GetPoint(s3, &x3, &y3);
                    triple = true;
                }
            }
            if (!triple) {
                // 容错: 单独 BEZIERTO 当 LINETO
                if (!hasCur) { cur = SubPath(); hasCur = true; }
                cur.xs.push_back(px); cur.ys.push_back(py);
                curX = px; curY = py;
                i++;
                continue;
            }
            double cp1x, cp1y, cp2x, cp2y, epx, epy;
            total.apply((double)x, (double)y, cp1x, cp1y);
            total.apply((double)x2, (double)y2, cp2x, cp2y);
            total.apply((double)x3, (double)y3, epx, epy);
            if (!hasCur) {  // 无 MOVETO: 以曲线起点起子路径
                cur = SubPath();
                cur.xs.push_back(curX); cur.ys.push_back(curY);
                hasCur = true;
                curX = px; curY = py;  // 近似
            }
            // 立方贝塞尔采样: t=k/8, k=1..7 + 端点(t=1)
            for (int k = 1; k <= 8; k++) {
                double t = (double)k / 8.0;
                double u = 1.0 - t;
                double bx = u*u*u*curX + 3*u*u*t*cp1x + 3*u*t*t*cp2x + t*t*t*epx;
                double by = u*u*u*curY + 3*u*u*t*cp1y + 3*u*t*t*cp2y + t*t*t*epy;
                cur.xs.push_back(bx); cur.ys.push_back(by);
            }
            curX = epx; curY = epy;
            // close 标志可能在第 3 段上
            {
                FPDF_PATHSEGMENT s3 = FPDFPath_GetPathSegment(path, i + 2);
                if (s3 && FPDFPathSegment_GetClose(s3)) cur.closed = true;
            }
            i += 3;
        } else {
            i++;  // UNKNOWN 跳过
        }
    }
    if (hasCur) out.push_back(std::move(cur));
}

// ------------------------------------------------ 矩形检测
// 4 锚点(允许 close 重复首点=5) + 轴对齐(排序后 x/y 各恰 2 值簇) → 矩形
bool detectRect(const SubPath& sp) {
    size_t n = sp.xs.size();
    const double eps = 1e-3;  // pt 容差
    if (n >= 2 && std::abs(sp.xs[0] - sp.xs[n-1]) < eps &&
        std::abs(sp.ys[0] - sp.ys[n-1]) < eps)
        n--;  // 去掉闭合重复首点
    if (n != 4) return false;
    double sx[4], sy[4];
    for (size_t i = 0; i < 4; i++) { sx[i] = sp.xs[i]; sy[i] = sp.ys[i]; }
    std::sort(sx, sx + 4);
    std::sort(sy, sy + 4);
    int nxc = 1, nyc = 1;
    for (int i = 1; i < 4; i++) {
        if (std::abs(sx[i] - sx[i-1]) > eps) nxc++;
        if (std::abs(sy[i] - sy[i-1]) > eps) nyc++;
    }
    return nxc == 2 && nyc == 2 && (sx[3] - sx[0]) > eps && (sy[3] - sy[0]) > eps;
}

// ------------------------------------------------ 样式提取
bool extractStyle(FPDF_PAGEOBJECT obj, StyleInfo& st) {
    unsigned r, g, b, a;
    if (FPDFPageObj_GetStrokeColor(obj, &r, &g, &b, &a)) {
        st.hasStroke = (a > 0);
        st.sR = r; st.sG = g; st.sB = b; st.sA = a;
    }
    if (FPDFPageObj_GetFillColor(obj, &r, &g, &b, &a)) {
        st.hasFill = (a > 0);
        st.fR = r; st.fG = g; st.fB = b; st.fA = a;
    }
    FPDFPageObj_GetStrokeWidth(obj, &st.strokeWidthPt);
    if (st.strokeWidthPt < 0) st.strokeWidthPt = 1.f;
    FPDF_BOOL stroked = 0;
    if (FPDFPath_GetDrawMode(obj, &st.drawMode, &stroked)) st.stroked = stroked != 0;
    return true;
}

// fcc 曲线生成: SubPath → FccCurve(归一化 y↓; 闭合重复首点去重)
void buildCurve(const SubPath& sp, pdffcc::FccCurve& c, double wPt, double hPt) {
    c.xs.clear(); c.ys.clear(); c.ps.clear();
    size_t n = sp.xs.size();
    const double eps = 1e-6 * (wPt + hPt);
    bool dupClose = n >= 2 && std::abs(sp.xs[0] - sp.xs[n-1]) < eps &&
                    std::abs(sp.ys[0] - sp.ys[n-1]) < eps;
    if (dupClose && sp.closed) n--;  // 闭合由标志表达, 去重复锚点
    c.xs.reserve(n);
    for (size_t i = 0; i < n; i++) {
        double nx = sp.xs[i] / wPt;
        double ny = 1.0 - sp.ys[i] / hPt;
        c.xs.push_back((float)std::clamp(nx, 0.0, 1.0));
        c.ys.push_back((float)std::clamp(ny, 0.0, 1.0));
        c.ps.push_back(1.f);
    }
    c.isRect = detectRect(sp);
    c.open = !sp.closed;
}

} // namespace

// ------------------------------------------------ 主提取流程
bool extractPdfPage(const std::string& pdfPath, int pageIndex,
                    pdffcc::FccProject& outProj,
                    const ExtractOptions& opt, ExtractStats* outStats) {
    ExtractStats stats;
    std::lock_guard<std::mutex> lk(*s_lock);
    ensurePdfiumInit();
    // 读文件
    FILE* f = nullptr;
    std::wstring wpath;
#ifdef _WIN32
    wpath.resize((size_t)MultiByteToWideChar(CP_UTF8, 0, pdfPath.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, pdfPath.c_str(), -1, wpath.data(), (int)wpath.size() + 1);
    f = _wfopen(wpath.c_str(), L"rb");
#else
    f = fopen(pdfPath.c_str(), "rb");
#endif
    if (!f) return false;
    std::vector<uint8_t> pdfBytes;
    {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) pdfBytes.insert(pdfBytes.end(), buf, buf + n);
        fclose(f);
    }
    if (pdfBytes.empty()) return false;

    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdfBytes.data(), (int)pdfBytes.size(), nullptr);
    if (!doc) return false;
    bool ok = false;
    do {
        int pageCount = FPDF_GetPageCount(doc);
        if (pageIndex < 0 || pageIndex >= pageCount) break;
        FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
        if (!page) break;
        const double wPt = FPDF_GetPageWidth(page);
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt <= 0 || hPt <= 0) { FPDF_ClosePage(page); break; }
        int cw = (int)(wPt * opt.dpi / 72.0 + 0.5);
        int ch = (int)(hPt * opt.dpi / 72.0 + 0.5);
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        if (cw > opt.maxPixels) cw = opt.maxPixels;
        if (ch > opt.maxPixels) ch = opt.maxPixels;

        // ---- 遍历提取(顶层+FORM 递归) ----
        std::vector<pdffcc::FccCurve> fillCurves, strokeCurves;
        std::vector<RemoveRec> removes;
        // 递归 lambda: parent = 外层矩阵链
        struct Walker {
            std::vector<pdffcc::FccCurve>* fillC;
            std::vector<pdffcc::FccCurve>* strokeC;
            std::vector<RemoveRec>* rem;
            ExtractStats* st;
            double wPt, hPt;
            double dpi;
            void walk(FPDF_PAGEOBJECT obj, const Mat& parent, FPDF_PAGEOBJECT formOwner, int index) {
                int type = FPDFPageObj_GetType(obj);
                if (type == FPDF_PAGEOBJ_FORM) {
                    st->formObjects++;
                    FS_MATRIX fm;
                    Mat formM;
                    if (FPDFPageObj_GetMatrix(obj, &fm)) formM = Mat::fromFs(fm);
                    Mat child = parent.mul(formM);
                    int n = FPDFFormObj_CountObjects(obj);
                    for (int i = 0; i < n; i++) {
                        FPDF_PAGEOBJECT c = FPDFFormObj_GetObject(obj, (unsigned long)i);
                        if (c) walk(c, child, obj, i);
                    }
                    // FORM 自身不删除(内部对象逐个删)
                    return;
                }
                if (type != FPDF_PAGEOBJ_PATH) {
                    st->ignoredObjects++;
                    return;
                }
                // PATH: 提取
                st->pathsExtracted++;
                FS_MATRIX om;
                Mat objM;
                if (FPDFPageObj_GetMatrix(obj, &om)) objM = Mat::fromFs(om);
                Mat total = parent.mul(objM);
                StyleInfo stInfo;
                extractStyle(obj, stInfo);
                bool modeFill = stInfo.drawMode != FPDF_FILLMODE_NONE;
                bool doFill = modeFill && stInfo.hasFill;
                bool doStroke = stInfo.stroked && stInfo.hasStroke && stInfo.strokeWidthPt > 0.f;
                std::vector<SubPath> subs;
                extractSubPaths(obj, total, subs);
                for (const auto& sp : subs) {
                    if (sp.xs.size() < 2) continue;
                    if (sp.xs.size() < 3 && sp.closed) continue;  // 闭合需>=3
                    if (doFill && sp.xs.size() >= 3) {   // fill 隐式闭合也需>=3
                        pdffcc::FccCurve c;
                        buildCurve(sp, c, wPt, hPt);
                        c.open = false;  // fill 隐式闭合
                        if (c.isRect) st->rects++;
                        c.fill = 1;
                        c.c1[0] = (uint8_t)stInfo.fR; c.c1[1] = (uint8_t)stInfo.fG;
                        c.c1[2] = (uint8_t)stInfo.fB; c.c1[3] = (uint8_t)stInfo.fA;
                        c.c2[0] = c.c1[0]; c.c2[1] = c.c1[1];
                        c.c2[2] = c.c1[2]; c.c2[3] = c.c1[3];
                        c.line[0] = c.c1[0]; c.line[1] = c.c1[1];
                        c.line[2] = c.c1[2]; c.line[3] = c.c1[3];
                        fillC->push_back(std::move(c));
                        st->curvesFill++;
                    }
                    if (doStroke) {
                        pdffcc::FccCurve c;
                        buildCurve(sp, c, wPt, hPt);
                        c.fill = 0;
                        c.line[0] = (uint8_t)stInfo.sR; c.line[1] = (uint8_t)stInfo.sG;
                        c.line[2] = (uint8_t)stInfo.sB; c.line[3] = (uint8_t)stInfo.sA;
                        c.size = std::max(0.5f, (float)(stInfo.strokeWidthPt * dpi / 72.0));
                        strokeC->push_back(std::move(c));
                        st->curvesStroke++;
                    }
                }
                rem->push_back({obj, formOwner});
            }
        } walker{&fillCurves, &strokeCurves, &removes, &stats, wPt, hPt, opt.dpi};
        int topCount = FPDFPage_CountObjects(page);
        for (int i = 0; i < topCount; i++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
            if (obj) walker.walk(obj, Mat(), nullptr, i);
        }
        // 无任何可转换矢量 → 空曲线层也产出(背景+空层), 仍算成功
        // ---- 删除(句柄直接删: 先 FORM 内, 后顶层) ----
        {
            for (const auto& r : removes)
                if (r.form && FPDFFormObj_RemoveObject(r.form, r.obj)) stats.pathsRemoved++;
            for (const auto& r : removes)
                if (!r.form && FPDFPage_RemoveObject(page, r.obj)) stats.pathsRemoved++;
        }
        // ---- 重建内容流(背景剥离矢量) ----
        if (!FPDFPage_GenerateContent(page)) {
            FPDF_ClosePage(page);
            break;
        }
        // ---- 背景渲染 ----
        std::vector<uint8_t> bgRgba;
        if (opt.includeBackground) {
            FPDF_BITMAP bmp = FPDFBitmap_Create(cw, ch, 0);  // BGRx
            if (bmp) {
                FPDFBitmap_FillRect(bmp, 0, 0, cw, ch, 0xFFFFFFFF);  // 透明区衬白
                FPDF_RenderPageBitmap(bmp, page, 0, 0, cw, ch, 0, FPDF_ANNOT);
                const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                const int stride = FPDFBitmap_GetStride(bmp);
                bgRgba.resize((size_t)cw * ch * 4);
                if (src) {
                    for (int y = 0; y < ch; y++) {
                        const uint8_t* s = src + (size_t)y * stride;
                        uint8_t* d = bgRgba.data() + (size_t)y * cw * 4;
                        for (int x = 0; x < cw; x++) {
                            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
                            s += 4; d += 4;
                        }
                    }
                }
                FPDFBitmap_Destroy(bmp);
            }
        }
        // ---- 组装工程 ----
        outProj = pdffcc::FccProject();
        outProj.canvasW = cw;
        outProj.canvasH = ch;
        if (!bgRgba.empty()) {
            pdffcc::FccLayer bg;
            bg.name = "PDF 背景";
            bg.type = "normal";
            bg.rgba = std::move(bgRgba);
            outProj.layers.push_back(std::move(bg));
        }
        if (!fillCurves.empty()) {
            pdffcc::FccLayer l;
            l.name = "矢量填充";
            l.type = "curve";
            l.vectorMode = true;
            l.curves = std::move(fillCurves);
            outProj.layers.push_back(std::move(l));
        }
        if (!strokeCurves.empty()) {
            pdffcc::FccLayer l;
            l.name = "矢量描边";
            l.type = "curve";
            l.vectorMode = true;
            l.curves = std::move(strokeCurves);
            outProj.layers.push_back(std::move(l));
        }
        // 无层兜底: 空背景层(合法工程)
        if (outProj.layers.empty()) {
            pdffcc::FccLayer bg;
            bg.name = "PDF 背景";
            bg.type = "normal";
            bg.rgba.assign((size_t)cw * ch * 4, 255);
            outProj.layers.push_back(std::move(bg));
        }
        // metadata(写回闭环): 路径转正斜杠避免 JSON 转义
        {
            std::string p = pdfPath;
            for (auto& ch : p) if (ch == '\\') ch = '/';
            char mbuf[64];
            snprintf(mbuf, sizeof mbuf, "%.1f", opt.dpi);
            outProj.metadataJson = "{\"pdf_edit_source\":\"" + p +
                "\",\"pdf_page\":" + std::to_string(pageIndex) +
                ",\"pdf_dpi\":" + mbuf +
                ",\"pdf_canvas_pt_w\":" + std::to_string((int)(wPt + 0.5)) +
                ",\"pdf_canvas_pt_h\":" + std::to_string((int)(hPt + 0.5)) + "}";
        }
        FPDF_ClosePage(page);
        ok = true;
    } while (false);
    FPDF_CloseDocument(doc);
    if (outStats) *outStats = stats;
    return ok;
}

} // namespace pdfvec
