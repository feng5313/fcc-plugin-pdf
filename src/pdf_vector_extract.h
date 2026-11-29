// pdf_vector_extract.h — PDF→fcc 矢量转换器
// 编辑模式打开 PDF: 提取页矢量(PATH 对象→贝塞尔锚点曲线), 背景位图剥离已
// 提取矢量(删除对象+GenerateContent 再渲染), 产出可编辑 .fcc 工程(曲线层)。
// FORM 递归提取(矩阵链乘法); TEXT/IMAGE/SHADING 留在背景位图。
#pragma once
#include <string>
#include <mutex>
#include "pdf_fcc_format.h"

namespace pdfvec {

// PDFium 全局锁注入: pdf_plugin.cpp 初始化时传入自己的 s_pdfiumMutex
// (宿主解码线程/翻页与转换互斥); 未注入时用模块内部默认锁(测试场景)
void setPdfiumLock(std::mutex* m);
// PDFium 懒初始化(extract 内部调用; 幂等)
// markPdfiumInited(): pdf_plugin.cpp 已自行 InitLibrary 后标记, 避免重复
void ensurePdfiumInit();
void markPdfiumInited();

struct ExtractStats {
    int pathsExtracted = 0;   // 提取的 PATH 对象数(含 FORM 内)
    int pathsRemoved = 0;     // 背景剥离删除的 PATH 数(顶层+FORM 内)
    int curvesFill = 0;       // 填充曲线数
    int curvesStroke = 0;     // 描边曲线数
    int rects = 0;            // 矩形检测命中数
    int formObjects = 0;      // 递归过的 FORM 数
    int ignoredObjects = 0;   // 跳过的 TEXT/IMAGE/SHADING 数
};

struct ExtractOptions {
    double dpi = 96.0;        // 画布分辨率(背景+线宽换算基准)
    int maxPixels = 8192;     // 单边像素上限
    bool includeBackground = true;  // 背景位图层(剥离矢量后渲染)
};

// PDF 页 → FccProject:
//   层序(底→顶): [背景 normal 层] → 矢量填充 curve 层 → 矢量描边 curve 层
//   坐标: PDF pt(左下原点 y↑) → 归一化 [0,1] y↓
//   metadata: {"pdf_edit_source","pdf_page","pdf_dpi","pdf_canvas_pt"} 写回闭环用
// 失败返回 false(outProj 可能部分填充, 调用方应弃用)
bool extractPdfPage(const std::string& pdfPath, int pageIndex,
                    pdffcc::FccProject& outProj,
                    const ExtractOptions& opt, ExtractStats* outStats);

} // namespace pdfvec
