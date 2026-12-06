#include "Catalog.h"
#include "common/I18n.h"
#include <algorithm>
#include <cctype>
namespace sat {
const std::vector<ProviderPreset>& ProviderPresets() {
    static const std::vector<ProviderPreset> values{
        {"deepseek", L"DeepSeek", L"DeepSeek", L"https://api.deepseek.com", "deepseek-flash",
         ApiProtocol::DeepSeek},
        {"openai-compatible", L"自定义 OpenAI Compatible", L"Custom OpenAI Compatible",
         L"https://api.openai.com/v1", "", ApiProtocol::Compatible},
        {"openai", L"OpenAI", L"OpenAI", L"https://api.openai.com/v1", "", ApiProtocol::Compatible},
        {"qwen", L"阿里云百炼 / 通义千问", L"Alibaba Cloud Bailian / Qwen",
         L"https://dashscope.aliyuncs.com/compatible-mode/v1", "", ApiProtocol::Compatible},
        {"doubao", L"火山方舟 / 豆包", L"Volcengine Ark / Doubao",
         L"https://ark.cn-beijing.volces.com/api/v3", "", ApiProtocol::Compatible},
        {"moonshot", L"Moonshot / Kimi", L"Moonshot / Kimi", L"https://api.moonshot.cn/v1", "",
         ApiProtocol::Compatible},
        {"zhipu", L"智谱 / GLM", L"Zhipu / GLM", L"https://open.bigmodel.cn/api/paas/v4", "",
         ApiProtocol::Compatible},
        {"siliconflow", L"硅基流动", L"SiliconFlow", L"https://api.siliconflow.cn/v1", "",
         ApiProtocol::Compatible},
        {"gemini", L"Google Gemini（原生 API）", L"Google Gemini (Native API)",
         L"https://generativelanguage.googleapis.com/v1beta", "", ApiProtocol::Gemini},
        {"anthropic", L"Anthropic Claude（原生 API）", L"Anthropic Claude (Native API)",
         L"https://api.anthropic.com/v1", "", ApiProtocol::Anthropic},
        {"deepl", L"DeepL 翻译", L"DeepL Translate", L"https://api-free.deepl.com/v2", "translate",
         ApiProtocol::DeepL},
        {"azure-translator", L"Microsoft Azure Translator", L"Microsoft Azure Translator",
         L"https://api.cognitive.microsofttranslator.com", "translate", ApiProtocol::AzureTranslator}};
    return values;
}
const ProviderPreset& Preset(std::string_view id) {
    const auto& values = ProviderPresets();
    auto found = std::find_if(values.begin(), values.end(), [&](const auto& p) { return id == p.id; });
    if (found == values.end())
        throw AppError("settings", TrU8("不支持的服务提供方", "Unsupported service provider"));
    return *found;
}
std::wstring PresetDisplayName(const ProviderPreset& preset) {
    return IsEnglishUi() ? preset.englishName : preset.name;
}
bool IsQwenMtModel(std::string_view model) {
    if (model.starts_with("models/"))
        model.remove_prefix(7);
    constexpr std::string_view prefix = "qwen-mt";
    if (model.size() < prefix.size())
        return false;
    for (size_t i = 0; i < prefix.size(); ++i)
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(model[i]))) != prefix[i])
            return false;
    return model.size() == prefix.size() || model[prefix.size()] == '-';
}
ApiProtocol EffectiveProtocol(std::string_view provider, std::string_view model) {
    const auto protocol = Preset(provider).protocol;
    if (protocol == ApiProtocol::Compatible && IsQwenMtModel(model))
        return ApiProtocol::QwenMt;
    return protocol;
}
bool IsTextService(std::string_view id, std::string_view model) {
    const auto p = EffectiveProtocol(id, model);
    return p == ApiProtocol::DeepL || p == ApiProtocol::AzureTranslator || p == ApiProtocol::QwenMt;
}
} // namespace sat
