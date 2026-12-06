[简体中文](README.md) | English

# 你给我翻译翻译什么叫翻译 (Screen AI Translator)

A Windows screen and text translation tool supporting region screenshot translation, continuous page-turn translation, and text chat translation for articles, tables, games, and comics.

## Examples

### UI and Document In-Place Translation

![UI and document translation example](resources/examples/test1.png)

### Vertical Comic In-Place Translation

![Vertical comic translation example](resources/examples/test2.png)

## Features

### Screenshot Translation

Select a screen region to recognize text and layout locally, group passages or speech bubbles, send them to your configured model, and render translations in place.

- **Layout Adaptation**: Automatically groups horizontal pages and vertical comics with consistent font sizing per passage/bubble, arranges vertical columns along source columns, and preserves table borders, dividers, and underlines.
- **Source Languages**: Supports local auto-detection, English, Japanese, Korean, Chinese, Latin-script European languages, Russian/Cyrillic, Thai, Arabic, Greek, and Hindi/Devanagari; when local recognition finds no text, vision-capable models fall back to reading the screenshot directly.
- **Single & Reused Regions**: Supports **Region Translate** and **Translate Last Region**, with an overlay toolbar to switch between **Overlay**, **Original**, **Reader**, **AI Vision**, and **Reselect**. Recognized text in all views supports interactive selection (drag, `Shift` range extension, `Ctrl` non-contiguous multi-selection, double/triple-click, and `Ctrl+A`), copying via the floating **Copy** button or `Ctrl+C` / `Ctrl+X`.

### Continuous Translation

Designed for reading comics, e-books, or paginated documents:

- **Click-Through Overlay**: The translation overlay does not block mouse clicks on the underlying window.
- **Auto Re-Translate**: Hides outdated translations when clicking or detecting screen changes, then re-captures and translates once the frame stabilizes.
- **Status Badge**: Displays current status near the region while waiting or refreshing; press `Esc` or click **Close** to exit.

### Text Translation

Enter text or paste/drag up to 4 images (up to 20 MB each; first frame for multi-frame images) to translate into the selected target language, with copy, stop, retry, and clear controls.

### Model Connections

Supports OpenAI Compatible, DeepSeek, OpenAI, Alibaba Cloud Bailian (Qwen & Qwen-MT), Doubao, Moonshot/Kimi, Zhipu/GLM, SiliconFlow, Google Gemini, Anthropic Claude, DeepL, and Microsoft Azure Translator.

## Requirements

- Windows 10 (1809+) / Windows 11 x64
- Internet access and your own API key
- Bundled local OCR runtime and models (no Python, CUDA, or external GPU runtime required)

Image inputs (Text page attachments or **AI Vision**) require a vision-capable model. Dedicated text-only services (DeepL, Azure Translator, and Qwen-MT) use locally recognized text.

Download the installer or portable archive from [GitHub Releases](https://github.com/DS-BigMountain/ScreenAITranslator/releases/latest). Extract the portable archive completely and run `你给我翻译翻译什么叫翻译.exe` alongside the bundled runtime, icon, `models`, and `licenses` files.

## Usage

1. **Configure Connection**: Open **Settings → Model Connection**, select a provider, and fill in the Base URL, API Key, and Model (plus Service Region for Azure). Use **Fetch Models** or **Test API** to verify connectivity.
2. **General & UI Language**: In **Settings → General**, configure startup, tray icon, global hotkeys (**Region Translate**, **Continuous**, **Last Region**, **Open Settings**), interface language (Simplified Chinese / English), and default OCR source language.
3. **Text Translation**: Select source/target languages in the top bar, enter text or attach images, and send (`Enter` by default, configurable to `Ctrl+Enter`).
4. **Screenshot Translation**: Click **Region Translate** or press its hotkey, drag to select (`Esc` or right-click to cancel), and use the overlay toolbar to switch views or run **AI Vision**.
5. **Continuous Translation**: Click **Continuous** or press its hotkey and select a region; interact with the underlying app to turn pages and refresh translations automatically.
6. **Appearance & Logs**: Adjust font, auto/fixed sizing, color matching, outline style, and background opacity in **Settings → General**. Enable **Record Logs** and use **Export Logs** to save recent traces.

## Data & Privacy

Settings are stored in `%LOCALAPPDATA%\ScreenAITranslator`, and API keys are protected with Windows DPAPI user credentials. Network requests support system proxy, direct connection, and custom HTTP proxy.

Chat history and screenshot context are kept in memory only and cleared on exit. Basic diagnostics record stage timings without API keys; screenshots and request bodies are saved only when **Record Logs** is enabled.
