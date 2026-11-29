#!/usr/bin/env python3
"""PDF 矢量编辑集成测试(#2938): fcc.exe + debug-server + v47 编辑桥闭环
流程: 启动 fcc(测试PDF) → rpc editor.enter(桥→插件转换.fcc) → 轮询 info(active+3层)
  → rpc editor.save(保存工程+写回PDF) → 验证(PDF变化+工程文件+日志)
用法: python test_integration_vector.py [exe路径]
"""
import json, subprocess, sys, time, urllib.request, shutil, os
from pathlib import Path

PORT = 8638
FCC = sys.argv[1] if len(sys.argv) > 1 else r"D:\work\fcc\build\Release\fcc.exe"
TEST_DIR = Path(os.environ["TEMP"]) / "fcc_vec_integration"
SRC_PDF = Path(r"D:\work\fcc-plugin-pdf\test\test_vector.pdf")

def rpc(domain, op, args=None, timeout=15):
    body = json.dumps(args or {}).encode()
    req = urllib.request.Request(
        f"http://127.0.0.1:{PORT}/rpc/{domain}/{op}", data=body,
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode())

def main():
    # 准备隔离环境
    if TEST_DIR.exists(): shutil.rmtree(TEST_DIR)
    TEST_DIR.mkdir(parents=True)
    pdf = TEST_DIR / "integration.pdf"
    shutil.copy(SRC_PDF, pdf)
    proj = TEST_DIR / "integration_page0.fcc"
    src_size = pdf.stat().st_size
    print(f"[setup] pdf={pdf} ({src_size}B)")

    # 启动 fcc (5 秒自动退出; PDF 显示→插件注册)
    proc = subprocess.Popen(
        [FCC, str(pdf), "--debug-server", str(PORT), "--exit-sec", "12"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    out_lines = []
    t0 = time.time()

    # 等待 debug-server 就绪(health)
    ready = False
    for _ in range(60):
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{PORT}/health", timeout=1) as r:
                json.loads(r.read().decode())
                ready = True
                break
        except Exception:
            if proc.poll() is not None: break
            time.sleep(0.25)
    if not ready:
        print("[FAIL] debug-server 未就绪")
        return 1
    print(f"[ok] debug-server ready ({time.time()-t0:.1f}s)")

    # 等插件扫描完成(makeEditProjectForPath 需插件就绪; 最多 4s)
    for _ in range(32):
        info = rpc("app", "info")
        # 插件注册的扩展是否生效没有直接 env, 尝试 enter 即可(未就绪=普通进入, 层数不同)
        try:
            r = rpc("editor", "enter", {"path": str(pdf)})
            if r.get("ok"): break
        except Exception:
            pass
        time.sleep(0.15)
    print(f"[ok] editor enter issued ({time.time()-t0:.1f}s)")

    # 轮询编辑器激活+图层(桥成功=source 为 .fcc 工程+3 层含矢量曲线层)
    layer_ok = False
    proj_exists = False
    src_is_fcc = False
    for _ in range(50):
        try:
            info = rpc("editor", "info")
        except Exception:
            break  # 退出中
        src = info.get("source", "")
        if src.endswith(".fcc"):
            src_is_fcc = True
        if info.get("active"):
            canvas = info.get("canvas", [0, 0])
            w = canvas[0] if isinstance(canvas, list) else canvas.get("w", 0)
            if w > 0:
                layers = info.get("layers", [])
                names = [l.get("name", "") for l in layers]
                vecs = [l for l in layers if l.get("isVector") and l.get("isCurve")]
                print(f"[info] {len(layers)} layers {names} vectorCurves={len(vecs)}")
                print(f"[info] source={src}")
                if len(vecs) >= 2:
                    layer_ok = True
                    break
        if proj.exists():
            proj_exists = True
        if proc.poll() is not None: break
        time.sleep(0.2)
    if proj.exists(): proj_exists = True
    print(f"[{'ok' if proj_exists else 'FAIL'}] 工程文件 {'已生成' if proj.exists() else '缺失'}")
    print(f"[{'ok' if src_is_fcc else 'FAIL'}] 编辑 source 是 .fcc 工程(桥生效)")

    # 编辑验证: 曲线数通过保存后外部校验; 此处直接保存触发写回
    saved = False
    if layer_ok or proj_exists:
        try:
            r = rpc("editor", "save")
            saved = bool(r.get("ok"))
            print(f"[{'ok' if saved else 'FAIL'}] editor.save → {r}")
        except Exception as e:
            print(f"[FAIL] save rpc: {e}")
        # 等保存线程+写回完成(异步)
        for _ in range(30):
            try:
                info = rpc("editor", "info")
                if not info.get("saving", False): break
            except Exception:
                break
            time.sleep(0.2)

    # 收尾: 等 fcc 退出
    try:
        rest, _ = proc.communicate(timeout=20)
        if rest: out_lines.extend(rest.splitlines())
    except subprocess.TimeoutExpired:
        proc.kill()
        out_lines.extend(proc.communicate()[0].splitlines() or [])

    # 验证
    fails = []
    if not proj_exists: fails.append("工程文件未生成(桥未生效?)")
    if not layer_ok: fails.append("编辑器图层未含矢量层")
    if not saved: fails.append("保存失败")
    pdf_size2 = pdf.stat().st_size
    print(f"[info] pdf size: {src_size} → {pdf_size2}")
    if pdf_size2 == src_size and saved:
        fails.append("PDF 未被写回(尺寸未变)")
    # 日志证据
    log_all = "\n".join(out_lines)
    for key in ("编辑工程已生成", "写回源文件"):
        found = key in log_all
        print(f"[{'ok' if found else 'warn'}] 日志含'{key}'")
    # 工程结构(独立校验: python zipfile)
    if proj.exists():
        import zipfile
        z = zipfile.ZipFile(str(proj))
        names = z.namelist()
        sx = z.read("stack.xml").decode("utf-8")
        has_curves = "fcc_curves" in sx and "矢量" in sx
        has_meta = b"fcc_edit_source" in z.read("metadata.json") if "metadata.json" in names else False
        print(f"[{'ok' if has_curves else 'FAIL'}] 工程含矢量曲线层")
        print(f"[{'ok' if has_meta else 'FAIL'}] 工程 metadata 含写回键")
        if not has_curves: fails.append("工程无曲线层")
        if not has_meta: fails.append("工程无 fcc_edit_source")
    print(f"\n{'='*40}\n集成测试: {'全部通过' if not fails else '失败: '+ '; '.join(fails)}")
    return 0 if not fails else 1

if __name__ == "__main__":
    sys.exit(main())
