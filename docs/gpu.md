# Windows GPU 资源

[白天](island.png) · [夜间](island-night.png) · [完整示例](../examples/island.xts) · [XTS 接口](../src/gpu.xts) · [D3D11 实现](../src/win/gpu.c)

在 Windows x64 桌面上使用 xtsc v120 或更新版本。以下两种运行方式分别用于交互和隐藏窗口自检。单击切换昼夜，Esc 退出。

```powershell
./build.ps1 run -Example island
xtsc run examples/island.xts --release --feature warp --feature smoke --link src/win/gpu.c
```

灯塔岛使用 676 个方块。相机始终位于三个坐标轴的正方向，每个方块生成三个朝向相机的面，总共 12,168 个顶点。每帧提交两次绘制，分别画天空和岛屿。XTS 更新同一块顶点缓冲区来表现海浪和小船。昼夜切换替换一张 20 × 1 的调色板纹理。天空用第一个常量列传递投影后的灯塔位置、相位和宽高比。岛屿使用列主序的正交投影视图矩阵。

![夜间灯塔岛](island-night.png)

## 使用顺序

```xts
import * as view from "../src/window";
import * as gpu from "../src/gpu";
import * as math from "math";

fn frame(d: gpu.Device, b: gpu.VertexBuffer, s: gpu.Shader, t: gpu.Texture): boolean {
  if (!gpu.begin(d, 1122867)) { return false; }
  const drawn = gpu.draw(d, b, s, t, math.identity4());
  return gpu.end(d) && drawn;
}
```

1. 通过 `view.open` 创建窗口，调用 `gpu.create(w, software)`。传入 `false` 请求硬件，传入 `true` 请求 WARP。设备创建失败时返回 `null`。库不会自动改用其他驱动。交互示例会在硬件创建失败后显式尝试 WARP。
2. 通过下表的创建函数上传资源。每次上传只在调用期间借用 XTS 数据，返回后即可修改或释放原数组。创建失败返回 `null`，更新失败返回 `false`，参数校验或编译失败时原资源保持可用。
3. 每轮调用 `view.wait`，跳过最小化和空客户区。用 `begin` 清屏并根据客户区重建颜色和深度视图，随后可以多次 `draw`，最后调用一次 `end`。即使绘制失败也要结束该帧或关闭设备。背景数字按 `0xRRGGBB` 解释，示例的 1122867 对应 #112233。
4. 用 `gpu.release(d, resource)` 单独释放顶点缓冲区、着色器、纹理或批次。退出时先 `gpu.close(d)`，再 `view.close(w)`。设备关闭会回收仍由它持有的资源，包括未提交的一帧。

| 资源 | 创建和更新 | 数据约定 |
| --- | --- | --- |
| `VertexBuffer` | `createVertexBuffer(d, data)`、`updateVertexBuffer(d, b, data)` | `Slice<f32>` 按 x、y、z、u、v 排列，每顶点 20 字节。非空三角形列表，正面顺时针。所有数必须有限。更新时长度不变。 |
| `Shader` | `createShader(d, source)`、`updateShader(d, s, source)` | 一份 HLSL 字符串，入口为 `vertexMain` 和 `pixelMain`。两个阶段及输入布局全部创建成功才替换旧程序。`shaderError(d)` 复制最近一次编译的诊断，成功后清空。 |
| `Texture` | `createTexture(d, width, height, rgba)`、`updateTexture(d, t, rgba)` | `Slice<u8>` 紧密排列，左上角起逐行 RGBA8，每个通道 0–255。宽高均为 1–16384，长度须恰好为宽 × 高 × 4。更新覆盖整张纹理，尺寸不变。 |

顶点输入为 `float3 POSITION` 和 `float2 TEXCOORD0`。顶点着色器的 `b0` 接收 `draw` 的 64 字节有限 `math.Mat4`。像素着色器的 `t0` 绑定纹理，`s0` 使用最近点采样和边缘钳制。深度范围为 0 到 1，每帧清为 1，深度小于或等于已有值时通过。使用 RGBA8 UNORM 双缓冲、单样本、关闭混合，提交时等待垂直同步。窗口被遮挡时 `end` 可能成功，实际呈现由可见窗口测试单独检查。

## 批量绘制

[涟漪](../examples/tiles.xts)使用一个四边形、一张 RGBA8 纹理和 2,560 个模型矩阵。以下代码位于已创建设备和纹理的绘制函数中，`tile` 和 `camera` 见示例。没有指定模式时使用实例化。

```xts
const count: u32 = 2560;
const batch = gpu.createQuadBatch(d, count);
const shader = gpu.createTexturedShader(d);
if (batch == null || shader == null) { return 3; }
if (!gpu.fillInstances(batch, count, (i) => tile(i, t))) { return 4; }
if (!gpu.begin(d, 528157)) { return 5; }
const drawn = gpu.drawBatch(d, batch, shader, texture, camera(w), count);
if (!gpu.end(d) || !drawn) { return 6; }
```

把创建放在循环外。静态场景只需填充一次，随后可复用批次。动态场景在每帧绘制前更新模型。失败时由调用者关闭设备和窗口。

- `createQuadBatch(d, capacity)` 的平面范围为 x、y 各 −1 到 1，z 为 0。也可以用 `createBatch(d, vertices, capacity)` 复制自定义三角形列表，顶点规格与普通缓冲区相同。容量固定且非零，展开后的总字节数不能超出 u32。设备可能在首次使用某种模式时拒绝过大的缓冲区。
- `setInstance(batch, i, matrix)` 从 0 开始连续初始化，之后可单独修改。列主序模型矩阵必须有限，最后一行为 `[0, 0, 0, 1]`。透视投影放进 `drawBatch` 的相机矩阵。失败时该槽保留原值。
- `fillInstances(batch, count, model)` 依次调用 `model(i)`。超过容量时直接拒绝。中途遇到无效矩阵就停止，已经写入的槽仍然生效。绘制数量单独传入，不能超过已初始化的连续前缀。数量为 0 时仍验证帧、资源和模式，成功后不发出绘制。

可把 `gpu.batchModes()` 返回的字段作为 `drawBatch` 最后一个参数。三种方式一次绑定网格、纹理和着色器，逐个绘制也只跨一次 XTS 与 C 的边界。

| 模式 | 每次提交 N 个实例时的工作 |
| --- | --- |
| `individual` | CPU 为每个实例计算相机乘模型矩阵，写 64 字节常量并绘制一次，共 N 次。 |
| `merged` | CPU 将模型变换应用到各顶点，按需上传展开后的网格，写相机常量，绘制一次。 |
| `instanced` | 按需上传每个模型的三个四分量行，共 48 字节，写相机常量，调用一次 `DrawInstanced`。 |

后两种模式分别按首次使用分配动态缓冲区，独立记录仍有效的前缀。只修改第 65 个模型时，仍可直接画前 64 个。绘制范围覆盖修改位置时，用 `WRITE_DISCARD` 重写整个请求前缀。静态复用仍需每次上传 64 字节的相机常量。[实测选择建议](batches.md)

预设采用最近点采样。自定义程序使用 `createBatchShader(d, source)`，在普通入口之外再提供 `instanceMain`。该顶点入口通过第二个输入槽的 `float4 INSTANCE0`、`INSTANCE1`、`INSTANCE2` 读取模型矩阵的前三行，先变换局部顶点，再使用相机矩阵。普通 `createShader` 程序只能用于逐个绘制和合批。`updateShader` 保留原有入口要求，任何一阶段失败均不替换当前程序。[内置 HLSL](../src/win/gpu.xts)

## 边界与错误处理

- 每个窗口只允许一个 GPU 设备。设备和资源在创建线程使用，句柄副本共享寿命。旧句柄、错误的资源类型和其他设备的资源都无法参与绘制。重复释放安全。窗口先关闭时，仍可释放子资源和设备。
- Windows 后端按需从系统目录加载 D3D11 和 D3DCompiler 47，要求功能级别 11.0。缺少后端时可以用 `--feature noBackend` 编译，不链接原生 GPU 源文件。此时创建返回 `null`，更新与绘制返回 `false`。
- 窗口、二维画布和 GPU 可单独链接。混合示例在两个不同窗口分别使用二维画布和交换链。当前采用固定顶点格式、单纹理和单常量缓冲区。设备丢失后由应用关闭并重建。索引绘制和自动恢复尚未提供。

## 回归与复验

```powershell
./build.ps1 test
$bundle = (Resolve-Path ..\xtsc\dist\xtsc-windows-x64-v120).Path
py -3 -B tests/verify_gpu.py --bundle $bundle --hardware --visible --sanitize --capture-dir build/captures --output build/gpu.json
```

第一条命令使用隐藏窗口，包括 Debug 和 Release 的 WARP 验收。第二组命令需要 Python 3.11 和同时带 stage2、stage3、源码和工具链的自举包，示例假设 XFrame 和 xtsc 平级。省略 `--hardware` 时只测 WARP，省略 `--visible` 时通过窗口消息检查最小化分支。可见测试操作自己的窗口，另向示例窗口发送一次单击和 Esc。

[资源测试](../tests/gpu.xts)和[原生探针](../tests/gpu_probe.c)在提交前按行距读取后缓冲区。每轮将 13 帧的 748,224 个像素与独立计算的 RGBA 值逐字节比较，覆盖清屏、上传、镜像、通道交换、更新失败后继续绘制、多次提交绘制、遮挡、缩放恢复、跨设备隔离和重建。探针在两台设备的 26 个原生对象上挂接私有接口，等待引用计数归零。这项检查仅覆盖被跟踪的对象。

[扩展验收](../tests/verify_gpu.py)分别在 stage2 整程序、stage3 分模块和可选的 WARP ASan/UBSan 构建上检查结果。同一设备的确定性昼夜帧要求摘要相同。对于不同设备的示例图，RGB 平均绝对误差须小于 0.5，任一通道误差超过 2 的像素占比须低于 1%。标准资源帧始终要求完全一致。[本机记录](../tests/results/2027-01-01-windows-x64-gpu.json)只用于正确性验收，回读和检查耗时不能用来比较渲染性能。
