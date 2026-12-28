<p align="center">
  <img src="resources/app-icon.png" width="88" alt="Define Translate" />
</p>

<h1 align="center">Define Translate</h1>

<p align="center">
  In-place screen and continuous manga translator for Windows with built-in offline multilingual OCR. Bring your own API key.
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
  <a href="README.md">简体中文</a> · <b>English</b>
</p>

<p align="center">
  <img src="resources/examples/hero-compare-work-en.gif" width="820" alt="In-Place Documentation and UI Translation Comparison" />
  <br />
  <sub>Docs &amp; App UI · Original vs. In-Place Translation</sub>
</p>

<p align="center">
  <img src="resources/examples/hero-compare-manga-en.gif" width="820" alt="In-Place Manga Translation Comparison" />
  <br />
  <sub>Manga (Speech Bubbles &amp; Floating Text) · Original vs. In-Place Translation</sub>
</p>

## Features

- **In-Place Screen Translation**: Capture any region across monitors and independent DPI scales, overlaying translations directly over source text while preserving layout, font size, colors, horizontal/vertical writing direction, and tilt—across app UIs, web docs, tables, manga bubbles, and bubble-less floating text.
- **Continuous Translation**: Watches the selected region for content changes and refreshes translations automatically as you turn pages, with a click-through overlay for comics and e-books.
- **Translate Last Region**: Re-translate the previous capture area from the current session with a single hotkey or click.
- **Floating Toolbar & Text Selection**: Switch between **Overlay**, **Original**, and one-off **AI Vision** views, change source/target languages to re-translate in place, drag borders to move and re-translate, and select/copy text from both translated and original views (double-click word, triple-click line, `Ctrl+A`, `Ctrl+C`).
- **Translation Workbench**: Multi-turn text and image translation (file picker, clipboard paste, or drag-and-drop; up to 4 images per message, 20 MB each; vision model required for images) across 86 target languages with one-click language swap.
- **Built-In Offline Multilingual OCR**: Recognizes text locally before sending only extracted passages to the translation API. Supports Auto-Detect, Chinese, English, Japanese (including vertical manga), Korean, European Latin, Russian / Cyrillic, Thai, Arabic, Greek, and Hindi / Devanagari.
- **Appearance & System Integration**: Live preview for font family, auto-matched or fixed font size (12–48 pt), auto-matched or preset text colors, outline presets, and backdrop opacity (10%–100%); 4 customizable global hotkeys, launch on startup, system tray, bilingual UI (Chinese / English), and system Light/Dark theme support.

## Live Demos

<table>
  <tr>
    <td align="center" width="50%">
      <img src="resources/examples/hero-continuous-en.gif" alt="Continuous Translation Demo" />
      <br />
      <sub>Continuous Translation · Auto-refresh on page turn</sub>
    </td>
    <td align="center" width="50%">
      <img src="resources/examples/demo-overlay-en.gif" alt="Screenshot Translation and Floating Toolbar Demo" />
      <br />
      <sub>Screenshot Translation · View switching &amp; text copy</sub>
    </td>
  </tr>
</table>

<p align="center">
  <sub>Demo manga pages: <i>Say Hello to Black Jack</i> (ブラックジャックによろしく) by Shuho Sato, used under the author's free secondary-use license.</sub>
</p>

## Supported Services

| Category | Built-In Presets |
| --- | --- |
| OpenAI-Compatible LLMs | DeepSeek, OpenAI, Alibaba Cloud Bailian / Qwen (incl. `qwen-mt`), Volcengine Ark / Doubao, Moonshot / Kimi, Zhipu / GLM, SiliconFlow, Custom OpenAI-Compatible |
| Native LLM APIs | Google Gemini, Anthropic Claude |
| Dedicated Translation APIs | DeepL, Microsoft Azure Translator |

Each provider keeps its own saved profile, with model-list fetching, API connection self-test, custom JSON request parameters, configurable timeout (1–300 s), and proxy modes (System Proxy / Direct / Custom HTTP Proxy).

Because screen translation runs offline OCR locally and sends only extracted text (no screenshots), **token consumption is very low**. For responsive in-place and continuous page-turn translation, choose a fast **Flash / lightweight non-reasoning model** with low time-to-first-token (TTFT).

## Interface

<p align="center">
  <img src="resources/examples/ui-workbench-en.png" width="780" alt="Translate Workbench UI" />
  <br />
  <sub>Translate Workbench</sub>
</p>

<p align="center">
  <img src="resources/examples/ui-capture-en.png" width="780" alt="Screen Capture and Appearance UI" />
  <br />
  <sub>Screen Capture &amp; Appearance</sub>
</p>

<p align="center">
  <img src="resources/examples/ui-connection-en.png" width="780" alt="Model Connection UI" />
  <br />
  <sub>Model Connection</sub>
</p>

## Requirements

- Windows 10 (1809 / Build 17763 or later) or Windows 11, 64-bit (`x64`)
- An API key for any supported model or translation service

## Usage

1. Download the installer (`Setup.exe`) or portable archive (`portable.zip`) from [Releases](https://github.com/DS-BigMountain/DefineTranslate/releases/latest). Both bundle the required runtime and offline OCR models.
2. Open **Connections**, choose a provider, enter your API key and model (or click **Fetch Models**), verify with **Test API**, and click **Save**.
3. Bind global hotkeys on the **Screen Capture** cards or in **Settings → Global Hotkeys** (Screenshot Translate, Continuous Translate, Translate Last Region, Open Main Window), then click **Save**—or trigger capture directly from the main window.

To let screen recorders capture continuous-mode overlays and toolbar, launch with `--allow-capture`.

## Privacy & Local Data

- Settings are stored locally in `%LOCALAPPDATA%\DefineTranslate\`; API keys are encrypted per Windows user via Windows DPAPI.
- Screen translation runs OCR locally by default and sends only extracted text; images are uploaded only when invoking **AI Vision** or attaching images in the workbench.
- Translation logging is disabled by default; when enabled, up to 30 recent traces are retained and can be exported as a ZIP archive from Settings or the tray menu.

## Build from Source

Prerequisites: Windows x64, Visual Studio 2022 or 2026 (Desktop development with C++), CMake 3.24+, PowerShell.

Portable archive:

```powershell
./scripts/build.ps1 -Configuration Release
```

Portable archive and installer:

```powershell
./scripts/build.ps1 -Configuration Release -Package -BootstrapInno
```

## License

[MIT License](LICENSE)
