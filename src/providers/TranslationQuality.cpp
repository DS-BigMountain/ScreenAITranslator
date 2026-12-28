#include "TranslationQuality.h"
#include "common/Platform.h"
#include "common/Diagnostics.h"
#include "providers/ContentTranslation.h"
#include <algorithm>
#include <cctype>
#include <cwctype>
#include <string_view>

namespace sat {
namespace {
struct ScriptCounts {
    size_t han{};
    size_t kana{};
    size_t hangul{};
    size_t latinAscii{};
    size_t latinExt{};
    size_t cyrillic{};
    size_t greek{};
    size_t arabic{};
    size_t hebrew{};
    size_t thai{};
    size_t devanagari{};
    size_t otherLetters{};
    bool hasDigit{};
    bool hasNonShiftJisHan{};
    bool hasNonSimplifiedHan{};
    bool hasNonTraditionalHan{};
    bool hasNonRussianCyrillic{};
    bool hasNonArabicScriptExt{};
    size_t totalLetters() const {
        return han + kana + hangul + latinAscii + latinExt + cyrillic + greek + arabic + hebrew + thai +
               devanagari + otherLetters;
    }
};

bool IsInGb2312(wchar_t ch) {
    char buf[4]{};
    BOOL usedDef = FALSE;
    const int n = WideCharToMultiByte(936, WC_NO_BEST_FIT_CHARS, &ch, 1, buf, sizeof(buf), nullptr, &usedDef);
    if (n != 2 || usedDef)
        return false;
    const auto b0 = static_cast<unsigned char>(buf[0]);
    const auto b1 = static_cast<unsigned char>(buf[1]);
    return b0 >= 0xB0 && b0 <= 0xF7 && b1 >= 0xA1 && b1 <= 0xFE;
}

bool IsInShiftJis(wchar_t ch) {
    char buf[4]{};
    BOOL usedDef = FALSE;
    const int n = WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, &ch, 1, buf, sizeof(buf), nullptr, &usedDef);
    return n > 0 && !usedDef;
}

bool DiffersUnderLcMap(wchar_t ch, const wchar_t* locale, DWORD flags) {
    wchar_t mapped[4]{};
    const int n = LCMapStringEx(locale, flags, &ch, 1, mapped, 4, nullptr, nullptr, 0);
    return n > 0 && (n != 1 || mapped[0] != ch);
}

bool IsStandaloneUrl(std::string_view raw) {
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())))
        raw.remove_prefix(1);
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())))
        raw.remove_suffix(1);
    if (raw.size() < 7)
        return false;
    auto startsCaseInsensitive = [&](std::string_view prefix) {
        if (raw.size() < prefix.size())
            return false;
        for (size_t i = 0; i < prefix.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(raw[i])) != prefix[i])
                return false;
        return true;
    };
    if (!startsCaseInsensitive("http://") && !startsCaseInsensitive("https://") &&
        !startsCaseInsensitive("ftp://") && !startsCaseInsensitive("www."))
        return false;
    for (unsigned char ch : raw) {
        if (ch <= 0x20 || ch >= 0x7F)
            return false;
    }
    return raw.find('.') != std::string_view::npos;
}

bool IsStandaloneHandle(std::string_view raw) {
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())))
        raw.remove_prefix(1);
    while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())))
        raw.remove_suffix(1);
    if (raw.size() < 2 || raw.front() != '@')
        return false;
    bool hasAlnum = false;
    for (size_t i = 1; i < raw.size(); ++i) {
        const auto ch = static_cast<unsigned char>(raw[i]);
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
            hasAlnum = true;
        } else if (ch != '_' && ch != '.' && ch != '-') {
            return false;
        }
    }
    return hasAlnum;
}

bool IsVerticalRegion(const TextRegion& region) {
    if (!region.lines.empty()) {
        size_t tall = 0;
        for (const RECT& line : region.lines) {
            if (Width(line) > 0 && Height(line) * 5 > Width(line) * 6)
                ++tall;
        }
        return tall * 2 >= region.lines.size();
    }
    return Width(region.rect) > 0 && Height(region.rect) * 5 > Width(region.rect) * 6;
}

ScriptCounts CountScripts(const std::wstring& w) {
    ScriptCounts c;
    for (size_t i = 0; i < w.size(); ++i) {
        char32_t cp = w[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size() && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            cp = 0x10000 + (((cp - 0xD800) << 10) | (w[i + 1] - 0xDC00));
            ++i;
        }
        if ((cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
            (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F)) {
            ++c.han;
            if (cp <= 0xFFFF) {
                const auto wch = static_cast<wchar_t>(cp);
                const bool inJis = IsInShiftJis(wch);
                if (!inJis)
                    c.hasNonShiftJisHan = true;
                if (DiffersUnderLcMap(wch, L"zh-CN", LCMAP_SIMPLIFIED_CHINESE) ||
                    (!IsInGb2312(wch) && inJis))
                    c.hasNonSimplifiedHan = true;
                if (DiffersUnderLcMap(wch, L"zh-TW", LCMAP_TRADITIONAL_CHINESE))
                    c.hasNonTraditionalHan = true;
            }
        } else if ((cp >= 0x3041 && cp <= 0x3096) || (cp >= 0x309D && cp <= 0x309F) ||
                   (cp >= 0x30A1 && cp <= 0x30FA) || (cp >= 0x30FC && cp <= 0x30FF) ||
                   (cp >= 0x31F0 && cp <= 0x31FF) || (cp >= 0xFF66 && cp <= 0xFF9F)) {
            ++c.kana;
        } else if ((cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3130 && cp <= 0x318F) ||
                   (cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0xA960 && cp <= 0xA97F) ||
                   (cp >= 0xD7B0 && cp <= 0xD7FF)) {
            ++c.hangul;
        } else if ((cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z') ||
                   (cp >= 0xFF21 && cp <= 0xFF3A) || (cp >= 0xFF41 && cp <= 0xFF5A)) {
            ++c.latinAscii;
        } else if (((cp >= 0x00C0 && cp <= 0x024F) && cp != 0x00D7 && cp != 0x00F7) ||
                   (cp >= 0x1E00 && cp <= 0x1EFF)) {
            ++c.latinExt;
        } else if ((cp >= 0x0400 && cp <= 0x052F) || (cp >= 0x2DE0 && cp <= 0x2DFF) ||
                   (cp >= 0xA640 && cp <= 0xA69F)) {
            ++c.cyrillic;
            // Ukrainian, Belarusian, Serbian, Kazakh, Mongolian letters absent from Russian alphabet.
            if (cp == 0x0404 || cp == 0x0454 || cp == 0x0406 || cp == 0x0456 || cp == 0x0407 ||
                cp == 0x0457 || cp == 0x0490 || cp == 0x0491 || cp == 0x040E || cp == 0x045E ||
                cp == 0x0402 || cp == 0x0452 || cp == 0x0408 || cp == 0x0458 || cp == 0x0409 ||
                cp == 0x0459 || cp == 0x040A || cp == 0x045A || cp == 0x040B || cp == 0x045B ||
                cp == 0x040F || cp == 0x045F || cp >= 0x0460)
                c.hasNonRussianCyrillic = true;
        } else if ((cp >= 0x0370 && cp <= 0x03FF) || (cp >= 0x1F00 && cp <= 0x1FFF)) {
            ++c.greek;
        } else if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
                   (cp >= 0x08A0 && cp <= 0x08FF) || (cp >= 0xFB50 && cp <= 0xFDFF) ||
                   (cp >= 0xFE70 && cp <= 0xFEFF)) {
            ++c.arabic;
            // Persian / Urdu specific letters (پ چ ژ گ ک ی ٹ ڈ ڑ ں ہ ے).
            if (cp == 0x067E || cp == 0x0686 || cp == 0x0698 || cp == 0x06AF || cp == 0x06A9 ||
                cp == 0x06CC || cp == 0x0679 || cp == 0x0688 || cp == 0x0691 || cp == 0x06BA ||
                cp == 0x06C1 || cp == 0x06D2)
                c.hasNonArabicScriptExt = true;
        } else if (cp >= 0x0590 && cp <= 0x05FF) {
            ++c.hebrew;
        } else if (cp >= 0x0E00 && cp <= 0x0E7F) {
            ++c.thai;
        } else if (cp >= 0x0900 && cp <= 0x097F) {
            ++c.devanagari;
        } else if ((cp >= U'0' && cp <= U'9') || (cp >= 0xFF10 && cp <= 0xFF19)) {
            c.hasDigit = true;
        } else if (cp <= 0xFFFF && std::iswalpha(static_cast<wint_t>(cp))) {
            ++c.otherLetters;
        }
    }
    return c;
}

bool HasCommonEnglishWord(std::string_view text) {
    constexpr std::string_view kCommon[]{
        "the",  "and",   "for",   "with",   "that",  "this",  "from",     "your",  "you",   "are",
        "not",  "have",  "will",  "can",    "file",  "error", "settings", "open",  "save",  "close",
        "edit", "view",  "help",  "search", "login", "sign",  "continue", "click", "press", "select",
        "what", "when",  "where", "which",  "about", "more",  "show",     "hide",  "new",   "all"};
    std::string word;
    auto check = [&] {
        const bool hit =
            word.size() >= 3 &&
            std::find(std::begin(kCommon), std::end(kCommon), word) != std::end(kCommon);
        word.clear();
        return hit;
    };
    for (unsigned char ch : text) {
        if (ch < 128 && std::isalpha(ch))
            word.push_back(static_cast<char>(std::tolower(ch)));
        else if (check())
            return true;
    }
    return check();
}

bool IsRepetitiveAsciiNoise(std::string_view text, const ScriptCounts& sc) {
    // Only filter pure ASCII-Latin gibberish dominated by a single long repeated character
    // (such as LED/ASCII-art OCR streaks like "SSSSSSS" or "55SSSSSSSSSSS"), while leaving
    // expressive exclamations/onomatopoeia (e.g. "NOOOOO", "AAAAH", "wwwww", "ZZZZZ") intact.
    if (sc.latinAscii < 5 || sc.totalLetters() != sc.latinAscii || HasCommonEnglishWord(text))
        return false;
    size_t counts[26]{};
    char prev = 0;
    size_t run = 0;
    size_t maxRun = 0;
    char maxRunChar = 0;
    for (unsigned char raw : text) {
        if (raw < 128 && std::isalpha(raw)) {
            const char lower = static_cast<char>(std::tolower(raw));
            ++counts[lower - 'a'];
            run = (lower == prev) ? (run + 1) : 1;
            prev = lower;
            if (run > maxRun) {
                maxRun = run;
                maxRunChar = lower;
            }
        } else {
            prev = 0;
            run = 0;
        }
    }
    if (!maxRunChar)
        return false;
    constexpr std::string_view kExpressive = "aeouwhmrz";
    if (kExpressive.find(maxRunChar) != std::string_view::npos)
        return false;
    const size_t minRun = (maxRunChar == 'i') ? 6 : 5;
    if (maxRun < minRun)
        return false;
    const size_t dominantCount = counts[maxRunChar - 'a'];
    return dominantCount * 10 >= sc.latinAscii * 7 ||
           (maxRun >= 7 && dominantCount * 100 >= sc.latinAscii * 65);
}

bool HasHan(const std::wstring& text) {
    return std::any_of(text.begin(), text.end(), [](wchar_t ch) { return ch >= 0x3400 && ch <= 0x9fff; });
}
bool LooksLikeEnglishProse(const std::string& text) {
    int words = 0, common = 0;
    std::string word;
    constexpr std::string_view vocabulary[]{"the",  "this",   "that",   "please",     "during",     "with",
                                            "from", "cannot", "failed", "connection", "terminated", "error",
                                            "not",  "found",  "your",   "will",       "is",         "are"};
    auto flush = [&] {
        if (word.size() >= 2) {
            ++words;
            common += std::find(std::begin(vocabulary), std::end(vocabulary), word) != std::end(vocabulary);
        }
        word.clear();
    };
    for (unsigned char ch : text) {
        if (ch < 128 && std::isalpha(ch))
            word += static_cast<char>(std::tolower(ch));
        else
            flush();
    }
    flush();
    return words >= 4 && common >= 1;
}
} // namespace

TranslationPartition PartitionRegionsForTranslation(const std::vector<TextRegion>& regions,
                                                    std::string_view targetLanguage, int ocrMode) {
    TranslationPartition part;
    part.toTranslate.reserve(regions.size());
    if (regions.empty())
        return part;

    std::vector<ScriptCounts> counts;
    counts.reserve(regions.size());
    size_t pageKana = 0, pageHangul = 0, pageLatinExt = 0;
    for (const auto& r : regions) {
        auto sc = CountScripts(Wide(r.text));
        pageKana += sc.kana;
        pageHangul += sc.hangul;
        pageLatinExt += sc.latinExt;
        counts.push_back(sc);
    }

    const bool pageHasJapanese = ocrMode == OcrJapanese || pageKana >= 2;
    const bool pageHasKorean = ocrMode == OcrKorean || pageHangul >= 2;
    const bool pageHasExtLatin = ocrMode == OcrLatin || pageLatinExt >= 2;
    const std::string_view target = targetLanguage.empty() ? std::string_view("zh-Hans") : targetLanguage;

    auto shouldSkip = [&](const TextRegion& region, const ScriptCounts& sc) -> bool {
        // 1. Language-neutral tokens (pure numbers, timestamps, punctuation, symbols, standalone URLs,
        //    social @handles, isolated single-letter ASCII icon OCR noise, and repetitive ASCII streaks).
        if (sc.totalLetters() == 0 || IsStandaloneUrl(region.text) || IsStandaloneHandle(region.text))
            return true;
        if (sc.totalLetters() == 1 && sc.latinAscii == 1 && !sc.hasDigit)
            return true;
        if (IsRepetitiveAsciiNoise(region.text, sc))
            return true;

        const bool onlyHan = sc.han > 0 && sc.totalLetters() == sc.han;
        if (target == "zh-Hans") {
            if (ocrMode != OcrLocalAuto && ocrMode != OcrChinese)
                return false;
            if (!onlyHan || sc.hasNonSimplifiedHan)
                return false;
            // On pages containing Japanese Kana, require unmistakable Simplified-Chinese-only Hanzi
            // (absent from Shift-JIS) so Japanese Kanji terms like 大丈夫 / 終了 are never skipped.
            if (pageHasJapanese) {
                if (!sc.hasNonShiftJisHan)
                    return false;
                if (IsVerticalRegion(region) && sc.han < 4)
                    return false;
            }
            if (pageHasKorean && !sc.hasNonShiftJisHan && sc.han < 4)
                return false;
            return true;
        }
        if (target == "zh-Hant") {
            if (ocrMode != OcrLocalAuto && ocrMode != OcrChinese)
                return false;
            if (!onlyHan || sc.hasNonTraditionalHan)
                return false;
            if (pageHasJapanese && (IsVerticalRegion(region) || sc.han < 4))
                return false;
            return true;
        }
        if (target == "ja") {
            if (ocrMode != OcrLocalAuto && ocrMode != OcrJapanese)
                return false;
            // Require explicit Kana and no Simplified-Chinese-only Hanzi.
            return sc.kana > 0 && sc.totalLetters() == (sc.kana + sc.han) && !sc.hasNonShiftJisHan;
        }
        if (target == "ko") {
            if (ocrMode != OcrLocalAuto && ocrMode != OcrKorean)
                return false;
            return sc.hangul > 0 && sc.totalLetters() == sc.hangul;
        }
        if (target == "en") {
            if (ocrMode != OcrLocalAuto && ocrMode != OcrEnglish)
                return false;
            if (sc.latinAscii == 0 || sc.totalLetters() != sc.latinAscii)
                return false;
            if (ocrMode == OcrEnglish)
                return true;
            return !pageHasExtLatin && HasCommonEnglishWord(region.text);
        }
        if (target == "ru") {
            if (ocrMode != OcrLocalAuto && ocrMode != OcrRussian)
                return false;
            return sc.cyrillic > 0 && sc.totalLetters() == sc.cyrillic && !sc.hasNonRussianCyrillic;
        }
        if (target == "th")
            return sc.thai > 0 && sc.totalLetters() == sc.thai;
        if (target == "el")
            return sc.greek > 0 && sc.totalLetters() == sc.greek;
        if (target == "he")
            return sc.hebrew > 0 && sc.totalLetters() == sc.hebrew;
        if (target == "hi")
            return sc.devanagari > 0 && sc.totalLetters() == sc.devanagari;
        if (target == "ar")
            return sc.arabic > 0 && sc.totalLetters() == sc.arabic && !sc.hasNonArabicScriptExt;
        return false;
    };

    for (size_t i = 0; i < regions.size(); ++i) {
        if (shouldSkip(regions[i], counts[i]))
            part.skipped.push_back(regions[i]);
        else
            part.toTranslate.push_back(regions[i]);
    }
    return part;
}

void FlagUntranslatedPassages(TranslationResult& result, std::string_view targetLanguage) {
    const bool chineseTarget =
        targetLanguage.empty() || targetLanguage == "zh-Hans" || targetLanguage == "zh-Hant";
    for (auto& segment : result.segments) {
        if (segment.untranslated || segment.skippedTargetLanguage || segment.original.empty())
            continue;
        // An empty answer leaves the source passage in place instead of blanking the surface.
        if (segment.translated.empty()) {
            segment.untranslated = true;
            ++result.untranslatedSegments;
            continue;
        }
        const auto original = Wide(segment.original), translated = Wide(segment.translated);
        const auto foreignScript = std::count_if(original.begin(), original.end(), [&](wchar_t ch) {
            if (targetLanguage == "ja" && ch >= 0x3040 && ch <= 0x30ff)
                return false;
            if (targetLanguage == "ko" && ch >= 0xac00 && ch <= 0xd7af)
                return false;
            return (ch >= 0x3040 && ch <= 0x30ff) || (ch >= 0xac00 && ch <= 0xd7af);
        });
        const bool unchangedForeign = foreignScript >= 4 && segment.original == segment.translated;
        const bool englishOnly = chineseTarget && !HasHan(translated) && LooksLikeEnglishProse(segment.original);
        if (unchangedForeign || englishOnly) {
            segment.untranslated = true;
            ++result.untranslatedSegments;
        }
    }
    DiagnosticEvent("translation_quality", {{"untranslated_segments", result.untranslatedSegments}});
}
namespace {
enum class TargetScript {
    Other,
    Han,
    Japanese,
    Hangul,
    Cyrillic,
    Arabic,
    Hebrew,
    Greek,
    Thai,
    Devanagari,
    Latin
};
TargetScript ClassifyTargetScript(std::string_view target) {
    if (target.empty() || target == "zh-Hans" || target == "zh-Hant" || target == "yue" || target == "wyw")
        return TargetScript::Han;
    if (target == "ja")
        return TargetScript::Japanese;
    if (target == "ko")
        return TargetScript::Hangul;
    if (target == "ru" || target == "uk" || target == "bg" || target == "be" || target == "mk")
        return TargetScript::Cyrillic;
    if (target == "ar" || target == "fa" || target == "ur")
        return TargetScript::Arabic;
    if (target == "he" || target == "yi")
        return TargetScript::Hebrew;
    if (target == "el")
        return TargetScript::Greek;
    if (target == "th")
        return TargetScript::Thai;
    if (target == "hi" || target == "mr" || target == "ne")
        return TargetScript::Devanagari;
    constexpr std::string_view kLatin[]{
        "en", "fr", "de", "es", "pt", "it", "nl", "pl", "tr", "vi", "id", "ms", "sv", "no", "da", "fi",
        "cs", "sk", "ro", "hu", "hr", "sl", "et", "lv", "lt", "ca", "gl", "eu", "ga", "cy", "is", "sq",
        "bs", "af", "sw", "tl", "ceb", "la", "eo", "lb", "mt", "haw", "yo", "ha", "uz", "az"};
    if (std::find(std::begin(kLatin), std::end(kLatin), target) != std::end(kLatin))
        return TargetScript::Latin;
    return TargetScript::Other;
}
size_t TargetScriptLetterCount(const ScriptCounts& sc, TargetScript family) {
    switch (family) {
    case TargetScript::Han:
        return sc.han;
    case TargetScript::Japanese:
        return sc.kana + sc.han;
    case TargetScript::Hangul:
        return sc.hangul;
    case TargetScript::Cyrillic:
        return sc.cyrillic;
    case TargetScript::Arabic:
        return sc.arabic;
    case TargetScript::Hebrew:
        return sc.hebrew;
    case TargetScript::Greek:
        return sc.greek;
    case TargetScript::Thai:
        return sc.thai;
    case TargetScript::Devanagari:
        return sc.devanagari;
    case TargetScript::Latin:
        return sc.latinAscii + sc.latinExt;
    case TargetScript::Other:
        return sc.otherLetters;
    }
    return 0;
}
} // namespace

bool HasWrongTargetLanguageOutput(const TranslationResult& result, std::string_view targetLanguage) {
    const TargetScript family = ClassifyTargetScript(targetLanguage);
    ScriptCounts total{};
    size_t nonCodeLetters = 0;
    size_t nonCodeTargetLetters = 0;
    for (const auto& segment : result.segments) {
        if (segment.skippedTargetLanguage || segment.untranslated || segment.translated.empty())
            continue;
        const auto sc = CountScripts(Wide(segment.translated));
        const size_t letters = sc.totalLetters();
        if (letters == 0)
            continue;
        total.han += sc.han;
        total.kana += sc.kana;
        total.hangul += sc.hangul;
        total.latinAscii += sc.latinAscii;
        total.latinExt += sc.latinExt;
        total.cyrillic += sc.cyrillic;
        total.greek += sc.greek;
        total.arabic += sc.arabic;
        total.hebrew += sc.hebrew;
        total.thai += sc.thai;
        total.devanagari += sc.devanagari;
        total.otherLetters += sc.otherLetters;
        total.hasNonShiftJisHan = total.hasNonShiftJisHan || sc.hasNonShiftJisHan;

        const size_t segTarget = TargetScriptLetterCount(sc, family);
        if (!IsStandaloneUrl(segment.translated) && !IsStandaloneHandle(segment.translated)) {
            nonCodeLetters += letters;
            nonCodeTargetLetters += segTarget;
        }
        // Per-segment check catches mixed-language batches (e.g. half Chinese, half Russian/Korean).
        if (letters >= 6) {
            if (family != TargetScript::Han && family != TargetScript::Japanese) {
                if ((sc.han + sc.kana >= 4 && segTarget == 0) ||
                    (sc.han >= 4 && sc.han * 3 >= letters))
                    return true;
            } else if (family == TargetScript::Japanese) {
                if (sc.han >= 8 && sc.kana == 0 && sc.hasNonShiftJisHan)
                    return true;
            } else if (family == TargetScript::Han) {
                if (sc.han == 0 &&
                    (sc.kana >= 4 || sc.hangul >= 4 || sc.cyrillic >= 8 || sc.arabic >= 6 || sc.thai >= 6))
                    return true;
            }
        }
    }
    const size_t totalLetters = total.totalLetters();
    if (totalLetters < 10 || nonCodeLetters < 10)
        return false;
    switch (family) {
    case TargetScript::Cyrillic:
    case TargetScript::Hangul:
    case TargetScript::Arabic:
    case TargetScript::Hebrew:
    case TargetScript::Greek:
    case TargetScript::Thai:
    case TargetScript::Devanagari:
        return nonCodeTargetLetters * 5 < nonCodeLetters;
    case TargetScript::Latin:
        return (total.han + total.kana + total.hangul + total.cyrillic + total.arabic + total.thai +
                total.devanagari) *
                   2 >=
               totalLetters;
    case TargetScript::Japanese:
        return total.kana == 0 &&
               (total.hasNonShiftJisHan ||
                (total.cyrillic + total.hangul + total.arabic + total.thai + total.devanagari) * 2 >=
                    totalLetters);
    case TargetScript::Han:
        return total.han * 5 < totalLetters &&
               (total.kana + total.hangul + total.cyrillic + total.arabic + total.thai + total.devanagari) *
                       2 >=
                   totalLetters;
    case TargetScript::Other:
        return (total.han + total.kana) >= 6 && (total.han + total.kana) * 2 >= totalLetters;
    }
    return false;
}
namespace {
bool IsSpecificLatinDisplayName(std::string_view display) {
    return display != "简体中文" && display != "繁体中文" && display != "日语" && display != "韩语" &&
           display != "俄语" && display != "乌克兰语" && display != "保加利亚语" &&
           display != "塞尔维亚语" && display != "白俄罗斯语" && display != "阿拉伯语" &&
           display != "波斯语" && display != "乌尔都语" && display != "希伯来语" && display != "泰语" &&
           display != "希腊语" && display != "印地语" && display != "泰米尔语" && display != "泰卢固语" &&
           display != "孟加拉语" && display != "马拉地语" && display != "旁遮普语" &&
           display != "古吉拉特语" && display != "卡纳达语" && display != "马拉雅拉姆语" &&
           display != "僧伽罗语" && display != "尼泊尔语" && display != "缅甸语" && display != "高棉语" &&
           display != "老挝语" && display != "格鲁吉亚语" && display != "亚美尼亚语" &&
           display != "意第绪语" && display != "阿姆哈拉语" && display != "哈萨克语" &&
           display != "吉尔吉斯语" && display != "蒙古语";
}
} // namespace
void PopulateDetectedLanguages(TranslationResult& result, const std::vector<TextRegion>& ocrRegions,
                               int ocrMode, std::string_view sourceHint) {
    result.detectedLanguages.clear();
    auto addName = [&](std::string name) {
        if (name.empty())
            return;
        if (std::find(result.detectedLanguages.begin(), result.detectedLanguages.end(), name) ==
            result.detectedLanguages.end())
            result.detectedLanguages.push_back(std::move(name));
    };
    auto addCodeList = [&](std::string_view raw) {
        size_t start = 0;
        while (start < raw.size()) {
            const size_t sep = raw.find_first_of(",;/|+", start);
            const auto part =
                sep == std::string_view::npos ? raw.substr(start) : raw.substr(start, sep - start);
            addName(LanguageDisplayName(part));
            if (sep == std::string_view::npos)
                break;
            start = sep + 1;
        }
    };
    addCodeList(result.language);
    auto appendScriptCodes = [&](const std::vector<std::string>& codes) {
        const bool alreadyHasLatin =
            std::any_of(result.detectedLanguages.begin(), result.detectedLanguages.end(),
                        [](const std::string& name) { return IsSpecificLatinDisplayName(name); });
        for (const auto& code : codes) {
            if (code == "en" && alreadyHasLatin)
                continue;
            addName(LanguageDisplayName(code));
        }
    };
    if (!ocrRegions.empty())
        appendScriptCodes(DetectScriptLanguages(ocrRegions, ocrMode, sourceHint));
    if (!result.segments.empty()) {
        std::vector<TextRegion> segmentRegions;
        segmentRegions.reserve(result.segments.size());
        for (const auto& seg : result.segments) {
            if (!seg.original.empty()) {
                TextRegion tr;
                tr.text = seg.original;
                segmentRegions.push_back(std::move(tr));
            }
        }
        if (!segmentRegions.empty())
            appendScriptCodes(DetectScriptLanguages(segmentRegions, ocrMode, sourceHint));
    }
    if ((result.language.empty() || result.language == "unknown") && !result.detectedLanguages.empty())
        result.language = result.detectedLanguages.front();
}
} // namespace sat
