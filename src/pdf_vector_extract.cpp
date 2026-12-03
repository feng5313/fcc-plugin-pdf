// pdf_vector_extract.cpp — PDF→fcc 矢量转换实现
// PDFium 对象遍历(PATH/FORM 递归) → 贝塞尔锚点采样 → fcc 曲线(填充/描边双层)
// → 删除已提取对象 GenerateContent → 背景位图渲染(剥离矢量)
#include "pdf_vector_extract.h"
#include "pdf_vec_internal.h"
#include "pdf_text_extract.h"   // (#2947) 文本层提取
#include "pdf_pdfium_engine.h"  // (#2971) 并行渲染引擎
#include "pdf_paths.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <mutex>
#include <map>
#include <set>
#include <algorithm>
#include <functional>
#define NOMINMAX               // fpdfview.h → windows.h min/max 宏与 std::max 冲突
#include "fpdfview.h"
#include "fpdf_edit.h"
#include "fpdf_text.h"         // (#2947) FPDFText_LoadPage/ClosePage
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfvec {

// (#2971) PDFium 全局锁与懒初始化废除 — 全部 PDFium 调用经 pdfengine
// (N worker 并行 + doc/bytes 池复用; 见 pdf_pdfium_engine.h)。旧接口
// markPdfiumInited 保留空实现(插件生命周期符号兼容), pdfvecLock 删除
// (调用点已全改)。
void ensurePdfiumInit() { pdfengine::ensureEngine(); }
void markPdfiumInited() {}   // engine 拥有 FPDF_InitLibrary; 空操作
// (#2960) 缩略图单边像素上限(异常 maxDim 防内存爆)
constexpr int kThumbMaxPixels = 2048;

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
// bb(#2983-R6): 可选出参 {x0,y0,x1,y1}(页面 pt, y↑) = 路径墨迹包络 — 锚点+
// 贝塞尔控制点(曲线 ⊆ 四点凸包)并集; 调用方再叠加描边半宽=ink bbox。
void extractSubPaths(FPDF_PAGEOBJECT path, const Mat& total, std::vector<SubPath>& out,
                     double* bb) {
    int segCount = FPDFPath_CountSegments(path);
    if (segCount <= 0) return;
    auto bbAdd = [&](double x, double y) {
        if (!bb) return;
        if (x < bb[0]) bb[0] = x;
        if (y < bb[1]) bb[1] = y;
        if (x > bb[2]) bb[2] = x;
        if (y > bb[3]) bb[3] = y;
    };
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
            bbAdd(px, py);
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
            bbAdd(px, py);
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
                bbAdd(px, py);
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
            // (#2983-R6) 包络: 起点+两控制点+终点(曲线⊆凸包; 零 MOVETO 时
            // curX/curY=(0,0) = PDF 规范默认当前点)
            bbAdd(curX, curY);
            bbAdd(cp1x, cp1y);
            bbAdd(cp2x, cp2y);
            bbAdd(epx, epy);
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

// (#2971) loadPdfBytes 废除: 文档字节读取由 pdfengine 字节池统一(池 miss 才读盘)

// ------------------------------------------------ (#2944) 提取/写回共用内部接口
// FORM 是否只含 PATH(递归; 全 PATH → 整体可提取重建, 含其他类型 → 留背景)
static bool formOnlyPaths(FPDF_PAGEOBJECT form, int depth) {
    if (depth > 8) return false;   // 病态嵌套护栏
    int n = FPDFFormObj_CountObjects(form);
    if (n <= 0) return true;
    for (int i = 0; i < n; i++) {
        FPDF_PAGEOBJECT c = FPDFFormObj_GetObject(form, (unsigned long)i);
        if (!c) continue;
        int t = FPDFPageObj_GetType(c);
        if (t == FPDF_PAGEOBJ_FORM) {
            if (!formOnlyPaths(c, depth + 1)) return false;
        } else if (t != FPDF_PAGEOBJ_PATH) {
            return false;
        }
    }
    return true;
}

bool objExtractable(FPDF_PAGEOBJECT obj) {
    int t = FPDFPageObj_GetType(obj);
    if (t == FPDF_PAGEOBJ_PATH) return true;
    if (t == FPDF_PAGEOBJ_FORM) return formOnlyPaths(obj, 0);
    return false;
}

bool objIsImage(FPDF_PAGEOBJECT obj) {
    return FPDFPageObj_GetType(obj) == FPDF_PAGEOBJ_IMAGE;
}

// (#2944图像层) 宿主解码器(写回侧重建被编辑图像层的像素来源)
static HostDecodeFn s_hostDecode = nullptr;
void setHostDecoder(HostDecodeFn fn) { s_hostDecode = fn; }
HostDecodeFn hostDecoder() { return s_hostDecode; }

// (#2944图像层) 位图格式 → RGBA
static void bitmapToRgba(FPDF_BITMAP bmp, std::vector<uint8_t>& rgba, int& w, int& h) {
    w = FPDFBitmap_GetWidth(bmp);
    h = FPDFBitmap_GetHeight(bmp);
    if (w <= 0 || h <= 0) { rgba.clear(); return; }
    const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
    const int stride = FPDFBitmap_GetStride(bmp);
    const int fmt = FPDFBitmap_GetFormat(bmp);
    rgba.assign((size_t)w * h * 4, 0);
    if (!src) return;
    for (int y = 0; y < h; y++) {
        const uint8_t* s = src + (size_t)y * stride;
        uint8_t* d = rgba.data() + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            if (fmt == FPDFBitmap_Gray) {
                d[0] = d[1] = d[2] = s[x]; d[3] = 255;
            } else if (fmt == FPDFBitmap_BGR) {   // 3 字节/px(无alpha)
                const uint8_t* p = s + (size_t)x * 3;
                d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; d[3] = 255;
            } else {
                const uint8_t* p = s + (size_t)x * 4;
                d[0] = p[2]; d[1] = p[1]; d[2] = p[0];   // BGRA→RGBA
                d[3] = (fmt == FPDFBitmap_BGRA) ? p[3] : 255;
            }
            d += 4;
        }
    }
}

// (#2944图像层) 提取一个 IMAGE 对象: native 位图 + 矩阵 → bbox(画布像素, y↓)。
// GetBitmap 失败(如 SMask/滤镜特殊) → GetRenderedBitmap 回退(渲染终态含变换前
// 的位图内容); 再失败 → false(该对象留 middle, 写回原样保留)。
bool extractImageObj(FPDF_DOCUMENT doc, FPDF_PAGE page, FPDF_PAGEOBJECT obj,
                     double wPt, double hPt, int cw, int ch, double dpi,
                     int objIdx, bool underSlot, PageImage& out) {
    out = PageImage();
    out.objIdx = objIdx;
    out.under = underSlot;
    FPDF_BITMAP bmp = FPDFImageObj_GetBitmap(obj);
    if (bmp) bitmapToRgba(bmp, out.rgba, out.w, out.h);
    if (bmp) FPDFBitmap_Destroy(bmp);
    if (out.rgba.empty() || out.w <= 0) {
        bmp = FPDFImageObj_GetRenderedBitmap(doc, page, obj);
        if (bmp) bitmapToRgba(bmp, out.rgba, out.w, out.h);
        if (bmp) FPDFBitmap_Destroy(bmp);
    }
    if (out.rgba.empty() || out.w <= 0 || out.h <= 0) return false;
    FS_MATRIX m;
    if (!FPDFPageObj_GetMatrix(obj, &m)) { m.a = out.w; m.d = out.h; m.b = m.c = 0; m.e = m.f = 0; }
    out.mat[0] = m.a; out.mat[1] = m.b; out.mat[2] = m.c; out.mat[3] = m.d;
    out.mat[4] = m.e; out.mat[5] = m.f;
    // 单位方形 → 矩阵 → 页 pt 空间四角, 取 bbox
    double minX = 1e18, maxX = -1e18, minY = 1e18, maxY = -1e18;
    const double cs[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (auto& c : cs) {
        double x = m.a * c[0] + m.c * c[1] + m.e;
        double y = m.b * c[0] + m.d * c[1] + m.f;
        minX = std::min(minX, x); maxX = std::max(maxX, x);
        minY = std::min(minY, y); maxY = std::max(maxY, y);
    }
    const double pxPerPt = dpi / 72.0;
    out.bbPt[0] = minX; out.bbPt[1] = minY;   // (#2983-R6) pt 墨迹 bbox
    out.bbPt[2] = maxX; out.bbPt[3] = maxY;
    out.bboxX = minX * pxPerPt;
    out.bboxY = ch - maxY * pxPerPt;          // pt(y↑左下) → 画布像素(y↓左上)
    out.dispW = (maxX - minX) * pxPerPt;
    out.dispH = (maxY - minY) * pxPerPt;
    out.rot = std::atan2(m.b, m.a) * 180.0 / 3.14159265358979323846;
    // 基线 hash: 像素内容 + 矩阵量化(×1e4) — 编辑/移动可检
    uint64_t h = 0;
    const uint8_t* p = out.rgba.data();
    size_t n = out.rgba.size();
    size_t step = n > 65536 ? n / 65536 : 1;   // 大位图采样(稳定性优先)
    for (size_t i = 0; i < n; i += step) h = h * 131 + p[i];
    auto qf = [](double v) { return (int64_t)(v * 10000.0 + (v >= 0 ? 0.5 : -0.5)); };
    for (double v : out.mat) h = h * 131 + (uint64_t)qf(v);
    out.hash = h;
    return true;
}

// (#2944图像层) 写回页矩阵: 原矩阵叠加位移/缩放(绕 bbox 左上, 画布 px→pt)。
FS_MATRIX imageMatrixFromPlacement(const PageImage& base, double offX, double offY,
                                   double sxScale, double syScale, double pxPerPt) {
    // 画布位移(px) → pt 位移(y↓ → pt y↑取负); 缩放以 bbox 左上为锚:
    // M' = T(Δpt) · S(锚) · M
    double dxPt = (offX - base.bboxX) / pxPerPt;
    double dyPt = -(offY - base.bboxY) / pxPerPt;      // 画布 y↓, pt y↑
    // bbox 左上 pt 坐标(原矩阵空间): 由 base.mat 变换 (0,1)(单位方形左上? pt
    // y↑ 时左上=(0,1)) — 用四角 min/max 还原
    double minX = 1e18, maxY = -1e18;
    const double cs[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (auto& c : cs) {
        double x = base.mat[0] * c[0] + base.mat[2] * c[1] + base.mat[4];
        double y = base.mat[1] * c[0] + base.mat[3] * c[1] + base.mat[5];
        minX = std::min(minX, x); maxY = std::max(maxY, y);
    }
    // S_anchor ∘ M: 输出 pt 坐标绕 bbox 左上锚(minX,maxY)缩放(a,b,e 按 sxa; c,d,f 按 sya)
    const double ax = minX, ay = maxY;
    const double sxa = sxScale, sya = syScale;
    FS_MATRIX r;
    r.a = base.mat[0] * sxa; r.b = base.mat[1] * sxa;
    r.c = base.mat[2] * sya; r.d = base.mat[3] * sya;
    r.e = sxa * base.mat[4] + ax * (1.0 - sxa);
    r.f = sya * base.mat[5] + ay * (1.0 - sya);
    // 再叠加画布位移(→pt)
    r.e += dxPt; r.f += dyPt;
    return r;
}

// 提取单个顶层对象的全部曲线(保对象序; FORM 递归含矩阵链), 追加到 out。
// objBb(#2983-R6): 可选出参 {x0,y0,x1,y1}(页面 pt, y↑) = 该对象 ink 包络 =
// 全部子路径锚点+贝塞尔控制点包络 ± 描边半宽(stroke 墨迹外扩); 空对象不写。
void extractObjCurves(FPDF_PAGEOBJECT obj, double wPt, double hPt, double dpi,
                      std::vector<pdffcc::FccCurve>& out, ExtractStats* st,
                      double* objBb) {
    auto unionBb = [&](const double* src) {
        if (!objBb) return;
        if (src[2] < src[0] || src[3] < src[1]) return;   // 空(无点)
        if (objBb[2] < objBb[0] || objBb[3] < objBb[1]) {
            objBb[0] = src[0]; objBb[1] = src[1];
            objBb[2] = src[2]; objBb[3] = src[3];
        } else {
            if (src[0] < objBb[0]) objBb[0] = src[0];
            if (src[1] < objBb[1]) objBb[1] = src[1];
            if (src[2] > objBb[2]) objBb[2] = src[2];
            if (src[3] > objBb[3]) objBb[3] = src[3];
        }
    };
    std::function<void(FPDF_PAGEOBJECT, const Mat&)> walk =
        [&](FPDF_PAGEOBJECT o, const Mat& parent) {
            int type = FPDFPageObj_GetType(o);
            if (type == FPDF_PAGEOBJ_FORM) {
                st->formObjects++;
                FS_MATRIX fm;
                Mat formM;
                if (FPDFPageObj_GetMatrix(o, &fm)) formM = Mat::fromFs(fm);
                Mat child = parent.mul(formM);
                // FORM 内曲线已展平到顶层坐标(写回整删重建, stream 不持久化)
                int n = FPDFFormObj_CountObjects(o);
                for (int i = 0; i < n; i++) {
                    FPDF_PAGEOBJECT c = FPDFFormObj_GetObject(o, (unsigned long)i);
                    if (c) walk(c, child);
                }
                return;
            }
            if (type != FPDF_PAGEOBJ_PATH) {
                st->ignoredObjects++;
                return;
            }
            st->pathsExtracted++;
            FS_MATRIX om;
            Mat objM;
            if (FPDFPageObj_GetMatrix(o, &om)) objM = Mat::fromFs(om);
            Mat total = parent.mul(objM);
            StyleInfo stInfo;
            extractStyle(o, stInfo);
            bool modeFill = stInfo.drawMode != FPDF_FILLMODE_NONE;
            bool doFill = modeFill && stInfo.hasFill;
            bool doStroke = stInfo.stroked && stInfo.hasStroke && stInfo.strokeWidthPt > 0.f;
            std::vector<SubPath> subs;
            // (#2983-R6) ±1e18 初始化(空判定 x1<x0; 用 0 初值会残留原点虚扩包络)
            double pathBb[4] = {1e18, 1e18, -1e18, -1e18};
            extractSubPaths(o, total, subs, pathBb);
            if (pathBb[2] >= pathBb[0] && pathBb[3] >= pathBb[1]) {
                // ink 包络: 路径包络 ± 描边半宽(stroke 外扩墨迹)
                if (doStroke) {
                    const double hw = stInfo.strokeWidthPt * 0.5;
                    pathBb[0] -= hw; pathBb[1] -= hw;
                    pathBb[2] += hw; pathBb[3] += hw;
                }
            } else {   // 无点: 归一为空标记
                pathBb[0] = 0; pathBb[1] = 0; pathBb[2] = -1; pathBb[3] = -1;
            }
            unionBb(pathBb);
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
                    out.push_back(std::move(c));
                    st->curvesFill++;
                }
                if (doStroke) {
                    pdffcc::FccCurve c;
                    buildCurve(sp, c, wPt, hPt);
                    c.fill = 0;
                    c.line[0] = (uint8_t)stInfo.sR; c.line[1] = (uint8_t)stInfo.sG;
                    c.line[2] = (uint8_t)stInfo.sB; c.line[3] = (uint8_t)stInfo.sA;
                    c.size = std::max(0.5f, (float)(stInfo.strokeWidthPt * dpi / 72.0));
                    out.push_back(std::move(c));
                    st->curvesStroke++;
                }
            }
        };
    if (objBb) { objBb[0] = 0; objBb[1] = 0; objBb[2] = -1; objBb[3] = -1; }
    walk(obj, Mat());
}

// 惰性背景渲染(#2952 单一显示谓词状态机): engine 常驻 doc(#2971)。
// rmObjs=nullptr && removeAllText=false → 完整整页渲染(不改 doc, 与看图 decode
// 完全同源, Clean 复用); rmObjs → 仅删指定顶层 TEXT 对象(文本编辑会话逐项去
// 文字); removeAllText → 删全部(Destructive: 改 doc 页字典 → 用后即弃)。
bool renderPageBackgroundOnly(const std::string& pdfPath, int pageIndex,
                               double dpi, PageBg& out, bool removeAllText,
                               const std::vector<int>* rmObjs) {
    pdfengine::statAddBg();
    out = PageBg();
    const bool destructive = (rmObjs != nullptr) || removeAllText;
    return pdfengine::runWithDoc(
        pdfPath, destructive ? pdfengine::DocUse::Destructive : pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
    pdfengine::statAddPageLoad();
    if (!page) return false;
    bool ok = false;
    do {
        const double wPt = FPDF_GetPageWidth(page);
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt <= 0 || hPt <= 0) break;
        int cw = (int)(wPt * dpi / 72.0 + 0.5);
        int ch = (int)(hPt * dpi / 72.0 + 0.5);
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        int n = FPDFPage_CountObjects(page);
        // 先收集再删除(边删边取会因列表左移跳过对象); rmObjs=顶层对象序(与文本
        // 提取 objIndex 同源: 同一私有 doc 载入次序一致)
        std::vector<FPDF_PAGEOBJECT> toRemove;
        for (int i = 0; i < n; i++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
            if (!obj) continue;
            if (rmObjs) {
                // (#2952 D3/R4) 按顶层序删**任意类型**对象(文本/矢量/图像):
                // 对象层可见性/删除/编辑统一走背景删除集(真图层语义); 序号与
                // 提取侧 objIndex 同源(同一文件同一私 doc 载入顺序)
                bool want = false;
                for (int idx : *rmObjs)
                    if (idx == i) { want = true; break; }
                if (!want) continue;
            } else {
                if (FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_TEXT) continue;
                if (!removeAllText) continue;
            }
            toRemove.push_back(obj);
        }
        int removed = 0;
        for (FPDF_PAGEOBJECT o : toRemove)
            if (FPDFPage_RemoveObject(page, o)) removed++;
        if (removed > 0 && !FPDFPage_GenerateContent(page)) break;
        FPDF_BITMAP bmp = FPDFBitmap_Create(cw, ch, 0);  // BGRx 无 alpha(与看图 decode 同源)
        if (!bmp) break;
        // 白底不透明: 背景层必须**覆盖**底图(透明空白会让底图原文/场景透出来=重影,
        // 且 premul RT 空白回读成黑=画面发暗 #2952 ghost 实测 墨迹201%/空白 148↔201)
        FPDFBitmap_FillRect(bmp, 0, 0, cw, ch, 0xFFFFFFFF);
        FPDF_RenderPageBitmap(bmp, page, 0, 0, cw, ch, 0, FPDF_ANNOT);
        pdfengine::statAddPageRender();
        const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
        const int stride = FPDFBitmap_GetStride(bmp);
        out.w = cw; out.h = ch; out.wPt = wPt; out.hPt = hPt;
        out.rgba.resize((size_t)cw * ch * 4);
        if (src) {
            for (int y = 0; y < ch; y++) {
                const uint8_t* s = src + (size_t)y * stride;
                uint8_t* d = out.rgba.data() + (size_t)y * cw * 4;
                for (int x = 0; x < cw; x++) {
                    d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
                    s += 4; d += 4;
                }
            }
        }
        FPDFBitmap_Destroy(bmp);
        ok = true;
    } while (false);
    FPDF_ClosePage(page);
    return ok;
        });   // runWithDoc lambda end
}

// (#2966 分层stratum渲染): keep=保留顶层对象序集合, 删其余全部对象 → 透明底
// BGRA 渲染。见 pdf_vec_internal.h 接口注释(协议语义/画布口径/失败条件)。
// keep 空集=删全部对象 → 全透明 PNG(合法; 宿主"该层无未偏离对象"语义)。
// (#2983-R6) 提速: 删除仅改页对象内存列表(**不 GenerateContent**, zorder 单测
// T4 实证: PDFium 渲染走内存列表, 无 GC 与有 GC 逐像素一致) + FPDF_ClosePage
// 即弃内存态(T5 实证: 重 LoadPage 恢复完整对象集, SaveAsCopy 不持久化) →
// doc 页字典/内容流零修改 → DocUse::Clean: engine 常驻 doc 池复用, 免每请求
// 全档解析(#bs 逐请求原为 Destructive=每次 LoadMemDocument; bytes 池常驻只免
// 磁盘 IO, 解析 CPU 仍在 — N 层 strata N 次全档解析 → 现解析 1 次 + N 次页级
// 载入/删渲)。写回侧自持 Destructive 路径不受影响。
bool renderPageStratum(const std::string& pdfPath, int pageIndex,
                       const std::vector<int>& keepObjs, int canvasW, int canvasH,
                       double dpi, PageBg& out) {
    pdfengine::statAddStratum();
    out = PageBg();
    return pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
    pdfengine::statAddPageLoad();
    if (!page) return false;
    bool ok = false;
    do {
        const double wPt = FPDF_GetPageWidth(page);
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt <= 0 || hPt <= 0) break;
        int pw = (int)(wPt * dpi / 72.0 + 0.5);
        int ph = (int)(hPt * dpi / 72.0 + 0.5);
        if (pw < 1) pw = 1;
        if (ph < 1) ph = 1;
        const int cw = (canvasW > 0) ? canvasW : pw;
        const int ch = (canvasH > 0) ? canvasH : ph;
        if (cw < 1 || ch < 1) break;
        const int n = FPDFPage_CountObjects(page);
        // keep 序号全须落在 [0,n)(与提取侧 objIndex 同源; 越界=协议错误, 不产
        // 半成品)。空 keep + n=0 → 空页全透明(合法)
        std::vector<char> keepHit(n > 0 ? n : 0, 0);
        bool keepValid = true;
        for (int idx : keepObjs) {
            if (idx < 0 || idx >= n) { keepValid = false; break; }
            keepHit[idx] = 1;
        }
        if (!keepValid) break;
        // 删除补集(先收集再删: 边删边取会因列表左移跳过对象)。任一删除失败 →
        // 残留对象污染层纯度("只含 keep 对象"保证失效) → 整体失败。
        // (#2983-R6) 删除仅内存态: 不 GenerateContent(渲染走内存对象列表,
        // zorder T4 实证逐像素一致), ClosePage 即弃 → doc 保持 Clean 可池复用
        std::vector<FPDF_PAGEOBJECT> toRemove;
        for (int i = 0; i < n; i++) {
            if (keepHit[i]) continue;
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
            if (obj) toRemove.push_back(obj);
        }
        bool removed = true;
        for (FPDF_PAGEOBJECT o : toRemove)
            if (!FPDFPage_RemoveObject(page, o)) { removed = false; break; }
        if (!removed) {
            fprintf(stderr, "[pdf-stratum] 对象删除失败: p%d remove=%zu/%d\n",
                    pageIndex, toRemove.size(), n);
            break;
        }
        FPDF_BITMAP bmp = FPDFBitmap_Create(cw, ch, 1);   // BGRA(带alpha)
        if (!bmp) break;
        // 透明底: FillRect 全 0(未覆盖处 alpha=0; Create 缓冲不初始化, 必须显式
        // 清零 — extractPageFromDoc 背景层同口径)。#bg 的白底是背景层语义,
        // stratum 叠加语义要求 alpha=0 处透出下层, 不得衬白。
        FPDFBitmap_FillRect(bmp, 0, 0, cw, ch, 0x00000000);
        // flags=0 不渲染注解(见接口注释)
        FPDF_RenderPageBitmap(bmp, page, 0, 0, cw, ch, 0, 0);
        pdfengine::statAddPageRender();
        bitmapToRgba(bmp, out.rgba, out.w, out.h);   // BGRA→RGBA 保 alpha 通道
        FPDFBitmap_Destroy(bmp);
        if (out.rgba.empty()) break;
        out.wPt = wPt;
        out.hPt = hPt;
        ok = true;
    } while (false);
    FPDF_ClosePage(page);
    return ok;
        });   // runWithDoc lambda end
}

namespace {

// ------------------------------------------------ 单页提取产物
// (#2967 逐对象分层) 一对象 = 一层: 层栈顺序恒 = 顶层 objIndex 升序(聚合 under/over
// 槽废除, 根治聚合层 z 穿插)。
struct PageExtract {
    int cw = 0, ch = 0;              // 画布像素(dpi 换算)
    double wPt = 0, hPt = 0;         // 页 pt 尺寸(曲线归一化基准; 写回还原用)
    struct VecObj {
        int objIdx = 0;                        // 顶层对象序(层锚 fcc_objidx / stratum #bs)
        uint64_t hash = 0;                     // 该对象曲线量化 hash(写回配对, objSigs 逐项)
        std::vector<pdffcc::FccCurve> curves;  // 该对象全部曲线(PATH 段/FORM 递归)
        double bb[4] = {0, 0, -1, -1};         // (#2983-R6) ink bbox {x0,y0,x1,y1}(pt y↑; x1<x0=无墨)
    };
    std::vector<VecObj> vecObjs;               // objIndex 升序
    std::vector<PageImage> images;             // objIndex 升序(#2944图像层)
    std::vector<pdftxt::ExtractedRun> textRuns;   // objIndex 升序(#2947; 一对象=一 run)
    std::vector<uint8_t> bgRgba;   // 残底位图(整页同源渲染, 透明底); 空=未渲染
    ExtractStats stats;
};

// doc 已载入 → 提取一页。renderBg=false: 只取曲线(不删对象/不重建内容流/不渲背景)
bool extractPageFromDoc(FPDF_DOCUMENT doc, int pageIndex, const ExtractOptions& opt,
                        bool renderBg, PageExtract& pe) {
    pe = PageExtract();
    FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
    pdfengine::statAddPageLoad();
    if (!page) return false;
    bool ok = false;
    do {
        const double wPt = FPDF_GetPageWidth(page);
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt <= 0 || hPt <= 0) break;
        int cw = (int)(wPt * opt.dpi / 72.0 + 0.5);
        int ch = (int)(hPt * opt.dpi / 72.0 + 0.5);
        if (cw < 1) cw = 1;
        if (ch < 1) ch = 1;
        if (cw > opt.maxPixels) cw = opt.maxPixels;
        if (ch > opt.maxPixels) ch = opt.maxPixels;
        pe.cw = cw; pe.ch = ch; pe.wPt = wPt; pe.hPt = hPt;

        // ---- (#2967 逐对象分层) 顶层对象按 objIndex 升序逐个成层 ----
        // 可提取矢量对象(PATH/全 PATH FORM)→ 一个 curve 层(含其全部曲线); IMAGE 对象
        // → 独立像素层(#2944); 顶层 TEXT → 独立文本层(#2947, run 在遍历后统一提取)。
        // 聚合 under/over 槽废除: 层栈顺序恒 = objIndex 升序 → 宿主逐对象 stratum(#bs)
        // 与 z 严格一一对应。seenOther 仅剩图像 under 诊断位(不参与层序)。
        std::vector<FPDF_PAGEOBJECT> textObjs;    // (#2947) 顶层 TEXT 对象(成文本层)
        bool seenOther = false;
        const int topCount = FPDFPage_CountObjects(page);
        for (int i = 0; i < topCount; i++) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
            if (!obj) continue;
            if (objIsImage(obj)) {
                // 独立像素图层; 提取失败(特殊滤镜/SMask) → 留残底位图
                PageImage im;
                if (extractImageObj(doc, page, obj, wPt, hPt, cw, ch, opt.dpi, i,
                                    !seenOther, im)) {
                    pe.images.push_back(std::move(im));
                    pe.stats.imagesExtracted++;
                } else {
                    pe.stats.ignoredObjects++;
                }
                seenOther = true;
                continue;
            }
            if (FPDFPageObj_GetType(obj) == FPDF_PAGEOBJ_TEXT) {
                textObjs.push_back(obj);
                seenOther = true;
                continue;
            }
            if (!objExtractable(obj)) { seenOther = true; pe.stats.ignoredObjects++; continue; }
            PageExtract::VecObj vo;
            vo.objIdx = i;
            extractObjCurves(obj, wPt, hPt, opt.dpi, vo.curves, &pe.stats, vo.bb);
            vo.hash = pdffcc::fccCurvesQuantHash(vo.curves);   // 写回逐对象配对锚
            pe.vecObjs.push_back(std::move(vo));
        }
        // ---- (#2947文本层) 顶层 TEXT → run(⚠️ textpage 存活期内完成全部对象侧调用;
        // 且必须在任何 RemoveObject 之前 — objIndex/对象指针此刻有效) ----
        if (!textObjs.empty()) {
            std::set<FPDF_PAGEOBJECT> topText(textObjs.begin(), textObjs.end());
            FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
            if (tp) {
                pdftxt::PageText ptxt;
                pdftxt::TextExtractStats tst;
                pdftxt::extractLoadedPageText(page, tp, ptxt, &tst);
                for (const auto& r : ptxt.runs)
                    if (r.liveObj && topText.count(r.liveObj))
                        pe.textRuns.push_back(r);
                FPDFText_ClosePage(tp);
                // liveObj 仅本页存活期内有效; 建层只用水久数据, 清指针防误用
                // (写回侧从自己的 doc 载入重提 live runs)
                for (auto& r : pe.textRuns) r.liveObj = nullptr;
                // (#2967) objIndex 升序: 文本层按对象 z 序逐个产出(基线串确定性)
                std::sort(pe.textRuns.begin(), pe.textRuns.end(),
                          [](const pdftxt::ExtractedRun& a, const pdftxt::ExtractedRun& b) {
                              return a.objIndex < b.objIndex;
                          });
            }
        }
        // ---- 背景位图(#2951 同源架构①): 完整整页 PDFium 渲染(不删任何对象,
        // 与看图 decode 完全同源 → viewdiff≈0); 矢量/图像/文本对象数据照旧提取
        // 持久化, 宿主按"未编辑跳过渲染"(pdfObjSkipRender/textItemUnedited)
        // 不重复叠加, 编辑过的层才烘焙/渲染叠加。写回逻辑不变(层数据+签名照旧)。
        if (renderBg && opt.includeBackground) {
            FPDF_BITMAP bmp = FPDFBitmap_Create(cw, ch, 1);  // BGRA(带alpha)
            if (bmp) {
                FPDFBitmap_FillRect(bmp, 0, 0, cw, ch, 0x00000000);  // 透明底
                FPDF_RenderPageBitmap(bmp, page, 0, 0, cw, ch, 0, FPDF_ANNOT);
                pdfengine::statAddPageRender();
                const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                const int stride = FPDFBitmap_GetStride(bmp);
                pe.bgRgba.resize((size_t)cw * ch * 4);
                if (src) {
                    for (int y = 0; y < ch; y++) {
                        const uint8_t* s = src + (size_t)y * stride;
                        uint8_t* d = pe.bgRgba.data() + (size_t)y * cw * 4;
                        for (int x = 0; x < cw; x++) {
                            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
                            s += 4; d += 4;
                        }
                    }
                }
                FPDFBitmap_Destroy(bmp);
            }
        }
        pe.stats.pagesExtracted++;
        ok = true;
    } while (false);
    FPDF_ClosePage(page);
    return ok;
}

// 页产物 → 工程图层。(#2968 同类连续分段合并, 根治 #15115 页内图层过多) 残底槽层
// 先产(=页组最底, 宿主 #15112 归位同语义), 其余把该页**可成层**顶层对象(vecObjs/
// images/textRuns, 各自 objIndex 升序)归并为一条 z 序列, 按 z 序连续同类型分段产层:
//   IMAGE          → 逐对象一层(像素层不合并: 宿主逐图像一张原生位图纹理);
//   连续 CURVE 段  → 一个 curve 层: curves=各对象曲线按 objIndex 序拼接,
//                    fcc_objidx=组内全部对象序 csv, fcc_objsegs="objIdx:曲线数|..."
//                    (写回按段切出各对象曲线子集配 hash, 未改对象原地保留);
//   连续 TEXT 段   → 一个 text 层: textboxes=各对象 run 汇总(run 溯源 srcRuns.
//                    objIndex 逐 run 保留), fcc_objidx=组内全部对象序 csv;
//   被 IMAGE/异类打断另起一组 → 组间顺序=组首 objIdx 升序, 组内对象相对 z 由
//   PDFium stratum(#bs keep=组全部对象)与曲线拼接序保序; 中间夹的不可成层对象
//   不产层(留残底, 与逐对象版 #2967 同口径)。
// (#2983-R6) 不相交重排合并 pass(下方实现): 连续分段之后再加一趟跨夹层并组 —
// 同类型(CURVE/TEXT)项与"最后一个同类型组"之间夹的全部异类组对象 ink bbox
// (pt+~2pt 安全边距; ink bbox=曲线锚点+贝塞尔控制点包络±描边半宽/run 字符盒
// 并集/图像矩阵四角)与被拉项及前组全部对象均无交时, 把该项上拉并入(仅交换
// 不相交集合的块序; 同类型相对 z 序保持) → 更多图层自动合并(如 V-T-V → V组+T组,
// 层数/strata 请求数下降), 合成逐像素等价(zorder+extract 单测 hash 实证)。
// 名 "P{n} 矢量|文本|图像<i>"(i=objIndex+1; 段多对象带范围 "<first+1>-<last+1>")。
// (#2944图像层) 图像层 = 原生位图(w/h) + 该页画布 px 摆放(offX/offY/scale)+
// 自有标记(基线 hash/bbox/原矩阵); 混合尺寸页的摆放由调用方换算到工程画布基准。
void appendPageLayers(pdffcc::FccProject& proj, PageExtract& pe, int pageIdx,
                      const ExtractOptions& opt) {
    std::string pfx = "P" + std::to_string(pageIdx + 1) + " ";
    if (!pe.bgRgba.empty()) {
        pdffcc::FccLayer bg;
        bg.name = pfx + "PDF 背景";
        bg.type = "normal";
        bg.page = pageIdx;
        bg.rgba = std::move(pe.bgRgba);
        proj.layers.push_back(std::move(bg));
    }
    auto makeImageLayer = [&](const PageImage& im) {
        pdffcc::FccLayer l;
        l.name = pfx + "图像" + std::to_string(im.objIdx + 1);
        l.type = "normal";
        l.page = pageIdx;
        l.image = true;
        l.rgba = im.rgba;      // 原生位图 RGBA(不缩放到画布, 保分辨率)
        l.w = im.w; l.h = im.h;
        l.offX = std::floor(im.bboxX);   // 基线页签名口径=int floor(x/y 持久化精度)
        l.offY = std::floor(im.bboxY);
        l.scaleX = im.w > 0 ? im.dispW / (double)im.w : 1.0;
        l.scaleY = im.h > 0 ? im.dispH / (double)im.h : 1.0;
        l.rotation = im.rot;
        char buf[192];
        l.imgHash = pdffcc::sigToHex(im.hash);
        l.imgBaseOffX = l.offX; l.imgBaseOffY = l.offY;
        l.imgBaseScaleX = l.scaleX; l.imgBaseScaleY = l.scaleY;
        snprintf(buf, sizeof buf, "%.6f,%.6f,%.6f,%.6f,%.6f,%.6f",
                 im.mat[0], im.mat[1], im.mat[2], im.mat[3], im.mat[4], im.mat[5]);
        l.imgMat = buf;
        l.objIdx.push_back(im.objIdx);   // (#2952 D3/R4) 图像层单对象锚
        return l;
    };
    // (#2968) 可成层对象序列(kind: 0=CURVE 1=IMAGE 2=TEXT; src=源数组下标),
    // 三源各自 objIndex 升序(对象类型互斥 → 序号不撞) → 归并保持全局 objIndex 升序
    struct SeqItem { int kind; int objIdx; int src; };
    std::vector<SeqItem> seq;
    {
        size_t vi = 0, ii = 0, ti = 0;
        while (vi < pe.vecObjs.size() || ii < pe.images.size() || ti < pe.textRuns.size()) {
            const int vo = vi < pe.vecObjs.size() ? pe.vecObjs[vi].objIdx : INT_MAX;
            const int im = ii < pe.images.size() ? pe.images[ii].objIdx : INT_MAX;
            const int tx = ti < pe.textRuns.size() ? pe.textRuns[ti].objIndex : INT_MAX;
            if (vo < im && vo < tx) { seq.push_back({0, vo, (int)vi}); vi++; }
            else if (im < tx)       { seq.push_back({1, im, (int)ii}); ii++; }
            else {   // TEXT: 同对象多 run 归一项(src=首 run 下标, 消费时按 objIndex 推进)
                seq.push_back({2, tx, (int)ti});
                while (ti < pe.textRuns.size() && pe.textRuns[ti].objIndex == tx) ti++;
            }
        }
    }
    // ---- (#2983-R6) 不相交重排合并 pass: 逐项 ink bbox(pt, y↑) ----
    // CURVE=对象曲线包络(vecObj.bb, 已含描边半宽); TEXT=该对象全部 run 字符盒
    // 并集(l/r/b/t); IMAGE=矩阵四角(bbPt)。无墨(x1<=x0 且 y1<=y0)=恒不相交
    // (零像素层可自由跨序)。TEXT 项游标按 objIndex 升序单调推进(与产层 ri 独立)。
    struct ItemBox { double x0 = 0, y0 = 0, x1 = 0, y1 = 0; bool valid = false; };
    std::vector<ItemBox> boxes(seq.size());
    {
        size_t bi = 0;   // textRuns 游标(seq 序=objIndex 升序)
        for (size_t k = 0; k < seq.size(); k++) {
            const SeqItem& it = seq[k];
            ItemBox b;
            const double* src = nullptr;
            if (it.kind == 0) src = pe.vecObjs[it.src].bb;
            else if (it.kind == 1) src = pe.images[it.src].bbPt;
            if (src) {
                if (src[2] > src[0] || src[3] > src[1]) {
                    b.x0 = src[0]; b.y0 = src[1]; b.x1 = src[2]; b.y1 = src[3];
                    b.valid = true;
                }
            } else {   // TEXT: 该对象全部 run 字符盒并集
                while (bi < pe.textRuns.size() && pe.textRuns[bi].objIndex < it.objIdx) bi++;
                bool first = true;
                while (bi < pe.textRuns.size() && pe.textRuns[bi].objIndex == it.objIdx) {
                    const pdftxt::ExtractedRun& r = pe.textRuns[bi++];
                    if (r.r <= r.l && r.t <= r.b) continue;   // 无字符 run
                    if (first) { b.x0 = r.l; b.y0 = r.b; b.x1 = r.r; b.y1 = r.t; first = false; }
                    else {
                        if (r.l < b.x0) b.x0 = r.l;
                        if (r.b < b.y0) b.y0 = r.b;
                        if (r.r > b.x1) b.x1 = r.r;
                        if (r.t > b.y1) b.y1 = r.t;
                    }
                }
                b.valid = !first;
            }
            boxes[k] = b;
        }
    }
    // ---- (#2983-R6) 不相交重排合并 pass: 贪心组序列(底→顶产层序) ----
    // 同类型(CURVE/TEXT)项跨异类夹层上拉并组: 仅当**全部夹层组的每个对象**与
    // "被拉项"及"前同类型组的每个对象"bbox 均无交(含 ~2pt 安全边距)才允许 —
    // 倒置对=夹层对象×被拉项, 墨迹无交 ⇒ 交换不相交集合的块序合成逐像素等价;
    // "与前组每对象无交"为风主规格的保守加固(非最小必要: 夹层须游离于前后同
    // 类型层全部对象墨迹之外; 按对象而非并集 hull 判定, 否则 V-T-V 三明治的
    // hull 恒含夹层 → 完全无法合并)。IMAGE 逐对象单组(不合并, 可被跨)。组项序
    // =同类型项原始相对次序(z 序保持=合并 stratum/曲线拼接/run 汇总序不变);
    // 同类型组集=该类型子序列的连续区间划分(项只并"最后一个同类型组")⇒
    // textRuns 游标单调成立。无墨对象(空曲线/无字符)恒可跨(零像素)。
    struct Grp {
        int kind = 0;
        std::vector<int> items;                 // seq 下标(项序=objIndex 升序)
        ItemBox box;                            // 组 ink bbox 并集(诊断/概览用)
    };
    std::vector<Grp> grps;
    {
        constexpr double kMergeMarginPt = 2.0;  // (#2983-R6) 安全边距 ~2pt
        auto inter = [](const ItemBox& a, const ItemBox& b, double m) {
            if (!a.valid || !b.valid) return false;   // 无墨=恒不相交
            return a.x0 - m < b.x1 && b.x0 - m < a.x1 &&
                   a.y0 - m < b.y1 && b.y0 - m < a.y1;
        };
        for (size_t k = 0; k < seq.size(); k++) {
            const SeqItem& it = seq[k];
            const ItemBox& bx = boxes[k];
            if (it.kind != 1) {   // CURVE/TEXT: 尝试并入最后一个同类型组
                int g = -1;
                for (int j = (int)grps.size() - 1; j >= 0; j--)
                    if (grps[j].kind == it.kind) { g = j; break; }
                if (g >= 0) {
                    bool ok = true;
                    const Grp& mg = grps[g];
                    for (size_t j = (size_t)g + 1; j < grps.size() && ok; j++) {
                        for (int mi : grps[j].items) {
                            const ItemBox& mb = boxes[mi];
                            if (inter(mb, bx, kMergeMarginPt)) { ok = false; break; }
                            for (int gi : mg.items)
                                if (inter(mb, boxes[gi], kMergeMarginPt)) { ok = false; break; }
                            if (!ok) break;
                        }
                    }
                    if (ok) {   // 上拉并入(夹层组保持相对序, 落合并组之后)
                        grps[g].items.push_back((int)k);
                        if (bx.valid) {
                            if (!grps[g].box.valid) grps[g].box = bx;
                            else {
                                if (bx.x0 < grps[g].box.x0) grps[g].box.x0 = bx.x0;
                                if (bx.y0 < grps[g].box.y0) grps[g].box.y0 = bx.y0;
                                if (bx.x1 > grps[g].box.x1) grps[g].box.x1 = bx.x1;
                                if (bx.y1 > grps[g].box.y1) grps[g].box.y1 = bx.y1;
                            }
                        }
                        continue;
                    }
                }
            }
            Grp ng;
            ng.kind = it.kind;
            ng.items.push_back((int)k);
            ng.box = bx;
            grps.push_back(std::move(ng));
        }
    }
    // 段名序号: 单对象 "<objIdx+1>"; 段多对象 "<first+1>-<last+1>"(范围含不可成层对象)
    auto rangeNo = [](int first, int last) -> std::string {
        return first == last ? std::to_string(first + 1)
                             : std::to_string(first + 1) + "-" + std::to_string(last + 1);
    };
    size_t ri = 0;   // textRuns 消费游标(组序=组内项序=objIndex 升序)
    for (const Grp& g : grps) {
        if (g.kind == 1) {   // IMAGE: 逐对象一层(#2944 像素层, 不参与合并)
            proj.layers.push_back(makeImageLayer(pe.images[seq[g.items[0]].src]));
            continue;
        }
        if (g.kind == 0) {   // CURVE 组 → 一个合并 curve 层
            pdffcc::FccLayer l;
            l.name = pfx + "矢量" + rangeNo(seq[g.items.front()].objIdx,
                                             seq[g.items.back()].objIdx);
            l.type = "curve";
            l.page = pageIdx;
            l.vectorMode = true;
            std::string segs;
            for (int k : g.items) {
                const PageExtract::VecObj& v = pe.vecObjs[seq[k].src];
                l.curves.insert(l.curves.end(), v.curves.begin(), v.curves.end());
                l.objIdx.push_back(v.objIdx);
                if (!segs.empty()) segs += "|";
                segs += std::to_string(v.objIdx) + ":" + std::to_string(v.curves.size());
            }
            l.objSegs = std::move(segs);   // (#2968) 写回逐对象分段配对依据
            proj.layers.push_back(std::move(l));
        } else {           // TEXT 组 → 一个合并文本层(各对象 run 汇总)
            std::vector<pdftxt::ExtractedRun> segRuns;
            pdffcc::FccLayer tl;
            tl.name = pfx + "文本" + rangeNo(seq[g.items.front()].objIdx,
                                              seq[g.items.back()].objIdx);
            tl.type = "text";
            tl.page = pageIdx;
            tl.w = pe.cw;
            tl.h = pe.ch;
            for (int k : g.items) {
                const int objIdx = seq[k].objIdx;
                while (ri < pe.textRuns.size() && pe.textRuns[ri].objIndex == objIdx)
                    segRuns.push_back(pe.textRuns[ri++]);
                tl.objIdx.push_back(objIdx);
            }
            // (#2995) 行级聚合批量产框(修逐字排版 PDF"每字一框"; 单成员段 = 原
            // 逐 run 行为, 多字符整对象不回退)
            std::vector<pdftxt::TextBox> tbs =
                pdftxt::runsToTextBoxes(segRuns, pe.wPt, pe.hPt, opt.dpi);
            if (!tbs.empty()) {   // 空段(无 run)不产层(防御, 理论不发生)
                tl.textboxes = pdftxt::encodeTextBoxesAttr(tbs);
                proj.layers.push_back(std::move(tl));
            }
        }
    }
}

// (#2967) objSigs 逐对象口径(与旧 under+over 拼接同串): 按 objIndex 升序拼接每个
// 可提取矢量对象的曲线量化 hash → 写回侧集合配对不变。
std::string objSigsJoined(const PageExtract& pe) {
    std::string s;
    for (const auto& v : pe.vecObjs)
        s += (s.empty() ? "" : ";") + pdffcc::sigToHex(v.hash);
    return s;
}

// (#2960) 单页写回基线串(口径与 extractPdfAllPages 逐页一致): obj/img 恒为该页
// 列表(可空), text 无 run 时空串; pageSig = 该页全部图层(摆放换算后)联合签名。
void collectPageBaselines(const PageExtract& pe, const pdffcc::FccProject& proj,
                          PageBaselines& out) {
    out = PageBaselines();
    out.objSigs = objSigsJoined(pe);
    for (const auto& l : proj.layers)
        if (l.image && !l.imgHash.empty())
            out.imgSigs += (out.imgSigs.empty() ? "" : ";") + l.imgHash;
    for (const auto& r : pe.textRuns)
        out.textSigs += (out.textSigs.empty() ? "" : ";") + pdffcc::sigToHex(r.hash);
    out.pageSig = pdffcc::fccPageSigFromLayers(proj.layers);
}

// (#2960) 混合尺寸页图像摆放(当前+基线)由该页画布 px 换算到工程画布 px
// (与 extractPdfAllPages 同一口径 → 页签名与写回侧重算逐位一致)
void scaleImagePlacementToCanvas(pdffcc::FccProject& proj, int pageCw, int pageCh) {
    if (proj.canvasW <= 0 || proj.canvasH <= 0 || pageCw <= 0 || pageCh <= 0) return;
    const double rx = (double)proj.canvasW / pageCw;
    const double ry = (double)proj.canvasH / pageCh;
    if (rx == 1.0 && ry == 1.0) return;
    for (auto& l : proj.layers) {
        if (!l.image) continue;
        l.offX = std::floor(l.offX * rx); l.offY = std::floor(l.offY * ry);
        l.scaleX *= rx; l.scaleY *= ry;
        l.imgBaseOffX = std::floor(l.imgBaseOffX * rx);
        l.imgBaseOffY = std::floor(l.imgBaseOffY * ry);
        l.imgBaseScaleX *= rx; l.imgBaseScaleY *= ry;
    }
}

// (#2960) 无对象页兜底: 白底背景层(合法工程/片段不得零图层)
void appendBlankBgLayer(pdffcc::FccProject& proj, int pageIdx) {
    pdffcc::FccLayer bg;
    bg.name = "P" + std::to_string(pageIdx + 1) + " PDF 背景";
    bg.type = "normal";
    bg.page = pageIdx;
    bg.rgba.assign((size_t)proj.canvasW * proj.canvasH * 4, 255);
    proj.layers.push_back(std::move(bg));
}

// (#2960) 已载入 doc → 逐页几何(不遍历对象; 无效尺寸页照录 w/h=0, 保证总页数完整)
void collectGeometriesFromDoc(FPDF_DOCUMENT doc, double dpi, int maxPixels,
                              std::vector<PageGeom>& out) {
    out.clear();
    const int n = FPDF_GetPageCount(doc);
    for (int p = 0; p < n; p++) {
        PageGeom g;
        g.page = p;
        FPDF_PAGE page = FPDF_LoadPage(doc, p);
        if (page) {
            g.wPt = FPDF_GetPageWidth(page);
            g.hPt = FPDF_GetPageHeight(page);
            FPDF_ClosePage(page);
        }
        if (g.wPt > 0 && g.hPt > 0) {
            int cw = (int)(g.wPt * dpi / 72.0 + 0.5);
            int ch = (int)(g.hPt * dpi / 72.0 + 0.5);
            if (cw < 1) cw = 1;
            if (ch < 1) ch = 1;
            if (maxPixels > 0) {
                if (cw > maxPixels) cw = maxPixels;
                if (ch > maxPixels) ch = maxPixels;
            }
            g.cw = cw; g.ch = ch;
        }
        out.push_back(g);
    }
}

// (#2960) pdf_pages 条目串([{"p","w","h","cw","ch"},...])
std::string pagesJsonFromGeoms(const std::vector<PageGeom>& geoms) {
    std::string json;
    for (const auto& g : geoms) {
        if (!json.empty()) json += ",";
        json += "{\"p\":" + std::to_string(g.page) +
            ",\"w\":" + std::to_string((int)(g.wPt + 0.5)) +
            ",\"h\":" + std::to_string((int)(g.hPt + 0.5)) +
            ",\"cw\":" + std::to_string(g.cw) +
            ",\"ch\":" + std::to_string(g.ch) + "}";
    }
    return json;
}

// 工程 metadata(写回闭环): 路径转正斜杠避免 JSON 转义; extraJson 为附加键串
// ("" = 单页工程旧键集; (#2944) 全页工程附 ",\"pdf_all_pages\":1,\"pdf_pages\":[...]")
std::string buildMetadata(const std::string& pdfPath, int page, double dpi,
                          double wPt, double hPt, const std::string& extraJson) {
    std::string p = pdfPath;
    for (auto& c : p) if (c == '\\') c = '/';
    char mbuf[64];
    snprintf(mbuf, sizeof mbuf, "%.1f", dpi);
    return "{\"fcc_edit_source\":\"" + p +
        "\",\"pdf_page\":" + std::to_string(page) +
        ",\"pdf_dpi\":" + mbuf +
        ",\"pdf_extract_rev\":" + std::to_string(pdftxt::kExtractRev) +
        ",\"pdf_canvas_pt_w\":" + std::to_string((int)(wPt + 0.5)) +
        ",\"pdf_canvas_pt_h\":" + std::to_string((int)(hPt + 0.5)) +
        extraJson + "}";
}

} // namespace

// ------------------------------------------------ 主提取流程(单页)
// (#2971) engine: Clean 复用常驻 doc(提取不删对象, 免每请求全档解析)
bool extractPdfPage(const std::string& pdfPath, int pageIndex,
                    pdffcc::FccProject& outProj,
                    const ExtractOptions& opt, ExtractStats* outStats) {
    PageExtract pe;
    const bool ok = pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
            // 无层兜底也须有效画布 → extractPageFromDoc 失败即整体失败
            return extractPageFromDoc(doc, pageIndex, opt, true, pe);
        });
    if (!ok) {
        fprintf(stderr, "[pdf-extract] 页提取失败: %s page=%d\n", pdfPath.c_str(), pageIndex);
        if (outStats) *outStats = pe.stats;
        return false;
    }
    outProj = pdffcc::FccProject();
    outProj.canvasW = pe.cw;
    outProj.canvasH = pe.ch;
    pdffcc::FccProject pageProj;
    appendPageLayers(pageProj, pe, pageIndex, opt);   // (#2968) 分段产层(含文本层)
    outProj.layers = std::move(pageProj.layers);
    // 无层兜底: 空背景层(合法工程)
    if (outProj.layers.empty()) {
        pdffcc::FccLayer bg;
        bg.name = "P" + std::to_string(pageIndex + 1) + " PDF 背景";
        bg.type = "normal";
        bg.page = pageIndex;
        bg.rgba.assign((size_t)outProj.canvasW * outProj.canvasH * 4, 255);
        outProj.layers.push_back(std::move(bg));
    }
    // (#2944 写回基线) 单页模式同键(页签名+captured 对象 hash+captured 图像 hash)
    std::string olist = objSigsJoined(pe);   // (#2967) 逐对象 objIndex 升序
    std::string ilist;   // (#2944图像层) 已成层图像对象 hash(未成层者不在基线=不动)
    for (const auto& l : outProj.layers)
        if (l.image && !l.imgHash.empty())
            ilist += (ilist.empty() ? "" : ";") + l.imgHash;
    outProj.metadataJson = buildMetadata(pdfPath, pageIndex, opt.dpi, pe.wPt, pe.hPt,
        ",\"pdf_page_sigs\":\"" + std::to_string(pageIndex) + ":" +
            pdffcc::sigToHex(pdffcc::fccPageSigFromLayers(outProj.layers)) + "\"" +
        ",\"pdf_obj_sigs\":\"" + std::to_string(pageIndex) + ":" + olist + "\"" +
        ",\"pdf_img_sigs\":\"" + std::to_string(pageIndex) + ":" + ilist + "\"");
    if (outStats) *outStats = pe.stats;
    return true;
}

// ------------------------------------------------ (#2944) 全页提取 → 单一编辑工程
// (#2971) engine: Clean 复用常驻 doc(提取不删对象)
bool extractPdfAllPages(const std::string& pdfPath, int entryPage,
                        pdffcc::FccProject& outProj,
                        const ExtractOptions& opt, ExtractStats* outStats) {
    const bool okAll = pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    int pageCount = FPDF_GetPageCount(doc);
    if (pageCount <= 0) return false;
    if (entryPage < 0 || entryPage >= pageCount) entryPage = 0;

    outProj = pdffcc::FccProject();
    ExtractStats total;
    std::string pagesJson;
    std::string pageSigs, objSigs, imgSigs;
    std::string textSigs;   // (#2944 写回基线) 页签名+captured 对象/图像 hash
    // (#2944图像层) 逐页画布 px(混合尺寸页摆放换算到工程画布基准用)
    std::vector<std::pair<int, int>> pageCanvas(pageCount, {0, 0});
    bool haveCanvas = false, haveGeom = false;
    int fbCw = 0, fbCh = 0;
    double entryWPt = 0, entryHPt = 0;
    for (int p = 0; p < pageCount; p++) {
        PageExtract pe;
        // 背景位图只给 entryPage(=画布尺寸页); 其余页惰性(编辑器显示时向插件请求)
        if (!extractPageFromDoc(doc, p, opt, p == entryPage, pe)) {
            total.pagesFailed++;
            continue;
        }
        total.pathsExtracted += pe.stats.pathsExtracted;
        total.pathsRemoved += pe.stats.pathsRemoved;
        total.curvesFill += pe.stats.curvesFill;
        total.curvesStroke += pe.stats.curvesStroke;
        total.rects += pe.stats.rects;
        total.formObjects += pe.stats.formObjects;
        total.ignoredObjects += pe.stats.ignoredObjects;
        total.imagesExtracted += pe.stats.imagesExtracted;
        total.pagesExtracted += pe.stats.pagesExtracted;
        pageCanvas[p] = {pe.cw, pe.ch};
        if (!haveGeom) {
            haveGeom = true; fbCw = pe.cw; fbCh = pe.ch; entryWPt = pe.wPt; entryHPt = pe.hPt;
        }
        if (p == entryPage) {
            haveCanvas = true;
            outProj.canvasW = pe.cw; outProj.canvasH = pe.ch;
            entryWPt = pe.wPt; entryHPt = pe.hPt;
        }
        pdffcc::FccProject pageProj;
        appendPageLayers(pageProj, pe, p, opt);   // (#2968) 分段产层(含文本层)
        std::string tlist;
        for (const auto& r : pe.textRuns)
            tlist += (tlist.empty() ? "" : ";") + pdffcc::sigToHex(r.hash);
        if (!tlist.empty())
            textSigs += (textSigs.empty() ? "" : ",") + std::to_string(p) + ":" + tlist;
        std::string olist = objSigsJoined(pe);   // (#2967) 逐对象 objIndex 升序
        objSigs += (objSigs.empty() ? "" : ",") + std::to_string(p) + ":" + olist;
        // (#2944图像层) 已成层图像对象 hash 基线(未成层的图像对象写回不动)
        std::string ilist;
        for (const auto& l : pageProj.layers)
            if (l.image && !l.imgHash.empty())
                ilist += (ilist.empty() ? "" : ";") + l.imgHash;
        imgSigs += (imgSigs.empty() ? "" : ",") + std::to_string(p) + ":" + ilist;
        outProj.layers.insert(outProj.layers.end(),
                              std::make_move_iterator(pageProj.layers.begin()),
                              std::make_move_iterator(pageProj.layers.end()));
        if (!pagesJson.empty()) pagesJson += ",";
        pagesJson += "{\"p\":" + std::to_string(p) +
            ",\"w\":" + std::to_string((int)(pe.wPt + 0.5)) +
            ",\"h\":" + std::to_string((int)(pe.hPt + 0.5)) +
            ",\"cw\":" + std::to_string(pe.cw) +
            ",\"ch\":" + std::to_string(pe.ch) + "}";
    }
    if (!haveGeom) return false;
    if (!haveCanvas) { outProj.canvasW = fbCw; outProj.canvasH = fbCh; }
    // (#2944图像层) 混合尺寸页: 图像摆放(当前+基线)由该页画布 px 换算到工程画布 px
    // (写回再按 pdf_pages cw/ch 换回页 px → pt 矩阵, 往返一致)
    if (outProj.canvasW > 0 && outProj.canvasH > 0) {
        for (auto& l : outProj.layers) {
            if (!l.image || l.page < 0 || l.page >= pageCount) continue;
            int cw = pageCanvas[l.page].first, ch = pageCanvas[l.page].second;
            if (cw <= 0 || ch <= 0) continue;
            const double rx = (double)outProj.canvasW / cw;
            const double ry = (double)outProj.canvasH / ch;
            if (rx == 1.0 && ry == 1.0) continue;
            l.offX = std::floor(l.offX * rx); l.offY = std::floor(l.offY * ry);
            l.scaleX *= rx; l.scaleY *= ry;
            l.imgBaseOffX = std::floor(l.imgBaseOffX * rx);
            l.imgBaseOffY = std::floor(l.imgBaseOffY * ry);
            l.imgBaseScaleX *= rx; l.imgBaseScaleY *= ry;
        }
    }
    // 无层兜底: 空背景层(合法工程, 画布=entryPage)
    if (outProj.layers.empty()) {
        pdffcc::FccLayer bg;
        bg.name = "P" + std::to_string(entryPage + 1) + " PDF 背景";
        bg.type = "normal";
        bg.page = entryPage;
        bg.rgba.assign((size_t)outProj.canvasW * outProj.canvasH * 4, 255);
        outProj.layers.push_back(std::move(bg));
    }
    // (#2944) 页签名基线: 按页分组(层序底→顶)在摆放换算/兜底之后统一计算,
    // 与写回侧 fccPageSigFromLayers(指针分组)逐位同口径 → 未编辑页整页跳过
    for (int p = 0; p < pageCount; p++) {
        std::vector<const pdffcc::FccLayer*> gl;
        for (const auto& l : outProj.layers)
            if (l.page == p) gl.push_back(&l);
        if (gl.empty()) continue;
        pageSigs += (pageSigs.empty() ? "" : ",") + std::to_string(p) + ":" +
                    pdffcc::sigToHex(pdffcc::fccPageSigFromLayers(gl));
    }
    outProj.metadataJson = buildMetadata(pdfPath, entryPage, opt.dpi, entryWPt, entryHPt,
        ",\"pdf_all_pages\":1,\"pdf_pages\":[" + pagesJson + "]" +
        ",\"pdf_page_sigs\":\"" + pageSigs + "\"" +
        ",\"pdf_obj_sigs\":\"" + objSigs + "\"" +
        ",\"pdf_img_sigs\":\"" + imgSigs + "\"" +
        ",\"pdf_text_sigs\":\"" + textSigs + "\"");
    if (outStats) *outStats = total;
    return true;
        });   // runWithDoc lambda end
    if (!okAll) return false;
    return true;
}

// ------------------------------------------------ (#2960) 懒加载: 逐页几何摘要
// (#2971) engine: Clean 复用常驻 doc
bool pdfPageGeometries(const std::string& pdfPath, double dpi, int maxPixels,
                       std::vector<PageGeom>& out) {
    out.clear();
    const bool ok = pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
            collectGeometriesFromDoc(doc, dpi, maxPixels, out);
            return !out.empty();
        });
    return ok;
}

// ------------------------------------------------ (#2960) 懒加载: 仅入口页提取
// (#2971) engine: Clean 复用常驻 doc(提取不删对象; 前置失败也给几何)
bool extractPdfLazy(const std::string& pdfPath, int entryPage,
                    pdffcc::FccProject& outProj,
                    const ExtractOptions& opt, ExtractStats* outStats) {
    PageExtract pe;
    std::vector<PageGeom> geoms;
    const bool ok = pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    const int pageCount = FPDF_GetPageCount(doc);
    if (pageCount <= 0) return false;
    if (entryPage < 0 || entryPage >= pageCount) entryPage = 0;

    if (!extractPageFromDoc(doc, entryPage, opt, true, pe)) {
        fprintf(stderr, "[pdf-lazy] 入口页提取失败: %s page=%d\n", pdfPath.c_str(), entryPage);
        collectGeometriesFromDoc(doc, opt.dpi, opt.maxPixels, geoms);   // 失败也给几何
        return false;
    }
    // 其余页只取几何(不遍历对象): 总页数/逐页画布供宿主列页行 + 写回定位
    collectGeometriesFromDoc(doc, opt.dpi, opt.maxPixels, geoms);
    return true;
        });   // runWithDoc lambda end
    if (!ok) {
        if (outStats) *outStats = pe.stats;
        return false;
    }

    outProj = pdffcc::FccProject();
    outProj.canvasW = pe.cw;
    outProj.canvasH = pe.ch;
    pdffcc::FccProject pageProj;
    appendPageLayers(pageProj, pe, entryPage, opt);   // (#2968) 分段产层(含文本层)
    if (pageProj.layers.empty()) appendBlankBgLayer(pageProj, entryPage);
    outProj.layers = std::move(pageProj.layers);

    // 基线(仅入口页; 画布=该页画布 → 无需摆放换算)
    PageBaselines base;
    collectPageBaselines(pe, outProj, base);
    outProj.metadataJson = buildMetadata(pdfPath, entryPage, opt.dpi, pe.wPt, pe.hPt,
        ",\"pdf_all_pages\":1,\"pdf_pages\":[" + pagesJsonFromGeoms(geoms) + "]" +
        ",\"pdf_page_sigs\":\"" + std::to_string(entryPage) + ":" +
            pdffcc::sigToHex(base.pageSig) + "\"" +
        ",\"pdf_obj_sigs\":\"" + std::to_string(entryPage) + ":" + base.objSigs + "\"" +
        ",\"pdf_img_sigs\":\"" + std::to_string(entryPage) + ":" + base.imgSigs + "\"" +
        ",\"pdf_text_sigs\":\"" +
            (base.textSigs.empty() ? "" : std::to_string(entryPage) + ":" + base.textSigs) + "\"");
    if (outStats) *outStats = pe.stats;
    return true;
}

// ------------------------------------------------ (#2960) 懒加载: 增量提取单页图层
// (#2971) engine: Clean 复用常驻 doc(提取不删对象; renderBg=false)
bool extractPdfPageFragment(const std::string& pdfPath, int page,
                            int canvasW, int canvasH,
                            pdffcc::FccProject& outProj, PageBaselines& outBase,
                            const ExtractOptions& opt, ExtractStats* outStats) {
    outProj = pdffcc::FccProject();
    outBase = PageBaselines();
    PageExtract pe;   // renderBg=false: 背景位图由 #bgN 惰性请求, 片段只含图层对象
    const bool ok = pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    const int pageCount = FPDF_GetPageCount(doc);
    if (page < 0 || page >= pageCount) {
        fprintf(stderr, "[pdf-page] 页号越界: %s page=%d (共%d页)\n",
                pdfPath.c_str(), page, pageCount);
        return false;
    }
    return extractPageFromDoc(doc, page, opt, false, pe);
        });   // runWithDoc lambda end
    if (!ok) {
        fprintf(stderr, "[pdf-page] 页提取失败: %s page=%d\n", pdfPath.c_str(), page);
        if (outStats) *outStats = pe.stats;
        return false;
    }
    outProj.canvasW = (canvasW > 0) ? canvasW : pe.cw;
    outProj.canvasH = (canvasH > 0) ? canvasH : pe.ch;
    pdffcc::FccProject pageProj;
    appendPageLayers(pageProj, pe, page, opt);   // (#2968) 分段产层(含文本层)
    scaleImagePlacementToCanvas(pageProj, outProj.canvasW, outProj.canvasH);
    // 片段不含背景层(宿主 #bgN 管线建层); 该页无对象 → 零图层(合法空片段)
    outProj.layers = std::move(pageProj.layers);
    collectPageBaselines(pe, outProj, outBase);
    if (outStats) *outStats = pe.stats;
    return true;
}

// ------------------------------------------------ (#2960) 懒加载: 单页缩略图
// (#2971) engine: Clean 复用常驻 doc
bool renderPageThumbnail(const std::string& pdfPath, int pageIndex, int maxDim,
                         std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    outRgba.clear();
    outW = outH = 0;
    if (maxDim <= 0) return false;
    pdfengine::statAddThumb();
    const bool ok = pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) {
    FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
    pdfengine::statAddPageLoad();
    bool ok = false;
    if (page) {
        const double wPt = FPDF_GetPageWidth(page);
        const double hPt = FPDF_GetPageHeight(page);
        if (wPt > 0 && hPt > 0) {
            const double scale = (double)maxDim / (wPt > hPt ? wPt : hPt);
            int w = (int)(wPt * scale + 0.5);
            int h = (int)(hPt * scale + 0.5);
            if (w < 1) w = 1;
            if (h < 1) h = 1;
            if (w > kThumbMaxPixels) w = kThumbMaxPixels;
            if (h > kThumbMaxPixels) h = kThumbMaxPixels;
            FPDF_BITMAP bmp = FPDFBitmap_Create(w, h, 0);   // BGRx(与看图同源)
            if (bmp) {
                FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);
                FPDF_RenderPageBitmap(bmp, page, 0, 0, w, h, 0, FPDF_ANNOT);
                pdfengine::statAddPageRender();
                const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                const int stride = FPDFBitmap_GetStride(bmp);
                outRgba.assign((size_t)w * h * 4, 255);
                if (src) {
                    for (int y = 0; y < h; y++) {
                        const uint8_t* s = src + (size_t)y * stride;
                        uint8_t* d = outRgba.data() + (size_t)y * w * 4;
                        for (int x = 0; x < w; x++) {   // BGRx → RGBA
                            d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
                            s += 4; d += 4;
                        }
                    }
                }
                FPDFBitmap_Destroy(bmp);
                outW = w; outH = h;
                ok = true;
            }
        }
        FPDF_ClosePage(page);
    }
    return ok;
        });   // runWithDoc lambda end
    return ok;
}

} // namespace pdfvec
