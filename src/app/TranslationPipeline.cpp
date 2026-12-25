#include "TranslationPipeline.h"
#include "app/SourceMatching.h"
#include "capture/Capture.h"
#include "common/Diagnostics.h"
#include "common/Secret.h"
#include "common/Trace.h"
#include "overlay/SpatialLayout.h"
#include "providers/Catalog.h"
#include "providers/TranslationQuality.h"
#include "settings/Store.h"
#include <algorithm>
#include <future>
#include <unordered_map>

namespace sat {
namespace {
using Clock = std::chrono::steady_clock;
long long ElapsedMs(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

// Records what local recognition saw, including the confidence that decides placement adoption.
void TraceDetection(const TextDetection& detected) noexcept {
    auto* trace = ActiveTrace();
    if (!trace)
        return;
    try {
        nlohmann::json regions = nlohmann::json::array();
        for (const auto& region : detected.regions) {
            nlohmann::json lines = nlohmann::json::array();
            for (const auto& line : region.lines)
                lines.push_back({{"x", line.left},
                                 {"y", line.top},
                                 {"width", Width(line)},
                                 {"height", Height(line)}});
            regions.push_back({{"id", region.id},
                               {"text", region.text},
                               {"confidence", region.confidence},
                               {"rect",
                                {{"x", region.rect.left},
                                 {"y", region.rect.top},
                                 {"width", Width(region.rect)},
                                 {"height", Height(region.rect)}}},
                               {"line_height", region.lineHeight},
                               {"lines", lines}});
        }
        trace->WriteJson("ocr.json", {{"status", detected.status},
                                      {"unrecognized_lines", detected.unrecognizedLines},
                                      {"regions", regions}});
    } catch (...) {
    }
}

// Legacy configurations may carry a display-oriented value; the local detector only accepts the
// supported local language presets.
int LocalOcrLanguage(int mode) {
    return IsLocalOcrLanguage(mode) ? mode : OcrLocalAuto;
}

TextDetection DetectSource(const Image& image, int mode, std::stop_token stop) {
    DiagnosticSpan ocr("ocr");
    auto detected = DetectOcrText(image, stop, LocalOcrLanguage(mode));
    size_t emptyRegions = 0;
    std::vector<int> lowConfidence;
    for (const auto& region : detected.regions) {
        emptyRegions += region.text.empty();
        if (region.text.empty() || !(region.confidence >= .85f && region.confidence <= 1.f))
            lowConfidence.push_back(region.id);
    }
    ocr.End("ok", {{"ocr_status", detected.status},
                   {"regions", detected.regions.size()},
                   {"empty_regions", emptyRegions},
                   {"low_confidence", lowConfidence.size()},
                   {"unrecognized_lines", detected.unrecognizedLines},
                   {"low_confidence_ids", lowConfidence}});
    TraceDetection(detected);
    return detected;
}

std::string EncodeForVision(const Image& image, int quality, std::stop_token stop) {
    DiagnosticSpan encoding("image_encode");
    auto jpeg = EncodeJpeg(image, quality, stop);
    auto data = Base64(jpeg);
    encoding.End("ok", {{"jpeg_bytes", jpeg.size()}});
    return data;
}

// Counts the passages whose recognition stayed below the confidence gate. The count feeds the
// status line only; placement relies on the geometry itself.
void CountLowConfidence(const TextDetection& detected, PreparedTranslation& prepared) {
    prepared.unrecognizedLines = detected.unrecognizedLines;
    for (const auto& region : detected.regions)
        if (!region.text.empty() && !(region.confidence >= .85f && region.confidence <= 1.f))
            ++prepared.lowConfidenceRegions;
}

uint64_t HashRegionPixels(const Image& image, RECT rect) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    const LONG x0 = std::clamp<LONG>(rect.left, 0, image.width);
    const LONG y0 = std::clamp<LONG>(rect.top, 0, image.height);
    const LONG x1 = std::clamp<LONG>(rect.right, x0, image.width);
    const LONG y1 = std::clamp<LONG>(rect.bottom, y0, image.height);
    mix(static_cast<uint64_t>(x1 - x0));
    mix(static_cast<uint64_t>(y1 - y0));
    for (LONG y = y0; y < y1; ++y) {
        const unsigned char* row = &image.bgra[(size_t(y) * size_t(image.width) + size_t(x0)) * 4];
        const size_t bytes = size_t(x1 - x0) * 4;
        for (size_t i = 0; i < bytes; ++i)
            mix(row[i]);
    }
    return h;
}

std::string CacheSignature(const Settings& options) {
    uint64_t promptHash = 14695981039346656037ULL;
    for (unsigned char c : options.prompt) {
        promptHash ^= c;
        promptHash *= 1099511628211ULL;
    }
    return std::to_string(LocalOcrLanguage(options.ocrMode)) + "|" + options.screenTargetLanguage + "|" +
           options.provider + "|" + options.model + "|" + (options.translateAll ? "1" : "0") + "|" +
           std::to_string(promptHash);
}
} // namespace

void ContinuousRegionCache::Clear() {
    std::lock_guard lock(mutex_);
    signature_.clear();
    entries_.clear();
}

void ContinuousRegionCache::Configure(const Settings& options) {
    const std::string sig = CacheSignature(options);
    std::lock_guard lock(mutex_);
    if (signature_ != sig) {
        signature_ = sig;
        entries_.clear();
    }
}

std::optional<std::string> ContinuousRegionCache::Lookup(uint64_t pixelHash, const std::string& text) {
    std::lock_guard lock(mutex_);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].pixelHash == pixelHash && entries_[i].text == text) {
            auto value = entries_[i].translated;
            if (i + 1 < entries_.size()) {
                auto moved = std::move(entries_[i]);
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                entries_.push_back(std::move(moved));
            }
            return value;
        }
    }
    return std::nullopt;
}

void ContinuousRegionCache::Store(uint64_t pixelHash, const std::string& text,
                                  const std::string& translated) {
    if (text.empty() || translated.empty())
        return;
    std::lock_guard lock(mutex_);
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].pixelHash == pixelHash && entries_[i].text == text) {
            entries_[i].translated = translated;
            if (i + 1 < entries_.size()) {
                auto moved = std::move(entries_[i]);
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                entries_.push_back(std::move(moved));
            }
            return;
        }
    }
    constexpr size_t kMaxEntries = 256;
    if (entries_.size() >= kMaxEntries)
        entries_.erase(entries_.begin());
    entries_.push_back({pixelHash, text, translated});
}

PreparedTranslation PrepareTranslation(Image image, RECT region, const Monitor& monitor,
                                       const Settings& options, const std::vector<ContextItem>& history,
                                       const std::string& key, std::stop_token stop,
                                       const ProviderFactory& createProvider,
                                       const std::function<void(TranslationPhase)>& phaseChanged,
                                       const TextDetection* precomputedDetection,
                                       ContinuousRegionCache* continuousCache) {
    const auto start = Clock::now();
    DiagnosticSpan translation("translation", {{"width", image.width},
                                               {"height", image.height},
                                               {"ocr_mode", options.ocrMode},
                                               {"provider", options.provider},
                                               {"quality", options.quality},
                                               {"timeout_s", options.timeoutSeconds},
                                               {"translate_all", options.translateAll},
                                               {"context_count", history.size()}});
    TraceSession* trace = ActiveTrace();
    if (trace) {
        trace->WritePng("capture.png", image);
        const char* backend = image.backend == CaptureBackend::Dxgi        ? "dxgi"
                              : image.backend == CaptureBackend::GdiFallback ? "gdi"
                                                                             : "synthetic";
        nlohmann::json meta;
        meta["capture"] = {{"width", image.width}, {"height", image.height}, {"backend", backend}};
        meta["region"] = {
            {"x", region.left}, {"y", region.top}, {"width", Width(region)}, {"height", Height(region)}};
        meta["monitor"] = {
            {"width", Width(monitor.rect)}, {"height", Height(monitor.rect)}, {"dpi", monitor.dpi}};
        meta["prompt_length"] = options.prompt.size();
        meta["font"] = Utf8(options.font);
        meta["auto_font"] = options.autoFont;
        meta["font_size"] = options.fontSize;
        meta["match_text_color"] = options.matchTextColor;
        trace->Meta(std::move(meta));
    }
    // Every measured stage lands in the trace, which lets one directory pair the exact request with
    // the time each step took.
    auto summarize = [](const PreparedTranslation& prepared) {
        auto* active = ActiveTrace();
        if (!active)
            return;
        active->Meta({{"summary",
                       {{"ocr_ms", prepared.ocrMs},
                        {"api_ms", prepared.apiMs},
                        {"total_ms", prepared.totalMs},
                        {"segments", prepared.result.segments.size()},
                        {"request_count", prepared.result.requestCount}}}});
    };
    try {
        CheckStop(stop);
        PreparedTranslation prepared;
        // One screen translation entry: the provider capability decides whether the captured image
        // travels to the service, and the local detector always supplies the source geometry.
        prepared.textOnly = EffectiveTranslationMode(options) == TranslationOcrText;
        Settings routed = options;
        routed.translationMode = prepared.textOnly ? TranslationOcrText : TranslationAiVision;
        auto connection = SelectTranslationConnection(routed);
        DiagnosticEvent("route_selected",
                        {{"route", prepared.textOnly ? "text" : "vision"},
                         {"reason", "recognition_first"},
                         {"provider", connection.provider},
                         {"model", connection.model},
                         {"proxy_mode", connection.proxyMode}});

        TextDetection detected;
        std::vector<RECT> detectedAreas;
        // Recognition supplies the passages for both routes. A text service consumes the recognized
        // text directly; an image model receives the same passages through the source_regions
        // contract, so every recognized row comes back translated with the row geometry the detector
        // already measured. This is the reference ordering: recognize first, translate second, place
        // from the recognized rows. It replaces the earlier arrangement where the vision model had to
        // find the text on its own and recognition only refined the rectangles afterwards.
        auto ocrStart = Clock::now();
        prepared.ocrModeUsed = LocalOcrLanguage(routed.ocrMode);
        if (precomputedDetection) {
            detected = *precomputedDetection;
            prepared.ocrMs = 0;
        } else {
            phaseChanged(TranslationPhase::Recognizing);
            detected = DetectSource(image, routed.ocrMode, stop);
            prepared.ocrMs = ElapsedMs(ocrStart);
        }
        prepared.detection = detected;
        CountLowConfidence(detected, prepared);
        for (const auto& source : detected.regions)
            detectedAreas.push_back(source.rect);
        std::erase_if(detected.regions, [](const auto& source) { return source.text.empty(); });
        std::vector<TextRegion> allRegions = detected.regions;
        std::vector<TextRegion> sourceRegions;
        std::vector<TextRegion> skippedRegions;
        if (!allRegions.empty()) {
            auto partitioned =
                PartitionRegionsForTranslation(allRegions, routed.screenTargetLanguage, routed.ocrMode);
            sourceRegions = std::move(partitioned.toTranslate);
            skippedRegions = std::move(partitioned.skipped);
            DiagnosticEvent("target_language_skip", {{"total", allRegions.size()},
                                                     {"translate", sourceRegions.size()},
                                                     {"skipped", skippedRegions.size()},
                                                     {"target", routed.screenTargetLanguage}});
        }
        const bool allSkippedTargetLanguage = !allRegions.empty() && sourceRegions.empty();
        // Nothing recognized at all is different from a doubtful recognition: the local pass found no
        // usable passage, so the capture itself goes to the model. A text service has no way to read
        // the capture, so it keeps the recognition error instead of failing on a capability it never had.
        if (allRegions.empty()) {
            if (IsTextService(options.provider, options.model))
                throw AppError("ocr", "本地 OCR 未获得可翻译文字，请检查原文语言设置");
            prepared.textOnly = false;
            routed.translationMode = TranslationAiVision;
            connection = SelectTranslationConnection(routed);
            DiagnosticEvent("route_fallback",
                            {{"reason", "local_ocr_empty"},
                             {"provider", connection.provider},
                             {"model", connection.model}});
        }
        const std::string screenHint =
            (routed.ocrMode == OcrLocalAuto || routed.ocrMode == OcrLatin)
                ? std::string{}
                : std::string(TargetIdFromOcrMode(routed.ocrMode));
        auto appendSkippedRegions = [&](TranslationResult& targetResult) {
            if (skippedRegions.empty())
                return;
            for (const auto& skipped : skippedRegions) {
                Segment seg;
                seg.original = skipped.text;
                seg.translated = skipped.text;
                seg.box = skipped.imageBox;
                seg.sourcePixels = skipped.rect;
                seg.sourceLines = skipped.lines;
                seg.sourceLineHeight = skipped.lineHeight;
                seg.obb = skipped.obb;
                seg.sourceId = skipped.id;
                seg.skippedTargetLanguage = true;
                targetResult.segments.push_back(std::move(seg));
                if (skipped.id &&
                    std::find(targetResult.resolvedSourceIds.begin(), targetResult.resolvedSourceIds.end(),
                              skipped.id) == targetResult.resolvedSourceIds.end())
                    targetResult.resolvedSourceIds.push_back(skipped.id);
            }
            const bool hasAdditional =
                std::any_of(targetResult.segments.begin(), targetResult.segments.end(),
                            [](const Segment& s) { return s.sourceId == 0; });
            auto orderPos = [&](const Segment& s) -> std::pair<int, int> {
                if (s.sourceId) {
                    const auto it = std::find_if(allRegions.begin(), allRegions.end(),
                                                 [&](const TextRegion& r) { return r.id == s.sourceId; });
                    if (it != allRegions.end())
                        return {it->imageBox.y, it->imageBox.x};
                }
                return {s.box.y, s.box.x};
            };
            std::stable_sort(targetResult.segments.begin(), targetResult.segments.end(),
                             [&](const Segment& a, const Segment& b) {
                                 return hasAdditional ? orderPos(a) < orderPos(b) : a.sourceId < b.sourceId;
                             });
        };
        std::vector<Segment> cachedSegments;
        std::vector<TextRegion> uncachedRegions;
        std::unordered_map<int, uint64_t> regionPixelHashes;
        if (continuousCache && prepared.textOnly && !sourceRegions.empty()) {
            continuousCache->Configure(routed);
            for (const auto& r : sourceRegions) {
                const uint64_t ph = HashRegionPixels(image, r.rect);
                if (auto hit = continuousCache->Lookup(ph, r.text)) {
                    Segment seg;
                    seg.original = r.text;
                    seg.translated = *hit;
                    seg.box = r.imageBox;
                    seg.sourcePixels = r.rect;
                    seg.sourceLines = r.lines;
                    seg.sourceLineHeight = r.lineHeight;
                    seg.obb = r.obb;
                    seg.sourceId = r.id;
                    cachedSegments.push_back(std::move(seg));
                } else {
                    regionPixelHashes[r.id] = ph;
                    uncachedRegions.push_back(r);
                }
            }
            if (!cachedSegments.empty())
                DiagnosticEvent("continuous_cache",
                                {{"hits", cachedSegments.size()}, {"misses", uncachedRegions.size()}});
        } else {
            uncachedRegions = sourceRegions;
        }
        auto appendCachedSegments = [&](TranslationResult& targetResult) {
            if (cachedSegments.empty())
                return;
            for (auto& seg : cachedSegments) {
                if (seg.sourceId &&
                    std::find(targetResult.resolvedSourceIds.begin(), targetResult.resolvedSourceIds.end(),
                              seg.sourceId) == targetResult.resolvedSourceIds.end())
                    targetResult.resolvedSourceIds.push_back(seg.sourceId);
                targetResult.segments.push_back(std::move(seg));
            }
            cachedSegments.clear();
            const bool hasAdditional =
                std::any_of(targetResult.segments.begin(), targetResult.segments.end(),
                            [](const Segment& s) { return s.sourceId == 0; });
            auto orderPos = [&](const Segment& s) -> std::pair<int, int> {
                if (s.sourceId) {
                    const auto it = std::find_if(allRegions.begin(), allRegions.end(),
                                                 [&](const TextRegion& r) { return r.id == s.sourceId; });
                    if (it != allRegions.end())
                        return {it->imageBox.y, it->imageBox.x};
                }
                return {s.box.y, s.box.x};
            };
            std::stable_sort(targetResult.segments.begin(), targetResult.segments.end(),
                             [&](const Segment& a, const Segment& b) {
                                 return hasAdditional ? orderPos(a) < orderPos(b) : a.sourceId < b.sourceId;
                             });
        };
        const bool allHandledLocally = allSkippedTargetLanguage || (!sourceRegions.empty() && uncachedRegions.empty());
        std::string data;
        PrecomputedCovers precomputedCovers;
        if (allHandledLocally) {
            appendCachedSegments(prepared.result);
            appendSkippedRegions(prepared.result);
            PopulateDetectedLanguages(prepared.result, allRegions, routed.ocrMode, screenHint);
            prepared.apiMs = 0;
        } else {
            Secret selectedKey(key);
            if (!prepared.textOnly)
                // The upload bound is fixed: the resolution selector is gone, and a long edge of 1600 px keeps
                // a full-screen selection inside one request while small selections upload at their own size.
                data = EncodeForVision(image, 1, stop);
            CheckStop(stop);

            std::stop_source precomputeStopSource;
            std::stop_callback forwardPrecomputeStop(stop, [&] { precomputeStopSource.request_stop(); });
            std::future<PrecomputedCovers> precomputeFuture;
            if (routed.spatialOverlay && !allRegions.empty()) {
                precomputeFuture = std::async(
                    std::launch::async,
                    [&image, &allRegions, &detectedAreas, routed,
                     token = precomputeStopSource.get_token()]() {
                        return PrecomputeLayoutCovers(allRegions, detectedAreas, image, routed, token);
                    });
            }
            struct PrecomputeJoinGuard {
                std::stop_source& stopSource;
                std::future<PrecomputedCovers>& future;
                ~PrecomputeJoinGuard() {
                    if (future.valid()) {
                        stopSource.request_stop();
                        try {
                            future.wait();
                        } catch (...) {
                        }
                    }
                }
            } precomputeGuard{precomputeStopSource, precomputeFuture};

            phaseChanged(TranslationPhase::Requesting);
            auto provider = createProvider(connection.provider, connection.model);
            auto apiStart = Clock::now();
            DiagnosticSpan api("api");
            try {
                prepared.result = provider->TranslateLocated(data, history, connection, selectedKey.value, stop,
                                                             uncachedRegions);
                FlagUntranslatedPassages(prepared.result, routed.screenTargetLanguage);
                if (continuousCache && prepared.textOnly) {
                    for (const auto& seg : prepared.result.segments) {
                        if (seg.untranslated || seg.skippedTargetLanguage || seg.translated.empty() ||
                            seg.sourceId <= 0)
                            continue;
                        if (auto it = regionPixelHashes.find(seg.sourceId); it != regionPixelHashes.end())
                            continuousCache->Store(it->second, seg.original, seg.translated);
                    }
                }
                appendCachedSegments(prepared.result);
                appendSkippedRegions(prepared.result);
                PopulateDetectedLanguages(prepared.result, allRegions, routed.ocrMode, screenHint);
                api.End("ok", {{"request_count", prepared.result.requestCount},
                               {"segments", prepared.result.segments.size()},
                               {"skipped_target_language", skippedRegions.size()}});
            } catch (const AppError& error) {
                api.Fail(error);
                throw;
            } catch (const Cancelled&) {
                api.End("cancelled");
                throw;
            }
            prepared.apiMs = ElapsedMs(apiStart);
            if (precomputeFuture.valid()) {
                precomputeStopSource.request_stop();
                try {
                    precomputedCovers = precomputeFuture.get();
                } catch (...) {
                    precomputedCovers = {};
                }
            }
        }
        if (prepared.textOnly)
            prepared.result.protectedRegions = std::move(detectedAreas);
        data.clear();
        data.shrink_to_fit();
        CheckStop(stop);
        if (prepared.result.segments.empty()) {
            prepared.totalMs = ElapsedMs(start);
            summarize(prepared);
            translation.End("no_text");
            return prepared;
        }
        // The local detector describes the same passages more precisely than the model once both
        // agree on the region and its text; every other segment keeps the model rectangle.
        if (!prepared.textOnly) {
            DiagnosticSpan matching("geometry_match");
            auto report = AttachSourceGeometry(prepared.result, image.width, image.height, detected.regions);
            prepared.result.uncoveredLines = std::move(report.uncoveredLines);
            matching.End("ok", {{"segments", report.segments},
                                {"adopted", report.adopted},
                                {"rows", report.matchedLines},
                                {"rejected_text", report.rejectedText},
                                {"rejected_space", report.rejectedSpace},
                                {"rejected_bounds", report.rejectedBounds}});
        }
        for (const RECT& line : detected.uncoveredLines)
            prepared.result.uncoveredLines.push_back(line);
        for (const auto& src : detected.regions)
            if (!src.text.empty() && Valid(src.rect))
                prepared.result.ocrSpans.push_back({src.text, src.rect, src.lines, src.lineHeight, src.obb});

        // Placement carries the source pixels that decided font size and color; recording it here
        // keeps the trace aligned with what the overlay actually received.
        TraceParsed(prepared.result);
        phaseChanged(TranslationPhase::Layout);
        DiagnosticSpan layout("layout");
        prepared.blocks = BuildOverlay(prepared.result, std::move(image), region, monitor, routed, true,
                                       precomputedCovers.entries.empty() ? nullptr : &precomputedCovers);
        size_t suppressed = 0;
        for (const auto& block : prepared.blocks)
            for (const auto& item : block.positioned)
                suppressed += item.suppressed;
        layout.End("ok", {{"suppressed", suppressed}});
        CheckStop(stop);
        prepared.totalMs = ElapsedMs(start);
        summarize(prepared);
        translation.End();
        return prepared;
    } catch (const Cancelled&) {
        translation.End("cancelled");
        throw;
    } catch (const AppError& error) {
        if (auto* active = ActiveTrace())
            active->Meta({{"error", {{"stage", error.stage}, {"message", error.what()}}}});
        translation.Fail(error);
        throw;
    } catch (...) {
        translation.End("error");
        throw;
    }
}
} // namespace sat
