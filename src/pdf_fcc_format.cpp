// pdf_fcc_format.cpp — 插件侧 .fcc 矢量工程读写实现
// 格式与主工程 fcp_format/compat/editor 字节级兼容:
//   · STORED ZIP(镜像 editor.cpp writeZipFile)
//   · PNG 无压缩(stored zlib block, 8bit RGBA, colorType=6) — 主工程 stb 解码
//   · stack.xml(<image w h fcc_version="1"> + <stack> + <layer/>)
//   · fcc_curves / fcc_vstyle 字符串(%.6f 锚点, S token, | 分曲)
#include "pdf_fcc_format.h"
#include "pdf_paths.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdffcc {

// ============================================================ 底层编码
uint32_t crc32Calc(const void* data, size_t size) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320 ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < size; i++)
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

uint32_t adler32Calc(const void* data, size_t size) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < size; i++) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

static void putU16(std::string& out, uint16_t v) {
    out.push_back(char(v & 0xFF));
    out.push_back(char((v >> 8) & 0xFF));
}
static void putU32(std::string& out, uint32_t v) {
    out.push_back(char(v & 0xFF));
    out.push_back(char((v >> 8) & 0xFF));
    out.push_back(char((v >> 16) & 0xFF));
    out.push_back(char((v >> 24) & 0xFF));
}
static void putU32be(std::string& out, uint32_t v) {
    out.push_back(char((v >> 24) & 0xFF));
    out.push_back(char((v >> 16) & 0xFF));
    out.push_back(char((v >> 8) & 0xFF));
    out.push_back(char(v & 0xFF));
}

// zlib 流: 2字节头 0x78 0x01 + stored blocks(每块≤65535) + adler32 尾
std::string zlibStore(const uint8_t* data, size_t size) {
    std::string out;
    out.push_back(char(0x78));
    out.push_back(char(0x01));
    size_t pos = 0;
    if (size == 0) {  // 单个空 final block
        out.push_back(char(0x01));
        putU16(out, 0);
        putU16(out, 0xFFFF);
    } else {
        while (pos < size) {
            size_t n = std::min<size_t>(size - pos, 65535);
            bool finalBlock = (pos + n >= size);
            out.push_back(char(finalBlock ? 0x01 : 0x00));
            putU16(out, (uint16_t)n);
            putU16(out, (uint16_t)(~n & 0xFFFF));
            out.append((const char*)data + pos, n);
            pos += n;
        }
    }
    putU32be(out, adler32Calc(data, size));
    return out;
}

// ---- 极简 deflate: 单个 fixed-Huffman final 块 ----
// 0-143→8bit(0x30+lit); 256(EOB)→7bit 0; 257-264→len3-10; 285→len258; dist1→5bit 0
// 策略: 零游程>=4 → 匹配(仅 dist=1); 其余 literal。
// 全透明/大面积零数据: 画布级数据 → 百字节级, 远优于 stored。
struct BitWriter {
    std::string& out;
    uint32_t cur = 0;
    int nbits = 0;
    explicit BitWriter(std::string& o) : out(o) {}
    void bit(int b) {
        cur |= (uint32_t)(b & 1) << nbits;
        if (++nbits == 8) { out.push_back(char(cur)); cur = 0; nbits = 0; }
    }
    // 码 MSB-first 逐位写入(LSB-first 位流)
    void codeMSB(uint32_t val, int bits) {
        for (int i = bits - 1; i >= 0; i--) bit((val >> i) & 1);
    }
    void flush() {
        if (nbits > 0) { out.push_back(char(cur)); cur = 0; nbits = 0; }
    }
};

static void deflateFixedHuff(const uint8_t* data, size_t size, std::string& out) {
    BitWriter bw(out);
    // 块头: BFINAL=1, BTYPE=01(fixed) — 位流 LSB-first: 先 1, 再 BTYPE 低位 1 高位 0
    bw.bit(1);
    bw.bit(1);
    bw.bit(0);
    size_t pos = 0;
    while (pos < size) {
        // 统计同值游程(含当前字节; dist=1 匹配对任意重复字节有效 — 白底/纯色区同样压缩)
        uint8_t v = data[pos];
        size_t z = 1;
        while (pos + z < size && data[pos + z] == v) z++;
        if (z >= 4) {
            // 首 literal v 保证 dist=1 引用合法(前一字节存在于输出流且为 v)
            bw.codeMSB(v < 144 ? (uint32_t)(0x30 + v) : (uint32_t)(0x190 + v - 144),
                       v < 144 ? 8 : 9);
            pos++;
            z--;
            while (z >= 258) { bw.codeMSB(0xC5, 8); bw.codeMSB(0, 5); z -= 258; pos += 258; }
            while (z >= 3) {
                size_t take = std::min<size_t>(z, 10);
                bw.codeMSB(1 + (take - 3), 7);  // len码 257+take-3 → 7bit 值 take-2
                bw.codeMSB(0, 5);                // dist 1
                z -= take; pos += take;
            }
            while (z > 0) {
                bw.codeMSB(v < 144 ? (uint32_t)(0x30 + v) : (uint32_t)(0x190 + v - 144),
                           v < 144 ? 8 : 9);
                z--; pos++;
            }
        } else {
            // literal: 0-143→8bit(0x30+v); 144-255→9bit(0x190+v-144)
            uint32_t b = data[pos];
            if (b < 144) bw.codeMSB(0x30 + b, 8);
            else bw.codeMSB(0x190 + (b - 144), 9);
            pos++;
        }
    }
    bw.codeMSB(0, 7);  // EOB(256)
    bw.flush();
}

// zlib 流: fixed-Huffman deflate(stored 回退于空数据)
std::string zlibDeflateFixed(const uint8_t* data, size_t size) {
    std::string body;
    if (size > 0) {
        deflateFixedHuff(data, size, body);
        // 兜底: 编码膨胀(理论不可能, 随机数据 ~+12.5%)仍比 stored 小于 2 倍时可用;
        // fixed 块最坏 9bit/字节 + 头尾 < stored, 直接采用
    } else {
        body.push_back(char(0x01));  // 空 final stored block
        putU16(body, 0);
        putU16(body, 0xFFFF);
    }
    std::string out;
    out.push_back(char(0x78));
    out.push_back(char(0x01));
    out += body;
    putU32be(out, adler32Calc(data, size));
    return out;
}

// PNG(无压缩, 8bit RGBA): 签名 + IHDR + IDAT(zlib stored, 每行前置过滤字节0) + IEND
static void pngChunk(std::string& out, const char type[4], const std::string& data) {
    putU32be(out, (uint32_t)data.size());
    out.append(type, 4);
    out.append(data);
    std::string crcInput;
    crcInput.append(type, 4);
    crcInput.append(data);
    putU32be(out, crc32Calc(crcInput.data(), crcInput.size()));
}

std::string encodePngRgba(const std::vector<uint8_t>& rgba, int w, int h) {
    std::string out;
    if (w <= 0 || h <= 0) return out;
    size_t need = (size_t)w * h * 4;
    if (rgba.size() < need) return out;
    // 签名
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    out.append((const char*)sig, 8);
    // IHDR: w h bitdepth colortype(6=RGBA) compression filter interlace
    std::string ihdr;
    putU32be(ihdr, (uint32_t)w);
    putU32be(ihdr, (uint32_t)h);
    ihdr.push_back(char(8));  // bit depth
    ihdr.push_back(char(6));  // RGBA
    ihdr.push_back(char(0));  // deflate
    ihdr.push_back(char(0));  // adaptive filtering
    ihdr.push_back(char(0));  // no interlace
    pngChunk(out, "IHDR", ihdr);
    // 原始数据: 每行 1 字节 filter type 0 + w*4 像素
    std::string raw;
    raw.reserve((size_t)h * (1 + (size_t)w * 4));
    for (int y = 0; y < h; y++) {
        raw.push_back(char(0));
        const uint8_t* row = rgba.data() + (size_t)y * w * 4;
        raw.append((const char*)row, (size_t)w * 4);
    }
    pngChunk(out, "IDAT", zlibDeflateFixed((const uint8_t*)raw.data(), raw.size()));
    pngChunk(out, "IEND", std::string());
    return out;
}

// (#2966) 自写 PNG 解码(inflate 逐位镜像原 writeback decodeLayerPixels PNG
// 分支): stored / fixed-Huffman 单 final 块(本插件 zlibStore/zlibDeflateFixed
// 产物域); 每行 filter 字节必须 0(本插件编码恒 filter0)。
bool decodePngRgba(const std::string& png, std::vector<uint8_t>& rgba, int& w, int& h) {
    rgba.clear();
    w = h = 0;
    if (png.size() < 24 || memcmp(png.data(), "\x89PNG", 4)) return false;
    w = (int)(((uint32_t)(uint8_t)png[16] << 24) | ((uint32_t)(uint8_t)png[17] << 16) |
               ((uint32_t)(uint8_t)png[18] << 8) | (uint32_t)(uint8_t)png[19]);
    h = (int)(((uint32_t)(uint8_t)png[20] << 24) | ((uint32_t)(uint8_t)png[21] << 16) |
               ((uint32_t)(uint8_t)png[22] << 8) | (uint32_t)(uint8_t)png[23]);
    if (w <= 0 || h <= 0) return false;
    if ((uint8_t)png[24] != 8 || (uint8_t)png[25] != 6) return false;   // 8bit RGBA
    std::string idat;
    size_t o = 8;
    while (o + 12 <= png.size()) {
        uint32_t len = ((uint32_t)(uint8_t)png[o] << 24) | ((uint32_t)(uint8_t)png[o + 1] << 16) |
                       ((uint32_t)(uint8_t)png[o + 2] << 8) | (uint32_t)(uint8_t)png[o + 3];   // 大端
        if (o + 12 + (size_t)len > png.size()) break;
        if (!memcmp(png.data() + o + 4, "IDAT", 4)) idat.append(png, o + 8, len);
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

// STORED ZIP(字节级镜像主工程 writeZipFile)
std::string buildZipStore(const std::vector<ZipEntry>& entries) {
    struct CdRec { const ZipEntry* e; uint32_t offset; };
    std::vector<CdRec> cds;
    std::string out;
    for (const auto& e : entries) {
        uint32_t offset = (uint32_t)out.size();
        // local file header
        putU32(out, 0x04034b50);
        putU16(out, 20);   // version needed
        putU16(out, 0);    // flags
        putU16(out, 0);    // method: STORED
        putU16(out, 0);    // mod time
        putU16(out, 0);    // mod date
        putU32(out, e.crc);
        putU32(out, (uint32_t)e.data.size());
        putU32(out, (uint32_t)e.data.size());
        putU16(out, (uint16_t)e.name.size());
        putU16(out, 0);    // extra len
        out += e.name;
        out += e.data;
        cds.push_back({&e, offset});
    }
    uint32_t cdStart = (uint32_t)out.size();
    for (const auto& c : cds) {
        putU32(out, 0x02014b50);
        putU16(out, 20);   // version made by
        putU16(out, 20);   // version needed
        putU16(out, 0);    // flags
        putU16(out, 0);    // compression
        putU16(out, 0);    // mod time
        putU16(out, 0);    // mod date
        putU32(out, c.e->crc);
        putU32(out, (uint32_t)c.e->data.size());
        putU32(out, (uint32_t)c.e->data.size());
        putU16(out, (uint16_t)c.e->name.size());
        putU16(out, 0);    // extra len
        putU16(out, 0);    // comment len
        putU16(out, 0);    // disk number
        putU16(out, 0);    // internal attrs
        putU32(out, 0);    // external attrs
        putU32(out, c.offset);
        out += c.e->name;
    }
    uint32_t cdSize = (uint32_t)out.size() - cdStart;
    putU32(out, 0x06054b50);
    putU16(out, 0);
    putU16(out, 0);
    putU16(out, (uint16_t)cds.size());
    putU16(out, (uint16_t)cds.size());
    putU32(out, cdSize);
    putU32(out, cdStart);
    putU16(out, 0);
    return out;
}

static uint32_t readU32(const std::string& s, size_t pos) {
    if (pos + 4 > s.size()) return 0;
    const uint8_t* p = (const uint8_t*)s.data() + pos;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t readU16(const std::string& s, size_t pos) {
    if (pos + 2 > s.size()) return 0;
    const uint8_t* p = (const uint8_t*)s.data() + pos;
    return (uint16_t)(p[0] | (p[1] << 8));
}

// STORED ZIP 读取: 尾部找 EOCD → 中央目录遍历 → 本地头跳到数据
bool readZipStore(const std::string& bytes, const std::string& name, std::string& out) {
    if (bytes.size() < 22) return false;
    size_t eocdPos = std::string::npos;
    size_t scanEnd = bytes.size() - 22;
    size_t scanFrom = scanEnd > 65535 ? scanEnd - 65535 : 0;
    for (size_t i = scanEnd; ; i--) {
        if (readU32(bytes, i) == 0x06054b50) { eocdPos = i; break; }
        if (i == scanFrom) break;
    }
    if (eocdPos == std::string::npos) return false;
    uint16_t count = readU16(bytes, eocdPos + 10);
    uint32_t cdOffset = readU32(bytes, eocdPos + 16);
    size_t pos = cdOffset;
    for (uint16_t i = 0; i < count; i++) {
        if (readU32(bytes, pos) != 0x02014b50) return false;
        uint32_t crc = readU32(bytes, pos + 16);
        uint32_t csize = readU32(bytes, pos + 20);
        uint16_t nameLen = readU16(bytes, pos + 28);
        uint16_t extraLen = readU16(bytes, pos + 30);
        uint16_t commentLen = readU16(bytes, pos + 32);
        uint32_t lho = readU32(bytes, pos + 42);
        if (pos + 46 + nameLen > bytes.size()) return false;
        std::string ename = bytes.substr(pos + 46, nameLen);
        if (ename == name) {
            // 本地头: 30 字节 + name + extra → 数据
            if (readU32(bytes, lho) != 0x04034b50) return false;
            uint16_t lNameLen = readU16(bytes, lho + 26);
            uint16_t lExtraLen = readU16(bytes, lho + 28);
            size_t dataPos = lho + 30 + lNameLen + lExtraLen;
            if (dataPos + csize > bytes.size()) return false;
            out = bytes.substr(dataPos, csize);
            // CRC 校验(STORED, 数据即原文)
            if (crc != 0 && crc32Calc(out.data(), out.size()) != crc) return false;
            return true;
        }
        pos += 46 + (size_t)nameLen + extraLen + commentLen;
    }
    return false;
}

// (#2944 写回基线更新) STORED ZIP 全条目枚举提取: 中央目录逐条目读出
// {name,data}(CRC 校验; 单条目损坏=false 整体失败 — 条目重打包不容半损)
bool readZipStoreAll(const std::string& bytes, std::vector<ZipEntry>& out) {
    out.clear();
    if (bytes.size() < 22) return false;
    size_t eocdPos = std::string::npos;
    size_t scanEnd = bytes.size() - 22;
    size_t scanFrom = scanEnd > 65535 ? scanEnd - 65535 : 0;
    for (size_t i = scanEnd; ; i--) {
        if (readU32(bytes, i) == 0x06054b50) { eocdPos = i; break; }
        if (i == scanFrom) break;
    }
    if (eocdPos == std::string::npos) return false;
    uint16_t count = readU16(bytes, eocdPos + 10);
    uint32_t cdOffset = readU32(bytes, eocdPos + 16);
    size_t pos = cdOffset;
    for (uint16_t i = 0; i < count; i++) {
        if (readU32(bytes, pos) != 0x02014b50) return false;
        uint32_t crc = readU32(bytes, pos + 16);
        uint32_t csize = readU32(bytes, pos + 20);
        uint16_t nameLen = readU16(bytes, pos + 28);
        uint16_t extraLen = readU16(bytes, pos + 30);
        uint16_t commentLen = readU16(bytes, pos + 32);
        uint32_t lho = readU32(bytes, pos + 42);
        if (pos + 46 + nameLen > bytes.size()) return false;
        ZipEntry e;
        e.name = bytes.substr(pos + 46, nameLen);
        if (readU32(bytes, lho) != 0x04034b50) return false;
        uint16_t lNameLen = readU16(bytes, lho + 26);
        uint16_t lExtraLen = readU16(bytes, lho + 28);
        size_t dataPos = lho + 30 + lNameLen + lExtraLen;
        if (dataPos + csize > bytes.size()) return false;
        e.data = bytes.substr(dataPos, csize);
        if (crc != 0 && crc32Calc(e.data.data(), e.data.size()) != crc) return false;
        e.crc = crc;
        out.push_back(std::move(e));
        pos += 46 + (size_t)nameLen + extraLen + commentLen;
    }
    return true;
}

std::string xmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '\"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

std::string xmlUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '&' && i + 1 < s.size() && s[i + 1] == '#') {
            // 数字实体
            size_t semi = s.find(';', i);
            if (semi != std::string::npos && semi - i <= 8) {
                int code = 0;
                bool ok = false;
                if (s[i + 2] == 'x' || s[i + 2] == 'X') {
                    if (semi > i + 3) { code = (int)strtol(s.c_str() + i + 3, nullptr, 16); ok = true; }
                } else {
                    if (semi > i + 2) { code = atoi(s.c_str() + i + 2); ok = true; }
                }
                if (ok) {
                    // UTF-8 编码
                    if (code < 0x80) out.push_back(char(code));
                    else if (code < 0x800) {
                        out.push_back(char(0xC0 | (code >> 6)));
                        out.push_back(char(0x80 | (code & 0x3F)));
                    } else {
                        out.push_back(char(0xE0 | (code >> 12)));
                        out.push_back(char(0x80 | ((code >> 6) & 0x3F)));
                        out.push_back(char(0x80 | (code & 0x3F)));
                    }
                    i = semi;
                    continue;
                }
            }
            out.push_back(s[i]);
        } else if (s[i] == '&') {
            size_t semi = s.find(';', i);
            if (semi != std::string::npos && semi - i <= 6) {
                std::string ent = s.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('\"'); i = semi; continue; }
                if (ent == "apos") { out.push_back('\''); i = semi; continue; }
            }
            out.push_back(s[i]);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// ============================================================ 曲线样式串
// fcc_vstyle 一项: "size;hard;op;shape;fill;line.r,g,b,a;c1;r,g,b,a... — 主工程 formatFccVStyle 同格式
std::string formatVStyle(const FccCurve& c) {
    char buf[176];
    snprintf(buf, sizeof buf, "%.4f;%.4f;%.4f;%d;%d;%d,%d,%d,%d;%d,%d,%d,%d;%d,%d,%d,%d;%.4f,%.4f,%.4f,%.4f;%d;%d;%d",
             c.size, c.hardness, c.opacity, c.shape, c.fill ? 1 : 0,
             c.line[0], c.line[1], c.line[2], c.line[3],
             c.c1[0], c.c1[1], c.c1[2], c.c1[3],
             c.c2[0], c.c2[1], c.c2[2], c.c2[3],
             c.gx1, c.gy1, c.gx2, c.gy2,
             c.mode, c.prSz, c.prOp);
    return std::string(buf);
}

std::string encodeVStyleToken(const FccCurve& c) {
    std::string s = formatVStyle(c);
    for (auto& ch : s) {
        if (ch == ';') ch = '_';
        else if (ch == ',') ch = '-';
    }
    return "S" + s;
}

// fcc_curves 整层串: "[R:][I:][O:]x,y[,p];...;S_tok | ..." — %.6f 锚点
// 前导 ';' 规则与主工程一致: 子曲线 2+ 首锚点也带 ';' (解析器容忍)
std::string encodeCurvesAttr(const std::vector<FccCurve>& cs) {
    std::string out;
    for (size_t ci = 0; ci < cs.size(); ci++) {
        const FccCurve& c = cs[ci];
        if (ci > 0) out.push_back('|');
        if (c.isRect) out += "R:";
        if (c.inverted) out += "I:";
        if (c.open) out += "O:";
        bool hasPressure = !c.ps.empty();
        for (size_t ai = 0; ai < c.xs.size(); ai++) {
            char cb[80];
            float pr = (hasPressure && ai < c.ps.size()) ? c.ps[ai] : 1.f;
            // %.9g: float 十进制无损往返(9 位有效必还原原 bit); %.6f 对边界值
            // (如 x=.895) 舍入改变 float 方向 → 1ULP 抖动跨越签名量化边界 →
            // 页签名往返失配整页误重写(#2944 72 页实测根因)
            if (std::abs(pr - 1.f) > 0.001f)
                snprintf(cb, sizeof cb, "%s%.9g,%.9g,%.9g", (ai > 0) ? ";" : "",
                         c.xs[ai], c.ys[ai], pr);
            else
                snprintf(cb, sizeof cb, "%s%.9g,%.9g", (ai > 0) ? ";" : "",
                         c.xs[ai], c.ys[ai]);
            out += cb;
        }
        if (!c.xs.empty())
            out += ";" + encodeVStyleToken(c);
    }
    return out;
}

std::string encodeVStyleAttr(const std::vector<FccCurve>& cs) {
    std::string out;
    for (size_t i = 0; i < cs.size(); i++) {
        if (i > 0) out.push_back('|');
        out += formatVStyle(cs[i]);
    }
    return out;
}

// ---- 解析(镜像主工程 parseFccCurvesAttr/parseFccVStyleAttr) ----
static void splitSemiLocal(const std::string& s, std::vector<std::string>& out) {
    out.clear();
    size_t pos = 0;
    while (pos <= s.size()) {
        auto p = s.find(';', pos);
        if (p == std::string::npos) { out.push_back(s.substr(pos)); break; }
        out.push_back(s.substr(pos, p - pos));
        pos = p + 1;
    }
}

static void parseRgbalocal(const std::string& s, uint8_t out4[4]) {
    int v[4] = {out4[0], out4[1], out4[2], out4[3]};
    size_t pos = 0, idx = 0;
    while (idx < 4 && pos <= s.size()) {
        auto p = s.find(',', pos);
        std::string tok = (p == std::string::npos) ? s.substr(pos) : s.substr(pos, p - pos);
        v[idx++] = std::atoi(tok.c_str());
        if (p == std::string::npos) break;
        pos = p + 1;
    }
    for (int i = 0; i < 4; i++) out4[i] = (uint8_t)std::clamp(v[i], 0, 255);
}

// 解析样式串为纯样式列表, 再位置配对填充到 out[i] 的样式字段(锚点不动, 不足项保留默认)
bool parseVStyleAttr(const std::string& attr, std::vector<FccCurve>& out) {
    if (attr.empty()) return true;
    size_t pos = 0;
    size_t idx = 0;
    while (pos <= attr.size()) {
        auto pipe = attr.find('|', pos);
        std::string one = (pipe == std::string::npos) ? attr.substr(pos) : attr.substr(pos, pipe - pos);
        std::vector<std::string> f;
        splitSemiLocal(one, f);
        if (!f.empty() && idx < out.size()) {
            FccCurve& st = out[idx];
            if (f.size() > 0) st.size = std::clamp((float)atof(f[0].c_str()), 0.f, 100.f);
            if (f.size() > 1) st.hardness = std::clamp((float)atof(f[1].c_str()), 0.f, 1.f);
            if (f.size() > 2) st.opacity = std::clamp((float)atof(f[2].c_str()), 0.f, 1.f);
            if (f.size() > 3) st.shape = std::clamp(atoi(f[3].c_str()), 0, 3);
            if (f.size() > 4) st.fill = atoi(f[4].c_str()) != 0 ? 1 : 0;
            if (f.size() > 5) parseRgbalocal(f[5], st.line);
            if (f.size() > 6) parseRgbalocal(f[6], st.c1);
            if (f.size() > 7) parseRgbalocal(f[7], st.c2);
            if (f.size() > 8) {
                // p 字段: "gx1,gy1,gx2,gy2"
                size_t pp = 0; int i = 0; float p[4] = {.2f, .2f, .8f, .8f};
                while (i < 4 && pp <= f[8].size()) {
                    auto cp = f[8].find(',', pp);
                    std::string tok = (cp == std::string::npos) ? f[8].substr(pp) : f[8].substr(pp, cp - pp);
                    p[i++] = (float)atof(tok.c_str());
                    if (cp == std::string::npos) break;
                    pp = cp + 1;
                }
                st.gx1 = p[0]; st.gy1 = p[1]; st.gx2 = p[2]; st.gy2 = p[3];
            }
            if (f.size() > 9) st.mode = std::clamp(atoi(f[9].c_str()), 0, 2);
            if (f.size() > 10) st.prSz = atoi(f[10].c_str()) != 0 ? 1 : 0;
            if (f.size() > 11) st.prOp = atoi(f[11].c_str()) != 0 ? 1 : 0;
            idx++;
        }
        if (pipe == std::string::npos) break;
        pos = pipe + 1;
    }
    return true;
}

bool parseCurvesAttr(const std::string& attr, std::vector<FccCurve>& out) {
    out.clear();
    if (attr.empty()) return true;
    size_t cpos = 0;
    while (cpos < attr.size()) {
        auto pipePos = attr.find('|', cpos);
        std::string oneCurve = (pipePos == std::string::npos) ?
            attr.substr(cpos) : attr.substr(cpos, pipePos - cpos);
        bool isRect = false, isInverted = false, isOpen = false;
        while (oneCurve.size() >= 2 && oneCurve[1] == ':' &&
               (oneCurve[0] == 'R' || oneCurve[0] == 'I' || oneCurve[0] == 'O')) {
            if (oneCurve[0] == 'R') isRect = true;
            if (oneCurve[0] == 'I') isInverted = true;
            if (oneCurve[0] == 'O') isOpen = true;
            oneCurve = oneCurve.substr(2);
        }
        FccCurve c;
        c.isRect = isRect; c.inverted = isInverted; c.open = isOpen;
        std::string styleTok;
        size_t ppos = 0;
        while (ppos < oneCurve.size()) {
            auto semiPos = oneCurve.find(';', ppos);
            std::string ptStr = (semiPos == std::string::npos) ?
                oneCurve.substr(ppos) : oneCurve.substr(ppos, semiPos - ppos);
            auto commaPos = ptStr.find(',');
            if (commaPos != std::string::npos) {
                float px = (float)atof(ptStr.c_str());
                float py = (float)atof(ptStr.c_str() + commaPos + 1);
                c.xs.push_back(px);
                c.ys.push_back(py);
                float p = 1.f;
                auto comma2 = ptStr.find(',', commaPos + 1);
                if (comma2 != std::string::npos)
                    p = (float)atof(ptStr.c_str() + comma2 + 1);
                c.ps.push_back(p);
            } else if (!ptStr.empty() && ptStr[0] == 'S' && styleTok.empty()) {
                styleTok = ptStr;
            }
            if (semiPos == std::string::npos) break;
            ppos = semiPos + 1;
        }
        // 闭合≥3 / 开曲≥2
        if (c.xs.size() >= (isOpen ? size_t(2) : size_t(3))) {
            if (!styleTok.empty()) {
                // 解码 S token 样式到该曲线
                std::string s = styleTok.substr(1);
                for (auto& ch : s) {
                    if (ch == '_') ch = ';';
                    else if (ch == '-') ch = ',';
                }
                std::vector<std::string> f;
                splitSemiLocal(s, f);
                if (f.size() > 0) c.size = std::clamp((float)atof(f[0].c_str()), 0.f, 100.f);
                if (f.size() > 1) c.hardness = std::clamp((float)atof(f[1].c_str()), 0.f, 1.f);
                if (f.size() > 2) c.opacity = std::clamp((float)atof(f[2].c_str()), 0.f, 1.f);
                if (f.size() > 3) c.shape = std::clamp(atoi(f[3].c_str()), 0, 3);
                if (f.size() > 4) c.fill = atoi(f[4].c_str()) != 0 ? 1 : 0;
                if (f.size() > 5) parseRgbalocal(f[5], c.line);
                if (f.size() > 6) parseRgbalocal(f[6], c.c1);
                if (f.size() > 7) parseRgbalocal(f[7], c.c2);
                if (f.size() > 8) {
                    size_t pp = 0; int i = 0; float p[4] = {.2f, .2f, .8f, .8f};
                    while (i < 4 && pp <= f[8].size()) {
                        auto cp = f[8].find(',', pp);
                        std::string tok = (cp == std::string::npos) ? f[8].substr(pp) : f[8].substr(pp, cp - pp);
                        p[i++] = (float)atof(tok.c_str());
                        if (cp == std::string::npos) break;
                        pp = cp + 1;
                    }
                    c.gx1 = p[0]; c.gy1 = p[1]; c.gx2 = p[2]; c.gy2 = p[3];
                }
                if (f.size() > 9) c.mode = std::clamp(atoi(f[9].c_str()), 0, 2);
                if (f.size() > 10) c.prSz = atoi(f[10].c_str()) != 0 ? 1 : 0;
                if (f.size() > 11) c.prOp = atoi(f[11].c_str()) != 0 ? 1 : 0;
                c.styleTok = true;
            }
            out.push_back(std::move(c));
        }
        if (pipePos == std::string::npos) break;
        cpos = pipePos + 1;
    }
    return true;
}

// ============================================================ (#2944) 写回保真签名
static uint64_t sigMix(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}
static uint64_t sigMixFloat(uint64_t h, float f, double scale) {
    long long q = (long long)std::llround((double)f * scale);
    return sigMix(h, (uint64_t)q);
}
static uint64_t sigMixBytes(uint64_t h, const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = sigMix(h, b[i]);
    return h;
}

uint64_t fccCurveQuantHash(const FccCurve& c) {
    uint64_t h = 1469598103934665603ull;
    h = sigMix(h, (uint8_t)c.isRect); h = sigMix(h, (uint8_t)c.inverted);
    h = sigMix(h, (uint8_t)c.open);
    h = sigMix(h, c.xs.size());
    for (size_t i = 0; i < c.xs.size(); i++) {
        // 点坐标万分位量化: 串编码已改 %.9g(float 无损往返, #2944), 量化噪声
        // 只剩真编辑意图, 边界 ULP 抖动已由无损编码根除
        h = sigMixFloat(h, c.xs[i], 10000.0);
        h = sigMixFloat(h, c.ys[i], 10000.0);
    }
    h = sigMixFloat(h, c.size, 100.0);
    h = sigMixFloat(h, c.hardness, 1000.0);
    h = sigMixFloat(h, c.opacity, 1000.0);
    h = sigMix(h, (uint64_t)c.shape); h = sigMix(h, (uint64_t)c.fill);
    h = sigMix(h, (uint64_t)c.mode); h = sigMix(h, (uint64_t)c.prSz); h = sigMix(h, (uint64_t)c.prOp);
    h = sigMixBytes(h, c.line, 4); h = sigMixBytes(h, c.c1, 4); h = sigMixBytes(h, c.c2, 4);
    h = sigMixFloat(h, c.gx1, 100.0); h = sigMixFloat(h, c.gy1, 100.0);
    h = sigMixFloat(h, c.gx2, 100.0); h = sigMixFloat(h, c.gy2, 100.0);
    return h;
}

uint64_t fccCurvesQuantHash(const std::vector<FccCurve>& cs) {
    uint64_t h = 1469598103934665603ull;
    h = sigMix(h, cs.size());
    for (const auto& c : cs) h = sigMix(h, fccCurveQuantHash(c));
    return h;
}

// (#2944图像层) 图像层签名要素: 基线 hash(像素⊕矩阵) + 摆放(off/scale/rotation)
// + 像素编辑标记; 全默认时与"未编辑"基线一致 → 页跳过写回(字节不动)
static uint64_t sigImageLayer(uint64_t h, const std::string& imgHash,
                              double offX, double offY, double sx, double sy,
                              double rot, bool edited) {
    h = sigMixBytes(h, imgHash.data(), imgHash.size());
    auto q = [](double v) { return (uint64_t)(long long)std::llround(v * 100.0); };
    h = sigMix(h, q(offX)); h = sigMix(h, q(offY));
    h = sigMix(h, q(sx)); h = sigMix(h, q(sy));
    h = sigMix(h, q(rot));
    h = sigMix(h, (uint8_t)edited);
    return h;
}

template <typename LayerT>
static uint64_t pageSigImpl(const std::vector<LayerT>& layers) {
    uint64_t h = 1469598103934665603ull;
    int counted = 0;
    for (const auto& l : layers) {
        // bg 位图层(派生数据)不参与; (#2944图像层) image=true 的像素层参与;
        // (#2947文本层) type="text" 的文本框串参与(串内字段已量化, 直接字节hash)
        if (l.type != "curve" && !l.image && l.type != "text") continue;
        counted++;
        h = sigMix(h, (uint8_t)l.visible);
        h = sigMixFloat(h, l.opacity, 10000.0);
        if (l.type == "curve") h = sigMix(h, fccCurvesQuantHash(l.curves));
        else if (l.type == "text")
            h = sigMixBytes(h, l.textboxes.data(), l.textboxes.size());
        else h = sigImageLayer(h, l.imgHash, l.offX, l.offY, l.scaleX, l.scaleY,
                               l.rotation, l.imgEdited);
    }
    h = sigMix(h, counted);
    return h;
}
uint64_t fccPageSigFromLayers(const std::vector<FccLayerIn>& layers) {
    return pageSigImpl(layers);
}
uint64_t fccPageSigFromLayers(const std::vector<FccLayer>& layers) {
    return pageSigImpl(layers);
}
// (#2944 写回) 指针视图版: 分组后 vector<const LayerT*> 与实体版逐位一致
template <typename LayerT>
static uint64_t pageSigPtrImpl(const std::vector<const LayerT*>& layers) {
    uint64_t h = 1469598103934665603ull;
    int counted = 0;
    for (const LayerT* l : layers) {
        if (!l) continue;
        if (l->type == "curve") {
            counted++;
            h = sigMix(h, (uint8_t)l->visible);
            h = sigMixFloat(h, l->opacity, 10000.0);
            h = sigMix(h, fccCurvesQuantHash(l->curves));
        } else if (l->image) {   // (#2944图像层)
            counted++;
            h = sigMix(h, (uint8_t)l->visible);
            h = sigMixFloat(h, l->opacity, 10000.0);
            h = sigImageLayer(h, l->imgHash, l->offX, l->offY, l->scaleX,
                              l->scaleY, l->rotation, l->imgEdited);
        } else if (l->type == "text") {   // (#2947文本层)
            counted++;
            h = sigMix(h, (uint8_t)l->visible);
            h = sigMixFloat(h, l->opacity, 10000.0);
            h = sigMixBytes(h, l->textboxes.data(), l->textboxes.size());
        }
    }
    h = sigMix(h, counted);
    return h;
}
uint64_t fccPageSigFromLayers(const std::vector<const FccLayerIn*>& layers) {
    return pageSigPtrImpl(layers);
}
uint64_t fccPageSigFromLayers(const std::vector<const FccLayer*>& layers) {
    return pageSigPtrImpl(layers);
}

std::string sigToHex(uint64_t v) {
    char buf[17];
    snprintf(buf, sizeof buf, "%016llx", (unsigned long long)v);
    return std::string(buf);
}

// ============================================================ 工程读写
static std::string extractAttrLocal(const std::string& tag, const std::string& name) {
    std::string key = name + "=\"";
    auto pos = tag.find(key);
    if (pos == std::string::npos) return "";
    auto end = tag.find('\"', pos + key.size());
    if (end == std::string::npos) return "";
    return xmlUnescape(tag.substr(pos + key.size(), end - pos - key.size()));
}

static bool readFileBytes(const std::string& path, std::string& out) {
    out.clear();
#ifdef _WIN32
    FILE* f = _wfopen(pdfpaths::pdfWideFromUtf8(path).c_str(), L"rb");
#else
    FILE* f = fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

static bool writeFileBytes(const std::string& path, const std::string& data) {
#ifdef _WIN32
    FILE* f = _wfopen(pdfpaths::pdfWideFromUtf8(path).c_str(), L"wb");
#else
    FILE* f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;
    if (!data.empty()) fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return true;
}

// .fcc 落盘: STORED ZIP(mimetype → data/layerN.png[+data/blank.png] → stack.xml → ".fcc.json")
// 像素层全部画布尺寸(规避 Krita top-down 误判); 空 rgba 曲线层共享 blank 条目
bool saveFccProject(const std::string& path, const FccProject& proj) {
    // (#2960) 图层可为空(增量片段=该页无可提取对象); 画布必须有效
    if (proj.canvasW <= 0 || proj.canvasH <= 0) return false;
    std::vector<ZipEntry> entries;
    // mimetype(必须第一个)
    ZipEntry me;
    me.name = "mimetype";
    me.data = "image/x-fcp";
    me.crc = crc32Calc(me.data.data(), me.data.size());
    entries.push_back(std::move(me));
    // 空白共享条目(曲线层像素: PNG alpha→eraseMask, 全透明)
    std::string blankPng;
    int layerIdx = 0;
    bool needBlank = false;
    for (const auto& l : proj.layers)
        if (l.rgba.empty() && (!l.curves.empty() || l.type == "text")) { needBlank = true; break; }
    if (needBlank) {
        blankPng = encodePngRgba(std::vector<uint8_t>((size_t)proj.canvasW * proj.canvasH * 4, 0),
                                 proj.canvasW, proj.canvasH);
    }
    std::string stackXml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    stackXml += "<image w=\"" + std::to_string(proj.canvasW) + "\" h=\"" + std::to_string(proj.canvasH) + "\"";
    stackXml += " fcc_version=\"1\"";
    stackXml += ">\n  <stack>\n";
    for (const auto& l : proj.layers) {
        std::string src;
        if (!l.rgba.empty()) {
            // (#2944图像层) 原生尺寸(w/h 与像素数一致时), 否则画布尺寸(bg/手工层)
            int lw = proj.canvasW, lh = proj.canvasH;
            if (l.w > 0 && l.h > 0 && l.rgba.size() == (size_t)l.w * l.h * 4) {
                lw = l.w; lh = l.h;
            }
            std::string png = encodePngRgba(l.rgba, lw, lh);
            if (png.empty()) return false;
            src = "data/layer" + std::to_string(layerIdx) + ".png";
            ZipEntry e;
            e.name = src;
            e.data = std::move(png);
            e.crc = crc32Calc(e.data.data(), e.data.size());
            entries.push_back(std::move(e));
            layerIdx++;
        } else {
            src = "data/blank.png";
        }
        stackXml += "    <layer src=\"" + src + "\" name=\"" + xmlEscape(l.name) + "\"";
        stackXml += " fcc_type=\"" + l.type + "\"";
        if (l.page >= 0) stackXml += " fcc_page=\"" + std::to_string(l.page) + "\"";   // (#2944) 页归宿
        if (!l.visible) stackXml += " visibility=\"hidden\"";
        stackXml += " fcc_locked=\"0\"";
        stackXml += " fcc_layer_id=\"" + std::to_string(layerIdx + 1) + "\"";
        if (!l.curves.empty()) {
            std::string cs = encodeCurvesAttr(l.curves);
            stackXml += " fcc_curves=\"" + cs + "\"";
            if (l.vectorMode) stackXml += " fcc_vector=\"1\"";
            stackXml += " fcc_vstyle=\"" + encodeVStyleAttr(l.curves) + "\"";
        } else if (l.vectorMode) {
            stackXml += " fcc_vector=\"1\"";
        }
        char ob[48];
        snprintf(ob, sizeof ob, " opacity=\"%.6f\"", l.opacity);
        stackXml += ob;
        // (#2944图像层) 摆放: 整型偏移(主工程 x/y 语义) + 缩放/旋转(非默认才写)
        {
            char pbuf[192];
            snprintf(pbuf, sizeof pbuf, " x=\"%d\" y=\"%d\"",
                     (int)std::floor(l.offX), (int)std::floor(l.offY));
            stackXml += pbuf;
            if (l.scaleX != 1.0 || l.scaleY != 1.0) {
                snprintf(pbuf, sizeof pbuf, " fcc_scale_x=\"%.9g\" fcc_scale_y=\"%.9g\"",
                         l.scaleX, l.scaleY);
                stackXml += pbuf;
            }
            if (l.rotation != 0.0) {
                snprintf(pbuf, sizeof pbuf, " fcc_rotation=\"%.9g\"", l.rotation);
                stackXml += pbuf;
            }
        }
        // (#2944图像层) 自有标记: 基线 hash + 基线摆放(off,scale) + 原页矩阵(pt) + 像素编辑标记
        if (l.image) {
            stackXml += " fcc_img=\"1\"";
            if (!l.imgHash.empty()) stackXml += " fcc_img_h=\"" + l.imgHash + "\"";
            char bbuf[128];
            snprintf(bbuf, sizeof bbuf, "%.9g,%.9g,%.9g,%.9g",
                     l.imgBaseOffX, l.imgBaseOffY, l.imgBaseScaleX, l.imgBaseScaleY);
            stackXml += " fcc_img_bbox=\"" + std::string(bbuf) + "\"";
            if (!l.imgMat.empty()) stackXml += " fcc_img_m=\"" + l.imgMat + "\"";
            if (l.imgEdited) stackXml += " fcc_img_edit=\"1\"";
        }
        // (#2947文本层) 文本框集合属性(串内 base64/数字, 无 XML 特殊字符 → 与
        // fcc_curves 同风格原样写入, 不转义)
        if (l.type == "text" && !l.textboxes.empty())
            stackXml += " fcc_textboxes=\"" + l.textboxes + "\"";
        // (#2952 D3/R4) 对象层锚点: 顶层对象序 csv(底层矢量/矢量/图像层)
        if (!l.objIdx.empty()) {
            std::string csv;
            for (size_t i = 0; i < l.objIdx.size(); i++) {
                if (i) csv += ",";
                csv += std::to_string(l.objIdx[i]);
            }
            stackXml += " fcc_objidx=\"" + csv + "\"";
        }
        // (#2968) curve 合并层分段(写回逐对象配对依据; 串仅数字/:/| 无 XML 转义)
        if (!l.objSegs.empty())
            stackXml += " fcc_objsegs=\"" + l.objSegs + "\"";
        stackXml += "/>\n";
    }
    stackXml += "  </stack>\n</image>\n";
    if (needBlank) {
        ZipEntry be;
        be.name = "data/blank.png";
        be.data = std::move(blankPng);
        be.crc = crc32Calc(be.data.data(), be.data.size());
        entries.push_back(std::move(be));
    }
    {
        ZipEntry se;
        se.name = "stack.xml";
        se.data = std::move(stackXml);
        se.crc = crc32Calc(se.data.data(), se.data.size());
        entries.push_back(std::move(se));
    }
    if (!proj.metadataJson.empty()) {
        ZipEntry je;
        je.name = ".fcc.json";   // (#3036) 容器内部元数据条目名(取代旧metadata.json)
        je.data = proj.metadataJson;
        je.crc = crc32Calc(je.data.data(), je.data.size());
        entries.push_back(std::move(je));
    }
    std::string zip = buildZipStore(entries);
    if (!writeFileBytes(path, zip)) return false;
    // (#3036/#15375) 不再写 .fcc_cache sidecar — .fcc 元数据唯一载体=容器
    // ".fcc.json" 条目(宿主 collectFcpMetadata/loadFcpMetadata 同口径读)
    return true;
}

// PNG/WebP 尺寸探测(Krita top-down 检测用; AVIF 不探测=视画布尺寸, 记录限制)
static bool probeImageSize(const std::string& bytes, int& w, int& h) {
    w = h = 0;
    if (bytes.size() >= 24 && !memcmp(bytes.data(), "\x89PNG", 4)) {
        w = (int)(((uint32_t)(uint8_t)bytes[16] << 24) | ((uint32_t)(uint8_t)bytes[17] << 16) |
                  ((uint32_t)(uint8_t)bytes[18] << 8) | (uint32_t)(uint8_t)bytes[19]);
        h = (int)(((uint32_t)(uint8_t)bytes[20] << 24) | ((uint32_t)(uint8_t)bytes[21] << 16) |
                  ((uint32_t)(uint8_t)bytes[22] << 8) | (uint32_t)(uint8_t)bytes[23]);
        return w > 0 && h > 0;
    }
    if (bytes.size() >= 30 && !memcmp(bytes.data(), "RIFF", 4) &&
        !memcmp(bytes.data() + 8, "WEBP", 4)) {
        const uint8_t* vp = (const uint8_t*)bytes.data() + 12;
        size_t left = bytes.size() - 12;
        for (int guard = 0; guard < 4 && left >= 8; guard++) {
            char tag[5] = {char(vp[0]), char(vp[1]), char(vp[2]), char(vp[3]), 0};
            uint32_t sz = (uint32_t)vp[4] | ((uint32_t)vp[5] << 8) | ((uint32_t)vp[6] << 16);
            const uint8_t* p = vp + 8;   // chunk payload 起点
            if (!strcmp(tag, "VP8X") && sz >= 10 && left >= 18) {
                // payload[4..6]=canvas w-1, [7..9]=h-1 (24bit LE)
                uint32_t cw = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16);
                uint32_t ch = (uint32_t)p[7] | ((uint32_t)p[8] << 8) | ((uint32_t)p[9] << 16);
                w = (int)cw + 1; h = (int)ch + 1;
                return w > 0 && h > 0;
            }
            if (!strcmp(tag, "VP8L") && sz >= 5 && left >= 13) {
                if (p[0] != 0x2f) break;
                uint32_t bits = (uint32_t)p[1] | ((uint32_t)p[2] << 8) |
                                ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24);
                w = (int)((bits & 0x3FFF) + 1);
                h = (int)(((bits >> 14) & 0x3FFF) + 1);
                return w > 0 && h > 0;
            }
            if (!strcmp(tag, "VP8 ") && sz >= 10 && left >= 18) {
                if (p[3] != 0x9d || p[4] != 0x01 || p[5] != 0x2a) break;
                w = (int)(((uint32_t)p[6] | ((uint32_t)p[7] << 8)) & 0x3FFF);
                h = (int)(((uint32_t)p[8] | ((uint32_t)p[9] << 8)) & 0x3FFF);
                return w > 0 && h > 0;
            }
            size_t adv = 8 + sz + (sz & 1);  // RIFF 块偶对齐
            if (adv > left) break;
            vp += adv; left -= adv;
        }
    }
    return false;
}

// 工程曲线读取(写回用): stack.xml + ".fcc.json"条目, 零像素解码
bool loadFccProjectCurves(const std::string& path, FccProjectIn& out) {
    out.layers.clear();
    out.canvasW = out.canvasH = 0;
    out.metadataJson.clear();
    std::string bytes;
    if (!readFileBytes(path, bytes)) return false;
    std::string stackXml;
    if (!readZipStore(bytes, "stack.xml", stackXml)) return false;
    {
        auto pos = stackXml.find("w=\"");
        if (pos != std::string::npos) out.canvasW = atoi(stackXml.c_str() + pos + 3);
        pos = stackXml.find("h=\"");
        if (pos != std::string::npos) out.canvasH = atoi(stackXml.c_str() + pos + 3);
    }
    if (out.canvasW <= 0 || out.canvasH <= 0) return false;
    // 第一遍: 收集层 + 尺寸探测(Krita top-down 检测, 镜像主工程)
    struct RawL { std::string tag, src; };
    std::vector<RawL> raws;
    bool hasCropped = false;
    {
        size_t searchPos = 0;
        while (true) {
            auto layerPos = stackXml.find("<layer", searchPos);
            if (layerPos == std::string::npos) break;
            auto layerEnd = stackXml.find("/>", layerPos);
            if (layerEnd == std::string::npos) break;
            RawL rl;
            rl.tag = stackXml.substr(layerPos, layerEnd - layerPos + 2);
            rl.src = extractAttrLocal(rl.tag, "src");
            searchPos = layerEnd + 2;
            if (!rl.src.empty()) {
                std::string ib;
                if (readZipStore(bytes, rl.src, ib) && !ib.empty()) {
                    int pw = 0, ph = 0;
                    if (probeImageSize(ib, pw, ph) &&
                        (pw != out.canvasW || ph != out.canvasH))
                        hasCropped = true;
                }
            }
            raws.push_back(std::move(rl));
        }
    }
    // 第二遍: 属性 → FccLayerIn(曲线+样式)
    std::vector<FccLayerIn> layers;
    for (const auto& rl : raws) {
        FccLayerIn li;
        li.name = extractAttrLocal(rl.tag, "name");
        li.type = extractAttrLocal(rl.tag, "fcc_type");
        // (#2944) 页归宿: fcc_page 缺失=-1(未标注, 写回按 metadata pdf_page)
        {
            std::string pg = extractAttrLocal(rl.tag, "fcc_page");
            li.page = pg.empty() ? -1 : atoi(pg.c_str());
        }
        li.vectorMode = extractAttrLocal(rl.tag, "fcc_vector") == "1";
        li.visible = extractAttrLocal(rl.tag, "visibility") != "hidden";
        li.opacity = 1.f;
        {
            auto op = extractAttrLocal(rl.tag, "opacity");
            if (!op.empty()) li.opacity = std::clamp((float)atof(op.c_str()), 0.f, 1.f);
        }
        std::string curvesAttr = extractAttrLocal(rl.tag, "fcc_curves");
        if (curvesAttr.empty()) {
            std::string blank;  // 无曲线仍保留层(normal 背景层)
        } else {
            parseCurvesAttr(curvesAttr, li.curves);
            // 旧档回退: 无 S token 命中且 fcc_vstyle 非空 → 位置配对
            bool anyTok = false;
            for (const auto& c : li.curves) if (c.styleTok) { anyTok = true; break; }
            if (!anyTok) {
                std::string vattr = extractAttrLocal(rl.tag, "fcc_vstyle");
                if (!vattr.empty()) parseVStyleAttr(vattr, li.curves);
            }
        }
        // (#2944图像层) 摆放几何 + 自有标记 + 像素条目名(写回按需解码)
        li.src = extractAttrLocal(rl.tag, "src");
        {
            // x/y 边界限定: 防 "y=\"" 误匹配 opacity="..." 尾部(镜像主工程 editor.cpp)
            auto xPos = rl.tag.find(" x=\"");
            if (xPos == std::string::npos) xPos = rl.tag.find("<x=\"");
            if (xPos != std::string::npos) li.offX = atof(rl.tag.c_str() + xPos + 4);
            auto yPos = rl.tag.find(" y=\"");
            if (yPos == std::string::npos) yPos = rl.tag.find("<y=\"");
            if (yPos != std::string::npos) li.offY = atof(rl.tag.c_str() + yPos + 4);
            std::string s;
            s = extractAttrLocal(rl.tag, "fcc_scale_x");  if (!s.empty()) li.scaleX = atof(s.c_str());
            s = extractAttrLocal(rl.tag, "fcc_scale_y");  if (!s.empty()) li.scaleY = atof(s.c_str());
            s = extractAttrLocal(rl.tag, "fcc_rotation"); if (!s.empty()) li.rotation = atof(s.c_str());
            li.image = extractAttrLocal(rl.tag, "fcc_img") == "1";
            li.imgEdited = extractAttrLocal(rl.tag, "fcc_img_edit") == "1";
            li.imgHash = extractAttrLocal(rl.tag, "fcc_img_h");
            {   // fcc_img_bbox = "offX,offY,scaleX,scaleY" 基线摆放
                std::string bb = extractAttrLocal(rl.tag, "fcc_img_bbox");
                size_t q = 0, n = 0;
                while (q < bb.size() && n < 4) {
                    size_t comma = bb.find(',', q);
                    double v = atof(bb.c_str() + q);
                    if (n == 0) li.imgBaseOffX = v;
                    else if (n == 1) li.imgBaseOffY = v;
                    else if (n == 2) li.imgBaseScaleX = v;
                    else li.imgBaseScaleY = v;
                    n++;
                    if (comma == std::string::npos) break;
                    q = comma + 1;
                }
            }
            li.imgMat = extractAttrLocal(rl.tag, "fcc_img_m");
        }
        // (#2947文本层) 文本框集合(宿主保存/写回读取共用; 原样读, 与 fcc_curves 一致)
        li.textboxes = extractAttrLocal(rl.tag, "fcc_textboxes");
         // (#2952 D3/R4) 对象层锚点 fcc_objidx="csv"(顶层对象序; 空缺=旧档/非对象层)
         {
             std::string csv = extractAttrLocal(rl.tag, "fcc_objidx");
             size_t q = 0;
             while (q < csv.size()) {
                 size_t comma = csv.find(',', q);
                 li.objIdx.push_back(atoi(csv.c_str() + q));
                 if (comma == std::string::npos) break;
                 q = comma + 1;
             }
         }
         // (#2968) curve 合并层分段 fcc_objsegs="objIdx:cnt|..."(原样读, 串无转义)
         li.objSegs = extractAttrLocal(rl.tag, "fcc_objsegs");
         layers.push_back(std::move(li));
    }
    // (#2944图像层) .fcc(fcp 容器, stack.xml 恒含 fcc_version)图层序规范为 bottom-up,
    // 不做 Krita top-down 反转(图像层原生尺寸会使 hasCropped 误判); 仅无该标记
    // (ORA 类)且存在裁剪层时才反转。
    if (hasCropped && stackXml.find("fcc_version") == std::string::npos)
        std::reverse(layers.begin(), layers.end());
    out.layers = std::move(layers);
    readZipStore(bytes, ".fcc.json", out.metadataJson);   // (#3036) 容器元数据条目
    return true;
}

// ---------------------------------------------------------------- (#2960) 增量基线合并
// (#3036/#15375) .fcc 元数据唯一载体 = 容器内".fcc.json"条目(旧sidecar废除)。
// tmp+MoveFileExW 原子替换(与写回基线更新同惯例)。
static bool replaceFileAtomic(const std::string& tmpPath, const std::string& destPath) {
#ifdef _WIN32
    if (MoveFileExW(pdfpaths::pdfWideFromUtf8(tmpPath).c_str(),
                    pdfpaths::pdfWideFromUtf8(destPath).c_str(),
                    MOVEFILE_REPLACE_EXISTING) != 0) return true;
    // 目标被占用等场景: 先删后移(与主工程 writeFcpZipEntries 同兜底)
    DeleteFileW(pdfpaths::pdfWideFromUtf8(destPath).c_str());
    return MoveFileExW(pdfpaths::pdfWideFromUtf8(tmpPath).c_str(),
                       pdfpaths::pdfWideFromUtf8(destPath).c_str(),
                       MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(tmpPath.c_str(), destPath.c_str()) == 0;
#endif
}

// "p:v,p:v" → 有序表(非法条目丢弃; 值内无逗号/引号)
static void parsePageTable(const std::string& v,
                           std::vector<std::pair<int, std::string>>& out) {
    size_t p = 0;
    while (p < v.size()) {
        size_t comma = v.find(',', p);
        std::string item = v.substr(p, comma == std::string::npos ? std::string::npos : comma - p);
        size_t colon = item.find(':');
        if (colon != std::string::npos)
            out.push_back({atoi(item.c_str()), item.substr(colon + 1)});
        if (comma == std::string::npos) break;
        p = comma + 1;
    }
}

static std::string buildPageTable(const std::vector<std::pair<int, std::string>>& t) {
    std::string s;
    for (const auto& kv : t) {
        if (!s.empty()) s += ",";
        s += std::to_string(kv.first) + ":" + kv.second;
    }
    return s;
}

// metadata JSON 字符串键读取(值须无转义字符 — 基线串均为 hex/分号/数字)
static bool metaGetStrKey(const std::string& json, const char* key, std::string& out) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return false;
    size_t vEnd = json.find('"', p + pat.size());
    if (vEnd == std::string::npos) return false;
    out = json.substr(p + pat.size(), vEnd - p - pat.size());
    return true;
}

// (#3036/#15375) 工程页基线条目合并: 读容器".fcc.json"条目 → 改页表 →
// 替换/新建该条目 → tmp+原子替换重打包(无sidecar)。value=nullptr → 删该页条目。
bool mergeProjectPageEntry(const std::string& projectPath, const char* key,
                           int page, const std::string* value) {
    if (!key || projectPath.empty()) return false;
    std::string bytes;
    if (!readFileBytes(projectPath, bytes)) return false;
    std::vector<ZipEntry> entries;
    if (!readZipStoreAll(bytes, entries)) return false;
    std::string meta;
    readZipStore(bytes, ".fcc.json", meta);
    if (meta.empty()) meta = "{}";
    std::vector<std::pair<int, std::string>> table;
    std::string cur;
    if (metaGetStrKey(meta, key, cur)) parsePageTable(cur, table);
    std::vector<std::pair<int, std::string>> next;
    for (auto& kv : table)
        if (kv.first != page) next.push_back(std::move(kv));
    if (value) next.push_back({page, *value});
    std::sort(next.begin(), next.end(),
              [](const std::pair<int, std::string>& a, const std::pair<int, std::string>& b) {
                  return a.first < b.first;
              });
    std::string newVal = buildPageTable(next);

    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = meta.find(pat);
    if (p != std::string::npos) {
        size_t vEnd = meta.find('"', p + pat.size());
        if (vEnd == std::string::npos) return false;
        meta = meta.substr(0, p + pat.size()) + newVal + meta.substr(vEnd);
    } else {
        size_t rb = meta.rfind('}');
        if (rb == std::string::npos) return false;
        std::string prefix = meta.substr(0, rb);
        if (prefix.size() > 1 && prefix.back() != '{')
            meta = prefix + ",\"" + key + "\":\"" + newVal + "\"}";
        else
            meta = prefix + "\"" + key + "\":\"" + newVal + "\"}";
    }
    // 容器".fcc.json"条目替换/新建 → 重打包原子替换(#3036 无sidecar)
    bool found = false;
    for (auto& e : entries) {
        if (e.name != ".fcc.json") continue;
        e.data = meta;
        e.crc = crc32Calc(meta.data(), meta.size());
        found = true;
        break;
    }
    if (!found) {
        ZipEntry me;
        me.name = ".fcc.json";
        me.data = meta;
        me.crc = crc32Calc(meta.data(), meta.size());
        entries.push_back(std::move(me));
    }
    std::string zip = buildZipStore(entries);
    std::string tmp = projectPath + ".meta.tmp";
    if (!writeFileBytes(tmp, zip)) return false;
    if (!replaceFileAtomic(tmp, projectPath)) {
#ifdef _WIN32
        DeleteFileW(pdfpaths::pdfWideFromUtf8(tmp).c_str());
#else
        remove(tmp.c_str());
#endif
        return false;
    }
    return true;
}


} // namespace pdffcc
