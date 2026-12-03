// pdf_text_format.cpp — (#2947) 文本图层序列化 + 量化签名实现
#include "pdf_text_format.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace pdftxt {

// ---------------------------------------------------------------- base64
static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64Encode(const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    std::string s;
    s.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < len) v |= (uint32_t)p[i + 1] << 8;
        if (i + 2 < len) v |= p[i + 2];
        s += kB64[(v >> 18) & 63];
        s += kB64[(v >> 12) & 63];
        s += (i + 1 < len) ? kB64[(v >> 6) & 63] : '=';
        s += (i + 2 < len) ? kB64[v & 63] : '=';
    }
    return s;
}

bool b64Decode(const std::string& s, std::string& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    out.clear();
    int acc = 0, bits = 0;
    for (char c : s) {
        if (c == '=' || c == '\n' || c == '\r') continue;
        int v = val(c);
        if (v < 0) return false;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out += (char)((acc >> bits) & 0xFF); }
    }
    return true;
}

// ---------------------------------------------------------------- FNV-1a 64
static uint64_t fnv(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
static uint64_t fnvStr(uint64_t h, const std::string& s) { return fnv(h, s.data(), s.size()); }
static uint64_t fnvI(uint64_t h, long long v) { return fnv(h, &v, sizeof v); }

// 量化: 浮点×1e4 取整(免疫往返噪声; 0.1 milli-px 精度足够)
static long long q1e4(float v) { return (long long)(v * 10000.f + (v >= 0 ? 0.5f : -0.5f)); }

uint64_t textBoxQuantHash(const TextBox& b) {
    uint64_t h = 14695986419422450485ULL;
    h = fnvI(h, q1e4(b.x)); h = fnvI(h, q1e4(b.y));
    h = fnvI(h, q1e4(b.w)); h = fnvI(h, q1e4(b.h));
    h = fnvStr(h, b.text);
    // (#2983) fontPath 不参与内容签名: 它是 fontFamily 的派生解析产物(宿主惰性补齐), 计入会误判未编辑提取项已编辑 — 与宿主 editor_text.cpp textItemQuantHash 同步剔除。
    h = fnvStr(h, b.fontFamily);
    h = fnvI(h, q1e4(b.fontSizePx));
    h = fnvI(h, b.italic); h = fnvI(h, b.bold); h = fnvI(h, b.weight);
    // (#2995/宿主#2983-R5) 排版参数参与签名(与宿主 textItemQuantHash 同步:
    // 字段/顺序/量化一致 — 未编辑判定 originHash==hash 两侧同构)
    h = fnvI(h, q1e4(b.letterSpacingPx)); h = fnvI(h, q1e4(b.lineHeightMul));
    h = fnvI(h, b.wrapMode); h = fnvI(h, b.textAlign);
    h = fnv(h, b.color, 4);
    h = fnvI(h, q1e4(b.shadowAngleDeg)); h = fnvI(h, q1e4(b.shadowDistPx));
    h = fnv(h, b.shadowColor, 4);
    h = fnvI(h, q1e4(b.outlineWidthPx)); h = fnv(h, b.outlineColor, 4);
    for (int i = 0; i < 16; i++) h = fnvI(h, q1e4(b.transform[i]));
    h = fnvI(h, b.materialSlot);
    for (const auto& ln : b.lines) {   // 布局结果(编辑产物)参与内容签名
        h = fnvI(h, q1e4(ln.x)); h = fnvI(h, q1e4(ln.y));
        h = fnvI(h, (long long)ln.text.size());
        h = fnv(h, ln.text.data(), ln.text.size());
    }
    // srcRuns/originHash 不参与(基线溯源非用户内容) — 页签名只反映用户可见内容
    return h;
}

uint64_t textBoxesQuantHash(const std::vector<TextBox>& boxes) {
    uint64_t h = 14695986419422450485ULL;
    for (const auto& b : boxes) { h = fnvI(h, (long long)b.srcRuns.size()); h = fnvI(h, (long long)textBoxQuantHash(b)); }
    return h;
}

// ---------------------------------------------------------------- 属性串编码
static std::string f4(float v) {
    // %.9g = float 精确往返(9 位有效数字) — 免疫 q1e4 量化边界抖动;
    // 旧 %.4f 工程串 atof 解析兼容
    char buf[32]; snprintf(buf, sizeof buf, "%.9g", (double)v);
    return buf;
}
static std::string rgba(const uint8_t* c) {
    char buf[24]; snprintf(buf, sizeof buf, "%u,%u,%u,%u", c[0], c[1], c[2], c[3]);
    return buf;
}

std::string encodeTextBoxesAttr(const std::vector<TextBox>& boxes) {
    std::string s;
    for (const auto& b : boxes) {
        if (!s.empty()) s += "|";
        s += "X:" + f4(b.x) + ";Y:" + f4(b.y) + ";W:" + f4(b.w) + ";H:" + f4(b.h);
        s += ";T:" + b64Encode(b.text.data(), b.text.size());
        if (!b.fontPath.empty()) s += ";FP:" + b64Encode(b.fontPath.data(), b.fontPath.size());
        if (!b.fontFamily.empty()) s += ";FN:" + b64Encode(b.fontFamily.data(), b.fontFamily.size());
        s += ";S:" + f4(b.fontSizePx);
        s += ";IT:" + std::to_string(b.italic) + ";BL:" + std::to_string(b.bold);
        s += ";WT:" + std::to_string(b.weight);
        // (#2995) LH=行距倍数(段落框=实测行高/字号精确值; 单行框=默认 1.25)。
        // TP/WM/AL 提取恒默认不写(宿主解析默认一致, 往返 hash 稳定)
        s += ";LH:" + f4(b.lineHeightMul);
        s += ";C:" + rgba(b.color);
        s += ";SH:" + f4(b.shadowAngleDeg) + "," + f4(b.shadowDistPx) + "," + rgba(b.shadowColor);
        s += ";OL:" + f4(b.outlineWidthPx) + "," + rgba(b.outlineColor);
        s += ";TF:";
        for (int i = 0; i < 16; i++) { if (i) s += ","; s += f4(b.transform[i]); }
        s += ";MS:" + std::to_string(b.materialSlot);
        // (#2985) 提取项首字符 origin 锚(位置元数据, 不参与量化签名 — 同 BT 模式)
        if (b.originX >= 0.f && b.baselineY >= 0.f)
            s += ";OG:" + f4(b.originX) + "," + f4(b.baselineY);
        if (!b.lines.empty()) {   // 宿主布局结果(写回重建排版): x \x01 y \x01 text \x02 拼接后 b64
            std::string blob;
            for (const auto& ln : b.lines) {
                blob += f4(ln.x); blob += "\x01"; blob += f4(ln.y); blob += "\x01";
                blob += ln.text; blob += "\x02";
            }
            s += ";LS:" + b64Encode(blob.data(), blob.size());
        }
        if (b.originHash) {
            char hex[20]; snprintf(hex, sizeof hex, "%llx", (unsigned long long)b.originHash);
            s += ";OH:";
            s += hex;
        }
        if (!b.srcRuns.empty()) {
            s += ";R:";
            for (size_t i = 0; i < b.srcRuns.size(); i++) {
                if (i) s += ",";
                char hex[20]; snprintf(hex, sizeof hex, "%llx", (unsigned long long)b.srcRuns[i].hash);
                s += std::to_string(b.srcRuns[i].objIndex) + ":" + hex;
            }
        }
    }
    return s;
}

// ---------------------------------------------------------------- 属性串解析
// 字段定位: ";KEY:" → 值到下一个 ';' 或项尾('|'/EOF)。值内允许 ','(base64/数字不含 ';')
static bool fieldVal(const std::string& item, const std::string& key, std::string& out) {
    std::string pat = ";" + key + ":";
    size_t p = item.find(pat);
    if (p == std::string::npos) return false;
    size_t semi = item.find(';', p + pat.size());
    size_t end = semi == std::string::npos ? item.size() : semi;
    out = item.substr(p + pat.size(), end - (p + pat.size()));
    return true;
}

static float parseFloatSafe(const std::string& s, float dflt = 0.f) {
    if (s.empty()) return dflt;
    char* endp = nullptr; float v = strtof(s.c_str(), &endp);
    return endp == s.c_str() ? dflt : v;
}

static void parseRgba(const std::string& s, uint8_t* out) {
    unsigned v[4] = {0, 0, 0, 255};
    size_t p = 0;
    for (int i = 0; i < 4 && p <= s.size(); i++) {
        size_t c = s.find(',', p);
        v[i] = (unsigned)atoi(s.substr(p, c == std::string::npos ? std::string::npos : c - p).c_str()) & 0xFF;
        if (c == std::string::npos) p = s.size(); else p = c + 1;
    }
    out[0] = (uint8_t)v[0]; out[1] = (uint8_t)v[1]; out[2] = (uint8_t)v[2]; out[3] = (uint8_t)v[3];
}

bool parseTextBoxesAttr(const std::string& attr, std::vector<TextBox>& out) {
    if (attr.empty()) return true;
    size_t p = 0;
    while (p <= attr.size()) {
        size_t bar = attr.find('|', p);
        std::string item = attr.substr(p, bar == std::string::npos ? std::string::npos : bar - p);
        if (!item.empty()) {
            item = ";" + item;   // 首字段也带 ';' 前缀, 统一 ";KEY:" 定位
            TextBox b;
            std::string v;
            if (fieldVal(item, "X", v)) b.x = parseFloatSafe(v);
            if (fieldVal(item, "Y", v)) b.y = parseFloatSafe(v);
            if (fieldVal(item, "W", v)) b.w = parseFloatSafe(v);
            if (fieldVal(item, "H", v)) b.h = parseFloatSafe(v);
            if (fieldVal(item, "T", v)) { std::string t; if (b64Decode(v, t)) b.text = std::move(t); }
            if (fieldVal(item, "FP", v)) { std::string t; if (b64Decode(v, t)) b.fontPath = std::move(t); }
            if (fieldVal(item, "FN", v)) { std::string t; if (b64Decode(v, t)) b.fontFamily = std::move(t); }
            if (fieldVal(item, "S", v)) b.fontSizePx = parseFloatSafe(v, 20.f);
            if (fieldVal(item, "IT", v)) b.italic = atoi(v.c_str());
            if (fieldVal(item, "BL", v)) b.bold = atoi(v.c_str());
            if (fieldVal(item, "WT", v)) b.weight = atoi(v.c_str());
            // (#2995/宿主#2983-R5) 排版参数(钳制镜像宿主 parseTextItemsAttr;
            // 缺键=默认, 宿主保存后往返 hash 稳定)
            if (fieldVal(item, "TP", v)) b.letterSpacingPx = parseFloatSafe(v);
            if (fieldVal(item, "LH", v)) {
                float m = parseFloatSafe(v, 1.25f);
                b.lineHeightMul = (m >= 0.5f && m <= 10.f) ? m : 1.25f;
            }
            if (fieldVal(item, "WM", v)) b.wrapMode = std::max(0, atoi(v.c_str())) ? 1 : 0;
            if (fieldVal(item, "AL", v)) b.textAlign = std::max(0, std::min(2, atoi(v.c_str())));
            if (fieldVal(item, "C", v)) parseRgba(v, b.color);
            if (fieldVal(item, "SH", v)) {   // angle,dist,r,g,b,a
                size_t c1 = v.find(',');
                size_t c2 = c1 == std::string::npos ? std::string::npos : v.find(',', c1 + 1);
                if (c1 != std::string::npos) b.shadowAngleDeg = parseFloatSafe(v.substr(0, c1));
                if (c2 != std::string::npos) {
                    b.shadowDistPx = parseFloatSafe(v.substr(c1 + 1, c2 - c1 - 1));
                    parseRgba(v.substr(c2 + 1), b.shadowColor);
                }
            }
            if (fieldVal(item, "OL", v)) {   // width,r,g,b,a
                size_t c1 = v.find(',');
                if (c1 != std::string::npos) {
                    b.outlineWidthPx = parseFloatSafe(v.substr(0, c1));
                    parseRgba(v.substr(c1 + 1), b.outlineColor);
                }
            }
            if (fieldVal(item, "TF", v)) {
                size_t q = 0;
                for (int i = 0; i < 16 && q <= v.size(); i++) {
                    size_t c = v.find(',', q);
                    b.transform[i] = parseFloatSafe(v.substr(q, c == std::string::npos ? std::string::npos : c - q),
                                                   i % 5 == 0 ? 1.f : 0.f);
                    if (c == std::string::npos) q = v.size(); else q = c + 1;
                }
            }
            if (fieldVal(item, "MS", v)) b.materialSlot = atoi(v.c_str());
            // (#2985) OG=首字符 origin 锚(x, baselineY 归一化); 缺失(旧工程)⇒ -1
            if (fieldVal(item, "OG", v)) {
                size_t c1 = v.find(',');
                if (c1 != std::string::npos) {
                    b.originX = parseFloatSafe(v.substr(0, c1), -1.f);
                    b.baselineY = parseFloatSafe(v.substr(c1 + 1), -1.f);
                    if (b.originX < 0.f || b.baselineY < 0.f) b.originX = b.baselineY = -1.f;
                }
            }
            if (fieldVal(item, "LS", v)) {   // 布局行: x \x01 y \x01 text \x02
                std::string blob;
                if (b64Decode(v, blob)) {
                    size_t q = 0;
                    while (q < blob.size()) {
                        size_t s1 = blob.find('\x01', q);
                        if (s1 == std::string::npos) break;
                        size_t s2 = blob.find('\x01', s1 + 1);
                        if (s2 == std::string::npos) break;
                        size_t e = blob.find('\x02', s2 + 1);
                        if (e == std::string::npos) e = blob.size();
                        TextLine ln;
                        ln.x = parseFloatSafe(blob.substr(q, s1 - q));
                        ln.y = parseFloatSafe(blob.substr(s1 + 1, s2 - s1 - 1));
                        ln.text = blob.substr(s2 + 1, e - s2 - 1);
                        b.lines.push_back(std::move(ln));
                        q = e + 1;
                    }
                }
            }
            if (fieldVal(item, "OH", v)) b.originHash = strtoull(v.c_str(), nullptr, 16);
            if (fieldVal(item, "R", v)) {
                size_t q = 0;
                while (q < v.size()) {
                    size_t comma = v.find(',', q);
                    std::string tok = v.substr(q, comma == std::string::npos ? std::string::npos : comma - q);
                    size_t colon = tok.find(':');
                    if (colon != std::string::npos) {
                        TextRunSrc r;
                        r.objIndex = atoi(tok.c_str());
                        r.hash = strtoull(tok.c_str() + colon + 1, nullptr, 16);
                        b.srcRuns.push_back(r);
                    }
                    if (comma == std::string::npos) break;
                    q = comma + 1;
                }
            }
            out.push_back(std::move(b));
        }
        if (bar == std::string::npos) break;
        p = bar + 1;
    }
    return true;
}

} // namespace pdftxt

