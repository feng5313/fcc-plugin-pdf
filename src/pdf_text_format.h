// pdf_text_format.h — (#2947) 文本图层数据模型 + .fcc 序列化 + 量化签名
// 与 #2944 V5 签名机制共存: 每个原 PDF 文本对象以 objIndex + runQuantHash
// 纳入"自有对象标记"范畴(pdf_obj_sigs); 页签名包含文本层内容。
// 编码: 项间 '|' 分隔, 字段间 ';' 分隔; text/fontPath/shadow色等用 base64
// (base64 字母表不含 '|'/';' → 无需转义)。宿主/插件两侧同构实现。
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pdftxt {

// 原 PDF 文本对象溯源(编辑前基线): objIndex=页对象序号(z序), hash=量化签名
struct TextRunSrc {
    int objIndex = -1;
    uint64_t hash = 0;
};

// 宿主布局结果的一行(画布像素坐标, x=行首左端, y=首字符基线)
struct TextLine {
    float x = 0, y = 0;
    std::string text;   // UTF-8(单行, 无换行符)
};

// 一个可编辑文本框(文本图层内的一项)
struct TextBox {
    float x = 0, y = 0, w = 0, h = 0;   // 归一化 [0,1](y 向下, 画布坐标系)
    std::string text;                   // UTF-8
    std::string fontPath;               // 字体文件(纯 .ttf 优先; 空=默认)
    std::string fontFamily;             // 显示用家族名
    float fontSizePx = 20.f;            // 字号(画布像素)
    int italic = 0, bold = 0;           // 字形/粗细开关
    int weight = 400;                   // 100..900
    uint8_t color[4] = {0, 0, 0, 255};

    // 文字特效(渲染烘焙 or 写回注记)
    float shadowAngleDeg = 0.f;         // 阴影方向(度, 屏幕坐标顺时针)
    float shadowDistPx = 0.f;           // 阴影位移(像素)
    uint8_t shadowColor[4] = {0, 0, 0, 128};
    float outlineWidthPx = 0.f;         // 加边宽度(像素, 0=无)
    uint8_t outlineColor[4] = {0, 0, 0, 255};

    // (#2995/宿主#2983-R5) 排版参数(与宿主 TextItem 同构): LH=实测行高/字号
    // (段落框写精确值, 单行框默认 1.25); TP/WM/AL 提取恒默认(宿主往返兼容)。
    // 全部参与 textBoxQuantHash(与宿主 textItemQuantHash 同步 — 未编辑判定契约)。
    float letterSpacingPx = 0.f;
    float lineHeightMul = 1.25f;
    int wrapMode = 0, textAlign = 0;

    // 3D 化预留(未来文字立体渲染): 行主序 4x4 + 材质槽
    float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    int materialSlot = -1;

    // (#2985) 提取项首字符 origin 锚(x, baselineY 归一化): 负=无; 序列化 ";OG:", 不参与 textBoxQuantHash
    float originX = -1.f, baselineY = -1.f;

    std::vector<TextRunSrc> srcRuns;    // 空 = 用户新建(写回时新建文本对象)
    std::vector<TextLine> lines;        // 宿主布局(编辑/新建框写回重建用; 空=未布局)
    uint64_t originHash = 0;            // 提取时该框内容的量化签名(未编辑判定基线)
};

// ---- .fcc 属性串编解码(fcc_textboxes) ----
std::string encodeTextBoxesAttr(const std::vector<TextBox>& boxes);
bool parseTextBoxesAttr(const std::string& attr, std::vector<TextBox>& out);

// ---- 量化签名(免疫浮点往返噪声; 坐标×1e4 取整) ----
uint64_t textBoxQuantHash(const TextBox& b);           // 参与页签名
uint64_t textBoxesQuantHash(const std::vector<TextBox>& boxes);

// base64(公开: 宿主侧同构可复用; 无填充兼容)
std::string b64Encode(const void* data, size_t len);
bool b64Decode(const std::string& s, std::string& out);

} // namespace pdftxt
