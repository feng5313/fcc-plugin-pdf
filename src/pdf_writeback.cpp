// pdf_writeback.cpp — fcc→PDF 写回实现
// objects 模式(#2968 分段配对): 页签名跳过未编辑页 + curve 层按 fcc_objsegs 段切子集
//   hash 与页侧对象 hash 配对(未编辑段原地保留 z 完美 / 被改段·隐藏层·增删曲线层
//   的对象删原重建于末尾) + 图像对象逐层配对重建 + 文本对象按框判定 →
//   GenerateContent → SaveAsCopy 临时文件 → 原子替换 → 基线更新(.fcc metadata +
//   sidecar) → 幂等
// annot 模式: 内容不动 → R:→SQUARE/其余→INK 批注叠加
#include "pdf_writeback.h"
#include "pdf_vector_extract.h"
#include "pdf_vec_internal.h"
#include "pdf_text_extract.h"
#include "pdf_text_writeback.h"
#include "pdf_pdfium_engine.h"
#include "pdf_paths.h"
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

// (#15332) 原生工程(metadata 无 fcc_edit_source)另存为.pdf 的导出 dpi 回退:
// 150 = 编辑画布↔看图口径(kEditDpi 同源) → 导出后再进 fcc 像素可比;
// 派生工程的 96 回退语义不变(仅新建导出路径使用本值)
static constexpr double kNativeExportDpi = 150.0;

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
    FILE* f = _wfopen(pdfpaths::pdfWideFromUtf8(utf8Path).c_str(), L"rb");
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
    return pdfpaths::pdfWideFromUtf8(u8);   // 统一 UTF-8→宽(非Win逐字节, 与旧行为一致)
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

// (#2968 分段配对依据) 层段曲线量化 hash 与页侧对象 hash 同函数同基准 → 相等即
// "该对象未编辑"(原对象原地保留, z 完美)。单对象层缺省 segs=隐式一段(兼容 #2967
// 逐对象工程, 行为逐位一致); 多对象层段不对齐 → 整层重建(等价旧聚合兜底)。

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
    const bool isPng = ib.size() >= 24 && !memcmp(ib.data(), "\x89PNG", 4);
    if (isPng) {
        // (#2966) 自写 PNG 解码提取为公共 pdffcc::decodePngRgba(单测共用,
        // 行为逐位不变: inflate 兼容 stored/fixed 单 final 块 + 每行 filter0)
        if (pdffcc::decodePngRgba(ib, rgba, w, h)) return true;
    }
    // (#15332) 全部路径失败: 打条目名+首8字节hex签名+失败路径, 调用方
    // "像素解码失败→原对象保留"可定位原因(webp/avif 条目遇宿主解码器
    // 未注入 = pluginInit 未注册 host->decode_image_memory)
    char sig[24] = {0};
    for (int i = 0; i < 8 && i < (int)ib.size(); i++)
        snprintf(sig + i * 2, 3, "%02x", (unsigned)(uint8_t)ib[i]);
    fprintf(stderr, "[pdf-writeback] 层像素解码失败: 条目=%s 首8字节=%s (%s)\n",
            entry.c_str(), sig,
            isPng ? "PNG自解失败"
                  : pdfvec::hostDecoder() ? "宿主解码器失败,非PNG"
                                          : "宿主解码器未注入,非PNG");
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
    if (!found) {
        // (#15332) 原生工程可无 metadata.json 条目(宿主普通工程) → 新建 STORED
        // 条目(尾部, 同主工程条目序惯例); 无条目注入失败 → 二次导出无法幂等
        pdffcc::ZipEntry me;
        me.name = "metadata.json";
        me.data = meta;
        me.crc = pdffcc::crc32Calc(meta.data(), meta.size());
        entries.push_back(std::move(me));
    }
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
        // (#15332) 原生工程(metadata 无 fcc_edit_source, 条目可整缺) → 新建
        // 文档路径: 目标=overridePdf, FPDF_CreateNewDocument 整份重建覆盖
        // (忽略目标已有内容); 派生工程现行为逐字不变。
        std::string pdfPath = overridePdf;
        std::string metaSource;
        jsonGetString(proj.metadataJson, "fcc_edit_source", metaSource);
        const bool newDoc = metaSource.empty();
        if (pdfPath.empty() && !newDoc) pdfPath = metaSource;
        if (pdfPath.empty()) break;   // 派生无源且无目标/原生无目标 → 失败
        int entryPage = (int)jsonGetNumber(proj.metadataJson, "pdf_page", 0);
        // (#15332) dpi: 原生工程无 pdf_dpi 键 → kNativeExportDpi(150, 编辑画布
        // ↔看图口径, 导出后再进 fcc 像素可比); 派生默认回退 96 语义不变
        double dpi;
        if (newDoc) {
            dpi = jsonGetNumber(proj.metadataJson, "pdf_dpi", kNativeExportDpi);
            if (dpi <= 1.0) dpi = kNativeExportDpi;
        } else {
            dpi = jsonGetNumber(proj.metadataJson, "pdf_dpi", 96.0);
            if (dpi <= 1.0) dpi = 96.0;
        }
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
        // (#15332) 原生像素层: 非曲线/文本且有像素条目的层(normal/mask 等,
        // 宿主 webp/png 像素) → 新建文档路径按图像对象写出; 派生路径不含此
        // 判定(行为逐字不变)。原生空工程(无任何图层)也建 1 页空画布页。
        auto nativePixLayer = [&](const FccLayerIn& l) -> bool {
            return newDoc && !l.src.empty() && l.type != "curve" && l.type != "text";
        };
        if (newDoc && groups.empty()) groups[0].clear();   // 空组占位 → 建空页
        // (#14960) 「插入的新页」锚点链(宿主随工程 metadata 持久化): id → 锚点页id(-1=末尾)
        std::map<int, int> anchors;
        jsonGetInsertAnchors(proj.metadataJson, anchors);
        // 4. 读 PDF + 逐页写回(单次 SaveAsCopy) — (#2971) engine Destructive:
        //    删对象/改页/插页/写内容流修改 doc → 用后即弃; 档字节经 engine 池常驻。
        //    runWithDoc 失败(文件不可读/解析失败)=旧 break 语义。
        // (#15332) 原生工程: runWithNewDoc 新建空文档(FPDF_CreateNewDocument,
        //    不读文件不入池用后即弃; worker 单线程串行, PDFium 禁并发不破 #2971)。
        auto docBody = [&](FPDF_DOCUMENT doc) -> bool {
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
                // (#15332) 原生空组(空工程占位)仍建空画布页; 派生空组=不动
                if (git == groups.end() || (git->second.empty() && !newDoc))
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
                    // ---- (#2944/#2967) objects 模式: 保真重建(逐对象分层口径) ----
                    // pdfium 内容流机制(实测): 页对象钉死其来源流 — 解析对象重插
                    // 仍回原流重排, API 新建对象追加到末尾新流; 渲染序=流序。故:
                    //   · 未捕获对象(text/无层图像)=middle 永不删除 → 原 z 原样保留;
                    //   · curve 层 ↔ 页侧对象 hash 1:1 配对且层可见 → 该对象未编辑,
                    //     **原地保留**(z 完美: 白底矩形仍在文字下方 — 单趟重建必压顶
                    //     =z 反转根因; 逐对象粒度使改动只影响被改的那一个对象);
                    //   · (#2944图像层) 未编辑图像对象(基线 hash 命中+摆放未变+像素
                    //     未改)原样保留; 已编辑/移动/隐藏 → 删原对象并用层像素重建;
                    //   · 仅重建[已改/新建曲线层][待重建图像]按层序插入(渲染于保留
                    //     内容之上 — pdfium 新建对象追加流所限)。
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
                        if (l->image || nativePixLayer(*l)) { pageHasImgLayers = true; break; }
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
                    // 顶层对象全量分类(逐对象 hash 与提取侧同函数同基准 → 层配对依据)
                    struct ObjInfo {
                        FPDF_PAGEOBJECT obj;
                        bool extractable, captured;
                        uint64_t hash;
                    };
                    std::vector<ObjInfo> infos;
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
                            } else {
                                seenOther = true;
                            }
                            infos.push_back({obj, ext, cap, h});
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
                    // ---- (#2968 分段配对) curve 层 ↔ 页侧对象 按段 hash 匹配 ----
                    // 段表: fcc_objsegs="objIdx:曲线数|..."(单对象层缺省=隐式一段整层,
                    // 兼容旧 #2967 工程)。段总曲线数==层 curves.size()=对齐(用户只改
                    // 值未增删曲线) → 逐段切子集算 hash 与页侧 captured 对象 hash 匹配
                    // (段序=层序贪心, 多重集语义) → 该对象**原地保留**(z 完美); 不对齐
                    // (增删曲线/多对象层无 segs=宿主未适配) → 整层不可配对: 覆盖对象全删,
                    // 整层曲线按层序重建(内容零丢失)。旧逐对象层走隐式段=行为与 #2967
                    // 逐位一致(层 hash==段 hash==对象 hash)。
                    struct LayerSegs {
                        bool aligned = false;          // 段结构可用且与层 curves 对齐
                        std::vector<size_t> off, cnt;  // 各段曲线子集 [off, off+cnt)
                        std::vector<bool> paired;      // 段配对状态(已配对段不重建)
                    };
                    std::map<const FccLayerIn*, LayerSegs> layerSegs;
                    std::vector<const FccLayerIn*> pairOf(infos.size(), nullptr);
                    for (const auto* l : git->second) {
                        if (l->type != "curve" || !l->visible) continue;   // 隐藏层不配对(对象删)
                        LayerSegs ls;
                        std::vector<size_t> segCnt;
                        {
                            const std::string& s = l->objSegs;
                            if (!s.empty()) {
                                size_t q = 0;
                                while (q < s.size()) {
                                    size_t bar = s.find('|', q);
                                    std::string item = s.substr(
                                        q, bar == std::string::npos ? std::string::npos : bar - q);
                                    size_t colon = item.find(':');
                                    if (colon == std::string::npos) { segCnt.clear(); break; }
                                    segCnt.push_back((size_t)strtoull(item.c_str() + colon + 1,
                                                                       nullptr, 10));
                                    if (bar == std::string::npos) break;
                                    q = bar + 1;
                                }
                            } else if (l->objIdx.size() == 1) {   // 旧单对象层: 隐式一段
                                segCnt.push_back(l->curves.size());
                            }
                        }
                        size_t total = 0;
                        for (size_t c : segCnt) total += c;
                        ls.aligned = !segCnt.empty() && total == l->curves.size();
                        if (ls.aligned) {
                            size_t off = 0;
                            ls.paired.assign(segCnt.size(), false);
                            for (size_t si = 0; si < segCnt.size(); si++) {
                                std::vector<pdffcc::FccCurve> sub(
                                    l->curves.begin() + off, l->curves.begin() + off + segCnt[si]);
                                uint64_t sh = pdffcc::fccCurvesQuantHash(sub);
                                for (size_t k = 0; k < infos.size(); k++) {
                                    if (pairOf[k] || !infos[k].extractable || !infos[k].captured) continue;
                                    if (infos[k].hash == sh) {
                                        pairOf[k] = l;   // 该对象未编辑 → 原地保留
                                        ls.paired[si] = true;
                                        break;
                                    }
                                }
                                ls.off.push_back(off);
                                ls.cnt.push_back(segCnt[si]);
                                off += segCnt[si];
                            }
                        }
                        layerSegs[l] = std::move(ls);
                    }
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
                        // (#15332) 原生工程无 pdf_img_sigs 基线是常态(无提取
                        // 基线, 全量重建), 不告警
                        if (bit == baseImgs.end() && !newDoc)
                            fprintf(stderr, "[pdf-writeback] p%d 有图像层但无 pdf_img_sigs 基线(旧工程?) → 页图像对象不动\n", id + 1);
                        const std::vector<uint64_t>* baseImgList =
                            bit == baseImgs.end() ? nullptr : &bit->second;
                        for (const auto* l : git->second) {
                            if (!l->image && !nativePixLayer(*l)) continue;
                            uint64_t want = l->imgHash.empty() ? 0 : strtoull(l->imgHash.c_str(), nullptr, 16);
                            int match = -1;
                            for (size_t k = 0; k < imgObjs.size(); k++) {
                                if (imgObjs[k].state != 0) continue;
                                if (imgObjs[k].hash == want) { match = (int)k; break; }
                            }
                            // (#15332) 原生新建文档: 无可配对对象, 全量重建
                            bool edited = newDoc || l->imgEdited ||
                                          imgPlacementChanged(*l);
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
                    // ---- 删除(未配对 captured 曲线对象 + 判删图像) → 按层序重建 ----
                    bool rebuildOk = true;
                    for (size_t k = 0; k < infos.size(); k++) {
                        const ObjInfo& oi = infos[k];
                        if (!oi.extractable) continue;                 // middle: 永不删除
                        if (!oi.captured) continue;                    // 未捕获: 原样保留
                         // (#2968) 与可见层段配对成功 = 未编辑 → 原地保留(z 完美);
                         // 层被隐藏/删除或段曲线被改/段失效 → 删原对象(可见层按段序重写)
                        if (pairOf[k] && pairOf[k]->visible) continue;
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
                        // (#2968 分段重建) 按层序(底→顶)重建**已改段/新建**层内容
                        // (未配对段的原对象已删除; 已配对段原对象原地保留):
                        // · 段对齐 → 仅未配对段(被改对象)按段序重建该段曲线;
                        // · 段不对齐(用户增删曲线/无 segs 多对象层) → 整层曲线重建;
                        // · 图像(重建计划内) → 新图像对象。重建内容间相对 z 序 =
                        // 工程层序(段序)= objIndex 升序; pdfium 新建对象落末尾新流
                        // = 渲染于保留内容之上(所限)。
                        for (const auto* l : git->second) {
                            if (!l->visible) continue;
                            if (l->type == "curve") {
                                if (l->curves.empty()) continue;
                                LayerSegs noSegs;   // 未知层(防御) → 整层重建
                                auto it = layerSegs.find(l);
                                const LayerSegs& ls = (it != layerSegs.end()) ? it->second : noSegs;
                                auto insertRange = [&](size_t from, size_t to) -> bool {
                                    for (size_t ci = from; ci < to; ci++) {
                                        FPDF_PAGEOBJECT obj = buildPathObject(l->curves[ci],
                                                                              wPt, hPt, dpi);
                                        if (!obj || !insertOne(obj)) return false;
                                        stats.objectsWritten++;
                                    }
                                    return true;
                                };
                                if (!ls.aligned) {
                                    if (!insertRange(0, l->curves.size())) { rebuildOk = false; break; }
                                } else {
                                    for (size_t si = 0; si < ls.paired.size(); si++) {
                                        if (ls.paired[si]) continue;   // 未编辑: 原对象保留
                                        if (!insertRange(ls.off[si], ls.off[si] + ls.cnt[si])) {
                                            rebuildOk = false; break;
                                        }
                                    }
                                    if (!rebuildOk) break;
                                }
                            } else if (l->image || nativePixLayer(*l)) {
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
            // (#15332/#3013 父定案) 原生工程=导出快照语义: 不注入 fcc_edit_source
            // /基线(工程不绑定目标, 每次另存按工程整份重建覆盖), .fcc 保持宿主原样
            if (!newDoc) {
                if (!updateBaselines(fccPath, proj.metadataJson, newSigs, newObjs,
                                     newImgs, newTexts))
                    fprintf(stderr, "[pdf-writeback] 基线更新失败(幂等降级): %s\n",
                            fccPath.c_str());
            }
            resultPdf = pdfPath;
            ok = true;
        } while (false);
        return true;   // doc 已执行(成败由捕获的 ok/resultPdf 表达)
        };   // docBody end
        // (#15332) 原生=新建文档; 派生=加载源(override 优先)
        const bool docOk = newDoc
            ? pdfengine::runWithNewDoc(docBody)
            : pdfengine::runWithDoc(pdfPath, pdfengine::DocUse::Destructive, docBody);
        if (!docOk) break;   // 源 PDF 读取/解析失败(派生路径)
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
