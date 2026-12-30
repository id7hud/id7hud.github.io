# BMW iDrive 7 (G38) HUD & 仪表导航投屏（基于 iDrive-Apps 开源版修改）

> **开源声明 / Upstream Attribution**  
> 本项目基于 Robert Nisipeanu 的开源项目 [**robertnisipeanu/idrive-apps**](https://github.com/robertnisipeanu/idrive-apps)（`waze-on-cluster`、`cluster-render`、`robertn_waze_cluster`）及 [**robertnisipeanu/idrive7-apps**](https://github.com/robertnisipeanu/idrive7-apps)（`mgu-inputgate`）按 **`GPL-3.0-or-later`** 协议二次修改。完整保留原仓库版权声明、提交历史与第三方组件许可证。  
> 作者标识：**小白学摄影：370276346** · 当前版本：**`waze-on-cluster v0.22.32` · `App v0.12.43` · `cluster-render v0.11.6` · `mgu-inputgate v1.3.1`**

---

## 核心特性（相对原版新增与优化）

1. **日夜通用真黑（Y=0）HUD 地图去背景算法（v3 轻量版）**
   - 自动识别白天浅色/深灰 3D 柏油路面与夜间深色底图，保留清晰白色车道线/斑马线、导航路线、红绿灯与倒计时标识；
   - 支持 **上 / 下 / 左 / 右四边独立半透明渐隐羽化**、**左侧裁切避让 5AU / 右侧裁切**、**亮线阈值 / 车道细节 / 绿线 / 红橙路况 / 亮度增益** 实时拖动微调；
   - 在 HUD 输出分辨率下执行滤波，大幅降低宝马 MGU CPU 占用，双屏 20 fps 流畅不卡顿音乐。
2. **智能 HUD 显示与路口弹出模式**
   - 支持 **仅仪表 / 仅 HUD / 仪表+导航HUD（平时仪表，开启导航自动双屏）/ 仪表+HUD / 关闭**；
   - 支持 **全屏常驻 / 接近路口自动弹出大地图（150–700 m 可调）/ 仅指引条**、路口放大裁切比例（110%–220%）以及 **10 / 15 / 20 / 30 fps** 帧率选择；
   - 支持 **HUD 地图上限保留高度** 与 **HUD 地图下方保留高度**（仅限制地图，导航指引条与车道箭头不受限制）。
3. **独立 HUD 导航指引条 + 协议驱动矢量车道指引排**
   - **转向箭头、距离与路名（数字白/单位青）、到达时间 + 剩余里程/剩余时间** 独立图层，支持原地居中缩放、颜色切换、左右互换与全屏自由微调；
   - 后台 C++ 直接解析宝马 `finalDestinationInfo` 剩余距离与时间，同时通过 CarPlay iAP2 Slot-2 只读钩子与 SOME/IP 通道获取实时矢量车道指引（支持 **左上角 / 右下角** 一键切换 + 大小与位置微调）；
   - 一键 **原地实时预览 HUD（20 秒）**，车停原地即可调好前挡位置与参数。
4. **60fps Studio 中文图形控制菜单 + 硬件旋钮防退**
   - 基于 `mgu-render/1` 绘制深蓝碳纤风格中控屏界面 + 右侧实时 HUD 预览，完整适配 iDrive 旋钮三级操作（旋转选一级、按下/右拨进二级、左拨返回一级、底部按钮退出程序且后台持续运行）；
   - 内置 `mgu-inputgate@1.3.1` 旋钮直管模块（安装后重启一次车机生效，彻底解决左拨退出程序）；
   - 已合并原版 `cluster-render@0.11.6`（修复 ID7 地图平移颜色闪烁、消除切换场景 2 秒停顿）；
   - 内置已调校好的 G38 实车默认参数，并在「系统与日志」提供 **一键应用预设参数** 按钮。

---

## 车机安装方式（MGU Store）

### 方式一：在车机 MGU Store 直接添加在线源（推荐）

打开宝马车机上的 [**MGU Store**](https://github.com/robertnisipeanu/mgu-store) → **源（Sources）→ 添加源（Add source）**：

- **GitHub 仓库源（最简短，需先在本仓库创建 `catalog` Release）**：
  ```text
  yuanfangdejia333/bmw-id7-hud-maps
  ```
- **GitHub Pages 静态 HTTPS 源（开启 Pages 后直接可用）**：
  ```text
  yuanfangdejia333.github.io/bmw-id7-hud-maps/catalog.json
  ```

添加源后，在列表中安装 **「基于iDrive-Apps开源版修改 · HUD导航投屏」**（会自动按依赖顺序安装 `cluster-render`、`mgu-inputgate`、`waze-on-cluster`、`robertn_waze_cluster`）。

> **重要提示**：
> 1. 首次安装 `mgu-inputgate` 或更新 `libwocpatch.so` 后，请**重启一次 iDrive 主机**（长按音量键 30 秒或锁车休眠后重新上电）使旋钮直管与 CarPlay 钩子生效。
> 2. 若在旧版本上覆盖升级，可进入小程序 **「系统与日志」→ 点击「一键应用预设参数」** 立即套用最新 G38 默认参数。
> 3. 若同时添加了原版 `robertnisipeanu/idrive-apps` 源，建议只保留其中一个源以免版本覆盖冲突。

### 方式二：U 盘离线安装
从本仓库 [Releases](https://github.com/yuanfangdejia333/bmw-id7-hud-maps/releases) 或 `docs/` 下载 `catalog.json`、4 个 `.tgz` 安装包和 `robertn_waze_cluster.png` 复制到 FAT32/exFAT U 盘根目录（或 `mgu-store` 文件夹），插入车机 USB 数据口后在 MGU Store 选择本地/USB 源安装。

---

## 本地桌面模拟器

本项目自带完整的前挡 HUD + 全液晶仪表 + 中控屏 Studio 图形界面模拟器（无需连车即可预览与调试全部参数）：

```sh
cd simulator
node server.js
# 浏览器打开 http://127.0.0.1:3870
```

---

## 仓库目录结构

| 目录 / 文件 | 说明 |
|---|---|
| [`native/waze-on-cluster`](native/waze-on-cluster) | 核心后台渲染服务（C++）、日夜 HUD 去背景滤波、矢量导航指引/车道渲染与 `preload/wocpatch.c` |
| [`native/cluster-render`](native/cluster-render) | 共享仪表/HUD 渲染客户端与几何库 |
| [`apps/robertn_waze_cluster`](apps/robertn_waze_cluster) | 车机端控制面板（Studio GPU 中文界面 + 经典 RHMI 降级 + SOME/IP 桥接） |
| [`simulator`](simulator) | 桌面全功能模拟调试器（HUD + 仪表 + CID 中控屏实时联动） |
| [`docs`](docs) | GitHub Pages 静态发布页与 MGU Store `catalog.json` 在线源 |
| `build_woc.py` / `pack_3in1.py` | 跨平台目标二进制编译（GLIBC 2.27 / GCC libstdc++ ABI 校验）与 4 合 1 / USB / GitHub 源打包脚本 |

---

## 开源许可与免责声明（License & Disclaimer）

- 本项目遵循 **GNU General Public License v3.0 or later（`GPL-3.0-or-later`）**，详见 [`LICENSE`](LICENSE)。
- 上游项目与版权归属：
  - `idrive-apps` (`waze-on-cluster`, `cluster-render`, `robertn_waze_cluster`): Copyright (C) 2026 Robert Nisipeanu (`GPL-3.0-or-later` / `cluster-render` 客户端与 kit 部分为 `MPL-2.0`，见 [`LICENSES/MPL-2.0.txt`](LICENSES/MPL-2.0.txt))
  - `mgu-inputgate`: 来自 `robertnisipeanu/idrive7-apps` (`GPL-3.0-or-later`)
  - 第三方开源许可保留在原位置：中文字体包 `SIL OFL 1.1`（`LICENSE-OFL-1.1.txt`）、Roboto 字形 `Apache-2.0`、`qrcodegen` `MIT`、`vsomeip` 接口 `MPL-2.0`、`Intel Media SDK` 头文件 `MIT`。
- **免责声明**：本软件为个人开源研究与爱好作品，与 BMW AG 无任何关联。请勿在行车过程中操作设置界面，使用本软件产生的一切风险由使用者自行承担。
