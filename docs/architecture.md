# ibreader 跨平台架构与双模 Provider 设计

## 1. 设计目标

`ibreader` 旨在同一套纯 C11 代码库上同时满足两类跨设备、跨产品形态的需求：

1. **硬件跨度覆盖 MCU 到 Linux**：
   - **ESP32-S3**（如 397：`480×800` `SSD1677` 1-bit 单色 SPI 屏，紧凑 RAM/PSRAM）：全程 `IKB_PIX_I1` 二值帧缓冲（整屏仅 `48 KiB`），插图自动 Bayer4 有序抖动，零控件树堆碎片；
   - **ESP32-S31**（如 470：`684×1216` `EPDiy` 4-bit 16 灰阶并行屏）：纯文字走 `I1` + `DU` 快刷，抗锯齿文字与插图合成输出灰阶帧缓冲并触发 `GC16`，支持浅睡卸 SD 卡（`suspend / detach_all`）；
   - **树莓派 / Linux 墨水屏**（SPI / IT8951 / `fbdev` + `evdev`）与 **macOS / Linux 桌面 SDL2 仿真器**。
2. **「一套引擎底座，两种开箱即用产品形态」**：
   - **`ibreader` 通用阅读器**：开机直达本地书架（`local_provider`），并支持编译期静态挂载（ESP32 XIP Flash，闲置零 RAM）或运行期 `dlopen(*.so)` 动态挂载扩展插件；
   - **垂直专用客户端（如 `weread-app`）**：直接将特定 `ibr_provider_t`（如 `weread_provider`）固定为根视图启动，用户侧**零插件配置概念、开机直达业务书架**，底层 100% 复用 `ibreader` 的排版、软光栅、后台 `-1/+1/+2` 预渲染池、九宫格触控与版式设置抽屉。

---

## 2. 模块分层

| 层级 | 目录 | 依赖 | 职责 |
|---|---|---|---|
| **Engine** | `libs/reader/` | 仅 `inkbook::ikb` + C11 标准头 | 中日英混排（Kinsoku 避头尾、UAX#14 断词、Bresenham 两端对齐）、唯一行定位 `rd_shape_line`、`L8/I4/I1` 软光栅、`rd_session` 状态机（`< 512 B` 栈） |
| **PAL (`infra`)** | `libs/pal/` | Engine | 屏蔽 OS 与硬件：`display`（几何、灰阶数、波形提交）、`input`（按键/触控/UI 唤醒）、`task`（IO 与低优预渲染队列）、`fs`（并发 `read_at`、休眠 `detach`、原子落盘与 `.ikc/.ikb` 恢复）、`sys`（电量、网络状态、唤起系统配网） |
| **Declarative UI & Provider Host** | `libs/ui/` | Engine + PAL | 内置墨水屏五视图（封面/紧凑分页列表 `LIST`、二维码/进度弹窗 `MODAL`、动作/版式抽屉 `SHEET`、阅读画布 `READER`、状态栏/页脚），管理 `ibr_provider_t` 生命周期与后台预渲染调度 |
| **Apps & Targets** | `apps/` | 以上全部 + 具体平台 Port | 桌面 SDL2 仿真器、无头基准渲染器 `ibreader-render`、树莓派 Linux 运行器 |

## 3. 内容源与宿主的边界

`ibreader` 依赖 `inkbook`，通过 [`rd_source_t`](../libs/reader/include/reader/rd_source.h) 读取目录元数据和章节。引擎负责阅读位置、分页、渲染与通用预渲染。内容源提供方负责把具体数据服务接入 [Provider 接口](../libs/ui/include/ibr_ui/ibr_provider.h)。

按[五仓集成指南 D4（方案 B）](https://github.com/PseudoPower/inkbook/blob/main/docs/integration-weread.md)，`weread-app` 维护 `rd_source_weread`。它将缺章、预取和位置变化事件交给相应的业务逻辑。`ibreader` 与 `libweread` 互不依赖，本地阅读器可独立构建。

## 4. 异步通知与资源释放

章节 UID 仅在书内标识章节。用户从 A 书切到 B 书时，两本书的第 3 章可能使用相同 UID。宿主和 Provider 需要共同约定通知的有效范围。

- 宿主每次开书都分配新的 `doc_generation`，在阅读会话打开前通过 `on_doc_opened` 传给 Provider。后台任务保存该标识和章节 UID，重开同一本书也要区分实例。`ibr_reader_doc_t.doc_generation` 是 Provider 用来请求切换文档的独立标识，完成通知应携带宿主分配的值。
- 后台任务把结果放入队列并调用 `wake_ui`。UI 线程在 `on_poll` 中丢弃过期结果，仅对当前文档的当前章触发重载。预取完成可以更新缓存，无需改变用户正在看的页面。
- 关闭文档或休眠时先使旧通知失效，停止提交任务，取消或等待仍在使用相关资源的任务。关闭阅读会话后再释放内容源。卸载插件前须确保没有任务或回调仍会执行插件代码。

## 5. 集成验收建议

- 用两个具有相同章节 UID 的文档交错完成下载。再覆盖关闭后重开、休眠后恢复和插件卸载，检查迟到结果不会触发错误重载或访问已释放的资源。
- 在父项目传入 Sanitizer 编译参数时验证构建。在同一构建目录开启再关闭 `IBR_SANITIZE`，确认普通构建中 `reader` 和 `ikb` 都恢复 512 B 栈帧检查。

## 6. 方案 B 复审后的宿主回归用例

`1c993d8` 的 [Shell](../libs/ui/src/ibr_shell.c) 已检查文档实例和当前章。复审发现，[应用侧](https://github.com/PseudoPower/weread-app/blob/main/docs/reader-integration.md)可以在补章回调中重新开书，也可能在休眠时丢弃尚未处理的通知。应用负责核对用户导航意图及缓存状态。本仓用通用模拟 Provider 验证下列行为，保持引擎独立于微信读书 SDK。

建议沿用 [test_pal_ui_shell.c](../tests/test_pal_ui_shell.c) 的受控任务队列，在两种屏幕配置下记录会话标识、当前章节、文本偏移和重载计数。

| 优先级与场景 | 通过条件 |
|---|---|
| P1 同一实例内从占位章 102 翻到 103，再投递 102 就绪 | 宿主不重开文档，103 的锚点和当前章重载次数不变。返回 102 时能读取已更新内容 |
| P1 留在 102 等待，依次投递旧实例与当前实例的通知 | 旧实例通知无效。有效通知恢复到原锚点所在页。注入重载失败时保留原可读页，之后能重试 |
| P1 模拟后台 I/O 暂停，翻到已缓存的下一页 | 在后台响应放行前已完成翻页和画面提交。区分预渲染等待与全队列排空，普通翻页无需等网络任务结束 |
| P2 内容已发布，UI 轮询前进入休眠 | 卸卡前读写结束。挂载失败时不得读卡或触发加载。成功恢复后 Provider 能重新检查占位章并发出新的有效通知，旧任务不能更新画面 |
| P2 关闭文档或卸载插件 | 先使旧实例失效，阅读会话关闭后才释放内容源，插件卸载前相关回调全部结束。检查没有残留文件句柄和任务 |

## 7. 第二轮宿主复核（`30f5b51` 已通过验收）

`30f5b51`（配套 `external/inkbook@f7d9246`）在保留独立构建（零 `libweread` 依赖）的前提下完成 P0-1、ABI V2 与 P1-3 改造，并在 `-DIBR_SANITIZE=ON` 与 `OFF`（恢复 `-Wframe-larger-than=512`）下 3/3 CTest（`test_pal_ui_shell` 14/14）及独立产物 11/11 ABI 矩阵（[test_abi_matrix.sh](../tools/test_abi_matrix.sh)）全部通过。

### P0-1 直接销毁或卸载时先等待了尚未取消的任务

**实现摘要（`30f5b51`）**：在 `ibr_provider_t`（ABI V2）末尾追加 `prepare_shutdown`，`ibr_shell_destroy` 与 `ibr_shell_remove_provider` 均在任何等待前先触发取消（销毁通知全部挂载 Provider，移除仅通知目标 Provider 且不干扰兄弟 Provider），随后依序关闭阅读会话、排空任务、调用 `shutdown` 与释放内存。

- [x] 可取消的阻塞任务在辅助线程 400 ms 正常放行前即收到取消并退出；模拟后端忽略取消晚到返回旧响应时，后续任务和有效 UI 更新均为零。
- [x] 已挂起后再销毁、直接销毁、直接移除动态插件三种路径均可完成且无重复释放；关闭阅读先使实例失效，关闭章节与会话后再释放内容源；`shutdown` 前在途工作已结束，`dlclose` 后轮询零插件回调。
- [x] S31 与 S3 两种屏幕配置下目标插件零残留任务、句柄与分配，其他 Provider 正常，重装同一插件可启动新任务。

### ABI 扩展宿主回调表后升级为 `IBR_PROVIDER_API_V2`

**实现与拒绝策略（`30f5b51`）**：保留 `IBR_PROVIDER_API_V1 = 1u` 常量并冻结 `ibr_provider_t` 全部 V1 前缀偏移，新增 `IBR_PROVIDER_API_V2 = 2u`、`ibr_provider_t::struct_size`、`ibr_provider_t::prepare_shutdown` 与 `ibr_host_t::{api_version,struct_size}`；`ibr_plugin_load` 与 `ibr_shell_add_provider` 共用 `ibr_provider_validate_abi()`。因历史 `5b51227`（64 B）与 `f6c91c5`（72 B）两种 V1 布局无法仅凭版本号区分，V2 宿主采用 fail-closed 策略在 `init` 前明确拒绝全部 V1 插件；旧 V1 宿主凭 V1 前缀校验安全在 `init` 前拒绝 V2 插件。

64 位实测布局探针（各自用同代头文件独立编译）：
- `5b51227`（扩展前 V1）：`sizeof(ibr_host_t)=64`，`offsetof(host_ctx)=56`，`sizeof(ibr_provider_t)=96`，`offsetof(api_version)=16`
- `f6c91c5`（已扩展仍标 V1）：`sizeof(ibr_host_t)=72`，`offsetof(host_ctx)=56`，`sizeof(ibr_provider_t)=96`，`offsetof(api_version)=16`
- `30f5b51`（V2）：`sizeof(ibr_host_t)=80`，`offsetof(host_ctx)=64`，`sizeof(ibr_provider_t)=112`，`offsetof(api_version)=16`，`offsetof(struct_size)=96`，`offsetof(prepare_shutdown)=104`

| 宿主与插件组合（独立编译产物，ASan + UBSan） | 实测结果 |
|---|---|
| 旧宿主（`5b51227` / `f6c91c5`）+ 同代旧插件 [对照组 1a/1b] | **PASS**（挂载、阅读、卸载正常） |
| 旧宿主（`5b51227` / `f6c91c5`）+ 新 V2 插件 [2a–2d] | **PASS**（动/静态均在 `init` 前以 `IKB_ERR_UNSUPPORTED` 拒绝，`init=0`） |
| 新 V2 宿主 + 旧 V1 插件（`5b51227` 与 `f6c91c5`）[3a–3d] | **PASS**（动/静态均在 `init` 前拒绝，`init=0`，零句柄泄漏，`local_provider` 正常，随后可加载 V2 插件） |
| 新 V2 宿主 + 新 V2 插件 [4] | **PASS**（非零偏移 `2400` 通知生效、过期代次返回 `IKB_ERR_ABORTED`、P0-1 取消早于 400 ms、卸载零泄漏） |

- [x] 通过 `git archive` 独立编译 `5b51227`、`f6c91c5` 与 V2 产物，覆盖两种历史 V1 布局；静态与动态入口采用一致校验规则。
- [x] 在 ASan/UBSan 下 11/11 组合全通过，拒绝路径零模块句柄与注册项残留，不影响本地阅读器，随后可加载兼容插件。

### P1-3 协助 Provider 确认重载结果

**实现摘要（`30f5b51`）**：V2 中 `notify_chapter_ready` / `notify_chapter_updated` / `notify_chapter_ready_at` 统一返回 `ikb_err_t`（`IKB_OK`、`IKB_ERR_ABORTED`、`IKB_ERR_NOT_FOUND` 或底层 I/O/格式错）；重载后若仍处于 `cur.missing` 或失败，自动还原原锚点与原可读页且不递增 `chapter_reloads_ok`。

- [x] 第一次失败时返回底层错误，原可读页、锚点和成功计数不变；第二次同目标重试返回 `IKB_OK` 且页面覆盖目标偏移；中间切章或重开后旧通知返回 `IKB_ERR_ABORTED` 且不重载新会话。
