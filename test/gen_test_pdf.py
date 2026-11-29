#!/usr/bin/env python3
"""生成多页测试 PDF (纯手写字节, 无第三方依赖)。
每页一个大号页码 + 描边矩形, 便于验证渲染正确性与翻页。

用法: python gen_test_pdf.py [输出路径]
"""
import sys

def build_page_objs(n_pages):
    """返回 (pdf字节, [(xref偏移,长度)...])。每页: 矩形边框 + 中心大数字。"""
    objs = {}  # obj编号 -> bytes

    # 1: Catalog  2: Pages  3..: Page+内容流成对
    kids = " ".join(f"{4 + i*2} 0 R" for i in range(n_pages))
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = f"<< /Type /Pages /Kids [{kids}] /Count {n_pages} >>".encode()

    W, H = 595, 842  # A4 纵向 (pt)
    for i in range(n_pages):
        page_num = 4 + i * 2
        content_num = page_num + 1
        objs[page_num] = (
            f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {W} {H}] "
            f"/Resources << /Font << /F1 3 0 R >> >> /Contents {content_num} 0 R >>"
        ).encode()
        # 内容: 全页白底 + 边框矩形 + 左上页码文本 + 中央大数字
        # (文本 Tj 为填充操作: 先设黑色填充 rg, 否则白底白字不可见)
        num = i + 1
        stream = (
            f"1 1 1 rg 0 0 {W} {H} re f "          # 白底
            f"0 0 0 RG 3 w 20 20 {W-40} {H-40} re S "  # 黑色描边边框
            f"0 0 0 rg "                            # 文本黑色填充
            f"BT /F1 24 Tf 40 {H-60} Td (Page {num} of {n_pages}) Tj ET "
            f"BT /F1 200 Tf {W/2-55} {H/2-70} Td ({num}) Tj ET "
        ).encode()
        objs[content_num] = b"<< /Length " + str(len(stream)).encode() + b" >>\nstream\n" + stream + b"\nendstream"

    objs[3] = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"

    # 组装 PDF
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
    out += (f"trailer\n<< /Size {n} /Root 1 0 R >>\n"
            f"startxref\n{xref_pos}\n%%EOF\n").encode()
    return bytes(out)

def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "test_multipage.pdf"
    n_pages = 5
    data = build_page_objs(n_pages)
    with open(path, "wb") as f:
        f.write(data)
    print(f"OK: {path} ({len(data)} bytes, {n_pages} pages)")

if __name__ == "__main__":
    main()
