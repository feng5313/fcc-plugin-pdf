// test_pdf_vector.cpp — 矢量格式层单测(pdf_fcc_format)
// 覆盖: crc32/adler32 已知向量、zlib 流结构、PNG 结构、曲线串/样式串往返、
// S token 兼容性(无逗号)、ZIP 往返、工程落盘→重读闭环。
// PNG IDAT inflate 合法性由 test/verify_fcc_png.py(python zlib)外部校验。
#include "../src/pdf_fcc_format.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#endif

using namespace pdffcc;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

static bool feq(float a, float b, float eps = 1e-5f) { return std::abs(a - b) <= eps; }

static void testChecksums() {
    // crc32("123456789") = 0xCBF43926; adler32 = 0x091E01DE
    CHECK(crc32Calc("123456789", 9) == 0xCBF43926u, "crc32 known vector");
    CHECK(adler32Calc("123456789", 9) == 0x091E01DEu, "adler32 known vector");
    CHECK(crc32Calc("", 0) == 0, "crc32 empty");
    CHECK(adler32Calc("", 0) == 1, "adler32 empty");
}

static void testZlib() {
    const char* d = "hello fcc vector format";
    auto zs = zlibStore((const uint8_t*)d, strlen(d));
    CHECK(zs.size() > 6 && (uint8_t)zs[0] == 0x78 && (uint8_t)zs[1] == 0x01, "zlibStore header");
    uint32_t tail = ((uint32_t)(uint8_t)zs[zs.size()-4] << 24) | ((uint32_t)(uint8_t)zs[zs.size()-3] << 16)
                  | ((uint32_t)(uint8_t)zs[zs.size()-2] << 8) | (uint8_t)zs[zs.size()-1];
    CHECK(tail == adler32Calc(d, strlen(d)), "zlibStore adler tail");

    // 全零数据 fixed deflate: 体积应远小于 stored
    std::vector<uint8_t> zeros(794 * 1123 * 4 + 1123, 0);  // A4@96dpi 全透明行数据
    auto zf = zlibDeflateFixed(zeros.data(), zeros.size());
    auto zss = zlibStore(zeros.data(), zeros.size());
    CHECK(zf.size() > 4 && (uint8_t)zf[0] == 0x78 && (uint8_t)zf[1] == 0x01, "deflateFixed header");
    CHECK(zf.size() < zss.size() / 100, "deflateFixed compresses zeros");
    printf("  [info] zeros %zu bytes: stored=%zu, fixed=%zu\n", zeros.size(), zss.size(), zf.size());
    // 非零随机数据不崩且头尾正确
    std::vector<uint8_t> rnd(1000);
    unsigned seed = 12345;
    for (auto& b : rnd) { seed = seed * 1103515245 + 12345; b = (uint8_t)(seed >> 16); }
    auto zr = zlibDeflateFixed(rnd.data(), rnd.size());
    CHECK(zr.size() > 6 && zr.size() < rnd.size() * 2, "deflateFixed random data bounded");
    uint32_t tail2 = ((uint32_t)(uint8_t)zr[zr.size()-4] << 24) | ((uint32_t)(uint8_t)zr[zr.size()-3] << 16)
                   | ((uint32_t)(uint8_t)zr[zr.size()-2] << 8) | (uint8_t)zr[zr.size()-1];
    CHECK(tail2 == adler32Calc(rnd.data(), rnd.size()), "deflateFixed adler tail");
}

static void testPng() {
    int w = 8, h = 6;
    std::vector<uint8_t> rgba((size_t)w * h * 4, 0);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        rgba[i] = (uint8_t)(i * 7); rgba[i+1] = (uint8_t)(i * 13);
        rgba[i+2] = (uint8_t)(i * 29); rgba[i+3] = 0x80;
    }
    auto png = encodePngRgba(rgba, w, h);
    CHECK(png.size() > 57, "png size");
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    CHECK(png.size() >= 8 && !memcmp(png.data(), sig, 8), "png signature");
    // IHDR: chunk 长度13 + "IHDR" + w h BE + 8,6,0,0,0 + crc
    CHECK(png.size() >= 33, "png ihdr present");
    CHECK(!memcmp(png.data() + 12, "IHDR", 4), "png ihdr tag");
    uint32_t pw = ((uint32_t)(uint8_t)png[16] << 24) | ((uint32_t)(uint8_t)png[17] << 16)
                | ((uint32_t)(uint8_t)png[18] << 8) | (uint8_t)png[19];
    uint32_t ph = ((uint32_t)(uint8_t)png[20] << 24) | ((uint32_t)(uint8_t)png[21] << 16)
                | ((uint32_t)(uint8_t)png[22] << 8) | (uint8_t)png[23];
    CHECK(pw == 8 && ph == 6, "png ihdr dims");
    CHECK((uint8_t)png[24] == 8 && (uint8_t)png[25] == 6, "png ihdr bitdepth/colortype");
    // IHDR CRC
    std::string crcIn(png.substr(12, 4 + 13));
    uint32_t icrc = ((uint32_t)(uint8_t)png[29] << 24) | ((uint32_t)(uint8_t)png[30] << 16)
                  | ((uint32_t)(uint8_t)png[31] << 8) | (uint8_t)png[32];
    CHECK(crc32Calc(crcIn.data(), crcIn.size()) == icrc, "png ihdr crc");
    // IEND 收尾
    CHECK(png.size() >= 12 && png.substr(png.size() - 12, 4) == std::string("IEND").substr(0, 4)
          || png.find("IEND") != std::string::npos, "png iend present");
    // 全透明大图压缩
    std::vector<uint8_t> blank(794 * 1123 * 4, 0);
    auto bpng = encodePngRgba(blank, 794, 1123);
    CHECK(bpng.size() < 32768, "png blank small (fixed huffman)");
    printf("  [info] blank 794x1123 png = %zu bytes\n", bpng.size());
}

static void testCurvesCodec() {
    // 1 条矩形 + 2 条开曲线, 含压力与样式
    std::vector<FccCurve> cs(3);
    cs[0].isRect = true;
    cs[0].xs = {0.1f, 0.9f, 0.9f, 0.1f};
    cs[0].ys = {0.1f, 0.1f, 0.9f, 0.9f};
    cs[0].fill = 1;
    cs[0].c1[0] = 200; cs[0].c1[1] = 30; cs[0].c1[2] = 40; cs[0].c1[3] = 255;
    cs[0].size = 2.5f;
    cs[1].open = true;
    cs[1].xs = {0.2f, 0.35f, 0.5f};
    cs[1].ys = {0.3f, 0.45f, 0.2f};
    cs[1].ps = {1.f, 0.7f, 0.9f};   // 中点压力≠1
    cs[1].line[0] = 20; cs[1].line[1] = 160; cs[1].line[2] = 90;
    cs[1].size = 6.f; cs[1].opacity = 0.8f;
    cs[2].xs = {0.4f, 0.5f, 0.6f, 0.7f};
    cs[2].ys = {0.6f, 0.7f, 0.55f, 0.5f};
    cs[2].inverted = true;

    auto attr = encodeCurvesAttr(cs);
    CHECK(attr.find("R:") == 0, "curves attr R prefix");
    CHECK(attr.find("|O:") != std::string::npos, "curves attr O prefix of 2nd");
    CHECK(attr.find("|I:") != std::string::npos, "curves attr I prefix of 3rd");
    // S token 无逗号(旧解析器安全)
    for (char ch : attr) {
        (void)ch;
    }
    auto st = encodeVStyleToken(cs[1]);
    CHECK(st[0] == 'S' && st.find(',') == std::string::npos, "vstyle token no comma");

    std::vector<FccCurve> back;
    CHECK(parseCurvesAttr(attr, back), "parse curves attr");
    CHECK(back.size() == 3, "curves count roundtrip");
    if (back.size() == 3) {
        CHECK(back[0].isRect && !back[0].open && !back[0].inverted, "flags c0");
        CHECK(back[0].xs.size() == 4, "c0 anchor count");
        CHECK(feq(back[0].xs[0], 0.1f) && feq(back[0].ys[3], 0.9f), "c0 anchor values");
        CHECK(back[0].fill == 1 && back[0].size > 2.4f && back[0].size < 2.6f, "c0 style from token");
        CHECK(back[0].c1[0] == 200 && back[0].c1[1] == 30 && back[0].c1[2] == 40, "c0 fill color");
        CHECK(back[1].open, "flags c1");
        CHECK(feq(back[1].ps[1], 0.7f, 1e-3f), "c1 pressure p2");
        CHECK(back[1].line[0] == 20 && back[1].line[1] == 160 && back[1].line[2] == 90, "c1 line color");
        CHECK(feq(back[1].opacity, 0.8f), "c1 opacity");
        CHECK(back[2].inverted && back[2].xs.size() == 4, "flags c2");
    }
    // vstyle 属性串位置配对回退
    std::vector<FccCurve> back2;
    parseCurvesAttr(attr, back2);
    for (auto& c : back2) c.styleTok = false;  // 模拟旧档无 token
    auto vattr = encodeVStyleAttr(cs);
    CHECK(parseVStyleAttr(vattr, back2), "parse vstyle attr");
    if (back2.size() == 3) {
        CHECK(feq(back2[1].size, 6.f, 1e-3f) && back2[1].fill == 0, "vstyle pos pairing c1");
        CHECK(back2[1].line[1] == 160, "vstyle pos pairing line");
    }
    // 容错: 尾部 ';' 与空串
    std::vector<FccCurve> t1;
    CHECK(parseCurvesAttr("", t1) && t1.empty(), "empty attr");
    CHECK(parseCurvesAttr("0.1,0.1;0.2,0.2;0.3,0.3", t1) && t1.size() == 1
          && t1[0].xs.size() == 3, "plain closed curve");
    // 闭合 2 锚点被丢弃, 开曲 2 锚点保留
    std::vector<FccCurve> t2;
    parseCurvesAttr("0.1,0.1;0.2,0.2", t2);
    CHECK(t2.empty(), "closed 2 anchors dropped");
    parseCurvesAttr("O:0.1,0.1;0.2,0.2", t2);
    CHECK(t2.size() == 1 && t2[0].open && t2[0].xs.size() == 2, "open 2 anchors kept");
}

static void testXml() {
    CHECK(xmlEscape("a<b>c&d\"e'f") == "a&lt;b&gt;c&amp;d&quot;e&apos;f", "xml escape");
    CHECK(xmlUnescape("a&lt;b&gt;c&amp;d&quot;e&apos;f") == "a<b>c&d\"e'f", "xml unescape");
    CHECK(xmlUnescape("&#65;&#x4E2D;") == "A\xe4\xb8\xad", "xml numeric entity");
}

static void testZip() {
    std::vector<ZipEntry> es;
    ZipEntry e1; e1.name = "mimetype"; e1.data = "image/x-fcp";
    e1.crc = crc32Calc(e1.data.data(), e1.data.size());
    ZipEntry e2; e2.name = "data/图层0.png"; e2.data = std::string(100, 'x');
    e2.crc = crc32Calc(e2.data.data(), e2.data.size());
    ZipEntry e3; e3.name = "stack.xml"; e3.data = "<image w=\"8\" h=\"6\"/>";
    e3.crc = crc32Calc(e3.data.data(), e3.data.size());
    es = {e1, e2, e3};
    auto zip = buildZipStore(es);
    CHECK(zip.size() > 200, "zip size");
    std::string out;
    CHECK(readZipStore(zip, "mimetype", out) && out == "image/x-fcp", "zip read entry1");
    CHECK(readZipStore(zip, "data/图层0.png", out) && out.size() == 100, "zip read utf8 name");
    CHECK(readZipStore(zip, "stack.xml", out) && out == "<image w=\"8\" h=\"6\"/>", "zip read entry3");
    CHECK(!readZipStore(zip, "nope.bin", out), "zip missing entry");
    // 损坏 CRC → 拒绝
    std::string corrupt = zip;
    size_t dataPos = 30 + 8;  // 条目1数据区
    if (dataPos < corrupt.size()) corrupt[dataPos] = (char)(corrupt[dataPos] ^ 0xFF);
    CHECK(!readZipStore(corrupt, "mimetype", out), "zip crc mismatch rejected");
}

static void testProjectRoundtrip() {
    FccProject proj;
    proj.canvasW = 64;
    proj.canvasH = 48;
    // 底: 背景 normal 层(实像素)
    FccLayer bg;
    bg.name = "PDF 背景";
    bg.type = "normal";
    bg.rgba.assign((size_t)64 * 48 * 4, 0);
    for (size_t i = 0; i < bg.rgba.size(); i += 4) bg.rgba[i + 2] = 0xFF;
    proj.layers.push_back(std::move(bg));
    // 中: curve 层(空像素→共享 blank)
    FccLayer curves1;
    curves1.name = "填充曲线";
    curves1.type = "curve";
    curves1.vectorMode = true;
    FccCurve c1;
    c1.isRect = true;
    c1.xs = {0.1f, 0.9f, 0.9f, 0.1f};
    c1.ys = {0.1f, 0.1f, 0.9f, 0.9f};
    c1.fill = 1;
    c1.c1[0] = 255; c1.c1[1] = 128; c1.c1[2] = 0;
    curves1.curves.push_back(c1);
    proj.layers.push_back(std::move(curves1));
    // 顶: curve 层(开曲线描边)
    FccLayer curves2;
    curves2.name = "描边曲线";
    curves2.type = "curve";
    curves2.vectorMode = true;
    curves2.opacity = 0.75f;
    curves2.objIdx = {1, 2};              // (#2968) 分段对象锚 csv
    curves2.objSegs = "1:1|2:1";          // (#2968) 分段表(逐对象曲线数)
    FccCurve c2;
    c2.open = true;
    c2.xs = {0.2f, 0.5f, 0.8f};
    c2.ys = {0.5f, 0.2f, 0.5f};
    c2.size = 3.f;
    c2.line[0] = 0; c2.line[1] = 0; c2.line[2] = 255;
    curves2.curves.push_back(c2);
    proj.layers.push_back(std::move(curves2));
    proj.metadataJson = "{\"pdf_source\":\"test.pdf\",\"page\":0}";

    auto tmp = std::filesystem::temp_directory_path() / "fcc_vec_test";
    std::filesystem::create_directories(tmp);
    auto fccPath = (tmp / "工程 v1.fcc").string();
    std::error_code ec;
    std::filesystem::remove(fccPath, ec);
    CHECK(saveFccProject(fccPath, proj), "save project");

    // 结构校验: stack.xml 内容
    std::string bytes, stackXml;
    {
#ifdef _WIN32
        std::wstring wp;
        wp.resize(MultiByteToWideChar(CP_UTF8, 0, fccPath.c_str(), -1, nullptr, 0) - 1);
        MultiByteToWideChar(CP_UTF8, 0, fccPath.c_str(), -1, wp.data(), (int)wp.size() + 1);
        FILE* f = _wfopen(wp.c_str(), L"rb");
#else
        FILE* f = fopen(fccPath.c_str(), "rb");
#endif
        if (f) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
            fclose(f);
        }
    }
    CHECK(!bytes.empty() && bytes.size() < 200000, "project file size (blank shared+compressed)");
    printf("  [info] project file = %zu bytes\n", bytes.size());
    CHECK(readZipStore(bytes, "stack.xml", stackXml), "read stack.xml");
    CHECK(stackXml.find("w=\"64\"") != std::string::npos && stackXml.find("h=\"48\"") != std::string::npos, "canvas dims");
    CHECK(stackXml.find("fcc_version=\"1\"") != std::string::npos, "fcc_version attr");
    CHECK(stackXml.find("PDF 背景") != std::string::npos, "layer name present");
    CHECK(stackXml.find("填充曲线") != std::string::npos, "curve layer name");
    CHECK(stackXml.find("fcc_type=\"normal\"") != std::string::npos, "normal layer type");
    CHECK(stackXml.find("fcc_type=\"curve\"") != std::string::npos, "curve layer type");
    CHECK(stackXml.find("fcc_vector=\"1\"") != std::string::npos, "vector mode flag");
    // (#2944 %.9g) 坐标以 float 无损十进制串输出(0.1f→"0.1"), 断言只看是否
    // 存在曲线属性; 值正确性由下方重读精确比较(无损往返判据)保证。
    CHECK(stackXml.find("R:0.1") != std::string::npos, "rect curve encoded");
    CHECK(stackXml.find("O:0.2") != std::string::npos, "open curve encoded");
    CHECK(stackXml.find("data/blank.png") != std::string::npos, "shared blank src");
    CHECK(stackXml.find("opacity=\"0.750000\"") != std::string::npos, "opacity attr");
    CHECK(stackXml.find("fcc_objidx=\"1,2\"") != std::string::npos, "(#2968) fcc_objidx segment csv");
    CHECK(stackXml.find("fcc_objsegs=\"1:1|2:1\"") != std::string::npos, "(#2968) fcc_objsegs segment table");
    CHECK(bytes.find("image/x-fcp") != std::string::npos, "mimetype first");

    // 曲线重读
    FccProjectIn in;
    CHECK(loadFccProjectCurves(fccPath, in), "load project curves");
    CHECK(in.canvasW == 64 && in.canvasH == 48, "in canvas dims");
    CHECK(in.layers.size() == 3, "in layer count");
    CHECK(in.metadataJson.find("test.pdf") != std::string::npos, "in metadata");
    if (in.layers.size() == 3) {
        CHECK(in.layers[0].type == "normal" && in.layers[0].curves.empty(), "in bg layer");
        CHECK(in.layers[1].type == "curve" && in.layers[1].vectorMode, "in curve layer1");
        CHECK(in.layers[1].curves.size() == 1 && in.layers[1].curves[0].isRect, "in rect curve");
        CHECK(in.layers[1].curves[0].fill == 1 && in.layers[1].curves[0].c1[0] == 255, "in rect style");
        CHECK(in.layers[2].curves.size() == 1 && in.layers[2].curves[0].open, "in open curve");
        CHECK((in.layers[2].objIdx == std::vector<int>{1, 2}), "(#2968) in objIdx roundtrip");
        CHECK(in.layers[2].objSegs == "1:1|2:1", "(#2968) in objSegs roundtrip");
        CHECK(feq(in.layers[2].curves[0].size, 3.f, 1e-3f), "in open style size");
        CHECK(in.layers[2].curves[0].line[2] == 255, "in open style color");
        CHECK(feq(in.layers[2].opacity, 0.75f), "in layer opacity");
        // (#2944 %.9g) float 坐标无损往返判据: 逐点精确相等(非容差)。
        // 外层括号保护 initializer_list 逗号, 避免 CHECK 宏参数分裂。
        CHECK((in.layers[1].curves[0].xs == std::vector<float>{0.1f, 0.9f, 0.9f, 0.1f} &&
               in.layers[1].curves[0].ys == std::vector<float>{0.1f, 0.1f, 0.9f, 0.9f}),
              "rect anchors bit-exact roundtrip (%.9g)");
        CHECK((in.layers[2].curves[0].xs == std::vector<float>{0.2f, 0.5f, 0.8f} &&
               in.layers[2].curves[0].ys == std::vector<float>{0.5f, 0.2f, 0.5f}),
              "open anchors bit-exact roundtrip (%.9g)");
    }
    // sidecar(宽路径检测) — 主工程约定 {dir}/.fcc_cache/{完整名含扩展}.fcc.json
    {
        std::string sidecar = (tmp / ".fcc_cache" / "工程 v1.fcc.fcc.json").string();
#ifdef _WIN32
        std::wstring ws;
        ws.resize(MultiByteToWideChar(CP_UTF8, 0, sidecar.c_str(), -1, nullptr, 0) - 1);
        MultiByteToWideChar(CP_UTF8, 0, sidecar.c_str(), -1, ws.data(), (int)ws.size() + 1);
        CHECK(std::filesystem::exists(ws), "sidecar exists (.fcc_cache)");
#else
        CHECK(std::filesystem::exists(sidecar), "sidecar exists (.fcc_cache)");
#endif
    }
    // 空层工程拒绝
    FccProject bad;
    CHECK(!saveFccProject((tmp / "bad.fcc").string(), bad), "empty project rejected");
}

int main() {
    printf("=== pdf_fcc_format 单测 ===\n");
    testChecksums();
    testZlib();
    testPng();
    testCurvesCodec();
    testXml();
    testZip();
    testProjectRoundtrip();
    printf("\n结果: %d 通过, %d 失败\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
