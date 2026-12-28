#pragma once
#include "common/I18n.h"
namespace sat {
inline constexpr wchar_t AppNameZh[] = L"你给我翻译翻译什么叫翻译";
inline constexpr wchar_t AppNameEn[] = L"Define Translate";
inline constexpr wchar_t AppName[] = L"你给我翻译翻译什么叫翻译";
inline const wchar_t* AppDisplayName() noexcept {
    return Tr(AppNameZh, AppNameEn);
}
} // namespace sat
