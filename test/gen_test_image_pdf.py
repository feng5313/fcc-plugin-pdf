# gen_test_image_pdf.py — 生成图像层单测夹具 test_image.pdf
# 结构(2页):
#   p1: 文字 + 路径(矢量) + 2张图像(不同摆放, 一张非等比缩放)
#   p2: 文字 + 3张图像(其中1张旋转90°, 1张与p1共享同源图像=重复hash配对场景)
# 依赖 pymupdf(本机已装); 缺失时打印 SKIP 由测试端跳过
import sys
import zlib
import struct


def png_bytes(w, h, rgb):
    # 纯色 RGB8 PNG(自写编码, 无外部图像依赖)
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)  # RGB8
    row = b"\x00" + bytes(rgb[:3]) * w
    raw = row * h
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


try:
    import pymupdf
except ImportError:
    print("SKIP: pymupdf 不可用")
    sys.exit(2)

RED = (200, 30, 30)
BLUE = (30, 30, 200)
GREEN = (30, 200, 30)

doc = pymupdf.open()

# ---- p1 ----
p1 = doc.new_page(width=595, height=842)
p1.insert_text((60, 100), "IMAGE-TEST-PAGE-1", fontsize=24)
p1.draw_rect(pymupdf.Rect(40, 40, 555, 800), color=(0, 0, 0), width=2)
png1 = png_bytes(120, 80, RED)    # 图像1: 120x80 原生
png2 = png_bytes(200, 60, BLUE)   # 图像2: 200x60
p1.insert_image(pymupdf.Rect(80, 200, 320, 320), stream=png1)   # 等比(默认keep_proportion)
p1.insert_image(pymupdf.Rect(80, 400, 460, 480), stream=png2,
                keep_proportion=False)   # 非等比(拉伸填满)

# ---- p2 ----
p2 = doc.new_page(width=595, height=842)
p2.insert_text((60, 100), "IMAGE-TEST-PAGE-2", fontsize=24)
png3 = png_bytes(90, 90, GREEN)
p2.insert_image(pymupdf.Rect(100, 200, 280, 380), stream=png1)              # 同源(重复hash)
p2.insert_image(pymupdf.Rect(300, 200, 420, 320), stream=png3, rotate=90)   # 旋转90°
p2.insert_image(pymupdf.Rect(100, 450, 400, 610), stream=png2)

out = "test_image.pdf"
doc.save(out, deflate=False)
print("OK: %s (%d bytes) pages=%d" % (out, __import__("os").path.getsize(out), doc.page_count))
