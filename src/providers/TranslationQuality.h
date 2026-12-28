#pragma once
#include "capture/TextDetection.h"
#include "common/Types.h"
#include <string_view>
#include <vector>
namespace sat {
struct TranslationPartition {
    std::vector<TextRegion> toTranslate;
    std::vector<TextRegion> skipped;
};
// Partition OCR regions into passages that require translation vs passages already in the target
// language (or language-neutral numeric/symbol/URL tokens) that should keep original pixels untouched.
TranslationPartition PartitionRegionsForTranslation(const std::vector<TextRegion>& regions,
                                                    std::string_view targetLanguage, int ocrMode);
// Detect clear untranslated prose without treating identifiers or existing target-language text as failures.
void FlagUntranslatedPassages(TranslationResult& result, std::string_view targetLanguage = "zh-Hans");
// Detect responses whose translated passages clearly drifted into the wrong target language/script.
bool HasWrongTargetLanguageOutput(const TranslationResult& result, std::string_view targetLanguage);
// Merge model-reported source_language codes and detected script languages into unique display names.
void PopulateDetectedLanguages(TranslationResult& result, const std::vector<TextRegion>& ocrRegions,
                               int ocrMode, std::string_view sourceHint);
} // namespace sat
