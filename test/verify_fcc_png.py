# verify_fcc_png.py — 外部校验: .fcc 工程内 PNG 条目可被标准 zlib/stbi 兼容解码
# 用法: python verify_fcc_png.py <path.fcc>
# 校验: ZIP STORED 可读(zipfile) → PNG IHDR → IDAT zlib.decompress → 逐行重建像素 → 尺寸/内容断言
import sys, zipfile, struct, zlib

def check(path):
    z = zipfile.ZipFile(path)
    names = z.namelist()
    print("entries:", names)
    assert names[0] == "mimetype", "mimetype must be first"
    assert z.read("mimetype") == b"image/x-fcp", "mimetype content"
    stack = z.read("stack.xml").decode("utf-8")
    print("stack.xml head:", stack.split("\n")[1])
    ok = True
    for n in names:
        if not n.endswith(".png"):
            continue
        data = z.read(n)
        assert data[:8] == bytes([0x89]) + b"PNG\r\n\x1a\n", f"{n}: sig"
        pos = 8
        idat = b""
        w = h = None
        while pos + 8 <= len(data):
            (ln,) = struct.unpack(">I", data[pos:pos+4])
            typ = data[pos+4:pos+8]
            payload = data[pos+8:pos+8+ln]
            (crc,) = struct.unpack(">I", data[pos+8+ln:pos+12+ln])
            import binascii
            assert binascii.crc32(typ + payload) & 0xFFFFFFFF == crc, f"{n}: chunk crc {typ}"
            if typ == b"IHDR":
                w, h, bd, ct, comp, filt, inter = struct.unpack(">IIBBBBB", payload)
                assert bd == 8 and ct == 6, f"{n}: ihdr 8bit rgba"
                assert comp == 0 and filt == 0 and inter == 0
                print(f"{n}: {w}x{h} RGBA8")
            elif typ == b"IDAT":
                idat += payload
            elif typ == b"IEND":
                assert ln == 0
            pos += 12 + ln
        assert pos == len(data), f"{n}: trailing bytes"
        raw = zlib.decompress(idat)  # 标准 inflate 校验
        assert len(raw) == h * (1 + w * 4), f"{n}: raw size {len(raw)} != {h*(1+w*4)}"
        # 逐行过滤字节必须为 0, 像素重建
        px = bytearray()
        for y in range(h):
            row = raw[y * (1 + w * 4):(y + 1) * (1 + w * 4)]
            assert row[0] == 0, f"{n}: filter byte row {y}"
            px += row[1:]
        # 内容断言: blank 全 0; 背景层 B=255
        if "blank" in n:
            assert not any(px), f"{n}: blank must be all zero"
            print(f"{n}: all-zero verified ({len(px)} bytes)")
        else:
            assert all(px[i] == 0 and px[i+1] == 0 and px[i+2] == 255 for i in range(0, len(px), 4)), \
                f"{n}: bg pixels must be blue"
            print(f"{n}: blue bg verified ({len(px)//4} px)")
    print("PNG-OK")
    return ok

if __name__ == "__main__":
    check(sys.argv[1] if len(sys.argv) > 1 else "")
