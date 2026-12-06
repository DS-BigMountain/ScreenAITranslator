#pragma once
#include "common/Types.h"
#include <string_view>
namespace sat {
enum class ApiProtocol { Compatible, DeepSeek, Gemini, Anthropic, DeepL, AzureTranslator, QwenMt };
struct ProviderPreset {
    const char* id;
    const wchar_t* name;
    const wchar_t* englishName;
    const wchar_t* url;
    const char* model;
    ApiProtocol protocol;
};
const std::vector<ProviderPreset>& ProviderPresets();
const ProviderPreset& Preset(std::string_view id);
std::wstring PresetDisplayName(const ProviderPreset& preset);
bool IsQwenMtModel(std::string_view model);
ApiProtocol EffectiveProtocol(std::string_view provider, std::string_view model);
bool IsTextService(std::string_view id, std::string_view model = {});
} // namespace sat
