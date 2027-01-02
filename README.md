# XFrame

[项目主页](https://github.com/polaurs/XFrame) · [XTS 编译器](https://github.com/polaurs/xtsc) · [XMediaBar 应用示例](https://github.com/polaurs/xmediabar) · [MITNC-1.0 许可](LICENSE)

面向 XTS 的独立应用框架。当前开发版见 [VERSION](VERSION)。Windows x64 后端提供窗口、鼠标和键盘状态、[透明浮窗和 2D 绘图](docs/canvas.md)、中文文本，以及按需链接的 [D3D11 图形资源](docs/gpu.md)。

![示例在 720 × 400 客户区绘制的首帧](docs/hello.png)

## 运行

使用 Windows x64、PowerShell 7.2 或以上版本和带 LLVM-MinGW 的 xtsc Windows v120 或更新自举包。把 xtsc 加入 PATH，在本仓库运行以下命令。

```powershell
./build.ps1 test
./build.ps1 build
./build.ps1 run
```

- `test` 在桌面会话中创建隐藏窗口并自动退出。覆盖独立窗口、无后端行为、画布和 WARP 的 Debug 与 Release 像素、透明浮窗、缩放、裁剪、文本、图像、句柄失效、批量绘制、三个示例和两种后端共存。
- `build` 生成 `build/hello.exe`。`run` 编译并启动示例。单击暂停或继续，Esc 退出。波形由数学函数生成，未访问音频设备。
- 默认从 xtsc.exe 的真实路径推导同一自举包的 toolchain 目录。使用自定义安装时可传 `-Compiler 'D:\xts\stage2\xtsc.exe' -Toolchain 'D:\xts\toolchain'`。

## 运行灯塔岛

![灯塔岛 D3D11 后缓冲区回读](docs/island.png)

```powershell
./build.ps1 run -Example island
./build.ps1 run -Example island -Warp
```

[灯塔岛](examples/island.xts)用 XTS 生成几何和调色板。单击切换[夜景](docs/island-night.png)，Esc 退出。第一条命令优先使用硬件，设备创建失败时尝试 WARP。第二条指定 WARP。只编译时使用 `./build.ps1 build -Example island`，输出位于 `build/island.exe`。[GPU 接口和验收方法](docs/gpu.md)

## 用一张纹理画 2,560 个方块

![涟漪示例的 WARP 后缓冲区](docs/tiles.png)

```powershell
./build.ps1 run -Example tiles
./build.ps1 run -Example tiles -Warp
```

[涟漪](examples/tiles.xts)在同一个窗口中循环切换 GPU 实例化、逐个绘制和 CPU 合批。左键切换，终端显示当前模式，Esc 退出。第一条命令要求硬件设备，第二条使用软件设备。只编译时运行 `./build.ps1 build -Example tiles`，输出位于 `build/tiles.exe`。

示例直接使用[预设着色器和四边形批次](docs/gpu.md#批量绘制)。[性能记录与复现](docs/batches.md)列出不同实例数量、静态与逐帧更新时的 CPU、GPU 和上传量。完整计时包含分模块内存检查。

## 在自己的项目中使用

XFrame 0.2.2-dev 需要 xtsc Windows v120 或更新版本。`frameBgra` 现在返回 `ReadonlyPtr<u8>`。接收画布像素的原生参数应声明为 `ReadonlyPtr<u8>` 或 `ReadonlyPtr<void>`。需要改写像素时，请先复制到自己的缓冲区。`uploadBgra` 仍接受可写缓冲区作为输入。[指针回归测试](tests/pointer_abi.ps1)会用 C 编译器核对 XTS 生成的像素、矩阵和错误缓冲区声明。

升级时请同时更新应用的依赖版本和锁文件。假设应用和 XFrame 位于同一个父目录，在应用目录执行以下命令。

```powershell
xtsc add ../xframe
xtsc lock
xtsc deps main.xts --release
xtsc run main.xts --release --locked
```

在应用的 `main.xts` 中使用公开入口。首次尝试可以复制[窗口示例](examples/hello.xts)，将其中的两个相对导入换成下面的写法。

```xts
import * as view from "xframe/window";
import * as g from "xframe/graphics";
```

[xts.json](xts.json) 还导出 `xframe/gpu` 和 `xframe/win/overlay`。编译器根据当前平台和实际加载的模块决定原生依赖。只用窗口时无额外链接项，使用画布或 GPU 时会自动加入相应的 C 文件和系统库。应用无需手写 `--link`。框架目录仍需保留，`xts.lock` 只记录相对路径、包名和版本。更新版本后检查应用的 `xts.json`，再执行 `xtsc lock`。

可在框架仓库运行 `python tests/verify_package.py --bundle <自举包目录>`。测试会创建独立应用，核对两个编译阶段的依赖清单、EXE 导入表和实际运行结果。

## 写一个窗口程序

[仓库内的示例](examples/hello.xts)使用仓库内的相对导入。Windows 原生源文件和系统导入库由[构建脚本](build.ps1)使用 `--link` 加入程序。运行时只需要编译好的 EXE 和系统组件。

```xts
import * as view from "../src/window";
import * as g from "../src/graphics";
```

1. 用 `view.open(title, width, height, visible)` 打开窗口。只需窗口和输入时，可以省去绘图模块与原生绘图依赖。
2. 用 `g.create(w)` 创建画布。这两个创建函数都可能返回 `null`。在创建线程调用 `view.wait(w, timeoutMs)` 更新事件和按键状态。它返回 `false` 时退出循环。
3. 使用 `g.begin(c, background)` 开始一帧，调用 `g.fill` 和 `g.text`，最后调用 `g.end(c)`。每帧清屏重绘，跳过最小化或空客户区。绘制函数返回布尔值，提交时仍须检查 `end` 的结果。
4. 先 `g.close(c)`，再 `view.close(w)`。句柄的副本共享相同的资源，重复关闭安全。

坐标以客户区左上角为原点，单位是客户区像素。颜色由 `g.rgb(r, g, b)` 构造。文本按单行垂直居中，超出指定矩形的部分会被裁剪。

## 后端边界

- [窗口](src/window.xts)暂时复用 `std.window`，只公开每帧状态。[图形模块](src/graphics.xts)通过条件编译选择实现。平台原生声明、Direct2D 和 DirectWrite 代码集中在 [src/win](src/win)。
- Windows 后端每个画布有独立的位图，使用 GDI 提交到普通窗口，或通过 [win/overlay](src/win/overlay.xts) 和 UpdateLayeredWindow 提交带透明通道的桌面浮窗。大于 67,108,864 像素的画布会拒绝开始绘制。独立的 [gpu](src/gpu.xts) 模块管理 D3D11 设备、顶点缓冲区、着色器与纹理。设备丢失时由调用方重建资源。
- `--feature noBackend` 只用于验证缺少后端时的行为。此时 `view.available()` 返回 `false`，窗口和画布创建均返回 `null`。macOS、Linux、iOS、Android 和 Web 后端仍在规划中。
- 框架单独版本化。应用的业务代码和各平台专用功能留在框架核心之外。

## 许可

Copyright © 2027 polaurs。XFrame 自有代码与文档采用 [MIT + No Claude License 1.0](LICENSE)（`LicenseRef-MITNC-1.0`）。源码可见，使用和再分发受第 2 条限制，未获 OSI 开源认证。再分发时须保留版权、许可声明和第 2 条限制，完整条款以许可原文为准。编译工具和系统组件沿用各自的授权。
