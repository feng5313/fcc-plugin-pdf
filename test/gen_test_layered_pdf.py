#!/usr/bin/env python3
"""gen_test_layered_pdf.py — (#2968) 分层合并夹具 test.pdf
P1 按调用序产 28 个顶层对象(逐对象层=29 层含 bg, 同类连续分段合并后 = 8 层):
  obj0-7   8 个不同色填充矩形   → CURVE 段1(一层 "P1 矢量1-8")
  obj8-11  4 段文本             → TEXT 段1(一层 "P1 文本9-12")
  obj12    IMAGE                → 图像层("P1 图像13")
  obj13-20 8 个不同色描边矩形   → CURVE 段2(一层 "P1 矢量14-21")
  obj21    IMAGE                → 图像层("P1 图像22")
  obj22    IMAGE                → 图像层("P1 图像23")
  obj23-27 5 段文本             → TEXT 段2(一层 "P1 文本24-28")
8 色/描边色互异防 PDFium 相邻同状态路径合并; 每段之间由 IMAGE/异类打断(分段依据)。
依赖 pymupdf; 缺失时打印 SKIP 由测试端跳过。
"""
import sys
import zlib
import struct

def png_bytes(w, h, rgb):
    # 纯色 RGB8 PNG(自写编码, 无外部图像依赖)
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    row = b"\x00" + bytes(rgb[:3]) * w
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(row * h)) + chunk(b"IEND", b""))

try:
    import pymupdf
except ImportError:
    print("SKIP: pymupdf 不可用")
    sys.exit(2)

W, H = 595, 842

# 8 组互异颜色(fill 段与 stroke 段内部再互异)
COLORS = [(1, 0, 0), (0, 1, 0), (0, 0, 1), (1, 1, 0),
          (1, 0, 1), (0, 1, 1), (0.5, 0, 0), (0, 0.5, 0.5)]
STROKE_COLORS = [(1, 0.5, 0), (0.5, 1, 0), (0, 0.5, 1), (1, 0, 0.5),
                 (0.5, 0, 1), (0, 1, 0.5), (0.6, 0.3, 0), (0.3, 0.6, 0.3)]

doc = pymupdf.open()
p1 = doc.new_page(width=W, height=H)

# ---- CURVE 段1: 8 个不同色填充矩形(obj0-7) ----
for i, c in enumerate(COLORS):
    x, y = 40 + (i % 4) * 130, 40 + (i // 4) * 110
    p1.draw_rect(pymupdf.Rect(x, y, x + 110, y + 90), color=None, fill=c)

# ---- TEXT 段1: 4 段文本(obj8-11) ----
for i in range(4):
    p1.insert_text((40 + i * 130, 280), "TXTA%d" % i, fontsize=14)

# ---- IMAGE obj12 ----
p1.insert_image(pymupdf.Rect(40, 300, 280, 420), stream=png_bytes(120, 80, (200, 30, 30)))

# ---- CURVE 段2: 8 个不同色描边矩形(obj13-20) ----
for i, c in enumerate(STROKE_COLORS):
    x, y = 40 + (i % 4) * 130, 440 + (i // 4) * 110
    p1.draw_rect(pymupdf.Rect(x, y, x + 110, y + 90), color=c, width=2, fill=None)

# ---- IMAGE obj21, obj22 ----
p1.insert_image(pymupdf.Rect(300, 300, 520, 420), stream=png_bytes(200, 60, (30, 30, 200)))
p1.insert_image(pymupdf.Rect(300, 440, 440, 580), stream=png_bytes(90, 90, (30, 200, 30)))

# ---- TEXT 段2: 5 段文本(obj23-27) ----
for i in range(5):
    p1.insert_text((40 + i * 105, 680), "TXTB%d" % i, fontsize=16)

out = sys.argv[1] if len(sys.argv) > 1 else "test.pdf"
doc.save(out, deflate=False)
print("OK: %s (%d bytes)" % (out, __import__("os").path.getsize(out)))
