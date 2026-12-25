#pragma once
#include "capture/TextDetection.h"
#include "overlay/Overlay.h"
#include "providers/Provider.h"
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace sat {
// Reporting order follows the work: recognition runs first, the service request second, and the last
// phase places the result. The controller turns each phase into one fixed status line.
enum class TranslationPhase { Recognizing, Requesting, Layout };
using ProviderFactory =
    std::function<std::unique_ptr<ITranslationProvider>(const std::string&, const std::string&)>;

class ContinuousRegionCache {
    struct Entry {
        uint64_t pixelHash{};
        std::string text;
        std::string translated;
    };
    std::mutex mutex_;
    std::string signature_;
    std::vector<Entry> entries_;

public:
    void Clear();
    void Configure(const Settings& options);
    std::optional<std::string> Lookup(uint64_t pixelHash, const std::string& text);
    void Store(uint64_t pixelHash, const std::string& text, const std::string& translated);
};

struct PreparedTranslation {
    TranslationResult result;
    std::vector<OverlayBlock> blocks;
    TextDetection detection;
    int ocrModeUsed{OcrLocalAuto};
    long long ocrMs{}, apiMs{}, totalMs{};
    bool textOnly{};
    size_t unrecognizedLines{}, lowConfidenceRegions{};
};

// Runs entirely on the worker. The callback reports phases without touching UI.
// Cancellation and errors propagate to the controller; no dialogs are shown here.
PreparedTranslation PrepareTranslation(Image image, RECT region, const Monitor& monitor,
                                       const Settings& options, const std::vector<ContextItem>& history,
                                       const std::string& key, std::stop_token stop,
                                       const ProviderFactory& createProvider,
                                       const std::function<void(TranslationPhase)>& phaseChanged,
                                       const TextDetection* precomputedDetection = nullptr,
                                       ContinuousRegionCache* continuousCache = nullptr);
} // namespace sat
