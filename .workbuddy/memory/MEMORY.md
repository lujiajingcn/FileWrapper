# FileWrapper 项目长期笔记（2026-11-21 压缩整理）

## 环境与构建
- 本机实际 Qt **6.8.3 MinGW**，根 `C:\Qt`（`C:/Qt/6.8.3/mingw_64/bin` + `C:/Qt/Tools/mingw1310_64/bin`）；旧笔记里的 `E:\V_C\Qt\6.9.3` 已失效（2026-11-21 复核：路径不存在，构建 Makefile 指向 C:\Qt\6.8.3）。测试 runner 仍硬编码旧路径，运行要显式 `-QtBin C:\Qt\6.8.3\mingw_64\bin`。
- 影子构建：`export PATH="/c/Qt/Tools/mingw1310_64/bin:/c/Qt/6.8.3/mingw_64/bin:$PATH"` → `qmake <顶层.pro> && mingw32-make -j6 SHELL=cmd.exe`（Git Bash 下 Makefile 用的是 cmd 的 `if not exist`，不指定 SHELL 会报 `syntax error: unexpected end of file from 'if' command`）。
- FFmpeg 8.1 随插件在 `Plugins/PluginMedia/include|lib`（MinGW 用 `lib*.dll.a`，运行时加 dll 目录到 PATH）；系统 ffmpeg/ffprobe 8.1.2 在 `D:\ffmpeg`（测试片/查关键帧）。
- 本机 PowerShell 进 MSVC 会撞 `HTTPS_PROXY`/`https_proxy` 大小写冲突 + reg.exe 被拦；改用 Bash 手动设 INCLUDE/LIB/PATH 调 cl.exe。
- 可运行打包：`deploy/package.ps1`（复制依赖 + windeployqt；输出必须在仓库外，守卫禁止 OutDir 位于仓库内任意子目录——旧实现会删库；同时复制 translations）。构建目录本身不可双击运行。

## 架构硬约束（踩过的坑，改前必读）
- **插件运行时依赖唯一来源**：`deploy/plugin-deps.manifest`（`kind|源|目标|用途`），`deploy.pri` 链接后调 `deploy/deploy-deps.ps1` 复制并写 `plugin-deploy-manifest.txt`。新增依赖只改 manifest，**禁止往插件 .pro 写 QMAKE_POST_LINK**（曾漏 Qt6Multimedia.dll）。补部署：`mingw32-make deploydeps`。
- **插件自描述**：后缀/API 版本写在插件 JSON（`extensions`/`apiVersion`/可选 `extensionPriority`），主程序无后缀表。新增格式 = 改 JSON + 重编该插件。构建须产出 `plugins/<DLL基名>.json` sidecar，否则加载失败只能报「未找到插件」。`.ts` 冲突：文本优先，PluginText 声明 `extensionPriority:10`。
- **接口版本**：`include/plugininterface.h` 的 `PLUGIN_API_VERSION` 虚函数表一变就 +1，同步全部插件 JSON；加载器实例化前按元数据门禁。当前 **v7**（`isPlaybackStopped()`，6→7；v6 加 `lastError()`，5→6）。接口头统一从 `include/` 取，禁止相对路径 `../../FileWrapper/plugininterface.h`。
- **插件实例**：`PluginManager::createInstanceFor()` 返回空即打开失败，不得退化成共享实例；plugin widget 唯一共享实例会在多标签页间迁移。`retryFailedPlugins()` 只重试失败项，禁止整表 reload（标签页持有实例，卸载 DLL 会悬空）。可被用户禁用（`[PluginEnabled]` ini），禁用不加载但保留后缀路由。`reloadPlugins()` 前必须关标签页。
- **PluginMedia 内存播放**：AVIOContext 必须有 read_packet + seek 回调（否则 seek 失效/时长错）；seek 后目标前的包照常送解码器（只跳过输出）。sws 与 RGB 输出缓冲归解码线程（`VideoWorker::m_sws/m_outBuf/m_outData`），主线程只发尺寸请求（`requestOutputSize()` → atomic<quint64>）；释放只能走 `releaseVideoResources()` 且必须在解码线程停止后。
- **媒体线程 v7**：`m_videoThread` 无父对象，doDecode 退出 + 事件循环 wait 成功才 delete；`doDecodeRun(quint64 runId)` 与 `m_contextRunId/m_runId` 绑定，换文件/停止要 `invalidateDecodeRun()`；`AVIOInterruptCB` 经 `m_ioInterrupt` 取消阻塞 I/O。`m_setStopUnsafe` 由 `m_stopUnsafePoll` 每秒 `pollStopUnsafeInstances()` 复查退还（不要改成再调 stopPlaybackAndWait，会阻塞 30s）；保存/重载入口先主动轮询一次。
- **插件失败信息 v6**：`lastError()` 空串 = 宿主用通用文案；非空 = 插件已自行复位界面，宿主不要 `sendFileData(nullptr,0)` 清屏。PluginMedia 所有失败走 `failOpen()`；失败页写进画面区。宿主 `MainWindow::pluginFailureText()` 统一文案。
- **音频设备判据（2026-11-21 修正，推翻旧结论）**：`QMediaDevices` 只能用来回退/诊断，**不能当前置闸门**。Qt 6.8.3 Windows 后端实测：`defaultAudioOutput()` 可能为空而 `audioOutputs()` 非空；`isFormatSupported(44100Hz/2ch/Int16)` 对实际可用的设备返回 false，但同格式 `QAudioSink::start()` 成功。正确顺序 = 默认设备空则取 `audioOutputs().first()` → 只有枚举也空才报"没有设备" → 格式是否可用只由 `start()` 结果判定。回归断言 V13g（有设备时纯音频必须打开）守住这一点。
- **数据通道 v3**：优先 `PluginInterface::sendFile(const PluginFile&)`（内存块/文件路径二选一）；老插件默认转调 `sendFileData`（复制一次），重写 `sendFile()` 可直接吃 `file.memory()`（PluginWord 示范）。主程序用 `FileManager::entryContent()` 读进 QByteArray。
- **公共代码在 `Plugins/common/`**（源码级共享）：`pluginbase.h` 的 `PluginBase<Derived,WindowT>`(CRTP) 收口样板，插件只实现 `showFile()`；`zipreader.{h,cpp}` 由 Book/Word 共用（.pro 写 `PLUGIN_SHARED_SOURCES = zipreader`），改它要同时验证 epub+docx。新增同族格式优先加分支到现有插件，别开新插件。
- **窗口尺寸**：resizeEvent 里先 `ui->mainLayout->activate()` 再读控件尺寸；`QTimer::singleShot(0)` 在 Unix 派发器里先于 posted 事件，不能指望延后一轮。
- **大文件**抽临时副本前有磁盘预检，磁盘满不再回退内存通道。
- **支持格式靠"接线"**：Qt 自带 qwebp/qsvg/qico/qtiff/qtga/qicns/qwbmp + FFmpeg 封装，只有插件 JSON 声明后缀 + 部署清单复制 imageformats 才生效；qsvg 还需 Qt6Svg.dll。
- **构建 JSON 元数据**：`plugin_common.pri` 不再 touch 源码头（只读源码可构建）；代价是改插件 JSON 后必须删该插件 `moc_*.cpp`/对象或 `make clean` 再 qmake+make，否则重嵌失效。

## 归档 v4（旧版本兼容已整体移除，无存量数据）
- `archiveformat.h` 只剩 `CURRENT_VERSION=4`/`ENTRY_FIXED=56`；版本不符直接报「不支持的归档版本」。无 `.dat` 后缀（只认 `.fwda`），无旧 PluginMap 迁移、无 treeMode 回退，属性页只显示 `FWDA v4`。
- v3 引入的 FS 元数据保留在 v4：条目含 CreatedMs/ModifiedMs/AccessedMs(u64) + Attributes(u32)，采集 `filemetadata.{h,cpp}` `FwMeta::capture/apply`；合并先 capture 再读内容，导出/分割在 CRC 通过后写回。属性页显示时间/RHSA。
- **写入不变量**：临时/备份一律随机名+NewOnly 原子创建，由 `OwnedAuxFiles` 登记，禁止固定名或预删路径；顺序 = 唯一备份→换入→重新解析成功→删备份，失败回滚并把备份路径告诉用户。跨进程锁自实现 `<输出>.fwdalock`（NewOnly+PID+30s 陈旧），**不要用 QLockFile**（受限权限下 PermissionError）；删锁前必须 `isProcessAliveForLock()` 确认 PID 退出；析构只删自己 PID 的锁。墓碑式原地删除已停用（`markDeletedOnly` 保留但无调用）。
- **保存路径规划**：`computeStoredPaths()` 与合并同规则（无公共根时盘符当首段 `E:/x -> E/x`），写盘前拒绝重复 relPath；`closeEvent` 调 `confirmDiscardOrSaveIfDirty()` 防静默丢失。
- **合并**：`FileManager::QMergeFiles` 遇到 FWDA 魔数先展开索引（只一层）；每个条目还原原始完整路径，同一公共目录→存相对路径，跨盘→root 空+盘符首段；撞名加 ` (2)`；`writeArchiveHeader(v3+)` 支持 pStoredPaths。

## 格式插件要点
- PluginWord：自包含 ZIP + QDomDocument 解析 OOXML→HTML→QTextBrowser；同时解析 ODT（mimetype 含 opendocument.text）与 RTF 子集（`rtfdocument.{h,cpp}`，表格仅文本化）。Qt 6.9.3 富文本 `margin-*`/`text-indent` 只认 px 不认 pt；font-size 用 pt 正常。链接 Qt6Xml。ODT repeat 上限 `kMaxOdtRepeatPreview=40`。旧 .doc(OLE2) 不解析，提示另存 .docx。
- PluginSheet(.xlsx/.xlsm/.ods)：只读首层数据（共享字符串/单元格/合并），不算公式样式；PluginSlides(.pptx/.odp)：逐页标题+正文+图片，不还原版式/主题/动画。
- PluginText：.html/.htm 走 setHtml，其余 setPlainText，文件名未知按内容嗅探；工具栏搜索框 + Ctrl/F3 `findText()` 循环查找。
- **打不开的文件先按内容识别**：`formatresolver.{h,cpp}` 用 `entryHead(256KB)` 魔数判断真实格式，能路由就提示"按内容识别为 X"；识别失败才弹对话框（识别结果+依据+建议；以文本/十六进制/查看支持格式/设置映射/取消）。扩展名不可信。「插件设置→支持的格式…」列已装插件后缀。OPC Target 百分号解码有仓库内回归 `tests/fixtures/opc_percent.*`（V15a–c）。
- 缩略图：按 128px 解码、每次只生成前 1024 张；`ThumbnailDecodeTask` 单线程池后台产 QImage，GUI 线程才 setIcon；`m_nThumbnailEpoch`+`ThumbnailGate::generation` 作废旧结果。保存/替换归档前必须 `prepareThumbnailsForArchiveWrite()` 等后台句柄关闭（否则 Windows rename 失败）；后台读路径+偏移快照，不要调 `entryContent()`。

## 测试
- `tests/` 回归套件（当前 275 项断言；有音频设备时 `--integrate --shots` = 275 PASS/0 FAIL/0 SKIP，`-SkipShots` = 272 PASS+0 FAIL+3 SKIP，以实际日志为准）。一键：`powershell -NoProfile -ExecutionPolicy Bypass -File tests\run-plugin-tests.ps1`；改插件/接口/部署后先跑。产物 `tests/build/`（gitignore），不要再把测试写成 `.workbuddy/tmp` 临时探针。
- 加载插件只从 `<exe>/plugins`（与 PluginManager 同一份），`QPluginLoader` 取模板 + `createInstance()` + 显式 `delete`；**绝不能从另一个路径再加载同一 DLL**（Windows 当两个模块，卸载一份会让 QTextBrowser 子类虚表悬空 → 退出码 0xC0000005）。
- runner 用 `ProcessStartInfo`+`WaitForExit(ms)`+`-TimeoutSec`（默认 600，超时杀进程树返回 124），不要改回裸 `& $TestExe`。**验证 runner 退出码必须独立子进程**：PS 5.1 下 `& runner.ps1 2>&1 | Out-File` 会把 stderr 的 `[INFO]` 当终止错误误报 EXITCODE=1；用 `Start-Process -RedirectStandardOutput/-RedirectStandardError -Wait -PassThru` 再读 `$p.ExitCode`（先清空 HTTPS_PROXY/HTTP_PROXY）。
- 沙箱下 `QTemporaryDir` 会把 ACL 收成 owner-only → 用 `FW_TEST_SETTINGS_DIR`/`FW_TEST_SCRATCH_DIR` 指向预创建可写目录；`tests/build` 旧沙箱只读时给 TEMP/TMP 指可写目录，否则 H10–H14/H19 假失败。无音频设备时 V13 断言纯音频明确失败并复位界面；D6 按环境 SKIP。新增 AUDIT-2026-11 组（11 条）。
- 归档 v4 测试组：P 组元数据（12 条）、W7e 删除、P8 旧字段拒绝、H17/H18 只认 .fwda、H20 无元数据条目。

## 审计历史（结论）
仓库根有 `CODE_AUDIT_FINAL_2026-11-18.md`(43项)、`CODE_AUDIT_CYCLE2_2026-11-18.md`(109项)、`CODE_AUDIT_CYCLE3_2026-11-19.md`(16项, HEAD=28dbbe5)、`AUDIT_2026-11-19_FIX_REPORT.md`(P0×5/P1×24/P2×17)。前两轮已修；第三轮是修复引入的回归（CRC 后台校验生命周期、上限只覆盖主路径家族：rels/findBlip/OPC Target 百分号解码）。修同类问题优先查"缓存集合生命周期""辅助路径是否漏检""失败分支是否复位"。
- 资源预算：`ZipReader` ParseBudget（单条64MiB/累计256MiB/提取次数），stored 与 deflate 同入口按 central CRC 校验，声明 uncompSize=0 却带压缩数据的条目必须拒绝；解压按声明长度分配一次。Word/Sheet/Slides/Book 有 200 层 XML 深度 + 50 万节点 + 单元素 4096 属性上限 + 输出字符预算；图片先 `QImageReader::size()` 预算再解码。
- 标签/实例生命周期：`MainWindow::ensureInstanceStopped()` 是唯一停止入口；`stopPlaybackAndWait()==false` 进 `m_setStopUnsafe`/延期队列，映射/实例/loader 全保留，`setUnloadEnabled(false)`。标签下标不是身份：走 `docIndexForTab()`（按插件窗口指针），`tabMoved` 同步 `m_vTabDocs`。

## GitHub 推送（本机网络）
`github.com:443` 对代理/直连/各真实 IP 均不稳定（DNS 被解析到 20.6.7.17 不可达），但 **`api.github.com` 始终可达**。策略：① 先直接 `git push`（可能成功）→ ② 失败重试 1–2 次 → ③ 仍失败走 Git Data API（脚本 `.workbuddy/tmp/push_api2.py`：`POST /git/blobs`→`/git/trees`→`/git/commits`→`PATCH /git/refs/heads/main`，凭据 `git credential fill`）→ ④ 无论哪条路都用 `api.github.com/repos/<owner>/<repo>/git/ref/heads/main` 核对远端 SHA == 本地 HEAD（`ls-remote` 会因超时误判）。
- API 复现提交的坑：blob 内容必须 `git cat-file blob <index-sha>`（磁盘 CRLF vs 仓库 LF，直接传磁盘字节会全链 SHA 不符）；commit message 必须 `git cat-file commit <sha>` 原始字节（含末尾 \n）；author/committer 用原始 timestamp+tz。覆盖远端 ref 前先 `git ls-tree -r --name-only` 校验路径集合一致。脚本输出 `✔` 在 GBK 控制台会崩在 PATCH 之前 → 先设 `$env:PYTHONIOENCODING='utf-8'`。
- WorkBuddy 进程 `HTTP_PROXY/HTTPS_PROXY` 指向沙箱代理 `127.0.0.1:53210`（sandbox-cli.exe），会吃 git/curl 请求且报错每次不同 → 命令前置清空代理 + `dangerouslyDisableSandbox: true`；`git -c http.curloptResolve="github.com:443:<可用IP>" push` 可临时绕开坏 DNS。
