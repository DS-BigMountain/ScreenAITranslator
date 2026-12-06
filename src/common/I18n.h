#pragma once
#include <string>
#include <string_view>

namespace sat {
enum class UiLang { ZhCn, En };
void SetUiLanguage(std::string_view code) noexcept;
UiLang CurrentUiLanguage() noexcept;
inline bool IsEnglishUi() noexcept {
    return CurrentUiLanguage() == UiLang::En;
}
inline const wchar_t* Tr(const wchar_t* zh, const wchar_t* en) noexcept {
    return IsEnglishUi() ? en : zh;
}
inline std::string TrU8(std::string_view zh, std::string_view en) {
    return std::string(IsEnglishUi() ? en : zh);
}
} // namespace sat
