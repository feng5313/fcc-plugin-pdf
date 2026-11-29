#!/usr/bin/env python3
"""生成矢量编辑测试 PDF (纯手写字节, 无第三方依赖)。
页 400x300pt, 内容:
  1. 红填充矩形(50,50,80,60)        → 填充层
  2. 蓝描边矩形(200,50,80,60) 2w    → 描边层
  3. 绿填充+黑描边矩形(50,150) B    → 双层
  4. 灰折线描边(200,150→250,200→300,150)
  5. 橙贝塞尔描边(50,250 c...)
  6. cm 矩阵平移下红矩形(300,200,40,30 +20,+10)
  7. FORM XObject 内黑线(放大2倍平移50,220)
  8. 白底填充矩形(全页) — 也在 PATH 集合中
另含文本(TEXT 对象, 应留在背景)。
"""
import sys

W, H = 400, 300

PAGE_CONTENT = f"""1 1 1 rg 0 0 {W} {H} re f
1 0 0 rg 50 50 80 60 re f
0 0 1 RG 2 w 200 50 80 60 re S
0 1 0 rg 0 0 0 RG 1 w 50 150 60 60 re B
0.5 0.5 0.5 RG 1.5 w 200 150 m 250 200 l 300 150 l S
1 0.5 0 RG 3 w 50 250 m 100 280 150 220 200 250 c S
q 1 0 0 1 20 10 cm 0 0 1 rg 300 200 40 30 re f Q
q 2 0 0 2 50 220 cm /Fm1 Do Q
0 0 0 rg BT /F1 12 Tf 20 {H-20} Td (vector test) Tj ET"""

FORM_STREAM = b"0 0 0 RG 1 w 5 5 m 35 35 l 10 30 l S"

def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "test_vector.pdf"
    content = PAGE_CONTENT.encode()
    objs = {}
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {W} {H}] "
               f"/Resources << /Font << /F1 5 0 R >> /XObject << /Fm1 6 0 R >> >> "
               f"/Contents 4 0 R >>").encode()
    objs[4] = b"<< /Length " + str(len(content)).encode() + b" >>\nstream\n" + content + b"\nendstream"
    objs[5] = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"
    objs[6] = (b"<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] /Length "
               + str(len(FORM_STREAM)).encode() + b" >>\nstream\n" + FORM_STREAM + b"\nendstream")

    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0] * (len(objs) + 1)
    for num in sorted(objs):
        offsets[num] = len(out)
        out += f"{num} 0 obj\n".encode() + objs[num] + b"\nendobj\n"
    xref_pos = len(out)
    n = len(objs) + 1
    out += f"xref\n0 {n}\n".encode()
    out += b"0000000000 65535 f \n"
    for num in range(1, n):
        out += f"{offsets[num]:010d} 00000 n \n".encode()
    out += (f"trailer\n<< /Size {n} /Root 1 0 R >>\nstartxref\n{xref_pos}\n%%EOF\n").encode()
    with open(path, "wb") as f:
        f.write(bytes(out))
    print(f"OK: {path} ({len(out)} bytes)")

if __name__ == "__main__":
    main()
