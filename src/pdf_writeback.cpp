// pdf_writeback.cpp — fcc→PDF 写回实现
// objects 模式: 页签名跳过未编辑页 + captured 对象 z 序重建(底层矢量/未捕获
//   对象/矢量 三槽) → GenerateContent → SaveAsCopy 临时文件 → 原子替换
//   → 基线更新(.fcc metadata + sidecar) → 幂等
// annot 模式: 内容不动 → R:→SQUARE/其余→INK 批注叠加
#include "pdf_writeback.h"
#include "pdf_vector_extract.h"
#include "pdf_vec_internal.h"
#include "pdf_text_extract.h"
#include "pdf_text_writeback.h"
#include "fpdf_text.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <mutex>
#include <algorithm>
#include <map>
#include <set>
#define NOMINMAX
#include "fpdfview.h"
#include "fpdf_edit.h"
#include "fpdf_annot.h"
#include "fpdf_save.h"
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfwb {

using pdffcc::FccCurve;
using pdffcc::FccProjectIn;
using pdffcc::FccLayerIn;

// ------------------------------------------------ metadata JSON 字段提取(最小实现)
static bool jsonGetString(const std::string& json, const char* key, std::string& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return false;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) p++;
    if (p >= json.size() || json[p] != '"') return false;
    p++;
    out.clear();
    while (p < json.size() && json[p] != '"') {
        if (json[p] == '\\' && p + 1 < json.size()) p++;  // 转义取原字符(路径场景够用)
        out.push_back(json[p]);
        p++;
    }
    return p < json.size();
}

static double jsonGetNumber(const std::string& json, const char* key, double def) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return def;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return def;
    return atof(json.c_str() + p + 1);
}

// ------------------------------------------------ 文件 IO(UTF-8→宽)
static bool readAllBytes(const std::string& utf8Path, std::vector<uint8_t>& out) {
    out.clear();
#ifdef _WIN32
    std::wstring w;
    w.resize(MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), (int)w.size() + 1);
    FILE* f = _wfopen(w.c_str(), L"rb");
#else
    FILE* f = fopen(utf8Path.c_str(), "rb");
#endif
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return !out.empty();
}

static std::wstring toWide(const std::string& u8) {
    std::wstring w;
#ifdef _WIN32
    w.resize(MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, w.data(), (int)w.size() + 1);
#else
    w.assign(u8.begin(), u8.end());
#endif
    return w;
}

// 原子替换: tmp → dest(存在则覆盖)
static bool replaceFile(const std::string& tmpPath, const std::string& destPath) {
#ifdef _WIN32
    // 先尝试直接改名, 失败(目标被锁)则复制内容+删除
    if (MoveFileExW(toWide(tmpPath).c_str(), toWide(destPath).c_str(),
                    MOVEFILE_REPLACE_EXISTING))
        return true;
    // 回退: 复制+删(非原子但可用)
    if (CopyFileW(toWide(tmpPath).c_str(), toWide(destPath).c_str(), FALSE)) {
        DeleteFileW(toWide(tmpPath).c_str());
        return true;
    }
    return false;
#else
    return ::rename(tmpPath.c_str(), destPath.c_str()) == 0;
#endif
}

// ------------------------------------------------ SaveAsCopy 写文件
namespace {
// 上下文结构: FPDF_FILEWRITE 必须为首字段(WriteBlock 的 self 即 &ctx->fw)
struct FileWriterCtx {
    FPDF_FILEWRITE fw;
    FILE* f = nullptr;
    bool ok = true;
};
static int fileWriteBlock(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    FileWriterCtx* ctx = (FileWriterCtx*)self;
    if (!ctx->f || (size > 0 && fwrite(data, 1, size, ctx->f) != size))
        { ctx->ok = false; return 0; }
    return 1;
}
} // namespace

// ------------------------------------------------ fcc 曲线 → PDF 路径对象
static FPDF_PAGEOBJECT buildPathObject(const FccCurve& c, double wPt, double hPt, double dpi) {
    FPDF_PAGEOBJECT obj = FPDFPageObj_CreateNewPath(0, 0);
    if (!obj) return nullptr;
    bool first = true;
    for (size_t i = 0; i < c.xs.size(); i++) {
        double px = (double)c.xs[i] * wPt;
        double py = (1.0 - (double)c.ys[i]) * hPt;
        float fx = (float)px, fy = (float)py;
        if (first) {
            if (!FPDFPath_MoveTo(obj, fx, fy)) { FPDFPageObj_Destroy(obj); return nullptr; }
            first = false;
        } else {
            if (!FPDFPath_LineTo(obj, fx, fy)) { FPDFPageObj_Destroy(obj); return nullptr; }
        }
    }
    if (!c.open && c.xs.size() >= 3) FPDFPath_Close(obj);
    // 样式
    if (c.fill) {
        FPDFPageObj_SetFillColor(obj, c.c1[0], c.c1[1], c.c1[2], c.c1[3]);
        FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_WINDING, 0);
    } else {
        FPDFPageObj_SetStrokeColor(obj, c.line[0], c.line[1], c.line[2], c.line[3]);
        float wPtStroke = (float)((double)c.size * 72.0 / dpi);
        if (wPtStroke < 0.1f) wPtStroke = 0.1f;
        FPDFPageObj_SetStrokeWidth(obj, wPtStroke);
        FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_NONE, 1);
    }
    return obj;
}

// ------------------------------------------------ fcc 曲线 → PDF 批注(annot 模式)
// R: 矩形 → SQUARE(边框); 其余 → INK 墨迹(AddInkStroke 点列)
static bool buildAnnot(FPDF_PAGE page, const FccCurve& c, double wPt, double hPt, double dpi) {
    if (c.xs.empty()) return false;
    FPDF_ANNOTATION_SUBTYPE sub = c.isRect ? FPDF_ANNOT_SQUARE : FPDF_ANNOT_INK;
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(page, sub);
    if (!annot) return false;
    if (c.isRect) {
        // 矩形批注: SetRect(锚点包围盒)
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (size_t i = 0; i < c.xs.size(); i++) {
            float px = (float)((double)c.xs[i] * wPt);
            float py = (float)((1.0 - (double)c.ys[i]) * hPt);
            x0 = std::min(x0, px); y0 = std::min(y0, py);
            x1 = std::max(x1, px); y1 = std::max(y1, py);
        }
        FS_RECTF r;
        r.left = x0; r.top = y1; r.right = x1; r.bottom = y0;  // top=大 y(左上角)
        if (!FPDFAnnot_SetRect(annot, &r)) { FPDFPage_CloseAnnot(annot); return false; }
    } else {
        // INK 墨迹: 锚点序列一划
        std::vector<FS_POINTF> pts(c.xs.size());
        for (size_t i = 0; i < c.xs.size(); i++) {
            pts[i].x = (float)((double)c.xs[i] * wPt);
            pts[i].y = (float)((1.0 - (double)c.ys[i]) * hPt);
        }
        if (FPDFAnnot_AddInkStroke(annot, pts.data(), pts.size()) < 0) {
            FPDFPage_CloseAnnot(annot);
            return false;
        }
    }
    // 颜色: 描边色(INK/SQUARE 边框渲染, Color=边框色, InteriorColor=填充色)
    const uint8_t* col = c.fill ? c.c1 : c.line;
    FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, col[0], col[1], col[2],
                       c.fill ? (unsigned)c.c1[3] : (unsigned)c.line[3]);
    FPDFPage_CloseAnnot(annot);
    return true;
}

// ------------------------------------------------ 主流程
// ------------------------------------------------ (#2944) metadata pdf_pages 逐页几何基准
struct PageDim { int page = 0; double wPt = 0, hPt = 0; int cw = 0, ch = 0; };

// [{"p":0,"w":612,"h":792},...] → 表(容忍缺失/格式偏差; 无该键则空表)
static void jsonGetPages(const std::string& json, std::vector<PageDim>& out) {
    out.clear();
    size_t key = json.find("\"pdf_pages\"");
    if (key == std::string::npos) return;
    size_t lb = json.find('[', key);
    if (lb == std::string::npos) return;
    size_t pos = lb + 1;
    while (true) {
        size_t ob = json.find('{', pos);
        if (ob == std::string::npos) break;
        size_t cb = json.find('}', ob);
        if (cb == std::string::npos) break;
        std::string item = json.substr(ob, cb - ob + 1);
        PageDim pd;
        size_t kp = item.find("\"p\"");
        if (kp != std::string::npos) {
            size_t col = item.find(':', kp + 3);
            if (col != std::string::npos) pd.page = (int)atoi(item.c_str() + col + 1);
        } else { break; }
        size_t kw = item.find("\"w\"");
        if (kw != std::string::npos) {
            size_t col = item.find(':', kw + 3);
            if (col != std::string::npos) pd.wPt = atof(item.c_str() + col + 1);
        }
        size_t kh = item.find("\"h\"");
        if (kh != std::string::npos) {
            size_t col = item.find(':', kh + 3);
            if (col != std::string::npos) pd.hPt = atof(item.c_str() + col + 1);
        }
        // (#2944图像层) 页画布 px(提取时按 dpi 取整/上限截断; 缺失=0 → 调用方反算)
        size_t kcw = item.find("\"cw\"");
        if (kcw != std::string::npos) {
            size_t col = item.find(':', kcw + 4);
            if (col != std::string::npos) pd.cw = atoi(item.c_str() + col + 1);
        }
        size_t kch = item.find("\"ch\"");
        if (kch != std::string::npos) {
            size_t col = item.find(':', kch + 4);
            if (col != std::string::npos) pd.ch = atoi(item.c_str() + col + 1);
        }
        out.push_back(pd);
        pos = cb + 1;
        if (json.find(']', pos) != std::string::npos && json.find('{', pos) > json.find(']', pos))
            break;
    }
}

// (#14960) metadata fcc_insert_pages 锚点链: "id:anchor,id:anchor..." → insertedId→锚点页id
// (anchor=-1 → 追加文档末尾; 键缺失/格式偏差 → 空表, 插入页退化为末尾追加)
static void jsonGetInsertAnchors(const std::string& json, std::map<int,int>& out) {
    out.clear();
    size_t k = json.find("\"fcc_insert_pages\"");
    if (k == std::string::npos) return;
    size_t c = json.find(':', k + 18);
    if (c == std::string::npos) return;
    size_t q1 = json.find('"', c);
    if (q1 == std::string::npos) return;
    size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 <= q1 + 1) return;
    std::string v = json.substr(q1 + 1, q2 - q1 - 1);
    size_t p = 0;
    while (p < v.size()) {
        size_t comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        size_t colon = item.find(':');
        if (colon != std::string::npos)
            out[atoi(item.c_str())] = atoi(item.c_str() + colon + 1);
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}

// ------------------------------------------------ (#2944) 写回基线 helpers
// "p:hex,p:hex" → 页签名表(键缺失 → 空表 = 无基线, legacy 全捕获回退)
static void jsonGetPageSigs(const std::string& json, std::map<int, uint64_t>& out) {
    out.clear();
    std::string v;
    if (!jsonGetString(json, "pdf_page_sigs", v)) return;
    size_t p = 0;
    while (p < v.size()) {
        size_t comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        size_t colon = item.find(':');
        if (colon != std::string::npos)
            out[atoi(item.c_str())] = strtoull(item.c_str() + colon + 1, nullptr, 16);
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}

// "p:h1;h2,p:h3" → 逐页 captured 对象 hash 集(序无关, 仅成员判定)
static void jsonGetObjSigs(const std::string& json, std::map<int, std::set<uint64_t>>& out) {
    out.clear();
    std::string v;
    if (!jsonGetString(json, "pdf_obj_sigs", v)) return;
    size_t p = 0;
    while (p < v.size()) {
        size_t comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        size_t colon = item.find(':');
        if (colon != std::string::npos) {
            std::set<uint64_t>& hs = out[atoi(item.c_str())];
            std::string list = item.substr(colon + 1);
            size_t q = 0;
            while (q < list.size()) {
                size_t semi = list.find(';', q);
                std::string tok = list.substr(q, semi == std::string::npos ? std::string::npos : semi - q);
                if (!tok.empty()) hs.insert(strtoull(tok.c_str(), nullptr, 16));
                if (semi == std::string::npos) break;
                q = semi + 1;
            }
        }
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}

// (#2944图像层) "p:h1;h2,p:h3" → 逐页 captured 图像对象 hash 列表(多重集语义:
// 同一图像多次引用逐个配对); 键缺失/该页空表 = 无图像基线 → 写回不动图像对象
static void jsonGetImgSigs(const std::string& json,
                           std::map<int, std::vector<uint64_t>>& out) {
    out.clear();
    std::string v;
    if (!jsonGetString(json, "pdf_img_sigs", v)) return;
    size_t p = 0;
    while (p < v.size()) {
        size_t comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        size_t colon = item.find(':');
        if (colon != std::string::npos) {
            std::vector<uint64_t>& hs = out[atoi(item.c_str())];
            std::string list = item.substr(colon + 1);
            size_t q = 0;
            while (q < list.size()) {
                size_t semi = list.find(';', q);
                std::string tok = list.substr(q, semi == std::string::npos ? std::string::npos : semi - q);
                if (!tok.empty()) hs.push_back(strtoull(tok.c_str(), nullptr, 16));
                if (semi == std::string::npos) break;
                q = semi + 1;
            }
        }
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}

// (#2947文本层) "p:h1;h2,p:h3" → 逐页文本 run hash 集(序无关, 成员判定;
// 与 pdf_obj_sigs 同格式, 键=pdf_text_sigs)
static void jsonGetTextSigs(const std::string& json, std::map<int, std::set<uint64_t>>& out) {
    out.clear();
    std::string v;
    if (!jsonGetString(json, "pdf_text_sigs", v)) return;
    size_t p = 0;
    while (p < v.size()) {
        size_t comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        size_t colon = item.find(':');
        if (colon != std::string::npos) {
            std::set<uint64_t>& hs = out[atoi(item.c_str())];
            std::string list = item.substr(colon + 1);
            size_t q = 0;
            while (q < list.size()) {
                size_t semi = list.find(';', q);
                std::string tok = list.substr(q, semi == std::string::npos ? std::string::npos : semi - q);
                if (!tok.empty()) hs.insert(strtoull(tok.c_str(), nullptr, 16));
                if (semi == std::string::npos) break;
                q = semi + 1;
            }
        }
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}

static std::string buildImgSigsStr(const std::map<int, std::vector<uint64_t>>& sigs) {
    std::string s;
    for (const auto& kv : sigs) {
        if (!s.empty()) s += ",";
        s += std::to_string(kv.first) + ":";
        std::string list;
        for (uint64_t h : kv.second) {
            if (!list.empty()) list += ";";
            list += pdffcc::sigToHex(h);
        }
        s += list;
    }
    return s;
}

static std::string buildPageSigsStr(const std::map<int, uint64_t>& sigs) {
    std::string s;
    for (const auto& kv : sigs) {
        if (!s.empty()) s += ",";
        s += std::to_string(kv.first) + ":" + pdffcc::sigToHex(kv.second);
    }
    return s;
}

static std::string buildObjSigsStr(const std::map<int, std::set<uint64_t>>& sigs) {
    std::string s;
    for (const auto& kv : sigs) {
        if (!s.empty()) s += ",";
        s += std::to_string(kv.first) + ":";
        std::string list;
        for (uint64_t h : kv.second) {
            if (!list.empty()) list += ";";
            list += pdffcc::sigToHex(h);
        }
        s += list;
    }
    return s;
}

// metadata JSON 字符串键手术替换/插入(值 = hex/分号列表, 无 JSON 转义字符)
static std::string setMetaStrKey(const std::string& json, const std::string& key,
                                 const std::string& value) {
    std::string pat = "\"" + key + "\":\"";
    size_t p = json.find(pat);
    if (p != std::string::npos) {
        size_t vEnd = json.find('"', p + pat.size());
        if (vEnd != std::string::npos)
            return json.substr(0, p + pat.size()) + value + json.substr(vEnd);
    }
    size_t rb = json.rfind('}');
    if (rb == std::string::npos) return json;
    std::string prefix = json.substr(0, rb);
    if (prefix.size() > 1 && prefix.back() != '{')
        return prefix + ",\"" + key + "\":\"" + value + "\"}";
    return prefix + "\"" + key + "\":\"" + value + "\"}";
}

// under 槽判定: 层名剥 "P<n> " 页前缀后以 "底层矢量" 开头(bg 层之下的曲线层)
static bool layerIsUnder(const FccLayerIn& l) {
    std::string n = l.name;
    if (n.size() >= 3 && n[0] == 'P') {
        size_t d = 1;
        while (d < n.size() && n[d] >= '0' && n[d] <= '9') d++;
        if (d > 1 && d < n.size() && n[d] == ' ') n = n.substr(d + 1);
    }
    return n.rfind("底层矢量", 0) == 0;
}

// ------------------------------------------------ (#2944图像层) 层像素解码
// 优先宿主统一解码器(hostDecoder: avif/webp/png — 宿主重存工程后层条目为
// AVIF/WebP); 未注入(单测/无宿主)或调用失败 → 插件自解 PNG(本插件写的 PNG 为
// zlib stored 块 + 每行 filter0, 无需 inflate)。zipCache=.fcc 字节缓存(首调载入,
// 避免逐层重读工程文件)。
static bool decodeLayerPixels(std::string& zipCache, const std::string& fccPath,
                              const std::string& entry,
                              std::vector<uint8_t>& rgba, int& w, int& h) {
    rgba.clear();
    w = h = 0;
    if (entry.empty()) return false;
    if (zipCache.empty()) {
        std::vector<uint8_t> raw;
        if (!readAllBytes(fccPath, raw)) return false;
        zipCache.assign(raw.begin(), raw.end());
    }
    std::string ib;
    if (!pdffcc::readZipStore(zipCache, entry, ib) || ib.empty()) {
        fprintf(stderr, "[pdf-writeback] 像素条目缺失: %s\n", entry.c_str());
        return false;
    }
    if (pdfvec::hostDecoder()) {
        uint8_t* buf = nullptr;
        int dw = 0, dh = 0;
        if (pdfvec::hostDecoder()((const uint8_t*)ib.data(), (int)ib.size(), 0,
                                  &buf, &dw, &dh, nullptr, nullptr) &&
            buf && dw > 0 && dh > 0) {
            w = dw; h = dh;
            rgba.assign(buf, buf + (size_t)w * h * 4);   // 立即拷贝(缓冲仅本次调用有效)
            return true;
        }
    }
    if (ib.size() >= 24 && !memcmp(ib.data(), "\x89PNG", 4)) {
        w = (int)(((uint32_t)(uint8_t)ib[16] << 24) | ((uint32_t)(uint8_t)ib[17] << 16) |
                   ((uint32_t)(uint8_t)ib[18] << 8) | (uint32_t)(uint8_t)ib[19]);
        h = (int)(((uint32_t)(uint8_t)ib[20] << 24) | ((uint32_t)(uint8_t)ib[21] << 16) |
                   ((uint32_t)(uint8_t)ib[22] << 8) | (uint32_t)(uint8_t)ib[23]);
        if (w <= 0 || h <= 0) return false;
        std::string idat;
        size_t o = 8;
        while (o + 12 <= ib.size()) {
            uint32_t len = ((uint32_t)(uint8_t)ib[o] << 24) | ((uint32_t)(uint8_t)ib[o + 1] << 16) |
                           ((uint32_t)(uint8_t)ib[o + 2] << 8) | (uint32_t)(uint8_t)ib[o + 3];   // 大端
            if (o + 12 + (size_t)len > ib.size()) break;
            if (!memcmp(ib.data() + o + 4, "IDAT", 4)) idat.append(ib, o + 8, len);
            o = o + 12 + len;
        }
        if (idat.size() < 6) return false;
        std::vector<uint8_t> raw;
        const size_t tail = 4;        // adler32 尾
        {   // inflate: 本插件 PNG 用 zlibDeflateFixed(fixed-Huffman, 单 final 块;
            // 空数据为 stored final 块), 兼容 stored 多块(zlibStore)
            // deflate 位流 LSB-first(字节低位在前); Huffman 码 MSB-first(高有效位先到)
            size_t bitpos = 16;   // 跳过 zlib 2 字节头(0x78 0x01)
            const uint8_t* bd = (const uint8_t*)idat.data();
            const size_t dataBits = (idat.size() - tail) * 8;
            auto rb = [&](int n) -> uint32_t {   // 读 n 位(LSB-first)
                uint32_t v = 0;
                for (int i = 0; i < n; i++) {
                    if (bitpos >= dataBits) return 0xFFFFFFFF;
                    v |= (uint32_t)((bd[bitpos >> 3] >> (bitpos & 7)) & 1) << i;
                    bitpos++;
                }
                return v;
            };
            auto rcode = [&](int n) -> uint32_t {  // 读 n 位码(MSB-first 语义)
                uint32_t v = 0;
                for (int i = 0; i < n; i++) {
                    uint32_t b = rb(1);
                    if (b == 0xFFFFFFFF) return 0xFFFFFFFF;
                    v = (v << 1) | (b & 1);
                }
                return v;
            };
            // fixed len/dist 码表(RFC1951 3.2.5)
            static const uint16_t lenBase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
                                                 35,43,51,59,67,83,99,115,131,163,195,227,258};
            static const uint8_t lenExtra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
            static const uint16_t distBase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,
                                                  513,769,1025,1537,2049,3073,4097,6145,8193,12289,
                                                  16385,24577};
            static const uint8_t distExtra[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
            for (;;) {
                uint32_t bfin = rb(1);
                if (bfin == 0xFFFFFFFF) break;
                uint32_t bt0 = rb(1), bt1 = rb(1);   // BTYPE 低位先
                if (bt0 == 0xFFFFFFFF || bt1 == 0xFFFFFFFF) break;
                uint32_t btype = bt0 | (bt1 << 1);
                if (btype == 0) {   // stored: 跳到字节边界 + LEN/NLEN + 原始数据
                    bitpos = (bitpos + 7) & ~(size_t)7;
                    if ((bitpos >> 3) + 4 > idat.size() - tail) break;
                    size_t p = bitpos >> 3;
                    uint32_t len = (uint32_t)bd[p] | ((uint32_t)bd[p + 1] << 8);
                    uint32_t nlen = (uint32_t)bd[p + 2] | ((uint32_t)bd[p + 3] << 8);
                    p += 4;
                    if (nlen != (~len & 0xFFFF)) break;
                    if (p + len > idat.size() - tail) break;
                    raw.insert(raw.end(), bd + p, bd + p + len);
                    bitpos = (p + len) * 8;
                    if (bfin) break;
                    continue;
                }
                if (btype != 1) break;   // 仅 stored/fixed
                for (;;) {   // fixed 符号循环
                    uint32_t v7 = rcode(7);
                    if (v7 == 0xFFFFFFFF) return false;
                    uint32_t sym;
                    if (v7 < 0x18) sym = 256 + v7;              // EOB(0) / 257-279
                    else if (v7 <= 0x63) {                       // 8bit: lit 0-143 / 280-287
                        uint32_t b = rb(1);
                        if (b == 0xFFFFFFFF) return false;
                        uint32_t v8 = (v7 << 1) | (b & 1);
                        sym = (v8 < 0xC0) ? (v8 - 0x30) : (280 + (v8 - 0xC0));
                    } else {                                     // 9bit: lit 144-255
                        uint32_t lo = rb(2);
                        if (lo == 0xFFFFFFFF) return false;
                        sym = 144 + ((v7 << 2) | lo) - 0x190;
                    }
                    if (sym < 256) { raw.push_back((uint8_t)sym); continue; }
                    if (sym == 256) break;   // EOB
                    if (sym > 285) return false;
                    uint32_t li = sym - 257;
                    uint32_t len = lenBase[li];
                    if (lenExtra[li]) {
                        uint32_t e = rb(lenExtra[li]);
                        if (e == 0xFFFFFFFF) return false;
                        len += e;
                    }
                    uint32_t dc = rcode(5);
                    if (dc == 0xFFFFFFFF || dc > 29) return false;
                    uint32_t dist = distBase[dc];
                    if (distExtra[dc]) {
                        uint32_t e = rb(distExtra[dc]);
                        if (e == 0xFFFFFFFF) return false;
                        dist += e;
                    }
                    if (dist == 0 || dist > raw.size()) return false;
                    size_t s = raw.size() - dist;
                    for (uint32_t k = 0; k < len; k++) raw.push_back(raw[s + k]);
                }
                if (bfin) break;
            }
        }
        if (raw.size() != (size_t)h * (1 + (size_t)w * 4)) return false;
        rgba.resize((size_t)w * h * 4);
        for (int y = 0; y < h; y++) {
            const uint8_t* row = raw.data() + (size_t)y * (1 + (size_t)w * 4);
            if (row[0] != 0) return false;
            memcpy(rgba.data() + (size_t)y * w * 4, row + 1, (size_t)w * 4);
        }
        return true;
    }
    return false;
}

// (#2944) 写回后基线更新: .fcc zip 内 metadata.json 条目替换重打包(原子替换)
// + sidecar 同步({fccDir}/.fcc_cache/{名}.fcc.json — 镜像 saveFccProject 路径,
// 宿主下次保存工程自动嵌回 metadata → 基线在宿主重存后仍存活)
static bool updateBaselines(const std::string& fccPath, const std::string& metaJson,
                            const std::map<int, uint64_t>& newSigs,
                            const std::map<int, std::set<uint64_t>>& newObjs,
                            const std::map<int, std::vector<uint64_t>>& newImgs,
                            const std::map<int, std::set<uint64_t>>& newTexts) {
    std::string meta = metaJson;
    // 仅新基线非空或原键已存在时写入(annot 等无基线路径不插入空键)
    if (!newSigs.empty() || meta.find("\"pdf_page_sigs\"") != std::string::npos)
        meta = setMetaStrKey(meta, "pdf_page_sigs", buildPageSigsStr(newSigs));
    if (!newObjs.empty() || meta.find("\"pdf_obj_sigs\"") != std::string::npos)
        meta = setMetaStrKey(meta, "pdf_obj_sigs", buildObjSigsStr(newObjs));
    // (#2944图像层) 层背靠图像对象 hash(未成层者不在表内 = 永不被删)
    if (!newImgs.empty() || meta.find("\"pdf_img_sigs\"") != std::string::npos)
        meta = setMetaStrKey(meta, "pdf_img_sigs", buildImgSigsStr(newImgs));
    // (#2947文本层) 文本 run hash 基线(未捕获者不在表内 = 永不被删)
    if (!newTexts.empty() || meta.find("\"pdf_text_sigs\"") != std::string::npos)
        meta = setMetaStrKey(meta, "pdf_text_sigs", buildObjSigsStr(newTexts));
    if (meta == metaJson) return true;
    std::vector<uint8_t> raw;
    if (!readAllBytes(fccPath, raw)) return false;
    std::vector<pdffcc::ZipEntry> entries;
    if (!pdffcc::readZipStoreAll(std::string(raw.begin(), raw.end()), entries)) return false;
    bool found = false;
    for (auto& e : entries) {
        if (e.name != "metadata.json") continue;
        e.data = meta;
        e.crc = pdffcc::crc32Calc(meta.data(), meta.size());
        found = true;
        break;
    }
    if (!found) return false;
    std::string zip = pdffcc::buildZipStore(entries);
    std::string tmp = fccPath + ".meta.tmp";
    {
#ifdef _WIN32
        FILE* tf = _wfopen(toWide(tmp).c_str(), L"wb");
#else
        FILE* tf = fopen(tmp.c_str(), "wb");
#endif
        if (!tf) return false;
        size_t wn = fwrite(zip.data(), 1, zip.size(), tf);
        fclose(tf);
        if (wn != zip.size()) { remove(tmp.c_str()); return false; }
    }
    if (!replaceFile(tmp, fccPath)) { remove(tmp.c_str()); return false; }
    std::string dir, fname = fccPath;
    auto slash = fccPath.find_last_of("/\\");
    if (slash != std::string::npos) { dir = fccPath.substr(0, slash); fname = fccPath.substr(slash + 1); }
    std::string sidecarDir = (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache");
#ifdef _WIN32
    std::wstring ws = toWide(sidecarDir);
    if (!ws.empty()) CreateDirectoryW(ws.c_str(), nullptr);   // 已存在无害
#endif
    std::string sidecar = sidecarDir + "/" + fname + ".fcc.json";
#ifdef _WIN32
    FILE* sf = _wfopen(toWide(sidecar).c_str(), L"wb");
#else
    FILE* sf = fopen(sidecar.c_str(), "wb");
#endif
    if (sf) {
        fwrite(meta.data(), 1, meta.size(), sf);
        fclose(sf);
    }
    return true;
}

// (#14960/#2944) 源 PDF 原始页数: pdf_pages 基准最大页号+1(空表=0 → 调用方回退)
static int pageCount0(const std::vector<PageDim>& dims) {
    int mx = -1;
    for (const auto& d : dims) mx = std::max(mx, d.page);
    return mx + 1;
}

// ------------------------------------------------ 主流程(#2944 按图层 page 归宿分组建写回)
bool writebackFccToPdf(const std::string& fccPath,
                       const std::string& mode,
                       const std::string& overridePdf,
                       std::string* outPdfPath,
                       WritebackStats* outStats) {
    WritebackStats stats;
    bool ok = false;
    std::string resultPdf;
    do {
        // 1. 读工程(stack.xml 曲线 + metadata; 零像素解码)
        FccProjectIn proj;
        if (!pdffcc::loadFccProjectCurves(fccPath, proj)) break;
        // 2. 源 PDF/dpi/entryPage + 逐页 pt 基准(metadata pdf_pages)
        std::string pdfPath = overridePdf;
        if (pdfPath.empty())
            jsonGetString(proj.metadataJson, "fcc_edit_source", pdfPath);
        if (pdfPath.empty()) break;
        int entryPage = (int)jsonGetNumber(proj.metadataJson, "pdf_page", 0);
        double dpi = jsonGetNumber(proj.metadataJson, "pdf_dpi", 96.0);
        if (dpi <= 1.0) dpi = 96.0;
        double metaWPt = jsonGetNumber(proj.metadataJson, "pdf_canvas_pt_w", 0);
        double metaHPt = jsonGetNumber(proj.metadataJson, "pdf_canvas_pt_h", 0);
        std::vector<PageDim> pageDims;
        jsonGetPages(proj.metadataJson, pageDims);
        auto dimFor = [&](int page) -> std::pair<double, double> {
            for (const auto& d : pageDims)
                if (d.page == page && d.wPt > 0 && d.hPt > 0) return {d.wPt, d.hPt};
            if (page == entryPage && metaWPt > 0 && metaHPt > 0) return {metaWPt, metaHPt};
            return {0, 0};   // 未知 → 按实际页尺寸(载入页后取)
        };
        // (#2944) 写回基线: 页签名(未编辑页整页跳过) + captured 对象 hash 集
        // (z 序重建删除范围); 无基线(旧工程) → legacy 全捕获回退(不可提取对象仍保留)
        std::map<int, uint64_t> baseSigs;
        std::map<int, std::set<uint64_t>> baseObjs;
        jsonGetPageSigs(proj.metadataJson, baseSigs);
        jsonGetObjSigs(proj.metadataJson, baseObjs);
        // (#2944图像层) 层背靠图像对象 hash 基线(逐页列表, 多重集配对)
        std::map<int, std::vector<uint64_t>> baseImgs, newImgs;
        jsonGetImgSigs(proj.metadataJson, baseImgs);
        newImgs = baseImgs;
        // (#2947文本层) 文本 run hash 基线(提取时捕获的文本对象; 不在表=不动)
        std::map<int, std::set<uint64_t>> baseTexts;
        jsonGetTextSigs(proj.metadataJson, baseTexts);
        std::map<int, std::set<uint64_t>> newTexts(baseTexts);
        bool haveBaseline = !baseSigs.empty();
        // 写回后新基线(未触碰页保留原值 → 幂等)
        std::map<int, uint64_t> newSigs(baseSigs);
        std::map<int, std::set<uint64_t>> newObjs(baseObjs);
        std::string fccZipCache;   // (#2944图像层) .fcc 字节缓存(图像像素按需解码用)
        // (#14960/#2944) 源 PDF 原始页数 = pdf_pages 基准页数(提取时全页记录);
        // 文档当前页数多出的 = 上轮已写入的插入页(重存时按锚点定位, 不再 New)
        int originalCount = pageCount0(pageDims);
        // 3. 图层按 page 归宿分组(底→顶序保持; page<0 → entryPage)
        std::map<int, std::vector<const FccLayerIn*>> groups;
        for (const auto& l : proj.layers) {
            int pg = l.page >= 0 ? l.page : entryPage;
            if (pg < 0) pg = 0;
            groups[pg].push_back(&l);
        }
        // (#14960) 「插入的新页」锚点链(宿主随工程 metadata 持久化): id → 锚点页id(-1=末尾)
        std::map<int, int> anchors;
        jsonGetInsertAnchors(proj.metadataJson, anchors);
        // 4. 读 PDF + 逐页写回(单次 SaveAsCopy)
        std::vector<uint8_t> pdfBytes;
        if (!readAllBytes(pdfPath, pdfBytes)) break;
        std::lock_guard<std::mutex> lk(*pdfvec::pdfvecLock());
        pdfvec::ensurePdfiumInit();
        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdfBytes.data(), (int)pdfBytes.size(), nullptr);
        if (!doc) break;
        do {
            int pageCount = FPDF_GetPageCount(doc);
            if (originalCount <= 0 || originalCount > pageCount) originalCount = pageCount;
            bool annotMode = (mode == "annot");
            bool genFailed = false;
            // 「插入的新页」几何: 工程画布像素 → pt(metadata dpi 反算)
            double canvasWPt = (proj.canvasW > 0) ? proj.canvasW * 72.0 / dpi : 0;
            double canvasHPt = (proj.canvasH > 0) ? proj.canvasH * 72.0 / dpi : 0;
            // (#14960) 显式 id→文档index 布局: 真实页按原序, 插入页按锚点链插到
            // 锚点页**之前**(锚点可为另一插入id → id升序处理天然链式成立)。
            // 必须显式布局: 中途插页使后续原页 index+1, 直接用旧 page id 当
            // FPDF_LoadPage 的 index 在多插入页时必然写错页。
            std::vector<int> layout;
            layout.reserve(pageCount + groups.size());
            for (int i = 0; i < originalCount; i++) layout.push_back(i);   // 真实页原序
            // 插入页集合(锚点链, id 升序): 首存=FPDFPage_New 新建; 重存=文档已占位
            // (上轮写入)按锚点定位 LoadPage; 无组的上轮插入页也须占位(否则错位)
            std::set<int> insertIds;
            for (auto& kv : groups)
                if (kv.first >= originalCount) insertIds.insert(kv.first);
            for (auto& kv : anchors)
                if (kv.first >= originalCount) insertIds.insert(kv.first);
            for (int id : insertIds) {
                size_t pos = layout.size();            // 无锚点/锚点失效 → 末尾
                auto it = anchors.find(id);
                if (it != anchors.end() && it->second >= 0) {
                    auto ap = std::find(layout.begin(), layout.end(), it->second);
                    if (ap != layout.end()) pos = (size_t)(ap - layout.begin());
                }
                layout.insert(layout.begin() + pos, id);
            }
            for (size_t li = 0; li < layout.size(); li++) {
                int id = layout[li];
                auto git = groups.find(id);
                if (git == groups.end() || git->second.empty())
                    continue;   // 该页无图层 → 不动
                bool isNew = id >= pageCount;
                // (#2944) 页签名与基线一致 = 未编辑页 → 整页跳过(不载入/不重建, 字节不动)
                uint64_t curSig = pdffcc::fccPageSigFromLayers(git->second);
                if (!annotMode && !isNew && haveBaseline) {
                    auto bs = baseSigs.find(id);
                    if (bs != baseSigs.end() && bs->second == curSig) {
                        stats.pagesUnmodified++;
                        continue;
                    }
                }
                FPDF_PAGE pg = nullptr;
                if (isNew) {
                    // (#14960) 「插入的新页」: FPDFPage_New(doc, idx, w, h) 的 page_index
                    // 是"suggested index", 界内即在 idx 处插入(仅超界才落 L+1 —
                    // fpdf_edit.h:104-120) → 新页落在锚点页之前; 尺寸=工程画布(pt)
                    pg = FPDFPage_New(doc, (int)li, canvasWPt, canvasHPt);
                    if (!pg) { stats.pagesSkipped++; continue; }
                    stats.pagesCreated++;
                } else {
                    pg = FPDF_LoadPage(doc, (int)li);
                    if (!pg) { stats.pagesSkipped++; continue; }
                }
                double wPt = 0, hPt = 0;
                if (isNew) { wPt = canvasWPt; hPt = canvasHPt; }
                else {
                    auto dims = dimFor(id); wPt = dims.first; hPt = dims.second;
                    if (wPt <= 0 || hPt <= 0) {
                        wPt = FPDF_GetPageWidth(pg);
                        hPt = FPDF_GetPageHeight(pg);
                    }
                }
                if (wPt <= 0 || hPt <= 0) {
                    FPDF_ClosePage(pg); stats.pagesSkipped++; continue;
                }
                if (annotMode) {
                    // ---- 批注模式: 原内容不动, 曲线叠加批注 ----
                    for (const auto* l : git->second) {
                        if (!l->visible || l->type != "curve") continue;
                        for (const auto& c : l->curves) {
                            if (buildAnnot(pg, c, wPt, hPt, dpi)) stats.annotsWritten++;
                        }
                    }
                } else {
                    // ---- (#2944) objects 模式: 保真重建 ----
                    // pdfium 内容流机制(实测): 页对象钉死其来源流 — 解析对象重插
                    // 仍回原流重排, API 新建对象追加到末尾新流; 渲染序=流序。故:
                    //   · 未捕获对象(text/无层图像)=middle 永不删除 → 原 z 原样保留;
                    //   · under 槽曲线未改(hash 相等) → 原对象原样保留(z 完美:
                    //     白底矩形仍在文字下方 — 单趟重建必压顶=z 反转根因);
                    //   · (#2944图像层) 未编辑图像对象(基线 hash 命中+摆放未变+像素
                    //     未改)原样保留; 已编辑/移动/隐藏 → 删原对象并用层像素重建;
                    //   · 仅重建[已改 under 曲线][over 曲线][待重建图像]按层序插入
                    //     (渲染于保留内容之上 — pdfium 新建对象追加流所限)。
                    std::set<uint64_t> baseSet;
                    if (haveBaseline) {
                        auto bo = baseObjs.find(id);
                        if (bo != baseObjs.end()) baseSet = bo->second;
                    }
                    bool legacyCapture = !haveBaseline;
                    // (#2944图像层) 该页有无图像层: 无(旧工程) → 图像对象视为未捕获,
                    // 完全不参与删除/重建(保真底线: 绝不动用户图像对象)
                    bool pageHasImgLayers = false;
                    for (const auto* l : git->second)
                        if (l->image) { pageHasImgLayers = true; break; }
                    const double pxPerPt = dpi / 72.0;
                    int cwPix = 0, chPix = 0;
                    {
                        for (const auto& d : pageDims)
                            if (d.page == id && d.cw > 0 && d.ch > 0) { cwPix = d.cw; chPix = d.ch; break; }
                        if (cwPix <= 0 || chPix <= 0) {   // 旧 metadata: 按 dpi 反算(同提取截断)
                            cwPix = (int)(wPt * dpi / 72.0 + 0.5);
                            chPix = (int)(hPt * dpi / 72.0 + 0.5);
                            if (cwPix > 8192) cwPix = 8192;
                            if (chPix > 8192) chPix = 8192;
                            if (cwPix < 1) cwPix = 1;
                            if (chPix < 1) chPix = 1;
                        }
                    }
                    auto canvasToPagePx = [&](double v, int canvasDim, int pageDim) -> double {
                        return canvasDim > 0 ? v * (double)pageDim / (double)canvasDim : v;
                    };
                    // 顶层对象全量分类(z 序): under 区=首个不可提取对象之前
                    struct ObjInfo {
                        FPDF_PAGEOBJECT obj;
                        bool extractable, captured, underZone;
                        uint64_t hash;
                    };
                    std::vector<ObjInfo> infos;
                    std::vector<pdffcc::FccCurve> pageUnderCurves;   // under 区对象曲线(z 序串联)
                    // (#2944图像层) 页侧图像对象现状(hash 与提取侧同函数同画布基准);
                    // state: 0=未配对(不删) 1=配对保留 2=待删
                    struct ImgObjRec { FPDF_PAGEOBJECT obj; uint64_t hash; int state; };
                    std::vector<ImgObjRec> imgObjs;
                    bool seenOther = false;
                    {
                        int nObj = FPDFPage_CountObjects(pg);
                        for (int i = 0; i < nObj; i++) {
                            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pg, i);
                            if (!obj) continue;
                            if (pdfvec::objIsImage(obj)) {
                                if (pageHasImgLayers) {
                                    pdfvec::PageImage im;
                                    uint64_t h = 0;
                                    if (pdfvec::extractImageObj(doc, pg, obj, wPt, hPt, cwPix,
                                                                chPix, dpi, i, !seenOther, im))
                                        h = im.hash;
                                    imgObjs.push_back({obj, h, 0});
                                }
                                seenOther = true;
                                continue;
                            }
                            bool ext = pdfvec::objExtractable(obj);
                            bool cap = false;
                            uint64_t h = 0;
                            if (ext) {
                                std::vector<pdffcc::FccCurve> tmp;
                                pdfvec::ExtractStats dst;   // 局部统计(不并入全局)
                                pdfvec::extractObjCurves(obj, wPt, hPt, dpi, tmp, &dst);
                                h = pdffcc::fccCurvesQuantHash(tmp);
                                cap = legacyCapture || baseSet.count(h) != 0;
                                if (!seenOther)
                                    pageUnderCurves.insert(pageUnderCurves.end(),
                                                           std::make_move_iterator(tmp.begin()),
                                                           std::make_move_iterator(tmp.end()));
                            } else {
                                seenOther = true;
                            }
                            infos.push_back({obj, ext, cap, !seenOther && ext, h});
                        }
                    }
                    // (#2947文本层) 当前页文本对象 live runs(对象侧调用须在任何
                    // RemoveObject 之前; liveObj 供写回"先集后删"防索引漂移)
                    std::vector<pdftxt::ExtractedRun> liveRuns;
                    {
                        FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
                        if (tp) {
                            pdftxt::PageText ptxt;
                            pdftxt::TextExtractStats tst;
                            pdftxt::extractLoadedPageText(pg, tp, ptxt, &tst);
                            liveRuns = std::move(ptxt.runs);
                            FPDFText_ClosePage(tp);
                        }
                    }
                    // 组内曲线层分槽(层序底→顶保 z 序): "底层矢量"→under, 其余→over
                    // 组内可见"底层矢量"曲线(under 槽未改判定用; 重建改走统一层序插入)
                    std::vector<const std::vector<FccCurve>*> underCs;
                    for (const auto* l : git->second) {
                        if (!l->visible || l->type != "curve" || l->curves.empty()) continue;
                        if (layerIsUnder(*l)) underCs.push_back(&l->curves);
                    }
                    // under 槽未改判定: 页侧 under 区曲线 hash == 工程侧 under 槽曲线 hash
                    // (相等 → 原对象原样保留 = z 完美; 不等 → 已改, 删除重建[退化到
                    // 保留内容之上 — pdfium 新建对象追加流所限])
                    std::vector<pdffcc::FccCurve> fccUnderCurves;
                    for (const auto* cs : underCs)
                        fccUnderCurves.insert(fccUnderCurves.end(), cs->begin(), cs->end());
                    bool underPreserve =
                        pdffcc::fccCurvesQuantHash(pageUnderCurves) ==
                        pdffcc::fccCurvesQuantHash(fccUnderCurves);
                    // ---- (#2944图像层) 配对/编辑判定/像素解码(删除前完成; 解码失败 →
                    // 原对象回退保留不删) ----
                    struct ImgJob {
                        const FccLayerIn* layer;
                        std::vector<uint8_t> rgba;
                        int w = 0, h = 0;
                        FS_MATRIX mat;
                    };
                    std::vector<ImgJob> imgJobs;
                    std::map<const FccLayerIn*, size_t> jobIdx;
                    std::vector<uint64_t> newImgList;   // 写回后"层背靠"图像对象 hash(幂等基线)
                    auto imgPlacementChanged = [](const FccLayerIn& l) -> bool {
                        // x/y 持久化为 int floor → 容差 1.01px(亚像素移动视为未动)
                        if (std::fabs(l.offX - l.imgBaseOffX) > 1.01) return true;
                        if (std::fabs(l.offY - l.imgBaseOffY) > 1.01) return true;
                        if (l.imgBaseScaleX > 0 && std::fabs(l.scaleX / l.imgBaseScaleX - 1.0) > 1e-3) return true;
                        if (l.imgBaseScaleY > 0 && std::fabs(l.scaleY / l.imgBaseScaleY - 1.0) > 1e-3) return true;
                        return false;
                    };
                    if (pageHasImgLayers) {
                        auto bit = baseImgs.find(id);
                        if (bit == baseImgs.end())
                            fprintf(stderr, "[pdf-writeback] p%d 有图像层但无 pdf_img_sigs 基线(旧工程?) → 页图像对象不动\n", id + 1);
                        const std::vector<uint64_t>* baseImgList =
                            bit == baseImgs.end() ? nullptr : &bit->second;
                        for (const auto* l : git->second) {
                            if (!l->image) continue;
                            uint64_t want = l->imgHash.empty() ? 0 : strtoull(l->imgHash.c_str(), nullptr, 16);
                            int match = -1;
                            for (size_t k = 0; k < imgObjs.size(); k++) {
                                if (imgObjs[k].state != 0) continue;
                                if (imgObjs[k].hash == want) { match = (int)k; break; }
                            }
                            bool edited = l->imgEdited || imgPlacementChanged(*l);
                            if (match >= 0 && !edited) {
                                imgObjs[match].state = l->visible ? 1 : 2;   // 保留/隐藏→删
                                if (l->visible) newImgList.push_back(imgObjs[match].hash);
                            } else if (match >= 0) {
                                imgObjs[match].state = 2;                     // 编辑/移动→删重建
                            }
                            if (!edited || !l->visible) continue;
                            // 重建: 解码层像素(原生 RGBA) → 新对象矩阵
                            ImgJob job;
                            job.layer = l;
                            if (!decodeLayerPixels(fccZipCache, fccPath, l->src, job.rgba, job.w, job.h)) {
                                if (match >= 0) {   // 回退: 原对象保留(编辑未写回, 内容不丢)
                                    imgObjs[match].state = 1;
                                    newImgList.push_back(imgObjs[match].hash);
                                }
                                fprintf(stderr, "[pdf-writeback] p%d 图像层\"%s\"像素解码失败 → 原对象保留\n",
                                        id + 1, l->name.c_str());
                                continue;
                            }
                            pdfvec::PageImage base;
                            base.bboxX = canvasToPagePx(l->imgBaseOffX, proj.canvasW, cwPix);
                            base.bboxY = canvasToPagePx(l->imgBaseOffY, proj.canvasH, chPix);
                            double sxm = 1.0, sym = 1.0;
                            {   // 原页矩阵(pt); 缺失 → 按当前摆放构造(轴对齐近似, 忽略旋转)
                                double m[6] = {1, 0, 0, 1, 0, 0};
                                bool ok = l->imgMat.size() >= 11;
                                if (ok) {
                                    size_t q = 0;
                                    for (int v = 0; v < 6; v++) {
                                        m[v] = atof(l->imgMat.c_str() + q);
                                        size_t comma = l->imgMat.find(',', q);
                                        if (v < 5 && comma == std::string::npos) { ok = false; break; }
                                        q = (comma == std::string::npos) ? l->imgMat.size() : comma + 1;
                                    }
                                }
                                if (ok) {
                                    for (int v = 0; v < 6; v++) base.mat[v] = m[v];
                                    sxm = l->imgBaseScaleX > 0 ? l->scaleX / l->imgBaseScaleX : 1.0;
                                    sym = l->imgBaseScaleY > 0 ? l->scaleY / l->imgBaseScaleY : 1.0;
                                } else {
                                    const double offXp = canvasToPagePx(l->offX, proj.canvasW, cwPix);
                                    const double offYp = canvasToPagePx(l->offY, proj.canvasH, chPix);
                                    base.mat[0] = l->scaleX * job.w / pxPerPt;
                                    base.mat[3] = l->scaleY * job.h / pxPerPt;
                                    base.mat[4] = offXp / pxPerPt;
                                    base.mat[5] = hPt - offYp / pxPerPt - base.mat[3];
                                    base.bboxX = offXp; base.bboxY = offYp;
                                }
                            }
                            const double offXp = canvasToPagePx(l->offX, proj.canvasW, cwPix);
                            const double offYp = canvasToPagePx(l->offY, proj.canvasH, chPix);
                            job.mat = pdfvec::imageMatrixFromPlacement(base, offXp, offYp,
                                                                      sxm, sym, pxPerPt);
                            jobIdx[l] = imgJobs.size();
                            imgJobs.push_back(std::move(job));
                        }
                        // 基线内未被任何层配对 = 层被用户删除 → 对象删除
                        if (baseImgList) {
                            for (auto& r : imgObjs) {
                                if (r.state != 0) continue;
                                if (std::find(baseImgList->begin(), baseImgList->end(), r.hash) !=
                                    baseImgList->end())
                                    r.state = 2;
                            }
                        }
                    }
                    // ---- 删除(captured 曲线 + 判删图像) → 按层序(底→顶)统一重建 ----
                    bool rebuildOk = true;
                    for (const auto& oi : infos) {
                        if (!oi.extractable) continue;                 // middle: 永不删除
                        if (!oi.captured) continue;                    // kept: 原样保留
                        if (underPreserve && oi.underZone) continue;   // under 未改: 保留
                        if (!FPDFPage_RemoveObject(pg, oi.obj)) { rebuildOk = false; break; }
                        stats.pathsRemoved++;
                    }
                    for (const auto& r : imgObjs) {   // (#2944图像层) 判删图像对象
                        if (r.state != 2) continue;
                        if (!FPDFPage_RemoveObject(pg, r.obj)) { rebuildOk = false; break; }
                        stats.pathsRemoved++;
                    }
                    if (rebuildOk) {
                        auto insertOne = [&](FPDF_PAGEOBJECT obj) -> bool {
                            if (FPDFPage_InsertObject(pg, obj)) return true;
                            FPDFPageObj_Destroy(obj);   // 失败销毁防泄漏(不落盘, 原子中止)
                            return false;
                        };
                        // (#2944) 统一按层序(底→顶)插入: under 曲线(未保留时) → 图像
                        // (重建计划内) → over 曲线; 重建内容间相对 z 序=工程层序
                        for (const auto* l : git->second) {
                            if (!l->visible) continue;
                            if (l->type == "curve") {
                                if (l->curves.empty()) continue;
                                if (underPreserve && layerIsUnder(*l)) continue;   // 原对象保留
                                for (const auto& c : l->curves) {
                                    FPDF_PAGEOBJECT obj = buildPathObject(c, wPt, hPt, dpi);
                                    if (!obj || !insertOne(obj)) { rebuildOk = false; break; }
                                    stats.objectsWritten++;
                                }
                            } else if (l->image) {
                                auto ji = jobIdx.find(l);
                                if (ji == jobIdx.end()) continue;      // 未编辑: 原对象保留
                                const ImgJob& job = imgJobs[ji->second];
                                FPDF_PAGEOBJECT iobj = FPDFPageObj_NewImageObj(doc);
                                if (!iobj) { rebuildOk = false; break; }
                                // RGBA → BGRA 位图(Stride=4*w, 自管缓冲)
                                std::vector<uint8_t> bgra((size_t)job.w * job.h * 4);
                                for (size_t mi = 0; mi < (size_t)job.w * job.h; mi++) {
                                    bgra[mi * 4 + 0] = job.rgba[mi * 4 + 2];
                                    bgra[mi * 4 + 1] = job.rgba[mi * 4 + 1];
                                    bgra[mi * 4 + 2] = job.rgba[mi * 4 + 0];
                                    bgra[mi * 4 + 3] = job.rgba[mi * 4 + 3];
                                }
                                FPDF_BITMAP bmp = FPDFBitmap_CreateEx(job.w, job.h, FPDFBitmap_BGRA,
                                                                      bgra.data(), job.w * 4);
                                bool okBmp = bmp &&
                                    FPDFImageObj_SetBitmap(&pg, 1, iobj, bmp);
                                if (bmp) FPDFBitmap_Destroy(bmp);   // PDFium SetBitmap 内部拷贝
                                if (!okBmp) { FPDFPageObj_Destroy(iobj); rebuildOk = false; break; }
                                if (!FPDFImageObj_SetMatrix(iobj, job.mat.a, job.mat.b,
                                                            job.mat.c, job.mat.d, job.mat.e,
                                                            job.mat.f) ||
                                    !insertOne(iobj)) { rebuildOk = false; break; }
                                stats.objectsWritten++;
                                // (#2944图像层) 新建对象入"层背靠"基线: 与提取同函数
                                // 同画布基准重提 hash → 下轮保存幂等配对
                                pdfvec::PageImage ni;
                                if (pdfvec::extractImageObj(doc, pg, iobj, wPt, hPt, cwPix,
                                                            chPix, dpi, 0, false, ni))
                                    newImgList.push_back(ni.hash);
                            }
                            if (!rebuildOk) break;
                        }
                    }
                    if (!rebuildOk) {
                        // 重建失败: 原子中止(不 save, 源文件字节不动, kept/内容不丢)
                        genFailed = true;
                        FPDF_ClosePage(pg);
                        break;
                    }
                    // ---- (#2947文本层) 文本对象写回(矢量重建后; 未编辑框原对象
                    // 保留字节级不动, 已编辑/新建/删除框 → 真实 PDF 文本对象) ----
                    bool pageHasTextLayers = false;
                    std::vector<pdftxt::TextBox> pageBoxes;
                    for (const auto* l : git->second) {
                        if (l->type != "text") continue;
                        pageHasTextLayers = true;
                        if (!l->visible || l->textboxes.empty()) continue;
                        std::vector<pdftxt::TextBox> bs;
                        if (pdftxt::parseTextBoxesAttr(l->textboxes, bs))
                            pageBoxes.insert(pageBoxes.end(), bs.begin(), bs.end());
                    }
                    if (pageHasTextLayers || !liveRuns.empty()) {
                        std::set<uint64_t> baseTextSet;
                        auto bt = baseTexts.find(id);
                        if (bt != baseTexts.end()) baseTextSet = bt->second;
                        pdftxt::TextWritebackStats tst;
                        bool twOk = pdftxt::writePageTextObjects(doc, pg, wPt, hPt, dpi,
                                                                 pageBoxes, liveRuns,
                                                                 baseTextSet, &tst);
                        fprintf(stderr, "[pdf-writeback][dbg] p%d 文本写回: %s "
                                        "kept=%d rm=%d w=%d new=%d edit=%d fail=%d\n",
                                id, twOk ? "ok" : "FAIL", tst.runsKept, tst.runsRemoved,
                                tst.textObjectsWritten, tst.boxesNew, tst.boxesEdited,
                                tst.buildFail);   // [dbg]
                        if (!twOk) {
                            genFailed = true;
                            FPDF_ClosePage(pg);
                            break;
                        }
                        // (#2947) 新基线: 当前页文本 run hash 重提(写回后状态)
                        std::set<uint64_t> pageTextSigs;
                        FPDF_TEXTPAGE tp2 = FPDFText_LoadPage(pg);
                        if (tp2) {
                            pdftxt::PageText pt2;
                            pdftxt::TextExtractStats ts2;
                            pdftxt::extractLoadedPageText(pg, tp2, pt2, &ts2);
                            for (const auto& r : pt2.runs) pageTextSigs.insert(r.hash);
                            FPDFText_ClosePage(tp2);
                        }
                        newTexts[id] = std::move(pageTextSigs);
                    }
                    // 新基线: 当前页签名 + 重建页重提对象 hash(同 wPt/hPt = 提取侧)
                    newSigs[id] = curSig;
                    newImgs[id] = std::move(newImgList);   // (#2944图像层) 层背靠图像基线
                    {
                        std::set<uint64_t> pageObjs;
                        int rn = FPDFPage_CountObjects(pg);
                        for (int i = 0; i < rn; i++) {
                            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(pg, i);
                            if (!obj || !pdfvec::objExtractable(obj)) continue;
                            std::vector<pdffcc::FccCurve> tmp;
                            pdfvec::ExtractStats dst;
                            pdfvec::extractObjCurves(obj, wPt, hPt, dpi, tmp, &dst);
                            pageObjs.insert(pdffcc::fccCurvesQuantHash(tmp));
                        }
                        newObjs[id] = std::move(pageObjs);
                    }
                }
                if (!FPDFPage_GenerateContent(pg)) {
                    genFailed = true; FPDF_ClosePage(pg); break;
                }
                FPDF_ClosePage(pg);
                stats.pagesWritten++;
            }
            if (genFailed) break;
            // (#2944) 0 页重写: 未编辑会话(全部整页跳过) → 不落盘, 源文件字节不动
            if (stats.pagesWritten == 0) {
                if (stats.pagesUnmodified > 0) { resultPdf = pdfPath; ok = true; }
                break;
            }
            // ---- SaveAsCopy → 临时文件 → 原子替换 ----
            std::string tmpPath = pdfPath + ".fccwb.tmp";
            {
                FILE* tf = nullptr;
#ifdef _WIN32
                tf = _wfopen(toWide(tmpPath).c_str(), L"wb");
#else
                tf = fopen(tmpPath.c_str(), "wb");
#endif
                if (!tf) break;
                FileWriterCtx ctx;
                ctx.f = tf;
                memset(&ctx.fw, 0, sizeof ctx.fw);
                ctx.fw.version = 1;
                ctx.fw.WriteBlock = fileWriteBlock;
                bool saved = FPDF_SaveAsCopy(doc, &ctx.fw, 0) != 0;
                fclose(tf);
                if (!saved || !ctx.ok) {
                    remove(tmpPath.c_str());
                    break;
                }
            }
            if (!replaceFile(tmpPath, pdfPath)) {
                remove(tmpPath.c_str());
                break;
            }
            // (#2944) 基线更新(.fcc metadata 条目重打包 + sidecar 同步)
            // → 幂等: 下次未编辑保存 = 0 页重写, 文件字节不动
            if (!updateBaselines(fccPath, proj.metadataJson, newSigs, newObjs, newImgs, newTexts))
                fprintf(stderr, "[pdf-writeback] 基线更新失败(幂等降级): %s\n", fccPath.c_str());
            resultPdf = pdfPath;
            ok = true;
        } while (false);
        FPDF_CloseDocument(doc);
    } while (false);
    if (outStats) *outStats = stats;
    if (outPdfPath) *outPdfPath = resultPdf;
    return ok;
}

bool hasPdfEditSource(const std::string& fccPath, std::string* outPdfPath, int* outPage) {
    FccProjectIn proj;
    if (!pdffcc::loadFccProjectCurves(fccPath, proj)) return false;
    std::string p;
    if (!jsonGetString(proj.metadataJson, "fcc_edit_source", p) || p.empty()) return false;
    if (outPdfPath) *outPdfPath = p;
    if (outPage) *outPage = (int)jsonGetNumber(proj.metadataJson, "pdf_page", 0);
    return true;
}

} // namespace pdfwb
