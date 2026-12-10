#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>
#include <optional>
#include <chrono>
#include <cmath>
#include <stop_token>
#include <stdexcept>
#include <memory>
#include <functional>
#include <filesystem>
#include <map>
#include "OcrLanguage.h"

namespace sat {
struct Box {
    int x{}, y{}, width{}, height{};
};
struct OrientedBox {
    float centerX{}, centerY{}, width{}, height{}, angleDeg{};
    bool valid() const {
        return width > 0.f && height > 0.f && std::abs(angleDeg) >= 6.f;
    }
};
struct Segment {
    std::string original, translated;
    Box box;
    // Local OCR geometry is expressed in original capture pixels, independently of upload scaling.
    std::optional<RECT> sourcePixels;
    std::vector<RECT> sourceLines;
    float sourceLineHeight{};
    OrientedBox obb{};
    int sourceId{};
    bool positionUnavailable{}, untranslated{}, skippedTargetLanguage{};
};
struct SourceTextSpan {
    std::string text;
    RECT rect{};
    std::vector<RECT> lines;
    float lineHeight{};
    OrientedBox obb{};
};
struct TranslationResult {
    std::string language;
    std::vector<std::string> detectedLanguages;
    std::vector<Segment> segments;
    std::vector<RECT> protectedRegions;
    // Recognized text rows that no translated passage claimed. The overlay rebuilds their surface so
    // the original text never survives beside its translation.
    std::vector<RECT> uncoveredLines;
    // Locally recognized source text spans retained for original-view text selection even when a
    // model omits or merges passages.
    std::vector<SourceTextSpan> ocrSpans;
    int requestCount{};
    // Includes geometry regions explicitly confirmed as non-text, even without a segment.
    std::vector<int> resolvedSourceIds;
    int clippedBoxes{};
    int unpositionedSegments{}, untranslatedSegments{}, ignoredSegments{};
};
struct ContextItem {
    std::string original, translated;
};
enum class CaptureBackend { Synthetic, Dxgi, GdiFallback };
struct Image {
    int width{}, height{};
    std::vector<unsigned char> bgra;
    CaptureBackend backend{CaptureBackend::Synthetic};
};
struct Monitor {
    std::wstring id;
    RECT rect{};
    UINT dpi{96};
};
struct FixedRegion {
    std::wstring monitorId;
    double x{}, y{}, width{}, height{};
    int monitorWidth{}, monitorHeight{};
};
struct Hotkey {
    UINT modifiers{}, key{};
};
struct ConnectionProfile {
    std::wstring baseUrl;
    std::string model, encryptedKey, serviceRegion;
    std::string requestParameters{"{}"};
    std::vector<std::string> models;
};
struct Settings {
    bool startup{true}, tray{true};
    bool textCtrlEnter{};
    std::string uiLanguage{"zh-CN"};
    std::string textTargetLanguage{"zh-Hans"};
    std::string screenTargetLanguage{"zh-Hans"};
    std::string sourceLanguage{"auto"};
    Hotkey hotkeys[4]{};
    std::string provider{"deepseek"};
    std::wstring baseUrl{L"https://api.deepseek.com"};
    std::string model{"deepseek-flash"};
    int timeoutSeconds{20};
    std::string requestParameters{"{}"};
    std::string encryptedKey;
    std::string serviceRegion;
    int proxyMode{0}; // 0 Windows system proxy, 1 direct, 2 explicit HTTP CONNECT proxy
    std::wstring proxyAddress;
    std::map<std::string, ConnectionProfile> connectionProfiles;
    bool translateAll{true};
    int quality{1};
    int translationMode{TranslationAiVision};
    int ocrMode{OcrLocalAuto};
    bool contextEnabled{true};
    int contextSize{8};
    // Payload tracing records each screen translation into one directory under logs\trace. It stays off
    // until the user asks for it, because every trace keeps a screenshot and the full request payload.
    bool traceEnabled{};
    std::string prompt{
        "请准确翻译画面中的所有可见文字为简体中文。优先忠实原意，不进行文学化润色，不添加原文不存在的信息。角"
        "色名、专有名词应尽量保持一致。默认翻译所有字幕、对话、按钮和 UI 文本。"};
    std::wstring font{L"Microsoft YaHei UI"};
    bool matchTextColor{true};
    bool autoFont{true};
    float fontSize{22};
    bool spatialOverlay{true};
    COLORREF textColor{RGB(255, 255, 255)}, outlineColor{RGB(0, 0, 0)};
    float outlineWidth{1.0f}, backgroundOpacity{0.88f};
    // Outline colour mode: 0 takes the configured colour, 1 derives the inverse of the rendered
    // text colour. Outline style: 0 hard edge, 1 rough edge, 2 glow.
    int outlineColorMode{}, outlineStyle{};
};
struct PersistentState {
    std::optional<RECT> window;
    int tab{};
    int settingsTab{};
};
struct AppError : std::runtime_error {
    std::string stage;
    int status{};
    AppError(std::string stage_, std::string safeMessage, int status_ = 0)
        : std::runtime_error(std::move(safeMessage)), stage(std::move(stage_)), status(status_) {}
};
struct Cancelled : std::exception {
    const char* what() const noexcept override {
        return "cancelled";
    }
};
inline void CheckStop(std::stop_token stop) {
    if (stop.stop_requested())
        throw Cancelled{};
}
inline int Width(RECT r) {
    return r.right - r.left;
}
inline int Height(RECT r) {
    return r.bottom - r.top;
}
inline bool Valid(RECT r) {
    return Width(r) > 0 && Height(r) > 0;
}
std::wstring Wide(const std::string& value);
std::string Utf8(const std::wstring& value);
void CheckHR(HRESULT hr, const char* stage);
std::string Timestamp();
} // namespace sat
