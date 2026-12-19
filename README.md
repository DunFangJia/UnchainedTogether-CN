# Unchained Together 汉化增强版

《Chained Together》（链在一起）的 Mod 菜单汉化 + 精简版，基于开源项目 [xiaoxiao921/UnchainedTogether](https://github.com/xiaoxiao921/UnchainedTogether) 修改。

> 当前适配游戏版本：**build 27408556（2026-12-16 更新）**
> 必须在 Steam 中以 **DirectX 12** 模式启动游戏。

---

## 功能

| 分类 | 功能 |
| --- | --- |
| 基础 | 飞行模式（默认 F7）、HUD（坐标 / 速度 / FPS） |
| 快捷键 | 保存当前位置（Z）、传送回最近保存点（Q）、飞行模式开关（C）、完美兔子跳、按住连跳 |
| 实用 | 快捷槽位（F1–F5 保存，Shift+F1–F5 传送）、解锁翅膀、游戏内计时 |
| 传送 | 玩家坐标显示、自定义坐标传送、JSON 坐标文件（保存 / 刷新 / 删除 / 传送）、**传送时带上队友（房主有效，默认开启，同点重叠）** |

菜单内按 **Insert** 打开 / 关闭。

## 与上游的差异

- **全界面汉化**（依托渲染器内置的微软雅黑中文字体）
- **移除**：自由相机、移动参数调节、自动存档点、碰撞体调试
- **重排菜单**：基础 / 快捷键 / 实用功能 / 传送 四个分区，顶部增加坐标与 FPS 状态条
- **适配游戏 build 27408556**：重新导出 SDK 并更新引擎全局偏移
- **传送落地整理**：目标点抬高 15 cm + 清零残余速度 + 重新检测站立，修复传送后卡脚 / 悬浮
- **传送带上队友**：默认开启；房主模式下会把其他玩家一起带到同一坐标（允许重叠），并持续约 0.6 秒钉住位置防止被链子拽回 / 卡地板，未到位会自动重试（最多 3 次）；所有调用逐条做本地异常捕获，不会导致游戏崩溃

## 安装

1. 完全退出游戏
2. 打开游戏目录 `ChainedTogether\Binaries\Win64`
3. 将 Release 中的 `d3d12.dll` 复制进去
4. Steam 启动 → 选择 **Chained Together (DirectX 12)**
5. 进游戏按 **Insert** 呼出菜单

> 原版游戏目录里**没有** `d3d12.dll`（游戏默认调用 `C:\Windows\System32\d3d12.dll`），本模组只是新增一个同名代理 dll，因此不需要备份任何原文件。
> 卸载：直接删除该目录下的 `d3d12.dll` 即可，游戏会自动回退到系统自带的 d3d12.dll。

详细图文说明见 `docs/安装教程.txt`。

## 从源码构建

需要：

- Visual Studio 2022 Build Tools（MSVC C++ 工作负载 + MASM）
- CMake ≥ 3.24、Ninja

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFINAL=YES
cmake --build build --config RelWithDebInfo
```

产物为 `build/d3d12_.dll`，改名为 `d3d12.dll` 安装。

> 依赖（AsyncLogger、imgui、nlohmann/json、lua、sol2、PolyHook2、ReturnOfModdingBase 等）由 CMake FetchContent 从 GitHub 自动拉取，首次配置需要网络。

## 游戏更新后如何适配

UE 游戏每次更新都会重编译可执行文件，Mod 中写死的引擎偏移（GObjects / GWorld / ProcessEvent / AppendString / GNames）随之失效，表现为"菜单能开但功能无效"。

适配步骤：

1. 用 [Dumper-7](https://github.com/Encryqed/Dumper-7) 对当前游戏版本重新导出 SDK
2. 用新 SDK 覆盖 `src/Dumper-7_5.3.2-29314046+++UE5+Release-5.3-ChainedTogether/` 下的 `CppSDK`
3. 若新旧 SDK 的类字段偏移一致，可直接把 `CppSDK/SDK/Basic.hpp` 中 5 个全局偏移常量改成新值（更稳，避免新 SDK 生成器的兼容问题）
4. 重新配置并编译

## 免责声明

- 本 Mod 仅用于单机 / 与同意的朋友联机娱乐，请勿用于破坏他人游戏体验
- 使用本 Mod 可能违反游戏服务条款，风险自负
- 与游戏官方及发行商无关

## 许可

本项目遵循 **GPL-3.0**，与上游保持一致。详见 [LICENSE](LICENSE)。

## 致谢

- 上游 Mod：[xiaoxiao921/UnchainedTogether](https://github.com/xiaoxiao921/UnchainedTogether)（GPL-3.0）
- Mod 加载框架：[xiaoxiao921/ReturnOfModdingBase](https://github.com/xiaoxiao921/ReturnOfModdingBase)
- SDK 导出工具：[Encryqed/Dumper-7](https://github.com/Encryqed/Dumper-7)
- 界面字体：微软雅黑（随 Windows 提供）

## 更新记录

- **v1.2**（2026-12-19）：多人传送重做——房主与队友同点重叠、0.6 秒钉住窗口、自动重试；逐调用本地异常捕获防崩溃；大厅与关卡均可用
- **v1.1**（2026-12-16）：适配游戏 build 27408556；传送增加落地整理（修复卡脚/悬浮）；新增"传送时带上队友（房主有效）"
- **v1.0**（2026-12-01）：首次发布，适配游戏 1.11.2（build 26273336）
