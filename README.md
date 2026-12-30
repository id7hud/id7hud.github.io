# BMW G38 iDrive 7 仪表与 HUD 导航投屏

> 本项目基于 Robert Nisipeanu 开源的 [robertnisipeanu/idrive-apps](https://github.com/robertnisipeanu/idrive-apps) 与 [robertnisipeanu/idrive7-apps](https://github.com/robertnisipeanu/idrive7-apps) 按 **GPL-3.0-or-later** 协议二次修改，完整保留原仓库版权声明及第三方组件许可证。
>
> 作者标识：**小白学摄影：370276346** · 演示与在线源主页：https://id7hud.github.io/

| 组件 | 版本 | 说明 |
|---|---|---|
| `robertn_waze_cluster` | `0.12.46` | 车机端 Studio 中文图形控制面板 |
| `waze-on-cluster` | `0.22.35` | 仪表与 HUD 地图后台渲染、去背景与按需高德中控车道视觉服务 |
| `cluster-render` | `0.11.6` | 原版最新渲染引擎，修复 ID7 地图平移闪烁与场景切换停顿 |
| `mgu-inputgate` | `1.3.1` | iDrive 旋钮硬件直管模块，彻底防止左拨退出程序 |

---

## 界面与效果一览

### HUD 与全液晶仪表双屏联动效果

前挡风玻璃 HUD 支持日夜真黑去背景、左侧避让 5AU、独立转向箭头与中文路名、底部矢量车道指引排，以及到达时间与剩余里程时间同步显示；全液晶仪表同步呈现中央导航地图与自定义转向卡片。

![HUD 与全液晶仪表双屏投屏效果](docs/images/01-hud-cluster-preview.jpg)

### 中控屏 Studio 六大设置分页

界面基于原生渲染通道绘制，支持触屏拖动与 iDrive 旋钮完整三级操作，右侧实时预览前挡 HUD 布局变化：

#### 1. 概览与投屏
快速切换五档投屏位置，支持驾驶员独立配置保存、CarPlay 地图日夜配色控制，以及自动隐藏原厂重复转向提示框。

![概览与投屏](docs/images/02-tab-overview.jpg)

#### 2. 仪表转向卡片
自由选择仪表转向卡片显示位置，支持大小缩放、底板透明度调节、箭头与文字多色自定义，以及上下左右精细偏移。

![仪表转向卡片](docs/images/03-tab-cluster-card.jpg)

#### 3. HUD 地图与路口
支持全屏常驻、接近路口自动弹出大地图与仅指引条三种模式，可调弹出距离、地图缩放位置以及上下保留高度边界。

![HUD 地图与路口](docs/images/04-tab-hud-map.jpg)

#### 4. HUD 去背景微调
支持自动日夜与自定义真黑去背景，提供左侧裁切避让 5AU、右侧裁切、去背景强度以及上下左右四边独立半透明渐隐羽化。

![HUD 去背景微调](docs/images/05-tab-hud-bg.jpg)

#### 5. HUD 导航指引条
提供完整自绘与原厂箭头互补预设，支持转向箭头、路名距离与矢量车道排独立开关，路面车道箭头支持左上角与右下角一键切换并可调缩放大小。

![HUD 导航指引条](docs/images/06-tab-hud-guidance.jpg)

#### 6. 系统与日志
内置 CarPlay 与 Android Auto 一键补丁管理、车机重启、一键应用实车预设参数，以及诊断日志扫码导出功能。

![系统与日志](docs/images/07-tab-system.jpg)

---

## 核心功能

### 1. 日夜通用真黑 HUD 地图去背景
- 自动识别白天浅灰 3D 路面与夜间深色底图，将背景抠除为纯黑透明，清晰保留车道线、斑马线、导航绿线、红绿灯及倒计时。
- 支持上下左右四边独立半透明渐隐羽化，支持左侧裁切避让原厂 5AU 区域与右侧裁切。
- 支持亮线阈值、车道细节、绿线增强、红橙路况、亮度增益实时微调；滤波直接在 HUD 输出分辨率下完成，CPU 占用低，20 fps 运行流畅不卡顿音乐。

### 2. 灵活的投屏与路口弹出模式
- 投屏位置支持：仅仪表、仅 HUD、仪表加仅导航时投屏 HUD、仪表加 HUD、关闭。
- HUD 地图支持：全屏常驻、接近路口自动弹出大地图、仅显示指引条；触发距离支持 150 至 700 米调节，路口放大比例支持 110% 至 220% 调节，帧率支持 10、15、20、30 fps 切换。
- 支持设置 HUD 地图上下保留边界，仅限制地图画面区域，导航文字与车道箭头不受限制。

### 3. 独立导航指引条与矢量车道指引
- 转向箭头、距离路名、到达时间与剩余里程时间各自独立图层，支持居中缩放、颜色切换、左右互换及全屏自由微调。
- 后台直接解析宝马原厂剩余里程与时间；苹果地图、百度地图、Google 地图走原生 CarPlay 车道协议，高德地图通过内置的低优先级按需中控视觉服务 `woc-cid-vision` 自动识别中控车道条并重绘为锐利矢量车道排（支持矢量重绘与高德原图两种样式切换，非导航时 0% CPU 休眠），支持左上角与右下角一键切换并保留位置大小微调。
- 支持一键原地预览 HUD 20 秒，停车即可完成前挡位置调试。

### 4. Studio 中文控制界面与旋钮防退
- 采用深蓝碳纤风格中控屏图形菜单搭配右侧实时 HUD 预览，完整适配 iDrive 旋钮三级操作：旋转选择一级菜单，按下或右拨进入二级，左拨返回一级，底部退出按钮关闭界面且后台持续运行。
- 集成 `mgu-inputgate` 旋钮直管模块，彻底解决旋钮左拨穿透退出原厂界面的问题。
- 内置 G38 实车调校预设参数，升级旧版后可在「系统与日志」中一键应用。

---

## 安装方法

### 方式一：车机 MGU Store 在线源安装（推荐）

1. 打开宝马车机上的 [MGU Store](https://github.com/robertnisipeanu/mgu-store)，进入 **Sources → Add source**。
2. 输入以下在线源地址：
   ```text
   id7hud.github.io/catalog.json
   ```
3. 在应用列表中找到 **基于iDrive-Apps开源版修改 · HUD导航投屏** 点击安装，系统会自动按顺序安装全部 4 个依赖组件。

> **安装后注意事项**
> 1. 首次安装 `mgu-inputgate` 或更新 CarPlay 补丁后，请长按中控音量键 30 秒重启一次车机，重启后旋钮直管与车道钩子立即生效。
> 2. 旧版本覆盖升级后，进入小程序 **系统与日志** 点击 **一键应用预设参数** 即可套用最新实车默认配置。
> 3. 如果同时添加了原版 `robertnisipeanu/idrive-apps` 源，建议只保留其中一个源以免版本互相覆盖。

### 方式二：U 盘离线安装

下载本仓库 `docs` 目录下的 `catalog.json`、4 个 `.tgz` 安装包和 `robertn_waze_cluster.png`，复制到 FAT32 或 exFAT 格式 U 盘根目录的 `mgu-store` 文件夹中，插入车机 USB 数据口后在 MGU Store 选择本地源安装。

---

## 本地桌面模拟器

仓库自带前挡 HUD、全液晶仪表与中控屏三屏联动的桌面模拟器，无需上车即可实时预览和调试全部参数：

```sh
cd simulator
node server.js
# 浏览器打开 http://127.0.0.1:3870
```

---

## 目录说明

| 路径 | 作用 |
|---|---|
| [`native/waze-on-cluster`](native/waze-on-cluster) | C++ 核心渲染服务、HUD 日夜去背景滤波、矢量导航与车道绘制、CarPlay 只读钩子 |
| [`native/cluster-render`](native/cluster-render) | 仪表与 HUD 共享渲染客户端库 |
| [`apps/robertn_waze_cluster`](apps/robertn_waze_cluster) | 车机端控制面板、Studio 中文界面与 SOME/IP 导航桥接 |
| [`simulator`](simulator) | 本地桌面三屏模拟器 |
| [`docs`](docs) | GitHub Pages 展示页与 MGU Store 在线源目录 |
| `build_woc.py` 与 `pack_3in1.py` | 交叉编译与多格式打包脚本 |

---

## 开源许可与免责声明

- 本项目遵循 **GNU General Public License v3.0 or later**，详见 [`LICENSE`](LICENSE)。
- 上游项目版权归属：
  - `idrive-apps` 项目：`Copyright (C) 2026 Robert Nisipeanu`，采用 `GPL-3.0-or-later` 协议，其中 `cluster-render` 客户端与 kit 部分采用 `MPL-2.0` 协议，详见 [`LICENSES/MPL-2.0.txt`](LICENSES/MPL-2.0.txt)。
  - `mgu-inputgate` 模块：来自 `robertnisipeanu/idrive7-apps`，采用 `GPL-3.0-or-later` 协议。
  - `cid_vision` 高德中控车道视觉识别核心：`vision_core.h` 与 `vision_core.cpp` 来自 `idrive7-cockpit-plus`，`Copyright (C) 2026 Hyperionism (ID7 Cockpit+ Contributors)`，采用 `GPL-3.0` 协议。
  - 第三方许可保留在各自原目录：中文字体包 `SIL OFL 1.1`、Roboto 字形 `Apache-2.0`、`qrcodegen` `MIT`、`vsomeip` 接口 `MPL-2.0`、`Intel Media SDK` 头文件 `MIT`。
- **免责声明**：本软件为个人开源技术研究作品，与 BMW AG 无任何关联。行车期间请勿操作设置菜单，使用本软件所产生的一切风险由使用者自行承担。
