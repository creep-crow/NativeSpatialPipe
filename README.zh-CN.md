# Native Spatial Pipe

[English](README.md) · 简体中文

Native Spatial Pipe（NSP）把 Windows 空间音频送到多声道回放系统。它将音频对象、空间位置和 PCM 输入组合成声场，通过 ASIO 或网络音频（AoIP）输出，也可使用实验性的 WASAPI 立体声路径。

**[Windows x64 开发者预览版 · v0.1.0-preview.2](https://github.com/creep-crow/NativeSpatialPipe/releases/tag/v0.1.0-preview.2)** · [构建指南](docs/build.md) · [捕获兼容性](docs/capture-compatibility.md) · [文档索引](docs/README.md)

![空间音频观测界面中的音频对象和声道电平](docs/assets/spatial-audio-preview-hd.png)

## 下载

本版提供面向开发者的构建产物，**不含安装器**。安装、升级、设备路由和实际音频播放均未经真机验证。请将两个压缩包分别解压到空目录，保留现有安装和配置。

| 文件 | 内容 |
| --- | --- |
| [Windows x64 构建包](https://github.com/creep-crow/NativeSpatialPipe/releases/download/v0.1.0-preview.2/NativeSpatialPipe-v0.1.0-preview.2-windows-x64.zip) | 原生程序和动态库、网页资源、捕获配置、发布清单及许可声明 |
| [对应源码包](https://github.com/creep-crow/NativeSpatialPipe/releases/download/v0.1.0-preview.2/NativeSpatialPipe-v0.1.0-preview.2-corresponding-source.zip) | 项目源码及依赖源码，包括 MinHook、打过补丁的 ROAR 和 Cargo 依赖 |
| [SHA256SUMS](https://github.com/creep-crow/NativeSpatialPipe/releases/download/v0.1.0-preview.2/SHA256SUMS) | 两个 ZIP 文件的 SHA-256 校验值 |

在下载目录中打开 PowerShell，运行以下命令，将每个文件的哈希值与 `SHA256SUMS` 中同名文件的记录逐一核对。

```powershell
Get-FileHash .\NativeSpatialPipe-v0.1.0-preview.2-*.zip -Algorithm SHA256
Get-Content .\SHA256SUMS
```

## 体验空间音频可视化

无需配置音频设备，即可查看模拟声场中的音频对象和声道电平。在包含 `modules` 和 `contracts` 的源码目录中，用 Python 3 启动只读预览服务。

```powershell
python .\modules\visualization-frontend\serve.py
```

用浏览器打开[演示页面](http://127.0.0.1:8765/#demo)。演示使用模拟数据，不会启动音频捕获。体验结束后，在终端按 Ctrl+C 停止服务。

配置好运行环境后，可从 Final Spatial Audio（FSA）托盘菜单选择**打开网页界面**或**配置**。观测页面默认连接实时数据源，后端不可用时会显示连接状态。配置页支持在播放时应用部分 DSP 设置，并显示当前生效的配置。

## 音频处理与输出

| 环节 | 功能与使用条件 |
| --- | --- |
| 捕获与渲染 | 支持 44.1、48 和 96 kHz PCM 输入，渲染端统一使用 48 kHz。支持的 14 和 16 声道布局会折叠为 7.1.4 声床。Croksor 集成了经适配的 ROAR 1.1 渲染器，也可选用独立的 LIRA 后端。 |
| ASIO | 需安装设备厂商驱动。时钟跟踪会处理缓冲欠载，进入静音和恢复输出时会平滑调整增益。 |
| Inferno AoIP | 需按网络环境配置接收端订阅。自适应重采样可补偿收发端之间的时钟偏差。 |
| WASAPI | 实验性的 LSAC 路径使用与回放环境匹配的测量滤波器，将 7.1.4 声道渲染为立体声。独占模式支持 128–1920 帧的周期。 |
| 输出处理 | 限幅器使用真峰值检测。转换为 16 位整数输出时会加入 TPDF 抖动。 |

更多细节见[路由设置](docs/user-guide.zh-CN.md)、[LSAC 使用条件](docs/lsac-adapter.md)和[运行时架构](docs/runtime-details.md)。

## 从源码构建

按 [Windows 构建指南](docs/build.md)准备指定版本的依赖，在 Windows x64 下使用 64 位 Python，从仓库根目录运行以下命令。

```powershell
./tools/Build-Product.ps1 -Python (Get-Command python.exe).Source -MediaFoundation -PcmCapture -BrowserIdentity -Wasapi
```

调度器和网页资源位于 `build/nsp-product`，FSA 位于 `build/fsa-integration/bin`。请保留源码树及准备好的依赖目录。浏览器身份识别功能从 `PATH` 或 `-NodeExe` 指定的位置查找 Node.js。可选的 `-WasapiUpmix` 构建需要 OpenVINO。推理模型与 LSAC 测量滤波器需另行准备。

![Native Spatial Pipe 项目架构](docs/assets/architecture.svg#gh-light-mode-only)
![Native Spatial Pipe 项目架构](docs/assets/architecture-dark.svg#gh-dark-mode-only)

## 项目来源与许可

本分支基于 [BestGreed/NativeSpatialPipe](https://github.com/BestGreed/NativeSpatialPipe)。NSP 原创代码和文档采用 [Apache-2.0](LICENSE)。各组件和美术资源保留各自的许可条款，详见[许可范围](LICENSING.md)与[第三方声明](THIRD_PARTY_NOTICES.md)。
