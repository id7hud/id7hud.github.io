# BMW G38 iDrive 7 仪表与 HUD 导航投屏

> 本项目基于 Robert Nisipeanu 开源的 [robertnisipeanu/idrive-apps](https://github.com/robertnisipeanu/idrive-apps) 与 [robertnisipeanu/idrive7-apps](https://github.com/robertnisipeanu/idrive7-apps) 按 **GPL-3.0-or-later** 协议二次修改，完整保留原仓库版权声明及第三方组件许可证。
>
> 作者标识：**小白学摄影：370276346** · 演示与在线源主页：https://yuanfangdejia333.github.io/bmw-id7-hud-maps/

| 组件 | 版本 | 说明 |
|---|---|---|
| `robertn_waze_cluster` | `0.12.43` | 车机端 Studio 中文图形控制面板 |
| `waze-on-cluster` | `0.22.32` | 仪表与 HUD 地图后台渲染与去背景服务 |
| `cluster-render` | `0.11.6` | 原版最新渲染引擎，修复 ID7 地图平移闪烁与场景切换停顿 |
| `mgu-inputgate` | `1.3.1` | iDrive 旋钮硬件直管模块，彻底防止左拨退出程序 |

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
- 后台直接解析宝马原厂剩余里程与时间，同时读取 CarPlay 与车机导航车道数据绘制矢量车道排，支持左上角与右下角一键切换并保留位置大小微调。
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
   yuanfangdejia333.github.io/bmw-id7-hud-maps/catalog.json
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
  - 第三方许可保留在各自原目录：中文字体包 `SIL OFL 1.1`、Roboto 字形 `Apache-2.0`、`qrcodegen` `MIT`、`vsomeip` 接口 `MPL-2.0`、`Intel Media SDK` 头文件 `MIT`。
- **免责声明**：本软件为个人开源技术研究作品，与 BMW AG 无任何关联。行车期间请勿操作设置菜单，使用本软件所产生的一切风险由使用者自行承担。
