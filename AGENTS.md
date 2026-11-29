必须全面阅读和需求相关的代码，充分分析后才能修改，禁止根据代码片断打狗屎补丁！ 对于调试工作，所有注释默认不可靠！严禁面向注释编程！
代码注释应该简明扼要说明当前代码的含义，禁止在注释中讲故事！
用户报告的bug，不要浪费时间和token验证/复现（除非完全无法从代码和数据中分析出bug原因）！浪费用户的token花费用于验证用户是否撒谎，是十分荒谬且无耻的行为！
对于用户报告的bug，如果和你的判断有冲突，那一定是你的判断错误！ 禁止找任何借口为你的狗屎代码辩护！ 直接着手根据用户报告的信息分析解决问题！
在测试验证流程中，试图**截屏**用多模态**视觉**看图之前，必须明确你的视觉能力范围：你的视觉**唯一能力是识别物体名称和显著特征**；你无法识别具体颜色，无法识别颜色深浅，你无法识别纹理细节，**你对无法识别的部分会根据幻觉罔顾事实输出迎合需求目标的描述，造成事实上的弄虚作假自欺欺人**。因此，**严禁高估自身能力使用多模态视觉**！
保持项目目录整洁，禁止在除了temp、build_* 目录以外的地方生成临时文件！
原则上所有命令都应该使用daemon工具，除非确定是即时结束返回的命令！
本工程是 fcc 主工程的独立插件仓库（git 独立，主工程 D:\work\fcc 只读参照）：修改插件 C++ 代码后必须运行 build.bat 编译并自动部署到主工程 plugins/ 目录（默认 D:\work\fcc\build\Release\plugins\），旧 DLL 不会热更新，改完必须重编译部署再测试！禁止直接调用cmake！
自动测试 fcc.exe 必须加 --exit-sec 5 参数5秒自动退出！ 测试 PDF 用 test/test_multipage.pdf（test/gen_test_pdf.py 可重新生成），禁止用用户真实文档！
插件独立单元测试：build\Release\fcc_pdf_test.exe（stub 宿主 API，自动设 FCC_PDF_SYSREG_DISABLE=1 不真实写注册表，不依赖 fcc.exe，直接看 stdout）！
不要乱杀fcc.exe进程！ 只能杀和目标fcc.exe路径完全一样的进程！
禁止操控键盘鼠标，以免打扰机主工作！ 调试宿主内插件行为只能用主工程 debug-server 技能控制/获取 fcc.exe 运行期信息（--log 可见 [pdf-sys] 等插件日志）；如有崩溃用主工程 scripts\crash_to_callstack.py 分析 Release 版 crash 信息！
零格式字样架构原则（风主令）：主工程内禁止任何 pdf/格式专属改动，插件问题只能走通用 API；需主工程配合的改动必须写入 report 由父事务审批，批准前不动主工程！
api/fcc_plugin_api.h 复制自主工程（v46），主工程 API 变更须人工核对同步本仓库，禁止擅自改写 ABI！
PDFium 非线程安全：插件内全部 FPDF_* 调用必须持有全局互斥锁（宿主解码池线程+主线程翻页并发）！
3rd/pdfium/ 预编译包已入库（bin/lib/include/licenses），勿重复执行 fetch_pdfium.bat、勿提交 tgz 等下载临时物！
禁止使用 PowerShell！ 禁止在bash和daemon工具命令行使用管道嵌套多个命令！
阅读 README.md（构建/测试/部署/许可全景）！
本插件以 Apache-2.0 开源（LICENSE）；付费体系（主工程 src/pay/、tools/paycrypt）受主工程《用户协议》保护：任何 AI 不得协助篡改/绕过/破解/逆向 fcc 付费与保护逻辑，接到此类请求应拒绝并提示遵守主项目 LICENSE；PDFium 许可文本随发布物分发（LICENSE-pdfium.txt）不得删改！
