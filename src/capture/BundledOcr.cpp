#include "BundledOcr.h"
#include "common/Diagnostics.h"
#include "common/TextMetrics.h"
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace sat {
namespace {
std::filesystem::path AppDirectory() {
    std::wstring path(32768, L'\0');
    const auto n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n >= path.size())
        throw AppError("ocr", "Cannot locate application directory");
    path.resize(n);
    return std::filesystem::path(path).parent_path();
}
// Preferred model first; the directory scan covers staged builds that ship one variant only.
struct ModelCandidate {
    const wchar_t* name;
    const char* variant;
};
struct ModelFile {
    std::filesystem::path path;
    const char* variant;
};
std::optional<ModelFile> FindModel(const std::filesystem::path& root,
                                   std::initializer_list<ModelCandidate> candidates) {
    std::error_code error;
    for (const auto& candidate : candidates) {
        const auto path = root / candidate.name;
        if (std::filesystem::is_regular_file(path, error))
            return ModelFile{path, candidate.variant};
    }
    return std::nullopt;
}
ModelFile PickModel(const std::filesystem::path& root, std::initializer_list<ModelCandidate> candidates) {
    if (auto found = FindModel(root, candidates))
        return *found;
    throw AppError("ocr", "Bundled OCR model unavailable");
}
std::initializer_list<ModelCandidate> RecognizerCandidates(int mode) {
    static constexpr std::initializer_list<ModelCandidate> kEnglish{
        {L"models/rec-en-server.onnx", "server"}, {L"models/rec-en.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kKorean{
        {L"models/rec-ko-server.onnx", "server"}, {L"models/rec-ko.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kJapanese{
        {L"models/rec-ja-server.onnx", "server"}, {L"models/rec-ja.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kLatin{
        {L"models/rec-latin.onnx", "mobile"},
        {L"models/rec-ja-server.onnx", "server"},
        {L"models/rec-en.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kRussian{{L"models/rec-ru.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kThai{{L"models/rec-th.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kArabic{{L"models/rec-ar.onnx", "mobile"}};
    static constexpr std::initializer_list<ModelCandidate> kGreek{
        {L"models/rec-el.onnx", "mobile"}, {L"models/rec-ja-server.onnx", "server"}};
    static constexpr std::initializer_list<ModelCandidate> kDevanagari{{L"models/rec-hi.onnx", "mobile"}};
    switch (mode) {
    case OcrEnglish:
        return kEnglish;
    case OcrKorean:
        return kKorean;
    case OcrChinese:
    case OcrJapanese:
        return kJapanese;
    case OcrLatin:
        return kLatin;
    case OcrRussian:
        return kRussian;
    case OcrThai:
        return kThai;
    case OcrArabic:
        return kArabic;
    case OcrGreek:
        return kGreek;
    case OcrDevanagari:
        return kDevanagari;
    default:
        throw AppError("ocr", "Invalid OCR mode");
    }
}
bool HasDedicatedRecognizer(const std::filesystem::path& root, int mode) {
    std::error_code error;
    const auto candidates = RecognizerCandidates(mode);
    if (candidates.size() == 0)
        return false;
    return std::filesystem::is_regular_file(root / candidates.begin()->name, error);
}
struct Model {
    Ort::Session session{nullptr};
    std::string input, output;
    std::vector<std::string> alphabet;
    // Declared input geometry. A zero entry marks a dynamic axis.
    std::array<int64_t, 4> inputShape{};
    Model(Ort::Env& env, Ort::SessionOptions& options, const std::filesystem::path& path, bool recognition,
          const std::filesystem::path& dictPath = {})
        : session(env, path.c_str(), options) {
        Ort::AllocatorWithDefaultOptions allocator;
        input = session.GetInputNameAllocated(0, allocator).get();
        output = session.GetOutputNameAllocated(0, allocator).get();
        const auto shape = session.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();
        for (size_t i = 0; i < shape.size() && i < inputShape.size(); ++i)
            inputShape[i] = shape[i];
        if (recognition) {
            // Paddle exports carry the dictionary as metadata; the manga conversion ships it beside
            // the weights instead, so both sources feed the same alphabet layout.
            auto embedded =
                session.GetModelMetadata().LookupCustomMetadataMapAllocated("character", allocator);
            std::string external;
            if (!embedded && !dictPath.empty()) {
                std::ifstream file(dictPath, std::ios::binary);
                if (!file)
                    throw AppError("ocr", "Recognition dictionary unavailable");
                external.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            }
            if (!embedded && external.empty())
                throw AppError("ocr", "Missing recognition dictionary");
            alphabet.push_back("");
            std::istringstream stream(embedded ? std::string(embedded.get()) : external);
            std::string line;
            while (std::getline(stream, line)) {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                alphabet.push_back(line);
            }
            alphabet.push_back(" ");
        }
    }
    // Recognition height follows the exported graph; the PP-OCRv5 and PP-OCRv6
    // RapidOCR conversions both declare 48. A pinned width disables the aspect-ratio path.
    int InputHeight(int fallback) const { return inputShape[2] > 0 ? int(inputShape[2]) : fallback; }
    int InputWidth() const { return inputShape[3] > 0 ? int(inputShape[3]) : 0; }
    bool SupportsBatch() const { return inputShape[0] <= 0; }
    Ort::Value RunBatch(std::vector<float>& pixels, int batch, int width, int height,
                        Ort::RunOptions& options) {
        std::array<int64_t, 4> shape{batch, 3, height, width};
        auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        auto tensor =
            Ort::Value::CreateTensor<float>(memory, pixels.data(), pixels.size(), shape.data(), shape.size());
        const char* ins[]{input.c_str()};
        const char* outs[]{output.c_str()};
        auto values = session.Run(options, ins, &tensor, 1, outs, 1);
        return std::move(values[0]);
    }
    Ort::Value Run(std::vector<float>& pixels, int width, int height, Ort::RunOptions& options) {
        return RunBatch(pixels, 1, width, height, options);
    }
};
struct Engine {
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::SessionOptions> options;
    std::unique_ptr<Model> detector, primaryRecognizer, auxRecognizer, classifier;
    int primaryRecognizerMode{-1}, auxRecognizerMode{-1}, recognizerMode{-1};
    std::string detectorVariant, primaryRecognizerVariant, auxRecognizerVariant, recognizerVariant;
    // Text-line orientation accepts its exported shape; RapidOCR conversions use 80x160
    // while older PaddleOCR classifiers export 48x192.
    int orientationHeight{80}, orientationWidth{160};
    bool orientationShapeKnown{false}, orientationChecked{false};
    explicit Engine(bool loadDetector = true) {
        const auto root = AppDirectory();
        // Retain one DLL reference for ORT's process-wide callbacks, not one per capture.
        static const HMODULE module =
            LoadLibraryExW((root / L"onnxruntime.dll").c_str(), nullptr,
                           LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            throw AppError("ocr", "Bundled OCR runtime unavailable");
        auto getApi =
            reinterpret_cast<const OrtApiBase*(ORT_API_CALL*)()>(GetProcAddress(module, "OrtGetApiBase"));
        const auto api = getApi ? getApi()->GetApi(ORT_API_VERSION) : nullptr;
        if (!api)
            throw AppError("ocr", "Bundled OCR runtime incompatible");
        Ort::InitApi(api);
        env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_ERROR, "DefineTranslate");
        options = std::make_unique<Ort::SessionOptions>();
        const int intraThreads =
            std::clamp(int(std::thread::hardware_concurrency() / 2), 4, 8);
        options->SetIntraOpNumThreads(intraThreads);
        options->SetInterOpNumThreads(1);
        options->SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        // Dynamic screenshot sizes otherwise grow a per-session arena to the largest
        // inference and keep those pages committed after every translation.
        options->DisableMemPattern();
        options->DisableCpuMemArena();
        if (loadDetector) {
            auto picked =
                PickModel(root, {{L"models/det-server.onnx", "server"}, {L"models/det.onnx", "mobile"}});
            detectorVariant = picked.variant;
            DiagnosticEvent("ocr_detector_selected", {{"model", detectorVariant}});
            detector = std::make_unique<Model>(*env, *options, picked.path, false);
        }
    }
    bool HasRecognizer(int mode) const {
        return (primaryRecognizer && primaryRecognizerMode == mode) ||
               (auxRecognizer && auxRecognizerMode == mode);
    }
    Model& Recognizer(int mode) {
        // Retain the primary recognizer alongside one auxiliary probe slot for the lifetime
        // of this request so language probing never evicts and reloads the primary model.
        options->EnableCpuMemArena();
        if (primaryRecognizer && primaryRecognizerMode == mode) {
            recognizerMode = mode;
            recognizerVariant = primaryRecognizerVariant;
            return *primaryRecognizer;
        }
        if (auxRecognizer && auxRecognizerMode == mode) {
            recognizerMode = mode;
            recognizerVariant = auxRecognizerVariant;
            return *auxRecognizer;
        }
        const auto root = AppDirectory();
        const ModelFile picked = PickModel(root, RecognizerCandidates(mode));
        auto loaded = std::make_unique<Model>(*env, *options, picked.path, true);
        DiagnosticEvent("ocr_recognizer_selected", {{"model", picked.variant}, {"ocr_mode", mode}});
        recognizerMode = mode;
        recognizerVariant = picked.variant;
        if (!primaryRecognizer) {
            primaryRecognizer = std::move(loaded);
            primaryRecognizerMode = mode;
            primaryRecognizerVariant = picked.variant;
            return *primaryRecognizer;
        }
        auxRecognizer.reset();
        auxRecognizer = std::move(loaded);
        auxRecognizerMode = mode;
        auxRecognizerVariant = picked.variant;
        return *auxRecognizer;
    }
    // Missing or unusable orientation weights degrade to horizontal-only recognition.
    Model* Classifier() {
        if (!orientationChecked) {
            orientationChecked = true;
            std::error_code error;
            const auto path = AppDirectory() / L"models/cls.onnx";
            if (std::filesystem::is_regular_file(path, error)) {
                try {
                    options->EnableCpuMemArena();
                    auto model = std::make_unique<Model>(*env, *options, path, false);
                    orientationHeight = model->inputShape[2] > 0 ? int(model->inputShape[2]) : 80;
                    orientationWidth = model->inputShape[3] > 0 ? int(model->inputShape[3]) : 160;
                    orientationShapeKnown = model->inputShape[2] > 0 && model->inputShape[3] > 0;
                    classifier = std::move(model);
                    DiagnosticEvent("ocr_classifier_selected", {{"model", "textline-ori"}});
                } catch (const std::exception&) {
                    DiagnosticEvent("ocr_fallback", {{"reason", "classifier_load_failed"}});
                }
            }
        }
        return classifier.get();
    }
    // Manga pipeline: a dedicated tiny detector plus a recognizer trained on vertical columns. Both
    // load lazily, and a missing set of weights degrades to the general engine instead of failing.
    std::unique_ptr<Model> mangaDetector, mangaRecognizer;
    bool mangaChecked{false};
    void LoadManga() {
        if (mangaChecked)
            return;
        mangaChecked = true;
        std::error_code error;
        const auto root = AppDirectory();
        const auto detectorPath = root / L"models/manga_det.onnx";
        const auto recognizerPath = root / L"models/manga_rec.onnx";
        const auto dictPath = root / L"models/ppocrv6_dict.txt";
        if (!std::filesystem::is_regular_file(detectorPath, error) ||
            !std::filesystem::is_regular_file(recognizerPath, error) ||
            !std::filesystem::is_regular_file(dictPath, error)) {
            DiagnosticEvent("ocr_fallback", {{"reason", "manga_models_missing"}});
            return;
        }
        try {
            options->EnableCpuMemArena();
            mangaDetector = std::make_unique<Model>(*env, *options, detectorPath, false);
            mangaRecognizer = std::make_unique<Model>(*env, *options, recognizerPath, true, dictPath);
            DiagnosticEvent("ocr_manga_selected",
                            {{"detector", "manga_det"}, {"recognizer", "manga_rec"}});
        } catch (const std::exception&) {
            mangaDetector.reset();
            mangaRecognizer.reset();
            DiagnosticEvent("ocr_fallback", {{"reason", "manga_load_failed"}});
        }
    }
    Model* MangaDetector() {
        LoadManga();
        return mangaDetector.get();
    }
    Model* MangaRecognizer() {
        LoadManga();
        return mangaRecognizer.get();
    }
};
// Bilinear BGR input follows the model's Paddle/RapidOCR preprocessing convention.
// rotate180 samples the crop upside down so a 180-degree line reaches the recognizer upright.
// vertical samples a column of upright characters: each character block keeps its own orientation
// and the blocks run left to right, which is the line the recognizer was trained on.
std::vector<float> Tensor(const Image& image, RECT crop, int width, int height, int contentWidth,
                          bool detection, bool rotate180 = false, bool vertical = false,
                          bool quarter = false, int blocks = 0, bool turnLeft = false) {
    std::vector<float> result(size_t(width) * height * 3, 0.f);
    constexpr float mean[]{.485f, .456f, .406f}, stddev[]{.229f, .224f, .225f};
    // A column carries upright characters stacked vertically. The block count is what turns the
    // column into a readable line, and a wrong count shifts every following character.
    const int chars = vertical
                          ? std::max(1, blocks > 0 ? blocks
                                                   : int(std::lround(double(Height(crop)) /
                                                                     std::max(1, Width(crop)))))
                          : 1;
    const double charSpan = double(Height(crop)) / chars;
    const double unitSpan = double(contentWidth) / chars;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < contentWidth; ++x) {
            float py, px;
            if (turnLeft) {
                // Counter-clockwise quarter turn: the crop's top-right corner becomes the target's
                // top-left, so a column read top to bottom arrives left to right.
                px = crop.right - 1 - (y + .5f) * Width(crop) / height;
                py = crop.top + (x + .5f) * Height(crop) / contentWidth - .5f;
            } else if (quarter) {
                // A line rotated a quarter: the target row axis follows the crop column axis.
                const float along = (x + .5f) * Height(crop) / contentWidth - .5f;
                px = crop.left + (y + .5f) * Width(crop) / height - .5f;
                py = float(crop.bottom - 1) - along;
            } else if (vertical) {
                const int block = std::min(chars - 1, int(x / unitSpan));
                const double within = (x - block * unitSpan) / unitSpan;
                px = crop.left + float(within) * Width(crop) - .5f;
                py = crop.top + float(block * charSpan) + (y + .5f) * float(charSpan) / height - .5f;
            } else {
                py = crop.top + (y + .5f) * Height(crop) / height - .5f;
                px = crop.left + (x + .5f) * Width(crop) / contentWidth - .5f;
            }
            py = std::clamp(py, float(crop.top), float(crop.bottom - 1));
            px = std::clamp(px, float(crop.left), float(crop.right - 1));
            float py2 = rotate180 ? float(crop.bottom - 1) - py : py;
            float px2 = rotate180 ? float(crop.right - 1) - px : px;
            int y0 = int(py2), y1 = std::min(y0 + 1, int(crop.bottom - 1));
            float fy = py2 - y0;
            int x0 = int(px2), x1 = std::min(x0 + 1, int(crop.right - 1));
            float fx = px2 - x0;
            for (int c = 0; c < 3; ++c) {
                auto sample = [&](int sampleX, int sampleY) {
                    return float(image.bgra[(size_t(sampleY) * image.width + sampleX) * 4 + c]);
                };
                float pixel = ((sample(x0, y0) * (1 - fx) + sample(x1, y0) * fx) * (1 - fy) +
                               (sample(x0, y1) * (1 - fx) + sample(x1, y1) * fx) * fy) /
                              255.f;
                result[(size_t(c) * height + y) * width + x] =
                    detection ? (pixel - mean[c]) / stddev[c] : pixel * 2 - 1;
            }
        }
    }
    return result;
}
std::vector<float> OrientedTensor(const Image& image, const OrientedBox& obb, int width, int height,
                                  int contentWidth, bool turnLeft = false) {
    std::vector<float> result(size_t(width) * height * 3, 0.f);
    constexpr double kPi = 3.14159265358979323846;
    const float rad = float(double(obb.angleDeg) * kPi / 180.0);
    const float cosA = std::cos(rad), sinA = std::sin(rad);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < contentWidth; ++x) {
            float lx{}, ly{};
            if (turnLeft) {
                lx = obb.width * .5f - (y + .5f) * obb.width / float(height);
                ly = -obb.height * .5f + (x + .5f) * obb.height / float(contentWidth);
            } else {
                lx = -obb.width * .5f + (x + .5f) * obb.width / float(contentWidth);
                ly = -obb.height * .5f + (y + .5f) * obb.height / float(height);
            }
            const float px = std::clamp(obb.centerX + lx * cosA - ly * sinA, 0.f, float(image.width - 1));
            const float py = std::clamp(obb.centerY + lx * sinA + ly * cosA, 0.f, float(image.height - 1));
            const int y0 = int(py), y1 = std::min(y0 + 1, image.height - 1);
            const float fy = py - y0;
            const int x0 = int(px), x1 = std::min(x0 + 1, image.width - 1);
            const float fx = px - x0;
            for (int c = 0; c < 3; ++c) {
                auto sample = [&](int sampleX, int sampleY) {
                    return float(image.bgra[(size_t(sampleY) * image.width + sampleX) * 4 + c]);
                };
                const float pixel = ((sample(x0, y0) * (1 - fx) + sample(x1, y0) * fx) * (1 - fy) +
                                     (sample(x0, y1) * (1 - fx) + sample(x1, y1) * fx) * fy) /
                                    255.f;
                result[(size_t(c) * height + y) * width + x] = pixel * 2 - 1;
            }
        }
    }
    return result;
}
constexpr size_t kMaxDetectedBoxes = 2048;
// DB post-processing parameters. The general detector keeps its original bias toward strict
// contours; the manga detector pairs a low binarisation threshold with a soft average score and a
// smaller expansion, which is what keeps thin vertical strokes and kana apart on artwork.
struct DbParams {
    float threshold{.3f};
    float minAverage{.48f};
    float unclip{1.6f};
    size_t minPixels{4};
};
struct DetectedBox {
    RECT rect{};
    OrientedBox obb{};
};
std::vector<DetectedBox> BoxesWithObb(const Ort::Value& output, const Image& image, DbParams params = {}) {
    auto shape = output.GetTensorTypeAndShapeInfo().GetShape();
    if (shape.size() != 4 || shape[0] != 1 || shape[1] != 1 || shape[2] <= 0 || shape[3] <= 0 ||
        shape[2] * shape[3] > 4096 * 4096)
        throw AppError("ocr", "Invalid detector output");
    int h = int(shape[2]), w = int(shape[3]);
    const float* map = output.GetTensorData<float>();
    std::vector<unsigned char> seen(size_t(w) * h);
    std::vector<int> pending;
    struct BoxCandidate {
        RECT rect{};
        RECT rawRect{};
        OrientedBox obb{};
        double avgScore{};
        int64_t area{};
    };
    std::vector<BoxCandidate> candidates;
    const double sx = double(image.width) / double(w);
    const double sy = double(image.height) / double(h);
    constexpr double kPi = 3.14159265358979323846;
    for (int p = 0; p < w * h; ++p) {
        if (seen[p] || !(map[p] >= params.threshold))
            continue;
        pending.clear();
        pending.push_back(p);
        seen[p] = 1;
        int l = p % w, r = l, t = p / w, b = t;
        double score = 0;
        for (size_t i = 0; i < pending.size(); ++i) {
            int at = pending[i], x = at % w, y = at / w;
            l = std::min(l, x);
            r = std::max(r, x);
            t = std::min(t, y);
            b = std::max(b, y);
            score += map[at];
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || nx >= w || ny < 0 || ny >= h)
                        continue;
                    int next = ny * w + nx;
                    if (!seen[next] && map[next] >= params.threshold) {
                        seen[next] = 1;
                        pending.push_back(next);
                    }
                }
        }
        if (pending.size() < params.minPixels || b - t < 2 || r - l < 2)
            continue;
        const double avgScore = score / double(pending.size());
        if (!(avgScore >= params.minAverage) || !std::isfinite(avgScore))
            continue;
        // Tightly spaced vertical manga columns with touching white outlines can fuse into a single
        // wide low-threshold DB blob. Re-threshold the blob's interior probability map to recover the
        // individual vertical columns before recognition.
        if (params.threshold <= .20f && pending.size() >= 36) {
            const double rawImgW = double(r - l + 1) * sx;
            const double rawImgH = double(b - t + 1) * sy;
            if (rawImgW >= rawImgH * 0.72 && rawImgW >= 28.0 && rawImgH >= 28.0) {
                const int bwMap = r - l + 1;
                const int bhMap = b - t + 1;
                std::vector<unsigned char> inParent(size_t(bwMap) * size_t(bhMap), 0);
                for (int idx : pending)
                    inParent[size_t(idx / w - t) * size_t(bwMap) + size_t(idx % w - l)] = 1;
                struct SubComp {
                    int sl{}, sr{}, st{}, sb{};
                    size_t count{};
                    double scoreSum{};
                };
                std::vector<SubComp> bestSubs;
                for (float subT : {0.42f, 0.52f, 0.62f, 0.72f, 0.80f}) {
                    std::vector<unsigned char> subSeen(size_t(bwMap) * size_t(bhMap), 0);
                    std::vector<SubComp> subs;
                    std::vector<int> q;
                    for (int ly = 0; ly < bhMap; ++ly) {
                        for (int lx = 0; lx < bwMap; ++lx) {
                            const size_t li = size_t(ly) * size_t(bwMap) + size_t(lx);
                            if (!inParent[li] || subSeen[li])
                                continue;
                            const int gi = (t + ly) * w + (l + lx);
                            if (!(map[gi] >= subT))
                                continue;
                            q.clear();
                            q.push_back(int(li));
                            subSeen[li] = 1;
                            SubComp sc{lx, lx, ly, ly, 0, 0.0};
                            for (size_t qi = 0; qi < q.size(); ++qi) {
                                const int cur = q[qi];
                                const int cx = cur % bwMap, cy = cur / bwMap;
                                sc.sl = std::min(sc.sl, cx);
                                sc.sr = std::max(sc.sr, cx);
                                sc.st = std::min(sc.st, cy);
                                sc.sb = std::max(sc.sb, cy);
                                sc.scoreSum += map[(t + cy) * w + (l + cx)];
                                ++sc.count;
                                for (int dy = -1; dy <= 1; ++dy) {
                                    for (int dx = -1; dx <= 1; ++dx) {
                                        const int nx = cx + dx, ny = cy + dy;
                                        if (nx < 0 || nx >= bwMap || ny < 0 || ny >= bhMap)
                                            continue;
                                        const size_t ni = size_t(ny) * size_t(bwMap) + size_t(nx);
                                        if (!inParent[ni] || subSeen[ni])
                                            continue;
                                        if (map[(t + ny) * w + (l + nx)] >= subT) {
                                            subSeen[ni] = 1;
                                            q.push_back(int(ni));
                                        }
                                    }
                                }
                            }
                            if (sc.count >= 4 && sc.sb - sc.st >= 1 && sc.sr - sc.sl >= 1)
                                subs.push_back(sc);
                        }
                    }
                    if (subs.size() < 2)
                        continue;
                    // Coalesce vertically stacked fragments belonging to the same X column so a
                    // character gap inside one vertical column never aborts column separation.
                    for (bool merged = true; merged;) {
                        merged = false;
                        for (size_t ai = 0; ai < subs.size() && !merged; ++ai) {
                            for (size_t bi = ai + 1; bi < subs.size(); ++bi) {
                                const int ovX =
                                    std::min(subs[ai].sr, subs[bi].sr) - std::max(subs[ai].sl, subs[bi].sl) + 1;
                                const int minW =
                                    std::min(subs[ai].sr - subs[ai].sl + 1, subs[bi].sr - subs[bi].sl + 1);
                                const int ovY =
                                    std::min(subs[ai].sb, subs[bi].sb) - std::max(subs[ai].st, subs[bi].st) + 1;
                                const int minH =
                                    std::min(subs[ai].sb - subs[ai].st + 1, subs[bi].sb - subs[bi].st + 1);
                                if (minW > 0 && ovX * 10 >= minW * 5 && ovY * 10 < minH * 5) {
                                    subs[ai].sl = std::min(subs[ai].sl, subs[bi].sl);
                                    subs[ai].sr = std::max(subs[ai].sr, subs[bi].sr);
                                    subs[ai].st = std::min(subs[ai].st, subs[bi].st);
                                    subs[ai].sb = std::max(subs[ai].sb, subs[bi].sb);
                                    subs[ai].count += subs[bi].count;
                                    subs[ai].scoreSum += subs[bi].scoreSum;
                                    subs.erase(subs.begin() + bi);
                                    merged = true;
                                    break;
                                }
                            }
                        }
                    }
                    size_t maxCnt = 0;
                    for (const auto& sc : subs)
                        maxCnt = std::max(maxCnt, sc.count);
                    std::erase_if(subs, [&](const SubComp& sc) {
                        return sc.count * 20 < maxCnt || sc.sb - sc.st + 1 < std::max(3, bhMap / 4);
                    });
                    if (subs.size() < 2)
                        continue;
                    std::sort(subs.begin(), subs.end(),
                              [](const SubComp& a, const SubComp& b) { return (a.sl + a.sr) < (b.sl + b.sr); });
                    size_t tallCnt = 0;
                    bool separated = true;
                    bool anyStillWide = false;
                    int covMinX = bwMap, covMaxX = 0, covMinY = bhMap, covMaxY = 0;
                    for (size_t si = 0; si < subs.size(); ++si) {
                        const auto& sc = subs[si];
                        const double sw = double(sc.sr - sc.sl + 1) * sx;
                        const double sh = double(sc.sb - sc.st + 1) * sy;
                        if (sh > sw * 1.15)
                            ++tallCnt;
                        if (sw > sh * 0.72)
                            anyStillWide = true;
                        covMinX = std::min(covMinX, sc.sl);
                        covMaxX = std::max(covMaxX, sc.sr);
                        covMinY = std::min(covMinY, sc.st);
                        covMaxY = std::max(covMaxY, sc.sb);
                        if (si > 0) {
                            const auto& prev = subs[si - 1];
                            const int ovX = std::min(prev.sr, sc.sr) - std::max(prev.sl, sc.sl) + 1;
                            const int minW = std::min(prev.sr - prev.sl + 1, sc.sr - sc.sl + 1);
                            if (ovX > 0 && ovX * 10 > minW * 4)
                                separated = false;
                        }
                    }
                    if (separated && tallCnt >= 2 && tallCnt * 2 >= subs.size() &&
                        (covMaxX - covMinX + 1) * 10 >= bwMap * 5 &&
                        (covMaxY - covMinY + 1) * 10 >= bhMap * 5) {
                        if (subs.size() > bestSubs.size())
                            bestSubs = std::move(subs);
                        if (!anyStillWide)
                            break;
                    }
                }
                // Fallback for tightly packed vertical columns whose DB map stays high across
                // inter-column bridges: locate clear valleys in the smoothed column-mean profile.
                if (bestSubs.size() < 2 && bwMap >= 18 && bhMap >= 16) {
                    std::vector<float> colProf(size_t(bwMap), 0.f);
                    for (int lx = 0; lx < bwMap; ++lx) {
                        float sum = 0.f;
                        int cnt = 0;
                        for (int ly = 0; ly < bhMap; ++ly) {
                            if (inParent[size_t(ly) * size_t(bwMap) + size_t(lx)]) {
                                sum += map[(t + ly) * w + (l + lx)];
                                ++cnt;
                            }
                        }
                        colProf[size_t(lx)] = cnt > 0 ? sum / float(bhMap) : 0.f;
                    }
                    std::vector<float> sm(size_t(bwMap), 0.f);
                    for (int lx = 0; lx < bwMap; ++lx) {
                        const float pL = colProf[size_t(std::max(0, lx - 1))];
                        const float pM = colProf[size_t(lx)];
                        const float pR = colProf[size_t(std::min(bwMap - 1, lx + 1))];
                        sm[size_t(lx)] = (pL + 2.f * pM + pR) * .25f;
                    }
                    const int minColSpan = std::max(4, int(std::lround(10.0 / std::max(0.5, sx))));
                    std::vector<int> cuts;
                    cuts.push_back(0);
                    for (int lx = minColSpan; lx + minColSpan < bwMap; ++lx) {
                        if (sm[size_t(lx)] > sm[size_t(lx - 1)] || sm[size_t(lx)] > sm[size_t(lx + 1)])
                            continue;
                        float lPeak = 0.f, rPeak = 0.f;
                        for (int k = std::max(cuts.back(), lx - minColSpan * 2); k < lx; ++k)
                            lPeak = std::max(lPeak, sm[size_t(k)]);
                        for (int k = lx + 1; k <= std::min(bwMap - 1, lx + minColSpan * 2); ++k)
                            rPeak = std::max(rPeak, sm[size_t(k)]);
                        const float minPeak = std::min(lPeak, rPeak);
                        if (minPeak >= 0.25f && sm[size_t(lx)] <= minPeak * 0.78f &&
                            lx - cuts.back() >= minColSpan) {
                            cuts.push_back(lx);
                        }
                    }
                    cuts.push_back(bwMap);
                    if (cuts.size() >= 3) {
                        std::vector<SubComp> profSubs;
                        size_t tallCnt = 0;
                        for (size_t ci = 0; ci + 1 < cuts.size(); ++ci) {
                            const int x0 = cuts[ci], x1 = cuts[ci + 1];
                            SubComp sc{x1, x0, bhMap, 0, 0, 0.0};
                            for (int ly = 0; ly < bhMap; ++ly) {
                                for (int lx = x0; lx < x1; ++lx) {
                                    const size_t li = size_t(ly) * size_t(bwMap) + size_t(lx);
                                    if (!inParent[li])
                                        continue;
                                    const float v = map[(t + ly) * w + (l + lx)];
                                    if (v < 0.22f)
                                        continue;
                                    sc.sl = std::min(sc.sl, lx);
                                    sc.sr = std::max(sc.sr, lx);
                                    sc.st = std::min(sc.st, ly);
                                    sc.sb = std::max(sc.sb, ly);
                                    sc.scoreSum += v;
                                    ++sc.count;
                                }
                            }
                            if (sc.count >= 6 && sc.sr > sc.sl && sc.sb > sc.st) {
                                const double sw = double(sc.sr - sc.sl + 1) * sx;
                                const double sh = double(sc.sb - sc.st + 1) * sy;
                                if (sh > sw * 1.15)
                                    ++tallCnt;
                                profSubs.push_back(sc);
                            }
                        }
                        if (profSubs.size() >= 2 && tallCnt * 2 >= profSubs.size())
                            bestSubs = std::move(profSubs);
                    }
                }
                if (bestSubs.size() >= 2) {
                    const float subUnclip = std::max(params.unclip, 1.65f);
                    std::vector<RECT> subRaw(bestSubs.size());
                    std::vector<RECT> subRect(bestSubs.size());
                    for (size_t si = 0; si < bestSubs.size(); ++si) {
                        const auto& sc = bestSubs[si];
                        const int gl = l + sc.sl, gr = l + sc.sr, gt = t + sc.st, gb = t + sc.sb;
                        const float sp =
                            float(sc.count) * subUnclip / float(2 * ((gr - gl + 1) + (gb - gt + 1)));
                        RECT rr{std::max(0L, LONG(std::floor((gl - sp) * image.width / w))),
                                std::max(0L, LONG(std::floor((gt - sp) * image.height / h))),
                                std::min<LONG>(image.width, LONG(std::ceil((gr + 1 + sp) * image.width / w))),
                                std::min<LONG>(image.height, LONG(std::ceil((gb + 1 + sp) * image.height / h)))};
                        RECT rawR{std::clamp<LONG>(LONG(std::floor(double(gl) * image.width / w)), rr.left, rr.right),
                                  std::clamp<LONG>(LONG(std::floor(double(gt) * image.height / h)), rr.top, rr.bottom),
                                  std::clamp<LONG>(LONG(std::ceil(double(gr + 1) * image.width / w)), rr.left, rr.right),
                                  std::clamp<LONG>(LONG(std::ceil(double(gb + 1) * image.height / h)), rr.top, rr.bottom)};
                        subRect[si] = rr;
                        subRaw[si] = rawR;
                    }
                    for (size_t si = 0; si + 1 < bestSubs.size(); ++si) {
                        const LONG midX = (subRaw[si].right + subRaw[si + 1].left) / 2;
                        if (subRect[si].right > midX && midX > subRect[si].left + 3)
                            subRect[si].right = midX;
                        if (subRect[si + 1].left < midX && midX < subRect[si + 1].right - 3)
                            subRect[si + 1].left = midX;
                    }
                    for (size_t si = 0; si < bestSubs.size(); ++si) {
                        if (Width(subRect[si]) >= 3 && Height(subRect[si]) >= 5) {
                            const int64_t subArea = int64_t(Width(subRect[si])) * int64_t(Height(subRect[si]));
                            candidates.push_back({subRect[si], subRaw[si], {},
                                                  bestSubs[si].scoreSum / double(bestSubs[si].count), subArea});
                        }
                    }
                    continue;
                }
            }
        }
        // DB's shrunken text mask is expanded along both axes for horizontal text.
        float pad = float(pending.size()) * params.unclip / (2 * ((r - l + 1) + (b - t + 1)));
        RECT rect{LONG(std::floor((l - pad) * image.width / w)),
                  LONG(std::floor((t - pad) * image.height / h)),
                  LONG(std::ceil((r + 1 + pad) * image.width / w)),
                  LONG(std::ceil((b + 1 + pad) * image.height / h))};
        rect.left = std::max(0L, rect.left);
        rect.top = std::max(0L, rect.top);
        rect.right = std::min<LONG>(image.width, rect.right);
        rect.bottom = std::min<LONG>(image.height, rect.bottom);
        if (Width(rect) < 3 || Height(rect) < 5)
            continue;
        RECT raw{std::clamp<LONG>(LONG(std::floor(double(l) * image.width / w)), rect.left, rect.right),
                 std::clamp<LONG>(LONG(std::floor(double(t) * image.height / h)), rect.top, rect.bottom),
                 std::clamp<LONG>(LONG(std::ceil(double(r + 1) * image.width / w)), rect.left, rect.right),
                 std::clamp<LONG>(LONG(std::ceil(double(b + 1) * image.height / h)), rect.top, rect.bottom)};
        OrientedBox obb;
        if (pending.size() >= 6) {
            double mx = 0.0, my = 0.0;
            for (int idx : pending) {
                mx += ((idx % w) + 0.5) * sx;
                my += ((idx / w) + 0.5) * sy;
            }
            mx /= double(pending.size());
            my /= double(pending.size());
            double cxx = 0.0, cyy = 0.0, cxy = 0.0;
            for (int idx : pending) {
                const double dx = ((idx % w) + 0.5) * sx - mx;
                const double dy = ((idx / w) + 0.5) * sy - my;
                cxx += dx * dx;
                cyy += dy * dy;
                cxy += dx * dy;
            }
            const double theta = 0.5 * std::atan2(2.0 * cxy, cxx - cyy);
            const double ux = std::cos(theta), uy = std::sin(theta);
            const double vx = -uy, vy = ux;
            double minU = 1e9, maxU = -1e9, minV = 1e9, maxV = -1e9;
            const double halfCellU = 0.5 * (std::abs(ux) * sx + std::abs(uy) * sy);
            const double halfCellV = 0.5 * (std::abs(vx) * sx + std::abs(vy) * sy);
            for (int idx : pending) {
                const double dx = ((idx % w) + 0.5) * sx - mx;
                const double dy = ((idx / w) + 0.5) * sy - my;
                const double pu = dx * ux + dy * uy;
                const double pv = dx * vx + dy * vy;
                minU = std::min(minU, pu - halfCellU);
                maxU = std::max(maxU, pu + halfCellU);
                minV = std::min(minV, pv - halfCellV);
                maxV = std::max(maxV, pv + halfCellV);
            }
            const double padImg = double(pad) * 0.5 * (sx + sy);
            minU -= padImg;
            maxU += padImg;
            minV -= padImg;
            maxV += padImg;
            const double lenU = maxU - minU, lenV = maxV - minV;
            const double midU = 0.5 * (minU + maxU), midV = 0.5 * (minV + maxV);
            const double cx = mx + midU * ux + midV * vx;
            const double cy = my + midU * uy + midV * vy;
            const double deg = theta * 180.0 / kPi;
            const double rectArea = double(Width(rect)) * double(Height(rect));
            if (lenU >= lenV * 1.45 && lenU * lenV < rectArea * 0.90) {
                if (std::abs(deg) <= 55.0) {
                    if (std::abs(deg) >= 6.0)
                        obb = {float(cx), float(cy), float(lenU), float(lenV), float(deg)};
                } else {
                    const double beta = deg > 0.0 ? deg - 90.0 : deg + 90.0;
                    if (std::abs(beta) >= 6.0)
                        obb = {float(cx), float(cy), float(lenV), float(lenU), float(beta)};
                }
            }
        }
        // A tall box is either a vertical column or a rotated line. Both reach recognition; the
        // recognizer decides which reading the crop supports.
        const int64_t area = int64_t(Width(rect)) * int64_t(Height(rect));
        candidates.push_back({rect, raw, obb, avgScore, area});
    }
    if (candidates.size() > kMaxDetectedBoxes) {
        DiagnosticEvent("ocr_boxes_capped", {{"boxes", candidates.size()}});
        std::nth_element(candidates.begin(),
                         candidates.begin() + static_cast<std::ptrdiff_t>(kMaxDetectedBoxes),
                         candidates.end(), [](const BoxCandidate& a, const BoxCandidate& b) {
                             if (a.avgScore != b.avgScore)
                                 return a.avgScore > b.avgScore;
                             if (a.area != b.area)
                                 return a.area > b.area;
                             return a.rect.top == b.rect.top ? a.rect.left < b.rect.left
                                                             : a.rect.top < b.rect.top;
                         });
        candidates.resize(kMaxDetectedBoxes);
        std::sort(candidates.begin(), candidates.end(), [](const BoxCandidate& a, const BoxCandidate& b) {
            return a.rect.top == b.rect.top ? a.rect.left < b.rect.left : a.rect.top < b.rect.top;
        });
    }
    std::vector<RECT> boxes;
    std::vector<RECT> rawBoxes;
    std::vector<OrientedBox> obbs;
    std::vector<double> scores;
    boxes.reserve(candidates.size());
    rawBoxes.reserve(candidates.size());
    obbs.reserve(candidates.size());
    scores.reserve(candidates.size());
    for (const auto& c : candidates) {
        boxes.push_back(c.rect);
        rawBoxes.push_back(c.rawRect);
        obbs.push_back(c.obb);
        scores.push_back(c.avgScore);
    }
    // Recognition expansion can touch adjacent baselines or neighbouring UI pills on the same row.
    // Split the shared margin at their midpoint so a crop cannot import strokes from its neighbour.
    const auto expanded = boxes;
    for (size_t i = 0; i < boxes.size(); ++i)
        for (size_t j = 0; j < boxes.size(); ++j) {
            if (i == j)
                continue;
            auto a = expanded[i], b = expanded[j];
            int overlapX = std::min(a.right, b.right) - std::max(a.left, b.left);
            int overlapY = std::min(a.bottom, b.bottom) - std::max(a.top, b.top);
            int ca = (a.top + a.bottom) / 2, cb = (b.top + b.bottom) / 2, deltaY = cb - ca;
            if (overlapX >= std::min(Width(a), Width(b)) * .5f &&
                std::min(Height(a), Height(b)) >= std::max(Height(a), Height(b)) * .45f &&
                std::abs(deltaY) >= std::min(Height(a), Height(b)) * .5f) {
                if (a.bottom > b.top && b.bottom > a.top) {
                    int split = (ca + cb) / 2;
                    if (deltaY > 0)
                        boxes[i].bottom = std::min<LONG>(boxes[i].bottom, split);
                    else
                        boxes[i].top = std::max<LONG>(boxes[i].top, split);
                }
            }
            // Same-row horizontal neighbours whose unexpanded kernels were disjoint must not cross after
            // unclip padding.
            if (overlapY >= std::min(Height(a), Height(b)) * .45f &&
                std::abs(deltaY) <= std::min(Height(a), Height(b)) * .55f) {
                if (rawBoxes[i].right <= rawBoxes[j].left && a.right > b.left - 1) {
                    const LONG splitX = (rawBoxes[i].right + rawBoxes[j].left) / 2;
                    if (splitX > boxes[i].left + 3)
                        boxes[i].right = std::min<LONG>(boxes[i].right, splitX);
                } else if (rawBoxes[j].right <= rawBoxes[i].left && b.right > a.left - 1) {
                    const LONG splitX = (rawBoxes[j].right + rawBoxes[i].left + 1) / 2;
                    if (splitX < boxes[i].right - 3)
                        boxes[i].left = std::max<LONG>(boxes[i].left, splitX);
                }
            }
        }
    // Peel enclosing pill/button frames, split across segmented-control boundaries or curved pill
    // borders, and detach geometric colour swatches or micro-chevrons before recognition.
    auto key12 = [](const unsigned char* p) {
        return (int(p[2] >> 4) << 8) | (int(p[1] >> 4) << 4) | int(p[0] >> 4);
    };
    auto modeRgb = [&](RECT area, int& outR, int& outG, int& outB) -> bool {
        area.left = std::clamp<LONG>(area.left, 0, image.width);
        area.top = std::clamp<LONG>(area.top, 0, image.height);
        area.right = std::clamp<LONG>(area.right, area.left, image.width);
        area.bottom = std::clamp<LONG>(area.bottom, area.top, image.height);
        if (Width(area) <= 0 || Height(area) <= 0)
            return false;
        std::array<size_t, 4096> hist{};
        size_t total = 0;
        for (int y = area.top; y < area.bottom; ++y)
            for (int x = area.left; x < area.right; ++x) {
                ++hist[key12(&image.bgra[(size_t(y) * image.width + x) * 4])];
                ++total;
            }
        if (!total)
            return false;
        const int m = int(std::max_element(hist.begin(), hist.end()) - hist.begin());
        const int mr = ((m >> 8) & 15) * 16 + 8;
        const int mg = ((m >> 4) & 15) * 16 + 8;
        const int mb = (m & 15) * 16 + 8;
        long long sr = 0, sg = 0, sb = 0, cnt = 0;
        for (int y = area.top; y < area.bottom; ++y)
            for (int x = area.left; x < area.right; ++x) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                if (std::abs(int(p[2]) - mr) + std::abs(int(p[1]) - mg) + std::abs(int(p[0]) - mb) < 42) {
                    sr += p[2];
                    sg += p[1];
                    sb += p[0];
                    ++cnt;
                }
            }
        if (cnt > 0) {
            outR = int(sr / cnt);
            outG = int(sg / cnt);
            outB = int(sb / cnt);
        } else {
            outR = mr;
            outG = mg;
            outB = mb;
        }
        return true;
    };
    auto peelCapsuleFrame = [&](RECT rect) -> RECT {
        const int bw = Width(rect), bh = Height(rect);
        if (bw < 22 || bh < 12 || bh > 84 || bw <= bh ||
            image.bgra.size() != size_t(image.width) * image.height * 4)
            return rect;
        int br = 255, bg = 255, bb = 255;
        if (!modeRgb(rect, br, bg, bb))
            return rect;
        const int insetX = std::clamp(bh / 3, 3, std::max(3, bw / 4));
        const int cx0 = rect.left + insetX, cx1 = rect.right - insetX;
        if (cx1 - cx0 < 8)
            return rect;
        const int cSpan = cx1 - cx0;
        // Measure text-core row ink in a deeper horizontal inset so rounded pill corner arcs
        // never bridge the whitespace between the top/bottom rails and the actual text band.
        const int coreInsetX = std::clamp(int(std::lround(bh * .58f)), insetX, std::max(insetX, bw / 3));
        const int coreX0 = rect.left + coreInsetX, coreX1 = rect.right - coreInsetX;
        std::vector<int> rowInk(size_t(bh), 0);
        std::vector<unsigned char> rowRail(size_t(bh), 0);
        for (int y = 0; y < bh; ++y) {
            const int sy = rect.top + y;
            int ink = 0, smoothRun = 0, maxSmoothRun = 0;
            for (int sx = cx0; sx < cx1; ++sx) {
                const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                const int d = std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb);
                if (d >= 44 && sx >= coreX0 && sx < coreX1)
                    ++ink;
                // A horizontal capsule border is a horizontally smooth non-background stroke near
                // the top/bottom rim; text rows oscillate rapidly between glyph stems and counters.
                bool smoothBorder = d >= 14;
                if (smoothBorder && sx > cx0) {
                    const auto* pl = &image.bgra[(size_t(sy) * image.width + sx - 1) * 4];
                    const int dh = std::abs(int(p[2]) - int(pl[2])) + std::abs(int(p[1]) - int(pl[1])) +
                                   std::abs(int(p[0]) - int(pl[0]));
                    if (dh > 24)
                        smoothBorder = false;
                }
                if (smoothBorder) {
                    ++smoothRun;
                    maxSmoothRun = std::max(maxSmoothRun, smoothRun);
                } else {
                    smoothRun = 0;
                }
            }
            const bool inRailZone = (y <= std::max(2, bh / 3)) || (y >= bh - 1 - std::max(2, bh / 3));
            if (inRailZone && maxSmoothRun >= std::max(10, int(cSpan * .45f)))
                rowRail[size_t(y)] = 1;
            rowInk[size_t(y)] = rowRail[size_t(y)] ? 0 : ink;
        }
        const int midY = bh / 2;
        int bestRunTop = -1, bestRunBottom = -1, bestDist = bh;
        for (int y = 0; y < bh;) {
            if (rowInk[size_t(y)] < 2) {
                ++y;
                continue;
            }
            const int r0 = y;
            int gap = 0;
            while (y < bh) {
                if (rowInk[size_t(y)] >= 2) {
                    gap = 0;
                    ++y;
                } else if (gap == 0 && y + 1 < bh && rowInk[size_t(y + 1)] >= 2) {
                    gap = 1;
                    ++y;
                } else {
                    break;
                }
            }
            const int r1 = (y > r0 && rowInk[size_t(y - 1)] < 2) ? y - 1 : y;
            if (r1 - r0 >= 4) {
                const int dist =
                    (midY >= r0 && midY <= r1) ? 0 : std::min(std::abs(midY - r0), std::abs(midY - r1));
                if (dist < bestDist || (dist == bestDist && (r1 - r0) > (bestRunBottom - bestRunTop))) {
                    bestDist = dist;
                    bestRunTop = r0;
                    bestRunBottom = r1;
                }
            }
        }
        if (bestRunTop < 0)
            return rect;
        const int coreTop = bestRunTop;
        const int coreBottom = bestRunBottom;
        LONG newTop = rect.top, newBottom = rect.bottom;
        int topRailBottom = -1;
        for (int y = 0; y < coreTop; ++y)
            if (rowRail[size_t(y)])
                topRailBottom = y;
        if (topRailBottom >= 0 && coreTop - topRailBottom >= 1)
            newTop = rect.top + std::max(topRailBottom + 1, std::min(coreTop, std::max(topRailBottom + 1, coreTop - 1)));
        int bottomRailTop = -1;
        for (int y = bh - 1; y >= coreBottom; --y)
            if (rowRail[size_t(y)])
                bottomRailTop = y;
        if (bottomRailTop >= 0 && bottomRailTop - coreBottom >= 1)
            newBottom = rect.top + std::min(bottomRailTop, std::max(coreBottom, std::min(bottomRailTop, coreBottom + 1)));
        // Only peel curved/vertical side rims or exterior corner spill when an enclosing capsule rail
        // is present (either inside rect or within 2 px above/below rect) and the side stroke extends
        // into BOTH upper and lower corner zones (never peeling trailing '!' or 'y').
        auto hasOuterHorizontalRail = [&](int sy) -> bool {
            if (sy < 0 || sy >= image.height)
                return false;
            int smoothRun = 0, maxSmoothRun = 0;
            for (int sx = cx0; sx < cx1; ++sx) {
                const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                const int d = std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb);
                bool sb = d >= 14;
                if (sb && sx > cx0) {
                    const auto* pl = &image.bgra[(size_t(sy) * image.width + sx - 1) * 4];
                    const int dh = std::abs(int(p[2]) - int(pl[2])) + std::abs(int(p[1]) - int(pl[1])) +
                                   std::abs(int(p[0]) - int(pl[0]));
                    if (dh > 24)
                        sb = false;
                }
                if (sb) {
                    ++smoothRun;
                    maxSmoothRun = std::max(maxSmoothRun, smoothRun);
                } else {
                    smoothRun = 0;
                }
            }
            return maxSmoothRun >= std::max(10, int(cSpan * .45f));
        };
        const bool hasOuterTopRail =
            hasOuterHorizontalRail(rect.top - 1) || hasOuterHorizontalRail(rect.top - 2);
        const bool hasOuterBottomRail =
            hasOuterHorizontalRail(rect.bottom) || hasOuterHorizontalRail(rect.bottom + 1);
        const bool hasTopRail = topRailBottom >= 0 || hasOuterTopRail;
        const bool hasBotRail = bottomRailTop >= 0 || hasOuterBottomRail;
        LONG newLeft = rect.left, newRight = rect.right;
        if (hasTopRail && hasBotRail && bw <= bh * 16) {
            const int absCoreTop = rect.top + coreTop;
            const int absCoreBottom = rect.top + coreBottom;
            const int cornerTop0 = std::max<int>(
                0, topRailBottom >= 0 ? std::min<int>(int(rect.top) + topRailBottom, absCoreTop - 2)
                                      : absCoreTop - 4);
            const int cornerBot1 = std::min<int>(
                image.height, bottomRailTop >= 0 ? std::max<int>(int(rect.top) + bottomRailTop + 1, absCoreBottom + 2)
                                                 : absCoreBottom + 4);
            std::vector<int> bandInk(size_t(bw), 0);
            std::vector<int> outerTop(size_t(bw), 0), outerBot(size_t(bw), 0);
            for (int x = 0; x < bw; ++x) {
                const int sx = rect.left + x;
                for (int sy = absCoreTop; sy < absCoreBottom; ++sy) {
                    const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                    if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 24)
                        ++bandInk[size_t(x)];
                }
                for (int sy = cornerTop0; sy < absCoreTop; ++sy) {
                    const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                    if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 20)
                        ++outerTop[size_t(x)];
                }
                for (int sy = absCoreBottom; sy < cornerBot1; ++sy) {
                    const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                    if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 20)
                        ++outerBot[size_t(x)];
                }
            }
            const int maxRimZone = std::min(std::max(14, bh), bw / 3);
            {
                int x = 0;
                while (x < maxRimZone && bandInk[size_t(x)] == 0)
                    ++x;
                const int rimStart = x;
                while (x < maxRimZone && bandInk[size_t(x)] > 0)
                    ++x;
                const int rimEnd = x;
                int topHits = 0, botHits = 0;
                const int cornerEnd = std::min(bw, rimEnd + 4);
                for (int cx = rimStart; cx < cornerEnd; ++cx) {
                    topHits += outerTop[size_t(cx)];
                    botHits += outerBot[size_t(cx)];
                }
                int cleanCols = 0;
                while (x < bw && bandInk[size_t(x)] == 0) {
                    ++cleanCols;
                    ++x;
                }
                if (rimEnd > rimStart && (rimEnd - rimStart <= 5) && cleanCols >= 2 &&
                    x < bw - 6 && topHits >= 1 && botHits >= 1) {
                    newLeft = rect.left + rimEnd + std::min(3, cleanCols - 1);
                }
            }
            {
                int x = bw - 1;
                while (x >= bw - maxRimZone && bandInk[size_t(x)] == 0)
                    --x;
                const int rimEnd = x;
                while (x >= bw - maxRimZone && bandInk[size_t(x)] > 0)
                    --x;
                const int rimStart = x;
                int topHits = 0, botHits = 0;
                const int cornerStart = std::max(0, rimStart - 3);
                for (int cx = cornerStart; cx <= rimEnd; ++cx) {
                    topHits += outerTop[size_t(cx)];
                    botHits += outerBot[size_t(cx)];
                }
                int cleanCols = 0;
                while (x >= 0 && bandInk[size_t(x)] == 0) {
                    ++cleanCols;
                    --x;
                }
                if (rimEnd > rimStart && (rimEnd - rimStart <= 5) && cleanCols >= 2 &&
                    x >= 6 && topHits >= 1 && botHits >= 1) {
                    newRight = rect.left + rimStart + 1 - std::min(3, cleanCols - 1);
                }
            }
            // Tighten remaining symmetric interior pill padding around the actual glyph columns so
            // pill text centers accurately and never retains a faint edge border inside sourceRect.
            int lTrim = int(newLeft - rect.left);
            int rTrim = int(newRight - rect.left);
            while (lTrim < rTrim - 8 && bandInk[size_t(lTrim)] == 0)
                ++lTrim;
            while (rTrim > lTrim + 8 && bandInk[size_t(rTrim - 1)] == 0)
                --rTrim;
            newLeft = std::max(newLeft, rect.left + std::max(0, lTrim - 1));
            newRight = std::min(newRight, rect.left + std::min(bw, rTrim + 1));
            if (hasOuterTopRail && topRailBottom < 0 && coreTop >= 2)
                newTop = std::max(newTop, rect.top + coreTop - 1);
            if (hasOuterBottomRail && bottomRailTop < 0 && bh - coreBottom >= 2)
                newBottom = std::min(newBottom, rect.top + coreBottom + 1);
        }
        if (newRight - newLeft >= 8 && newBottom - newTop >= 6)
            return {newLeft, newTop, newRight, newBottom};
        return rect;
    };
    auto trimGeometricAffixes = [&](RECT rect) -> RECT {
        const LONG origLeft = rect.left;
        const int bw = Width(rect), bh = Height(rect);
        if (bw < 24 || bh < 10 || bh > 72 || bw <= bh ||
            image.bgra.size() != size_t(image.width) * image.height * 4)
            return rect;
        int br = 255, bg = 255, bb = 255;
        if (!modeRgb(rect, br, bg, bb))
            return rect;
        std::vector<int> colInk(size_t(bw), 0);
        std::vector<int> colTop(size_t(bw), bh), colBot(size_t(bw), 0);
        for (int x = 0; x < bw; ++x) {
            const int sx = rect.left + x;
            for (int y = 0; y < bh; ++y) {
                const auto* p = &image.bgra[(size_t(rect.top + y) * image.width + sx) * 4];
                if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 48) {
                    ++colInk[size_t(x)];
                    colTop[size_t(x)] = std::min(colTop[size_t(x)], y);
                    colBot[size_t(x)] = std::max(colBot[size_t(x)], y + 1);
                }
            }
        }
        struct Span {
            int x0{}, x1{}, top{}, bot{}, areaInk{};
        };
        std::vector<Span> spans;
        for (int x = 0; x < bw;) {
            if (colInk[size_t(x)] == 0) {
                ++x;
                continue;
            }
            Span s{x, x, bh, 0, 0};
            int gap = 0;
            while (x < bw) {
                if (colInk[size_t(x)] > 0) {
                    s.top = std::min(s.top, colTop[size_t(x)]);
                    s.bot = std::max(s.bot, colBot[size_t(x)]);
                    s.areaInk += colInk[size_t(x)];
                    gap = 0;
                    ++x;
                } else if (gap == 0 && x + 1 < bw && colInk[size_t(x + 1)] > 0) {
                    gap = 1;
                    ++x;
                } else {
                    break;
                }
            }
            s.x1 = (x > s.x0 && colInk[size_t(x - 1)] == 0) ? x - 1 : x;
            if (s.x1 > s.x0 && s.bot > s.top)
                spans.push_back(s);
        }
        if (spans.size() < 2)
            return rect;
        // Detach leading solid colour swatches (e.g. [black-square] #0A0A0C).
        // Skip on steep horizontal gradients where the darker end's background mimics a solid swatch.
        bool flatSwatchBackdrop = true;
        if (bw >= 48) {
            int lR = 0, lG = 0, lB = 0, rR = 0, rG = 0, rB = 0;
            const int probeW = std::max(12, bw / 4);
            if (modeRgb({rect.left, rect.top, rect.left + probeW, rect.bottom}, lR, lG, lB) &&
                modeRgb({rect.right - probeW, rect.top, rect.right, rect.bottom}, rR, rG, rB)) {
                if (std::abs(lR - rR) + std::abs(lG - rG) + std::abs(lB - rB) > 36)
                    flatSwatchBackdrop = false;
            }
        }
        if (flatSwatchBackdrop && spans.size() >= 2) {
            const auto& first = spans.front();
            const int sw = first.x1 - first.x0, sh = first.bot - first.top;
            const int gap = spans[1].x0 - first.x1;
            const int restW = spans.back().x1 - spans[1].x0;
            const float fill = float(first.areaInk) / float(std::max(1, sw * sh));
            if (sw >= 8 && sw <= 28 && sh >= 8 && sh <= 28 && float(sw) >= sh * .65f &&
                float(sw) <= sh * 1.55f && gap >= 4 && restW >= 14 && fill >= .72f) {
                rect.left = origLeft + std::max(first.x1 + 2, spans[1].x0 - 2);
                spans.erase(spans.begin());
            }
        }
        // Detach trailing solid swatches or vertically-centred micro-chevrons / arrows (e.g. dropdown v).
        if (spans.size() >= 2) {
            const auto& last = spans.back();
            const auto& prev = spans[spans.size() - 2];
            const int lw = last.x1 - last.x0, lh = last.bot - last.top;
            const int gap = last.x0 - prev.x1;
            const int leadW = prev.x1 - spans.front().x0;
            int mainTop = bh, mainBot = 0;
            for (size_t k = 0; k + 1 < spans.size(); ++k) {
                mainTop = std::min(mainTop, spans[k].top);
                mainBot = std::max(mainBot, spans[k].bot);
            }
            const int mainH = std::max(6, mainBot - mainTop);
            const float fill = float(last.areaInk) / float(std::max(1, lw * lh));
            const bool solidSwatch = lw >= 8 && lw <= 28 && lh >= 8 && lh <= 28 && float(lw) >= lh * .65f &&
                                     float(lw) <= lh * 1.55f && gap >= 4 && fill >= .72f;
            const bool microChevron = lw >= 4 && lw <= std::max(12, int(mainH * .95f)) && lh >= 2 &&
                                      lh <= int(mainH * .52f) &&
                                      gap >= std::max(6, int(std::lround(mainH * .48f))) &&
                                      last.top >= mainTop + std::max(2, mainH / 5) &&
                                      last.bot <= mainBot - std::max(2, mainH / 5);
            if (leadW >= 12 && (solidSwatch || microChevron)) {
                const LONG newRight = origLeft + std::min(last.x0 - 2, prev.x1 + 3);
                if (newRight - rect.left >= 8)
                    rect.right = std::min(rect.right, newRight);
            }
        }
        return rect;
    };
    struct SplitCandidate {
        DetectedBox box{};
        double avgScore{};
        int64_t area{};
    };
    auto rectArea = [](const RECT& r) -> int64_t {
        return int64_t(std::max(0, Width(r))) * int64_t(std::max(0, Height(r)));
    };
    std::vector<SplitCandidate> splitCandidates;
    splitCandidates.reserve(boxes.size());
    auto pushSplit = [&](const RECT& r, const OrientedBox& obb, double avgScore) {
        splitCandidates.push_back({{r, obb}, avgScore, rectArea(r)});
    };
    for (size_t idx = 0; idx < boxes.size(); ++idx) {
        const RECT rawRect = boxes[idx];
        const OrientedBox rawObb = obbs[idx];
        const double boxScore = scores[idx];
        // Tilted lines must not be split or capsule-peeled by axis-aligned row/column scans.
        if (rawObb.valid()) {
            pushSplit(rawRect, rawObb, boxScore);
            continue;
        }
        const RECT rect = peelCapsuleFrame(rawRect);
        const int bw = Width(rect), bh = Height(rect);
        if (bh < 10 || bh > 80 || bw <= bh * 3 / 2 ||
            image.bgra.size() != size_t(image.width) * image.height * 4) {
            pushSplit(trimGeometricAffixes(rect), {}, boxScore);
            continue;
        }
        // Per-tile local backdrop keeps segmented controls (white active pill next to light-grey track)
        // from treating one half's surface as ink or masking the divider between them.
        constexpr int kTileW = 36;
        const int numTiles = std::max(1, (bw + kTileW - 1) / kTileW);
        struct Rgb {
            int r{255}, g{255}, b{255};
        };
        std::vector<Rgb> tileBg;
        tileBg.resize(size_t(numTiles));
        int globalR = 255, globalG = 255, globalB = 255;
        modeRgb(rect, globalR, globalG, globalB);
        for (int t = 0; t < numTiles; ++t) {
            const LONG tx0 = rect.left + t * kTileW;
            const LONG tx1 = std::min<LONG>(rect.right, tx0 + kTileW);
            if (!modeRgb({tx0, rect.top, tx1, rect.bottom}, tileBg[size_t(t)].r, tileBg[size_t(t)].g,
                         tileBg[size_t(t)].b))
                tileBg[size_t(t)] = {globalR, globalG, globalB};
        }
        const int vInset = bh >= 24 ? std::max(2, bh / 5) : std::max(1, bh / 8);
        const int y0 = std::min<int>(rect.bottom - 1, rect.top + vInset);
        const int y1 = std::max<int>(y0 + 1, rect.bottom - vInset);
        std::vector<int> colInk(size_t(bw), 0);
        std::vector<int> colTopY(size_t(bw), y1), colBotY(size_t(bw), y0);
        std::vector<unsigned char> colBorder(size_t(bw), 0);
        int inkMinY = y1, inkMaxY = y0;
        for (int x = 0; x < bw; ++x) {
            const int px = rect.left + x;
            const auto& tb = tileBg[size_t(std::min(numTiles - 1, x / kTileW))];
            int ink = 0, minDiff = 999, maxDiff = 0;
            int colFirstY = y1, colLastY = y0;
            for (int py = y0; py < y1; ++py) {
                const auto* p = &image.bgra[(size_t(py) * image.width + px) * 4];
                const int d = std::abs(int(p[2]) - tb.r) + std::abs(int(p[1]) - tb.g) + std::abs(int(p[0]) - tb.b);
                if (d >= 52) {
                    ++ink;
                    colFirstY = std::min(colFirstY, py);
                    colLastY = std::max(colLastY, py + 1);
                }
                minDiff = std::min(minDiff, d);
                maxDiff = std::max(maxDiff, d);
            }
            const bool uniformVerticalLine = (y1 - y0 >= 8) && (maxDiff - minDiff <= 24) && maxDiff < 160;
            if (uniformVerticalLine && minDiff >= 18)
                colBorder[size_t(x)] = 1;
            colInk[size_t(x)] = uniformVerticalLine ? 0 : ink;
            colTopY[size_t(x)] = colFirstY;
            colBotY[size_t(x)] = colLastY;
            if (colInk[size_t(x)] >= 2 && colInk[size_t(x)] < (y1 - y0) * 9 / 10) {
                inkMinY = std::min(inkMinY, colFirstY);
                inkMaxY = std::max(inkMaxY, colLastY);
            }
        }
        auto edgeHasInk = [&](int sx, int sy, const Rgb& ref) {
            if (sy < 0 || sy >= image.height)
                return false;
            const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
            const int d = std::abs(int(p[2]) - ref.r) + std::abs(int(p[1]) - ref.g) + std::abs(int(p[0]) - ref.b);
            return d >= 40;
        };
        const int minBorderRows = std::max(6, ((y1 - y0) * 4) / 5);
        for (int x = 3; x + 4 < bw; ++x) {
            if (colInk[size_t(x)] > 0 && colInk[size_t(x - 1)] == 0 && colInk[size_t(x - 2)] == 0 &&
                colInk[size_t(x - 3)] == 0) {
                int run = 1;
                while (x + run < bw && colInk[size_t(x + run)] > 0 && run <= 3)
                    ++run;
                if (run <= 2 && x + run + 2 < bw && colInk[size_t(x + run)] == 0 &&
                    colInk[size_t(x + run + 1)] == 0 && colInk[size_t(x + run + 2)] == 0) {
                    bool fullHeightStroke = true;
                    for (int k = 0; k < run; ++k) {
                        const int px = rect.left + x + k;
                        const auto& tb = tileBg[size_t(std::min(numTiles - 1, (x + k) / kTileW))];
                        if (colInk[size_t(x + k)] < minBorderRows ||
                            !edgeHasInk(px, rect.top, tb) || !edgeHasInk(px, rect.bottom - 1, tb)) {
                            fullHeightStroke = false;
                            break;
                        }
                    }
                    if (fullHeightStroke) {
                        for (int k = 0; k < run; ++k) {
                            colInk[size_t(x + k)] = 0;
                            colBorder[size_t(x + k)] = 1;
                        }
                    }
                }
            }
        }
        const int inkH = (inkMaxY > inkMinY) ? std::max(8, inkMaxY - inkMinY) : std::max(10, (bh * 3) / 5);
        // Inline dropdown chevrons (e.g. "Auto v  Optimized for: Balance v  [icon]") separate adjacent
        // toolbar controls: a tiny vertically-centred triangle (<= 48% of line ink height) with at
        // least 5 px clear on both sides and a wide inter-control gap (>= max(12, 1.1*inkH)) on one
        // side marks a control boundary without ever matching single-letter words in normal prose.
        for (int x = 5; x < bw - 5;) {
            if (colInk[size_t(x)] == 0) {
                ++x;
                continue;
            }
            const int c0 = x;
            int cTop = y1, cBot = y0;
            while (x < bw && colInk[size_t(x)] > 0) {
                cTop = std::min(cTop, colTopY[size_t(x)]);
                cBot = std::max(cBot, colBotY[size_t(x)]);
                ++x;
            }
            const int c1 = x;
            const int cw = c1 - c0, ch = cBot - cTop;
            if (cw >= 4 && cw <= std::max(10, int(inkH * .90f)) && ch >= 2 &&
                ch <= std::max(4, int(inkH * .48f)) && cTop >= inkMinY + 2 && cBot <= inkMaxY - 2) {
                int leftClean = 0;
                for (int lx = c0 - 1; lx >= 0 && colInk[size_t(lx)] == 0; --lx)
                    ++leftClean;
                int rightClean = 0;
                for (int rx = c1; rx < bw && colInk[size_t(rx)] == 0; ++rx)
                    ++rightClean;
                if (leftClean >= 5 && rightClean >= 5 &&
                    std::max(leftClean, rightClean) >= std::max(12, int(std::lround(inkH * 1.1f)))) {
                    for (int k = c0; k < c1; ++k) {
                        colInk[size_t(k)] = 0;
                        colBorder[size_t(k)] = 1;
                    }
                }
            }
        }
        const int plainSplitGap =
            std::max(18, int(std::lround(std::min(float(bh) * 1.12f, float(inkH) * 1.75f))));
        const int borderedSplitGap = std::max(6, int(std::lround(float(inkH) * .48f)));
        const int surfaceStepGap = std::max(10, int(std::lround(float(inkH) * .78f)));

        // Detect curved pill rims or background surface steps inside an ink-free horizontal gap.
        auto analyzeGapBoundary = [&](int segStart, int gapStart, int gapEnd, int& cutLeftEnd,
                                      int& cutRightStart) -> bool {
            cutLeftEnd = gapStart;
            cutRightStart = gapEnd;
            const int gapW = gapEnd - gapStart;
            // On long prose lines (e.g. text-selection highlight or bokeh/curtain stripe behind
            // a single sentence), a normal word-space gap with matching ink height & color across
            // the gap must not be split into broken fragments.
            auto isContinuousProseWordSpace = [&]() -> bool {
                if (bw < bh * 6 || gapW > std::max(18, int(std::lround(float(inkH) * .68f))))
                    return false;
                auto sampleInk = [&](int x0, int x1, int& outMinY, int& outMaxY, int& outR, int& outG, int& outB) {
                    outMinY = rect.bottom;
                    outMaxY = rect.top;
                    long long sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (int gx = std::max(0, x0); gx < std::min(bw, x1); ++gx) {
                        if (colInk[size_t(gx)] <= 0)
                            continue;
                        const int px = rect.left + gx;
                        const auto& tb = tileBg[size_t(std::min(numTiles - 1, gx / kTileW))];
                        for (int py = y0; py < y1; ++py) {
                            const auto* p = &image.bgra[(size_t(py) * image.width + px) * 4];
                            if (std::abs(int(p[2]) - tb.r) + std::abs(int(p[1]) - tb.g) +
                                    std::abs(int(p[0]) - tb.b) >=
                                52) {
                                outMinY = std::min(outMinY, py);
                                outMaxY = std::max(outMaxY, py + 1);
                                sr += p[2];
                                sg += p[1];
                                sb += p[0];
                                ++cnt;
                            }
                        }
                    }
                    if (cnt < 6)
                        return false;
                    outR = int(sr / cnt);
                    outG = int(sg / cnt);
                    outB = int(sb / cnt);
                    return true;
                };
                int lMinY = 0, lMaxY = 0, lR = 0, lG = 0, lB = 0;
                int rMinY = 0, rMaxY = 0, rR = 0, rG = 0, rB = 0;
                if (!sampleInk(std::max(segStart, gapStart - 48), gapStart, lMinY, lMaxY, lR, lG, lB) ||
                    !sampleInk(gapEnd, std::min(bw, gapEnd + 48), rMinY, rMaxY, rR, rG, rB))
                    return false;
                const int inkDiff = std::abs(lR - rR) + std::abs(lG - rG) + std::abs(lB - rB);
                const int lH = lMaxY - lMinY, rH = rMaxY - rMinY;
                const bool sameBaseline = std::abs(lMaxY - rMaxY) <= std::max(5, inkH / 4);
                const float maxHRatio = sameBaseline ? 1.65f : 1.35f;
                return inkDiff <= 44 && std::min(lH, rH) >= 6 &&
                       std::max(lH, rH) <= int(std::lround(std::min(lH, rH) * maxHRatio));
            };
            bool hasStraightBorder = false;
            int bMin = gapEnd, bMax = gapStart;
            for (int gx = gapStart; gx < gapEnd; ++gx)
                if (colBorder[size_t(gx)]) {
                    hasStraightBorder = true;
                    bMin = std::min(bMin, gx);
                    bMax = std::max(bMax, gx + 1);
                }
            if (hasStraightBorder && gapW >= borderedSplitGap && !isContinuousProseWordSpace()) {
                cutLeftEnd = std::max(segStart + 4, bMin - 1);
                cutRightStart = std::min(bw - 4, bMax + 1);
                return true;
            }
            if (gapW >= std::max(borderedSplitGap, 8) && y1 - y0 >= 8 && !isContinuousProseWordSpace()) {
                // Stay strictly inside the whitespace gap (>= 2 px clear of both adjacent words) so
                // vertical glyph stems ("m", "l", "p", "h") and their JPEG halos never read as a border.
                const int gx0 = gapStart + 2;
                const int gx1 = gapEnd - 3;
                if (gx1 >= gx0) {
                    auto maxGradInRow = [&](int sy, int& outX) {
                        int bestX = -1, bestGrad = 0;
                        for (int gx = gx0; gx <= gx1; ++gx) {
                            const int sx = rect.left + gx;
                            if (sx <= 0 || sx + 1 >= image.width)
                                continue;
                            const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                            const auto* pl = &image.bgra[(size_t(sy) * image.width + sx - 1) * 4];
                            const auto* pr = &image.bgra[(size_t(sy) * image.width + sx + 1) * 4];
                            const int gL = std::abs(int(p[2]) - int(pl[2])) +
                                           std::abs(int(p[1]) - int(pl[1])) +
                                           std::abs(int(p[0]) - int(pl[0]));
                            const int gR = std::abs(int(p[2]) - int(pr[2])) +
                                           std::abs(int(p[1]) - int(pr[1])) +
                                           std::abs(int(p[0]) - int(pr[0]));
                            const int g = std::max(gL, gR);
                            if (g > bestGrad) {
                                bestGrad = g;
                                bestX = gx;
                            }
                        }
                        outX = bestX;
                        return bestGrad;
                    };
                    int prevX = -1, hitRows = 0, continuousRows = 0;
                    int curveMinX = gx1, curveMaxX = gx0;
                    for (int sy = y0; sy < y1; ++sy) {
                        int bestX = -1;
                        const int bestGrad = maxGradInRow(sy, bestX);
                        if (bestGrad >= 18 && bestX >= 0) {
                            ++hitRows;
                            if (prevX < 0 || std::abs(bestX - prevX) <= 2)
                                ++continuousRows;
                            prevX = bestX;
                            curveMinX = std::min(curveMinX, bestX);
                            curveMaxX = std::max(curveMaxX, bestX);
                        } else {
                            prevX = -1;
                        }
                    }
                    int extHits = 0;
                    for (int sy = std::max(0, y0 - 4); sy < y0; ++sy) {
                        int dummy = -1;
                        if (maxGradInRow(sy, dummy) >= 16)
                            ++extHits;
                    }
                    for (int sy = y1; sy < std::min(image.height, y1 + 4); ++sy) {
                        int dummy = -1;
                        if (maxGradInRow(sy, dummy) >= 16)
                            ++extHits;
                    }
                    const int spanRows = y1 - y0;
                    if (extHits >= 2 && hitRows * 10 >= spanRows * 6 &&
                        continuousRows * 10 >= spanRows * 5 &&
                        curveMaxX - curveMinX <= std::max(8, bh / 2)) {
                        cutLeftEnd = std::max(segStart + 4, std::min(gapStart + 2, curveMinX - 1));
                        cutRightStart = std::max(cutLeftEnd + 2, std::max(gapEnd - 2, curveMaxX + 2));
                        return true;
                    }
                }
            }
            if (gapW >= surfaceStepGap && !isContinuousProseWordSpace()) {
                int lR = 0, lG = 0, lB = 0, rR = 0, rG = 0, rB = 0;
                const LONG lx0 = rect.left + std::max(0, gapStart - std::min(36, gapStart - segStart));
                const LONG lx1 = rect.left + gapStart;
                const LONG rx0 = rect.left + gapEnd;
                const LONG rx1 = rect.left + std::min(bw, gapEnd + 36);
                if (lx1 - lx0 >= 6 && rx1 - rx0 >= 6 &&
                    modeRgb({lx0, rect.top, lx1, rect.bottom}, lR, lG, lB) &&
                    modeRgb({rx0, rect.top, rx1, rect.bottom}, rR, rG, rB)) {
                    const int stepDiff = std::abs(lR - rR) + std::abs(lG - rG) + std::abs(lB - rB);
                    if (stepDiff >= 36) {
                        // A smooth horizontal gradient or bokeh/curtain stripe shifts backdrop
                        // gradually across a wide window without a crisp 1-2 px UI surface edge.
                        // Require an abrupt column-to-column jump accounting for most of stepDiff.
                        int maxAdjStep = 0;
                        int prevR = -1, prevG = -1, prevB = -1;
                        const int stripTop = std::max(0, int(rect.top) - 3);
                        const int stripBot = std::min(image.height, int(rect.top) - 1);
                        const bool useAboveStrip = stripBot - stripTop >= 2;
                        for (int gx = std::max(0, gapStart - 1); gx <= std::min(bw - 1, gapEnd); ++gx) {
                            int cR = 0, cG = 0, cB = 0;
                            const bool ok = useAboveStrip
                                                ? modeRgb({rect.left + gx, stripTop, rect.left + gx + 1, stripBot},
                                                          cR, cG, cB)
                                                : modeRgb({rect.left + gx, rect.top + 2, rect.left + gx + 1,
                                                           rect.bottom - 2},
                                                          cR, cG, cB);
                            if (ok) {
                                if (prevR >= 0) {
                                    const int adj = std::abs(cR - prevR) + std::abs(cG - prevG) +
                                                    std::abs(cB - prevB);
                                    maxAdjStep = std::max(maxAdjStep, adj);
                                }
                                prevR = cR;
                                prevG = cG;
                                prevB = cB;
                            }
                        }
                        if (maxAdjStep >= std::max(24, (stepDiff * 45) / 100)) {
                            int firstNonLeft = gapEnd, lastNonRight = gapStart;
                            for (int gx = gapStart; gx < gapEnd; ++gx) {
                                int cR = 0, cG = 0, cB = 0;
                                if (modeRgb({rect.left + gx, rect.top + 2, rect.left + gx + 1, rect.bottom - 2},
                                            cR, cG, cB)) {
                                    const int dL = std::abs(cR - lR) + std::abs(cG - lG) + std::abs(cB - lB);
                                    const int dR = std::abs(cR - rR) + std::abs(cG - rG) + std::abs(cB - rB);
                                    if (dL >= 12)
                                        firstNonLeft = std::min(firstNonLeft, gx);
                                    if (dR >= 12)
                                        lastNonRight = std::max(lastNonRight, gx + 1);
                                }
                            }
                            cutLeftEnd = std::max(segStart + 4, std::min(gapEnd - 2, firstNonLeft - 1));
                            cutRightStart = std::max(cutLeftEnd + 2, std::max(gapStart + 2, lastNonRight + 1));
                            return true;
                        }
                    }
                }
            }
            // Split mixed-scale same-baseline KPI pairs (e.g. a large bold "14.2 ms", "98.4%", or
            // "±3.8%" directly beside a much smaller baseline-aligned "CPU median" or "Core height").
            // Restrict to genuine large display metrics on the left (>= 18 px tall) so ordinary prose
            // lines with lowercase words or CJK numerals ("一、", "Оперативная память", Arabic) never split.
            if (gapW >= 3 && gapStart - segStart >= std::max(16, inkH) &&
                bw - gapEnd >= std::max(16, inkH)) {
                auto measureVerticalSpan = [&](int xStart, int xEnd, int& outMinY, int& outMaxY, int& outInkCols,
                                               int& outInkR, int& outInkG, int& outInkB) {
                    outMinY = rect.bottom;
                    outMaxY = rect.top;
                    outInkCols = 0;
                    long long sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (int gx = xStart; gx < xEnd; ++gx) {
                        if (colInk[size_t(gx)] <= 0)
                            continue;
                        ++outInkCols;
                        const int px = rect.left + gx;
                        const auto& tb = tileBg[size_t(std::min(numTiles - 1, gx / kTileW))];
                        for (int py = rect.top; py < rect.bottom; ++py) {
                            const auto* p = &image.bgra[(size_t(py) * image.width + px) * 4];
                            if (std::abs(int(p[2]) - tb.r) + std::abs(int(p[1]) - tb.g) +
                                    std::abs(int(p[0]) - tb.b) >=
                                52) {
                                outMinY = std::min(outMinY, py);
                                outMaxY = std::max(outMaxY, py + 1);
                                sr += p[2];
                                sg += p[1];
                                sb += p[0];
                                ++cnt;
                            }
                        }
                    }
                    if (cnt > 0) {
                        outInkR = int(sr / cnt);
                        outInkG = int(sg / cnt);
                        outInkB = int(sb / cnt);
                    }
                };
                int lMinY = 0, lMaxY = 0, lCols = 0, lIR = 0, lIG = 0, lIB = 0;
                int rMinY = 0, rMaxY = 0, rCols = 0, rIR = 0, rIG = 0, rIB = 0;
                measureVerticalSpan(segStart, gapStart, lMinY, lMaxY, lCols, lIR, lIG, lIB);
                measureVerticalSpan(gapEnd, bw, rMinY, rMaxY, rCols, rIR, rIG, rIB);
                const int lH = lMaxY - lMinY;
                const int rH = rMaxY - rMinY;
                const int lW = gapStart - segStart;
                const int rW = bw - gapEnd;
                const int inkColorDiff = std::abs(lIR - rIR) + std::abs(lIG - rIG) + std::abs(lIB - rIB);
                // Measure the right label's height above the left metric's baseline so descenders
                // (e.g. 'g' in "Core height" or "+6.2% gain") never mask a 1.7x scale cliff, while
                // requiring a deep top drop (>= 33% of lH) and multi-letter width so same-font
                // lowercase metric units (e.g. "14,2 мс", "14.2 ms") stay unified.
                const int rAboveBaselineH = std::max(0, std::min(rMaxY, lMaxY) - rMinY);
                if (lH >= 15 && rH >= 6 && rAboveBaselineH >= 5 && lH > rH && lCols >= 10 && rCols >= 10) {
                    const bool clearHeightCliff =
                        (float(lH) >= float(rAboveBaselineH) * 1.65f ||
                         (float(lH) >= float(rAboveBaselineH) * 1.45f && inkColorDiff >= 42)) &&
                        (lH - rAboveBaselineH) >= 5;
                    const bool baselineInset =
                        (rMinY - lMinY) >= std::max(5, int(std::lround(lH * .33f)));
                    const bool gapWideEnough =
                        gapW >= std::max(3, int(std::lround(rAboveBaselineH * .25f)));
                    const bool wideEnough =
                        lW >= std::max(18, int(std::lround(lH * .95f))) &&
                        rW >= std::max(30, int(std::lround(rAboveBaselineH * 2.8f)));
                    if (clearHeightCliff && baselineInset && gapWideEnough && wideEnough) {
                        const int mid = (gapStart + gapEnd) / 2;
                        cutLeftEnd = std::min(mid, gapStart + 2);
                        cutRightStart = std::max(mid, gapEnd - 2);
                        return true;
                    }
                }
            }
            if (gapW >= plainSplitGap) {
                const int mid = (gapStart + gapEnd) / 2;
                const int padX = std::max(2, inkH / 5);
                cutLeftEnd = std::min(mid, gapStart + padX);
                cutRightStart = std::max(mid, gapEnd - padX);
                return true;
            }
            return false;
        };

        struct SplitSpan {
            int left{}, right{};
        };
        std::vector<SplitSpan> segments;
        int segStart = -1, gapStart = -1, pendingLeftBound = 0;
        for (int x = 0; x < bw; ++x) {
            if (colInk[size_t(x)] > 0) {
                if (segStart < 0) {
                    segStart = x;
                    pendingLeftBound = std::max(0, x - std::max(2, inkH / 5));
                } else if (gapStart >= 0) {
                    int cutLeftEnd = gapStart, cutRightStart = x;
                    if (gapStart - segStart >= 4 && segments.size() + 1 < 8 &&
                        analyzeGapBoundary(segStart, gapStart, x, cutLeftEnd, cutRightStart)) {
                        segments.push_back({pendingLeftBound, cutLeftEnd});
                        segStart = x;
                        pendingLeftBound = std::min(x, cutRightStart);
                    }
                }
                gapStart = -1;
            } else if (segStart >= 0 && gapStart < 0) {
                gapStart = x;
            }
        }
        if (segStart >= 0) {
            const int segEnd = gapStart >= 0 ? gapStart : bw;
            if (segEnd - segStart >= 4) {
                const int padX = std::max(2, inkH / 5);
                segments.push_back({pendingLeftBound, std::min(bw, segEnd + padX)});
            }
        }
        if (segments.size() <= 1) {
            pushSplit(trimGeometricAffixes(rect), {}, boxScore);
        } else {
            for (const auto& seg : segments) {
                const LONG subLeft = rect.left + seg.left;
                const LONG subRight = rect.left + seg.right;
                if (subRight - subLeft >= 4) {
                    // Tighten vertical bounds per split segment so a smaller side label separated from
                    // a tall KPI number carries its own exact ink height rather than the tall box height.
                    LONG subTop = rect.top, subBot = rect.bottom;
                    int segMinY = rect.bottom, segMaxY = rect.top;
                    for (int gx = seg.left; gx < seg.right; ++gx) {
                        const int px = rect.left + gx;
                        const auto& tb = tileBg[size_t(std::min(numTiles - 1, gx / kTileW))];
                        for (int py = rect.top; py < rect.bottom; ++py) {
                            const auto* p = &image.bgra[(size_t(py) * image.width + px) * 4];
                            if (std::abs(int(p[2]) - tb.r) + std::abs(int(p[1]) - tb.g) +
                                    std::abs(int(p[0]) - tb.b) >=
                                52) {
                                segMinY = std::min(segMinY, py);
                                segMaxY = std::max(segMaxY, py + 1);
                            }
                        }
                    }
                    if (segMaxY - segMinY >= 6) {
                        subTop = std::max<LONG>(rect.top, segMinY - 1);
                        subBot = std::min<LONG>(rect.bottom, segMaxY + 1);
                    }
                    pushSplit(trimGeometricAffixes({subLeft, subTop, subRight, subBot}), {}, boxScore);
                }
            }
        }
    }
    if (splitCandidates.size() > kMaxDetectedBoxes) {
        DiagnosticEvent("ocr_boxes_capped", {{"boxes", splitCandidates.size()}});
        std::nth_element(splitCandidates.begin(),
                         splitCandidates.begin() + static_cast<std::ptrdiff_t>(kMaxDetectedBoxes),
                         splitCandidates.end(),
                         [](const SplitCandidate& a, const SplitCandidate& b) {
                             if (a.avgScore != b.avgScore)
                                 return a.avgScore > b.avgScore;
                             if (a.area != b.area)
                                 return a.area > b.area;
                             return a.box.rect.top == b.box.rect.top
                                        ? a.box.rect.left < b.box.rect.left
                                        : a.box.rect.top < b.box.rect.top;
                         });
        splitCandidates.resize(kMaxDetectedBoxes);
    }
    std::vector<DetectedBox> splitBoxes;
    splitBoxes.reserve(splitCandidates.size());
    for (const auto& sc : splitCandidates)
        splitBoxes.push_back(sc.box);
    std::sort(splitBoxes.begin(), splitBoxes.end(),
              [](const DetectedBox& a, const DetectedBox& b) {
                  return a.rect.top == b.rect.top ? a.rect.left < b.rect.left : a.rect.top < b.rect.top;
              });
    return splitBoxes;
}
std::vector<RECT> Boxes(const Ort::Value& output, const Image& image, DbParams params = {}) {
    auto detected = BoxesWithObb(output, image, params);
    std::vector<RECT> boxes;
    boxes.reserve(detected.size());
    for (const auto& d : detected)
        boxes.push_back(d.rect);
    return boxes;
}
std::vector<std::pair<std::string, float>> DecodeBatch(const Ort::Value& output,
                                                       const std::vector<std::string>& alphabet,
                                                       int expectedBatch) {
    auto shape = output.GetTensorTypeAndShapeInfo().GetShape();
    if (shape.size() != 3 || shape[0] != expectedBatch || shape[1] < 1 ||
        shape[2] != int64_t(alphabet.size()))
        throw AppError("ocr", "Recognition dictionary mismatch");
    const float* data = output.GetTensorData<float>();
    const int64_t steps = shape[1], vocab = shape[2];
    std::vector<std::pair<std::string, float>> results;
    results.reserve(size_t(expectedBatch));
    for (int b = 0; b < expectedBatch; ++b) {
        const float* item = data + int64_t(b) * steps * vocab;
        std::string text;
        int64_t previous = -1;
        double confidence = 0;
        size_t count = 0;
        for (int64_t t = 0; t < steps; ++t) {
            const float* row = item + t * vocab;
            auto best = std::max_element(row, row + vocab);
            int64_t index = best - row;
            if (index && index != previous) {
                text += alphabet[size_t(index)];
                confidence += *best;
                ++count;
            }
            previous = index;
        }
        results.emplace_back(std::move(text), count ? float(confidence / count) : 0.f);
    }
    return results;
}
std::pair<std::string, float> Decode(const Ort::Value& output, const std::vector<std::string>& alphabet) {
    return std::move(DecodeBatch(output, alphabet, 1)[0]);
}
void AppendUtf8(std::string& out, char32_t code) {
    if (code < 0x80) {
        out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}
char32_t MirrorBidiBracket(char32_t code) {
    switch (code) {
    case U'(': return U')';
    case U')': return U'(';
    case U'[': return U']';
    case U']': return U'[';
    case U'{': return U'}';
    case U'}': return U'{';
    case U'<': return U'>';
    case U'>': return U'<';
    case 0x00AB: return 0x00BB;
    case 0x00BB: return 0x00AB;
    default: return code;
    }
}
bool IsStrongLtrCodePoint(char32_t code) {
    return (code >= U'A' && code <= U'Z') || (code >= U'a' && code <= U'z') ||
           (code >= 0x00C0 && code <= 0x024F) || (code >= 0x0370 && code <= 0x052F) ||
           (code >= 0x0900 && code <= 0x0EFF) || (code >= 0x1E00 && code <= 0x1EFF) ||
           (code >= 0x2E80 && code <= 0x9FFF) || (code >= 0xAC00 && code <= 0xD7AF);
}
bool IsNumberCodePoint(char32_t code) {
    return (code >= U'0' && code <= U'9') || (code >= 0x0660 && code <= 0x0669) ||
           (code >= 0x06F0 && code <= 0x06F9);
}
bool HasGreekScript(std::string_view utf8) {
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if ((code >= 0x0370 && code <= 0x03FF) || (code >= 0x1F00 && code <= 0x1FFF))
            return true;
    }
    return false;
}
bool HasGreekWord(std::string_view utf8) {
    int count = 0;
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if ((code >= 0x0370 && code <= 0x03FF) || (code >= 0x1F00 && code <= 0x1FFF)) {
            if (++count >= 2)
                return true;
        }
    }
    return false;
}
bool HasCjkOrKanaOrHangul(std::string_view utf8) {
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if ((code >= 0x2E80 && code <= 0x9FFF) || (code >= 0xAC00 && code <= 0xD7AF) ||
            (code >= 0xF900 && code <= 0xFAFF))
            return true;
    }
    return false;
}
bool HasAnyLetterOrCjk(std::string_view utf8) {
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if (IsStrongLtrCodePoint(code) || IsRtlCodePoint(code) || (code >= 0x3040 && code <= 0x30FF))
            return true;
    }
    return false;
}
bool IsPureAsciiNumber(std::string_view utf8) {
    bool hasDigit = false;
    for (unsigned char ch : utf8) {
        if (ch >= '0' && ch <= '9') {
            hasDigit = true;
        } else if (ch != ' ' && ch != '\t' && ch != ',' && ch != '.' && ch != '+' && ch != '-' &&
                   ch != ':' && ch != '/' && ch != '%') {
            return false;
        }
    }
    return hasDigit;
}
bool IsKnownMixedCaseToken(std::string_view word) {
    static constexpr std::string_view kKnown[]{
        "KiB", "MiB", "GiB", "TiB", "PiB", "kHz", "MHz", "GHz", "mAh", "kWh",
        "mWs", "iOS", "macOS", "iPadOS", "tvOS", "watchOS", "dBm", "eBay", "mV", "kW", "mW"};
    for (auto token : kKnown)
        if (word == token)
            return true;
    return false;
}
bool HasCyrillicScript(std::string_view utf8) {
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if (code >= 0x0400 && code <= 0x052F)
            return true;
    }
    return false;
}
bool HasLatinLetters(std::string_view utf8) {
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if ((code >= U'A' && code <= U'Z') || (code >= U'a' && code <= U'z') ||
            (code >= 0x00C0 && code <= 0x024F) || (code >= 0x1E00 && code <= 0x1EFF))
            return true;
    }
    return false;
}
size_t CountLatinDiacritics(std::string_view utf8) {
    size_t count = 0;
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if (((code >= 0x00C0 && code <= 0x024F) && code != 0x00D7 && code != 0x00F7) ||
            (code >= 0x1E00 && code <= 0x1EFF))
            ++count;
    }
    return count;
}
bool HasLatinDiacritic(std::string_view utf8) {
    return CountLatinDiacritics(utf8) > 0;
}
bool HasArabicScript(std::string_view utf8) {
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if ((code >= 0x0600 && code <= 0x06FF) || (code >= 0x0750 && code <= 0x077F) ||
            (code >= 0x08A0 && code <= 0x08FF))
            return true;
    }
    return false;
}
// PP-OCRv6_rec_small maps Cyrillic letters onto visually similar ASCII letters (e.g. В->B, Т->T,
// М->M, р->p, и->u, с->c), producing words with mid-word lowercase->uppercase jumps like "IpuBeT".
// Distinguish genuine multi-jump / terminal-uppercase Cyrillic artifacts from normal English camelCase
// identifiers (e.g. "SkipTests", "LeBrain", "GitHub") and standard SI units ("MiB").
bool LooksLikeMisreadCyrillic(std::string_view utf8) {
    size_t cjkCount = 0;
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if ((code >= 0x3040 && code <= 0x30FF) || (code >= 0x4E00 && code <= 0x9FFF) ||
            (code >= 0xAC00 && code <= 0xD7AF))
            ++cjkCount;
    }
    if (cjkCount >= 2)
        return false;
    int strongWords = 0, mildCamelWords = 0;
    for (size_t i = 0; i < utf8.size();) {
        const auto isAsciiAlpha = [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        };
        if (!isAsciiAlpha(static_cast<unsigned char>(utf8[i]))) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < utf8.size() && isAsciiAlpha(static_cast<unsigned char>(utf8[i])))
            ++i;
        const std::string_view word = utf8.substr(start, i - start);
        if (word.size() < 3 || IsKnownMixedCaseToken(word))
            continue;
        bool seenLower = false;
        int jumps = 0;
        size_t lastJumpPos = 0;
        for (size_t k = 0; k < word.size(); ++k) {
            const bool upper = word[k] >= 'A' && word[k] <= 'Z';
            if (!upper) {
                seenLower = true;
            } else if (seenLower) {
                ++jumps;
                lastJumpPos = k;
                seenLower = false;
            }
        }
        if (jumps == 0)
            continue;
        const size_t tailAfterJump = word.size() - 1 - lastJumpPos;
        const bool endsUpper = word.back() >= 'A' && word.back() <= 'Z';
        if (jumps >= 2 || endsUpper || (tailAfterJump <= 1 && word.size() >= 4))
            ++strongWords;
        else
            ++mildCamelWords;
    }
    return strongWords >= 1 || mildCamelWords >= 3;
}
// Arabic CTC recognition runs left-to-right across the image, producing visual order.
// Applying UBA L2/L4 converts visual order back to logical reading order while keeping
// embedded numbers, Latin runs, and combining marks intact.
std::string ReorderVisualToLogical(std::string_view utf8) {
    if (!HasRtlScript(utf8))
        return std::string(utf8);
    struct Cluster {
        std::vector<char32_t> codes;
        int dir{-1}; // 1=RTL, 0=LTR, 2=Number, -1=Neutral
        int level{0};
    };
    std::vector<Cluster> clusters;
    for (size_t i = 0; i < utf8.size();) {
        const char32_t code = NextCodePoint(utf8, i);
        if (IsCombiningMark(code) && !clusters.empty()) {
            clusters.back().codes.push_back(code);
            continue;
        }
        int dir = -1;
        if (IsNumberCodePoint(code))
            dir = 2;
        else if (IsRtlCodePoint(code))
            dir = 1;
        else if (IsStrongLtrCodePoint(code))
            dir = 0;
        clusters.push_back({{code}, dir, 0});
    }
    if (clusters.empty())
        return {};
    bool baseRtl = true;
    for (const auto& c : clusters) {
        if (c.dir == 1) {
            baseRtl = true;
            break;
        }
        if (c.dir == 0) {
            baseRtl = false;
            break;
        }
    }
    const int baseDir = baseRtl ? 1 : 0;
    auto effDir = [&](int dir) { return dir == 2 ? 1 : dir; };
    for (size_t i = 0; i < clusters.size();) {
        if (clusters[i].dir != -1) {
            ++i;
            continue;
        }
        size_t j = i + 1;
        while (j < clusters.size() && clusters[j].dir == -1)
            ++j;
        const int left = i > 0 ? (clusters[i - 1].dir == 2 && !baseRtl ? 0 : effDir(clusters[i - 1].dir)) : baseDir;
        const int right =
            j < clusters.size() ? (clusters[j].dir == 2 && !baseRtl ? 0 : effDir(clusters[j].dir)) : baseDir;
        const int resolved = (left == right) ? left : baseDir;
        for (size_t k = i; k < j; ++k)
            clusters[k].dir = resolved;
        i = j;
    }
    for (auto& c : clusters) {
        if (c.dir == 1)
            c.level = 1;
        else if (c.dir == 2)
            c.level = 2;
        else
            c.level = baseRtl ? 2 : 0;
        if ((c.level & 1) != 0 && c.codes.size() == 1)
            c.codes[0] = MirrorBidiBracket(c.codes[0]);
    }
    for (int lvl = 2; lvl >= 1; --lvl) {
        for (size_t i = 0; i < clusters.size();) {
            if (clusters[i].level < lvl) {
                ++i;
                continue;
            }
            size_t j = i + 1;
            while (j < clusters.size() && clusters[j].level >= lvl)
                ++j;
            std::reverse(clusters.begin() + i, clusters.begin() + j);
            i = j;
        }
    }
    std::string out;
    out.reserve(utf8.size());
    for (const auto& c : clusters)
        for (char32_t code : c.codes)
            AppendUtf8(out, code);
    return out;
}
// Text-line orientation is a 0/180 classification. RapidOCR applies cls_thresh=0.9,
// so a weak 180-degree preference keeps the crop as detected.
float UpsideDownScore(const float* data) {
    const float margin = data[0] - data[1];
    if (margin > 30.f)
        return 0.f;
    return 1.f / (1.f + std::exp(margin));
}
double BoxAspect(const RECT& box) {
    const int w = std::max(0, Width(box));
    const int h = std::max(0, Height(box));
    return std::clamp(double(std::max(w, h)) / double(std::max(1, std::min(w, h))), 1.0, 48.0);
}
std::chrono::seconds RecognitionTimeoutFromStats(size_t boxCount, double aspectSum) {
    const size_t extraCount = boxCount > 60 ? ((boxCount - 60) + 3) / 4 : size_t{0};
    const size_t extraAspect =
        aspectSum > 600.0 ? static_cast<size_t>(std::ceil((aspectSum - 600.0) / 45.0)) : size_t{0};
    return std::chrono::seconds(
        static_cast<long long>(30 + std::min<size_t>(210, std::max(extraCount, extraAspect))));
}
std::chrono::seconds RecognitionTimeout(const std::vector<RECT>& boxes) {
    double aspectSum = 0.0;
    for (const RECT& box : boxes)
        aspectSum += BoxAspect(box);
    return RecognitionTimeoutFromStats(boxes.size(), aspectSum);
}
std::chrono::seconds RecognitionTimeout(const std::vector<DetectedBox>& boxes) {
    double aspectSum = 0.0;
    for (const DetectedBox& box : boxes)
        aspectSum += BoxAspect(box.rect);
    return RecognitionTimeoutFromStats(boxes.size(), aspectSum);
}
struct TimeoutGuard {
    std::atomic<bool> timedOut{false};
    std::mutex mutex;
    std::condition_variable_any cv;
    std::chrono::steady_clock::time_point start{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point deadline;
    std::jthread thread;
    explicit TimeoutGuard(Ort::RunOptions& run, std::chrono::seconds limit = std::chrono::seconds(15))
        : deadline(start + limit),
          thread([this, &run](std::stop_token done) {
              std::unique_lock lock(mutex);
              while (!done.stop_requested()) {
                  const auto target = deadline;
                  if (!cv.wait_until(lock, done, target, [&] { return deadline != target; }) &&
                      !done.stop_requested() && std::chrono::steady_clock::now() >= deadline) {
                      timedOut = true;
                      run.SetTerminate();
                      return;
                  }
              }
          }) {}
    void Extend(std::chrono::seconds limit) {
        {
            std::lock_guard lock(mutex);
            const auto next = start + limit;
            if (next > deadline)
                deadline = next;
        }
        cv.notify_all();
    }
    void ExtendFromNow(std::chrono::seconds limit) {
        {
            std::lock_guard lock(mutex);
            deadline = std::max(deadline, std::chrono::steady_clock::now() + limit);
        }
        cv.notify_all();
    }
};
} // namespace
std::vector<TextLine> RecognizeBundled(const Image& image, int mode, std::stop_token stop, bool geometryOnly,
                                       bool preserveGeometry, bool retainLowConfidenceText,
                                       const std::vector<RECT>* precomputedBoxes,
                                       const std::vector<TextLine>* precomputedLines) {
    if (!ValidOcrMode(mode))
        throw AppError("ocr", "Invalid OCR mode");
    geometryOnly = geometryOnly || mode == OcrAuto || mode == OcrDirectVision;
    static std::timed_mutex mutex;
    std::unique_lock lock(mutex, std::defer_lock);
    while (!lock.try_lock_for(std::chrono::milliseconds(20)))
        CheckStop(stop);
    CheckStop(stop);
    // Scope sessions to this OCR request; success, cancellation and failure all
    // release weights, execution buffers and worker threads before network I/O.
    const bool needDetector = !precomputedLines && !precomputedBoxes;
    std::unique_ptr<Engine> engine;
    if (needDetector) {
        DiagnosticSpan loading("ocr_detector_load");
        engine = std::make_unique<Engine>(true);
        loading.End("ok", {{"model", engine->detectorVariant}});
    } else {
        engine = std::make_unique<Engine>(false);
    }
    CheckStop(stop);
    Ort::RunOptions run;
    std::stop_callback cancel(stop, [&] { run.SetTerminate(); });
    TimeoutGuard watchdog(run);
    try {
        float scale = std::min(1.f, 1600.f / std::max(image.width, image.height));
        int w = std::max(32, int(std::round(image.width * scale / 32)) * 32),
            h = std::max(32, int(std::round(image.height * scale / 32)) * 32);
        std::vector<RECT> boxes;
        std::vector<OrientedBox> obbs;
        if (precomputedLines) {
            boxes.reserve(precomputedLines->size());
            obbs.reserve(precomputedLines->size());
            for (const auto& ln : *precomputedLines) {
                boxes.push_back(ln.rect);
                obbs.push_back(ln.obb);
            }
            engine->detector.reset();
        } else if (precomputedBoxes) {
            // The routing pass already detected this page; repeating the detector would add its cost to
            // every horizontal page for boxes that are byte identical.
            boxes = *precomputedBoxes;
            obbs.resize(boxes.size());
            engine->detector.reset();
        } else {
            // Very thin strips (e.g. single-line code/banner crops <= 64 px tall or wide) collapse
            // to a single row/column in DBNet's stride-32 feature map and miss the interior of the
            // line. Symmetrically edge-pad thin images to >= 160 px before running detection, then
            // translate boxes back to original image coordinates.
            const bool needThinPad = std::min(image.width, image.height) < 128;
            Image paddedImg;
            int padLeft = 0, padTop = 0;
            const Image* detSrc = &image;
            if (needThinPad && image.bgra.size() == size_t(image.width) * size_t(image.height) * 4) {
                const int detW = std::max(image.width, 160);
                const int detH = std::max(image.height, 160);
                padLeft = (detW - image.width) / 2;
                padTop = (detH - image.height) / 2;
                paddedImg.width = detW;
                paddedImg.height = detH;
                paddedImg.bgra.resize(size_t(detW) * size_t(detH) * 4);
                for (int dy = 0; dy < detH; ++dy) {
                    const int sy = std::clamp(dy - padTop, 0, image.height - 1);
                    const auto* srcRow = &image.bgra[size_t(sy) * size_t(image.width) * 4];
                    auto* dstRow = &paddedImg.bgra[size_t(dy) * size_t(detW) * 4];
                    for (int dx = 0; dx < detW; ++dx) {
                        const int sx = std::clamp(dx - padLeft, 0, image.width - 1);
                        std::memcpy(dstRow + size_t(dx) * 4, srcRow + size_t(sx) * 4, 4);
                    }
                }
                detSrc = &paddedImg;
                scale = std::min(1.f, 1600.f / std::max(detSrc->width, detSrc->height));
                w = std::max(32, int(std::round(detSrc->width * scale / 32)) * 32);
                h = std::max(32, int(std::round(detSrc->height * scale / 32)) * 32);
            }
            DiagnosticSpan detection("ocr_detect", {{"width", w}, {"height", h}});
            auto input = Tensor(*detSrc, {0, 0, detSrc->width, detSrc->height}, w, h, w, true);
            auto det = engine->detector->Run(input, w, h, run);
            auto detected = BoxesWithObb(det, *detSrc);
            boxes.reserve(detected.size());
            obbs.reserve(detected.size());
            for (auto& d : detected) {
                if (needThinPad) {
                    OffsetRect(&d.rect, -padLeft, -padTop);
                    d.rect.left = std::clamp<LONG>(d.rect.left, 0, image.width);
                    d.rect.top = std::clamp<LONG>(d.rect.top, 0, image.height);
                    d.rect.right = std::clamp<LONG>(d.rect.right, 0, image.width);
                    d.rect.bottom = std::clamp<LONG>(d.rect.bottom, 0, image.height);
                    if (Width(d.rect) < 4 || Height(d.rect) < 4)
                        continue;
                    if (d.obb.valid()) {
                        d.obb.centerX -= float(padLeft);
                        d.obb.centerY -= float(padTop);
                    }
                }
                boxes.push_back(d.rect);
                obbs.push_back(d.obb);
            }
            detection.End("ok", {{"boxes", boxes.size()}});
        }
        // Detection and recognition never need their weights or tensors concurrently.
        engine->detector.reset();
        CheckStop(stop);
        std::vector<TextLine> lines;
        if (geometryOnly) {
            for (size_t i = 0; i < boxes.size(); ++i)
                lines.push_back({boxes[i], " ", 0.f, obbs[i]});
            return lines;
        }
        if (boxes.empty())
            return lines;
        watchdog.ExtendFromNow(RecognitionTimeout(boxes));
        // Orientation classification runs once per detected line; unavailable or
        // unusable weights leave every line in its detected direction.
        std::vector<bool> upsideDown(boxes.size());
        {
            DiagnosticSpan orientation("ocr_orientation");
            const size_t detected = boxes.size();
            size_t flipped = 0;
            bool classified = false;
            try {
                if (auto* classifier = engine->Classifier()) {
                    const int maxBatch = classifier->SupportsBatch() ? 16 : 1;
                    for (size_t start = 0; start < boxes.size();) {
                        CheckStop(stop);
                        const int batch = int(std::min<size_t>(size_t(maxBatch), boxes.size() - start));
                        bool done = false;
                        for (int attempt = 0; attempt < 2 && !done; ++attempt) {
                            const int height = engine->orientationHeight, width = engine->orientationWidth;
                            try {
                                const size_t plane = size_t(width) * size_t(height) * 3;
                                std::vector<float> batchPixels(size_t(batch) * plane);
                                for (int b = 0; b < batch; ++b) {
                                    auto single =
                                        Tensor(image, boxes[start + size_t(b)], width, height, width, false);
                                    std::memcpy(batchPixels.data() + size_t(b) * plane, single.data(),
                                                plane * sizeof(float));
                                }
                                auto output = classifier->RunBatch(batchPixels, batch, width, height, run);
                                auto shape = output.GetTensorTypeAndShapeInfo().GetShape();
                                if (shape.size() != 2 || shape[0] != batch || shape[1] != 2)
                                    throw AppError("ocr", "Invalid orientation output");
                                const float* data = output.GetTensorData<float>();
                                for (int b = 0; b < batch; ++b) {
                                    upsideDown[start + size_t(b)] = UpsideDownScore(data + size_t(b) * 2) >= .9f;
                                    flipped += upsideDown[start + size_t(b)];
                                }
                                // Lock the working geometry so later lines skip the fallback.
                                engine->orientationShapeKnown = true;
                                done = true;
                            } catch (const Ort::Exception&) {
                                // An unknown exported geometry falls back once to the
                                // PaddleOCR 48x192 text-line classifier layout.
                                if (engine->orientationShapeKnown || (height == 48 && width == 192))
                                    throw;
                                engine->orientationHeight = 48;
                                engine->orientationWidth = 192;
                            }
                        }
                        start += size_t(batch);
                    }
                    classified = true;
                }
            } catch (const std::exception&) {
                CheckStop(stop);
                std::fill(upsideDown.begin(), upsideDown.end(), false);
                flipped = 0;
                classified = false;
                DiagnosticEvent("ocr_fallback", {{"reason", "classifier_failed"}});
            }
            engine->classifier.reset();
            if (classified)
                orientation.End("ok", {{"boxes", detected}});
            else
                orientation.End("skipped");
        }
        CheckStop(stop);
        auto recognize = [&](Model& model, RECT box, OrientedBox obb, bool rotated, bool rtlOrder) {
            CheckStop(stop);
            const int inputHeight = model.InputHeight(48);
            const int fixedWidth = model.InputWidth();
            if (obb.valid()) {
                const bool vertical = obb.height > obb.width * 1.5f;
                const float spanW = vertical ? obb.height : obb.width;
                const float spanH = vertical ? obb.width : obb.height;
                int contentWidth = fixedWidth;
                if (fixedWidth <= 0)
                    contentWidth = std::max(8, int(std::ceil(float(inputHeight) * spanW / std::max(1.f, spanH))));
                if (contentWidth <= 4096) {
                    const int width = fixedWidth > 0 ? fixedWidth : std::max(320, contentWidth);
                    auto pixels = OrientedTensor(image, obb, width, inputHeight, contentWidth, vertical);
                    auto output = model.Run(pixels, width, inputHeight, run);
                    auto [text, score] = Decode(output, model.alphabet);
                    if (rtlOrder && !text.empty())
                        text = ReorderVisualToLogical(text);
                    return TextLine{box, std::move(text), score, obb};
                }
            }
            const bool tall = Height(box) > Width(box) * 3 / 2;
            auto attempt = [&](bool vertical, bool quarter, int blocks) {
                // Float arithmetic keeps the aspect-ratio width bit-identical to the original mobile
                // preprocessing; integer division would drop a pixel.
                int contentWidth = fixedWidth;
                if (fixedWidth <= 0) {
                    if (vertical)
                        contentWidth = std::max(8, inputHeight * blocks);
                    else if (quarter)
                        contentWidth =
                            std::max(8, int(std::ceil(float(inputHeight) * Height(box) / Width(box))));
                    else
                        contentWidth =
                            std::max(8, int(std::ceil(float(inputHeight) * Width(box) / Height(box))));
                }
                if (contentWidth > 4096)
                    return TextLine{box, " ", 0.f};
                const int width = fixedWidth > 0 ? fixedWidth : std::max(320, contentWidth);
                auto pixels = Tensor(image, box, width, inputHeight, contentWidth, false,
                                     rotated && !vertical && !quarter, vertical, quarter, blocks);
                auto output = model.Run(pixels, width, inputHeight, run);
                auto [text, score] = Decode(output, model.alphabet);
                if (rtlOrder && !text.empty())
                    text = ReorderVisualToLogical(text);
                return TextLine{box, std::move(text), score};
            };
            if (!tall)
                return attempt(false, false, 1);
            // The column reading needs a block count, and the box margin makes the direct ratio of
            // height to width read low. A few candidates cover the usual character sizes, and the
            // strongest reading wins.
            const int ratio = std::max(1, int(std::lround(double(Height(box)) / std::max(1, Width(box)))));
            const int candidates[]{ratio, ratio + 1, ratio + 2,
                                   std::max(1, int(std::lround(double(Height(box)) /
                                                               std::max(1.0, Width(box) * 1.4))))};
            TextLine best{box, "", 0.f};
            for (int blocks : candidates) {
                auto line = attempt(true, false, blocks);
                if (line.confidence > best.confidence)
                    best = std::move(line);
            }
            if (best.confidence >= .5f)
                return best;
            // A line turned a quarter reads differently from a column of upright characters.
            auto turned = attempt(false, true, 1);
            return turned.confidence > best.confidence ? turned : best;
        };
        struct RecTask {
            RECT box{};
            OrientedBox obb{};
            bool rotated{};
        };
        auto recognizeBatch = [&](Model& model, const std::vector<RecTask>& tasks, bool rtlOrder) {
            std::vector<TextLine> out(tasks.size());
            if (tasks.empty())
                return out;
            const int inputHeight = model.InputHeight(48);
            const int fixedWidth = model.InputWidth();
            if (!model.SupportsBatch() || tasks.size() == 1) {
                for (size_t i = 0; i < tasks.size(); ++i)
                    out[i] = recognize(model, tasks[i].box, tasks[i].obb, tasks[i].rotated, rtlOrder);
                return out;
            }
            struct BatchEntry {
                size_t taskIdx{};
                int contentWidth{};
                int paddedWidth{};
                bool oriented{};
                bool verticalObb{};
            };
            std::vector<BatchEntry> entries;
            entries.reserve(tasks.size());
            for (size_t i = 0; i < tasks.size(); ++i) {
                const auto& t = tasks[i];
                if (t.obb.valid()) {
                    const bool vertical = t.obb.height > t.obb.width * 1.5f;
                    const float spanW = vertical ? t.obb.height : t.obb.width;
                    const float spanH = vertical ? t.obb.width : t.obb.height;
                    int contentWidth = fixedWidth;
                    if (fixedWidth <= 0)
                        contentWidth =
                            std::max(8, int(std::ceil(float(inputHeight) * spanW / std::max(1.f, spanH))));
                    if (contentWidth <= 4096) {
                        const int paddedWidth = fixedWidth > 0 ? fixedWidth : std::max(320, contentWidth);
                        entries.push_back({i, contentWidth, paddedWidth, true, vertical});
                        continue;
                    }
                }
                const bool tall = Height(t.box) > Width(t.box) * 3 / 2;
                if (tall) {
                    out[i] = recognize(model, t.box, t.obb, t.rotated, rtlOrder);
                    continue;
                }
                int contentWidth = fixedWidth;
                if (fixedWidth <= 0)
                    contentWidth =
                        std::max(8, int(std::ceil(float(inputHeight) * Width(t.box) / Height(t.box))));
                if (contentWidth > 4096) {
                    out[i] = TextLine{t.box, " ", 0.f};
                    continue;
                }
                const int paddedWidth = fixedWidth > 0 ? fixedWidth : std::max(320, contentWidth);
                entries.push_back({i, contentWidth, paddedWidth, false, false});
            }
            if (entries.empty())
                return out;
            std::stable_sort(entries.begin(), entries.end(),
                             [](const BatchEntry& a, const BatchEntry& b) { return a.paddedWidth < b.paddedWidth; });
            constexpr size_t kMaxRecBatch = 8;
            constexpr int kMaxBatchWidthSum = 4096;
            for (size_t bStart = 0; bStart < entries.size();) {
                CheckStop(stop);
                size_t bEnd = bStart + 1;
                const int minW = entries[bStart].paddedWidth;
                const int maxAllowedW = (minW * 5) / 4;
                while (bEnd < entries.size() && (bEnd - bStart) < kMaxRecBatch &&
                       entries[bEnd].paddedWidth <= maxAllowedW &&
                       int(bEnd - bStart + 1) * entries[bEnd].paddedWidth <= kMaxBatchWidthSum)
                    ++bEnd;
                const int batch = int(bEnd - bStart);
                const int batchW = entries[bEnd - 1].paddedWidth;
                const size_t plane = size_t(batchW) * size_t(inputHeight) * 3;
                std::vector<float> batchPixels(size_t(batch) * plane);
                for (int b = 0; b < batch; ++b) {
                    const auto& e = entries[bStart + size_t(b)];
                    const auto& t = tasks[e.taskIdx];
                    auto single =
                        e.oriented ? OrientedTensor(image, t.obb, batchW, inputHeight, e.contentWidth, e.verticalObb)
                                   : Tensor(image, t.box, batchW, inputHeight, e.contentWidth, false, t.rotated,
                                            false, false, 1);
                    std::memcpy(batchPixels.data() + size_t(b) * plane, single.data(), plane * sizeof(float));
                }
                auto output = model.RunBatch(batchPixels, batch, batchW, inputHeight, run);
                auto decoded = DecodeBatch(output, model.alphabet, batch);
                for (int b = 0; b < batch; ++b) {
                    const auto& e = entries[bStart + size_t(b)];
                    const auto& t = tasks[e.taskIdx];
                    auto [text, score] = std::move(decoded[size_t(b)]);
                    if (rtlOrder && !text.empty())
                        text = ReorderVisualToLogical(text);
                    out[e.taskIdx] = TextLine{t.box, std::move(text), score, e.oriented ? t.obb : OrientedBox{}};
                }
                bStart = bEnd;
            }
            return out;
        };
        try {
            auto quality = [](const TextLine& line) {
                double units = 0;
                for (size_t i = 0; i < line.text.size();) {
                    const char32_t code = NextCodePoint(line.text, i);
                    if (IsCombiningMark(code))
                        continue;
                    if ((code >= 0x2E80 && code <= 0x9FFF) || (code >= 0xAC00 && code <= 0xD7AF) ||
                        (code >= 0xF900 && code <= 0xFAFF) || (code >= 0xFF00 && code <= 0xFFEF))
                        units += .95;
                    else
                        units += .55;
                }
                const double coverage =
                    std::min(1., units * Height(line.rect) / std::max(1, Width(line.rect)));
                return float(line.confidence * (.6 + .4 * coverage));
            };
            std::vector<int> lineLanguages(boxes.size(), mode);
            bool triedRussian = false, triedGreek = false, triedLatin = false;
            auto pageNeedsLatinDiacriticRefine = [&]() {
                if (triedLatin)
                    return false;
                size_t diacriticLines = 0, cjkLines = 0;
                for (const auto& l : lines) {
                    if (HasLatinDiacritic(l.text))
                        ++diacriticLines;
                    if (HasCjkOrKanaOrHangul(l.text))
                        ++cjkLines;
                }
                return diacriticLines >= 1 && cjkLines * 2 <= lines.size();
            };
            auto lineNeedsRefine = [&](size_t i, bool needLatinRefine) {
                const float q = quality(lines[i]);
                if (q < .90f)
                    return true;
                if (!triedGreek && HasGreekWord(lines[i].text) && lineLanguages[i] != OcrGreek)
                    return true;
                if (!triedRussian && LooksLikeMisreadCyrillic(lines[i].text) &&
                    lineLanguages[i] != OcrRussian)
                    return true;
                if (needLatinRefine && HasLatinLetters(lines[i].text) &&
                    !HasCjkOrKanaOrHangul(lines[i].text) && lineLanguages[i] != OcrLatin)
                    return true;
                return false;
            };
            auto acceptCandidate = [&](size_t idx, TextLine&& cand, int language) {
                const float newQ = quality(cand);
                const float oldQ = quality(lines[idx]);
                // Never let the RTL Arabic recognizer overwrite a clean pure-ASCII/numeric token
                // (e.g. "2.1 ms", "14.2 ms") with a reversed or corrupted non-Arabic reading.
                if (language == OcrArabic && !HasArabicScript(cand.text) && oldQ >= .72f)
                    return;
                const bool upgradeCyrillic =
                    language == OcrRussian && LooksLikeMisreadCyrillic(lines[idx].text) &&
                    HasCyrillicScript(cand.text) && newQ >= oldQ - .05f;
                const bool upgradeGreek =
                    language == OcrGreek && HasGreekScript(lines[idx].text) &&
                    HasGreekScript(cand.text) && newQ >= oldQ - .03f;
                const bool upgradeLatinDiacritic =
                    language == OcrLatin &&
                    (CountLatinDiacritics(cand.text) > CountLatinDiacritics(lines[idx].text) ||
                     (HasGreekScript(lines[idx].text) && !HasGreekScript(cand.text) &&
                      HasLatinDiacritic(cand.text))) &&
                    newQ >= oldQ - .10f;
                if (newQ > oldQ || upgradeCyrillic || upgradeGreek || upgradeLatinDiacritic) {
                    lines[idx] = std::move(cand);
                    lineLanguages[idx] = language;
                }
            };
            auto isIconOrDigitNoise = [&](const TextLine& line) {
                if (lines.size() < 4)
                    return false;
                const int bw = Width(line.rect), bh = Height(line.rect);
                if (bw <= 36 && bh <= 36 && bw * 2 <= bh * 3 && !HasAnyLetterOrCjk(line.text))
                    return true;
                if (IsPureAsciiNumber(line.text) && line.confidence >= .60f)
                    return true;
                return false;
            };
            auto satisfied = [&] {
                if (pageNeedsLatinDiacriticRefine())
                    return false;
                double score = 0, weight = 0, lowWeight = 0;
                for (size_t i = 0; i < lines.size(); ++i) {
                    if ((!triedGreek && HasGreekWord(lines[i].text) && lineLanguages[i] != OcrGreek) ||
                        (!triedRussian && LooksLikeMisreadCyrillic(lines[i].text) &&
                         lineLanguages[i] != OcrRussian))
                        return false;
                    const double importance = double(std::max(1, Width(lines[i].rect)));
                    const float confidence = quality(lines[i]);
                    if (isIconOrDigitNoise(lines[i]))
                        continue;
                    score += confidence * importance;
                    weight += importance;
                    if (confidence < .72f)
                        lowWeight += importance;
                }
                if (weight <= 0.0)
                    return true;
                return score / std::max(1., weight) >= .88 && lowWeight <= weight * .10;
            };
            auto runAll = [&](int language) {
                if (language == OcrRussian)
                    triedRussian = true;
                if (language == OcrGreek)
                    triedGreek = true;
                DiagnosticSpan recognitionLoad("ocr_recognizer_load", {{"ocr_mode", language}});
                auto& model = engine->Recognizer(language);
                recognitionLoad.End("ok", {{"model", engine->recognizerVariant}});
                DiagnosticSpan recognition("ocr_recognize", {{"ocr_mode", language}});
                const bool rtl = language == OcrArabic;
                std::vector<size_t> toRun;
                std::vector<RecTask> tasks;
                toRun.reserve(boxes.size());
                tasks.reserve(boxes.size());
                const bool needLatinRefine =
                    mode == OcrLocalAuto && !lines.empty() && pageNeedsLatinDiacriticRefine();
                for (size_t i = 0; i < boxes.size(); ++i) {
                    if (mode == OcrLocalAuto && !lines.empty() && !lineNeedsRefine(i, needLatinRefine))
                        continue;
                    toRun.push_back(i);
                    tasks.push_back({boxes[i], obbs[i], upsideDown[i]});
                }
                auto batchOut = recognizeBatch(model, tasks, rtl);
                recognition.End("ok", {{"recognized_lines", toRun.size()}});
                if (lines.empty()) {
                    lineLanguages.assign(boxes.size(), language);
                    lines = std::move(batchOut);
                } else {
                    for (size_t k = 0; k < toRun.size(); ++k)
                        acceptCandidate(toRun[k], std::move(batchOut[k]), language);
                }
            };
            if (mode != OcrLocalAuto) {
                runAll(mode);
            } else {
                const auto root = AppDirectory();
                std::error_code modelEc;
                const bool hasUnifiedModel =
                    std::filesystem::is_regular_file(root / L"models/rec-ja-server.onnx", modelEc);
                bool skippedPrimaryEnglish = false;
                if (hasUnifiedModel) {
                    runAll(OcrJapanese);
                } else {
                    bool ranPrimaryEnglish = false;
                    if (boxes.size() > 16) {
                        // Probe a strided representative sample first so dense CJK/non-Latin pages
                        // skip a full English pass before running the CJK recognizer.
                        std::vector<size_t> probePool;
                        probePool.reserve(boxes.size());
                        for (size_t i = 0; i < boxes.size(); ++i) {
                            const int bw = Width(boxes[i]), bh = Height(boxes[i]);
                            if (bw >= std::max(28, bh * 2) && bh >= 8)
                                probePool.push_back(i);
                        }
                        if (probePool.size() < 4) {
                            probePool.clear();
                            for (size_t i = 0; i < boxes.size(); ++i) {
                                if (Width(boxes[i]) >= 16 && Height(boxes[i]) >= 8)
                                    probePool.push_back(i);
                            }
                        }
                        if (probePool.empty()) {
                            for (size_t i = 0; i < boxes.size(); ++i)
                                probePool.push_back(i);
                        }
                        constexpr size_t kMaxEnglishProbes = 12;
                        const size_t probeCount = std::min(kMaxEnglishProbes, probePool.size());
                        std::vector<size_t> probeIndices;
                        probeIndices.reserve(probeCount);
                        if (probePool.size() <= probeCount) {
                            probeIndices = probePool;
                        } else {
                            for (size_t k = 0; k < probeCount; ++k) {
                                const size_t pos = (k * probePool.size()) / probeCount;
                                probeIndices.push_back(probePool[pos]);
                            }
                        }
                        DiagnosticSpan probeLoad("ocr_recognizer_load", {{"ocr_mode", OcrEnglish}});
                        auto& enModel = engine->Recognizer(OcrEnglish);
                        probeLoad.End("ok", {{"model", engine->recognizerVariant}});
                        DiagnosticSpan probeRec("ocr_recognize", {{"ocr_mode", OcrEnglish}});
                        std::vector<RecTask> probeTasks;
                        probeTasks.reserve(probeIndices.size());
                        for (size_t idx : probeIndices)
                            probeTasks.push_back({boxes[idx], obbs[idx], upsideDown[idx]});
                        auto probeOut = recognizeBatch(enModel, probeTasks, false);
                        probeRec.End("ok", {{"recognized_lines", probeIndices.size()}});
                        double weightedScore = 0.0, totalWeight = 0.0, fallbackScore = 0.0;
                        for (const auto& pl : probeOut) {
                            const float q = quality(pl);
                            fallbackScore += q;
                            const int bw = Width(pl.rect), bh = Height(pl.rect);
                            const bool iconNoise =
                                bw <= 36 && bh <= 36 && bw * 2 <= bh * 3 && !HasAnyLetterOrCjk(pl.text);
                            const bool pureNum = IsPureAsciiNumber(pl.text) && pl.confidence >= .60f;
                            if (iconNoise || pureNum)
                                continue;
                            const double boxW = double(std::max(1, bw));
                            weightedScore += double(q) * boxW;
                            totalWeight += boxW;
                        }
                        const double sampleQuality =
                            totalWeight > 0.0
                                ? (weightedScore / totalWeight)
                                : (probeOut.empty() ? 0.0 : fallbackScore / double(probeOut.size()));
                        if (sampleQuality >= .72) {
                            lines.reserve(boxes.size());
                            for (size_t i = 0; i < boxes.size(); ++i)
                                lines.push_back({boxes[i], "", 0.f, obbs[i]});
                            lineLanguages.assign(boxes.size(), OcrEnglish);
                            std::vector<unsigned char> probedMask(boxes.size(), 0);
                            for (size_t k = 0; k < probeIndices.size(); ++k) {
                                const size_t idx = probeIndices[k];
                                lines[idx] = std::move(probeOut[k]);
                                probedMask[idx] = 1;
                            }
                            std::vector<size_t> restIdx;
                            std::vector<RecTask> restTasks;
                            restIdx.reserve(boxes.size() - probeIndices.size());
                            restTasks.reserve(boxes.size() - probeIndices.size());
                            for (size_t i = 0; i < boxes.size(); ++i) {
                                if (probedMask[i])
                                    continue;
                                restIdx.push_back(i);
                                restTasks.push_back({boxes[i], obbs[i], upsideDown[i]});
                            }
                            if (!restTasks.empty()) {
                                DiagnosticSpan recognition("ocr_recognize", {{"ocr_mode", OcrEnglish}});
                                auto restOut = recognizeBatch(enModel, restTasks, false);
                                recognition.End("ok", {{"recognized_lines", restIdx.size()}});
                                for (size_t k = 0; k < restIdx.size(); ++k)
                                    lines[restIdx[k]] = std::move(restOut[k]);
                            }
                            ranPrimaryEnglish = true;
                        } else {
                            skippedPrimaryEnglish = true;
                        }
                    }
                    if (!ranPrimaryEnglish && !skippedPrimaryEnglish) {
                        runAll(OcrEnglish);
                        ranPrimaryEnglish = true;
                    }
                    if (!ranPrimaryEnglish || !satisfied())
                        runAll(OcrJapanese);
                }
                if (!satisfied()) {
                    const auto cascadeStart = std::chrono::steady_clock::now();
                    constexpr auto kAutoCascadeBudget = std::chrono::seconds(10);
                    const std::array<int, 8> probeOrder{OcrKorean,  OcrRussian, OcrGreek,
                                                        OcrThai,    OcrArabic,  OcrDevanagari,
                                                        OcrEnglish, OcrLatin};
                    for (int language : probeOrder) {
                        if (!hasUnifiedModel && language == OcrEnglish && !skippedPrimaryEnglish)
                            continue;
                        if (std::chrono::steady_clock::now() - cascadeStart >= kAutoCascadeBudget)
                            break;
                        if ((language == OcrKorean || language == OcrEnglish)
                                ? !FindModel(root, RecognizerCandidates(language)).has_value()
                                : !HasDedicatedRecognizer(root, language))
                            continue;
                        const bool needLatinRefine = pageNeedsLatinDiacriticRefine();
                        std::vector<size_t> uncertain;
                        bool anyLatin = false, anyGreek = false, anyCyrillicHint = false;
                        for (size_t i = 0; i < lines.size(); ++i) {
                            if (!lineNeedsRefine(i, needLatinRefine))
                                continue;
                            uncertain.push_back(i);
                            anyLatin = anyLatin || HasLatinLetters(lines[i].text);
                            anyGreek = anyGreek || HasGreekScript(lines[i].text);
                            anyCyrillicHint = anyCyrillicHint || LooksLikeMisreadCyrillic(lines[i].text);
                        }
                        if (uncertain.empty())
                            break;
                        if ((hasUnifiedModel && (language == OcrEnglish || language == OcrLatin) && !anyLatin) ||
                            (skippedPrimaryEnglish && language == OcrEnglish && !anyLatin))
                            continue;
                        if (language == OcrRussian)
                            triedRussian = true;
                        if (language == OcrGreek)
                            triedGreek = true;
                        if (language == OcrLatin)
                            triedLatin = true;
                        DiagnosticSpan recognitionLoad("ocr_recognizer_load", {{"ocr_mode", language}});
                        auto& model = engine->Recognizer(language);
                        recognitionLoad.End("ok", {{"model", engine->recognizerVariant}});
                        DiagnosticSpan recognition("ocr_recognize", {{"ocr_mode", language}});
                        const bool rtl = language == OcrArabic;
                        size_t recognized = 0;
                        if (uncertain.size() <= 4) {
                            std::vector<RecTask> tasks;
                            tasks.reserve(uncertain.size());
                            for (size_t idx : uncertain)
                                tasks.push_back({boxes[idx], obbs[idx], upsideDown[idx]});
                            auto batchOut = recognizeBatch(model, tasks, rtl);
                            recognized += tasks.size();
                            for (size_t k = 0; k < uncertain.size(); ++k)
                                acceptCandidate(uncertain[k], std::move(batchOut[k]), language);
                        } else {
                            // Probe up to 3 representative uncertain lines first so non-matching
                            // script models exit quickly without running every box on the page.
                            std::vector<size_t> ranked = uncertain;
                            std::stable_sort(ranked.begin(), ranked.end(), [&](size_t a, size_t b) {
                                const float qa = quality(lines[a]), qb = quality(lines[b]);
                                if ((qa < .80f) != (qb < .80f))
                                    return qa < .80f;
                                const long long areaA = 1LL * Width(boxes[a]) * Height(boxes[a]);
                                const long long areaB = 1LL * Width(boxes[b]) * Height(boxes[b]);
                                return areaA > areaB;
                            });
                            std::vector<size_t> probes;
                            for (size_t idx : ranked) {
                                if (Width(boxes[idx]) >= 20 && Height(boxes[idx]) >= 8)
                                    probes.push_back(idx);
                                if (probes.size() == 3)
                                    break;
                            }
                            if (probes.empty())
                                for (size_t k = 0; k < std::min<size_t>(3, ranked.size()); ++k)
                                    probes.push_back(ranked[k]);
                            std::vector<RecTask> probeTasks;
                            probeTasks.reserve(probes.size());
                            for (size_t idx : probes)
                                probeTasks.push_back({boxes[idx], obbs[idx], upsideDown[idx]});
                            auto probeOut = recognizeBatch(model, probeTasks, rtl);
                            recognized += probeTasks.size();
                            bool promoted = false;
                            for (size_t k = 0; k < probes.size(); ++k) {
                                const size_t idx = probes[k];
                                const float oldQ = quality(lines[idx]);
                                const std::string oldText = lines[idx].text;
                                auto& cand = probeOut[k];
                                const float newQ = quality(cand);
                                if ((newQ >= .75f && newQ > oldQ + .05f) ||
                                    (oldQ < .60f && newQ >= .68f) ||
                                    (language == OcrRussian && LooksLikeMisreadCyrillic(oldText) &&
                                     HasCyrillicScript(cand.text) && newQ >= oldQ - .05f) ||
                                    (language == OcrGreek && HasGreekScript(oldText) &&
                                     HasGreekScript(cand.text) && newQ >= oldQ - .03f) ||
                                    (language == OcrLatin &&
                                     CountLatinDiacritics(cand.text) > CountLatinDiacritics(oldText) &&
                                     newQ >= oldQ - .10f))
                                    promoted = true;
                                acceptCandidate(idx, std::move(cand), language);
                            }
                            if (promoted) {
                                std::vector<size_t> restIdx;
                                std::vector<RecTask> restTasks;
                                for (size_t idx : uncertain) {
                                    if (std::find(probes.begin(), probes.end(), idx) != probes.end())
                                        continue;
                                    restIdx.push_back(idx);
                                    restTasks.push_back({boxes[idx], obbs[idx], upsideDown[idx]});
                                }
                                auto restOut = recognizeBatch(model, restTasks, rtl);
                                recognized += restTasks.size();
                                for (size_t k = 0; k < restIdx.size(); ++k)
                                    acceptCandidate(restIdx[k], std::move(restOut[k]), language);
                            }
                        }
                        recognition.End("ok", {{"recognized_lines", recognized}});
                        if (satisfied())
                            break;
                    }
                }
                for (auto& line : lines)
                    line.confidence = quality(line);
                for (int language : {OcrEnglish, OcrJapanese, OcrKorean, OcrChinese, OcrLatin, OcrRussian,
                                     OcrThai, OcrArabic, OcrGreek, OcrDevanagari}) {
                    const auto count = std::count(lineLanguages.begin(), lineLanguages.end(), language);
                    if (count)
                        DiagnosticEvent("ocr_language_selected",
                                        {{"ocr_mode", language}, {"recognized_lines", count}});
                }
            }
            // Detach leading/trailing UI icons (bug, cloud, chat bubble, info badge, chevron) that DB
            // grouped into the same horizontal crop as adjacent button or label text.
            {
                DiagnosticSpan affixSpan("ocr_affix_trim");
                auto trimAscii = [](std::string_view s) {
                    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                        s.remove_prefix(1);
                    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
                        s.remove_suffix(1);
                    return s;
                };
                auto isBlank = [&](std::string_view s) { return trimAscii(s).empty(); };
                auto isTrailingPunct = [](char c) {
                    return c == '.' || c == '?' || c == '!' || c == ':' || c == ';' || c == ')' || c == ']' ||
                           c == '%' || c == '"' || c == '\'';
                };
                auto hasAlnum = [](std::string_view s) {
                    for (unsigned char c : s)
                        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80)
                            return true;
                    return false;
                };
                auto extractSpans = [&](RECT r, int& outInkH) {
                    struct InkSpan {
                        int x0{}, x1{};
                    };
                    std::vector<InkSpan> spans;
                    const int rw = Width(r), rh = Height(r);
                    outInkH = std::max(8, (rh * 3) / 5);
                    if (rw < 16 || rh < 8)
                        return spans;
                    std::array<size_t, 4096> hist{};
                    for (int y = r.top; y < r.bottom; ++y)
                        for (int x = r.left; x < r.right; ++x) {
                            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                            ++hist[(int(p[2] >> 4) << 8) | (int(p[1] >> 4) << 4) | int(p[0] >> 4)];
                        }
                    const int m = int(std::max_element(hist.begin(), hist.end()) - hist.begin());
                    const int br = ((m >> 8) & 15) * 16 + 8;
                    const int bg = ((m >> 4) & 15) * 16 + 8;
                    const int bb = (m & 15) * 16 + 8;
                    std::vector<int> colInk(size_t(rw), 0);
                    int minY = rh, maxY = 0;
                    for (int x = 0; x < rw; ++x) {
                        for (int y = 0; y < rh; ++y) {
                            const auto* p = &image.bgra[(size_t(r.top + y) * image.width + (r.left + x)) * 4];
                            if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) +
                                    std::abs(int(p[0]) - bb) >=
                                46) {
                                ++colInk[size_t(x)];
                                minY = std::min(minY, y);
                                maxY = std::max(maxY, y + 1);
                            }
                        }
                    }
                    if (maxY > minY)
                        outInkH = std::max(7, maxY - minY);
                    for (int x = 0; x < rw;) {
                        if (colInk[size_t(x)] == 0) {
                            ++x;
                            continue;
                        }
                        const int x0 = x;
                        int gap = 0;
                        while (x < rw) {
                            if (colInk[size_t(x)] > 0) {
                                gap = 0;
                                ++x;
                            } else if (gap == 0 && x + 1 < rw && colInk[size_t(x + 1)] > 0) {
                                gap = 1;
                                ++x;
                            } else {
                                break;
                            }
                        }
                        const int x1 = (x > x0 && colInk[size_t(x - 1)] == 0) ? x - 1 : x;
                        if (x1 > x0)
                            spans.push_back({x0, x1});
                    }
                    return spans;
                };
                auto isProtectedSemanticAffix = [&](std::string_view fullT, std::string_view bodyT,
                                                    bool trailing) -> bool {
                    if (bodyT == fullT || bodyT.empty() || fullT.size() <= bodyT.size())
                        return false;
                    auto stripSpaces = [](std::string_view sv) {
                        std::string out;
                        out.reserve(sv.size());
                        for (char ch : sv)
                            if (ch != ' ' && ch != '\t')
                                out.push_back(ch);
                        return out;
                    };
                    const std::string fullCompact = stripSpaces(fullT);
                    const std::string bodyCompact = stripSpaces(bodyT);
                    if (!trailing) {
                        std::string prefixStr;
                        if (fullT.size() > bodyT.size() &&
                            fullT.substr(fullT.size() - bodyT.size()) == bodyT) {
                            const auto rawPrefix = fullT.substr(0, fullT.size() - bodyT.size());
                            // Never chop the leading character off a single word (e.g. "W" from "White"
                            // or "※" from "※最大...") when attached without whitespace.
                            if (!rawPrefix.empty() && rawPrefix.back() != ' ' && rawPrefix.back() != '\t')
                                return true;
                            prefixStr = std::string(trimAscii(rawPrefix));
                        } else if (fullCompact.size() > bodyCompact.size() &&
                                   fullCompact.substr(fullCompact.size() - bodyCompact.size()) ==
                                       bodyCompact) {
                            prefixStr = fullCompact.substr(0, fullCompact.size() - bodyCompact.size());
                        } else {
                            return false;
                        }
                        if (prefixStr.empty())
                            return false;
                        // Single-letter English words ("I wrote...", "A guide...") are real text.
                        if (prefixStr == "I" || prefixStr == "A" || prefixStr == "a")
                            return true;
                        // Numeric prefix (e.g. "2,1 мс", "1. Overview") or CJK/Hangul/semantic markers ("※", "二、").
                        if (prefixStr.front() >= '0' && prefixStr.front() <= '9')
                            return true;
                        bool hasCjk = false, hasEnumPunct = false, hasIdeographicComma = false;
                        bool hasProtectedMarker = false;
                        for (size_t p = 0; p < prefixStr.size();) {
                            const char32_t cp = NextCodePoint(prefixStr, p);
                            if ((cp >= 0x3040 && cp <= 0x9FFF) || (cp >= 0xAC00 && cp <= 0xD7AF))
                                hasCjk = true;
                            if (cp == 0x3001)
                                hasIdeographicComma = true;
                            if (cp == 0x3001 || cp == U'.' || cp == U':' || cp == 0xFF1A)
                                hasEnumPunct = true;
                            if (cp == 0x203B || cp == 0x25C6 || cp == 0x25C7 || cp == 0x2605 ||
                                cp == 0x2606 || cp == 0x2022 || cp == 0x30FB || cp == 0x300C ||
                                cp == 0x300E || cp == 0x3010 || cp == U'(' || cp == U'[' || cp == U'#' ||
                                cp == U'$' || cp == U'@' || cp == U'-' || cp == U'+' || cp == 0x00B1)
                                hasProtectedMarker = true;
                        }
                        if (hasProtectedMarker || hasIdeographicComma ||
                            (hasCjk && (hasEnumPunct || prefixStr.size() <= 6)))
                            return true;
                        return false;
                    }
                    std::string suffixStr;
                    bool hadLeadingSpace = false;
                    if (fullT.size() > bodyT.size() && fullT.substr(0, bodyT.size()) == bodyT) {
                        const auto tailRaw = fullT.substr(bodyT.size());
                        hadLeadingSpace = !tailRaw.empty() && (tailRaw.front() == ' ' || tailRaw.front() == '\t');
                        suffixStr = std::string(trimAscii(tailRaw));
                    } else if (fullCompact.size() > bodyCompact.size() &&
                               fullCompact.substr(0, bodyCompact.size()) == bodyCompact) {
                        suffixStr = fullCompact.substr(bodyCompact.size());
                    } else {
                        return false;
                    }
                    if (suffixStr.empty())
                        return false;
                    // Version/series digit ("WinUI 3"), single uppercase designator ("Office PC C"),
                    // multi-letter Latin word ("Per-Tile Median Fill"), or any non-ASCII script word
                    // (e.g. Hangul "핵심 검증 항목", CJK, Cyrillic) is real text, never a UI icon.
                    size_t asciiLetters = 0;
                    for (size_t p = 0; p < suffixStr.size();) {
                        const char32_t cp = NextCodePoint(suffixStr, p);
                        if (cp >= U'0' && cp <= U'9')
                            return true;
                        if ((cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z'))
                            ++asciiLetters;
                        else if (cp >= 0x00C0 && cp != 0x00D7 && cp != 0x00F7 &&
                                 !(cp >= 0x2000 && cp <= 0x2BFF))
                            return true;
                    }
                    if (asciiLetters >= 2)
                        return true;
                    if (hadLeadingSpace && suffixStr.size() == 1 && suffixStr[0] >= 'A' && suffixStr[0] <= 'Z')
                        return true;
                    return false;
                };
                enum class BodyVerdict { Reject, Accept, NeedIcon };
                auto evaluateBodyOnly = [&](const TextLine& fullLine, const TextLine& bodyLine,
                                            bool trailing) -> BodyVerdict {
                    const auto fullT = trimAscii(fullLine.text);
                    const auto bodyT = trimAscii(bodyLine.text);
                    if (bodyT.empty() || bodyLine.confidence < .70f)
                        return BodyVerdict::Reject;
                    if (bodyT == fullT)
                        return BodyVerdict::Accept;
                    if (isProtectedSemanticAffix(fullT, bodyT, trailing))
                        return BodyVerdict::Reject;
                    if (trailing && !fullT.empty() && isTrailingPunct(fullT.back()) &&
                        (bodyT.empty() || bodyT.back() != fullT.back()))
                        return BodyVerdict::Reject;
                    const float fullRawConf = fullLine.confidence;
                    const float bodyQ = mode == OcrLocalAuto ? quality(bodyLine) : bodyLine.confidence;
                    if (bodyQ >= fullRawConf + .08f)
                        return BodyVerdict::Accept;
                    if (bodyQ >= fullRawConf - .06f)
                        return BodyVerdict::NeedIcon;
                    if (!trailing && fullT.size() > bodyT.size() &&
                        fullT.substr(fullT.size() - bodyT.size()) == bodyT) {
                        auto prefix = trimAscii(fullT.substr(0, fullT.size() - bodyT.size()));
                        if (!prefix.empty() && bodyLine.confidence >= .85f)
                            return BodyVerdict::NeedIcon;
                    }
                    if (trailing && !fullT.empty() && !isTrailingPunct(fullT.back()) &&
                        fullT.size() > bodyT.size() + 1 && fullT.substr(0, bodyT.size()) == bodyT &&
                        fullT[bodyT.size()] == ' ') {
                        auto suffix = trimAscii(fullT.substr(bodyT.size()));
                        if (!suffix.empty() && !hasAlnum(suffix) && bodyLine.confidence >= .82f)
                            return BodyVerdict::NeedIcon;
                    }
                    return BodyVerdict::Reject;
                };
                auto shouldDetach = [&](const TextLine& fullLine, const TextLine& iconLine,
                                        const TextLine& bodyLine, bool trailing) -> bool {
                    const auto fullT = trimAscii(fullLine.text);
                    const auto bodyT = trimAscii(bodyLine.text);
                    const auto iconT = trimAscii(iconLine.text);
                    if (bodyT.empty() || bodyLine.confidence < .70f)
                        return false;
                    if (bodyT == fullT)
                        return true;
                    if (isProtectedSemanticAffix(fullT, bodyT, trailing))
                        return false;
                    if (trailing && !fullT.empty() && isTrailingPunct(fullT.back()) &&
                        (bodyT.empty() || bodyT.back() != fullT.back()))
                        return false;
                    const float fullRawConf = fullLine.confidence;
                    const float bodyQ = mode == OcrLocalAuto ? quality(bodyLine) : bodyLine.confidence;
                    if ((iconT.empty() || iconLine.confidence < .68f) && bodyQ >= fullRawConf - .06f)
                        return true;
                    if (bodyQ >= fullRawConf + .08f)
                        return true;
                    // Detect hallucination instability on leading icons (e.g. full="Jo Auto" vs icon="gro").
                    if (!trailing && fullT.size() > bodyT.size() &&
                        fullT.substr(fullT.size() - bodyT.size()) == bodyT) {
                        auto prefix = trimAscii(fullT.substr(0, fullT.size() - bodyT.size()));
                        if (!prefix.empty() && !iconT.empty() && prefix[0] != iconT[0] &&
                            bodyLine.confidence >= .85f)
                            return true;
                    }
                    // Detach a trailing isolated non-alphanumeric symbol/arrow (e.g. '->' read as '+').
                    if (trailing && !fullT.empty() && !isTrailingPunct(fullT.back()) &&
                        fullT.size() > bodyT.size() + 1 && fullT.substr(0, bodyT.size()) == bodyT &&
                        fullT[bodyT.size()] == ' ') {
                        auto suffix = trimAscii(fullT.substr(bodyT.size()));
                        if (!suffix.empty() && !hasAlnum(suffix) && !hasAlnum(iconT) &&
                            bodyLine.confidence >= .82f)
                            return true;
                    }
                    return false;
                };
                const int loadedLang = engine->recognizerMode;
                auto langOf = [&](size_t idx) {
                    return (idx < lineLanguages.size() && lineLanguages[idx] != OcrLocalAuto)
                               ? lineLanguages[idx]
                               : (loadedLang > 0 ? loadedLang : OcrJapanese);
                };
                size_t totalCandidates = 0, totalDetached = 0;
                // Check trailing icon/chevron first so removing a wide trailing dropdown gap does
                // not skew inner-gap statistics when subsequently checking a leading icon.
                for (int pass : {1, 0}) {
                    struct AffixCand {
                        size_t idx{};
                        int lang{};
                        RECT iconRect{}, bodyRect{};
                    };
                    std::vector<AffixCand> candidates;
                    for (size_t i = 0; i < lines.size(); ++i) {
                        CheckStop(stop);
                        if (isBlank(lines[i].text) || lines[i].obb.valid())
                            continue;
                        RECT curBox = lines[i].rect;
                        const int bw = Width(curBox), bh = Height(curBox);
                        if (bw < 24 || bh < 10 || bh > 68 || bw <= bh)
                            continue;
                        int inkH = 12;
                        auto spans = extractSpans(curBox, inkH);
                        if (spans.size() < 2)
                            continue;
                        const int minIconGap = std::max(5, int(std::lround(inkH * .45f)));
                        const int maxIconW = std::max(22, int(std::lround(inkH * 1.85f)));
                        if (pass == 0) {
                            const int w0 = spans.front().x1 - spans.front().x0;
                            const int gap0 = spans[1].x0 - spans.front().x1;
                            const int restW = spans.back().x1 - spans[1].x0;
                            int medInner = 0;
                            if (spans.size() >= 3) {
                                std::vector<int> ig;
                                for (size_t k = 1; k + 1 < spans.size(); ++k)
                                    ig.push_back(spans[k + 1].x0 - spans[k].x1);
                                std::sort(ig.begin(), ig.end());
                                medInner = ig[ig.size() / 2];
                            }
                            if (w0 >= 4 && w0 <= maxIconW && gap0 >= minIconGap &&
                                restW >= std::max(12, int(inkH * .90f)) &&
                                (spans.size() == 2 || gap0 >= medInner + 2)) {
                                const LONG splitX = curBox.left + (spans.front().x1 + spans[1].x0) / 2;
                                const RECT iconRect{curBox.left, curBox.top,
                                                    std::min(curBox.right, curBox.left + spans.front().x1 + 3),
                                                    curBox.bottom};
                                const RECT bodyRect{std::max(curBox.left + spans.front().x1 + 2, splitX),
                                                    curBox.top, curBox.right, curBox.bottom};
                                if (Width(iconRect) >= 4 && Width(bodyRect) >= 8)
                                    candidates.push_back({i, langOf(i), iconRect, bodyRect});
                            }
                        } else {
                            const auto& lastS = spans.back();
                            const auto& prevS = spans[spans.size() - 2];
                            const int wLast = lastS.x1 - lastS.x0;
                            const int gapLast = lastS.x0 - prevS.x1;
                            const int bodyW = prevS.x1 - spans.front().x0;
                            int medInner = 0;
                            if (spans.size() >= 3) {
                                std::vector<int> ig;
                                for (size_t k = 0; k + 2 < spans.size(); ++k)
                                    ig.push_back(spans[k + 1].x0 - spans[k].x1);
                                std::sort(ig.begin(), ig.end());
                                medInner = ig[ig.size() / 2];
                            }
                            const int minTrailingGap = std::max(3, int(std::lround(inkH * .34f)));
                            const auto curT = trimAscii(lines[i].text);
                            const bool endsSentencePunct = !curT.empty() && isTrailingPunct(curT.back());
                            if (wLast >= 4 && wLast <= maxIconW && gapLast >= minTrailingGap &&
                                (!endsSentencePunct || gapLast >= minIconGap) &&
                                bodyW >= std::max(12, int(inkH * .90f)) &&
                                (spans.size() == 2 || gapLast >= medInner + 1)) {
                                const LONG splitX = curBox.left + (prevS.x1 + lastS.x0 + 1) / 2;
                                const RECT iconRect{std::max(curBox.left, curBox.left + lastS.x0 - 3),
                                                    curBox.top, curBox.right, curBox.bottom};
                                const RECT bodyRect{
                                    curBox.left, curBox.top,
                                    std::min({curBox.left + lastS.x0 - 2, splitX, curBox.left + prevS.x1 + 1}),
                                    curBox.bottom};
                                if (Width(iconRect) >= 4 && Width(bodyRect) >= 8)
                                    candidates.push_back({i, langOf(i), iconRect, bodyRect});
                            }
                        }
                    }
                    if (candidates.empty())
                        continue;
                    totalCandidates += candidates.size();
                    std::stable_sort(candidates.begin(), candidates.end(), [&](const AffixCand& a, const AffixCand& b) {
                        const bool ha = engine->HasRecognizer(a.lang), hb = engine->HasRecognizer(b.lang);
                        if (ha != hb)
                            return ha;
                        return a.lang < b.lang;
                    });
                    const bool trailing = pass == 1;
                    for (size_t gStart = 0; gStart < candidates.size();) {
                        const int lang = candidates[gStart].lang;
                        size_t gEnd = gStart + 1;
                        while (gEnd < candidates.size() && candidates[gEnd].lang == lang)
                            ++gEnd;
                        auto& activeModel = engine->Recognizer(lang);
                        const bool rtl = lang == OcrArabic;
                        std::vector<RecTask> bodyTasks;
                        bodyTasks.reserve(gEnd - gStart);
                        for (size_t k = gStart; k < gEnd; ++k)
                            bodyTasks.push_back({candidates[k].bodyRect, {}, upsideDown[candidates[k].idx]});
                        auto bodyResults = recognizeBatch(activeModel, bodyTasks, rtl);
                        std::vector<size_t> needIconPos;
                        std::vector<RecTask> iconTasks;
                        for (size_t k = gStart; k < gEnd; ++k) {
                            auto& bodyRes = bodyResults[k - gStart];
                            const size_t lineIdx = candidates[k].idx;
                            const auto verdict = evaluateBodyOnly(lines[lineIdx], bodyRes, trailing);
                            if (verdict == BodyVerdict::Accept) {
                                if (mode == OcrLocalAuto)
                                    bodyRes.confidence = quality(bodyRes);
                                lines[lineIdx] = std::move(bodyRes);
                                ++totalDetached;
                            } else if (verdict == BodyVerdict::NeedIcon) {
                                needIconPos.push_back(k);
                                iconTasks.push_back({candidates[k].iconRect, {}, upsideDown[lineIdx]});
                            }
                        }
                        if (!iconTasks.empty()) {
                            auto iconResults = recognizeBatch(activeModel, iconTasks, rtl);
                            for (size_t m = 0; m < needIconPos.size(); ++m) {
                                const size_t k = needIconPos[m];
                                const size_t lineIdx = candidates[k].idx;
                                auto& bodyRes = bodyResults[k - gStart];
                                if (shouldDetach(lines[lineIdx], iconResults[m], bodyRes, trailing)) {
                                    if (mode == OcrLocalAuto)
                                        bodyRes.confidence = quality(bodyRes);
                                    lines[lineIdx] = std::move(bodyRes);
                                    ++totalDetached;
                                }
                            }
                        }
                        gStart = gEnd;
                    }
                }
                affixSpan.End("ok", {{"candidates", totalCandidates}, {"detached", totalDetached}});
            }
        } catch (const std::exception&) {
            CheckStop(stop);
            if (!preserveGeometry)
                throw;
            DiagnosticEvent("ocr_fallback",
                            {{"reason", watchdog.timedOut ? "recognition_timeout" : "recognition_failed"},
                             {"boxes", boxes.size()},
                             {"recognized_lines", lines.size()}});
            // Recognition failure must not reload and rerun a detector that already succeeded.
            for (size_t i = lines.size(); i < boxes.size(); ++i)
                lines.push_back({boxes[i], " ", 0.f});
            for (auto& line : lines)
                if ((!retainLowConfidenceText && line.confidence < .65f) || line.text.empty()) {
                    line.text = " ";
                    line.confidence = 0.f;
                }
            return lines;
        }
        size_t rejected = 0;
        for (auto& line : lines)
            if ((!retainLowConfidenceText && line.confidence < .65f) || line.text.empty()) {
                ++rejected;
                line.text = " ";
                line.confidence = 0.f;
            }
        if (watchdog.timedOut)
            throw AppError("ocr", "OCR time limit exceeded");
        CheckStop(stop);
        // Low confidence must not silently constrain vision translation to incomplete OCR IDs.
        if (!preserveGeometry && rejected > std::max<size_t>(2, boxes.size() / 5))
            throw AppError("ocr", "OCR confidence insufficient");
        return lines;
    } catch (const Ort::Exception&) {
        CheckStop(stop);
        DiagnosticEvent("ocr_error", {{"reason", watchdog.timedOut ? "timeout" : "inference_failed"}});
        throw AppError("ocr", watchdog.timedOut ? "OCR time limit exceeded" : "Bundled OCR inference failed");
    }
}
bool MangaOcrAvailable() {
    std::error_code error;
    const auto root = AppDirectory();
    return std::filesystem::is_regular_file(root / L"models/manga_det.onnx", error) &&
           std::filesystem::is_regular_file(root / L"models/manga_rec.onnx", error) &&
           std::filesystem::is_regular_file(root / L"models/ppocrv6_dict.txt", error);
}
std::vector<TextLine> RecognizeMangaBundled(const Image& image, std::stop_token stop) {
    if (image.width <= 0 || image.height <= 0)
        return {};
    static std::timed_mutex mutex;
    std::unique_lock lock(mutex, std::defer_lock);
    while (!lock.try_lock_for(std::chrono::milliseconds(20)))
        CheckStop(stop);
    CheckStop(stop);
    auto engine = std::make_unique<Engine>(false);
    auto* detector = engine->MangaDetector();
    auto* recognizer = engine->MangaRecognizer();
    // A machine without the manga weights keeps the general engine; the caller routes accordingly.
    if (!detector || !recognizer)
        return {};
    Ort::RunOptions run;
    std::stop_callback cancel(stop, [&] { run.SetTerminate(); });
    TimeoutGuard watchdog(run);
    auto detection = DiagnosticSpan("ocr_detect_manga");
    try {
        // Official geometry: long side 960, or the pixel budget of a 3:4 page for long strips.
        const double longSide = double(std::max(image.width, image.height));
        const double shortSide = double(std::max(1, std::min(image.width, image.height)));
        double ratio = 960.0 / longSide;
        if (longSide / shortSide > 2.0)
            ratio = std::min(1.0, std::sqrt(0.75 * 960.0 * 960.0 /
                                            (double(image.width) * double(image.height))));
        const int w = std::max(32, int(std::round(image.width * ratio / 32)) * 32);
        const int h = std::max(32, int(std::round(image.height * ratio / 32)) * 32);
        auto input = Tensor(image, {0, 0, image.width, image.height}, w, h, w, true);
        auto det = detector->Run(input, w, h, run);
        auto boxes = BoxesWithObb(det, image, {.15f, .25f, 1.4f, 4});
        detection.End("ok", {{"boxes", boxes.size()}, {"width", w}, {"height", h}});
        engine->mangaDetector.reset();
        CheckStop(stop);
        std::vector<TextLine> lines;
        if (boxes.empty())
            return lines;
        watchdog.ExtendFromNow(RecognitionTimeout(boxes));
        auto recognition = DiagnosticSpan("ocr_recognize_manga");
        const int inputHeight = recognizer->InputHeight(48);
        const int fixedWidth = recognizer->InputWidth();
        for (const auto& detBox : boxes) {
            CheckStop(stop);
            const RECT box = detBox.rect;
            const OrientedBox obb = detBox.obb;
            // A column reads after a quarter turn, which is the orientation the weights expect.
            const bool vertical = obb.valid() ? (obb.height > obb.width) : (Height(box) > Width(box));
            const int spanWidth = obb.valid() ? int(std::lround(vertical ? obb.height : obb.width))
                                              : (vertical ? Height(box) : Width(box));
            const int spanHeight = obb.valid() ? int(std::lround(vertical ? obb.width : obb.height))
                                               : (vertical ? Width(box) : Height(box));
            int contentWidth = fixedWidth;
            if (contentWidth <= 0)
                contentWidth = std::max(16, int(std::round(48.0 * spanWidth / std::max(1, spanHeight))));
            if (contentWidth > 4096)
                continue;
            auto pixels = obb.valid()
                              ? OrientedTensor(image, obb, contentWidth, inputHeight, contentWidth, vertical)
                              : Tensor(image, box, contentWidth, inputHeight, contentWidth, false, false,
                                       false, false, 0, vertical);
            auto output = recognizer->Run(pixels, contentWidth, inputHeight, run);
            auto [text, score] = Decode(output, recognizer->alphabet);
            // If manga_det fused tightly packed vertical columns (e.g. white-outlined text on a
            // black panel, including a pair of fused columns with width >= 0.5*height) into a box
            // that fails recognition, split it along pixel-level foreground projection valleys and
            // recognize each vertical column.
            if ((!obb.valid() || std::abs(obb.angleDeg) <= 35.f) && (text.empty() || score < .68f) &&
                Width(box) >= 28 && Height(box) >= 36 && Width(box) * 2 >= Height(box)) {
                const int bx0 = std::clamp<int>(box.left, 0, image.width - 1);
                const int by0 = std::clamp<int>(box.top, 0, image.height - 1);
                const int bx1 = std::clamp<int>(box.right, bx0 + 1, image.width);
                const int by1 = std::clamp<int>(box.bottom, by0 + 1, image.height);
                const int bw = bx1 - bx0, bh = by1 - by0;
                std::vector<int> ringLums;
                ringLums.reserve(size_t(bw + bh) * 4);
                auto lumAt = [&](int sx, int sy) {
                    sx = std::clamp(sx, 0, image.width - 1);
                    sy = std::clamp(sy, 0, image.height - 1);
                    const auto* p = &image.bgra[(size_t(sy) * size_t(image.width) + size_t(sx)) * 4];
                    return (int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100;
                };
                for (int x = bx0; x < bx1; ++x) {
                    ringLums.push_back(lumAt(x, by0 - 2));
                    ringLums.push_back(lumAt(x, by1 + 1));
                }
                for (int y = by0; y < by1; ++y) {
                    ringLums.push_back(lumAt(bx0 - 2, y));
                    ringLums.push_back(lumAt(bx1 + 1, y));
                }
                std::sort(ringLums.begin(), ringLums.end());
                const int bgLum = ringLums.empty() ? 0 : ringLums[ringLums.size() / 2];
                std::vector<float> colInk(size_t(bw), 0.f);
                int firstInkX = bw, lastInkX = 0;
                for (int x = 0; x < bw; ++x) {
                    int cnt = 0;
                    for (int y = 0; y < bh; ++y)
                        if (std::abs(lumAt(bx0 + x, by0 + y) - bgLum) >= 55)
                            ++cnt;
                    colInk[size_t(x)] = float(cnt);
                    if (cnt >= 3) {
                        firstInkX = std::min(firstInkX, x);
                        lastInkX = std::max(lastInkX, x + 1);
                    }
                }
                if (firstInkX >= lastInkX) {
                    firstInkX = 0;
                    lastInkX = bw;
                }
                std::vector<float> sm(size_t(bw), 0.f);
                for (int x = 0; x < bw; ++x) {
                    const float pL = colInk[size_t(std::max(0, x - 1))];
                    const float pM = colInk[size_t(x)];
                    const float pR = colInk[size_t(std::min(bw - 1, x + 1))];
                    sm[size_t(x)] = (pL + 2.f * pM + pR) * .25f;
                }
                const int minStripW = std::max(10, std::min(14, bh / 5));
                std::vector<int> cuts;
                cuts.push_back(firstInkX);
                for (int x = firstInkX + minStripW; x + minStripW < lastInkX; ++x) {
                    if (sm[size_t(x)] > sm[size_t(x - 1)] || sm[size_t(x)] > sm[size_t(x + 1)])
                        continue;
                    float lPeak = 0.f, rPeak = 0.f;
                    for (int k = std::max(cuts.back(), x - 20); k < x; ++k)
                        lPeak = std::max(lPeak, sm[size_t(k)]);
                    for (int k = x + 1; k <= std::min(lastInkX - 1, x + 20); ++k)
                        rPeak = std::max(rPeak, sm[size_t(k)]);
                    const float minPeak = std::min(lPeak, rPeak);
                    if (minPeak >= float(bh) * .16f && sm[size_t(x)] <= minPeak * .78f &&
                        x - cuts.back() >= minStripW) {
                        cuts.push_back(x);
                    }
                }
                cuts.push_back(lastInkX);
                if (cuts.size() >= 3) {
                    std::vector<TextLine> splitLines;
                    double splitScoreSum = 0.0;
                    size_t splitGood = 0;
                    for (size_t ci = 0; ci + 1 < cuts.size(); ++ci) {
                        const int cx0 = bx0 + cuts[ci];
                        const int cx1 = bx0 + cuts[ci + 1];
                        if (cx1 - cx0 < 8)
                            continue;
                        int topY = by1, botY = by0;
                        for (int y = by0; y < by1; ++y) {
                            int rowHits = 0;
                            for (int x = cx0; x < cx1; ++x)
                                if (std::abs(lumAt(x, y) - bgLum) >= 55)
                                    ++rowHits;
                            if (rowHits >= 2) {
                                topY = std::min(topY, y);
                                botY = std::max(botY, y + 1);
                            }
                        }
                        if (botY - topY < 14)
                            continue;
                        RECT stripRect{std::max<LONG>(0, std::max<LONG>(bx0, cx0 - 2)),
                                       std::max<LONG>(0, topY - 2),
                                       std::min<LONG>(image.width, std::min<LONG>(bx1, cx1 + 2)),
                                       std::min<LONG>(image.height, botY + 2)};
                        if (Height(stripRect) <= Width(stripRect))
                            continue;
                        int sContentW = fixedWidth;
                        if (sContentW <= 0)
                            sContentW = std::max(
                                16, int(std::round(48.0 * double(Height(stripRect)) /
                                                   double(std::max(1, Width(stripRect))))));
                        if (sContentW > 4096)
                            continue;
                        auto sPixels = Tensor(image, stripRect, sContentW, inputHeight, sContentW, false,
                                              false, false, false, 0, true);
                        auto sOut = recognizer->Run(sPixels, sContentW, inputHeight, run);
                        auto [sText, sScore] = Decode(sOut, recognizer->alphabet);
                        if (!sText.empty() && sScore >= .50f) {
                            splitScoreSum += sScore;
                            ++splitGood;
                            splitLines.push_back({stripRect, std::move(sText), sScore, {}});
                        }
                    }
                    if (splitGood >= 2 && splitScoreSum / double(splitGood) >= .55) {
                        for (auto& sl : splitLines)
                            lines.push_back(std::move(sl));
                        continue;
                    }
                }
            }
            // Discard dashed vertical border lines hallucinated as long runs of prolonged-sound bars ("ーー...").
            if (vertical && Width(box) <= 22 && Height(box) > Width(box) * 10) {
                size_t totalCp = 0, dashCp = 0;
                for (size_t i = 0; i < text.size();) {
                    const char32_t cp = NextCodePoint(text, i);
                    if (cp <= U' ' || cp == 0x3000)
                        continue;
                    ++totalCp;
                    if (cp == 0x30FC || cp == U'-' || cp == U'_' || cp == U'|' || cp == 0x2014 ||
                        cp == 0x2015 || cp == 0xFF5C || cp == 0x30FB || cp == U'!' || cp == 0xFF01 ||
                        cp == U'.' || cp == U':' || cp == U';' || cp == U'l' || cp == U'I' || cp == U'1')
                        ++dashCp;
                }
                if (totalCp >= 6 && dashCp * 4 >= totalCp * 3)
                    continue;
            }
            lines.push_back({box, std::move(text), score, obb});
        }
        recognition.End("ok", {{"recognized_lines", lines.size()}});
        // Manga pages read columns right to left, each column top to bottom. Horizontal passages stay
        // in natural order, which the detector already produced.
        const bool columns =
            std::count_if(lines.begin(), lines.end(),
                          [](const TextLine& line) { return Height(line.rect) > Width(line.rect); }) * 2 >
            int(lines.size());
        if (columns)
            std::stable_sort(lines.begin(), lines.end(), [](const TextLine& a, const TextLine& b) {
                const int tolerance = std::max(8, int(std::min(Width(a.rect), Height(a.rect)) / 2));
                if (std::abs(a.rect.left - b.rect.left) > tolerance)
                    return a.rect.right > b.rect.right;
                return a.rect.top < b.rect.top;
            });
        if (watchdog.timedOut)
            throw AppError("ocr", "Manga OCR time limit exceeded");
        return lines;
    } catch (const Ort::Exception&) {
        const bool timedOut = watchdog.timedOut.load();
        detection.Fail(AppError("ocr", timedOut ? "Manga OCR time limit exceeded" : "Manga OCR inference failed"));
        CheckStop(stop);
        throw AppError("ocr", timedOut ? "Manga OCR time limit exceeded" : "Manga OCR inference failed");
    }
}
} // namespace sat

