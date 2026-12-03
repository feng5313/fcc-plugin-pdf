// pdf_vec_internal.h — 提取/写回共用内部接口(不进公共 API 头)
// (#2944) 写回侧需要与提取侧逐位一致的对象分类/曲线提取/量化hash,
// 与惰性背景渲染; 经此头在两个编译单元间共享。
#pragma once
#include "pdf_vector_extract.h"
#include <cstdint>
#define NOMINMAX
#include "fpdfview.h"

namespace pdfvec {

// 顶层对象可提取性: PATH 或 全 PATH 的 FORM(递归判定); 其余(TEXT/IMAGE/含杂
// FORM)不可提取 → 留在背景位图, 写回不删不重建
bool objExtractable(FPDF_PAGEOBJECT obj);

// (#2944图像层) IMAGE XObject 判定(逐个成独立像素图层, 不入曲线提取路径)
bool objIsImage(FPDF_PAGEOBJECT obj);

// (#2944图像层) 页内图像对象提取产物: native 位图 RGBA + 页面摆放几何
// (bbox 画布像素, y↓; 原矩阵 pt 空间备无损重嵌) + 基线 hash(像素⊕矩阵量化)。
// (#2968) IMAGE 逐对象一层(不参与连续同类合并); under 仅剩诊断位(不参与层序)。
// (#2983-R6) bbPt={x0,y0,x1,y1}(页面 pt, y↑)=矩阵四角 bbox(重排合并墨迹判定)。
struct PageImage {
    std::vector<uint8_t> rgba;             // native bitmap RGBA
    int w = 0, h = 0;                      // native 像素尺寸
    double bboxX = 0, bboxY = 0;           // 画布像素(左上原点 y↓)
    double dispW = 0, dispH = 0;           // 显示尺寸(画布像素)
    double mat[6] = {1, 0, 0, 1, 0, 0};    // 原矩阵(PDF pt 空间)
    double rot = 0;                        // atan2(b,a) 度(仅显示近似用)
    bool under = false;                    // 诊断位(不参与层序)
    int objIdx = 0;                        // 页内原对象序(基线比对/层锚)
    uint64_t hash = 0;                     // 像素+矩阵量化联合 hash
    double bbPt[4] = {0, 0, -1, -1};       // (#2983-R6) pt 墨迹 bbox(x1<x0=空)
};

// doc/page 已载入 → 提取一个 IMAGE 对象(私有 doc, 不触碰磁盘)。失败 false。
bool extractImageObj(FPDF_DOCUMENT doc, FPDF_PAGE page, FPDF_PAGEOBJECT obj,
                     double wPt, double hPt, int cw, int ch, double dpi,
                     int objIdx, bool underSlot, PageImage& out);

// (#2944图像层) 宿主统一解码器注入(pluginInit 传 host->decode_image_memory;
// 支持 avif/webp/png — 宿主重存工程后层条目为 AVIF/WebP, 插件自写 PNG 为 stored
// 块可本地解)。未注入(单测/无宿主) → nullptr, 写回侧解码回退插件 PNG 自解。
using HostDecodeFn = bool (*)(const uint8_t* data, int size, int maxDim,
                              uint8_t** outBuf, int* outW, int* outH,
                              int* outOrigW, int* outOrigH);
void setHostDecoder(HostDecodeFn fn);
HostDecodeFn hostDecoder();

// (#2944图像层) 写回: 由摆放几何(画布 px)构造页矩阵(pt 空间): bbox 左上锚定,
// 相对基线位移/缩放合成原矩阵(原旋转保留)。base=bboxX/Y/dispW/H+mat0。
FS_MATRIX imageMatrixFromPlacement(const PageImage& base, double offX, double offY,
                                   double sxScale, double syScale, double pxPerPt);

// 提取单个顶层对象的全部曲线(保对象序; FORM 递归含矩阵链), 追加到 out。
// objBb(#2983-R6): 可选出参 {x0,y0,x1,y1}(页面 pt, y↑)=对象 ink 包络(空=x1<x0)。
void extractObjCurves(FPDF_PAGEOBJECT obj, double wPt, double hPt, double dpi,
                      std::vector<pdffcc::FccCurve>& out, ExtractStats* st,
                      double* objBb = nullptr);

// (#2944/#2952) 惰性背景渲染: 私有 doc 载入(不触碰磁盘文件)。
// rmObjs=nullptr && removeAllText=false → 完整整页渲染(不删对象, 与看图 decode
// 完全同源, viewdiff≈0); rmObjs → 删指定顶层序的**任意类型**对象(#2952 对象层
// 真图层语义: 文本编辑会话逐项去文字 + 对象层可见性/删除/编辑统一背景删除集;
// 序号与提取侧 objIndex 同源); removeAllText(#bgnt) → 删全部顶层 TEXT(兜底)。
struct PageBg {
    int w = 0, h = 0;
    double wPt = 0, hPt = 0;
    std::vector<uint8_t> rgba;    // RGBA(#bg: 白底不透明; #2966 stratum: 透明底, 未覆盖处 alpha=0)
};
bool renderPageBackgroundOnly(const std::string& pdfPath, int pageIndex,
                               double dpi, PageBg& out, bool removeAllText = false,
                               const std::vector<int>* rmObjs = nullptr);

// (#2966 分层stratum渲染): 私有 doc 载入(不触碰磁盘)。keepObjs=保留的顶层对象
// 序集合(与提取侧 objIndex/#bgrm rmObjs 同源, 同一私有 doc 载入次序; #2968 合并层
// 传组内全部对象序 csv = 一次渲染一张纹理); 删除其余**全部**顶层对象(任意类型) →
// 透明底 BGRA 渲染(未覆盖像素 alpha=0; 宿主把各层 stratum 按层序叠加 = 与看图一致
// 的分层像素)。(#2983-R6) 删除仅页对象内存列表(**不 GenerateContent** — PDFium
// 渲染走内存列表, zorder T4/T5 实证与 GC 路径逐像素一致且 doc 不受污染), engine
// DocUse::Clean 常驻 doc 池复用 = N 层 strata 免 N 次全档解析。
// 画布: canvasW/H>0 → 指定画布(RenderPageBitmap 拉伸铺满, 与曲线归一化坐标/
// scaleImagePlacementToCanvas 摆放换算同口径); <=0 → 该页自身画布(kEditDpi)。
// keepObjs 任一序号越界[0, 对象数) / 任一删除失败 → false(不产半成品层);
// keepObjs 空 = 删全部对象 → 全透明 PNG(合法, #2955 宿主"该层无未偏离对象")。
// 渲染不带 FPDF_ANNOT: 注解非内容流顶层对象(#bg/#bgrm 残底含注解承载;
// stratum 层叠加注解会重影)。
bool renderPageStratum(const std::string& pdfPath, int pageIndex,
                       const std::vector<int>& keepObjs, int canvasW, int canvasH,
                       double dpi, PageBg& out);

} // namespace pdfvec
