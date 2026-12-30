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
