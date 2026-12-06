#include "I18n.h"
#include <atomic>

namespace sat {
namespace {
std::atomic<UiLang> gUiLanguage{UiLang::ZhCn};
} // namespace

void SetUiLanguage(std::string_view code) noexcept {
    gUiLanguage.store(code == "en" ? UiLang::En : UiLang::ZhCn, std::memory_order_relaxed);
}
UiLang CurrentUiLanguage() noexcept {
    return gUiLanguage.load(std::memory_order_relaxed);
}
} // namespace sat
