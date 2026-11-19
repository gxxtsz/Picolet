# Picolet

**轻量、原生、随用随截的 Windows 截图工具。**

Picolet 面向日常截图、内容标注和桌面对照场景，提供区域截图、全屏截图、滚动长截图、GIF 录制、标注、桌面贴图、剪贴板复制与 PNG 保存。启动后驻留系统托盘，通过快捷键或托盘图标即可开始截图。

## 轻量化设计

- **原生实现，依赖精简**：使用 C++20 和 Win32，直接调用 Windows 系统组件完成截图、绘图与图片编码。
- **单文件运行**：双击 Picolet 的可执行文件即可使用，无需安装额外运行时。
- **托盘待命，操作直接**：平时驻留托盘，通过快捷键唤起截图，工具栏直接提供标注和输出操作。
- **资源按需使用**：截图或长图编辑结束后释放本次会话的截图缓冲和采集资源；已打开的贴图保留到关闭时释放。

## 运行要求

- Windows 10 / Windows 11，64 位（x64）。
- 普通用户权限即可运行。
- HDR 截图需要 Windows 10 2004 或更高版本，以及支持 Windows 图形采集的设备和驱动。

## 快速开始

1. 将发布文件 `Picolet-<版本>.exe` 放到便于保留的位置，双击运行。程序图标会出现在系统托盘中。如果没有直接显示，可展开任务栏的隐藏图标区域。
2. 按 `F1`，或左键单击托盘图标开始截图。也可以右键单击托盘图标，选择“截图”。
3. 按住鼠标左键拖动，框选需要截取的区域。
4. 按需使用工具栏添加形状、箭头、画笔、文字或马赛克。
5. 选择一种输出方式：按 `Ctrl+C` 复制图片，按 `Ctrl+S` 保存为 PNG，或按 `Ctrl+T` 将图片贴在桌面上。

完成输出后，程序继续驻留托盘。取消本次截图可按 `Esc` 或点击工具栏的“取消”；退出程序请右键单击托盘图标，选择“退出”。

## 用户使用指南

### 选择与调整截图范围

- **区域截图**：进入截图界面后拖动框选，尺寸标签会显示选区的像素宽高，支持跨显示器框选。
- **调整选区**：选择工具栏的“调整选区”，在选区内部拖动可移动范围，拖动边缘或角落可调整大小。
- **重新框选**：点击“重选”重新选择范围，同时清除本次已有的标注。
- **全屏截图**：点击“全屏”或按 `Ctrl+A`，选中鼠标当前所在的显示器。

Picolet 每次截图时检查各屏幕的 HDR 状态。跨屏截图分别处理各屏幕，再按桌面布局拼接。HDR 画面会转换为便于分享的 8 位 sRGB 图片，并保留浅色与高光的层次。滚动长截图使用同样的颜色处理。系统可能在 HDR 采集期间显示提示边框。

### 添加标注

| 工具 | 使用方法 |
| --- | --- |
| 形状 | 选择矩形、椭圆或直线后拖动绘制；矩形和椭圆可选择描边或实心。 |
| 箭头 | 从起点向终点拖动，标记需要关注的位置。 |
| 画笔 | 按住鼠标左键自由绘制。 |
| 文字 | 在选区内点击并输入文字，按 `Ctrl+Enter` 提交；按 `Esc` 取消当前文字输入。 |
| 马赛克 | 在需要遮挡的区域拖动，添加马赛克。 |

可通过工具栏调整标注颜色、粗细或文字字号。按 `Ctrl+Z` 撤销上一项标注，按 `Ctrl+Y` 重做。输入文字时，先提交文字，再使用截图内的输出快捷键。

### 复制、保存与贴图

- **复制**：点击“完成并复制”或按 `Ctrl+C`，将截图复制到剪贴板，随后可粘贴到支持图片的聊天窗口、文档或图片编辑器。
- **保存**：点击“另存为 PNG”或按 `Ctrl+S`，选择文件名和保存位置。取消保存对话框后会返回截图编辑界面。
- **贴图**：点击“贴图”或按 `Ctrl+T`，将截图放到桌面上方，便于对照查看。

### 操作桌面贴图

- 按住鼠标左键拖动贴图，调整位置。
- 将鼠标放到贴图上滚动滚轮，放大或缩小图片。
- 右键单击贴图，关闭该贴图。

可以同时保留多张贴图；退出 Picolet 时会关闭全部贴图。

### 录制屏幕并复制 GIF

1. 按 `F1` 进入截图界面。在一台显示器内框选区域，或点击“全屏”选中鼠标所在的显示器。
2. 点击截图工具栏带红点的“录制 GIF”。截图遮罩隐藏后即可操作桌面，录制浮窗显示已录制时长。
3. 点击“停止并复制”。收到“GIF 已复制”提示后，可在资源管理器或支持文件粘贴的聊天应用中按 `Ctrl+V` 粘贴 `.gif`。支持 GIF 剪贴板数据的应用也可直接读取动图。剪贴板被占用时可点击“重新复制”。点击“取消”会返回原截图的选区和标注。

录制保留原始像素尺寸和鼠标指针，以每秒 10 帧为采样目标。HDR 画面沿用截图的色彩转换，转换为 8 位 sRGB 后再编码。GIF 循环播放，录满 30 秒或编码数据在一帧写完后达到 32 MiB 时自动停止并复制。

为兼容文件粘贴，Picolet 会在系统临时目录生成 GIF。当前剪贴板引用的文件在 Picolet 退出后仍可粘贴。下次启动或复制 GIF 时，会清理超过 24 小时且已从当前剪贴板移除的 Picolet 临时动图。

### 滚动长截图

1. 在需要截取内容的窗口中框选区域，点击“长截图”或按 `Ctrl+L`。
2. **手动滚动** 将鼠标放在选区内，使用滚轮或触摸板纵向滚动。采集期间，截图层会接收选区内的悬停、点击和拖拽，并拦截原窗口的普通按键，避免改变正在拼接的内容。
3. **自动滚动** 点击“自动滚动”，程序会沿最近的滚动方向继续。没有方向记录时先向下试，滚不动再试向上。点击“暂停滚动”、将鼠标移出选区或切换到其他窗口都可暂停。想换方向时，先手动朝该方向滚动，再启动自动滚动。
4. 点击“完成”，进入长图编辑窗口。可以使用“适应宽度”或“100%”检查图片，继续添加标注。
5. 点击右侧的“裁剪长度”，拖动上下裁剪线，实时查看保留的像素尺寸。长图可以先拖动缩略图左侧的上边界拖柄或右侧的下边界拖柄，再在画布中放大精调。裁剪保留原图宽度，至少保留一行。
6. 点击“应用裁剪”后可继续标注或重新裁剪。点击“取消裁剪”或按取消快捷键（默认 `Esc`）会返回上次应用的范围。要恢复原图，在裁剪预览中点击“恢复整图”，然后应用裁剪。
7. 编辑完成后，复制图片、保存为 PNG 或创建贴图。三种方式均使用当前已应用的裁剪范围。

原窗口处于前台时，也可按空格键开始或暂停自动滚动，按 `Enter` 完成采集。采集阶段点击“取消”、在选区内单击右键或使用取消快捷键（默认 `Esc`），会返回原截图并保留原选区和标注。在长图编辑窗口中，裁剪预览之外的取消操作会结束本次截图。

截取以管理员身份运行的窗口前，右键单击 Picolet 托盘图标，选择“以管理员身份重新启动…”，在 Windows 确认后重新框选。重启会关闭已打开的贴图。

使用长截图时请留意：

- 选区至少为 **32 × 64 像素**，并完整位于**同一显示器的同一窗口内**。
- 采集期间保持原窗口的位置和大小不变。
- 如果提示当前画面无法连接已截内容，缓慢反向滚回有重叠的位置，再继续滚动。
- 达到长图大小上限时，点击“完成”处理已保留的结果。

## 默认快捷键

| 操作 | 默认快捷键 | 生效范围 |
| --- | --- | --- |
| 开始截图 | `F1` | 全局，Picolet 运行时可用 |
| 全屏 | `Ctrl+A` | 普通截图；在长图编辑中为“适应宽度” |
| 复制图片 | `Ctrl+C` | 截图或长图编辑 |
| 另存为 PNG | `Ctrl+S` | 截图或长图编辑 |
| 桌面贴图 | `Ctrl+T` | 截图或长图编辑 |
| 撤销标注 | `Ctrl+Z` | 截图或长图编辑 |
| 重做标注 | `Ctrl+Y` | 截图或长图编辑 |
| 取消 | `Esc` | 截图、长截图采集或长图编辑。裁剪预览时退出预览 |
| 长截图 | `Ctrl+L` | 普通截图，需先选定区域 |

以上为默认绑定，修改后以设置界面显示的按键为准。输入文字时，`Esc` 只取消当前文字输入。

## 设置

右键单击托盘图标，选择“设置…”。

### 自定义快捷键

1. 点击要修改的快捷键按钮，进入录制状态。
2. 按下并释放所需的按键或组合键。
3. 点击“保存”使修改生效。

点击某项旁边的“清除”可以取消该项快捷键绑定，仍可用鼠标执行对应操作；点击“恢复快捷键默认”可以恢复默认绑定。清除和恢复操作同样需要点击“保存”才会生效。

“开始截图”是全局快捷键，其余快捷键在截图界面内使用。如果提示按键被占用、重复或由 Windows 保留，请更换按键后重新保存。

### 开机自启动

在“通用”中勾选“开机自启动”，点击“保存”。此设置作用于当前用户，登录后程序会驻留托盘；取消勾选并保存即可关闭自启动。

开启自启动后请保留可执行文件的路径。如果移动了文件，或升级后文件名变化，请从新路径运行程序，打开设置并在保持勾选的情况下再次保存，以更新启动路径。

## 常见问题

### 启动后没有主窗口？

Picolet 启动后驻留系统托盘。展开任务栏的隐藏图标区域，找到 Picolet 图标，点击图标或按 `F1` 即可开始截图。重复启动时，程序会提示已在托盘运行。

### 按 F1 没有反应？

先通过托盘图标尝试截图，再打开“设置…”检查“开始截图”的绑定是否已清除或被其他程序占用。可以换一个组合键并保存，托盘入口也可以继续使用。

### 已开启自启动，登录后却没有运行？

确认自启动指向的可执行文件仍然存在，并检查 Windows 设置或任务管理器的“启动应用”中是否禁用了 Picolet。若已禁用，请在 Windows 中重新启用。若文件路径有变化，请按上面的步骤更新启动路径。

## 源码构建

构建环境必须为 Windows x64，源码使用 C++20。支持以下两套工具链：

- **MSVC** 需要 Visual Studio 2022 或对应生成工具、“使用 C++ 的桌面开发”工作负载，以及 Windows SDK 10.0.19041.0 或更高版本。VS2022 生成器需要 CMake 3.21 或更高版本。
- **MinGW-w64** 需要支持 C++20 并包含 Windows 图形采集头文件的 x64 工具链、Ninja 和 CMake 3.20 或更高版本。将 `g++`、`windres` 和 `ninja` 所在目录加入当前终端的 `PATH`。

### 使用统一预设

在项目根目录执行配置、构建和测试；三步使用同一预设名称：

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release --parallel
ctest --preset msvc-release
```

| 预设 | 工具链与配置 | 应用输出 |
| --- | --- | --- |
| `msvc-debug` | MSVC，Debug | `build/msvc-debug/Debug/Picolet.exe` |
| `msvc-release` | MSVC，Release | `build/msvc-release/Release/Picolet-<版本>.exe` |
| `mingw-debug` | MinGW-w64，Debug | `build/mingw-debug/Picolet.exe` |
| `mingw-release` | MinGW-w64，Release | `build/mingw-release/Picolet-<版本>.exe` |

发布文件名中的版本来自顶层 `CMakeLists.txt` 的项目版本，例如 `Picolet-1.0.0.exe`。

四组预设均启用测试，并使用独立构建目录。测试预设串行执行，以免多个窗口测试争用桌面焦点。修改编译器或生成器时应使用新的构建目录。

应用仍可单文件运行；MSVC 使用静态 CRT，MinGW 静态链接自身运行库。无需复制构建得到的模块静态库，Windows 系统 DLL 由操作系统提供。

### 仅构建应用或指定模块

可单独构建应用或截图处理库：

```powershell
cmake --build --preset msvc-release --target Picolet --parallel
cmake --build --preset mingw-debug --target picolet_capture --parallel
```

构建命令使用真实目标名 `Picolet`、`picolet_capture` 或 `picolet_desktop`。CMake 脚本链接业务库时使用 `Picolet::capture` 和 `Picolet::desktop` 两个别名。

发布时如需完全关闭测试目标，可使用独立目录。原有手动构建入口仍然有效：

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=OFF
cmake --build build --config Release --target Picolet
```

上述命令输出 `build/Release/Picolet-<版本>.exe`。也可在配置预设时指定 `-DBUILD_TESTING=OFF`。该构建目录随后不应再运行测试预设。

### 个人工具路径

共享的 `CMakePresets.json` 不记录个人安装目录。临时覆盖 Ninja 路径可使用：

```powershell
cmake --preset mingw-debug -DCMAKE_MAKE_PROGRAM="C:/工具目录/ninja.exe"
```

长期使用的路径放入已被 Git 忽略的 `CMakeUserPresets.json`。例如，复制以下内容并替换工具路径：

```json
{
  "version": 2,
  "configurePresets": [
    {
      "name": "local-mingw-debug",
      "displayName": "本机 MinGW 调试版",
      "inherits": "mingw-debug",
      "cacheVariables": {
        "CMAKE_CXX_COMPILER": "C:/工具目录/mingw64/bin/g++.exe",
        "CMAKE_RC_COMPILER": "C:/工具目录/mingw64/bin/windres.exe",
        "CMAKE_MAKE_PROGRAM": "C:/工具目录/ninja.exe"
      }
    }
  ],
  "buildPresets": [
    { "name": "local-mingw-debug", "configurePreset": "local-mingw-debug" }
  ],
  "testPresets": [
    {
      "name": "local-mingw-debug",
      "inherits": "mingw-debug",
      "configurePreset": "local-mingw-debug"
    }
  ]
}
```

个人配置继承共享规则，输出到 `build/local-mingw-debug`。工具链自身需要的 DLL 目录仍须能被当前进程找到。

## 模块与依赖管理

项目由截图处理、桌面交互两个内部静态库和一个应用组成。顶层 CMake 统一管理版本、工具链和构建预设。

```text
Picolet/
├── CMakeLists.txt          # 项目版本、平台检查、模块注册和测试开关
├── CMakePresets.json       # 团队共享的配置、构建和测试入口
├── cmake/                 # Win32 接口目标、编译策略和 Unicode 入口配置
├── include/picolet/       # 两个模块共用的 win32.h
├── modules/
│   ├── capture/           # 图像、普通及滚动采集、HDR、拼接、标注、PNG 写入和 GIF 编码
│   └── desktop/           # 窗口、工具栏、录制会话、贴图、桌面输出、快捷键和设置
├── app/                   # 单实例、托盘、消息循环和截图会话协调
├── resources/             # 图标、资源编号、对话框和版本模板
└── tests/                 # 自动测试及交互夹具
```

业务模块的公开头文件分别放在各自的 `include/picolet/capture/` 和 `include/picolet/desktop/`。例如，使用 `<picolet/capture/capture_pipeline.h>` 引用采集流水线，使用 `<picolet/desktop/overlay.h>` 引用截图遮罩。实现和内部头文件放在各模块的 `src/`。HDR 色彩转换和贴图阴影的内部头文件仅通过测试目标的私有包含路径访问。

| 业务目标 | 公开依赖 | 职责 |
| --- | --- | --- |
| `Picolet::capture` | `Picolet::win32`、`Threads::Threads` | 像素存储、桌面和区域采集、HDR 转换、滚动拼接和预览快照、选区与标注历史、PNG 编码及文件写入、GIF 编码 |
| `Picolet::desktop` | `Picolet::capture`、`Picolet::win32` | 普通遮罩、长图编辑、采集浮窗、GIF 录制会话、工具栏、贴图、剪贴板、保存对话框、快捷键、自启动和设置提交 |

业务依赖由 `desktop` 指向 `capture`。普通截图和滚动采集共用像素及显示器配置，标注历史使用拼接返回的 `SeedPlacement` 迁移到长图。桌面层处理用户选择路径和覆盖确认，再调用 `capture` 的 `SavePngFile`。应用链接两个库，协调冻结帧、窗口会话及输出。滚动流水线测试和原生滚动探针可直接链接 `capture`。

新增实现时在所属模块的 `CMakeLists.txt` 中列出源码，为接口和关键代码写明中文说明。头文件需要的依赖使用 `PUBLIC`，实现所用的 SDK 库使用 `PRIVATE`。应用和测试通过链接目标复用实现。

`cmake/PicoletOptions.cmake` 统一设置 C++20、警告选项和静态运行库。接口目标 `Picolet::win32` 提供 `<picolet/win32.h>`、Windows 编译定义及基础链接依赖。使用 `wmain` 或 `wWinMain` 的目标通过 `picolet_use_unicode_entry()` 配置入口。

`Picolet::resources` 提供资源编号和版本头。应用和需要图标、清单或对话框的测试程序通过 `picolet_add_resources()` 将资源嵌入各自的可执行文件。该函数同时处理资源依赖、MinGW 资源编码和 MSVC 清单选项。

项目版本只在顶层 `project(Picolet VERSION ...)` 修改。版本头与清单生成在当前构建目录的 `generated` 下，不写回源码，也不在不同工具链之间共享。

## 开发测试

完整构建预设后，运行同名测试预设即可执行现有 5 项自动测试：`picolet.image`、`picolet.scroll`、`picolet.fast_scroll`、`picolet.startup` 和 `picolet.paint`。部分测试覆盖多个模块，名称保持兼容。

```powershell
cmake --build --preset mingw-debug --parallel
ctest --preset mingw-debug
ctest --preset mingw-debug -R '^picolet\.fast_scroll$'
```

`picolet.startup` 使用独立注册表沙箱，并传入当前配置的应用路径验证重复启动；只构建 `picolet_startup_tests` 也会先构建应用。该测试保留 30 秒超时。

默认构建还提供以下交互夹具，运行时选择同一构建目录中的程序：

- `picolet_settings_fixture`：在隔离注册表中检查设置界面和保存流程。
- `picolet_scroll_fixture`：提供文档、聊天和网页样式的滚动内容。
- `picolet_capture_fixture`：配合滚动夹具验证实际采集、编辑、标注和贴图流程。

`picolet_native_scroll_probe` 不参加默认构建和 CTest；需要先显式构建，再配合滚动夹具运行：

```powershell
cmake --build --preset mingw-debug --target picolet_native_scroll_probe
```

原生探针会在其可执行文件旁的 `native-capture` 目录输出采集结果。修改构建、资源或模块接口后，应分别验证 MSVC 和 MinGW 的 Debug、Release 构建，并运行对应测试预设。

## 许可证

本项目采用 [MIT 许可证](LICENSE)，版权所有 © 2026 gxxtsz。

允许商业使用、修改和再分发。复制或分发本软件或其重要部分时，须保留版权声明和许可声明。本软件按“原样”提供，不提供任何明示或暗示担保；完整条款以许可证正文为准。
