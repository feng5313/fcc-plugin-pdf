// pdf_fcc_format.h — 插件侧 .fcc 矢量工程读写
// 镜像主工程 fcp_format 的存储格式子集(STORED ZIP + stack.xml + PNG 像素层),
// 插件自带实现(主工程零插件格式知识, 插件零主工程二进制依赖)。
// 用途: PDF→fcc 矢量转换落盘 / 编辑写回时读取曲线数据。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pdffcc {

// ---------------------------------------------------------------- fcc 矢量曲线
// 对应编辑器 curveAnchors 的一项(一条子曲线)+curveStyles 的一项(线框样式)
struct FccCurve {
    // 锚点(归一化 [0,1], y 向下, 画布坐标系); ps 为空时压力全 1
    std::vector<float> xs, ys, ps;
    bool isRect = false;     // R: 矩形线框(4 锚点)
    bool inverted = false;   // I: 反相
    bool open = false;       // O: 非闭合曲线

    // fcc_vstyle 一项(线框样式)
    float size = 4.f;        // 笔刷/线宽(像素, 相对画布)
    float hardness = 1.f;
    float opacity = 1.f;
    int shape = 0;
    int fill = 0;            // 1=填充(渐变, c1=c2 时纯色)
    uint8_t line[4] = {0, 0, 0, 255};   // 描边色 RGBA
    uint8_t c1[4] = {0, 0, 0, 255};     // 渐变/填充色1
    uint8_t c2[4] = {0, 0, 0, 255};     // 渐变/填充色2
    float gx1 = .2f, gy1 = .2f, gx2 = .8f, gy2 = .8f;
    int mode = 0, prSz = 0, prOp = 0;
    bool styleTok = false;    // 解析侧: 曲线串内 S token 已携带样式(位置配对回退用)
};

// fcc_vstyle 一项格式化: "size;hard;op;shape;fill;line.r,g,b,a;c1..;c2..;gx1,gy1,gx2,gy2;mode;prSz;prOp"
std::string formatVStyle(const FccCurve& c);
// 样式 token(转义 ';'→'_' ','→'-' 前缀 S, fcc_curves 每子曲线尾随)
std::string encodeVStyleToken(const FccCurve& c);
// fcc_curves 属性串(整层)
std::string encodeCurvesAttr(const std::vector<FccCurve>& cs);
// fcc_vstyle 属性串(整层, '|' 分隔)
std::string encodeVStyleAttr(const std::vector<FccCurve>& cs);

// 解析 fcc_curves 属性串(容忍 token/压力可选字段; 失败返回 false 但已解析部分保留)
bool parseCurvesAttr(const std::string& attr, std::vector<FccCurve>& out);
// 解析 fcc_vstyle 属性串(位置配对填充 out[i], 不足项保留默认)
bool parseVStyleAttr(const std::string& attr, std::vector<FccCurve>& out);

// ---------------------------------------------------------------- (#2944) 写回保真签名
// 曲线量化签名: 坐标×1e4 / 线宽×100 等量化取整 — 免疫 float 往返噪声
// (写回重建对象 → 重新提取 → hash 稳定 = 幂等匹配依据)
// (页签名声明在下方: 依赖 FccLayerIn/FccLayer 完整定义)
uint64_t fccCurveQuantHash(const FccCurve& c);
// 多曲线联合签名(保持顺序)
uint64_t fccCurvesQuantHash(const std::vector<FccCurve>& cs);

// ---------------------------------------------------------------- fcc 图层/工程
// (#2944图像层) 图像层 = PDF 页内 IMAGE 对象的独立像素层:
//   image=true, 像素=原生位图(w/h), 摆放=画布 px(入口页画布基准) offX/offY +
//   scaleX/scaleY(显示/原生比) + rotation; imgHash=提取基线 hash(像素⊕矩阵量化,
//   hex); imgBase* = 提取时摆放基线(与当前摆放比对 → 检测移动/缩放);
//   imgMat="a,b,c,d,e,f" 原页矩阵(PDF pt 空间, 重建锚); imgEdited=宿主像素被改标记。
struct FccLayer {
    std::string name;        // UTF-8
    std::string type;        // "normal" | "curve" | (#2947)"text"
    int page = -1;           // (#2944) 页面归宿(0-based PDF 页号); -1=未标注(写回按 metadata pdf_page)
    bool vectorMode = false; // fcc_vector="1"
    bool visible = true;
    float opacity = 1.f;
    int w = 0, h = 0;        // 像素尺寸(曲线/bg 层=画布, 图像层=原生位图)
    std::vector<uint8_t> rgba;          // 像素(RGBA8), 空则不写像素条目
    std::vector<FccCurve> curves;       // type="curve" 时有效
    // (#2944图像层) 摆放几何与自有标记
    double offX = 0, offY = 0;   // fcc 图层偏移(画布 px)
    double scaleX = 1, scaleY = 1;
    double rotation = 0;         // 度(显示近似)
    bool image = false;          // fcc_img="1"
    bool imgEdited = false;      // fcc_img_edit="1"(宿主像素被改 → 写回重建)
    std::string imgHash;         // fcc_img_h: 基线 hash hex(空=手工层无基线)
    double imgBaseOffX = 0, imgBaseOffY = 0;   // fcc_img_bbox: 基线摆放
    double imgBaseScaleX = 1, imgBaseScaleY = 1;
    std::string imgMat;          // fcc_img_m: "a,b,c,d,e,f" 原页矩阵(pt)
    // (#2947文本层) 文本框集合(fcc_textboxes 属性串, pdftxt::encodeTextBoxesAttr;
    // type="text"; 串内字段已量化 → 页签名可直接对串字节 hash)
    std::string textboxes;
    // (#2952 D3/R4) 对象层锚点: 该层覆盖的页内顶层对象序(fcc_objidx="csv";
    // 底层矢量/矢量层=组内全部对象序, 图像层=单对象序)。宿主据此把"对象层
    // 可见性/删除/编辑"翻译为背景删除集(真图层语义), 未编辑时跳过渲染。
    std::vector<int> objIdx;
    // (#2968) curve 合并层分段: fcc_objsegs="objIdx:曲线数|objIdx:曲线数|..."
    // (段序=objIndex 升序; 段曲线数=提取时该对象曲线条数, 与 curves 拼接序一一
    // 对应)。写回按段切出各对象曲线子集配 hash → 未改对象原地保留(z 完美);
    // 宿主编辑增删曲线使总曲线数 != segs 总和 → 写回降级整层重建(内容零丢失)。
    // 单对象层可缺省(写回隐式一段=整层); 串仅数字/:/|, 无 XML 转义。
    std::string objSegs;
};

struct FccProject {
    int canvasW = 0, canvasH = 0;
    std::vector<FccLayer> layers;       // 底→顶(fcc 图层顺序)
    std::string metadataJson;           // metadata.json 条目内容(JSON 对象串)
};

// .fcc 工程落盘(STORED ZIP: mimetype→data/layerN.png→stack.xml→metadata.json)
// 成功后同目录写 sidecar "<工程名>.fcc.json"(主工程保存时自动嵌入 metadata)
bool saveFccProject(const std::string& path, const FccProject& proj);

// 工程读取(写回用): 解析 stack.xml 曲线/图层/元数据; 像素条目按需解码(不预解)
struct FccLayerIn {
    std::string name, type;
    int page = -1;           // (#2944) fcc_page 页归宿(0-based); 属性缺失=-1
    bool vectorMode = false, visible = true;
    float opacity = 1.f;
    std::vector<FccCurve> curves;
    // (#2944图像层) 摆放与自有标记(fcc_img*; 非图像层全默认)
    double offX = 0, offY = 0, scaleX = 1, scaleY = 1, rotation = 0;
    bool image = false, imgEdited = false;
    std::string imgHash, imgMat;
    double imgBaseOffX = 0, imgBaseOffY = 0, imgBaseScaleX = 1, imgBaseScaleY = 1;
    std::string src;         // 像素条目名(data/layerN.{png|webp|avif}), 空=无像素
    std::string textboxes;   // (#2947) fcc_textboxes 文本层内容串
    std::vector<int> objIdx; // (#2952 D3/R4) fcc_objidx 对象层锚点(csv)
    std::string objSegs;     // (#2968) fcc_objsegs curve 合并层分段("objIdx:cnt|...")
};


struct FccProjectIn {
    int canvasW = 0, canvasH = 0;
    std::string metadataJson;
    std::vector<FccLayerIn> layers;     // 底→顶
};
bool loadFccProjectCurves(const std::string& path, FccProjectIn& out);

// ---------------------------------------------------------------- (#2960) 增量基线合并
// 工程 sidecar 路径({dir}/.fcc_cache/{含扩展文件名}.fcc.json; saveFccProject 同口径,
// 宿主保存时 collectFcpMetadata 原样读它并嵌入 metadata.json)
std::string fccSidecarPath(const std::string& projectPath);

// sidecar metadata "页键表"合并(key=pdf_page_sigs/pdf_obj_sigs/pdf_img_sigs/
// pdf_text_sigs; value="p:v" 单页条目)。同页旧条目被替换, 其余页条目保留;
// value=nullptr → 删除该页条目。sidecar 缺失 → 以工程 ZIP 内 metadata.json 为基。
// 值串只含 hex/分号/数字(无 JSON 转义), 与写回侧解析同口径。
bool mergeSidecarPageEntry(const std::string& projectPath, const char* key,
                           int page, const std::string* value);

// ---------------------------------------------------------------- (#2944) 页签名(写回基线)
// 页签名: 该页全部 curve 层(底→顶序)的 visible/opacity/曲线串联合 —
// bg 位图层(派生数据)不参与; 与 metadata 基线相等 = 页未被编辑(写回跳过)
uint64_t fccPageSigFromLayers(const std::vector<FccLayerIn>& layers);
uint64_t fccPageSigFromLayers(const std::vector<FccLayer>& layers);
// (#2944 写回) 指针视图版: 分组后 vector<const FccLayerIn*> / (提取侧基线)FccLayer*
uint64_t fccPageSigFromLayers(const std::vector<const FccLayerIn*>& layers);
uint64_t fccPageSigFromLayers(const std::vector<const FccLayer*>& layers);
// 16 进制(小写) — metadata 存储形式
std::string sigToHex(uint64_t v);

// ---------------------------------------------------------------- 底层编码
// PNG(无压缩 zlib stored block, 8bit RGBA) — 主工程读取侧 stb 全支持
std::string encodePngRgba(const std::vector<uint8_t>& rgba, int w, int h);
// (#2966) 本插件自写 PNG 解码: IHDR 宽高 + IDAT 拼接 + inflate(stored/fixed
// 单 final 块, 镜像 zlibStore/zlibDeflateFixed 产物域) + 每行 filter0 校验。
// 兼容域外格式(动态 Huffman/隔行扫描等)不支持 → false。单测/写回共用。
bool decodePngRgba(const std::string& png, std::vector<uint8_t>& rgba,
                   int& w, int& h);
// STORED ZIP(字节级镜像主工程 fcpWriteZipFile)
struct ZipEntry { std::string name; std::string data; uint32_t crc = 0; };
std::string buildZipStore(const std::vector<ZipEntry>& entries);
// STORED ZIP 条目读取(name 精确匹配)
bool readZipStore(const std::string& bytes, const std::string& name, std::string& out);
// (#2944 写回基线更新) STORED ZIP 全条目枚举提取(条目重打包用)
bool readZipStoreAll(const std::string& bytes, std::vector<ZipEntry>& out);

// 校验和
uint32_t crc32Calc(const void* data, size_t size);
uint32_t adler32Calc(const void* data, size_t size);
// zlib 流(stored blocks, 含 2 字节头+adler32 尾)
std::string zlibStore(const uint8_t* data, size_t size);
// zlib 流(fixed-Huffman deflate, 零游程匹配优化 — 全透明层百字节级)
std::string zlibDeflateFixed(const uint8_t* data, size_t size);

// XML 属性转义/反转义(& < > " ')
std::string xmlEscape(const std::string& s);
std::string xmlUnescape(const std::string& s);

} // namespace pdffcc
