// pdf_vector_extract.h — PDF→fcc 矢量转换器
// 编辑模式打开 PDF: 提取页矢量(PATH 对象→贝塞尔锚点曲线), 背景位图剥离已
// 提取矢量(删除对象+GenerateContent 再渲染), 产出可编辑 .fcc 工程(曲线层)。
// FORM 递归提取(矩阵链乘法); TEXT/IMAGE/SHADING 留在背景位图。
#pragma once
#include <string>
#include <mutex>
#include "pdf_fcc_format.h"

namespace pdfvec {

// (#2971) PDFium 全局锁已废: 全部调用经 pdfengine 并行引擎(worker 池 +
// doc/bytes 池, 见 pdf_pdfium_engine.h)。ensurePdfiumInit/markPdfiumInited
// 保留生命周期符号(转发/空操作)。
void ensurePdfiumInit();
void markPdfiumInited();

struct ExtractStats {
    int pathsExtracted = 0;   // 提取的 PATH 对象数(含 FORM 内)
    int pathsRemoved = 0;     // 背景剥离删除的 PATH 数(顶层+FORM 内)
    int curvesFill = 0;       // 填充曲线数
    int curvesStroke = 0;     // 描边曲线数
    int rects = 0;            // 矩形检测命中数
    int formObjects = 0;      // 递归过的 FORM 数
    int ignoredObjects = 0;   // 跳过的 TEXT/SHADING/提取失败IMAGE 数
    int imagesExtracted = 0;  // (#2944图像层) 提取为独立像素图层的 IMAGE 对象数
    int pagesExtracted = 0;   // (#2944) 全页提取成功页数(单页提取=1)
    int pagesFailed = 0;      // (#2944) 跳过的失败页(载入页失败等)
};

struct ExtractOptions {
    double dpi = 96.0;        // 画布分辨率(背景+线宽换算基准)
    int maxPixels = 8192;     // 单边像素上限
    bool includeBackground = true;  // 背景位图层(剥离矢量后渲染)
};

// PDF 页 → FccProject。(#2968 同类分段合并 + #2983-R6 不相交重排合并产层,
// 根治 #15115 层过多) 层栈(底→顶) = [残底 "P{n} PDF 背景"(整页同源渲染)] +
// 该页**可成层**顶层对象按 objIndex 升序归并为 z 序列后的分组层(每层宿主侧
// 仅一张 stratum 纹理+一次绘制):
//   IMAGE XObject   → 逐对象一层 normal 像素层 "P{n} 图像<i>"(不合并, fcc_objidx=<i>)
//   CURVE 组(段)    → 一个 curve 层 "P{n} 矢量<first+1>"(段多对象名带范围
//                     "<first+1>-<last+1>"; curves=各对象曲线按 objIndex 序拼接,
//                     fcc_objidx=组内对象序 csv, fcc_objsegs="objIdx:曲线数|...")
//   TEXT 组(段)     → 一个 text 层 "P{n} 文本<first+1>"(范围名同上; textboxes=
//                     各对象 run 汇总, srcRuns.objIndex 逐 run 保留)
//   分组规则: ①(#2968) z 序连续同类分段直接并组; ②(#2983-R6) 同类型项跨异类
//   夹层上拉并组 — 仅当全部夹层的**每个对象**与"被拉项"及"前同类型组的每个
//   对象"bbox 均无交(pt 空间含 ~2pt 安全边距; ink bbox=曲线锚点+贝塞尔控制点
//   包络±描边半宽/run 字符盒并集/图像矩阵四角)。夹层与前后同类型层各对象墨迹
//   不相交 ⇒ 交换不相交集合的块序视觉等价(合成逐像素一致, 单测实证; 按对象而
//   非组并集 hull 判定 — hull 在 V-T-V 三明治形态恒含夹层, 会完全无法合并)。
//   同类型组内对象相对 z 序恒保持(= 组项仅来自该类型子序列的连续区间);
//   无墨对象(空曲线/无字符)恒可跨。
//   i = objIndex+1; 不可成层对象(含杂 FORM/SHADING/提取失败 IMAGE)不产层, 只留残底。
//   坐标: PDF pt(左下原点 y↑) → 归一化 [0,1] y↓; page=0-based 归宿属性。
//   metadata: {"fcc_edit_source","pdf_page","pdf_dpi","pdf_canvas_pt_*","pdf_page_sigs",
//   "pdf_obj_sigs","pdf_img_sigs","pdf_text_sigs"} 写回闭环用(pdf_obj_sigs=逐对象曲线
//   hash, objIndex 升序 — 与层分组结构无关, 逐对象基线口径不变)
// 失败返回 false(outProj 可能部分填充, 调用方应弃用)
bool extractPdfPage(const std::string& pdfPath, int pageIndex,
                    pdffcc::FccProject& outProj,
                    const ExtractOptions& opt, ExtractStats* outStats);

// (#2944) 全页提取 → 单一编辑工程: 一次载入文档遍历所有页, 每页产出矢量曲线层
// (标注 page=0-based + "P{n+1} "名称前缀); 背景位图只给 entryPage(画布=entryPage
// 尺寸, 其余页曲线按各自页尺寸归一化, 写回时用 metadata pdf_pages 的 pt 尺寸还原)。
// metadata: 单页键(fcc_edit_source/pdf_page=entryPage/pdf_dpi/pdf_canvas_pt_*) +
//   pdf_all_pages=1 + pdf_pages=[{"p":页号,"w":pt宽,"h":pt高}, ...] 逐页几何基准。
// 无任何成功页 → false。
bool extractPdfAllPages(const std::string& pdfPath, int entryPage,
                        pdffcc::FccProject& outProj,
                        const ExtractOptions& opt, ExtractStats* outStats);

// (#2960 懒加载) 逐页几何摘要: 只载入页取 pt 尺寸(不遍历对象, 72 页毫秒级)。
// cw/ch = 按 dpi 的画布 px(与提取同一取整/上限口径)。总页数=out.size()。
struct PageGeom { int page = 0; double wPt = 0, hPt = 0; int cw = 0, ch = 0; };
bool pdfPageGeometries(const std::string& pdfPath, double dpi, int maxPixels,
                       std::vector<PageGeom>& out);

// (#2960) 单页写回基线(增量提取附带; 与 extractPdfAllPages 逐页同口径):
// obj/img 恒为该页列表(可空串), text 无 run 时空串。hex, ';' 分隔。
struct PageBaselines {
    uint64_t pageSig = 0;
    std::string objSigs, imgSigs, textSigs;
};

// (#2960 懒加载) 编辑工程初始化: **仅**提取 entryPage 图层对象(矢量/图像/文本)
// + entryPage 背景位图; 其余页不产图层。总页数/逐页几何仍写 metadata pdf_pages
// (供宿主列页行与写回定位); 基线键只含 entryPage。画布=entryPage 画布。
bool extractPdfLazy(const std::string& pdfPath, int entryPage,
                    pdffcc::FccProject& outProj,
                    const ExtractOptions& opt, ExtractStats* outStats);

// (#2960 懒加载) 增量提取指定页**全部图层对象**(不含背景位图; 背景由 #bgN 请求):
// 画布基准 = canvasW/canvasH(工程画布; <=0 → 该页自身画布), 图像摆放按该基准换算
// (与全页提取同口径 → 页签名与写回侧重算逐位一致)。层名带 "P{n+1} "前缀, 层栈按
// objIndex 升序逐对象一层(#2967)。
// outBase = 该页写回基线(由 bridge 并入主工程容器".fcc.json"条目)。
// 该页无可提取对象 → 仍 true, layers 为空(合法空片段; 背景由 #bgN 出图)。
bool extractPdfPageFragment(const std::string& pdfPath, int page,
                            int canvasW, int canvasH,
                            pdffcc::FccProject& outProj, PageBaselines& outBase,
                            const ExtractOptions& opt, ExtractStats* outStats);

// (#2960 懒加载) 单页缩略图: 等比渲染使长边<=maxDim(白底衬, 与看图渲染同源)。
bool renderPageThumbnail(const std::string& pdfPath, int pageIndex, int maxDim,
                         std::vector<uint8_t>& outRgba, int& outW, int& outH);

} // namespace pdfvec
