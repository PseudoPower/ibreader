# ibreader (`PseudoPower/ibreader`)

> 跨平台纯 C11 墨水屏排版与软光栅引擎、平台抽象层（`PAL / infra`）、声明式微 UI 框架与可扩展阅读器——面向 **ESP32-S31**、**ESP32-S3**、**树莓派（Linux E-Ink）** 与 **macOS / Linux 桌面仿真**。

`ibreader` 是五仓墨水屏生态的**阅读引擎与交互底座**：
1. **`inkbook`**（[`PseudoPower/inkbook`](https://github.com/PseudoPower/inkbook)）：`.ikb` / `.ikc` 二进制容器与编解码核心（`libikb`）及 `epub2ikb` / `txt2ikb` 转换器；
2. **`ibreader`（本仓库）**：吃进 `.ikb` / `.ikc` 或任意 `rd_source_t` 流，提供零浮点中日英混排、原生 `I1 / I4 / L8` 软光栅、跨平台 `PAL`、声明式墨水屏五视图 UI 以及统一的 `ibr_provider_t` 内容源/插件接口；
3. **`libweread`**：微信读书协议、`.wrz → .ikc` 离线展开与 `WRP/WRQ` 进度同步；
4. **`weread-app`**：基于 `ibreader` SDK 构建的跨平台微信读书客户端（支持独立开箱即用 App 形态与 `ibreader` 动态/静态插件形态）；
5. **`eink-firmware`**：ESP32-S31（470）与 ESP32-S3（397）板级硬件宿主固件。

---

## 目录结构

```text
ibreader/
├── CMakeLists.txt                # 双模式：POSIX/桌面/树莓派 CMake & ESP-IDF 组件自动注册
├── idf_component.yml             # ESP-IDF 组件清单（esp32s3, esp32s31，依赖 inkbook）
├── external/inkbook/             # 子模块：PseudoPower/inkbook (libikb)
├── libs/
│   ├── reader/                   # 纯 C11 零依赖排版与软光栅核心 (< 512 B 栈预算)
│   │   ├── include/reader/       # rd_types / rd_source / rd_font / rd_layout / rd_render / rd_session
│   │   └── src/                  # UTF-8、CJK 避头尾、UAX#14、两端对齐、rd_shape、L8/I4/I1 软光栅
│   ├── pal/                      # 跨平台运行时抽象层 (PAL / infra)
│   │   └── include/ibr_pal/      # display(1bpp/4bpp+波形) / input / task / fs(detach/atomic) / sys
│   └── ui/                       # 声明式墨水屏视图与 Provider/Plugin ABI (零 LVGL 依赖)
│       └── include/ibr_ui/       # ibr_provider_t (同时支撑独立客户端与静态/.so 插件挂载)
├── apps/reader/                  # 桌面与无头参考运行器
│   ├── main_render.c             # ibreader-render：无头页面光栅化与分阶段微秒基准 CLI
│   ├── main_sdl.c                # ibreader：SDL2 桌面墨水屏仿真阅读器
│   └── font_builtin / font_ttf / image_stb
├── tests/                        # 离线排版金标测试 (test_reader) 与无头 SDL2 交互回归 (test_sdl_reader)
└── docs/architecture.md          # 跨平台架构、插件双模挂载与硬件适配说明
```

---

## 构建与测试（macOS / Linux / 树莓派）

```sh
git clone --recurse-submodules https://github.com/PseudoPower/ibreader.git
cd ibreader

# 标准构建与全量单测
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure

# 开启 ASan + UBSan
cmake -S . -B build-asan -DIBR_SANITIZE=ON
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure
```

### 运行桌面墨水屏阅读器与无头渲染 CLI

```sh
# SDL2 桌面交互阅读器（支持 T 目录、+/- 零漂移缩放、I 插图模式、N 脚注、B 位深切换、G 调试框）
./build/ibreader book.ikb --font /path/to/MiSans-Regular.ttf --size 28 --width 684 --height 1216 --fmt i4

# 无头渲染单页并打印 open / read / layout / img / raster 微秒级耗时
./build/ibreader-render book.ikb --chapter 0 --page 0 --width 684 --height 1216 --fmt i4 --out page0.png
```

---

## 许可证

本仓库以 [MIT 许可证](LICENSE) 发布。`third_party/` 中的代码沿用各自文件里的许可证。
