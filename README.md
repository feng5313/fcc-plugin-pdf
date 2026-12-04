# fcc PDF 插件（fcc-plugin-pdf）
# fcc PDF Plugin — view PDFs in fcc just like images

[fcc（风吹吹 / Fan See See）](https://github.com/feng5313/fcc) 看图软件的 PDF 文件格式插件。

## 安装 / Install

通过 fcc 扩展市场安装：

设置 → 扩展 → 搜索 `fcc-plugin-pdf` → 下载安装 → 重启 fcc 生效

## 发布 / Publish

仓库根级的 `fcc_pdf_plugin.dll` 是发布位——扩展市场下载的就是此处提交的 dll。运行 `build.bat` 构建成功后，最新产物会自动同步到根级，随后提交推送即完成发布：

```bat
git add fcc_pdf_plugin.dll
git commit -m "publish: <版本说明>"
git push origin main
```

- commit + push 到 `origin/main` 后，fcc 用户在 设置 → 扩展 搜索下载到的就是这份新 dll
- 只运行 `build.bat` 而不推送时，市场下载源保持不变

## 许可证 / License

- **本插件**：Apache-2.0 开源，完整条款见 [LICENSE](./LICENSE)
- [**PDFium**](https://github.com/chromium/pdfium)：Apache-2.0（发布物随附 `LICENSE-pdfium.txt`，全量组件许可原文见 `3rd/pdfium/licenses/`）
