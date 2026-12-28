// Included inside namespace sat, sharing the validated WinHTTP transport and parser.
namespace {
using NativeTransport =
    std::function<HttpResponse(const Settings&, const std::string&, const std::string&, Clock::time_point,
                               std::stop_token, const std::wstring&, const std::wstring&)>;
HttpResponse NativeHttp(const Settings& s, const std::string& key, const std::string& body,
                        Clock::time_point deadline, std::stop_token stop, const std::wstring& path,
                        const std::wstring& headers) {
    return SendHttpRequest(s, key, body, deadline, stop, L"POST", path.c_str(), headers);
}
std::wstring ServiceHeaders(ApiProtocol protocol, const Settings& s, const std::string& key) {
    ValidateApiKey(key);
    if (protocol == ApiProtocol::Gemini)
        return L"x-goog-api-key: " + Wide(key) + L"\r\n";
    if (protocol == ApiProtocol::Anthropic)
        return L"x-api-key: " + Wide(key) + L"\r\nanthropic-version: 2023-06-01\r\n";
    if (protocol == ApiProtocol::DeepL)
        return L"Authorization: DeepL-Auth-Key " + Wide(key) + L"\r\n";
    if (protocol == ApiProtocol::AzureTranslator) {
        if (!std::all_of(s.serviceRegion.begin(), s.serviceRegion.end(),
                         [](unsigned char c) { return std::isalnum(c) || c == '-'; }))
            throw AppError("settings", TrU8("Azure 区域格式无效", "Invalid Azure region format"));
        return L"Ocp-Apim-Subscription-Key: " + Wide(key) + L"\r\n" +
               (s.serviceRegion.empty()
                    ? std::wstring{}
                    : L"Ocp-Apim-Subscription-Region: " + Wide(s.serviceRegion) + L"\r\n");
    }
    return L"Authorization: Bearer " + Wide(key) + L"\r\n";
}
void RetryDelay(int seconds, Clock::time_point deadline, std::stop_token stop) {
    auto delay = std::chrono::seconds(std::max(1, seconds));
    if (Clock::now() + delay >= deadline)
        throw AppError("Requesting", TrU8("服务暂时繁忙，已达到本次请求时限", "Service is temporarily busy; request time limit reached"));
    std::mutex mutex;
    std::condition_variable_any cv;
    std::unique_lock lock(mutex);
    cv.wait_for(lock, stop, delay, [] { return false; });
    CheckStop(stop);
}
std::string ModelPath(const std::string& model) {
    auto name = model.starts_with("models/") ? model.substr(7) : model;
    if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_' || c == '.';
        }))
        throw AppError("settings", TrU8("原生 API 模型名格式无效", "Invalid native API model name format"));
    return name;
}
Json NativeLlmBody(ApiProtocol protocol, const std::string& image, const std::vector<ContextItem>& context,
                   const Settings& s, const std::vector<TextRegion>& regions,
                   const std::vector<int>& repairIds = {}, bool retryNonEmpty = false,
                   bool retryFormat = false, bool retryLanguage = false) {
    auto compatible = BuildRequest(image, context, s, false, regions, repairIds, retryNonEmpty, retryFormat,
                                   retryLanguage);
    auto system = compatible["messages"][0]["content"].get<std::string>();
    auto content = compatible["messages"][1]["content"];
    bool textOnly = content.is_string();
    std::string text = textOnly ? content.get<std::string>() : content[0]["text"].get<std::string>();
    if (protocol == ApiProtocol::Gemini) {
        Json parts = Json::array({{{"text", text}}});
        if (!textOnly)
            parts.push_back({{"inline_data", {{"mime_type", "image/jpeg"}, {"data", image}}}});
        Json config = {{"responseMimeType", "application/json"}};
        Json body = {{"system_instruction", {{"parts", Json::array({{{"text", system}}})}}},
                     {"contents", Json::array({{{"role", "user"}, {"parts", parts}}})},
                     {"generationConfig", config}};
        ConfigureNativeRequest(body, s, true);
        return body;
    }
    Json parts = Json::array();
    if (!textOnly)
        parts.push_back({{"type", "image"},
                         {"source", {{"type", "base64"}, {"media_type", "image/jpeg"}, {"data", image}}}});
    parts.push_back({{"type", "text"}, {"text", text}});
    Json body = {{"model", s.model},
                 {"max_tokens", 16384},
                 {"system", system},
                 {"messages", Json::array({{{"role", "user"}, {"content", parts}}})}};
    ConfigureNativeRequest(body, s, false);
    return body;
}
std::string NativeContent(ApiProtocol protocol, const Json& root) {
    try {
        if (protocol == ApiProtocol::Gemini) {
            const auto& candidate = root.at("candidates").at(0);
            if (candidate.value("finishReason", std::string("STOP")) != "STOP")
                throw AppError("Parsing", TrU8("模型响应未完整结束", "Model response did not finish cleanly"));
            std::string text;
            for (const auto& part : candidate.at("content").at("parts"))
                if (part.contains("text") && !part.value("thought", false))
                    text += part.at("text").get<std::string>();
            return text;
        }
        if (protocol == ApiProtocol::Anthropic) {
            if (root.value("stop_reason", std::string("end_turn")) != "end_turn")
                throw AppError("Parsing", TrU8("模型响应未完整结束", "Model response did not finish cleanly"));
            std::string text;
            for (const auto& part : root.at("content"))
                if (part.value("type", std::string{}) == "text")
                    text += part.at("text").get<std::string>();
            return text;
        }
        const auto& choice = root.at("choices").at(0);
        if (choice.value("finish_reason", std::string("stop")) != "stop")
            throw AppError("Parsing", TrU8("翻译响应未完整结束", "Translation response did not finish cleanly"));
        return choice.at("message").at("content").get<std::string>();
    } catch (const Json::exception&) {
        FormatError();
    }
}
class NativeProvider final : public ITranslationProvider {
    ApiProtocol protocol_;
    NativeTransport transport_;

public:
    explicit NativeProvider(ApiProtocol protocol, NativeTransport transport = NativeHttp)
        : protocol_(protocol), transport_(std::move(transport)) {}
    TranslationResult Translate(const std::string& image, const std::vector<ContextItem>& context,
                                const Settings& s, const std::string& key, std::stop_token stop) override {
        return TranslateLocated(image, context, s, key, stop, {});
    }
    TranslationResult TranslateLocated(const std::string& image, const std::vector<ContextItem>& context,
                                       const Settings& s, const std::string& key, std::stop_token stop,
                                       const std::vector<TextRegion>& regions) override {
        CheckStop(stop);
        if (s.translationMode == TranslationOcrText && (!image.empty() || !HasRecognizedText(regions)))
            throw AppError("Preprocessing", TrU8("OCR 文字翻译仅接收已识别文字，不接收图片", "OCR text translation accepts recognized text only, not images"));
        ValidateApiKey(key);
        const auto deadline = Clock::now() + std::chrono::seconds(std::clamp(s.timeoutSeconds, 1, 300));
        const auto headers = ServiceHeaders(protocol_, s, key);
        std::atomic<int> attempts{};
        auto post = [&](const Json& body, const std::wstring& path, std::stop_token token,
                        int* batchCalls = nullptr) {
            for (int retry = 0;; ++retry) {
                CheckStop(token);
                if (Clock::now() >= deadline)
                    throw AppError("Requesting", TrU8("请求超时", "Request timed out"));
                auto number = ++attempts;
                if (batchCalls)
                    ++(*batchCalls);
                DiagnosticSpan attempt(
                    "api_attempt", {{"attempt", number},
                                    {"provider", s.provider},
                                    {"model", s.model},
                                    {"remaining_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                                         deadline - Clock::now())
                                                         .count()}});
                auto serialized = body.dump();
                // Native protocols differ from the chat-completions shape, so the trace stores the
                // body as sent; the response lands in the shared transport sink.
                TraceRawRequest(body, image);
                HttpResponse response;
                try {
                    response = transport_(s, key, serialized, deadline, token, path, headers);
                    attempt.End("ok", {{"status", response.status},
                                       {"request_bytes", serialized.size()},
                                       {"response_bytes", response.body.size()}});
                } catch (const AppError& e) {
                    attempt.Fail(e);
                    throw;
                } catch (const Cancelled&) {
                    attempt.End("cancelled");
                    throw;
                }
                CheckStop(token);
                if (Clock::now() >= deadline)
                    throw AppError("Requesting", TrU8("请求超时", "Request timed out"));
                if (retry == 0 &&
                    (response.status == 429 || response.status == 502 || response.status == 503 ||
                     response.status == 504) &&
                    response.retryAfterSeconds <= 3) {
                    DiagnosticEvent("retry", {{"reason", "transient_http_error"},
                                              {"attempt", number},
                                              {"status", response.status}});
                    DiagnosticSpan delay("retry_delay");
                    RetryDelay(response.retryAfterSeconds, deadline, token);
                    delay.End();
                    continue;
                }
                if (response.status < 200 || response.status >= 300)
                    HttpError(response, !IsTextService(s.provider, s.model));
                try {
                    return Json::parse(response.body);
                } catch (const Json::exception&) {
                    FormatError();
                }
            }
        };
        if (protocol_ == ApiProtocol::Gemini || protocol_ == ApiProtocol::Anthropic) {
            const auto path = protocol_ == ApiProtocol::Gemini
                                  ? L"/models/" + Wide(ModelPath(s.model)) + L":generateContent"
                                  : L"/messages";
            auto runNativeSingle = [&](const std::vector<TextRegion>& batch, std::stop_token token,
                                       bool recordParsed, bool allowAllEmpty) -> TranslationResult {
                CoverageRepair coverage;
                int batchCalls = 0;
                bool retryNonEmpty = false;
                bool retryFormat = false;
                bool retryLanguage = false;
                for (int retry = 0;; ++retry) {
                    try {
                        auto body = NativeLlmBody(protocol_, image, context, s, batch, coverage.missing,
                                                  retryNonEmpty, retryFormat, retryLanguage);
                        auto result = ParseTranslation(
                            NativeContent(protocol_, post(body, path, token, &batchCalls)), batch,
                            s.translationMode == TranslationOcrText,
                            batch.empty() && s.translationMode == TranslationAiVision
                                ? UploadedImageCoordinates(image)
                                : VisionCoordinates{},
                            allowAllEmpty);
                        result = coverage.Accept(std::move(result), batch, s.translateAll);
                        if (!retryLanguage && !batch.empty() &&
                            HasWrongTargetLanguageOutput(result, s.screenTargetLanguage)) {
                            retryLanguage = true;
                            coverage = CoverageRepair{};
                            DiagnosticEvent(
                                "retry",
                                {{"reason", "wrong_target_language"},
                                 {"target_language", s.screenTargetLanguage},
                                 {"remaining_ms",
                                  std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                                      .count()}});
                            continue;
                        }
                        result.requestCount = batchCalls;
                        if (recordParsed)
                            TraceParsed(result);
                        return result;
                    } catch (const AppError& error) {
                        if (error.stage != "Parsing" || batch.empty() || retry >= 1)
                            throw;
                        const bool emptyRetry = IsEmptyTranslationError(error);
                        if (emptyRetry)
                            retryNonEmpty = true;
                        else if (coverage.missing.empty())
                            retryFormat = true;
                        DiagnosticEvent(
                            "retry",
                            {{"reason",
                              !coverage.missing.empty()
                                  ? "coverage_repair"
                                  : (emptyRetry ? "empty_translation" : "invalid_response")},
                             {"missing_ids", coverage.missing},
                             {"remaining_ms",
                              std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                                  .count()}});
                    }
                }
            };
            if (s.translationMode == TranslationOcrText && regions.size() > 8 && HasRecognizedText(regions)) {
                return TranslateLocatedChunked(
                    regions, stop,
                    [&](const std::vector<TextRegion>& chunk, std::stop_token token, bool chunked) {
                        return runNativeSingle(chunk, token, !chunked, chunked);
                    });
            }
            return runNativeSingle(regions, stop, true, false);
        }
        if (s.translationMode != TranslationOcrText || !HasRecognizedText(regions))
            throw AppError("Vision", TrU8("专用翻译服务仅用于 OCR 文字翻译模式", "Dedicated translation services only support OCR text translation mode"));
        TranslationResult result;
        result.language = "auto";
        result.segments.resize(regions.size());
        for (size_t i = 0; i < regions.size(); ++i) {
            const auto& r = regions[i];
            auto& segment = result.segments[i];
            segment.original = r.text;
            segment.sourceId = r.id;
            segment.sourcePixels = r.rect;
            segment.sourceLines = r.lines;
            segment.sourceLineHeight = r.lineHeight;
            segment.obb = r.obb;
            result.protectedRegions.push_back(r.rect);
        }
        const auto& targetLang = FindTextTarget(s.screenTargetLanguage);
        if (protocol_ == ApiProtocol::QwenMt) {
            const std::string qwenTarget =
                std::string_view(targetLang.id) == "zh-Hans" ? "Chinese" : targetLang.english;
            std::string qwenSource = "auto";
            if (IsLocalOcrLanguage(s.ocrMode) && s.ocrMode != OcrLocalAuto && s.ocrMode != OcrLatin) {
                const char* mappedId = TargetIdFromOcrMode(s.ocrMode);
                if (mappedId && mappedId[0]) {
                    try {
                        const auto& srcLang = FindTextTarget(mappedId);
                        qwenSource = std::string_view(srcLang.id) == "zh-Hans" ? "Chinese" : srcLang.english;
                    } catch (const AppError&) {
                    }
                }
            }
            // Qwen-MT accepts one plain source passage, not a fabricated JSON protocol.
            // Three bounded workers preserve source IDs and share one overall deadline.
            std::atomic<size_t> next{};
            std::stop_source cancellation;
            std::stop_callback external(stop, [&] { cancellation.request_stop(); });
            std::vector<std::future<void>> workers;
            auto diagnosticOperation = DiagnosticOperation();
            for (size_t worker = 0; worker < std::min<size_t>(3, regions.size()); ++worker)
                workers.push_back(std::async(std::launch::async, [&, diagnosticOperation, qwenTarget, qwenSource] {
                    DiagnosticContext context(diagnosticOperation);
                    try {
                        for (;;) {
                            auto i = next.fetch_add(1);
                            if (i >= regions.size())
                                return;
                            CheckStop(cancellation.get_token());
                            Json body = {
                                {"model", s.model},
                                {"messages", Json::array({{{"role", "user"}, {"content", regions[i].text}}})},
                                {"translation_options",
                                 {{"source_lang", qwenSource}, {"target_lang", qwenTarget}}}};
                            result.segments[i].translated =
                                ReadText(Json(NativeContent(protocol_, post(body, L"/chat/completions",
                                                                            cancellation.get_token()))),
                                         MaxText);
                        }
                    } catch (...) {
                        cancellation.request_stop();
                        throw;
                    }
                }));
            std::exception_ptr failure;
            for (auto& worker : workers) {
                try {
                    worker.get();
                } catch (const Cancelled&) {
                    if (!failure)
                        failure = std::current_exception();
                } catch (...) {
                    failure = std::current_exception();
                }
            }
            if (failure)
                std::rethrow_exception(failure);
        } else {
            if (protocol_ == ApiProtocol::DeepL && (!targetLang.deepL || !targetLang.deepL[0]))
                throw AppError("settings", TrU8("DeepL 暂不支持当前目标语言，请切换其他模型服务。", "DeepL does not support the selected target language; please switch to another service."));
            // Both translation APIs preserve array order. Limit batch size and bytes so
            // long screenshots stay within service limits without losing region mapping.
            std::wstring azurePath = L"/translate?api-version=3.0&to=" + Wide(targetLang.id);
            std::string deepLSource;
            if (IsLocalOcrLanguage(s.ocrMode) && s.ocrMode != OcrLocalAuto && s.ocrMode != OcrLatin) {
                const char* mappedId = TargetIdFromOcrMode(s.ocrMode);
                if (mappedId && mappedId[0]) {
                    try {
                        const auto& srcLang = FindTextTarget(mappedId);
                        if (protocol_ == ApiProtocol::AzureTranslator)
                            azurePath += L"&from=" + Wide(srcLang.id);
                        else if (protocol_ == ApiProtocol::DeepL && srcLang.deepL && srcLang.deepL[0]) {
                            std::string_view code = srcLang.deepL;
                            if (auto dash = code.find('-'); dash != std::string_view::npos)
                                code = code.substr(0, dash);
                            deepLSource = std::string(code);
                        }
                    } catch (const AppError&) {
                    }
                }
            }
            for (size_t begin = 0; begin < regions.size();) {
                size_t end = begin, bytes = 0;
                Json texts = Json::array();
                while (end < regions.size() && end - begin < 50 && bytes + regions[end].text.size() < 48000) {
                    bytes += regions[end].text.size();
                    texts.push_back(protocol_ == ApiProtocol::DeepL ? Json(regions[end].text)
                                                                    : Json{{"Text", regions[end].text}});
                    ++end;
                }
                if (end == begin)
                    throw AppError("Requesting", TrU8("单个文字区域超出翻译服务限制", "A single text region exceeds the translation service limit"));
                Json body =
                    protocol_ == ApiProtocol::DeepL
                        ? Json{{"text", texts},
                               {"target_lang", targetLang.deepL},
                               {"split_sentences", "nonewlines"}}
                        : texts;
                if (protocol_ == ApiProtocol::DeepL && !deepLSource.empty())
                    body["source_lang"] = deepLSource;
                if (protocol_ == ApiProtocol::DeepL && s.contextEnabled && !context.empty()) {
                    std::string previous;
                    for (const auto& item : context) {
                        if (previous.size() + item.original.size() > 16000)
                            break;
                        previous += item.original + '\n';
                    }
                    body["context"] = previous;
                }
                auto root = post(body,
                                 protocol_ == ApiProtocol::DeepL ? L"/translate" : azurePath,
                                 stop);
                try {
                    const auto& items = protocol_ == ApiProtocol::DeepL ? root.at("translations") : root;
                    if (!items.is_array() || items.size() != end - begin)
                        throw AppError("Parsing", TrU8("翻译服务返回的段落数量不完整", "Translation service returned an incomplete number of segments"));
                    for (size_t i = 0; i < items.size(); ++i)
                        result.segments[begin + i].translated = ReadText(
                            protocol_ == ApiProtocol::DeepL ? items[i].at("text")
                                                            : items[i].at("translations").at(0).at("text"),
                            MaxText);
                } catch (const Json::exception&) {
                    FormatError();
                }
                begin = end;
            }
        }
        CheckStop(stop);
        result.requestCount = attempts;
        TraceParsed(result);
        return result;
    }
};
} // namespace
