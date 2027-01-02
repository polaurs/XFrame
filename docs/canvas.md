# 画布与透明窗口

XFrame 0.2 的 [graphics](../src/graphics.xts) 负责绘图。在 Windows 上，应用可以显式使用 [win/overlay](../src/win/overlay.xts) 来配置透明窗口。两者使用同一个 `src/win/graphics.c` 和 Direct2D、DirectWrite、GDI32 系统库。只使用 [window](../src/window.xts) 的程序保持独立。示例见 [layers.xts](../tests/layers.xts)。

## 创建和提交

```xts
import * as view from "../src/window";
import * as g from "../src/graphics";
import * as overlay from "../src/win/overlay";

fn main(): i32 {
  const w = view.open("Overlay", 320, 80, false);
  if (w == null) { return 1; }
  if (!overlay.configure(w, true, true, false)
      || !overlay.position(w, 120, 120, 320, 80, false)) {
    view.close(w);
    return 2;
  }
  const c = g.create(w);
  if (c == null) { view.close(w); return 3; }
  if (g.beginScale(c, 0, 0, 1)) {
    g.rect(c, 0, 0, 320, 80, 28, 0, g.rgb(23, 34, 43), 0.95);
    g.text(c, "你好，XFrame", 22, 0, 276, 80, 20, g.rgb(200, 249, 231));
    if (g.end(c) && view.show(w, true)) {
      while (view.wait(w, 80) && !view.clicked(w) && !view.escapePressed(w)) {}
    }
  }
  g.close(c);
  view.close(w);
  return 0;
}
```

`configure(w, activate, taskbar, passThrough)` 在创建画布前用于隐藏的顶层窗口。三个开关依次控制是否允许激活、在任务栏显示、将鼠标交给下层窗口。`position(w, x, y, width, height, top)` 使用屏幕物理像素，可传负坐标，最后一个参数决定置顶。调用方自行选择屏幕与 DPI 策略。窗口打开、绘图、提交和释放在同一线程进行。

`beginScale(c, rgb, alpha, scale)` 清屏并设置本帧逻辑像素到物理像素的倍率。透明窗口使用预乘 BGRA 和软件渲染目标。普通窗口仍可调用 `begin` 和 `end`。提交失败时应关闭画布并按需重建。最小化或暂时隐藏时可释放画布，保留窗口。

`overlay.mirror(c.id, hwnd)` 在 `end` 成功后把当前帧同步显示到另一个同尺寸的分层窗口。目标 HWND 必须属于当前线程，可以是宿主管理的子窗口。尺寸不一致、目标已销毁或画布仍在绘制时会返回 false。由调用方管理目标窗口的创建、位置、可见性和销毁。

`overlay.opacity(c.id, alpha)` 在分层窗口的 `begin` 与 `end` 之间设置整帧不透明度。范围 0 到 1，同帧镜像使用相同值。下一帧恢复为 1，原始像素不变。无效数值、非分层窗口和绘制期外调用返回 false。

## 与 Windows 宿主配合

通过本地包使用 `xframe/window`、`xframe/graphics` 和 `xframe/win/overlay` 时，由 XFrame 的清单选择当前平台的原生链接项。应用不需要导入内部绘图模块。

- `overlay.borrowedHwnd(w)` 供窗口所属线程连接原生处理器。返回的 HWND 由窗口管理，不能自行销毁，也不能在关闭后继续使用。关闭后使用原窗口令牌会得到 0。
- `overlay.frameBgra(c.id, addressOf(width), addressOf(height))` 返回指向画布预乘 BGRA8 像素的 `ReadonlyPtr<u8>`，仅在成功提交后有效，每行 `width * 4` 字节。仅可在所属线程的 `unsafe` 区域读取。返回空指针时不要使用尺寸或读取内容，下一次开始绘制或关闭画布前应完成复制。该接口只读应用自己的画布。

## 画笔、文字和图像

- `rect`、`oval`、`path` 的描边宽度为 0 时填充。路径输入为交替 x、y 的 f32 切片，数量按点计。`gradient` 支持线性和径向渐变。颜色使用 `g.rgb`，透明度范围 0 到 1。
- `clip` 与 `roundClip` 支持嵌套。成功压入后必须调用一次 `popClip`。裁剪栈未配平会让本帧提交失败。
- `measure` 使用 DirectWrite 布局。`label` 的 style 可以组合 1 加粗、2 图标字体、4 Segoe UI、8 居中、16 右对齐、32 斜体、64 使用本画布指定的字体。默认字体为 Microsoft YaHei UI。cursor 为从左向右高亮的小数 UTF-16 位置，由字形簇计算横坐标。scroll 为正值时指定滚动距离，负值跟随高亮位置。单条文本最多 16,384 个 UTF-16 单元。
- `fontFamily(canvas, name)` 选择系统安装的字体族，用于 `label` 和 `measure` 的 64 位标志。空串恢复默认，图标和 Segoe UI 标志优先。名称限 63 个 UTF-16 单元。不存在的字体返回 `false` 并保留原选择。更换时会清除依赖该字体的格式与排版缓存。
- `text`、`label`、`measure` 和 `fontFamily` 的原生参数使用 `borrow`。调用结束前读完输入，字体和排版缓存分别持有自己的副本。XTS 可以直接传入本次绘制拼出的短字符串。修改后端时请保留此约定并运行[图层与文字测试](../tests/layers.xts)。
- `uploadBgra` 以 `ReadonlyPtr<u8>` 接收按行排列、预乘透明度的 BGRA8 数据。每个画布有四个槽，编号 0 至 3。上传时复制数据，调用方保证指针和长度有效。非零 revision 和尺寸均相同会复用旧图像，图像变化时需要更新 revision。`image` 的旋转角度用弧度表示。
- [Windows 测试接口](../src/win/graphics.xts) 的 `frame` 只读取本画布的位图。指针仅在成功提交后到下一帧开始或画布销毁前有效，调用方不得写入、释放或跨线程持有。

运行 `./build.ps1 test` 可验证透明角、缩放后的位置、半透明像素、位图长度、文字高亮、嵌套裁剪和失效句柄。
