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

// ---------------------------------------------------------------- fcc 图层/工程
struct FccLayer {
    std::string name;        // UTF-8
    std::string type;        // "normal" | "curve"
    bool vectorMode = false; // fcc_vector="1"
    bool visible = true;
    float opacity = 1.f;
    int w = 0, h = 0;        // 像素尺寸(=画布)
    std::vector<uint8_t> rgba;          // 像素(RGBA8), 空则不写像素条目
    std::vector<FccCurve> curves;       // type="curve" 时有效
};

struct FccProject {
    int canvasW = 0, canvasH = 0;
    std::vector<FccLayer> layers;       // 底→顶(fcc 图层顺序)
    std::string metadataJson;           // metadata.json 条目内容(JSON 对象串)
};

// .fcc 工程落盘(STORED ZIP: mimetype→data/layerN.png→stack.xml→metadata.json)
// 成功后同目录写 sidecar "<工程名>.fcc.json"(主工程保存时自动嵌入 metadata)
bool saveFccProject(const std::string& path, const FccProject& proj);

// 工程读取(写回用: 只解析 stack.xml 曲线/图层/元数据, 不解码像素)
struct FccLayerIn {
    std::string name, type;
    bool vectorMode = false, visible = true;
    float opacity = 1.f;
    std::vector<FccCurve> curves;
};
struct FccProjectIn {
    int canvasW = 0, canvasH = 0;
    std::string metadataJson;
    std::vector<FccLayerIn> layers;     // 底→顶
};
bool loadFccProjectCurves(const std::string& path, FccProjectIn& out);

// ---------------------------------------------------------------- 底层编码
// PNG(无压缩 zlib stored block, 8bit RGBA) — 主工程读取侧 stb 全支持
std::string encodePngRgba(const std::vector<uint8_t>& rgba, int w, int h);
// STORED ZIP(字节级镜像主工程 fcpWriteZipFile)
struct ZipEntry { std::string name; std::string data; uint32_t crc = 0; };
std::string buildZipStore(const std::vector<ZipEntry>& entries);
// STORED ZIP 条目读取(name 精确匹配)
bool readZipStore(const std::string& bytes, const std::string& name, std::string& out);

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
