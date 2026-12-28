<p align="center">
  <img src="resources/app-icon.png" width="88" alt="你给我翻译翻译什么叫翻译" />
</p>

<h1 align="center">你给我翻译翻译什么叫翻译</h1>

<p align="center">
  Windows 屏幕原位翻译与漫画连续翻译工具，内置离线多语种 OCR，自备 API Key 即可使用。
</p>

<p align="center">
  <a href="https://github.com/DS-BigMountain/DefineTranslate/releases/latest">
    <img src="https://img.shields.io/github/v/release/DS-BigMountain/DefineTranslate?style=flat-square" alt="Latest Release" />
  </a>
  <img src="https://img.shields.io/badge/Windows-10%2F11%20x64-0078D4?style=flat-square" alt="Windows 10/11 x64" />
  <a href="LICENSE">
    <img src="https://img.shields.io/github/license/DS-BigMountain/DefineTranslate?style=flat-square" alt="MIT License" />
  </a>
</p>

<p align="center">
  <b>简体中文</b> · <a href="README.en.md">English</a>
</p>

<p align="center">
  <img src="resources/examples/hero-compare-work-zh.gif" width="820" alt="文档与软件界面原位翻译前后对比" />
  <br />
  <sub>文档与软件界面 · 原图与原位译文对比</sub>
</p>

<p align="center">
  <img src="resources/examples/hero-compare-manga-zh.gif" width="820" alt="漫画原位翻译前后对比" />
  <br />
  <sub>漫画页面（气泡与无气泡漂浮字） · 原图与原位译文对比</sub>
</p>

## 主要功能

- **原位截图翻译**：框选屏幕任意区域（支持多显示器与独立 DPI），在原文位置直接覆盖译文，保留排版、字号、配色、横竖排及倾斜角度，适配软件界面、网页文档、表格及漫画气泡与无气泡漂浮字。
- **连续翻译**：持续监测框选区域变化，翻页后自动重译；译文层支持点击穿透，便于连续阅读漫画与电子书。
- **翻译上次区域**：单次按键复用本次会话的上一次选区，快速刷新当前画面译文。
- **悬浮工具条与划词复制**：支持「译文 / 原图 / AI 识图」切换、直接切换源/目标语言重译、拖动选区边框移动重译，以及译文与原图划词复制（双击选词、三击选行、`Ctrl+A`、`Ctrl+C`）。
- **翻译工作台**：支持多轮文本翻译与图片附件翻译（选择、粘贴或拖入，单次最多 4 张、单张上限 20 MB，需视觉模型），内置 86 种目标语言并支持一键互换。
- **内置离线多语种 OCR**：默认在本地完成文字识别后仅提交文本，支持自动识别、中/英/日（含漫画竖排）/韩、欧洲拉丁语系、俄语/西里尔语系、泰语、阿拉伯语、希腊语与印地语/天城文。
- **外观与系统集成**：支持字体、字号（自动匹配或 12–48 号）、颜色（自动配色或预设）、描边预设与背景遮盖度（10%–100%）实时预览；支持 4 组自定义全局快捷键、开机自启、系统托盘、中英文界面与系统明暗主题自适应。

## 动态演示

<table>
  <tr>
    <td align="center" width="50%">
      <img src="resources/examples/hero-continuous-zh.gif" alt="连续翻译演示" />
      <br />
      <sub>连续翻译 · 翻页自动刷新原位译文</sub>
    </td>
    <td align="center" width="50%">
      <img src="resources/examples/demo-overlay-zh.gif" alt="截图翻译与悬浮工具条交互演示" />
      <br />
      <sub>截图翻译 · 视图切换与划词复制</sub>
    </td>
  </tr>
</table>

<p align="center">
  <sub>演示漫画素材：《向黑杰克问好》（『ブラックジャックによろしく』），作者：佐藤秀峰，依据作者公开的免费二次利用授权使用。</sub>
</p>

## 支持的服务

| 类别 | 内置预设 |
| --- | --- |
| OpenAI 兼容模型 | DeepSeek、OpenAI、阿里云百炼 / 通义千问（含 `qwen-mt`）、火山方舟 / 豆包、Moonshot / Kimi、智谱 / GLM、硅基流动、自定义 OpenAI Compatible |
| 原生模型接口 | Google Gemini、Anthropic Claude |
| 专用翻译服务 | DeepL、Microsoft Azure Translator |

各服务提供方配置独立保存，支持获取模型列表、连接自检、自定义请求参数 JSON、超时设置（1–300 秒）与网络代理（系统代理 / 直连 / 自定义 HTTP 代理）。

默认流程通过本地离线 OCR 提取文本后仅发送纯文字（不上传截图），**Token 消耗极低**。为兼顾屏幕翻译与漫画连续翻页的响应速度，建议优先选用首字延迟（TTFT）低、输出速度快的轻量级 **Flash 模型**（如各类 `flash` / 极速版非推理模型）。

## 界面一览

<p align="center">
  <img src="resources/examples/ui-workbench-zh.png" width="780" alt="翻译工作台界面" />
  <br />
  <sub>翻译工作台</sub>
</p>

<p align="center">
  <img src="resources/examples/ui-capture-zh.png" width="780" alt="屏幕捕获与外观设置界面" />
  <br />
  <sub>屏幕捕获与外观设置</sub>
</p>

<p align="center">
  <img src="resources/examples/ui-connection-zh.png" width="780" alt="模型连接配置界面" />
  <br />
  <sub>模型连接</sub>
</p>

## 运行条件

- Windows 10（1809 / 17763 及以上）或 Windows 11，64 位（x64）
- 任意受支持模型或翻译服务的 API Key

## 使用方法

1. 前往 [Releases](https://github.com/DS-BigMountain/DefineTranslate/releases/latest) 下载安装程序（`Setup.exe`）或便携包（`portable.zip`），安装包与便携包均已包含运行库与离线 OCR 模型。
2. 启动后进入**模型连接**，选择服务提供方，填写 API 密钥与模型名称（可点击**获取模型列表**），点击**测试 API** 验证通过后**保存设置**。
3. 在**屏幕捕获**卡片或**设置 → 全局快捷键**中绑定快捷键（截图翻译、连续翻译、翻译上次区域、打开主窗口），保存后即可全局触发；也可在主窗口直接启动。

如需使用录屏软件录制连续翻译浮层与工具条，可附带 `--allow-capture` 参数启动。

## 隐私与本地数据

- 配置文件保存于 `%LOCALAPPDATA%\DefineTranslate\`，API 密钥通过 Windows DPAPI 绑定当前用户加密存储。
- 屏幕翻译默认在本地执行 OCR 并仅发送提取后的文字；仅在使用**AI 识图**或在工作台附加图片时上传图像。
- 翻译日志默认关闭；开启后最多保留最近 30 次记录，可在设置或托盘菜单导出为 ZIP。

## 从源码构建

构建环境：Windows x64、Visual Studio 2022 或 2026（C++ 桌面开发组件）、CMake 3.24+、PowerShell。

构建便携包：

```powershell
./scripts/build.ps1 -Configuration Release
```

构建便携包与安装程序：

```powershell
./scripts/build.ps1 -Configuration Release -Package -BootstrapInno
```

## 许可证

[MIT License](LICENSE)
