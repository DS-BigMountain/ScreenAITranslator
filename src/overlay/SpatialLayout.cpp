#include "SpatialLayout.h"
#include "TextRim.h"
#include "capture/Capture.h"
#include "common/TextMetrics.h"
#include <dwrite_1.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <string_view>
#include <atomic>
#include <future>
#include <thread>
#include <unordered_map>
namespace sat {
namespace {
// Reference product measurement: a replacement may run past its source box by up to 31 px. A Chinese
// label is regularly wider than its English original, and shrinking the face to the letter would cost
// more readability than the overhang costs. The pipeline keeps that allowance inside the 24 px repair
// ring the rebuilt surface already touches, so the overhang never edits untouched artwork. The fit
// search, the overflow flag and the drawing clip all read this one bound so they never disagree.
constexpr float kOverhangAllowance = 24.f;
RECT MapBox(const Box& b, const Image& image) {
    const int x = std::clamp(b.x, 0, 999), y = std::clamp(b.y, 0, 999);
    const int right =
        int(std::clamp(static_cast<long long>(b.x) + b.width, static_cast<long long>(x + 1), 1000LL));
    const int bottom =
        int(std::clamp(static_cast<long long>(b.y) + b.height, static_cast<long long>(y + 1), 1000LL));
    RECT r{MulDiv(x, image.width, 1000), MulDiv(y, image.height, 1000), MulDiv(right, image.width, 1000),
           MulDiv(bottom, image.height, 1000)};
    r.left = std::min<LONG>(r.left, image.width - 1);
    r.top = std::min<LONG>(r.top, image.height - 1);
    r.right = std::min<LONG>(image.width, std::max(r.left + 1, r.right));
    r.bottom = std::min<LONG>(image.height, std::max(r.top + 1, r.bottom));
    return r;
}
// Adjacent passages share borders after the detector tightens and pads them, and a multi-row passage
// overlaps its neighbour rows by design. Only a passage that covers most of another one describes the
// same surface twice, and only that warrants dropping one of them.
bool Conflicts(RECT a, RECT b) {
    RECT r{};
    if (!IntersectRect(&r, &a, &b))
        return false;
    const long long shared = static_cast<long long>(Width(r)) * Height(r);
    const long long smallest = std::min(static_cast<long long>(Width(a)) * Height(a),
                                        static_cast<long long>(Width(b)) * Height(b));
    return smallest > 0 && shared * 2 > smallest;
}
struct PixelText {
    std::optional<COLORREF> color;
    std::optional<COLORREF> background;
    std::vector<RECT> lines;
    float lineHeight{};
    // Height of the dense ink core of a line. Ascenders, descenders and neighbouring icons inflate the
    // full band, while the core tracks the lowercase body that dominates a line of running text.
    float xHeight{};
    bool bold{};
};
PixelText InspectTextPixels(const Image& image, RECT box) {
    PixelText result;
    if (!Valid(box))
        return result;
    std::array<size_t, 4096> histogram{};
    auto key = [](const unsigned char* p) {
        return (int(p[2] >> 4) << 8) | (int(p[1] >> 4) << 4) | (p[0] >> 4);
    };
    const int step = std::max(1, int(std::sqrt(double(Width(box)) * Height(box) / 500000.)));
    size_t sampled = 0;
    for (int y = box.top; y < box.bottom; y += step)
        for (int x = box.left; x < box.right; x += step) {
            ++histogram[key(&image.bgra[(size_t(y) * image.width + x) * 4])];
            ++sampled;
        }
    auto mode = std::max_element(histogram.begin(), histogram.end());
    if (!sampled)
        return result;
    int background = int(mode - histogram.begin());
    int br = ((background >> 8) & 15) * 16 + 8, bg = ((background >> 4) & 15) * 16 + 8,
        bb = (background & 15) * 16 + 8;
    // Tight single-line boxes can have more ink than background inside the box itself; check the
    // immediate 2 px perimeter so a dense glyph run never inverts foreground and background.
    {
        std::array<size_t, 4096> ringHist{};
        size_t ringSampled = 0;
        const int x0 = std::max(0, int(box.left) - 2), x1 = std::min(image.width, int(box.right) + 2);
        const int y0 = std::max(0, int(box.top) - 2), y1 = std::min(image.height, int(box.bottom) + 2);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                if (x >= box.left && x < box.right && y >= box.top && y < box.bottom) {
                    x = int(box.right) - 1;
                    continue;
                }
                ++ringHist[key(&image.bgra[(size_t(y) * image.width + x) * 4])];
                ++ringSampled;
            }
        if (ringSampled >= 8) {
            auto ringMode = std::max_element(ringHist.begin(), ringHist.end());
            if (*ringMode >= ringSampled * .45) {
                const int rb = int(ringMode - ringHist.begin());
                const int rbr = ((rb >> 8) & 15) * 16 + 8;
                const int rbg = ((rb >> 4) & 15) * 16 + 8;
                const int rbb = (rb & 15) * 16 + 8;
                if (*mode < sampled * .45 &&
                    std::abs(br - rbr) + std::abs(bg - rbg) + std::abs(bb - rbb) > 72) {
                    background = rb;
                    br = rbr;
                    bg = rbg;
                    bb = rbb;
                }
            } else if (*mode < sampled * .50) {
                // On narrow steep gradients, the 2 px top/bottom exterior ring spreads across multiple
                // histogram bins too; its per-channel median still recovers the true backdrop.
                std::vector<int> rR, rG, rB;
                for (int y = y0; y < y1; ++y) {
                    if (y >= box.top && y < box.bottom)
                        continue;
                    for (int x = x0; x < x1; ++x) {
                        const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                        rR.push_back(p[2]);
                        rG.push_back(p[1]);
                        rB.push_back(p[0]);
                    }
                }
                if (rR.size() >= 8) {
                    const size_t mid = rR.size() / 2;
                    std::nth_element(rR.begin(), rR.begin() + mid, rR.end());
                    std::nth_element(rG.begin(), rG.begin() + mid, rG.end());
                    std::nth_element(rB.begin(), rB.begin() + mid, rB.end());
                    if (std::abs(br - rR[mid]) + std::abs(bg - rG[mid]) + std::abs(bb - rB[mid]) > 72) {
                        br = rR[mid];
                        bg = rG[mid];
                        bb = rB[mid];
                    }
                }
            }
        }
    }
    // Preserve the actual surface color, including white (255) and colored message bubbles.
    // The exterior ring can cross a bubble edge or include neighboring text.
    // Compression and gradients can split one surface across adjacent histogram bins.
    std::array<std::array<size_t, 256>, 3> backgroundChannels{};
    size_t backgroundCount = 0;
    for (int y = box.top; y < box.bottom; y += step)
        for (int x = box.left; x < box.right; x += step) {
            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
            if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) < 48) {
                for (int c = 0; c < 3; ++c)
                    ++backgroundChannels[c][p[c]];
                ++backgroundCount;
            }
        }
    // A shaded button, a gradient banner or a painted game surface spreads its backdrop across many
    // bins, so the single mode covers less than the threshold. Row geometry stays measurable on that
    // artwork; only the surface colour hint drops out, and the caller keeps its sampled surface.
    const bool reliableBackdrop = backgroundCount >= sampled * .50;
    if (reliableBackdrop) {
        std::array<int, 3> backgroundMedian{};
        for (int c = 0; c < 3; ++c) {
            size_t accumulated = 0;
            for (int value = 0; value < 256; ++value) {
                accumulated += backgroundChannels[c][value];
                if (accumulated >= (backgroundCount + 1) / 2) {
                    backgroundMedian[c] = value;
                    break;
                }
            }
        }
        result.background = RGB(backgroundMedian[2], backgroundMedian[1], backgroundMedian[0]);
        br = backgroundMedian[2];
        bg = backgroundMedian[1];
        bb = backgroundMedian[0];
    }
    const int boxWidth = int(Width(box)), boxHeight = int(Height(box));
    // Wide passages across monitor photos or gradient cards shift their backdrop smoothly from left to
    // right, so a single global mode treats half the surface as ink. Measure per-tile backdrops first.
    constexpr int kTileWidth = 64;
    const int numTiles = boxWidth > 64 ? std::max(1, (boxWidth + kTileWidth - 1) / kTileWidth) : 1;
    struct TileBackdrop {
        int r{}, g{}, b{};
        bool reliable{};
    };
    std::vector<TileBackdrop> tiles(size_t(numTiles), {br, bg, bb, reliableBackdrop});
    if (numTiles > 1) {
        std::array<size_t, 4096> tileHist{};
        std::array<size_t, 4096> tileRingHist{};
        for (int t = 0; t < numTiles; ++t) {
            const int tx0 = box.left + t * kTileWidth;
            const int tx1 = std::min<int>(box.right, tx0 + kTileWidth);
            tileHist.fill(0);
            size_t tSampled = 0;
            for (int y = box.top; y < box.bottom; y += step)
                for (int x = tx0; x < tx1; x += step) {
                    ++tileHist[key(&image.bgra[(size_t(y) * image.width + x) * 4])];
                    ++tSampled;
                }
            if (!tSampled)
                continue;
            const auto tMode = std::max_element(tileHist.begin(), tileHist.end());
            int tb = int(tMode - tileHist.begin());
            int tbr = ((tb >> 8) & 15) * 16 + 8;
            int tbg = ((tb >> 4) & 15) * 16 + 8;
            int tbb = (tb & 15) * 16 + 8;
            // Check the immediate 2 px top/bottom exterior strips above and below this tile so a dense
            // white heading on a dark gradient never hijacks the tile's background mode.
            tileRingHist.fill(0);
            size_t tRingSampled = 0;
            const int ryTop0 = std::max(0, int(box.top) - 2);
            const int ryBot1 = std::min(image.height, int(box.bottom) + 2);
            std::vector<int> trR, trG, trB;
            std::vector<int> topR, topG, topB, botR, botG, botB;
            for (int y = ryTop0; y < box.top; ++y)
                for (int x = tx0; x < tx1; x += step) {
                    const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                    ++tileRingHist[key(p)];
                    trR.push_back(p[2]);
                    trG.push_back(p[1]);
                    trB.push_back(p[0]);
                    topR.push_back(p[2]);
                    topG.push_back(p[1]);
                    topB.push_back(p[0]);
                    ++tRingSampled;
                }
            for (int y = box.bottom; y < ryBot1; ++y)
                for (int x = tx0; x < tx1; x += step) {
                    const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                    ++tileRingHist[key(p)];
                    trR.push_back(p[2]);
                    trG.push_back(p[1]);
                    trB.push_back(p[0]);
                    botR.push_back(p[2]);
                    botG.push_back(p[1]);
                    botB.push_back(p[0]);
                    ++tRingSampled;
                }
            int extMedR = tbr, extMedG = tbg, extMedB = tbb;
            bool hasExtMed = false;
            if (boxHeight >= 22 && trR.size() >= 8) {
                bool extTopBotAgree = true;
                if (topR.size() >= 4 && botR.size() >= 4) {
                    const size_t tMid = topR.size() / 2, bMid = botR.size() / 2;
                    std::nth_element(topR.begin(), topR.begin() + tMid, topR.end());
                    std::nth_element(topG.begin(), topG.begin() + tMid, topG.end());
                    std::nth_element(topB.begin(), topB.begin() + tMid, topB.end());
                    std::nth_element(botR.begin(), botR.begin() + bMid, botR.end());
                    std::nth_element(botG.begin(), botG.begin() + bMid, botG.end());
                    std::nth_element(botB.begin(), botB.begin() + bMid, botB.end());
                    if (std::abs(topR[tMid] - botR[bMid]) + std::abs(topG[tMid] - botG[bMid]) +
                            std::abs(topB[tMid] - botB[bMid]) >
                        84)
                        extTopBotAgree = false;
                }
                if (extTopBotAgree) {
                    const size_t mid = trR.size() / 2;
                    std::nth_element(trR.begin(), trR.begin() + mid, trR.end());
                    std::nth_element(trG.begin(), trG.begin() + mid, trG.end());
                    std::nth_element(trB.begin(), trB.begin() + mid, trB.end());
                    extMedR = trR[mid];
                    extMedG = trG[mid];
                    extMedB = trB[mid];
                    hasExtMed = true;
                }
            }
            if (tRingSampled >= 8) {
                const auto trMode = std::max_element(tileRingHist.begin(), tileRingHist.end());
                if (*trMode >= tRingSampled * .45) {
                    const int trb = int(trMode - tileRingHist.begin());
                    const int trbr = ((trb >> 8) & 15) * 16 + 8;
                    const int trbg = ((trb >> 4) & 15) * 16 + 8;
                    const int trbb = (trb & 15) * 16 + 8;
                    if (*tMode < tSampled * .55 &&
                        std::abs(tbr - trbr) + std::abs(tbg - trbg) + std::abs(tbb - trbb) > 72) {
                        tb = trb;
                        tbr = trbr;
                        tbg = trbg;
                        tbb = trbb;
                    }
                } else if (hasExtMed && *tMode < tSampled * .55 &&
                           std::abs(tbr - extMedR) + std::abs(tbg - extMedG) + std::abs(tbb - extMedB) > 72) {
                    // On bokeh / gradients, the 2 px top/bottom exterior ring also spreads across bins;
                    // its per-channel median rescues the true tile backdrop from bold white glyphs.
                    tbr = extMedR;
                    tbg = extMedG;
                    tbb = extMedB;
                }
            }
            std::array<std::array<size_t, 256>, 3> tCh{};
            size_t tBgCount = 0;
            for (int y = box.top; y < box.bottom; y += step)
                for (int x = tx0; x < tx1; x += step) {
                    const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                    if (std::abs(int(p[2]) - tbr) + std::abs(int(p[1]) - tbg) + std::abs(int(p[0]) - tbb) < 48) {
                        for (int c = 0; c < 3; ++c)
                            ++tCh[c][p[c]];
                        ++tBgCount;
                    }
                }
            if (tBgCount >= tSampled * .35) {
                std::array<int, 3> tMed{};
                for (int c = 0; c < 3; ++c) {
                    size_t acc = 0;
                    for (int v = 0; v < 256; ++v) {
                        acc += tCh[c][v];
                        if (acc >= (tBgCount + 1) / 2) {
                            tMed[c] = v;
                            break;
                        }
                    }
                }
                tiles[size_t(t)] = {tMed[2], tMed[1], tMed[0], true};
            } else if (tRingSampled >= 8) {
                // Tile interior is dominated by dense bold glyphs on a gradient; recover exact backdrop from
                // the clean 2 px top/bottom perimeter strip directly bordering this tile.
                std::array<std::array<size_t, 256>, 3> rCh{};
                size_t rBgCount = 0;
                for (int y = ryTop0; y < ryBot1; ++y) {
                    if (y >= box.top && y < box.bottom)
                        continue;
                    for (int x = tx0; x < tx1; x += step) {
                        const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                        if (std::abs(int(p[2]) - tbr) + std::abs(int(p[1]) - tbg) + std::abs(int(p[0]) - tbb) < 48) {
                            for (int c = 0; c < 3; ++c)
                                ++rCh[c][p[c]];
                            ++rBgCount;
                        }
                    }
                }
                if (rBgCount >= tRingSampled * .45) {
                    std::array<int, 3> rMed{};
                    for (int c = 0; c < 3; ++c) {
                        size_t acc = 0;
                        for (int v = 0; v < 256; ++v) {
                            acc += rCh[c][v];
                            if (acc >= (rBgCount + 1) / 2) {
                                rMed[c] = v;
                                break;
                            }
                        }
                    }
                    tiles[size_t(t)] = {rMed[2], rMed[1], rMed[0], true};
                } else if (hasExtMed) {
                    tiles[size_t(t)] = {extMedR, extMedG, extMedB, true};
                }
            }
        }
        // On a wide horizontal gradient, uniform white glyphs all collapse into one histogram bin while
        // the backdrop spreads across many bins, hijacking the global (br, bg, bb) mode. Recover the true
        // global backdrop reference from the median of reliable per-tile backdrops.
        std::vector<int> tR, tG, tB;
        for (const auto& t : tiles)
            if (t.reliable) {
                tR.push_back(t.r);
                tG.push_back(t.g);
                tB.push_back(t.b);
            }
        if (tR.size() * 2 >= size_t(numTiles)) {
            std::sort(tR.begin(), tR.end());
            std::sort(tG.begin(), tG.end());
            std::sort(tB.begin(), tB.end());
            const int mr = tR[tR.size() / 2], mg = tG[tG.size() / 2], mb = tB[tB.size() / 2];
            if (!reliableBackdrop ||
                std::abs(br - mr) + std::abs(bg - mg) + std::abs(bb - mb) > 72) {
                br = mr;
                bg = mg;
                bb = mb;
                if (!result.background.has_value())
                    result.background = RGB(br, bg, bb);
            }
        }
    }
    std::array<size_t, 4096> counts{}, rs{}, gs{}, bs{};
    std::array<double, 4096> distSums{};
    size_t foreground = 0;
    std::vector<RECT> rows;
    int activeTop = -1, left = box.right, right = box.left, lastRow = -1;
    std::vector<unsigned char> inkMark(size_t(boxWidth) * size_t(boxHeight), 0);
    auto flush = [&] {
        if (activeTop >= 0) {
            if (lastRow - activeTop >= 2)
                rows.push_back({left, activeTop, right, lastRow + 1});
            activeTop = -1;
            left = box.right;
            right = box.left;
        }
    };
    for (int y = box.top; y < box.bottom; ++y) {
        int rowCount = 0, rowLeft = box.right, rowRight = box.left;
        int currentRun = 0, maxRun = 0;
        // Gradient and shaded artwork shift the backdrop across a band, so one global mode leaves the
        // row detection blind on exactly the surfaces this pass exists for. Each row measures its own
        // median backdrop there. Flat artwork keeps the global/tile mode, which a dense bold row would
        // otherwise invert when the glyphs outnumber the surface pixels.
        int rowRed = br, rowGreen = bg, rowBlue = bb;
        if (!reliableBackdrop && numTiles == 1 && boxWidth > 0) {
            std::vector<int> sample[3];
            const int stride = std::max(1, boxWidth / 64);
            for (int x = box.left; x < box.right; x += stride) {
                const auto* q = &image.bgra[(size_t(y) * image.width + x) * 4];
                sample[0].push_back(q[2]);
                sample[1].push_back(q[1]);
                sample[2].push_back(q[0]);
            }
            if (!sample[0].empty()) {
                const size_t middle = sample[0].size() / 2;
                for (int c = 0; c < 3; ++c)
                    std::nth_element(sample[c].begin(), sample[c].begin() + middle, sample[c].end());
                rowRed = sample[0][middle];
                rowGreen = sample[1][middle];
                rowBlue = sample[2][middle];
            }
        }
        const bool hasExtVertPair = box.top >= 1 && box.bottom < image.height;
        for (int x = box.left; x < box.right; ++x) {
            auto p = &image.bgra[(size_t(y) * image.width + x) * 4];
            const auto& ref = numTiles > 1 ? tiles[size_t((x - box.left) / kTileWidth)]
                                           : TileBackdrop{rowRed, rowGreen, rowBlue, true};
            int distance =
                std::abs(int(p[2]) - ref.r) + std::abs(int(p[1]) - ref.g) + std::abs(int(p[0]) - ref.b);
            // When a tile straddles a vertical surface transition (e.g. a blue text-selection
            // highlight next to a dark backdrop or a curtain stripe), pixels matching the exact
            // exterior pixels directly above AND below column x are background, never glyph ink.
            if (distance >= 65 && numTiles > 1 && hasExtVertPair) {
                const auto* pTop = &image.bgra[(size_t(box.top - 1) * image.width + x) * 4];
                const auto* pBot = &image.bgra[(size_t(box.bottom) * image.width + x) * 4];
                const int dTop = std::abs(int(p[2]) - int(pTop[2])) + std::abs(int(p[1]) - int(pTop[1])) +
                                 std::abs(int(p[0]) - int(pTop[0]));
                const int dBot = std::abs(int(p[2]) - int(pBot[2])) + std::abs(int(p[1]) - int(pBot[1])) +
                                 std::abs(int(p[0]) - int(pBot[0]));
                if (dTop < 28 && dBot < 28)
                    distance = std::max(dTop, dBot);
            }
            if (distance < 65) {
                currentRun = 0;
                continue;
            }
            ++currentRun;
            maxRun = std::max(maxRun, currentRun);
            ++rowCount;
            rowLeft = std::min(rowLeft, x);
            rowRight = x + 1;
            if (boxWidth > 0 && boxHeight > 0)
                inkMark[size_t(y - box.top) * size_t(boxWidth) + size_t(x - box.left)] = 1;
        }
        // Exclude solid horizontal rules and underlines from ink colour sampling and row bounds.
        // Dense bold headings can fill 85-93% of a row across their x-height band while still
        // having broken runs (`!isHorizontalRule`), so keep rows up to 96% coverage.
        const bool isHorizontalRule = boxWidth >= 32 && maxRun > std::max(28, int(boxWidth * .55));
        if (!isHorizontalRule && rowCount >= 2 && rowCount < Width(box) * .96) {
            for (int x = rowLeft; x < rowRight; ++x) {
                if (boxWidth > 0 && boxHeight > 0 &&
                    !inkMark[size_t(y - box.top) * size_t(boxWidth) + size_t(x - box.left)])
                    continue;
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                const auto& ref = numTiles > 1 ? tiles[size_t((x - box.left) / kTileWidth)]
                                               : TileBackdrop{br, bg, bb, true};
                const int localDist =
                    std::abs(int(p[2]) - ref.r) + std::abs(int(p[1]) - ref.g) + std::abs(int(p[0]) - ref.b);
                if (localDist < 65)
                    continue;
                const auto k = key(p);
                ++counts[k];
                rs[k] += p[2];
                gs[k] += p[1];
                bs[k] += p[0];
                distSums[k] += double(localDist);
                ++foreground;
            }
            if (activeTop < 0)
                activeTop = y;
            lastRow = y;
            left = std::min(left, rowLeft);
            right = std::max(right, rowRight);
        } else if (activeTop >= 0 && y - lastRow > 1)
            flush();
    }
    flush();
    // The dense core of each line is the lowercase body: rows within half the peak ink density. The
    // column projection first isolates the run of text from icons and list markers, because a narrow
    // glyph-shaped element next to the line would otherwise hold the core open to its full height.
    if (boxWidth > 0 && boxHeight > 0) {
        std::vector<float> cores;
        std::vector<int> columnInk(size_t(boxWidth), 0);
        std::vector<int> lineInk;
        for (const auto& line : rows) {
            const int top = int(std::max<LONG>(0, line.top - box.top));
            const int bottom = int(std::min<LONG>(LONG(boxHeight), line.bottom - box.top));
            if (bottom - top < 3)
                continue;
            std::fill(columnInk.begin(), columnInk.end(), 0);
            for (int y = top; y < bottom; ++y)
                for (int x = 0; x < boxWidth; ++x)
                    columnInk[size_t(x)] += inkMark[size_t(y) * size_t(boxWidth) + size_t(x)];
            int bestLeft = 0, bestRight = 0;
            int runStart = -1, gap = 0;
            auto closeRun = [&](int end) {
                if (runStart >= 0 && end - runStart > bestRight - bestLeft) {
                    bestLeft = runStart;
                    bestRight = end;
                }
                runStart = -1;
            };
            for (int x = 0; x < boxWidth; ++x) {
                if (columnInk[size_t(x)] > 0) {
                    if (runStart < 0)
                        runStart = x;
                    gap = 0;
                } else if (runStart >= 0 && ++gap > 2) {
                    closeRun(x - gap - 1);
                }
            }
            closeRun(boxWidth);
            // A run narrower than twice the line height is a marker, so the whole line stays scanned.
            if (bestRight - bestLeft < (bottom - top) * 2 || bestRight <= bestLeft) {
                bestLeft = 0;
                bestRight = boxWidth;
            }
            lineInk.assign(size_t(bottom - top), 0);
            for (int y = top; y < bottom; ++y)
                for (int x = bestLeft; x < bestRight; ++x)
                    lineInk[size_t(y - top)] += inkMark[size_t(y) * size_t(boxWidth) + size_t(x)];
            int peak = 0;
            for (int count : lineInk)
                peak = std::max(peak, count);
            if (peak < 3)
                continue;
            int dense = 0;
            for (int count : lineInk)
                if (count * 2 >= peak)
                    ++dense;
            if (dense >= 3)
                cores.push_back(float(dense));
        }
        if (!cores.empty()) {
            std::sort(cores.begin(), cores.end());
            result.xHeight = cores[cores.size() / 2];
        }
    }
    // A large heading fills most of its band, which makes the colour vote unreliable. The row geometry
    // measured above still stands in that case, so only the colour hint drops out.
    if (foreground >= 2 && foreground <= size_t(Width(box)) * Height(box) * .85) {
        auto binDistance = [&](int i) {
            if (numTiles > 1)
                return distSums[i] / double(counts[i]);
            return std::abs(double(rs[i]) / counts[i] - br) + std::abs(double(gs[i]) / counts[i] - bg) +
                   std::abs(double(bs[i]) / counts[i] - bb);
        };
        double maxDistance = 0;
        for (int i = 0; i < 4096; ++i)
            if (counts[i] >= 2)
                maxDistance = std::max(maxDistance, binDistance(i));
        double best = 0;
        int selected = -1;
        for (int i = 0; i < 4096; ++i)
            if (counts[i] >= 2) {
                const double distance = binDistance(i);
                if (distance < maxDistance * .58)
                    continue;
                const double weight = double(counts[i]) * distance * distance * distance;
                if (weight > best) {
                    best = weight;
                    selected = i;
                }
            }
        if (selected >= 0) {
            int cr = int(rs[selected] / counts[selected]);
            int cg = int(gs[selected] / counts[selected]);
            int cb = int(bs[selected] / counts[selected]);
            const int bgChroma = std::max({br, bg, bb}) - std::min({br, bg, bb});
            const int fgChroma = std::max({cr, cg, cb}) - std::min({cr, cg, cb});
            // ClearType LCD subpixel rendering fringes thin neutral strokes with opposite red/blue
            // edges; their aggregate across the passage cancels back to neutral while a single bin
            // stays tinted. True coloured links/badges keep a strong aggregate chroma.
            long long totalR = 0, totalG = 0, totalB = 0, totalCnt = 0;
            for (int i = 0; i < 4096; ++i)
                if (counts[i] > 0) {
                    totalR += rs[i];
                    totalG += gs[i];
                    totalB += bs[i];
                    totalCnt += counts[i];
                }
            const int avgR = totalCnt > 0 ? int(totalR / totalCnt) : cr;
            const int avgG = totalCnt > 0 ? int(totalG / totalCnt) : cg;
            const int avgB = totalCnt > 0 ? int(totalB / totalCnt) : cb;
            const int overallChroma = std::max({avgR, avgG, avgB}) - std::min({avgR, avgG, avgB});
            if (bgChroma <= 20 && (fgChroma <= 24 || overallChroma <= 14)) {
                const int neutral = std::clamp(int(.299 * cr + .587 * cg + .114 * cb + .5), 0, 255);
                cr = cg = cb = neutral;
            }
            result.color = RGB(cr, cg, cb);
        }
    }
    if (rows.empty() || rows.size() > 100)
        return result;
    std::vector<int> heights;
    for (auto r : rows)
        heights.push_back(Height(r));
    std::sort(heights.begin(), heights.end());
    const int median = heights[heights.size() / 2];
    if (median < 5 || median > 200)
        return result;
    // Reject diagrams and rows with incompatible heights instead of assigning a false font size.
    if (std::count_if(heights.begin(), heights.end(), [&](int h) {
            return h >= median * .6 && h <= median * 1.5;
        }) < int(heights.size() * .8))
        return result;
    for (auto r : rows) {
        if (Height(r) < median * .5)
            continue;
        r.left = std::max(box.left, r.left - 1);
        r.right = std::min(box.right, r.right + 1);
        r.top = std::max(box.top, r.top - 1);
        r.bottom = std::min(box.bottom, r.bottom + 1);
        result.lines.push_back(r);
    }
    result.lineHeight = float(median);
    return result;
}
PixelText InspectSingleParagraph(const Image& image, RECT hint, const std::string& original) {
    if (image.height > 512 || Wide(original).size() < 24)
        return {};
    auto pixels = InspectTextPixels(image, {0, 0, image.width, image.height});
    if (pixels.lines.size() < 2 || pixels.lines.size() > 8)
        return {};
    auto paragraph = pixels.lines.front();
    const float tolerance = pixels.lineHeight * 1.5f;
    for (size_t i = 1; i < pixels.lines.size(); ++i) {
        const auto& line = pixels.lines[i];
        if (line.top - pixels.lines[i - 1].bottom > tolerance ||
            std::abs(line.left - pixels.lines.front().left) > tolerance)
            return {};
        RECT joined{};
        UnionRect(&joined, &paragraph, &line);
        paragraph = joined;
    }
    RECT intersection{};
    if (!IntersectRect(&intersection, &paragraph, &hint))
        return {};
    return pixels;
}
// A detected line box carries padding above and below the ink, and the padding weighs more on small
// text: a 14 px label sits in a 21 px box while a 32 px heading nearly fills its 33 px box. This
// returns the ink share of a detected band before the glyph ratio converts it to a font size.
float InkBand(float band) {
    const float share = .70f + .15f * std::clamp((band - 14.f) / 26.f, 0.f, 1.f);
    return band * share;
}
// Writing systems and character classes decide which part of the em box the ink fills.
struct TextTraits {
    bool cjk{}, upper{}, lower{}, ascender{}, descender{}, digit{}, complexScript{}, stackedMarks{};
};
TextTraits AnalyzeText(const std::string& text) {
    TextTraits traits;
    for (size_t i = 0; i < text.size();) {
        const char32_t code = NextCodePoint(text, i);
        if ((code >= 0x2E80 && code <= 0x9FFF) || (code >= 0xAC00 && code <= 0xD7AF) ||
            (code >= 0xF900 && code <= 0xFAFF) || (code >= 0xFF00 && code <= 0xFF60)) {
            traits.cjk = true;
        } else if (code >= U'A' && code <= U'Z') {
            traits.upper = true;
        } else if (code >= U'0' && code <= U'9') {
            traits.digit = true;
        } else if (code >= U'a' && code <= U'z') {
            traits.lower = true;
            const auto letter = wchar_t(code);
            if (std::wstring_view(L"bdfhklt").find(letter) != std::wstring_view::npos)
                traits.ascender = true;
            if (std::wstring_view(L"gjpqy").find(letter) != std::wstring_view::npos)
                traits.descender = true;
        } else if ((code >= 0x00C0 && code <= 0x00D6) || (code >= 0x00D8 && code <= 0x00DE) ||
                   (code >= 0x0391 && code <= 0x03AB) || (code >= 0x0400 && code <= 0x042F)) {
            traits.upper = true;
        } else if ((code >= 0x00DF && code <= 0x024F) || (code >= 0x1E00 && code <= 0x1EFF) ||
                   (code >= 0x03AC && code <= 0x03CE) || (code >= 0x0430 && code <= 0x04FF)) {
            traits.lower = true;
            if (code >= 0x00E0 && code <= 0x00FE)
                traits.ascender = true;
            if (code == 0x00E7 || code == 0x00FE || code == 0x0434 || code == 0x0440 || code == 0x0443 ||
                code == 0x0444 || code == 0x0446 || code == 0x0449 || code == 0x03B3 || code == 0x03B7 ||
                code == 0x03BC || code == 0x03C1 || code == 0x03C6 || code == 0x03C7 || code == 0x03C8 ||
                code == 0x03C2)
                traits.descender = true;
        } else if ((code >= 0x0600 && code <= 0x06FF) || (code >= 0x0750 && code <= 0x077F) ||
                   (code >= 0x08A0 && code <= 0x08FF) || (code >= 0x0900 && code <= 0x097F) ||
                   (code >= 0x0E00 && code <= 0x0E7F)) {
            traits.complexScript = true;
            if (IsCombiningMark(code) || code == 0x0E1B || code == 0x0E1D || code == 0x0E1F ||
                code == 0x0E2C || code == 0x0E0E || code == 0x0E0F || code == 0x0E24 || code == 0x0E26)
                traits.stackedMarks = true;
        }
    }
    return traits;
}
// The detected band measures ink, not the em box. Ink coverage follows the characters a passage
// contains: a lowercase run without ascenders fills half the em box, while capitals, ascenders and
// descenders fill most of it. This ratio converts a band height back to the font size behind it.
float GlyphBandRatio(const TextTraits& traits) {
    // Reference product measurement: the replacement face uses font_px = ink_height, and its ink
    // height lands within 4% of the source. A CJK glyph spans the whole measured band, so the em
    // size behind that band is the band itself. Latin ink covers a narrower share and depends on
    // which vertical extremes appear.
    if (traits.cjk)
        return 1.f;
    if (traits.complexScript)
        return traits.stackedMarks ? .92f : .80f;
    if (traits.descender)
        return .95f;
    if (traits.upper || traits.ascender || traits.digit)
        return .74f;
    if (traits.lower)
        return .54f;
    return .74f;
}
// The dense core of a line is the lowercase body. It tracks the em size far better than the full
// band, because ascenders, descenders and neighbouring icons only add sparse rows.
float GlyphCoreRatio(const TextTraits& traits) {
    if (traits.cjk)
        return .78f;
    if (traits.complexScript)
        return .60f;
    if (!traits.lower)
        return .70f;
    return .56f;
}
// A source row that ends well short of the box width carries an explicit break: a label, a heading
// or a list item. Rows that fill the box are screen wrapping, and their breaks carry no meaning. The
// last row of a wrapped passage is naturally short, so only a strict majority counts. A wide gap
// between neighbouring rows carries the same meaning on its own: separate labels sit apart, wrapped
// rows sit close.
bool RowsBreakExplicitly(const std::vector<RECT>& lines, LONG boxWidth) {
    if (lines.size() < 2 || boxWidth <= 0)
        return false;
    size_t shortRows = 0;
    for (const auto& line : lines)
        if (Width(line) < boxWidth * .85f)
            ++shortRows;
    if (shortRows * 2 > lines.size())
        return true;
    size_t wideGaps = 0;
    for (size_t i = 1; i < lines.size(); ++i) {
        const int gap = lines[i].top - lines[i - 1].bottom;
        const int band = std::min(Height(lines[i - 1]), Height(lines[i]));
        if (band > 0 && gap > band * .6f)
            ++wideGaps;
    }
    return wideGaps * 2 > lines.size() - 1;
}
// A manga column runs top to bottom, so one glyph occupies one row of the strip and the strip width is
// the glyph size. The column height measures the whole run instead. Reading that height as an em size
// inflates the face far past the strip: a four-glyph column then paints several times its own width.
// A balloon several strips wide keeps every strip rectangle, so this test reads the strips, not the
// passage aspect, and a wide passage of narrow strips still counts as a column.
bool IsVerticalSource(const std::vector<RECT>& lines, const RECT& box) {
    if (lines.empty())
        return Width(box) > 0 && Height(box) > Width(box) * 6 / 5;
    if (lines.size() == 1)
        return Width(lines[0]) > 0 && Height(lines[0]) * 5 > Width(lines[0]) * 6;
    size_t tall = 0;
    LONG maxH = 0;
    for (const auto& line : lines) {
        if (Width(line) > 0 && Height(line) * 5 > Width(line) * 6)
            ++tall;
        maxH = std::max(maxH, LONG(Height(line)));
    }
    return tall >= 1 && tall * 2 >= lines.size() && maxH * 10 >= Height(box) * 6;
}
// Map horizontal CJK brackets, dashes, and ellipses to Unicode Vertical Presentation Forms for
// upright vertical columns while preserving exact 1:1 UTF-16 length for text-selection mapping.
wchar_t VerticalPresentationForm(wchar_t ch) {
    switch (ch) {
    case L'(':
    case 0xFF08:
        return 0xFE35; // ︵
    case L')':
    case 0xFF09:
        return 0xFE36; // ︶
    case 0x300C:
    case 0x201C: // “ -> ﹁ (official vertical CJK quote form)
        return 0xFE41; // 「 -> ﹁
    case 0x300D:
    case 0x201D: // ” -> ﹂
        return 0xFE42; // 」 -> ﹂
    case 0x300E:
    case 0x2018: // ‘ -> ﹃
        return 0xFE43; // 『 -> ﹃
    case 0x300F:
    case 0x2019: // ’ -> ﹄
        return 0xFE44; // 』 -> ﹄
    case 0x3010:
        return 0xFE3B; // 【 -> ︻
    case 0x3011:
        return 0xFE3C; // 】 -> ︼
    case 0x300A:
        return 0xFE3D; // 《 -> ︽
    case 0x300B:
        return 0xFE3E; // 》 -> ︾
    case 0x3008:
        return 0xFE3F; // 〈 -> ︿
    case 0x3009:
        return 0xFE40; // 〉 -> ﹀
    case 0x2014: // —
    case 0x2500: // ─
    case 0x30FC: // ー
        return 0xFE31; // ︱
    case 0x2026: // …
        return 0x22EE; // ⋮
    case 0xFF5E: // ～
    case L'~':
        return 0xFE34; // ︴
    default:
        return ch;
    }
}
// Decide whether translated text may be typeset as upright stacked vertical-rl CJK columns.
// Alphabetic (Latin/Cyrillic/Greek), RTL cursive (Arabic/Hebrew), and complex-cluster scripts
// (Thai/Devanagari/Indic/Southeast Asian) must never be stacked letter-by-letter vertically.
// Modern Korean prefers horizontal reflow in roomy containers and stacks upright only inside
// tightly constrained single vertical strips.
bool CanStackUprightVertically(std::wstring_view text, std::string_view targetLang,
                               bool narrowConstrainedStrip) {
    size_t cjk = 0, hangul = 0, alpha = 0, rtlOrComplex = 0;
    for (wchar_t ch : text) {
        if ((ch >= 0x3400 && ch <= 0x4DBF) || (ch >= 0x4E00 && ch <= 0x9FFF) ||
            (ch >= 0xF900 && ch <= 0xFAFF) || (ch >= 0x3041 && ch <= 0x30FF) ||
            (ch >= 0x31F0 && ch <= 0x31FF) || (ch >= 0x3100 && ch <= 0x312F)) {
            ++cjk;
        } else if ((ch >= 0xAC00 && ch <= 0xD7AF) || (ch >= 0x1100 && ch <= 0x11FF) ||
                   (ch >= 0x3130 && ch <= 0x318F)) {
            ++hangul;
        } else if ((ch >= 0x0590 && ch <= 0x06FF) || (ch >= 0x0750 && ch <= 0x077F) ||
                   (ch >= 0x08A0 && ch <= 0x08FF) || (ch >= 0x0900 && ch <= 0x109F) ||
                   (ch >= 0x1780 && ch <= 0x17FF)) {
            ++rtlOrComplex;
        } else if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                   (ch >= 0x00C0 && ch <= 0x024F) || (ch >= 0x0370 && ch <= 0x058F) ||
                   (ch >= 0x10A0 && ch <= 0x10FF) || (ch >= 0x1E00 && ch <= 0x1EFF)) {
            ++alpha;
        }
    }
    if (rtlOrComplex > 0)
        return false;
    const bool cjkVerticalTarget =
        targetLang == "zh-Hans" || targetLang == "zh-Hant" || targetLang == "ja" ||
        targetLang == "yue" || targetLang == "wyw";
    if (cjkVerticalTarget)
        return cjk > 0 && cjk * 2 >= cjk + alpha;
    if (targetLang == "ko")
        return narrowConstrainedStrip && hangul > 0 && hangul * 2 >= hangul + alpha;
    return false;
}
size_t LongestWordChars(std::wstring_view text) {
    bool hasSpace = false;
    size_t longest = 0, current = 0;
    for (wchar_t ch : text) {
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') {
            hasSpace = true;
            longest = std::max(longest, current);
            current = 0;
        } else if (!IsCombiningMark(static_cast<char32_t>(ch))) {
            ++current;
        }
    }
    longest = std::max(longest, current);
    if (!hasSpace && longest > 12)
        return 4; // Unspaced scripts (Thai, Khmer, Korean without spaces) break at syllable clusters.
    return std::clamp<size_t>(longest, 3, 12);
}
std::wstring ReflowVerticalToHorizontalText(std::wstring text) {
    std::erase(text, L'\r');
    std::wstring out;
    out.reserve(text.size());
    auto noBreakSpaceScript = [](wchar_t c) {
        return c >= 0x2E80 || (c >= 0x0E00 && c <= 0x0EFF) || (c >= 0x1780 && c <= 0x17FF);
    };
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch == L'\n') {
            if (!out.empty() && i + 1 < text.size()) {
                const wchar_t prev = out.back();
                const wchar_t next = text[i + 1];
                if (next != L'\n' && !noBreakSpaceScript(prev) && !noBreakSpaceScript(next) &&
                    prev != L' ' && next != L' ')
                    out += L' ';
            }
            continue;
        }
        out += ch;
    }
    return out;
}
bool HasSeparateTextLines(const std::string& original) {
    // Completed sentences and bracketed fields are semantic rows, not word wrapping.
    // Keep their line breaks, for example a notice followed by a download-size field.
    const auto text = Wide(original);
    size_t start = 0, complete = 0;
    for (size_t end = text.find(L'\n'); end != std::wstring::npos; end = text.find(L'\n', start)) {
        if (end == start)
            return false;
        auto last = text.find_last_not_of(L" \t\r", end - 1);
        if (last == std::wstring::npos || last < start ||
            std::wstring_view(L"。！？.!?】]؟؛۔।॥").find(text[last]) == std::wstring_view::npos)
            return false;
        ++complete;
        start = end + 1;
    }
    return complete > 0;
}
bool HasTargetScript(std::wstring_view text) {
    for (wchar_t ch : text) {
        if ((ch >= 0x4E00 && ch <= 0x9FFF) || (ch >= 0x3400 && ch <= 0x4DBF) ||
            (ch >= 0xF900 && ch <= 0xFAFF) || (ch >= 0x3040 && ch <= 0x30FF) ||
            (ch >= 0xAC00 && ch <= 0xD7AF))
            return true;
    }
    return false;
}
std::wstring NormalizeAsciiAlnum(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        if (ch >= L'A' && ch <= L'Z')
            out.push_back(wchar_t(ch - L'A' + L'a'));
        else if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9'))
            out.push_back(ch);
    }
    return out;
}
bool IsHexColorLiteral(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    if (text.size() < 6 || text.size() > 9 || text.front() != '#')
        return false;
    text.remove_prefix(1);
    bool hasDigit = false, hasLower = false;
    for (char ch : text) {
        if (ch >= '0' && ch <= '9') {
            hasDigit = true;
        } else if ((ch >= 'A' && ch <= 'F') || ch == 'O') {
            // Uppercase hex or OCR '0' -> 'O' confusion (e.g. #0A0A0C -> #OAOAOC, #FFFFFF -> #FFFFF).
        } else if (ch >= 'a' && ch <= 'f') {
            hasLower = true;
        } else {
            return false;
        }
    }
    return !hasLower || hasDigit;
}
bool ShouldKeepOriginalPixels(const Segment& s, bool cjkTarget) {
    if (!s.sourcePixels.has_value() || s.translated.empty() || s.untranslated)
        return false;
    if (s.skippedTargetLanguage)
        return true;
    if (IsHexColorLiteral(s.original))
        return true;
    const std::wstring wTrans = Wide(s.translated);
    const std::wstring wOrig = Wide(s.original);
    // Compare linguistic core (letters, CJK scripts, digits; ASCII case-folded) so an AI reply
    // that only adjusts punctuation width (e.g. '(' -> '（') keeps crisp original pixels intact.
    auto linguisticCore = [](std::wstring_view sv) {
        std::wstring out;
        out.reserve(sv.size());
        for (wchar_t ch : sv) {
            if (ch >= L'A' && ch <= L'Z') {
                out.push_back(wchar_t(ch - L'A' + L'a'));
            } else if (ch >= 0xFF21 && ch <= 0xFF3A) {
                out.push_back(wchar_t(ch - 0xFF21 + L'a'));
            } else if (ch >= 0xFF41 && ch <= 0xFF5A) {
                out.push_back(wchar_t(ch - 0xFF41 + L'a'));
            } else if (ch >= 0xFF10 && ch <= 0xFF19) {
                out.push_back(wchar_t(ch - 0xFF10 + L'0'));
            } else if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9') ||
                       (ch >= 0x3400 && ch <= 0x9FFF) || (ch >= 0xF900 && ch <= 0xFAFF) ||
                       (ch >= 0x3041 && ch <= 0x30FA) || (ch >= 0x30FC && ch <= 0x30FF) ||
                       (ch >= 0xAC00 && ch <= 0xD7AF) || (ch >= 0x00C0 && ch <= 0x024F) ||
                       (ch >= 0x0370 && ch <= 0x052F) || (ch >= 0x0590 && ch <= 0x06FF) ||
                       (ch >= 0x0900 && ch <= 0x0E7F) || (ch >= 0x1E00 && ch <= 0x1EFF)) {
                out.push_back(ch);
            }
        }
        return out;
    };
    const std::wstring coreOrig = linguisticCore(wOrig);
    const std::wstring coreTrans = linguisticCore(wTrans);
    if (!coreTrans.empty() && coreTrans == coreOrig)
        return true;
    if (cjkTarget && HasTargetScript(wTrans))
        return false;
    const std::wstring normTrans = NormalizeAsciiAlnum(wTrans);
    const std::wstring normOrig = NormalizeAsciiAlnum(wOrig);
    if (cjkTarget && normTrans.empty())
        return true;
    if (!normTrans.empty() && normTrans == normOrig)
        return true;
    if (cjkTarget && normTrans.size() <= 2 && wTrans.size() <= 4)
        return true;
    return false;
}
bool ShouldUseWholeWordWrap(std::wstring_view text) {
    for (wchar_t ch : text) {
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
            (ch >= 0x00C0 && ch <= 0x024F) || (ch >= 0x0370 && ch <= 0x058F) ||
            (ch >= 0x0590 && ch <= 0x06FF) || (ch >= 0x10A0 && ch <= 0x10FF) ||
            (ch >= 0x1E00 && ch <= 0x1EFF))
            return true;
    }
    return false;
}
bool HasBrokenWordOrPunctuation(IDWriteTextLayout* layout, const std::wstring& text) {
    if (!layout || text.size() < 2)
        return false;
    UINT32 lineCount = 0;
    layout->GetLineMetrics(nullptr, 0, &lineCount);
    if (lineCount <= 1)
        return false;
    std::vector<DWRITE_LINE_METRICS> lines(lineCount);
    if (FAILED(layout->GetLineMetrics(lines.data(), lineCount, &lineCount)) || lineCount <= 1)
        return false;
    auto isWordChar = [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
               (c >= 0x00C0 && c <= 0x024F) || (c >= 0x0370 && c <= 0x058F) ||
               (c >= 0x0590 && c <= 0x06FF) || (c >= 0x10A0 && c <= 0x10FF) ||
               (c >= 0x1E00 && c <= 0x1EFF);
    };
    auto isNoLineStartPunct = [](wchar_t c) {
        constexpr std::wstring_view kTrail = L"!?,.;:)\"]}%'\u2019\u201D\u2026\u2014\u2013";
        return kTrail.find(c) != std::wstring_view::npos;
    };
    auto isNoLineEndOpenPunct = [](wchar_t c) {
        constexpr std::wstring_view kLead = L"([{\u201C\u2018";
        return kLead.find(c) != std::wstring_view::npos;
    };
    size_t pos = 0;
    for (UINT32 i = 0; i + 1 < lineCount; ++i) {
        const size_t len = std::min<size_t>(lines[i].length, text.size() - pos);
        const size_t endPos = pos + len;
        if (lines[i].newlineLength == 0 && endPos > 0 && endPos < text.size()) {
            const wchar_t prev = text[endPos - 1];
            const wchar_t next = text[endPos];
            const bool prevSpace = prev == L' ' || prev == L'\t' || prev == L'\r' || prev == L'\n';
            if (isWordChar(prev) && isWordChar(next))
                return true;
            if (!prevSpace && isNoLineStartPunct(next))
                return true;
            if (isNoLineEndOpenPunct(prev) && isWordChar(next))
                return true;
            if ((prev == L'\'' || prev == 0x2019) && isWordChar(next))
                return true;
        }
        pos = endPos;
    }
    return false;
}
DWRITE_TEXT_METRICS MeasureTextLayout(IDWriteFactory* factory, const std::wstring& font,
                                      const std::wstring& body, float fontSize, float lineSpacing,
                                      float maxWidth, bool bold, bool centerAligned, bool wrap,
                                      ComPtr<IDWriteTextLayout>& layout, bool wholeWord = false) {
    ComPtr<IDWriteTextFormat> format;
    const DWRITE_FONT_WEIGHT fontWeight = bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    CheckHR(factory->CreateTextFormat(font.c_str(), nullptr, fontWeight, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, fontSize, L"zh-CN", &format),
            "layout");
    const DWRITE_WORD_WRAPPING wrapMode =
        !wrap ? DWRITE_WORD_WRAPPING_NO_WRAP
              : (wholeWord ? DWRITE_WORD_WRAPPING_WHOLE_WORD : DWRITE_WORD_WRAPPING_WRAP);
    CheckHR(format->SetWordWrapping(wrapMode), "layout");
    const bool rtl = HasRtlScript(body);
    const bool complexVertical = HasComplexVerticalScript(body);
    if (rtl)
        CheckHR(format->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT), "layout");
    CheckHR(format->SetTextAlignment(centerAligned ? DWRITE_TEXT_ALIGNMENT_CENTER
                                                   : DWRITE_TEXT_ALIGNMENT_LEADING),
            "layout");
    const float effectiveSpacing = complexVertical ? std::max(lineSpacing, fontSize * 1.35f) : lineSpacing;
    const float baseline = complexVertical ? fontSize * .95f : fontSize * .8f;
    CheckHR(format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, effectiveSpacing, baseline),
            "layout");
    layout.Reset();
    CheckHR(factory->CreateTextLayout(body.c_str(), UINT32(body.size()), format.Get(), maxWidth, 100000.f,
                                      &layout),
            "layout");
    if (!rtl && !complexVertical) {
        ComPtr<IDWriteTextLayout1> spaced;
        if (SUCCEEDED(layout.As(&spaced)))
            spaced->SetCharacterSpacing(0.f, fontSize * .02f, 0.f,
                                        DWRITE_TEXT_RANGE{0, UINT32(body.size())});
    }
    DWRITE_TEXT_METRICS metrics{};
    CheckHR(layout->GetMetrics(&metrics), "layout");
    return metrics;
}
struct CoverWorkItem {
    size_t ownerIndex{};
    size_t eraseIndex{};
    RECT region{};
    RECT source{};
    COLORREF surfaceRef{};
    const std::vector<RECT>* detectedLines{};
    OrientedBox obb{};
    bool tiltedObb{};
    bool isColumn{};
    TextHaloInfo halo{};
    int grow{};
    float detectedHeight{};
    std::optional<COLORREF> textColor{};
    std::vector<unsigned char> cover;
};

uint64_t CoverRectHash(RECT r) {
    uint64_t h = 14695981039346656037ULL;
    for (LONG v : {r.left, r.top, r.right, r.bottom}) {
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(v));
        h *= 1099511628211ULL;
    }
    return h;
}

RECT ComputePaddedCoverRect(const RECT& rawBox, int boxGrow, const RECT& source, bool hasSourcePixels,
                            const Image& image, const std::vector<RECT>& protectedRegions) {
    RECT padded = rawBox;
    InflateRect(&padded, boxGrow, boxGrow);
    padded.left = std::max<LONG>(0, padded.left);
    padded.top = std::max<LONG>(0, padded.top);
    padded.right = std::min<LONG>(image.width, padded.right);
    padded.bottom = std::min<LONG>(image.height, padded.bottom);
    if (hasSourcePixels) {
        for (const auto& other : protectedRegions) {
            if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                continue;
            if (other.top < padded.bottom && other.bottom > padded.top) {
                if (other.right <= rawBox.left)
                    padded.left = std::max(padded.left, (rawBox.left + other.right + 1) / 2);
                else if (other.right <= rawBox.left + 8 && other.left < rawBox.left)
                    padded.left = std::max(padded.left, rawBox.left);
                if (other.left >= rawBox.right)
                    padded.right = std::min(padded.right, (rawBox.right + other.left) / 2);
                else if (other.left >= rawBox.right - 8 && other.right > rawBox.right)
                    padded.right = std::min(padded.right, rawBox.right);
            }
            if (other.left < padded.right && other.right > padded.left) {
                if (other.bottom <= rawBox.top)
                    padded.top = std::max(padded.top, (rawBox.top + other.bottom + 1) / 2);
                else if (other.bottom <= rawBox.top + 8 && other.top < rawBox.top)
                    padded.top = std::max(padded.top, rawBox.top);
                if (other.top >= rawBox.bottom)
                    padded.bottom = std::min(padded.bottom, (rawBox.bottom + other.top) / 2);
                else if (other.top >= rawBox.bottom - 8 && other.bottom > rawBox.bottom)
                    padded.bottom = std::min(padded.bottom, rawBox.bottom);
            }
        }
    }
    return padded;
}

std::vector<unsigned char> BuildRegionCover(const Image& image, const RECT& region, COLORREF surfaceRef,
                                            const RECT& source, const std::vector<RECT>& detectedLines,
                                            const OrientedBox& obb, bool tiltedObb, bool isColumn, int grow,
                                            float detectedHeight, std::optional<COLORREF> textColor,
                                            const std::vector<RECT>& protectedRegions) {
    const auto band = [&](int x0, int x1, int y0, int y1, bool excludeGlyph) -> std::optional<COLORREF> {
        x0 = std::max(0, x0);
        x1 = std::min(image.width, x1);
        y0 = std::max(0, y0);
        y1 = std::min(image.height, y1);
        if (x1 - x0 < 1 || y1 - y0 < 1)
            return std::nullopt;
        const int stepX = std::max(1, (x1 - x0) / 6), stepY = std::max(1, (y1 - y0) / 8);
        const COLORREF glyph = textColor.value_or(RGB(0, 0, 0));
        const bool skipGlyph = excludeGlyph && textColor.has_value();
        long long sums[3]{};
        int count = 0;
        for (int y = y0; y < y1; y += stepY)
            for (int x = x0; x < x1; x += stepX) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                if (skipGlyph && std::abs(p[2] - GetRValue(glyph)) + std::abs(p[1] - GetGValue(glyph)) +
                                         std::abs(p[0] - GetBValue(glyph)) <
                                     90)
                    continue;
                sums[0] += p[2];
                sums[1] += p[1];
                sums[2] += p[0];
                ++count;
            }
        if (count < 4)
            return std::nullopt;
        return RGB(int(sums[0] / count), int(sums[1] / count), int(sums[2] / count));
    };
    // The artwork supplies the backdrop; the four corner samples keep its gradients continuous.
    std::vector<unsigned char> cover;
    const int coverWidth = int(region.right - region.left);
    const int coverHeight = int(region.bottom - region.top);
    if (coverWidth <= 0 || coverHeight <= 0 || !Valid(region))
        return cover;
    const COLORREF glyphColor = textColor.value_or(RGB(0, 0, 0));
    const bool hasGlyphColor = textColor.has_value();
    // Guard against inverted surfaceRef (e.g. dense bold white heading hijacking tile mode):
    // if surfaceRef landed on the glyph color itself, rescue it from the exterior top/bottom strip.
    if (hasGlyphColor &&
        std::abs(int(GetRValue(surfaceRef)) - int(GetRValue(glyphColor))) +
                std::abs(int(GetGValue(surfaceRef)) - int(GetGValue(glyphColor))) +
                std::abs(int(GetBValue(surfaceRef)) - int(GetBValue(glyphColor))) <
            55) {
        std::vector<int> eR, eG, eB;
        const int ex0 = std::max(0, int(region.left) - 4);
        const int ex1 = std::min(image.width, int(region.right) + 4);
        const int eyTop0 = std::max(0, int(region.top) - 5);
        const int eyBot1 = std::min(image.height, int(region.bottom) + 5);
        auto pushExt = [&](int sx, int sy) {
            const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
            if (std::abs(int(p[2]) - GetRValue(glyphColor)) +
                    std::abs(int(p[1]) - GetGValue(glyphColor)) +
                    std::abs(int(p[0]) - GetBValue(glyphColor)) >=
                55) {
                eR.push_back(p[2]);
                eG.push_back(p[1]);
                eB.push_back(p[0]);
            }
        };
        for (int y = eyTop0; y < int(region.top); ++y)
            for (int x = ex0; x < ex1; ++x)
                pushExt(x, y);
        for (int y = int(region.bottom); y < eyBot1; ++y)
            for (int x = ex0; x < ex1; ++x)
                pushExt(x, y);
        if (eR.size() >= 8) {
            const size_t mid = eR.size() / 2;
            std::nth_element(eR.begin(), eR.begin() + mid, eR.end());
            std::nth_element(eG.begin(), eG.begin() + mid, eG.end());
            std::nth_element(eB.begin(), eB.begin() + mid, eB.end());
            surfaceRef = RGB(eR[mid], eG[mid], eB[mid]);
        }
    }
    const int reach = std::max(6, grow * 3);
    const auto cornerColor = [&](int x0, int x1, int y0, int y1, COLORREF fallback) {
        auto sampled = band(x0, x1, y0, y1, true);
        if (!sampled)
            return fallback;
        const int d = std::abs(int(GetRValue(*sampled)) - int(GetRValue(surfaceRef))) +
                      std::abs(int(GetGValue(*sampled)) - int(GetGValue(surfaceRef))) +
                      std::abs(int(GetBValue(*sampled)) - int(GetBValue(surfaceRef)));
        return d <= 36 ? *sampled : fallback;
    };
    const COLORREF topLeft = cornerColor(int(region.left) - reach, int(region.left) - 1,
                                         int(region.top) - reach, int(region.top) - 1, surfaceRef);
    const COLORREF topRight = cornerColor(int(region.right) + 1, int(region.right) + reach,
                                          int(region.top) - reach, int(region.top) - 1, surfaceRef);
    const COLORREF bottomLeft = cornerColor(int(region.left) - reach, int(region.left) - 1,
                                            int(region.bottom) + 1, int(region.bottom) + reach,
                                            surfaceRef);
    const COLORREF bottomRight = cornerColor(int(region.right) + 1, int(region.right) + reach,
                                             int(region.bottom) + 1, int(region.bottom) + reach,
                                             surfaceRef);
    const int corner[4][3] = {
        {GetRValue(topLeft), GetGValue(topLeft), GetBValue(topLeft)},
        {GetRValue(topRight), GetGValue(topRight), GetBValue(topRight)},
        {GetRValue(bottomLeft), GetGValue(bottomLeft), GetBValue(bottomLeft)},
        {GetRValue(bottomRight), GetGValue(bottomRight), GetBValue(bottomRight)}};
    // The backdrop of each block is its per-channel median. Glyphs cover less than half of a
    // block, so the median reproduces the surface exactly: a white page stays white under dark
    // glyphs, and dark scenery stays dark under light glyphs. An average would fold the glyph
    // colour into the backdrop and leave a grey patch wherever text was replaced.
    constexpr int blockSize = 24;
    const int blocksX = (coverWidth + blockSize - 1) / blockSize;
    const int blocksY = (coverHeight + blockSize - 1) / blockSize;
    std::vector<int> blockRed(size_t(blocksX) * size_t(blocksY), 0);
    std::vector<int> blockGreen(size_t(blocksX) * size_t(blocksY), 0);
    std::vector<int> blockBlue(size_t(blocksX) * size_t(blocksY), 0);
    std::vector<int> blockSpread(size_t(blocksX) * size_t(blocksY), 4);
    {
        std::vector<int> histogram(256);
        std::vector<int> reds, greens, blues;
        std::vector<int> closeReds, closeGreens, closeBlues;
        std::vector<int> smoothReds, smoothGreens, smoothBlues;
        std::vector<int> localSmoothReds, localSmoothGreens, localSmoothBlues;
        for (int by = 0; by < blocksY; ++by)
            for (int bx = 0; bx < blocksX; ++bx) {
                reds.clear();
                greens.clear();
                blues.clear();
                closeReds.clear();
                closeGreens.clear();
                closeBlues.clear();
                smoothReds.clear();
                smoothGreens.clear();
                smoothBlues.clear();
                localSmoothReds.clear();
                localSmoothGreens.clear();
                localSmoothBlues.clear();
                const int x0 = bx * blockSize, x1 = std::min(coverWidth, x0 + blockSize);
                const int y0 = by * blockSize, y1 = std::min(coverHeight, y0 + blockSize);
                for (int y = y0; y < y1; ++y)
                    for (int x = x0; x < x1; ++x) {
                        const int sx = std::clamp(int(region.left) + x, 0, image.width - 1);
                        const int sy = std::clamp(int(region.top) + y, 0, image.height - 1);
                        const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                        reds.push_back(p[2]);
                        greens.push_back(p[1]);
                        blues.push_back(p[0]);
                        const int distSurface = std::abs(int(p[2]) - GetRValue(surfaceRef)) +
                                                std::abs(int(p[1]) - GetGValue(surfaceRef)) +
                                                std::abs(int(p[0]) - GetBValue(surfaceRef));
                        const int distGlyph =
                            hasGlyphColor ? (std::abs(int(p[2]) - GetRValue(glyphColor)) +
                                             std::abs(int(p[1]) - GetGValue(glyphColor)) +
                                             std::abs(int(p[0]) - GetBValue(glyphColor)))
                                          : 999;
                        if (distSurface < 96 && distGlyph >= 42) {
                            closeReds.push_back(p[2]);
                            closeGreens.push_back(p[1]);
                            closeBlues.push_back(p[0]);
                        }
                        const auto* pl =
                            &image.bgra[(size_t(sy) * image.width + std::max(0, sx - 1)) * 4];
                        const auto* pr = &image.bgra[(size_t(sy) * image.width +
                                                      std::min(image.width - 1, sx + 1)) *
                                                     4];
                        const auto* pu =
                            &image.bgra[(size_t(std::max(0, sy - 1)) * image.width + sx) * 4];
                        const auto* pd =
                            &image.bgra[(size_t(std::min(image.height - 1, sy + 1)) * image.width +
                                         sx) *
                                        4];
                        const auto diffL1 = [](const unsigned char* a, const unsigned char* b) {
                            return std::abs(int(a[2]) - int(b[2])) +
                                   std::abs(int(a[1]) - int(b[1])) +
                                   std::abs(int(a[0]) - int(b[0]));
                        };
                        const int grad =
                            std::max({diffL1(p, pl), diffL1(p, pr), diffL1(p, pu), diffL1(p, pd)});
                        if (grad <= 24 && distSurface < 110 && distGlyph >= 54) {
                            smoothReds.push_back(p[2]);
                            smoothGreens.push_back(p[1]);
                            smoothBlues.push_back(p[0]);
                        }
                        if (grad <= 24 && (!hasGlyphColor || distGlyph >= 72)) {
                            localSmoothReds.push_back(p[2]);
                            localSmoothGreens.push_back(p[1]);
                            localSmoothBlues.push_back(p[0]);
                        }
                    }
                if (smoothReds.size() >= 6) {
                    reds.swap(smoothReds);
                    greens.swap(smoothGreens);
                    blues.swap(smoothBlues);
                } else if (closeReds.size() >= 6) {
                    reds.swap(closeReds);
                    greens.swap(closeGreens);
                    blues.swap(closeBlues);
                } else if (localSmoothReds.size() >= 6) {
                    // On steep multi-stop gradients, far left/right stops diverge from the
                    // region-wide surfaceRef; use local smooth non-glyph backdrop directly.
                    reds.swap(localSmoothReds);
                    greens.swap(localSmoothGreens);
                    blues.swap(localSmoothBlues);
                } else {
                    // Dense bold glyphs filled this 24x24 block: recover the local backdrop from
                    // the clean exterior strips directly above and below this column slice rather
                    // than letting thick flat glyph interiors win the median.
                    std::vector<int> extR, extG, extB;
                    const int sx0 = std::clamp(int(region.left) + x0, 0, image.width - 1);
                    const int sx1 = std::clamp(int(region.left) + x1, sx0 + 1, image.width);
                    const int syTop0 = std::max(0, int(region.top) - 5);
                    const int syBot1 = std::min(image.height, int(region.bottom) + 5);
                    auto collectExt = [&](int sx, int sy) {
                        const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                        const int dg =
                            hasGlyphColor ? (std::abs(int(p[2]) - GetRValue(glyphColor)) +
                                             std::abs(int(p[1]) - GetGValue(glyphColor)) +
                                             std::abs(int(p[0]) - GetBValue(glyphColor)))
                                          : 999;
                        if (dg >= 54) {
                            extR.push_back(p[2]);
                            extG.push_back(p[1]);
                            extB.push_back(p[0]);
                        }
                    };
                    for (int sy = syTop0; sy < int(region.top); ++sy)
                        for (int sx = sx0; sx < sx1; ++sx)
                            collectExt(sx, sy);
                    for (int sy = int(region.bottom); sy < syBot1; ++sy)
                        for (int sx = sx0; sx < sx1; ++sx)
                            collectExt(sx, sy);
                    if (extR.size() >= 6) {
                        reds.swap(extR);
                        greens.swap(extG);
                        blues.swap(extB);
                    } else if (closeReds.size() >= 4) {
                        reds.swap(closeReds);
                        greens.swap(closeGreens);
                        blues.swap(closeBlues);
                    } else {
                        reds.assign(1, GetRValue(surfaceRef));
                        greens.assign(1, GetGValue(surfaceRef));
                        blues.assign(1, GetBValue(surfaceRef));
                    }
                }
                const auto medianOf = [&histogram](std::vector<int>& values) -> int {
                    std::fill(histogram.begin(), histogram.end(), 0);
                    for (int value : values)
                        ++histogram[size_t(std::clamp(value, 0, 255))];
                    const int target = int(values.size() / 2) + 1;
                    int seen = 0;
                    for (int value = 0; value < 256; ++value) {
                        seen += histogram[size_t(value)];
                        if (seen >= target)
                            return value;
                    }
                    return 255;
                };
                const size_t block = size_t(by) * size_t(blocksX) + size_t(bx);
                const int medR = medianOf(reds);
                const int medG = medianOf(greens);
                const int medB = medianOf(blues);
                blockRed[block] = medR;
                blockGreen[block] = medG;
                blockBlue[block] = medB;
                long long spreadSum = 0;
                for (size_t k = 0; k < reds.size(); ++k)
                    spreadSum += std::abs(reds[k] - medR) + std::abs(greens[k] - medG) +
                                 std::abs(blues[k] - medB);
                blockSpread[block] =
                    reds.empty() ? 4 : int(std::clamp<long long>(spreadSum / long(reds.size()), 1, 24));
            }
    }
    std::vector<unsigned char> glyphMask(size_t(coverWidth) * size_t(coverHeight), 0);
    std::vector<unsigned char> rawInk(size_t(coverWidth) * size_t(coverHeight), 0);
    std::vector<unsigned char> structMask(size_t(coverWidth) * size_t(coverHeight), 0);
    const int surfLumAll = (GetRValue(surfaceRef) + GetGValue(surfaceRef) + GetBValue(surfaceRef)) / 3;
    const int glyphLumAll =
        hasGlyphColor ? (GetRValue(glyphColor) + GetGValue(glyphColor) + GetBValue(glyphColor)) / 3 : 0;
    const bool brightColumnOnDark = isColumn && hasGlyphColor && surfLumAll < 95 && glyphLumAll >= 190;
    // Clean-moat barrier: once expansion outside `source` has crossed >= 2 clean surface
    // pixels, any further ink encountered farther out belongs to an enclosing pill rim,
    // swatch border, or adjacent icon rather than leftover strokes of this text.
    RECT moatBounds{brightColumnOnDark ? std::min<LONG>(region.left, source.left - grow) : (source.left - grow),
                    brightColumnOnDark ? std::min<LONG>(region.top, source.top - grow) : (source.top - grow),
                    isColumn ? std::max<LONG>(region.right, source.right + grow)
                               : (source.right + grow),
                    brightColumnOnDark ? std::max<LONG>(region.bottom, source.bottom + grow)
                                       : (source.bottom + grow)};
    if (!brightColumnOnDark) {
        const int sR = GetRValue(surfaceRef), sG = GetGValue(surfaceRef),
                  sB = GetBValue(surfaceRef);
        const LONG scanY0 = std::clamp<LONG>(std::max(region.top, source.top), 0, image.height);
        const LONG scanY1 = std::clamp<LONG>(std::min(region.bottom, source.bottom), scanY0, image.height);
        const LONG scanX0 = std::clamp<LONG>(std::max(region.left, source.left), 0, image.width);
        const LONG scanX1 =
            isColumn ? std::clamp<LONG>(region.right, scanX0, image.width)
                       : std::clamp<LONG>(std::min(region.right, source.right), scanX0, image.width);
        auto colClean = [&](LONG sx) {
            if (sx < 0 || sx >= image.width || scanY1 <= scanY0)
                return false;
            for (LONG sy = scanY0; sy < scanY1; ++sy) {
                const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                if (std::abs(int(p[2]) - sR) + std::abs(int(p[1]) - sG) +
                        std::abs(int(p[0]) - sB) >=
                    30)
                    return false;
            }
            return true;
        };
        auto rowClean = [&](LONG sy) {
            if (sy < 0 || sy >= image.height || scanX1 <= scanX0)
                return false;
            for (LONG sx = scanX0; sx < scanX1; ++sx) {
                const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                if (std::abs(int(p[2]) - sR) + std::abs(int(p[1]) - sG) +
                        std::abs(int(p[0]) - sB) >=
                    30)
                    return false;
            }
            return true;
        };
        int cleanRun = 0;
        for (LONG sx = scanX0; sx < std::min(scanX1, scanX0 + 3) && colClean(sx); ++sx)
            ++cleanRun;
        for (LONG sx = scanX0 - 1; sx >= region.left; --sx) {
            if (colClean(sx)) {
                ++cleanRun;
            } else if (cleanRun >= 2) {
                moatBounds.left = std::max(moatBounds.left, sx + 1);
                break;
            }
        }
        cleanRun = 0;
        for (LONG sx = scanX1 - 1; sx >= std::max(scanX0, scanX1 - 3) && colClean(sx);
             --sx)
            ++cleanRun;
        for (LONG sx = scanX1; sx < region.right; ++sx) {
            if (colClean(sx)) {
                ++cleanRun;
            } else if (cleanRun >= 2) {
                moatBounds.right = std::min(moatBounds.right, sx - 1);
                break;
            }
        }
        cleanRun = 0;
        for (LONG sy = scanY0; sy < std::min(scanY1, scanY0 + 3) && rowClean(sy); ++sy)
            ++cleanRun;
        for (LONG sy = scanY0 - 1; sy >= region.top; --sy) {
            if (rowClean(sy)) {
                ++cleanRun;
            } else if (cleanRun >= 2) {
                moatBounds.top = std::max(moatBounds.top, sy + 1);
                break;
            }
        }
        cleanRun = 0;
        for (LONG sy = scanY1 - 1; sy >= std::max(scanY0, scanY1 - 3) && rowClean(sy);
             --sy)
            ++cleanRun;
        for (LONG sy = scanY1; sy < region.bottom; ++sy) {
            if (rowClean(sy)) {
                ++cleanRun;
            } else if (cleanRun >= 2) {
                moatBounds.bottom = std::min(moatBounds.bottom, sy - 1);
                break;
            }
        }
    }
    // Restrict glyph erasure strictly to detected lines (or rotated OBB bounds) so staggered
    // or curved corners between connected speech bubbles never lose bubble borders or scenery.
    const auto insideDetectedLine = [&](int sx, int sy) {
        if (sx < moatBounds.left || sx > moatBounds.right || sy < moatBounds.top ||
            sy > moatBounds.bottom)
            return false;
        if (tiltedObb) {
            const float rad = -obb.angleDeg * 3.14159265f / 180.f;
            const float ca = std::cos(rad), sa = std::sin(rad);
            const float dx = float(sx) - obb.centerX;
            const float dy = float(sy) - obb.centerY;
            const float lx = dx * ca - dy * sa;
            const float ly = dx * sa + dy * ca;
            return std::abs(lx) <= obb.width * .5f + 2.5f &&
                   std::abs(ly) <= obb.height * .5f + 2.5f;
        }
        if (!detectedLines.empty()) {
            const int hGrow = isColumn ? (brightColumnOnDark ? 5 : 1) : std::min(3, grow);
            const int vGrow = isColumn ? (brightColumnOnDark ? 5 : 2) : std::min(3, grow);
            return std::any_of(detectedLines.begin(), detectedLines.end(),
                               [&](RECT line) {
                                   const int rReach =
                                       (isColumn && region.right > line.right)
                                           ? std::max(hGrow, int(region.right - line.right))
                                           : hGrow;
                                   return sx >= line.left - hGrow && sx <= line.right + rReach &&
                                          sy >= line.top - vGrow && sy <= line.bottom + vGrow;
                               });
        }
        return sx >= source.left - grow && sx <= source.right + grow &&
               sy >= source.top - grow && sy <= source.bottom + grow;
    };
    for (int y = 0; y < coverHeight; ++y) {
        for (int x = 0; x < coverWidth; ++x) {
            const int sx = std::clamp(int(region.left) + x, 0, image.width - 1);
            const int sy = std::clamp(int(region.top) + y, 0, image.height - 1);
            const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
            const size_t block = size_t(y / blockSize) * size_t(blocksX) + size_t(x / blockSize);
            const int meanR = blockRed[block];
            const int meanG = blockGreen[block];
            const int meanB = blockBlue[block];
            const int departure = std::abs(int(p[2]) - meanR) + std::abs(int(p[1]) - meanG) +
                                  std::abs(int(p[0]) - meanB);
            const int threshold = std::clamp(blockSpread[block] * 3 + 16, 18, 52);
            const int distToGlyph =
                hasGlyphColor ? (std::abs(int(p[2]) - GetRValue(glyphColor)) +
                                 std::abs(int(p[1]) - GetGValue(glyphColor)) +
                                 std::abs(int(p[0]) - GetBValue(glyphColor)))
                              : 999;
            const int glyphSurfDiff =
                std::abs(GetRValue(glyphColor) - GetRValue(surfaceRef)) +
                std::abs(GetGValue(glyphColor) - GetGValue(surfaceRef)) +
                std::abs(GetBValue(glyphColor) - GetBValue(surfaceRef));
            const bool closerToGlyph =
                hasGlyphColor &&
                ((departure > 14 && distToGlyph < departure) ||
                 (isColumn && glyphSurfDiff >= 96 && distToGlyph <= 64));
            unsigned char active = (departure > threshold || closerToGlyph) ? 1 : 0;
            // White-haloed black kanji or dark-outlined white kanji on dark panels:
            // mark enclosed dark strokes or dark outline rings adjacent to bright glyph pixels.
            if (!active && brightColumnOnDark && insideDetectedLine(sx, sy)) {
                const int pLum = (int(p[2]) + int(p[1]) + int(p[0])) / 3;
                if (pLum <= std::max(28, surfLumAll - 6)) {
                    bool nearBright = false;
                    for (int oy = -5; oy <= 5 && !nearBright; ++oy)
                        for (int ox = -5; ox <= 5; ++ox) {
                            if (ox * ox + oy * oy > 29)
                                continue;
                            const int nx = std::clamp(sx + ox, 0, image.width - 1);
                            const int ny = std::clamp(sy + oy, 0, image.height - 1);
                            const auto* np = &image.bgra[(size_t(ny) * image.width + nx) * 4];
                            if ((int(np[2]) + int(np[1]) + int(np[0])) / 3 >= 155) {
                                nearBright = true;
                                break;
                            }
                        }
                    if (nearBright)
                        active = 1;
                }
            }
            rawInk[size_t(y) * coverWidth + x] = active;
            if (active && insideDetectedLine(sx, sy))
                glyphMask[size_t(y) * coverWidth + x] = 1;
        }
    }
    // Protect structural horizontal/vertical borders, table grid lines and form rules so
    // glyph erasure never punches holes in table outlines or underlines outside text rows.
    const auto insideOtherRegion = [&](int sx, int sy) -> bool {
        for (const auto& other : protectedRegions) {
            if (!Valid(other) || EqualRect(&other, &source))
                continue;
            if (sx >= other.left - 1 && sx < other.right + 1 &&
                sy >= other.top - 1 && sy < other.bottom + 1)
                return true;
        }
        if (isColumn && detectedLines.size() >= 2) {
            for (const auto& ln : detectedLines) {
                if (sx >= ln.left && sx < ln.right && sy >= ln.top && sy < ln.bottom &&
                    !(sx >= region.left && sx < region.right && sy >= region.top && sy < region.bottom))
                    return true;
            }
        }
        return false;
    };
    const auto outsideImgInk = [&](int sx, int sy) -> bool {
        if (sx < 0 || sx >= image.width || sy < 0 || sy >= image.height)
            return false;
        if (insideOtherRegion(sx, sy))
            return false;
        const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
        // Compare against the nearest cover block's local backdrop rather than a single
        // region-wide surfaceRef so smooth horizontal/vertical gradients never misclassify
        // dark or bright gradient stops outside a cover box as continuous ink strokes.
        const int bx = std::clamp((sx - int(region.left)) / blockSize, 0, blocksX - 1);
        const int by = std::clamp((sy - int(region.top)) / blockSize, 0, blocksY - 1);
        const size_t blk = size_t(by) * size_t(blocksX) + size_t(bx);
        const int dSurf = std::abs(int(p[2]) - blockRed[blk]) +
                          std::abs(int(p[1]) - blockGreen[blk]) +
                          std::abs(int(p[0]) - blockBlue[blk]);
        const int dGlyph = hasGlyphColor ? (std::abs(int(p[2]) - GetRValue(glyphColor)) +
                                            std::abs(int(p[1]) - GetGValue(glyphColor)) +
                                            std::abs(int(p[0]) - GetBValue(glyphColor)))
                                         : 999;
        return dSurf >= 36 || dGlyph < dSurf;
    };
    for (int y = 0; y < coverHeight; ++y) {
        const int sy = int(region.top) + y;
        const bool outsideSourceY = sy < source.top || sy >= source.bottom;
        int x = 0;
        while (x < coverWidth) {
            if (!rawInk[size_t(y) * coverWidth + x]) {
                ++x;
                continue;
            }
            const int x0 = x;
            int gap = 0;
            while (x < coverWidth) {
                if (rawInk[size_t(y) * coverWidth + x]) {
                    gap = 0;
                    ++x;
                } else if (gap == 0 && x + 1 < coverWidth && rawInk[size_t(y) * coverWidth + x + 1]) {
                    gap = 1;
                    ++x;
                } else {
                    break;
                }
            }
            const int x1 = (x > x0 && !rawInk[size_t(y) * coverWidth + x - 1]) ? x - 1 : x;
            const int runLen = x1 - x0;
            if (runLen < 12)
                continue;
            int thinCols = 0;
            for (int k = x0; k < x1; ++k) {
                int up = y, down = y;
                while (up > 0 && y - up < 5 && rawInk[size_t(up - 1) * coverWidth + k])
                    --up;
                while (down + 1 < coverHeight && down - y < 5 &&
                       rawInk[size_t(down + 1) * coverWidth + k])
                    ++down;
                if (down - up + 1 <= 4)
                    ++thinCols;
            }
            if (thinCols * 10 < runLen * 7)
                continue;
            const bool fullSpan =
                runLen >= std::max(outsideSourceY ? 28 : 40, int(coverWidth * (outsideSourceY ? .60f : .76f)));
            const bool continuesLeft =
                x0 <= 1 && region.left >= 3 &&
                (outsideImgInk(int(region.left) - 2, sy) ||
                 outsideImgInk(int(region.left) - 3, sy));
            const bool continuesRight =
                x1 >= coverWidth - 1 && region.right + 2 < image.width &&
                (outsideImgInk(int(region.right) + 1, sy) ||
                 outsideImgInk(int(region.right) + 2, sy));
            const bool outsideRule =
                outsideSourceY && runLen >= std::max(16, int(detectedHeight * 1.1f)) &&
                !insideOtherRegion(int(region.left) + (x0 + x1) / 2, sy);
            if (fullSpan || continuesLeft || continuesRight || outsideRule) {
                // Extend a horizontal structural rule into an adjacent row (y - 1 / y + 1)
                // only when that row itself spans almost the entire run (e.g. an anti-aliased
                // border halo); never climb into sparse glyph serifs resting above an underline.
                auto rowSpansRun = [&](int yy) -> bool {
                    if (yy < 0 || yy >= coverHeight)
                        return false;
                    int hits = 0;
                    for (int k = x0; k < x1; ++k)
                        if (rawInk[size_t(yy) * coverWidth + k])
                            ++hits;
                    return hits * 100 >= runLen * 85;
                };
                const bool extendUp = rowSpansRun(y - 1);
                const bool extendDown = rowSpansRun(y + 1);
                for (int k = x0; k < x1; ++k) {
                    if (rawInk[size_t(y) * coverWidth + k])
                        structMask[size_t(y) * coverWidth + k] = 1;
                    if (extendUp && rawInk[size_t(y - 1) * coverWidth + k])
                        structMask[size_t(y - 1) * coverWidth + k] = 1;
                    if (extendDown && rawInk[size_t(y + 1) * coverWidth + k])
                        structMask[size_t(y + 1) * coverWidth + k] = 1;
                }
            }
        }
    }
    for (int x = 0; x < coverWidth; ++x) {
        const int sx = int(region.left) + x;
        const bool outsideSourceX = sx < source.left || sx >= source.right;
        int y = 0;
        while (y < coverHeight) {
            if (!rawInk[size_t(y) * coverWidth + x]) {
                ++y;
                continue;
            }
            const int y0 = y;
            int gap = 0;
            while (y < coverHeight) {
                if (rawInk[size_t(y) * coverWidth + x]) {
                    gap = 0;
                    ++y;
                } else if (gap == 0 && y + 1 < coverHeight && rawInk[size_t(y + 1) * coverWidth + x]) {
                    gap = 1;
                    ++y;
                } else {
                    break;
                }
            }
            const int y1 = (y > y0 && !rawInk[size_t(y - 1) * coverWidth + x]) ? y - 1 : y;
            const int runLen = y1 - y0;
            const int minVRun = outsideSourceX ? std::max(6, coverHeight / 3) : 12;
            if (runLen < minVRun)
                continue;
            int thinRows = 0, clearRows = 0;
            for (int k = y0; k < y1; ++k) {
                int l = x, r = x;
                while (l > 0 && x - l < 5 && rawInk[size_t(k) * coverWidth + (l - 1)])
                    --l;
                while (r + 1 < coverWidth && r - x < 5 && rawInk[size_t(k) * coverWidth + (r + 1)])
                    ++r;
                if (r - l + 1 <= 4) {
                    ++thinRows;
                    const bool clearL = (l < 2) || !rawInk[size_t(k) * coverWidth + (l - 2)];
                    const bool clearR =
                        (r + 2 >= coverWidth) || !rawInk[size_t(k) * coverWidth + (r + 2)];
                    if (clearL && clearR)
                        ++clearRows;
                }
            }
            if (thinRows * 10 < runLen * 7)
                continue;
            const int syMid = int(region.top) + (y0 + y1) / 2;
            if (insideOtherRegion(sx, syMid))
                continue;
            const bool continuesTop =
                y0 <= 1 && region.top >= 3 &&
                (outsideImgInk(sx, int(region.top) - 2) ||
                 outsideImgInk(sx, int(region.top) - 3));
            const bool continuesBottom =
                y1 >= coverHeight - 1 && region.bottom + 2 < image.height &&
                (outsideImgInk(sx, int(region.bottom) + 1) ||
                 outsideImgInk(sx, int(region.bottom) + 2));
            // A genuine vertical divider or table rule either continues past the cover
            // bounds (outside neighboring text boxes) or spans the full cover height
            // outside source text; glyph stems ("l", "I", "1", "m", "d") never qualify.
            const bool continuousDivider =
                (continuesTop || continuesBottom) && runLen >= std::max(14, int(coverHeight * .65f));
            const bool edgeFrameBorder =
                outsideSourceX && runLen >= std::max(14, coverHeight - 2) &&
                clearRows * 10 >= runLen * 8;
            if (continuousDivider || edgeFrameBorder) {
                for (int k = y0; k < y1; ++k) {
                    int l = x, r = x;
                    while (l > 0 && x - l < 4 && rawInk[size_t(k) * coverWidth + (l - 1)])
                        --l;
                    while (r + 1 < coverWidth && r - x < 4 && rawInk[size_t(k) * coverWidth + (r + 1)])
                        ++r;
                    if (r - l + 1 <= 4) {
                        for (int xx = l; xx <= r; ++xx)
                            structMask[size_t(k) * coverWidth + xx] = 1;
                    } else if (rawInk[size_t(k) * coverWidth + x]) {
                        structMask[size_t(k) * coverWidth + x] = 1;
                    }
                }
            }
        }
    }
    {
        // Protect curved speech-bubble outlines and continuous scenery strokes that exit the
        // repair region boundary and continue into surrounding artwork.
        const auto insideTightText = [&](int sx, int sy) -> bool {
            if (tiltedObb) {
                const float rad = -obb.angleDeg * 3.14159265f / 180.f;
                const float ca = std::cos(rad), sa = std::sin(rad);
                const float dx = float(sx) - obb.centerX;
                const float dy = float(sy) - obb.centerY;
                return std::abs(dx * ca - dy * sa) <= obb.width * .5f &&
                       std::abs(dx * sa + dy * ca) <= obb.height * .5f;
            }
            const int tightPad = brightColumnOnDark ? 5 : 0;
            if (!detectedLines.empty()) {
                return std::any_of(detectedLines.begin(), detectedLines.end(),
                                   [&](RECT line) {
                                       return sx >= line.left - tightPad && sx < line.right + tightPad &&
                                              sy >= line.top - tightPad && sy < line.bottom + tightPad;
                                   });
            }
            return sx >= source.left - tightPad && sx < source.right + tightPad &&
                   sy >= source.top - tightPad && sy < source.bottom + tightPad;
        };
        std::vector<unsigned char> visited(rawInk.size(), 0);
        std::vector<int> stack;
        std::vector<int> comp;
        for (int sy0 = 0; sy0 < coverHeight; ++sy0) {
            for (int sx0 = 0; sx0 < coverWidth; ++sx0) {
                const int startIdx = sy0 * coverWidth + sx0;
                if (!rawInk[size_t(startIdx)] || visited[size_t(startIdx)])
                    continue;
                visited[size_t(startIdx)] = 1;
                stack.clear();
                comp.clear();
                stack.push_back(startIdx);
                int borderExits = 0;
                int exitsLeft = 0, exitsRight = 0;
                int inTight = 0, outTight = 0;
                int minX = sx0, maxX = sx0, minY = sy0, maxY = sy0;
                while (!stack.empty()) {
                    const int cur = stack.back();
                    stack.pop_back();
                    comp.push_back(cur);
                    const int cx = cur % coverWidth;
                    const int cy = cur / coverWidth;
                    minX = std::min(minX, cx);
                    maxX = std::max(maxX, cx);
                    minY = std::min(minY, cy);
                    maxY = std::max(maxY, cy);
                    const int imgX = int(region.left) + cx;
                    const int imgY = int(region.top) + cy;
                    const bool insideText = insideTightText(imgX, imgY);
                    if (cx == 0 && (outsideImgInk(imgX - 1, imgY) || outsideImgInk(imgX - 2, imgY)))
                        ++exitsLeft;
                    if (cx == coverWidth - 1 &&
                        (outsideImgInk(imgX + 1, imgY) || outsideImgInk(imgX + 2, imgY)))
                        ++exitsRight;
                    if (insideText) {
                        ++inTight;
                    } else {
                        ++outTight;
                        if (cx == 0 && (outsideImgInk(imgX - 1, imgY) || outsideImgInk(imgX - 2, imgY)))
                            ++borderExits;
                        if (cx == coverWidth - 1 &&
                            (outsideImgInk(imgX + 1, imgY) || outsideImgInk(imgX + 2, imgY)))
                            ++borderExits;
                        if (cy == 0 && (outsideImgInk(imgX, imgY - 1) || outsideImgInk(imgX, imgY - 2)))
                            ++borderExits;
                        if (cy == coverHeight - 1 &&
                            (outsideImgInk(imgX, imgY + 1) || outsideImgInk(imgX, imgY + 2)))
                            ++borderExits;
                    }
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (!dx && !dy)
                                continue;
                            const int nx = cx + dx, ny = cy + dy;
                            if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                                continue;
                            const int nIdx = ny * coverWidth + nx;
                            if (!rawInk[size_t(nIdx)] || visited[size_t(nIdx)])
                                continue;
                            visited[size_t(nIdx)] = 1;
                            stack.push_back(nIdx);
                        }
                    }
                }
                const bool crossingBar =
                    isColumn && !brightColumnOnDark && exitsLeft >= 4 && exitsRight >= 4 &&
                    (maxX - minX + 1) >= coverWidth - 2 && comp.size() >= size_t(coverWidth) * 6;
                const bool sideEnteringBar =
                    isColumn && !brightColumnOnDark && comp.size() >= 24 &&
                    ((exitsLeft >= 4 && maxX <= (coverWidth * 2) / 3) ||
                     (exitsRight >= 4 && minX >= coverWidth / 3));
                if (crossingBar || sideEnteringBar) {
                    for (int idx : comp)
                        structMask[size_t(idx)] = 1;
                } else if (!brightColumnOnDark && borderExits > 0 && outTight > 0) {
                    const bool exteriorSpill = borderExits >= 3 && outTight * 10 >= (inTight + outTight) * 6;
                    for (int idx : comp) {
                        const int cx = idx % coverWidth, cy = idx / coverWidth;
                        const int gx = int(region.left) + cx, gy = int(region.top) + cy;
                        if (exteriorSpill) {
                            structMask[size_t(idx)] = 1;
                        } else if (!insideTightText(gx, gy)) {
                            // Never protect glyph tips poking 1-2 px past a tight DBNet box when
                            // the pixel matches the measured glyph color (e.g. tall bold capitals).
                            bool nearGlyphTip = false;
                            if (hasGlyphColor &&
                                (insideTightText(gx, gy + 1) || insideTightText(gx, gy + 2) ||
                                 insideTightText(gx, gy - 1) || insideTightText(gx, gy - 2))) {
                                const int sxC = std::clamp(gx, 0, image.width - 1);
                                const int syC = std::clamp(gy, 0, image.height - 1);
                                const auto* gp = &image.bgra[(size_t(syC) * image.width + sxC) * 4];
                                const int dg = std::abs(int(gp[2]) - GetRValue(glyphColor)) +
                                               std::abs(int(gp[1]) - GetGValue(glyphColor)) +
                                               std::abs(int(gp[0]) - GetBValue(glyphColor));
                                const size_t blk =
                                    size_t(cy / blockSize) * size_t(blocksX) + size_t(cx / blockSize);
                                const int ds = std::abs(int(gp[2]) - blockRed[blk]) +
                                               std::abs(int(gp[1]) - blockGreen[blk]) +
                                               std::abs(int(gp[0]) - blockBlue[blk]);
                                if (dg <= 76 && dg < ds)
                                    nearGlyphTip = true;
                            }
                            if (!nearGlyphTip)
                                structMask[size_t(idx)] = 1;
                        }
                    }
                }
            }
        }
    }
    for (size_t idx = 0; idx < glyphMask.size(); ++idx)
        if (structMask[idx])
            glyphMask[idx] = 0;
    // Measure backdrop variation strictly across blocks inside `source` so flat UI tabs or
    // buttons whose padded border touches a different window color never trigger photo relaxation.
    int maxBlockJump = 0;
    int interiorBlocks = 0;
    int flatInteriorBlocks = 0;
    const auto blockInsideSource = [&](int bx, int by) -> bool {
        const int x0 = int(region.left) + bx * blockSize;
        const int x1 = std::min(int(region.right), x0 + blockSize);
        const int y0 = int(region.top) + by * blockSize;
        const int y1 = std::min(int(region.bottom), y0 + blockSize);
        const int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        return cx >= source.left && cx < source.right && cy >= source.top && cy < source.bottom;
    };
    for (int by = 0; by < blocksY; ++by) {
        for (int bx = 0; bx < blocksX; ++bx) {
            if (!blockInsideSource(bx, by))
                continue;
            const size_t idx0 = size_t(by) * size_t(blocksX) + size_t(bx);
            ++interiorBlocks;
            const int dSurf = std::abs(blockRed[idx0] - GetRValue(surfaceRef)) +
                              std::abs(blockGreen[idx0] - GetGValue(surfaceRef)) +
                              std::abs(blockBlue[idx0] - GetBValue(surfaceRef));
            if (blockSpread[idx0] <= 5 && dSurf <= 24)
                ++flatInteriorBlocks;
            if (bx + 1 < blocksX && blockInsideSource(bx + 1, by)) {
                const size_t idxR = idx0 + 1;
                maxBlockJump = std::max(maxBlockJump,
                                        std::abs(blockRed[idx0] - blockRed[idxR]) +
                                            std::abs(blockGreen[idx0] - blockGreen[idxR]) +
                                            std::abs(blockBlue[idx0] - blockBlue[idxR]));
            }
            if (by + 1 < blocksY && blockInsideSource(bx, by + 1)) {
                const size_t idxD = idx0 + size_t(blocksX);
                maxBlockJump = std::max(maxBlockJump,
                                        std::abs(blockRed[idx0] - blockRed[idxD]) +
                                            std::abs(blockGreen[idx0] - blockGreen[idxD]) +
                                            std::abs(blockBlue[idx0] - blockBlue[idxD]));
            }
        }
    }
    const bool varyingPhotoSurface =
        interiorBlocks >= 4 && maxBlockJump > 28 && flatInteriorBlocks * 10 < interiorBlocks * 7;
    const int growRadSq = (!isColumn && varyingPhotoSurface && detectedHeight >= 22.f) ? 13 : 10;
    const int growRad = growRadSq > 10 ? 4 : 3;
    std::vector<unsigned char> grown = glyphMask;
    for (int y = 0; y < coverHeight; ++y)
        for (int x = 0; x < coverWidth; ++x) {
            if (!glyphMask[size_t(y) * coverWidth + x])
                continue;
            for (int dy = -growRad; dy <= growRad; ++dy)
                for (int dx = -growRad; dx <= growRad; ++dx) {
                    if (dx * dx + dy * dy > growRadSq)
                        continue;
                    const int nx = x + dx, ny = y + dy;
                    const int gsx = int(region.left) + nx, gsy = int(region.top) + ny;
                    if (nx >= 0 && nx < coverWidth && ny >= 0 && ny < coverHeight &&
                        gsx >= moatBounds.left && gsx <= moatBounds.right &&
                        gsy >= moatBounds.top && gsy <= moatBounds.bottom &&
                        !structMask[size_t(ny) * coverWidth + nx])
                        grown[size_t(ny) * coverWidth + nx] = 1;
                }
        }
    std::vector<unsigned char> haloMask(size_t(coverWidth) * size_t(coverHeight), 0);
    for (int y = 0; y < coverHeight; ++y)
        for (int x = 0; x < coverWidth; ++x) {
            if (!grown[size_t(y) * coverWidth + x])
                continue;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) {
                    const int nx = x + dx, ny = y + dy;
                    if (nx >= 0 && nx < coverWidth && ny >= 0 && ny < coverHeight &&
                        !grown[size_t(ny) * coverWidth + nx] &&
                        !structMask[size_t(ny) * coverWidth + nx])
                        haloMask[size_t(ny) * coverWidth + nx] = 1;
                }
        }
    cover.resize(size_t(coverWidth) * size_t(coverHeight) * 4);
    for (int y = 0; y < coverHeight; ++y)
        for (int x = 0; x < coverWidth; ++x) {
            auto* p = &cover[(size_t(y) * coverWidth + x) * 4];
            const int sx = std::clamp(int(region.left) + x, 0, image.width - 1);
            const int sy = std::clamp(int(region.top) + y, 0, image.height - 1);
            const auto* src = &image.bgra[(size_t(sy) * image.width + sx) * 4];
            p[0] = src[0];
            p[1] = src[1];
            p[2] = src[2];
            p[3] = 255;
        }
    std::vector<unsigned char> rowFull(size_t(coverHeight), 0);
    for (int y = 0; y < coverHeight; ++y) {
        int masked = 0;
        for (int x = 0; x < coverWidth; ++x)
            masked += grown[size_t(y) * coverWidth + x] ? 1 : 0;
        rowFull[size_t(y)] = masked == coverWidth ? 1 : 0;
        int x = 0;
        while (x < coverWidth) {
            if (!grown[size_t(y) * coverWidth + x]) {
                ++x;
                continue;
            }
            const int runStart = x;
            while (x < coverWidth && grown[size_t(y) * coverWidth + x])
                ++x;
            const int runEnd = x;
            int leftX = runStart - 1, rightX = runEnd;
            if (leftX > 0 && !grown[size_t(y) * coverWidth + (leftX - 1)] &&
                !structMask[size_t(y) * coverWidth + (leftX - 1)])
                --leftX;
            if (rightX + 1 < coverWidth && !grown[size_t(y) * coverWidth + (rightX + 1)] &&
                !structMask[size_t(y) * coverWidth + (rightX + 1)])
                ++rightX;
            const bool hasLeft = leftX >= 0 && !structMask[size_t(y) * coverWidth + leftX],
                       hasRight = rightX < coverWidth && !structMask[size_t(y) * coverWidth + rightX];
            for (int k = runStart; k < runEnd; ++k) {
                auto* p = &cover[(size_t(y) * coverWidth + k) * 4];
                int yUp = y - 1;
                while (yUp >= 0 && (grown[size_t(yUp) * coverWidth + k] ||
                                    structMask[size_t(yUp) * coverWidth + k]))
                    --yUp;
                if (yUp > 0 && !grown[size_t(yUp - 1) * coverWidth + k] &&
                    !structMask[size_t(yUp - 1) * coverWidth + k])
                    --yUp;
                int yDown = y + 1;
                while (yDown < coverHeight && (grown[size_t(yDown) * coverWidth + k] ||
                                               structMask[size_t(yDown) * coverWidth + k]))
                    ++yDown;
                if (yDown + 1 < coverHeight && !grown[size_t(yDown + 1) * coverWidth + k] &&
                    !structMask[size_t(yDown + 1) * coverWidth + k])
                    ++yDown;
                const auto* upPixel =
                    yUp >= 0 ? &cover[(size_t(yUp) * coverWidth + k) * 4] : nullptr;
                const auto* downPixel =
                    yDown < coverHeight ? &cover[(size_t(yDown) * coverWidth + k) * 4] : nullptr;
                const auto* leftPixel =
                    hasLeft ? &cover[(size_t(y) * coverWidth + leftX) * 4] : nullptr;
                const auto* rightPixel =
                    hasRight ? &cover[(size_t(y) * coverWidth + rightX) * 4] : nullptr;
                const float vBias = (runEnd - runStart > 8) ? 2.2f : 1.4f;
                const size_t localBlk =
                    size_t(std::clamp(y / blockSize, 0, blocksY - 1)) * size_t(blocksX) +
                    size_t(std::clamp(k / blockSize, 0, blocksX - 1));
                const auto sampleNearSurface = [&](const unsigned char* sample) {
                    if (!sample)
                        return false;
                    return std::abs(int(sample[2]) - blockRed[localBlk]) +
                               std::abs(int(sample[1]) - blockGreen[localBlk]) +
                               std::abs(int(sample[0]) - blockBlue[localBlk]) <
                           56;
                };
                const bool preferSurfaceSamples =
                    sampleNearSurface(upPixel) || sampleNearSurface(downPixel) ||
                    sampleNearSurface(leftPixel) || sampleNearSurface(rightPixel);
                float sumW = 0.f, accum[3]{};
                auto addSample = [&](const unsigned char* sample, float dist, float factor) {
                    if (!sample)
                        return;
                    if (preferSurfaceSamples && !sampleNearSurface(sample))
                        return;
                    const float w = factor / std::max(1.f, dist);
                    accum[0] += float(sample[0]) * w;
                    accum[1] += float(sample[1]) * w;
                    accum[2] += float(sample[2]) * w;
                    sumW += w;
                };
                addSample(upPixel, float(y - yUp), vBias);
                addSample(downPixel, float(yDown - y), vBias);
                addSample(leftPixel, float(k - leftX), 1.f);
                addSample(rightPixel, float(rightX - k), 1.f);
                if (sumW > 0.f) {
                    for (int c = 0; c < 3; ++c)
                        p[c] = static_cast<unsigned char>(
                            std::clamp(int(accum[c] / sumW + .5f), 0, 255));
                    p[3] = 255;
                }
            }
        }
    }
    // Smooth the repaired strokes inside the mask: scanline interpolation along a large heading
    // leaves faint vertical banding where the letter stems stood, and a short blur removes it
    // while the rim still blends into the untouched artwork.
    for (int pass = 0; pass < 3; ++pass) {
        std::vector<unsigned char> scratch(cover);
        for (int y = 1; y + 1 < coverHeight; ++y)
            for (int x = 1; x + 1 < coverWidth; ++x) {
                if (!grown[size_t(y) * coverWidth + x] || structMask[size_t(y) * coverWidth + x])
                    continue;
                int sums[3]{}, cnt = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const size_t nIdx = size_t(y + dy) * coverWidth + (x + dx);
                        if (structMask[nIdx] || (rawInk[nIdx] && !grown[nIdx]))
                            continue;
                        const auto* q = &cover[nIdx * 4];
                        sums[0] += q[0];
                        sums[1] += q[1];
                        sums[2] += q[2];
                        ++cnt;
                    }
                if (cnt <= 0)
                    continue;
                auto* p = &scratch[(size_t(y) * coverWidth + x) * 4];
                p[0] = static_cast<unsigned char>(sums[0] / cnt);
                p[1] = static_cast<unsigned char>(sums[1] / cnt);
                p[2] = static_cast<unsigned char>(sums[2] / cnt);
                p[3] = 255;
            }
        cover.swap(scratch);
    } // A scanline that is entirely glyph (a large heading) has no neighbour to copy, so the
    // band surface colour carries it.
    for (int y = 0; y < coverHeight; ++y) {
        if (!rowFull[size_t(y)])
            continue;
        const float fy = coverHeight > 1 ? float(y) / float(coverHeight - 1) : .5f;
        const int by = std::clamp(y / blockSize, 0, blocksY - 1);
        for (int x = 0; x < coverWidth; ++x) {
            const size_t idx = size_t(y) * coverWidth + x;
            if (!grown[idx] || structMask[idx])
                continue;
            const float fx = coverWidth > 1 ? float(x) / float(coverWidth - 1) : .5f;
            const int bx = std::clamp(x / blockSize, 0, blocksX - 1);
            const size_t localBlk = size_t(by) * size_t(blocksX) + size_t(bx);
            const float localRgb[3] = {float(blockRed[localBlk]), float(blockGreen[localBlk]),
                                       float(blockBlue[localBlk])};
            auto* p = &cover[(size_t(y) * coverWidth + x) * 4];
            for (int ch = 0; ch < 3; ++ch) {
                const float topValue = float(corner[0][ch]) +
                                       float(corner[1][ch] - corner[0][ch]) * fx;
                const float bottomValue = float(corner[2][ch]) +
                                          float(corner[3][ch] - corner[2][ch]) * fx;
                const float value = topValue + (bottomValue - topValue) * fy;
                const float blended = value * .35f + localRgb[ch] * .65f;
                p[2 - ch] = static_cast<unsigned char>(std::clamp(int(blended + .5f), 0, 255));
            }
            p[3] = 255;
        }
    }
    // Rebuilt strokes take the flattened tone so scanline seams disappear. Every other pixel
    // keeps the captured artwork, which matches the reference product: only the glyph
    // strokes are erased, and the surface around them stays byte for byte.
    const auto blockValue = [&](int channel, int bx, int by) -> float {
        bx = std::clamp(bx, 0, blocksX - 1);
        by = std::clamp(by, 0, blocksY - 1);
        const size_t index = size_t(by) * size_t(blocksX) + size_t(bx);
        switch (channel) {
        case 0:
            return float(blockRed[index]);
        case 1:
            return float(blockGreen[index]);
        default:
            return float(blockBlue[index]);
        }
    };
    if (varyingPhotoSurface) {
        // On bokeh, photos, and rich multi-stop gradients, blending toward coarse 24x24 block
        // medians stamps visible mosaic squares. Use alternating SOR harmonic relaxation strictly
        // inside `grown` to reconstruct a seamless, C2-smooth continuation from surrounding pixels.
        const size_t nCov = size_t(coverWidth) * size_t(coverHeight);
        std::vector<float> fR(nCov), fG(nCov), fB(nCov);
        std::vector<int> activePts;
        activePts.reserve(nCov / 2);
        for (size_t idx = 0; idx < nCov; ++idx) {
            const auto* p = &cover[idx * 4];
            fB[idx] = float(p[0]);
            fG[idx] = float(p[1]);
            fR[idx] = float(p[2]);
            if (grown[idx] && !structMask[idx])
                activePts.push_back(int(idx));
        }
        constexpr float kOmega = 1.55f;
        for (int iter = 0; iter < 20; ++iter) {
            const bool rev = (iter & 1) != 0;
            const size_t count = activePts.size();
            for (size_t k = 0; k < count; ++k) {
                const int idx = activePts[rev ? (count - 1 - k) : k];
                const int cx = idx % coverWidth, cy = idx / coverWidth;
                float sr = 0.f, sg = 0.f, sb = 0.f;
                int cnt = 0;
                auto addNb = [&](int nx, int ny) {
                    const size_t ni = size_t(ny) * size_t(coverWidth) + size_t(nx);
                    if (structMask[ni] || (rawInk[ni] && !grown[ni]))
                        return;
                    sr += fR[ni];
                    sg += fG[ni];
                    sb += fB[ni];
                    ++cnt;
                };
                if (cx > 0)
                    addNb(cx - 1, cy);
                if (cx + 1 < coverWidth)
                    addNb(cx + 1, cy);
                if (cy > 0)
                    addNb(cx, cy - 1);
                if (cy + 1 < coverHeight)
                    addNb(cx, cy + 1);
                if (cnt > 0) {
                    const float inv = 1.f / float(cnt);
                    fR[size_t(idx)] = std::clamp(fR[size_t(idx)] + kOmega * (sr * inv - fR[size_t(idx)]), 0.f, 255.f);
                    fG[size_t(idx)] = std::clamp(fG[size_t(idx)] + kOmega * (sg * inv - fG[size_t(idx)]), 0.f, 255.f);
                    fB[size_t(idx)] = std::clamp(fB[size_t(idx)] + kOmega * (sb * inv - fB[size_t(idx)]), 0.f, 255.f);
                }
            }
        }
        for (int idx : activePts) {
            auto* p = &cover[size_t(idx) * 4];
            p[0] = static_cast<unsigned char>(std::clamp(int(fB[size_t(idx)] + .5f), 0, 255));
            p[1] = static_cast<unsigned char>(std::clamp(int(fG[size_t(idx)] + .5f), 0, 255));
            p[2] = static_cast<unsigned char>(std::clamp(int(fR[size_t(idx)] + .5f), 0, 255));
            p[3] = 255;
        }
    } else {
        for (int y = 0; y < coverHeight; ++y) {
            const float gy = (float(y) + .5f) / float(blockSize) - .5f;
            const int y0 = int(std::floor(gy));
            const float ty = gy - float(y0);
            for (int x = 0; x < coverWidth; ++x) {
                const float gx = (float(x) + .5f) / float(blockSize) - .5f;
                const int x0 = int(std::floor(gx));
                const float tx = gx - float(x0);
                const size_t idx = size_t(y) * coverWidth + x;
                const size_t blockIdx =
                    size_t(std::clamp(y / blockSize, 0, blocksY - 1)) * size_t(blocksX) +
                    size_t(std::clamp(x / blockSize, 0, blocksX - 1));
                const bool smoothSurface = blockSpread[blockIdx] <= 8;
                const float weight = structMask[idx] ? 0.f
                                     : grown[idx]    ? (smoothSurface ? .86f : .58f)
                                     : haloMask[idx] ? (smoothSurface ? .45f : .22f)
                                                     : 0.f;
                if (weight <= 0.f)
                    continue;
                auto* p = &cover[idx * 4];
                float target[3]{};
                for (int ch = 0; ch < 3; ++ch) {
                    const float top =
                        blockValue(ch, x0, y0) * (1 - tx) + blockValue(ch, x0 + 1, y0) * tx;
                    const float bottom =
                        blockValue(ch, x0, y0 + 1) * (1 - tx) + blockValue(ch, x0 + 1, y0 + 1) * tx;
                    target[ch] = top * (1 - ty) + bottom * ty;
                }
                const float deviation = (std::abs(target[0] - float(p[2])) +
                                         std::abs(target[1] - float(p[1])) +
                                         std::abs(target[2] - float(p[0]))) /
                                        3.f;
                const float falloff = smoothSurface ? 36.f : 24.f;
                const float adaptive = weight / (1.f + deviation / falloff);
                for (int ch = 0; ch < 3; ++ch) {
                    const float current = float(p[2 - ch]);
                    p[2 - ch] = static_cast<unsigned char>(
                        std::clamp(int(current + (target[ch] - current) * adaptive + .5f), 0, 255));
                    p[3] = 255;
                }
            }
        }
    }
    for (size_t idx = 0; idx < grown.size(); ++idx) {
        auto* p = &cover[idx * 4];
        if (structMask[idx] || (!grown[idx] && !haloMask[idx])) {
            p[0] = p[1] = p[2] = p[3] = 0;
        } else if (haloMask[idx] && !grown[idx]) {
            constexpr unsigned a = 140;
            p[0] = static_cast<unsigned char>((unsigned(p[0]) * a + 127) / 255);
            p[1] = static_cast<unsigned char>((unsigned(p[1]) * a + 127) / 255);
            p[2] = static_cast<unsigned char>((unsigned(p[2]) * a + 127) / 255);
            p[3] = a;
        } else {
            p[3] = 255;
        }
    }
    return cover;
}

std::vector<unsigned char> BuildFloatingHaloCover(const Image& image, const RECT& region, const RECT& source,
                                                  const std::vector<RECT>& detectedLines, const TextHaloInfo& halo,
                                                  const std::vector<RECT>& protectedRegions) {
    const int coverWidth = int(region.right - region.left);
    const int coverHeight = int(region.bottom - region.top);
    if (coverWidth <= 0 || coverHeight <= 0 || !Valid(region))
        return {};
    const size_t nPx = size_t(coverWidth) * size_t(coverHeight);
    std::vector<unsigned char> lum(nPx);
    for (int y = 0; y < coverHeight; ++y) {
        const int sy = std::clamp(int(region.top) + y, 0, image.height - 1);
        const auto* row = &image.bgra[size_t(sy) * size_t(image.width) * 4];
        auto* dst = &lum[size_t(y) * size_t(coverWidth)];
        for (int x = 0; x < coverWidth; ++x) {
            const int sx = std::clamp(int(region.left) + x, 0, image.width - 1);
            const auto* p = row + size_t(sx) * 4;
            dst[x] = static_cast<unsigned char>((int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100);
        }
    }

    const int haloRad = std::clamp(int(std::ceil(halo.haloRadius)), 2, 8);
    const int lineBandPad = haloRad + 3;
    const auto insideOtherRegion = [&](int sx, int sy) -> bool {
        for (const auto& other : protectedRegions) {
            if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                continue;
            if (sx >= other.left - 1 && sx < other.right + 1 &&
                sy >= other.top - 1 && sy < other.bottom + 1)
                return true;
        }
        return false;
    };
    const auto insideLines = [&](int sx, int sy, int pad) -> bool {
        if (insideOtherRegion(sx, sy))
            return false;
        if (!detectedLines.empty()) {
            for (const RECT& ln : detectedLines)
                if (sx >= ln.left - pad && sx < ln.right + pad &&
                    sy >= ln.top - pad && sy < ln.bottom + pad)
                    return true;
            return false;
        }
        return sx >= source.left - pad && sx < source.right + pad &&
               sy >= source.top - pad && sy < source.bottom + pad;
    };
    const auto insideRightRuby = [&](int sx, int sy) -> bool {
        if (insideOtherRegion(sx, sy))
            return false;
        for (const RECT& ln : detectedLines) {
            if (Height(ln) > Width(ln) && sx >= ln.right - 2 && sx < ln.right + 16 &&
                sy >= ln.top - 2 && sy < ln.bottom + 2)
                return true;
        }
        return false;
    };

    const bool darkCore = halo.kind == TextHaloKind::DarkCoreLightHalo;
    std::vector<unsigned char> halftoneBg(nPx, 0);
    std::vector<unsigned char> dotMask(nPx, 0);
    if (darkCore && halo.halftoneBackground) {
        std::vector<unsigned char> seen(nPx, 0);
        std::vector<int> stack, comp;
        stack.reserve(32);
        comp.reserve(32);
        for (int y = 0; y < coverHeight; ++y) {
            for (int x = 0; x < coverWidth; ++x) {
                const int idx = y * coverWidth + x;
                if (lum[size_t(idx)] >= 185 || seen[size_t(idx)])
                    continue;
                seen[size_t(idx)] = 1;
                stack.clear();
                comp.clear();
                stack.push_back(idx);
                int mnx = x, mxx = x, mny = y, mxy = y;
                while (!stack.empty()) {
                    const int cur = stack.back();
                    stack.pop_back();
                    comp.push_back(cur);
                    const int cx = cur % coverWidth, cy = cur / coverWidth;
                    mnx = std::min(mnx, cx);
                    mxx = std::max(mxx, cx);
                    mny = std::min(mny, cy);
                    mxy = std::max(mxy, cy);
                    static constexpr int kDx[4]{-1, 1, 0, 0};
                    static constexpr int kDy[4]{0, 0, -1, 1};
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx[d], ny = cy + kDy[d];
                        if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                            continue;
                        const int ni = ny * coverWidth + nx;
                        if (!seen[size_t(ni)] && lum[size_t(ni)] < 185) {
                            seen[size_t(ni)] = 1;
                            stack.push_back(ni);
                        }
                    }
                }
                if (comp.size() <= 20 && (mxx - mnx) <= 5 && (mxy - mny) <= 5) {
                    const int cx = (mnx + mxx) / 2, cy = (mny + mxy) / 2;
                    const int sx = int(region.left) + cx, sy = int(region.top) + cy;
                    bool isHaloGlyphDot = false;
                    if (insideLines(sx, sy, 1) || insideRightRuby(sx, sy)) {
                        int bright = 0, total = 0;
                        for (int dy = -5; dy <= 5; ++dy) {
                            const int yy = cy + dy;
                            if (yy < 0 || yy >= coverHeight)
                                continue;
                            for (int dx = -5; dx <= 5; ++dx) {
                                const int xx = cx + dx;
                                if (xx < 0 || xx >= coverWidth)
                                    continue;
                                if (lum[size_t(yy) * size_t(coverWidth) + size_t(xx)] >= 210)
                                    ++bright;
                                ++total;
                            }
                        }
                        if (total > 0 && bright * 100 >= total * 62)
                            isHaloGlyphDot = true;
                    }
                    if (!isHaloGlyphDot)
                        for (int ci : comp)
                            dotMask[size_t(ci)] = 1;
                }
            }
        }
        std::vector<unsigned char> dil(nPx, 0);
        for (int y = 0; y < coverHeight; ++y)
            for (int x = 0; x < coverWidth; ++x) {
                if (!dotMask[size_t(y) * size_t(coverWidth) + size_t(x)])
                    continue;
                for (int dy = -2; dy <= 2; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= coverHeight)
                        continue;
                    for (int dx = -2; dx <= 2; ++dx) {
                        if (dx * dx + dy * dy > 5)
                            continue;
                        const int nx = x + dx;
                        if (nx >= 0 && nx < coverWidth)
                            dil[size_t(ny) * size_t(coverWidth) + size_t(nx)] = 1;
                    }
                }
            }
        for (int y = 0; y < coverHeight; ++y)
            for (int x = 0; x < coverWidth; ++x) {
                const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
                if (dotMask[idx]) {
                    halftoneBg[idx] = 1;
                    continue;
                }
                if (!dil[idx])
                    continue;
                bool allDil = true;
                for (int dy = -1; dy <= 1 && allDil; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= coverHeight) {
                        allDil = false;
                        break;
                    }
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = x + dx;
                        if (nx < 0 || nx >= coverWidth || !dil[size_t(ny) * size_t(coverWidth) + size_t(nx)]) {
                            allDil = false;
                            break;
                        }
                    }
                }
                if (allDil)
                    halftoneBg[idx] = 1;
            }
    }

    std::vector<unsigned char> barrier(nPx, 0);
    std::vector<unsigned char> core(nPx, 0);
    const int barThresh = darkCore ? (halo.halftoneBackground ? 195 : 185) : 80;
    for (size_t i = 0; i < nPx; ++i) {
        if (darkCore) {
            barrier[i] = (lum[i] >= barThresh && !halftoneBg[i]) ? 1 : 0;
            core[i] = (lum[i] <= 125) ? 1 : 0;
        } else {
            barrier[i] = (lum[i] <= barThresh) ? 1 : 0;
            core[i] = (lum[i] >= 160) ? 1 : 0;
        }
    }
    // Seal 1-pixel JPEG pinholes inside barrier so outside flood-fill cannot leak into a glyph core.
    std::vector<unsigned char> barrierClosed = barrier;
    for (int y = 1; y + 1 < coverHeight; ++y)
        for (int x = 1; x + 1 < coverWidth; ++x) {
            const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
            if (barrier[idx])
                continue;
            int nb = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx)
                    if ((dx || dy) && barrier[size_t(y + dy) * size_t(coverWidth) + size_t(x + dx)])
                        ++nb;
            if (nb >= 6)
                barrierClosed[idx] = 1;
        }

    std::vector<unsigned char> outside(nPx, 0);
    std::vector<int> q;
    q.reserve(nPx / 2);
    auto seedOut = [&](int x, int y) {
        const int idx = y * coverWidth + x;
        // Do not let outside flood-fill enter through a glyph stroke clipped by the image/cover edge.
        if (core[size_t(idx)] && insideLines(int(region.left) + x, int(region.top) + y, 2))
            return;
        if (!outside[size_t(idx)] && !barrierClosed[size_t(idx)]) {
            outside[size_t(idx)] = 1;
            q.push_back(idx);
        }
    };
    for (int x = 0; x < coverWidth; ++x) {
        seedOut(x, 0);
        seedOut(x, coverHeight - 1);
    }
    for (int y = 0; y < coverHeight; ++y) {
        seedOut(0, y);
        seedOut(coverWidth - 1, y);
    }
    static constexpr int kDx[4]{-1, 1, 0, 0};
    static constexpr int kDy[4]{0, 0, -1, 1};
    for (size_t head = 0; head < q.size(); ++head) {
        const int cur = q[head];
        const int cx = cur % coverWidth, cy = cur / coverWidth;
        for (int d = 0; d < 4; ++d) {
            const int nx = cx + kDx[d], ny = cy + kDy[d];
            if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                continue;
            const int ni = ny * coverWidth + nx;
            if (!outside[size_t(ni)] && !barrierClosed[size_t(ni)]) {
                outside[size_t(ni)] = 1;
                q.push_back(ni);
            }
        }
    }

    std::vector<unsigned char> eraseMask(nPx, 0);
    // 1. Every isolated (non-border-touching) component of !outside that intersects tight line bounds
    //    is a complete glyph+halo island (including punctuation, furigana, and vertical dashes).
    {
        std::vector<unsigned char> seen(nPx, 0);
        std::vector<int> stack, comp;
        for (int y = 0; y < coverHeight; ++y) {
            for (int x = 0; x < coverWidth; ++x) {
                const int idx = y * coverWidth + x;
                if (outside[size_t(idx)] || seen[size_t(idx)])
                    continue;
                seen[size_t(idx)] = 1;
                stack.clear();
                comp.clear();
                stack.push_back(idx);
                bool touchesBorder = false;
                bool hitsLine = false;
                bool hitsRuby = false;
                int mnx = x, mxx = x, mny = y, mxy = y;
                while (!stack.empty()) {
                    const int cur = stack.back();
                    stack.pop_back();
                    comp.push_back(cur);
                    const int cx = cur % coverWidth, cy = cur / coverWidth;
                    mnx = std::min(mnx, cx);
                    mxx = std::max(mxx, cx);
                    mny = std::min(mny, cy);
                    mxy = std::max(mxy, cy);
                    if (cx == 0 || cx == coverWidth - 1 || cy == 0 || cy == coverHeight - 1)
                        touchesBorder = true;
                    if (!hitsLine && insideLines(int(region.left) + cx, int(region.top) + cy, 3))
                        hitsLine = true;
                    if (!hitsRuby && insideRightRuby(int(region.left) + cx, int(region.top) + cy))
                        hitsRuby = true;
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx[d], ny = cy + kDy[d];
                        if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                            continue;
                        const int ni = ny * coverWidth + nx;
                        if (!outside[size_t(ni)] && !seen[size_t(ni)]) {
                            seen[size_t(ni)] = 1;
                            stack.push_back(ni);
                        }
                    }
                }
                const bool smallRubyIsland =
                    hitsRuby && comp.size() <= 450 && (mxx - mnx) <= 22 && (mxy - mny) <= 26;
                const bool clippedEdgeGlyph =
                    touchesBorder && hitsLine && comp.size() <= 2400 &&
                    (mxx - mnx) <= std::max(44, coverWidth / 2) &&
                    (mxy - mny) <= std::max(44, coverHeight / 2);
                if ((!touchesBorder && (hitsLine || smallRubyIsland)) || clippedEdgeGlyph) {
                    for (int ci : comp) {
                        const int cx = ci % coverWidth, cy = ci / coverWidth;
                        if (!insideOtherRegion(int(region.left) + cx, int(region.top) + cy))
                            eraseMask[size_t(ci)] = 1;
                    }
                }
            }
        }
    }

    // 2. For glyph strokes sitting on a border-touching bright (or dark) background slice of a
    //    split/gradient panel, seed from core pixels inside tight line bounds and expand by haloRad+2
    //    within !outside so the glyph and its halo erase without touching dark/bright exterior artwork.
    {
        std::vector<short> coreDist(nPx, 99);
        q.clear();
        for (int y = 0; y < coverHeight; ++y) {
            for (int x = 0; x < coverWidth; ++x) {
                const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
                if (!outside[idx] && core[idx] &&
                    insideLines(int(region.left) + x, int(region.top) + y, 3)) {
                    coreDist[idx] = 0;
                    eraseMask[idx] = 1;
                    q.push_back(int(idx));
                }
            }
        }
        const int maxExpand = haloRad + 2;
        for (size_t head = 0; head < q.size(); ++head) {
            const int cur = q[head];
            const short nd = short(coreDist[size_t(cur)] + 1);
            if (nd > maxExpand)
                continue;
            const int cx = cur % coverWidth, cy = cur / coverWidth;
            for (int d = 0; d < 4; ++d) {
                const int nx = cx + kDx[d], ny = cy + kDy[d];
                if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                    continue;
                const size_t ni = size_t(ny) * size_t(coverWidth) + size_t(nx);
                if (!outside[ni] && coreDist[ni] > nd &&
                    insideLines(int(region.left) + nx, int(region.top) + ny, lineBandPad)) {
                    coreDist[ni] = nd;
                    eraseMask[ni] = 1;
                    q.push_back(int(ni));
                }
            }
        }
    }

    // 2b. Rescue any non-halftone glyph strokes strictly inside tight line bounds (or compact
    //     attached right-side furigana) whose thin anti-aliased white halo had a 1-2px breach
    //     letting `outside` leak in, plus their adjacent halo pixels.
    {
        std::vector<unsigned char> seenCore(nPx, 0);
        std::vector<int> stack, comp;
        std::vector<short> rescueDist(nPx, 99);
        q.clear();
        auto isRescueSeed = [&](int x, int y) -> bool {
            const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
            if (dotMask[idx] || eraseMask[idx])
                return false;
            const int sx0 = int(region.left) + x, sy0 = int(region.top) + y;
            if (core[idx])
                return insideLines(sx0, sy0, 1) || insideRightRuby(sx0, sy0);
            if (darkCore && lum[idx] <= 175 && insideRightRuby(sx0, sy0))
                return true;
            return false;
        };
        for (int y = 0; y < coverHeight; ++y) {
            for (int x = 0; x < coverWidth; ++x) {
                const int idx = y * coverWidth + x;
                if (seenCore[size_t(idx)] || !isRescueSeed(x, y))
                    continue;
                const int sx0 = int(region.left) + x, sy0 = int(region.top) + y;
                const bool inLine0 = insideLines(sx0, sy0, 1);
                seenCore[size_t(idx)] = 1;
                stack.clear();
                comp.clear();
                stack.push_back(idx);
                bool touchesBorder = false;
                bool touchesLine = inLine0;
                int mnx = x, mxx = x, mny = y, mxy = y;
                while (!stack.empty()) {
                    const int cur = stack.back();
                    stack.pop_back();
                    comp.push_back(cur);
                    const int cx = cur % coverWidth, cy = cur / coverWidth;
                    mnx = std::min(mnx, cx);
                    mxx = std::max(mxx, cx);
                    mny = std::min(mny, cy);
                    mxy = std::max(mxy, cy);
                    if (cx == 0 || cx == coverWidth - 1 || cy == 0 || cy == coverHeight - 1)
                        touchesBorder = true;
                    if (!touchesLine && insideLines(int(region.left) + cx, int(region.top) + cy, 1))
                        touchesLine = true;
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx[d], ny = cy + kDy[d];
                        if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                            continue;
                        const int ni = ny * coverWidth + nx;
                        if (!seenCore[size_t(ni)] && isRescueSeed(nx, ny)) {
                            seenCore[size_t(ni)] = 1;
                            stack.push_back(ni);
                        }
                    }
                }
                const bool okLineCore =
                    touchesLine && comp.size() >= 1 &&
                    (!touchesBorder || (comp.size() <= 1200 && (mxx - mnx) <= 44 && (mxy - mny) <= 44));
                const bool okRubyCore =
                    !touchesLine && !touchesBorder && comp.size() >= 1 && comp.size() <= 160 &&
                    (mxx - mnx) <= 16 && (mxy - mny) <= 18;
                if (okLineCore || okRubyCore) {
                    for (int ci : comp) {
                        eraseMask[size_t(ci)] = 1;
                        rescueDist[size_t(ci)] = 0;
                        q.push_back(ci);
                    }
                }
            }
        }
        const int maxRescueHalo = haloRad + 2;
        for (size_t head = 0; head < q.size(); ++head) {
            const int cur = q[head];
            const short nd = short(rescueDist[size_t(cur)] + 1);
            if (nd > maxRescueHalo)
                continue;
            const int cx = cur % coverWidth, cy = cur / coverWidth;
            for (int d = 0; d < 4; ++d) {
                const int nx = cx + kDx[d], ny = cy + kDy[d];
                if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                    continue;
                const size_t ni = size_t(ny) * size_t(coverWidth) + size_t(nx);
                const int snx = int(region.left) + nx, sny = int(region.top) + ny;
                const bool haloLike =
                    barrier[ni] != 0 ||
                    (nd <= 2 && !dotMask[ni] &&
                     (insideLines(snx, sny, 1) || insideRightRuby(snx, sny) ||
                      (darkCore ? lum[ni] >= 120 : lum[ni] <= 155)));
                if (haloLike && rescueDist[ni] > nd && !insideOtherRegion(snx, sny)) {
                    rescueDist[ni] = nd;
                    eraseMask[ni] = 1;
                    q.push_back(int(ni));
                }
            }
        }
    }

    // Detect thin continuous horizontal/vertical panel frame borders crossing region so floating
    // halo erasure never punches notches into adjacent panel borders or bleeds into page gutters.
    std::vector<unsigned char> frameProtectMask(nPx, 0);
    std::vector<unsigned char> frameRestoreMask(nPx, 0);
    std::vector<unsigned char> frameRestoreRgb(nPx * 3, 0);
    {
        auto imgLumAt = [&](int sx, int sy) -> int {
            sx = std::clamp(sx, 0, image.width - 1);
            sy = std::clamp(sy, 0, image.height - 1);
            const auto* p = &image.bgra[(size_t(sy) * size_t(image.width) + size_t(sx)) * 4];
            return (int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100;
        };
        if (region.left >= 10 && region.right + 10 <= image.width) {
            int topBorderBot = -1, botBorderTop = coverHeight;
            for (int y = 0; y < coverHeight; ++y) {
                const int sy = int(region.top) + y;
                int lDark = 0, rDark = 0;
                int sr = 0, sg = 0, sb = 0, sc = 0;
                for (int dx = 1; dx <= 10; ++dx) {
                    const int lx = int(region.left) - dx;
                    const int rx = int(region.right) - 1 + dx;
                    if (imgLumAt(lx, sy) <= 60) {
                        ++lDark;
                        const auto* p = &image.bgra[(size_t(sy) * size_t(image.width) + size_t(lx)) * 4];
                        sr += p[2]; sg += p[1]; sb += p[0]; ++sc;
                    }
                    if (imgLumAt(rx, sy) <= 60) {
                        ++rDark;
                        const auto* p = &image.bgra[(size_t(sy) * size_t(image.width) + size_t(rx)) * 4];
                        sr += p[2]; sg += p[1]; sb += p[0]; ++sc;
                    }
                }
                if (lDark < 8 || rDark < 8)
                    continue;
                bool thinLine = false;
                for (int dy = 1; dy <= 10 && !thinLine; ++dy) {
                    const bool upBright =
                        sy - dy >= 0 &&
                        imgLumAt(int(region.left) - 4, sy - dy) >= 120 &&
                        imgLumAt(int(region.right) + 3, sy - dy) >= 120;
                    const bool dnBright =
                        sy + dy < image.height &&
                        imgLumAt(int(region.left) - 4, sy + dy) >= 120 &&
                        imgLumAt(int(region.right) + 3, sy + dy) >= 120;
                    if (upBright || dnBright)
                        thinLine = true;
                }
                if (!thinLine)
                    continue;
                if (y < coverHeight / 3)
                    topBorderBot = std::max(topBorderBot, y);
                else if (y >= (coverHeight * 2) / 3)
                    botBorderTop = std::min(botBorderTop, y);
                const unsigned char br = static_cast<unsigned char>(sc > 0 ? sr / sc : 10);
                const unsigned char bg = static_cast<unsigned char>(sc > 0 ? sg / sc : 10);
                const unsigned char bb = static_cast<unsigned char>(sc > 0 ? sb / sc : 10);
                for (int x = 0; x < coverWidth; ++x) {
                    const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
                    frameProtectMask[idx] = 1;
                    if (lum[idx] > 85 && eraseMask[idx]) {
                        frameRestoreMask[idx] = 1;
                        frameRestoreRgb[idx * 3 + 0] = br;
                        frameRestoreRgb[idx * 3 + 1] = bg;
                        frameRestoreRgb[idx * 3 + 2] = bb;
                    }
                }
            }
            if (topBorderBot >= 0) {
                for (int y = 0; y < topBorderBot; ++y)
                    for (int x = 0; x < coverWidth; ++x)
                        frameProtectMask[size_t(y) * size_t(coverWidth) + size_t(x)] = 1;
            }
            if (botBorderTop < coverHeight) {
                for (int y = botBorderTop + 1; y < coverHeight; ++y)
                    for (int x = 0; x < coverWidth; ++x)
                        frameProtectMask[size_t(y) * size_t(coverWidth) + size_t(x)] = 1;
            }
        }
        if (region.top >= 10 && region.bottom + 10 <= image.height) {
            int leftBorderRight = -1, rightBorderLeft = coverWidth;
            for (int x = 0; x < coverWidth; ++x) {
                const int sx = int(region.left) + x;
                int tDark = 0, bDark = 0;
                int sr = 0, sg = 0, sb = 0, sc = 0;
                for (int dy = 1; dy <= 10; ++dy) {
                    const int ty = int(region.top) - dy;
                    const int by = int(region.bottom) - 1 + dy;
                    if (imgLumAt(sx, ty) <= 60) {
                        ++tDark;
                        const auto* p = &image.bgra[(size_t(ty) * size_t(image.width) + size_t(sx)) * 4];
                        sr += p[2]; sg += p[1]; sb += p[0]; ++sc;
                    }
                    if (imgLumAt(sx, by) <= 60) {
                        ++bDark;
                        const auto* p = &image.bgra[(size_t(by) * size_t(image.width) + size_t(sx)) * 4];
                        sr += p[2]; sg += p[1]; sb += p[0]; ++sc;
                    }
                }
                if (tDark < 8 || bDark < 8)
                    continue;
                bool thinLine = false;
                for (int dx = 1; dx <= 10 && !thinLine; ++dx) {
                    const bool lBright =
                        sx - dx >= 0 &&
                        imgLumAt(sx - dx, int(region.top) - 4) >= 120 &&
                        imgLumAt(sx - dx, int(region.bottom) + 3) >= 120;
                    const bool rBright =
                        sx + dx < image.width &&
                        imgLumAt(sx + dx, int(region.top) - 4) >= 120 &&
                        imgLumAt(sx + dx, int(region.bottom) + 3) >= 120;
                    if (lBright || rBright)
                        thinLine = true;
                }
                if (!thinLine)
                    continue;
                if (x < coverWidth / 3)
                    leftBorderRight = std::max(leftBorderRight, x);
                else if (x >= (coverWidth * 2) / 3)
                    rightBorderLeft = std::min(rightBorderLeft, x);
                const unsigned char br = static_cast<unsigned char>(sc > 0 ? sr / sc : 10);
                const unsigned char bg = static_cast<unsigned char>(sc > 0 ? sg / sc : 10);
                const unsigned char bb = static_cast<unsigned char>(sc > 0 ? sb / sc : 10);
                for (int y = 0; y < coverHeight; ++y) {
                    const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
                    frameProtectMask[idx] = 1;
                    if (lum[idx] > 85 && eraseMask[idx]) {
                        frameRestoreMask[idx] = 1;
                        frameRestoreRgb[idx * 3 + 0] = br;
                        frameRestoreRgb[idx * 3 + 1] = bg;
                        frameRestoreRgb[idx * 3 + 2] = bb;
                    }
                }
            }
            if (leftBorderRight >= 0) {
                for (int y = 0; y < coverHeight; ++y)
                    for (int x = 0; x < leftBorderRight; ++x)
                        frameProtectMask[size_t(y) * size_t(coverWidth) + size_t(x)] = 1;
            }
            if (rightBorderLeft < coverWidth) {
                for (int y = 0; y < coverHeight; ++y)
                    for (int x = rightBorderLeft + 1; x < coverWidth; ++x)
                        frameProtectMask[size_t(y) * size_t(coverWidth) + size_t(x)] = 1;
            }
        }
    }

    // 3. Dilate eraseMask by 2 px so the soft anti-aliased fringe on the outer edge of the halo is
    //    completely removed and cannot bleed back during boundary-inward inpainting.
    {
        for (size_t idx = 0; idx < nPx; ++idx)
            if (frameProtectMask[idx])
                eraseMask[idx] = 0;
        std::vector<unsigned char> dilated = eraseMask;
        for (int y = 0; y < coverHeight; ++y)
            for (int x = 0; x < coverWidth; ++x) {
                if (!eraseMask[size_t(y) * size_t(coverWidth) + size_t(x)])
                    continue;
                for (int dy = -2; dy <= 2; ++dy) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= coverHeight)
                        continue;
                    for (int dx = -2; dx <= 2; ++dx) {
                        if (dx * dx + dy * dy > 5)
                            continue;
                        const int nx = x + dx;
                        if (nx < 0 || nx >= coverWidth)
                            continue;
                        const size_t ni = size_t(ny) * size_t(coverWidth) + size_t(nx);
                        if (!frameProtectMask[ni] &&
                            insideLines(int(region.left) + nx, int(region.top) + ny, lineBandPad))
                            dilated[ni] = 1;
                    }
                }
            }
        eraseMask.swap(dilated);
    }

    std::vector<float> bufR(nPx), bufG(nPx), bufB(nPx);
    std::vector<unsigned char> known(nPx, 0);
    std::vector<int> maskedIndices;
    maskedIndices.reserve(nPx / 2);
    for (int y = 0; y < coverHeight; ++y) {
        const int sy = std::clamp(int(region.top) + y, 0, image.height - 1);
        const auto* row = &image.bgra[size_t(sy) * size_t(image.width) * 4];
        for (int x = 0; x < coverWidth; ++x) {
            const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
            const int sx = std::clamp(int(region.left) + x, 0, image.width - 1);
            const auto* p = row + size_t(sx) * 4;
            if (frameRestoreMask[idx]) {
                bufR[idx] = float(frameRestoreRgb[idx * 3 + 0]);
                bufG[idx] = float(frameRestoreRgb[idx * 3 + 1]);
                bufB[idx] = float(frameRestoreRgb[idx * 3 + 2]);
                known[idx] = 1;
            } else {
                bufB[idx] = float(p[0]);
                bufG[idx] = float(p[1]);
                bufR[idx] = float(p[2]);
                if (eraseMask[idx])
                    maskedIndices.push_back(int(idx));
                else
                    known[idx] = 1;
            }
        }
    }
    if (maskedIndices.empty())
        return std::vector<unsigned char>(nPx * 4, 0);

    // Decide between smooth harmonic fill (solid panels / smooth continuous gradients) and
    // structure-guided exemplar patch inpainting (screentones, checkerboards, crosshatching,
    // scanlines, sharp splits, lineart, silhouettes) based on local clean-ring gradient statistics.
    bool needsExemplar = halo.halftoneBackground;
    if (!needsExemplar) {
        auto nearFrameProtect = [&](int cx, int cy) -> bool {
            const int y0 = std::max(0, cy - 4), y1 = std::min(coverHeight - 1, cy + 4);
            const int x0 = std::max(0, cx - 4), x1 = std::min(coverWidth - 1, cx + 4);
            for (int yy = y0; yy <= y1; ++yy)
                for (int xx = x0; xx <= x1; ++xx)
                    if (frameProtectMask[size_t(yy) * size_t(coverWidth) + size_t(xx)])
                        return true;
            return false;
        };
        double gradSum = 0.0, gradXSum = 0.0, gradYSum = 0.0;
        size_t gradCnt = 0, highGradCnt = 0;
        std::array<size_t, 256> ringLumHist{};
        size_t ringLumCnt = 0;
        for (int y = 1; y + 1 < coverHeight; ++y) {
            for (int x = 1; x + 1 < coverWidth; ++x) {
                const size_t idx = size_t(y) * size_t(coverWidth) + size_t(x);
                if (!known[idx] || frameProtectMask[idx] || frameRestoreMask[idx] ||
                    nearFrameProtect(x, y))
                    continue;
                if (!known[idx - 1] || !known[idx + 1] || !known[idx - size_t(coverWidth)] ||
                    !known[idx + size_t(coverWidth)])
                    continue;
                const int l0 = int(lum[idx]);
                const int gx = std::max(std::abs(l0 - int(lum[idx - 1])), std::abs(l0 - int(lum[idx + 1])));
                const int gy = std::max(std::abs(l0 - int(lum[idx - size_t(coverWidth)])),
                                        std::abs(l0 - int(lum[idx + size_t(coverWidth)])));
                const int g = std::max(gx, gy);
                gradSum += double(g);
                gradXSum += double(gx);
                gradYSum += double(gy);
                ++gradCnt;
                if (g >= 32)
                    ++highGradCnt;
                ++ringLumHist[size_t(l0)];
                ++ringLumCnt;
            }
        }
        if (gradCnt >= 16) {
            const double avgGrad = gradSum / double(gradCnt);
            const double avgGx = gradXSum / double(gradCnt);
            const double avgGy = gradYSum / double(gradCnt);
            const double highFrac = double(highGradCnt) / double(gradCnt);
            int p05 = 0, p95 = 255;
            size_t acc = 0;
            for (int v = 0; v < 256; ++v) {
                acc += ringLumHist[size_t(v)];
                if (acc * 20 >= ringLumCnt) {
                    p05 = v;
                    break;
                }
            }
            acc = 0;
            for (int v = 255; v >= 0; --v) {
                acc += ringLumHist[size_t(v)];
                if (acc * 20 >= ringLumCnt) {
                    p95 = v;
                    break;
                }
            }
            // Also detect subtle low-contrast directional scanlines on dark panels (strong
            // horizontal vs vertical gradient anisotropy even when luminance span is only 8-20).
            const bool directionalStripes =
                (p95 - p05) >= 6 && avgGrad >= 1.3 &&
                std::abs(avgGy - avgGx) >= std::min(avgGx, avgGy) * 0.85 + 0.55;
            if (avgGrad >= 5.5 || (highFrac >= 0.010 && (p95 - p05) >= 45) || directionalStripes)
                needsExemplar = true;
        }
    }

    bool exemplarFilled = false;
    if (needsExemplar) {
        // Structure-guided Criminisi exemplar patch inpainting with 2D periodic lattice hints.
        // Reads clean patches from an extended +-40 px margin around `region` (excluding erased
        // pixels, panel borders/gutters, and neighboring text regions) so screentone dots,
        // checkerboards, scanlines, crosshatch strokes, and sharp split edges continue cleanly.
        constexpr int kMargin = 40;
        const int extL = std::max(0, int(region.left) - kMargin);
        const int extT = std::max(0, int(region.top) - kMargin);
        const int extR = std::min(image.width, int(region.right) + kMargin);
        const int extB = std::min(image.height, int(region.bottom) + kMargin);
        const int ew = extR - extL;
        const int eh = extB - extT;
        const int offX = int(region.left) - extL;
        const int offY = int(region.top) - extT;
        const size_t ePx = size_t(ew) * size_t(eh);

        std::vector<unsigned char> wR(ePx), wG(ePx), wB(ePx), wLum(ePx);
        std::vector<unsigned char> filled(ePx, 1);
        std::vector<unsigned char> origKnown(ePx, 1);
        std::vector<unsigned char> srcForbidden(ePx, 0);
        std::vector<float> conf(ePx, 1.f);

        for (int y = 0; y < eh; ++y) {
            const int sy = extT + y;
            const auto* row = &image.bgra[size_t(sy) * size_t(image.width) * 4];
            for (int x = 0; x < ew; ++x) {
                const int sx = extL + x;
                const size_t ei = size_t(y) * size_t(ew) + size_t(x);
                const auto* p = row + size_t(sx) * 4;
                wB[ei] = p[0];
                wG[ei] = p[1];
                wR[ei] = p[2];
                wLum[ei] = static_cast<unsigned char>((int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100);
                if (insideOtherRegion(sx, sy))
                    srcForbidden[ei] = 1;
            }
        }
        size_t remaining = 0;
        for (int y = 0; y < coverHeight; ++y) {
            for (int x = 0; x < coverWidth; ++x) {
                const size_t ci = size_t(y) * size_t(coverWidth) + size_t(x);
                const size_t ei = size_t(offY + y) * size_t(ew) + size_t(offX + x);
                if (frameProtectMask[ci])
                    srcForbidden[ei] = 1;
                if (frameRestoreMask[ci]) {
                    wR[ei] = frameRestoreRgb[ci * 3 + 0];
                    wG[ei] = frameRestoreRgb[ci * 3 + 1];
                    wB[ei] = frameRestoreRgb[ci * 3 + 2];
                    wLum[ei] = static_cast<unsigned char>(
                        (int(wR[ei]) * 30 + int(wG[ei]) * 59 + int(wB[ei]) * 11) / 100);
                    srcForbidden[ei] = 1;
                } else if (eraseMask[ci]) {
                    filled[ei] = 0;
                    origKnown[ei] = 0;
                    conf[ei] = 0.f;
                    srcForbidden[ei] = 1;
                    ++remaining;
                }
            }
        }
        // Prevent exemplar source patches from crossing manga panel borders into solid white page
        // gutters or adjacent panels: detect continuous dark borders directly adjacent to a solid
        // white gutter (lum >= 225 across consecutive outer pixels, never halftone screentones)
        // and forbid everything on the far side.
        if (!halo.halftoneBackground) {
            const int midX = offX + coverWidth / 2;
            const int midY = offY + coverHeight / 2;
            auto isHBorderGutter = [&](int y, int dirOut) -> bool {
                int dark = 0, gutterWhite = 0;
                const int gx0 = std::max(0, offX - 8), gx1 = std::min(ew, offX + coverWidth + 8);
                const int span = gx1 - gx0;
                if (span < 12)
                    return false;
                for (int x = gx0; x < gx1; ++x) {
                    if (wLum[size_t(y) * size_t(ew) + size_t(x)] <= 55)
                        ++dark;
                    int whiteRun = 0;
                    for (int step = 2; step <= 4; ++step) {
                        const int gy = y + dirOut * step;
                        if (gy >= 0 && gy < eh && wLum[size_t(gy) * size_t(ew) + size_t(x)] >= 225)
                            ++whiteRun;
                    }
                    if (whiteRun == 3)
                        ++gutterWhite;
                }
                return dark * 10 >= span * 7 && gutterWhite * 100 >= span * 85;
            };
            auto isVBorderGutter = [&](int x, int dirOut) -> bool {
                int dark = 0, gutterWhite = 0;
                const int gy0 = std::max(0, offY - 8), gy1 = std::min(eh, offY + coverHeight + 8);
                const int span = gy1 - gy0;
                if (span < 12)
                    return false;
                for (int y = gy0; y < gy1; ++y) {
                    if (wLum[size_t(y) * size_t(ew) + size_t(x)] <= 55)
                        ++dark;
                    int whiteRun = 0;
                    for (int step = 2; step <= 4; ++step) {
                        const int gx = x + dirOut * step;
                        if (gx >= 0 && gx < ew && wLum[size_t(y) * size_t(ew) + size_t(gx)] >= 225)
                            ++whiteRun;
                    }
                    if (whiteRun == 3)
                        ++gutterWhite;
                }
                return dark * 10 >= span * 7 && gutterWhite * 100 >= span * 85;
            };
            int panelTop = 0, panelBot = eh, panelLeft = 0, panelRight = ew;
            for (int y = midY; y >= 0; --y)
                if (isHBorderGutter(y, -1)) {
                    panelTop = y + 2;
                    break;
                }
            for (int y = midY; y < eh; ++y)
                if (isHBorderGutter(y, +1)) {
                    panelBot = y - 1;
                    break;
                }
            for (int x = midX; x >= 0; --x)
                if (isVBorderGutter(x, -1)) {
                    panelLeft = x + 2;
                    break;
                }
            for (int x = midX; x < ew; ++x)
                if (isVBorderGutter(x, +1)) {
                    panelRight = x - 1;
                    break;
                }
            if (panelBot - panelTop >= std::max(24, coverHeight / 2) &&
                panelRight - panelLeft >= std::max(24, coverWidth / 2)) {
                for (int y = 0; y < eh; ++y) {
                    for (int x = 0; x < ew; ++x) {
                        if (y < panelTop || y >= panelBot || x < panelLeft || x >= panelRight)
                            srcForbidden[size_t(y) * size_t(ew) + size_t(x)] = 1;
                    }
                }
            }
        }
        // Keep a 1 px safety moat around erased pixels out of candidate source patches so
        // residual anti-aliased fringe is never copied into the hole.
        {
            std::vector<unsigned char> forbDil = srcForbidden;
            for (int y = 0; y < coverHeight; ++y) {
                for (int x = 0; x < coverWidth; ++x) {
                    if (!eraseMask[size_t(y) * size_t(coverWidth) + size_t(x)])
                        continue;
                    const int ey = offY + y, ex = offX + x;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = ey + dy;
                        if (ny < 0 || ny >= eh)
                            continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int nx = ex + dx;
                            if (nx >= 0 && nx < ew)
                                forbDil[size_t(ny) * size_t(ew) + size_t(nx)] = 1;
                        }
                    }
                }
            }
            srcForbidden.swap(forbDil);
        }

        // Prefix sum of srcForbidden for O(1) valid-patch queries.
        std::vector<int> fPref(size_t(ew + 1) * size_t(eh + 1), 0);
        for (int y = 0; y < eh; ++y) {
            int rowSum = 0;
            for (int x = 0; x < ew; ++x) {
                rowSum += srcForbidden[size_t(y) * size_t(ew) + size_t(x)] ? 1 : 0;
                fPref[size_t(y + 1) * size_t(ew + 1) + size_t(x + 1)] =
                    fPref[size_t(y) * size_t(ew + 1) + size_t(x + 1)] + rowSum;
            }
        }
        auto patchAllClean = [&](int cx, int cy, int rad) -> bool {
            const int x0 = cx - rad, y0 = cy - rad;
            const int x1 = cx + rad + 1, y1 = cy + rad + 1;
            if (x0 < 0 || y0 < 0 || x1 > ew || y1 > eh)
                return false;
            const int s = fPref[size_t(y1) * size_t(ew + 1) + size_t(x1)] -
                          fPref[size_t(y0) * size_t(ew + 1) + size_t(x1)] -
                          fPref[size_t(y1) * size_t(ew + 1) + size_t(x0)] +
                          fPref[size_t(y0) * size_t(ew + 1) + size_t(x0)];
            return s == 0;
        };

        int patchR = 0;
        for (int tryR : {5, 4, 3}) {
            if (ew <= tryR * 2 + 1 || eh <= tryR * 2 + 1)
                continue;
            int validCnt = 0;
            for (int y = tryR; y < eh - tryR && validCnt < 16; y += 2)
                for (int x = tryR; x < ew - tryR && validCnt < 16; x += 2)
                    if (patchAllClean(x, y, tryR))
                        ++validCnt;
            if (validCnt >= 8) {
                patchR = tryR;
                break;
            }
        }

        if (patchR >= 3 && remaining > 0) {
            // Auto-detect strong 2D periodic lattice vectors (e.g. screentone dot/diamond periods,
            // scanline pitch, crosshatch repeat) over clean exterior anchor points.
            struct ShiftVec {
                int dx{}, dy{};
                float err{};
            };
            std::vector<ShiftVec> latticeShifts;
            {
                std::vector<std::pair<int, int>> anchors;
                anchors.reserve(96);
                const int stepA = std::max(2, int(std::sqrt(double(ePx) / 240.0)));
                for (int y = 2; y < eh - 2 && anchors.size() < 96; y += stepA) {
                    for (int x = 2; x < ew - 2 && anchors.size() < 96; x += stepA) {
                        if (srcForbidden[size_t(y) * size_t(ew) + size_t(x)])
                            continue;
                        if (x < offX - 24 || x >= offX + coverWidth + 24 ||
                            y < offY - 24 || y >= offY + coverHeight + 24)
                            continue;
                        anchors.emplace_back(x, y);
                    }
                }
                if (anchors.size() >= 16) {
                    std::vector<ShiftVec> cand;
                    cand.reserve(128);
                    for (int dy = -20; dy <= 20; ++dy) {
                        for (int dx = -20; dx <= 20; ++dx) {
                            const int d2 = dx * dx + dy * dy;
                            if (d2 < 9)
                                continue;
                            int pairs = 0;
                            long long errSum = 0;
                            for (const auto& [ax, ay] : anchors) {
                                const int bx = ax + dx, by = ay + dy;
                                if (bx < 0 || bx >= ew || by < 0 || by >= eh)
                                    continue;
                                const size_t bi = size_t(by) * size_t(ew) + size_t(bx);
                                if (srcForbidden[bi])
                                    continue;
                                const size_t ai = size_t(ay) * size_t(ew) + size_t(ax);
                                errSum += std::abs(int(wR[ai]) - int(wR[bi])) +
                                          std::abs(int(wG[ai]) - int(wG[bi])) +
                                          std::abs(int(wB[ai]) - int(wB[bi]));
                                ++pairs;
                            }
                            if (pairs >= 12) {
                                const float meanL1 = float(errSum) / float(pairs);
                                if (meanL1 <= 18.f)
                                    cand.push_back({dx, dy, meanL1});
                            }
                        }
                    }
                    std::sort(cand.begin(), cand.end(), [](const ShiftVec& a, const ShiftVec& b) {
                        if (std::abs(a.err - b.err) > 1.5f)
                            return a.err < b.err;
                        return (a.dx * a.dx + a.dy * a.dy) < (b.dx * b.dx + b.dy * b.dy);
                    });
                    if (cand.size() > 16)
                        cand.resize(16);
                    latticeShifts = std::move(cand);
                }
            }
            if (latticeShifts.empty() && patchR > 4)
                patchR = 4;

            struct KnownSample {
                int ox{}, oy{};
                int r{}, g{}, b{};
                float w{};
            };
            std::vector<KnownSample> samples;
            std::vector<KnownSample> coarseSamples;
            samples.reserve(size_t((2 * patchR + 1) * (2 * patchR + 1)));
            coarseSamples.reserve(size_t((2 * patchR + 1) * (2 * patchR + 1)));

            // Maintain the active boundary frontier incrementally so we avoid rescanning the full
            // cover rectangle on every iteration.
            std::vector<unsigned char> inFrontier(ePx, 0);
            std::vector<int> frontier;
            frontier.reserve(size_t(coverWidth + coverHeight) * 4);
            auto isBoundaryPt = [&](int x, int y) -> bool {
                if (x < offX || x >= offX + coverWidth || y < offY || y >= offY + coverHeight)
                    return false;
                const size_t ei = size_t(y) * size_t(ew) + size_t(x);
                if (filled[ei])
                    return false;
                return (x > 0 && filled[ei - 1]) || (x + 1 < ew && filled[ei + 1]) ||
                       (y > 0 && filled[ei - size_t(ew)]) || (y + 1 < eh && filled[ei + size_t(ew)]);
            };
            for (int y = offY; y < offY + coverHeight; ++y) {
                for (int x = offX; x < offX + coverWidth; ++x) {
                    if (isBoundaryPt(x, y)) {
                        const int ei = y * ew + x;
                        inFrontier[size_t(ei)] = 1;
                        frontier.push_back(ei);
                    }
                }
            }

            const int pSpan = 2 * patchR + 1;
            const float invPatchArea = 1.f / float(pSpan * pSpan);
            const float distPenalty = latticeShifts.empty() ? 0.08f : 0.02f;
            constexpr int kMaxIters = 4800;
            constexpr int kSearchRad = 32;

            for (int iter = 0; iter < kMaxIters && remaining > 0; ++iter) {
                // Compact stale (already filled) entries out of frontier in O(|frontier|).
                size_t writePos = 0;
                for (size_t k = 0; k < frontier.size(); ++k) {
                    const int fi = frontier[k];
                    if (!filled[size_t(fi)]) {
                        frontier[writePos++] = fi;
                    } else {
                        inFrontier[size_t(fi)] = 0;
                    }
                }
                frontier.resize(writePos);
                if (frontier.empty())
                    break;

                int bestIdx = frontier.front();
                float bestPrio = -1.f;
                float bestConfVal = 0.5f;
                for (int fi : frontier) {
                    const int px = fi % ew, py = fi / ew;
                    float cSum = 0.f;
                    const int py0 = std::max(0, py - patchR), py1 = std::min(eh - 1, py + patchR);
                    const int px0 = std::max(0, px - patchR), px1 = std::min(ew - 1, px + patchR);
                    for (int yy = py0; yy <= py1; ++yy) {
                        const float* cRow = &conf[size_t(yy) * size_t(ew)];
                        for (int xx = px0; xx <= px1; ++xx)
                            cSum += cRow[xx];
                    }
                    const float cVal = cSum * invPatchArea;
                    float nx = 0.f, ny = 0.f;
                    if (px > 0 && px + 1 < ew)
                        nx = float(filled[size_t(fi + 1)]) - float(filled[size_t(fi - 1)]);
                    if (py > 0 && py + 1 < eh)
                        ny = float(filled[size_t(fi + ew)]) - float(filled[size_t(fi - ew)]);
                    const float nLen = std::hypot(nx, ny);
                    if (nLen > 1e-4f) {
                        nx /= nLen;
                        ny /= nLen;
                    }
                    float bestIsoMag = 0.f, isoX = 0.f, isoY = 0.f;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int yy = py + dy;
                        if (yy <= 0 || yy + 1 >= eh)
                            continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int xx = px + dx;
                            if (xx <= 0 || xx + 1 >= ew)
                                continue;
                            const size_t ni = size_t(yy) * size_t(ew) + size_t(xx);
                            if (!filled[ni] || !filled[ni - 1] || !filled[ni + 1] ||
                                !filled[ni - size_t(ew)] || !filled[ni + size_t(ew)])
                                continue;
                            const float gx = 0.5f * (float(wLum[ni + 1]) - float(wLum[ni - 1]));
                            const float gy = 0.5f * (float(wLum[ni + size_t(ew)]) - float(wLum[ni - size_t(ew)]));
                            const float mag = gx * gx + gy * gy;
                            if (mag > bestIsoMag) {
                                bestIsoMag = mag;
                                isoX = -gy;
                                isoY = gx;
                            }
                        }
                    }
                    const float dataTerm = std::abs(isoX * nx + isoY * ny) / 255.f;
                    const float prio = cVal * (dataTerm + 0.04f);
                    if (prio > bestPrio) {
                        bestPrio = prio;
                        bestIdx = fi;
                        bestConfVal = cVal;
                    }
                }

                const int px = bestIdx % ew;
                const int py = bestIdx / ew;
                samples.clear();
                coarseSamples.clear();
                float totalW = 0.f, coarseW = 0.f;
                for (int oy = -patchR; oy <= patchR; ++oy) {
                    const int ty = py + oy;
                    if (ty < 0 || ty >= eh)
                        continue;
                    for (int ox = -patchR; ox <= patchR; ++ox) {
                        const int tx = px + ox;
                        if (tx < 0 || tx >= ew)
                            continue;
                        const size_t ti = size_t(ty) * size_t(ew) + size_t(tx);
                        if (!filled[ti])
                            continue;
                        const float wt = origKnown[ti] ? 1.5f : 1.0f;
                        const KnownSample ks{ox, oy, int(wR[ti]), int(wG[ti]), int(wB[ti]), wt};
                        samples.push_back(ks);
                        totalW += wt;
                        if (((ox + oy) & 1) == 0) {
                            coarseSamples.push_back(ks);
                            coarseW += wt;
                        }
                    }
                }
                if (samples.empty() || totalW <= 0.f)
                    break;
                if (coarseSamples.size() < 8) {
                    coarseSamples = samples;
                    coarseW = totalW;
                }

                int bestSx = -1, bestSy = -1;
                float bestScore = 1e30f;
                const auto evalCandidate = [&](int sx, int sy) {
                    if (!patchAllClean(sx, sy, patchR))
                        return;
                    const float d2 = float((sx - px) * (sx - px) + (sy - py) * (sy - py));
                    float score = distPenalty * d2 * totalW;
                    if (score >= bestScore)
                        return;
                    for (const auto& s : samples) {
                        const size_t si = size_t(sy + s.oy) * size_t(ew) + size_t(sx + s.ox);
                        const float dr = float(int(wR[si]) - s.r);
                        const float dg = float(int(wG[si]) - s.g);
                        const float db = float(int(wB[si]) - s.b);
                        score += s.w * (dr * dr + dg * dg + db * db);
                        if (score >= bestScore)
                            return;
                    }
                    bestScore = score;
                    bestSx = sx;
                    bestSy = sy;
                };

                // 1. Test exact periodic lattice shifts (up to 8x) first so phase-locked
                //    screentones stay razor-sharp even across wide multi-column holes.
                for (const auto& sh : latticeShifts) {
                    for (int mul : {1, 2, 3, 4, 5, 6, 8})
                        evalCandidate(px + sh.dx * mul, py + sh.dy * mul);
                }
                // 2. Coarse-to-fine local search using checkerboard-subsampled SSD to screen top-8
                //    candidates before exact full-patch scoring + 1 px refinement.
                const float exactThresh = 36.f * totalW;
                if (bestSx < 0 || bestScore > exactThresh) {
                    struct CoarseHit {
                        float score{};
                        int sx{}, sy{};
                    };
                    std::array<CoarseHit, 8> topHits{};
                    int nTop = 0;
                    float worstTop = 1e30f;
                    auto evalCoarse = [&](int sx, int sy) {
                        if (!patchAllClean(sx, sy, patchR))
                            return;
                        const float d2 = float((sx - px) * (sx - px) + (sy - py) * (sy - py));
                        float sc = distPenalty * d2 * coarseW;
                        if (sc >= worstTop)
                            return;
                        for (const auto& s : coarseSamples) {
                            const size_t si = size_t(sy + s.oy) * size_t(ew) + size_t(sx + s.ox);
                            const float dr = float(int(wR[si]) - s.r);
                            const float dg = float(int(wG[si]) - s.g);
                            const float db = float(int(wB[si]) - s.b);
                            sc += s.w * (dr * dr + dg * dg + db * db);
                            if (sc >= worstTop)
                                return;
                        }
                        if (nTop < 8) {
                            topHits[size_t(nTop++)] = {sc, sx, sy};
                            if (nTop == 8) {
                                worstTop = 0.f;
                                for (int k = 0; k < 8; ++k)
                                    worstTop = std::max(worstTop, topHits[size_t(k)].score);
                            }
                        } else {
                            int wi = 0;
                            for (int k = 1; k < 8; ++k)
                                if (topHits[size_t(k)].score > topHits[size_t(wi)].score)
                                    wi = k;
                            topHits[size_t(wi)] = {sc, sx, sy};
                            worstTop = 0.f;
                            for (int k = 0; k < 8; ++k)
                                worstTop = std::max(worstTop, topHits[size_t(k)].score);
                        }
                    };
                    const int sMinX = std::max(patchR, px - kSearchRad);
                    const int sMaxX = std::min(ew - 1 - patchR, px + kSearchRad);
                    const int sMinY = std::max(patchR, py - kSearchRad);
                    const int sMaxY = std::min(eh - 1 - patchR, py + kSearchRad);
                    for (int sy = sMinY; sy <= sMaxY; sy += 2)
                        for (int sx = sMinX; sx <= sMaxX; sx += 2)
                            evalCoarse(sx, sy);
                    for (int k = 0; k < nTop; ++k)
                        evalCandidate(topHits[size_t(k)].sx, topHits[size_t(k)].sy);
                    if (bestSx >= 0) {
                        const int rCx = bestSx, rCy = bestSy;
                        for (int dy = -1; dy <= 1; ++dy)
                            for (int dx = -1; dx <= 1; ++dx)
                                if (dx || dy)
                                    evalCandidate(rCx + dx, rCy + dy);
                    }
                    // Fallback: global stride-3 search if the local window had no clean patch.
                    if (bestSx < 0) {
                        for (int sy = patchR; sy <= eh - 1 - patchR; sy += 3)
                            for (int sx = patchR; sx <= ew - 1 - patchR; sx += 3)
                                evalCandidate(sx, sy);
                        if (bestSx >= 0) {
                            const int rCx = bestSx, rCy = bestSy;
                            for (int dy = -2; dy <= 2; ++dy)
                                for (int dx = -2; dx <= 2; ++dx)
                                    if (dx || dy)
                                        evalCandidate(rCx + dx, rCy + dy);
                        }
                    }
                }
                if (bestSx < 0)
                    break;

                for (int oy = -patchR; oy <= patchR; ++oy) {
                    const int ty = py + oy;
                    if (ty < 0 || ty >= eh)
                        continue;
                    for (int ox = -patchR; ox <= patchR; ++ox) {
                        const int tx = px + ox;
                        if (tx < 0 || tx >= ew)
                            continue;
                        const size_t ti = size_t(ty) * size_t(ew) + size_t(tx);
                        if (filled[ti])
                            continue;
                        const size_t si = size_t(bestSy + oy) * size_t(ew) + size_t(bestSx + ox);
                        wR[ti] = wR[si];
                        wG[ti] = wG[si];
                        wB[ti] = wB[si];
                        wLum[ti] = wLum[si];
                        filled[ti] = 1;
                        conf[ti] = bestConfVal;
                        if (remaining > 0)
                            --remaining;
                    }
                }
                const int fy0 = std::max(offY, py - patchR - 1);
                const int fy1 = std::min(offY + coverHeight - 1, py + patchR + 1);
                const int fx0 = std::max(offX, px - patchR - 1);
                const int fx1 = std::min(offX + coverWidth - 1, px + patchR + 1);
                for (int yy = fy0; yy <= fy1; ++yy) {
                    for (int xx = fx0; xx <= fx1; ++xx) {
                        const int ei = yy * ew + xx;
                        if (!inFrontier[size_t(ei)] && isBoundaryPt(xx, yy)) {
                            inFrontier[size_t(ei)] = 1;
                            frontier.push_back(ei);
                        }
                    }
                }
            }

            if (remaining * 5 <= maskedIndices.size()) {
                // Fill any tiny handful of leftover boundary pixels by onion-peeling from filled
                // exemplar neighbors so a near-complete exemplar reconstruction is never discarded.
                if (remaining > 0) {
                    for (int pass = 0; pass < 32 && remaining > 0; ++pass) {
                        bool progress = false;
                        for (int idx : maskedIndices) {
                            const int cx = idx % coverWidth, cy = idx / coverWidth;
                            const int ex = offX + cx, ey = offY + cy;
                            const size_t ei = size_t(ey) * size_t(ew) + size_t(ex);
                            if (filled[ei])
                                continue;
                            int sr = 0, sg = 0, sb = 0, cnt = 0;
                            for (int d = 0; d < 4; ++d) {
                                const int nx = ex + kDx[d], ny = ey + kDy[d];
                                if (nx < 0 || nx >= ew || ny < 0 || ny >= eh)
                                    continue;
                                const size_t ni = size_t(ny) * size_t(ew) + size_t(nx);
                                if (filled[ni]) {
                                    sr += wR[ni];
                                    sg += wG[ni];
                                    sb += wB[ni];
                                    ++cnt;
                                }
                            }
                            if (cnt > 0) {
                                wR[ei] = static_cast<unsigned char>(sr / cnt);
                                wG[ei] = static_cast<unsigned char>(sg / cnt);
                                wB[ei] = static_cast<unsigned char>(sb / cnt);
                                filled[ei] = 1;
                                --remaining;
                                progress = true;
                            }
                        }
                        if (!progress)
                            break;
                    }
                }
                for (int idx : maskedIndices) {
                    const int cx = idx % coverWidth, cy = idx / coverWidth;
                    const size_t ei = size_t(offY + cy) * size_t(ew) + size_t(offX + cx);
                    bufR[size_t(idx)] = float(wR[ei]);
                    bufG[size_t(idx)] = float(wG[ei]);
                    bufB[size_t(idx)] = float(wB[ei]);
                }
                exemplarFilled = true;
            }
        }
    }

    if (!exemplarFilled) {
        // 4. Boundary-inward onion-peel BFS initialization from known clean background pixels.
        {
            std::vector<unsigned char> queued(nPx, 0);
            std::vector<int> wave, nextWave;
            wave.reserve(maskedIndices.size());
            nextWave.reserve(maskedIndices.size());
            for (int idx : maskedIndices) {
                const int cx = idx % coverWidth, cy = idx / coverWidth;
                bool touchesKnown = false;
                for (int d = 0; d < 4; ++d) {
                    const int nx = cx + kDx[d], ny = cy + kDy[d];
                    if (nx >= 0 && nx < coverWidth && ny >= 0 && ny < coverHeight &&
                        known[size_t(ny) * size_t(coverWidth) + size_t(nx)]) {
                        touchesKnown = true;
                        break;
                    }
                }
                if (touchesKnown) {
                    wave.push_back(idx);
                    queued[size_t(idx)] = 1;
                }
            }
            while (!wave.empty()) {
                nextWave.clear();
                for (int idx : wave) {
                    const int cx = idx % coverWidth, cy = idx / coverWidth;
                    float sr = 0.f, sg = 0.f, sb = 0.f, sw = 0.f;
                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= coverHeight)
                            continue;
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (!dx && !dy)
                                continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= coverWidth)
                                continue;
                            const size_t ni = size_t(ny) * size_t(coverWidth) + size_t(nx);
                            if (!known[ni])
                                continue;
                            const float w = (dx == 0 || dy == 0) ? 2.f : 1.f;
                            sr += bufR[ni] * w;
                            sg += bufG[ni] * w;
                            sb += bufB[ni] * w;
                            sw += w;
                        }
                    }
                    if (sw > 0.f) {
                        bufR[size_t(idx)] = sr / sw;
                        bufG[size_t(idx)] = sg / sw;
                        bufB[size_t(idx)] = sb / sw;
                    }
                }
                for (int idx : wave)
                    known[size_t(idx)] = 1;
                for (int idx : wave) {
                    const int cx = idx % coverWidth, cy = idx / coverWidth;
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx[d], ny = cy + kDy[d];
                        if (nx < 0 || nx >= coverWidth || ny < 0 || ny >= coverHeight)
                            continue;
                        const int ni = ny * coverWidth + nx;
                        if (eraseMask[size_t(ni)] && !known[size_t(ni)] && !queued[size_t(ni)]) {
                            queued[size_t(ni)] = 1;
                            nextWave.push_back(ni);
                        }
                    }
                }
                wave.swap(nextWave);
            }
        }

        // 5. Alternating SOR harmonic relaxation strictly inside eraseMask to remove any peel seams.
        constexpr float kOmega = 1.60f;
        for (int iter = 0; iter < 28; ++iter) {
            const bool rev = (iter & 1) != 0;
            const size_t count = maskedIndices.size();
            for (size_t k = 0; k < count; ++k) {
                const int idx = maskedIndices[rev ? (count - 1 - k) : k];
                const int cx = idx % coverWidth, cy = idx / coverWidth;
                float sr = 0.f, sg = 0.f, sb = 0.f;
                int cnt = 0;
                if (cx > 0) {
                    const size_t ni = size_t(idx - 1);
                    sr += bufR[ni]; sg += bufG[ni]; sb += bufB[ni]; ++cnt;
                }
                if (cx + 1 < coverWidth) {
                    const size_t ni = size_t(idx + 1);
                    sr += bufR[ni]; sg += bufG[ni]; sb += bufB[ni]; ++cnt;
                }
                if (cy > 0) {
                    const size_t ni = size_t(idx - coverWidth);
                    sr += bufR[ni]; sg += bufG[ni]; sb += bufB[ni]; ++cnt;
                }
                if (cy + 1 < coverHeight) {
                    const size_t ni = size_t(idx + coverWidth);
                    sr += bufR[ni]; sg += bufG[ni]; sb += bufB[ni]; ++cnt;
                }
                if (cnt > 0) {
                    const float inv = 1.f / float(cnt);
                    bufR[size_t(idx)] = std::clamp(bufR[size_t(idx)] + kOmega * (sr * inv - bufR[size_t(idx)]), 0.f, 255.f);
                    bufG[size_t(idx)] = std::clamp(bufG[size_t(idx)] + kOmega * (sg * inv - bufG[size_t(idx)]), 0.f, 255.f);
                    bufB[size_t(idx)] = std::clamp(bufB[size_t(idx)] + kOmega * (sb * inv - bufB[size_t(idx)]), 0.f, 255.f);
                }
            }
        }
    }

    std::vector<unsigned char> cover(nPx * 4, 0);
    for (int idx : maskedIndices) {
        auto* p = &cover[size_t(idx) * 4];
        p[0] = static_cast<unsigned char>(std::clamp(int(bufB[size_t(idx)] + .5f), 0, 255));
        p[1] = static_cast<unsigned char>(std::clamp(int(bufG[size_t(idx)] + .5f), 0, 255));
        p[2] = static_cast<unsigned char>(std::clamp(int(bufR[size_t(idx)] + .5f), 0, 255));
        p[3] = 255;
    }
    for (size_t idx = 0; idx < nPx; ++idx) {
        if (!frameRestoreMask[idx])
            continue;
        auto* p = &cover[idx * 4];
        p[0] = frameRestoreRgb[idx * 3 + 2];
        p[1] = frameRestoreRgb[idx * 3 + 1];
        p[2] = frameRestoreRgb[idx * 3 + 0];
        p[3] = 255;
    }
    return cover;
}

void RunCoverWorkItems(const Image& image, const std::vector<RECT>& protectedRegions,
                       std::vector<CoverWorkItem>& jobs, std::stop_token stop = {}) {
    if (jobs.empty())
        return;
    const auto runJob = [&](CoverWorkItem& job) {
        if (job.halo.kind != TextHaloKind::None)
            job.cover = BuildFloatingHaloCover(image, job.region, job.source, *job.detectedLines,
                                               job.halo, protectedRegions);
        else
            job.cover = BuildRegionCover(image, job.region, job.surfaceRef, job.source, *job.detectedLines,
                                         job.obb, job.tiltedObb, job.isColumn, job.grow, job.detectedHeight,
                                         job.textColor, protectedRegions);
    };
    const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency() / 2);
    const size_t workers = jobs.size() >= 4 ? std::min<size_t>({jobs.size(), size_t(4), hw}) : 1;
    if (workers <= 1) {
        for (auto& job : jobs) {
            if (stop.stop_requested())
                break;
            runJob(job);
        }
        return;
    }
    std::atomic<size_t> next{0};
    std::vector<std::future<void>> pool;
    pool.reserve(workers);
    for (size_t w = 0; w < workers; ++w) {
        pool.push_back(std::async(std::launch::async, [&] {
            for (;;) {
                if (stop.stop_requested())
                    return;
                const size_t idx = next.fetch_add(1);
                if (idx >= jobs.size())
                    return;
                runJob(jobs[idx]);
            }
        }));
    }
    for (auto& fut : pool)
        fut.get();
}
} // namespace
PrecomputedCovers PrecomputeLayoutCovers(const std::vector<TextRegion>& regions,
                                         const std::vector<RECT>& protectedRegions, const Image& image,
                                         const Settings& settings, std::stop_token stop) {
    PrecomputedCovers result;
    if (image.width <= 0 || image.height <= 0 || regions.empty() || stop.stop_requested())
        return result;
    result.width = image.width;
    result.height = image.height;
    const RECT bounds{0, 0, image.width, image.height};
    const size_t n = regions.size();
    std::vector<RECT> sources(n);
    std::vector<float> lineHeights(n);
    std::vector<std::optional<COLORREF>> surfaceColors(n);
    std::vector<std::optional<COLORREF>> textColors(n);
    std::vector<TextHaloInfo> halos(n);
    std::vector<bool> columns(n, false);
    std::vector<RECT> allProtected = protectedRegions;
    allProtected.reserve(protectedRegions.size() + n);
    for (size_t i = 0; i < n; ++i) {
        if (stop.stop_requested())
            return result;
        const auto& r = regions[i];
        RECT clipped{};
        IntersectRect(&clipped, &r.rect, &bounds);
        sources[i] = clipped;
        if (!Valid(clipped))
            continue;
        allProtected.push_back(clipped);
        auto pixels = InspectTextPixels(image, clipped);
        lineHeights[i] = r.lineHeight;
        const bool tiltedObb = r.obb.valid() && std::abs(r.obb.angleDeg) > 4.f;
        if (!tiltedObb)
            halos[i] = AnalyzeRegionHalo(image, r.lines, clipped);
        if (!tiltedObb && IsVerticalSource(r.lines, clipped)) {
            columns[i] = true;
            std::vector<float> widths;
            for (auto line : r.lines)
                if (Width(line) > 0)
                    widths.push_back(float(Width(line)));
            if (widths.empty())
                widths.push_back(float(Width(clipped)));
            std::sort(widths.begin(), widths.end());
            lineHeights[i] = std::max(1.f, widths[widths.size() / 2]);
            if (halos[i].kind != TextHaloKind::None && halos[i].coreWidthEstimate > 0.f) {
                const float rawW = lineHeights[i];
                lineHeights[i] = std::clamp(halos[i].coreWidthEstimate + 2.f, rawW * .68f, rawW * .94f);
            }
        } else if (tiltedObb) {
            lineHeights[i] = std::max(8.f, r.obb.height);
        }
        const bool detectedRows = !pixels.lines.empty() && pixels.lineHeight >= 8;
        if (!columns[i] && !tiltedObb && detectedRows && pixels.lines.size() == r.lines.size() &&
            pixels.lineHeight >= lineHeights[i] * (r.lines.size() == 1 ? .48f : .65f) &&
            pixels.lineHeight <= lineHeights[i] * .95f && !AnalyzeText(r.text).cjk) {
            lineHeights[i] = pixels.lineHeight;
        }
        if (halos[i].kind != TextHaloKind::None)
            textColors[i] = halos[i].coreColor;
        else
            textColors[i] = pixels.color;
        surfaceColors[i] = pixels.background;
    }
    // Same peer text-color harmonization as LayoutPositioned so precomputed glyph colors match.
    {
        auto colorDist = [](COLORREF a, COLORREF b) {
            return std::abs(int(GetRValue(a)) - int(GetRValue(b))) +
                   std::abs(int(GetGValue(a)) - int(GetGValue(b))) +
                   std::abs(int(GetBValue(a)) - int(GetBValue(b)));
        };
        auto lum = [](COLORREF c) {
            return int(.299 * GetRValue(c) + .587 * GetGValue(c) + .114 * GetBValue(c) + .5);
        };
        auto chroma = [](COLORREF c) {
            const int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
            return std::max({r, g, b}) - std::min({r, g, b});
        };
        std::vector<COLORREF> resolvedBg(n, RGB(255, 255, 255));
        for (size_t i = 0; i < n; ++i)
            if (Valid(sources[i]))
                resolvedBg[i] = surfaceColors[i].value_or(AnalyzeBackground(image, sources[i]).color);
        for (size_t i = 0; i < n; ++i) {
            if (!Valid(sources[i]) || textColors[i].has_value() || regions[i].text.empty())
                continue;
            int bestDist = INT_MAX;
            std::optional<COLORREF> inherited;
            for (size_t j = 0; j < n; ++j) {
                if (i == j || !Valid(sources[j]) || !textColors[j].has_value())
                    continue;
                if (colorDist(resolvedBg[i], resolvedBg[j]) > 36)
                    continue;
                const float hi = std::max(1.f, lineHeights[i]), hj = std::max(1.f, lineHeights[j]);
                if (std::max(hi, hj) > std::min(hi, hj) * 1.45f)
                    continue;
                const int d = std::abs(int(sources[i].left - sources[j].left)) * 2 +
                              std::abs(int(sources[i].top - sources[j].top));
                if (d < bestDist) {
                    bestDist = d;
                    inherited = textColors[j];
                }
            }
            textColors[i] = inherited.value_or(lum(resolvedBg[i]) >= 140 ? RGB(32, 32, 32) : RGB(242, 242, 242));
        }
        std::vector<std::optional<COLORREF>> harmonized = textColors;
        for (size_t i = 0; i < n; ++i) {
            if (!Valid(sources[i]) || !textColors[i].has_value() || regions[i].text.empty() ||
                halos[i].kind != TextHaloKind::None)
                continue;
            const COLORREF ci = *textColors[i];
            const int bgLumI = lum(resolvedBg[i]);
            const int lumI = lum(ci);
            const bool neutralI = chroma(ci) <= 28;
            const bool darkOnLightI = lumI < bgLumI;
            std::vector<int> rs, gs, bs;
            for (size_t j = 0; j < n; ++j) {
                if (!Valid(sources[j]) || !textColors[j].has_value() || regions[j].text.empty())
                    continue;
                if (colorDist(resolvedBg[i], resolvedBg[j]) > 36)
                    continue;
                const float hi = std::max(1.f, lineHeights[i]), hj = std::max(1.f, lineHeights[j]);
                const bool sameTier = std::max(hi, hj) <= std::min(hi, hj) * 1.28f;
                const bool sameColumnParagraphs =
                    regions[i].lines.size() >= 2 && regions[j].lines.size() >= 2 &&
                    std::abs(int(sources[i].left - sources[j].left)) <= 28;
                if (!sameTier && !sameColumnParagraphs)
                    continue;
                const COLORREF cj = *textColors[j];
                const int lumJ = lum(cj);
                const bool neutralJ = chroma(cj) <= 28;
                const bool darkOnLightJ = lumJ < lum(resolvedBg[j]);
                bool compatible = false;
                if (neutralI && neutralJ && darkOnLightI == darkOnLightJ) {
                    const int maxLumDiff = sameColumnParagraphs ? 68 : 38;
                    compatible = std::abs(lumI - lumJ) <= maxLumDiff;
                } else if (!neutralI && !neutralJ) {
                    compatible = colorDist(ci, cj) <= 64;
                }
                if (compatible) {
                    rs.push_back(GetRValue(cj));
                    gs.push_back(GetGValue(cj));
                    bs.push_back(GetBValue(cj));
                }
            }
            if (rs.size() >= 2) {
                std::sort(rs.begin(), rs.end());
                std::sort(gs.begin(), gs.end());
                std::sort(bs.begin(), bs.end());
                const size_t pick = (neutralI && darkOnLightI && bgLumI >= 180) ? rs.size() / 3 : rs.size() / 2;
                harmonized[i] = RGB(rs[pick], gs[pick], bs[pick]);
            }
        }
        for (size_t i = 0; i < n; ++i)
            if (harmonized[i].has_value())
                textColors[i] = harmonized[i];
    }
    (void)settings;
    std::vector<CoverWorkItem> jobs;
    jobs.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        if (stop.stop_requested())
            return result;
        const auto& r = regions[i];
        const RECT source = sources[i];
        const bool tiltedObb = r.obb.valid() && std::abs(r.obb.angleDeg) > 4.f;
        if (!Valid(source) || tiltedObb || r.lines.empty())
            continue;
        const float detectedHeight = lineHeights[i];
        const COLORREF itemBg = surfaceColors[i].value_or(AnalyzeBackground(image, source).color);
        const int grow = std::max(columns[i] ? 2 : 4,
                                  int(std::ceil((detectedHeight > 0 ? detectedHeight : 12.f) * .12f)));
        if (halos[i].kind != TextHaloKind::None) {
            const int haloPad = std::clamp(int(std::ceil(halos[i].haloRadius)) + 4, 6, 14);
            RECT haloSource = source;
            if (columns[i])
                haloSource.right = std::min<LONG>(
                    image.width, source.right + std::clamp(int(detectedHeight * .45f), 10, 16));
            const RECT padded = ComputePaddedCoverRect(haloSource, haloPad, source, true, image, allProtected);
            if (Valid(padded))
                jobs.push_back({i, 0, padded, source, itemBg, &r.lines, r.obb, false, columns[i],
                                halos[i], grow, detectedHeight, textColors[i], {}});
            continue;
        }
        const int surfLumPre =
            (GetRValue(itemBg) * 30 + GetGValue(itemBg) * 59 + GetBValue(itemBg) * 11) / 100;
        const int glyphLumPre = textColors[i].has_value()
                                    ? (GetRValue(*textColors[i]) * 30 + GetGValue(*textColors[i]) * 59 +
                                       GetBValue(*textColors[i]) * 11) /
                                          100
                                    : 0;
        const int lineGrow =
            columns[i] ? ((surfLumPre < 95 && glyphLumPre >= 190) ? 7 : 2) : std::min(4, grow);
        for (const RECT& line : r.lines) {
            if (!Valid(line))
                continue;
            RECT coverTarget = line;
            if (columns[i] && surfaceColors[i].has_value() && !halos[i].complexBackground && Width(line) >= 12) {
                const COLORREF sbg = *surfaceColors[i];
                const int sbr = GetRValue(sbg), sbgG = GetGValue(sbg), sbb = GetBValue(sbg);
                const int maxRuby = std::clamp(int(Width(line) * 2 / 3), 6, 18);
                LONG extraRight = 0;
                for (int dx = 0; dx < maxRuby; ++dx) {
                    const LONG sx = line.right + dx;
                    if (sx >= image.width)
                        break;
                    bool hitsNeighbor = false;
                    for (const RECT& other : r.lines) {
                        if (!EqualRect(&other, &line) && sx >= other.left - 1 && sx < other.right &&
                            line.top < other.bottom && line.bottom > other.top) {
                            hitsNeighbor = true;
                            break;
                        }
                    }
                    if (!hitsNeighbor) {
                        for (const RECT& other : allProtected) {
                            if (!EqualRect(&other, &source) && !Conflicts(source, other) &&
                                sx >= other.left - 1 && sx < other.right && line.top < other.bottom &&
                                line.bottom > other.top) {
                                hitsNeighbor = true;
                                break;
                            }
                        }
                    }
                    if (hitsNeighbor)
                        break;
                    int clean = 0, total = 0;
                    for (LONG y = std::max(0L, line.top); y < std::min<LONG>(image.height, line.bottom); ++y) {
                        const auto* p = &image.bgra[(size_t(y) * image.width + sx) * 4];
                        if (std::abs(int(p[2]) - sbr) + std::abs(int(p[1]) - sbgG) +
                                std::abs(int(p[0]) - sbb) <
                            48)
                            ++clean;
                        ++total;
                    }
                    if (total > 0 && clean * 100 < total * 35)
                        break;
                    extraRight = dx + 1;
                }
                coverTarget.right += extraRight;
            }
            const RECT padded = ComputePaddedCoverRect(coverTarget, lineGrow, source, true, image, allProtected);
            if (!Valid(padded))
                continue;
            const COLORREF localSurface =
                (!columns[i] && r.lines.size() >= 2)
                    ? InspectTextPixels(image, coverTarget).background.value_or(AnalyzeBackground(image, padded).color)
                    : itemBg;
            jobs.push_back({i, 0, padded, source, localSurface, &r.lines, r.obb, false, columns[i],
                            halos[i], grow, detectedHeight, textColors[i], {}});
        }
    }
    RunCoverWorkItems(image, allProtected, jobs, stop);
    result.entries.reserve(jobs.size());
    for (auto& job : jobs) {
        if (job.cover.empty())
            continue;
        result.entries.push_back({job.region, job.source, job.surfaceRef,
                                  job.textColor.value_or(RGB(0, 0, 0)), job.textColor.has_value(),
                                  job.isColumn, job.tiltedObb, job.halo.kind, job.grow,
                                  job.detectedLines->size(), std::move(job.cover)});
    }
    return result;
}
std::vector<PositionedText> LayoutPositioned(const TranslationResult& result, const Image& image,
                                             const Settings& settings, UINT dpi, const PrecomputedCovers* precomputed) {
    if (image.width <= 0 || image.height <= 0)
        throw AppError("layout", "截图尺寸无效");
    ComPtr<IDWriteFactory> factory;
    CheckHR(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                reinterpret_cast<IUnknown**>(factory.GetAddressOf())),
            "layout");
    // Recognized rows without a translated passage join the layout as cover-only entries: the paint
    // pass rebuilds their surface and draws no text, so source text never survives beside the
    // translation while artwork outside those rows keeps its captured pixels.
    std::vector<Segment> segments = result.segments;
    for (const RECT& line : result.uncoveredLines) {
        Segment cover;
        cover.sourcePixels = line;
        cover.sourceLines = {line};
        cover.sourceLineHeight = float(Height(line));
        segments.push_back(std::move(cover));
    }
    std::vector<PositionedText> output(segments.size());
    std::vector<float> lineHeights(segments.size());
    std::vector<float> coreHeights(segments.size());
    std::vector<std::optional<COLORREF>> surfaceColors(segments.size());
    std::vector<std::optional<COLORREF>> textColors(segments.size());
    std::vector<TextHaloInfo> halos(segments.size());
    std::vector<bool> columns(segments.size());
    const RECT bounds{0, 0, image.width, image.height};
    const float scale = dpi / 96.f;
    std::vector<RECT> protectedRegions = result.protectedRegions;
    const bool cjkTarget = settings.screenTargetLanguage == "zh-Hans" ||
                           settings.screenTargetLanguage == "zh-Hant" ||
                           settings.screenTargetLanguage == "ja" ||
                           settings.screenTargetLanguage == "ko";
    for (size_t i = 0; i < output.size(); ++i) {
        const auto& s = segments[i];
        if (s.positionUnavailable) {
            output[i].suppressed = true;
            continue;
        }
        auto r = s.sourcePixels.value_or(MapBox(s.box, image));
        RECT clipped{};
        IntersectRect(&clipped, &r, &bounds);
        const bool emptyNonText = s.sourceId != 0 && s.original.empty() && s.translated.empty();
        const bool keepOrig = !emptyNonText && ShouldKeepOriginalPixels(s, cjkTarget);
        if (emptyNonText || keepOrig) {
            output[i].suppressed = true;
            if (Valid(clipped))
                protectedRegions.push_back(clipped);
            if (keepOrig && Valid(clipped)) {
                output[i].keepOriginal = true;
                output[i].sourceRect = clipped;
                output[i].rect = clipped;
                output[i].detectedLines = s.sourceLines;
                output[i].obb = s.obb;
                output[i].text = Wide(!s.original.empty() ? s.original : s.translated);
            }
            continue;
        }
        auto pixels = InspectTextPixels(image, clipped);
        // Suppress ultra-faint giant diagonal watermarks (e.g. translucent "DRAFT" stamps behind
        // invoices or forms) so contrast boosting never turns a faint watermark into a solid black glyph.
        // Sample strictly along the rotated OBB interior outside sibling text boxes so overlapping dark
        // table rows cannot disguise a faint watermark as high-contrast ink.
        if (s.obb.valid() && std::abs(s.obb.angleDeg) > 15.f &&
            std::max(Width(clipped), Height(clipped)) >= 60) {
            const COLORREF wmBg = pixels.background.value_or(AnalyzeBackground(image, clipped).color);
            const int bgR = GetRValue(wmBg), bgG = GetGValue(wmBg), bgB = GetBValue(wmBg);
            const float rad = s.obb.angleDeg * 3.14159265f / 180.f;
            const float ca = std::cos(rad), sa = std::sin(rad);
            std::vector<int> deps;
            deps.reserve(256);
            const int uSteps = 32, vSteps = 12;
            for (int iu = 0; iu < uSteps; ++iu) {
                const float u = (float(iu) / float(uSteps - 1) - 0.5f) * s.obb.width * 0.90f;
                for (int iv = 0; iv < vSteps; ++iv) {
                    const float v = (float(iv) / float(vSteps - 1) - 0.5f) * s.obb.height * 0.80f;
                    const int px = int(std::lround(s.obb.centerX + u * ca - v * sa));
                    const int py = int(std::lround(s.obb.centerY + u * sa + v * ca));
                    if (px < 0 || px >= image.width || py < 0 || py >= image.height)
                        continue;
                    bool insideSibling = false;
                    for (size_t j = 0; j < segments.size(); ++j) {
                        if (j == i)
                            continue;
                        const RECT otherR = segments[j].sourcePixels.value_or(MapBox(segments[j].box, image));
                        if (px >= otherR.left - 2 && px < otherR.right + 2 && py >= otherR.top - 2 &&
                            py < otherR.bottom + 2) {
                            insideSibling = true;
                            break;
                        }
                    }
                    if (insideSibling)
                        continue;
                    const auto* p = &image.bgra[(size_t(py) * image.width + px) * 4];
                    const int dep = std::abs(int(p[2]) - bgR) + std::abs(int(p[1]) - bgG) +
                                    std::abs(int(p[0]) - bgB);
                    deps.push_back(dep);
                }
            }
            if (deps.size() >= 24) {
                std::sort(deps.begin(), deps.end());
                const int p92 = deps[deps.size() * 92 / 100];
                if (p92 < 75) {
                    output[i].suppressed = true;
                    continue;
                }
            }
        }
        bool measuredParagraph = false;
        if (!s.sourcePixels && segments.size() == 1) {
            auto paragraph = InspectSingleParagraph(image, clipped, s.original);
            if (!paragraph.lines.empty() && paragraph.lines.size() >= pixels.lines.size()) {
                pixels = std::move(paragraph);
                RECT measured = pixels.lines.front();
                for (auto line : pixels.lines) {
                    RECT joined{};
                    UnionRect(&joined, &measured, &line);
                    measured = joined;
                }
                clipped = measured;
                measuredParagraph = true;
            }
        }
        output[i].detectedLines = s.sourceLines;
        output[i].obb = s.obb;
        lineHeights[i] = s.sourceLineHeight;
        const bool tiltedObb = s.obb.valid() && std::abs(s.obb.angleDeg) > 4.f;
        if (!tiltedObb)
            halos[i] = AnalyzeRegionHalo(image, s.sourceLines, clipped);
        // A vertical column carries its run length in the band and its glyph size in the strip width. The
        // glyph size is what the face follows, so the column takes its own measurement: one strip, or the
        // median strip of a balloon that wraps across several of them.
        if (!tiltedObb && IsVerticalSource(s.sourceLines, clipped)) {
            columns[i] = true;
            std::vector<float> widths;
            for (auto line : s.sourceLines)
                if (Width(line) > 0)
                    widths.push_back(float(Width(line)));
            if (widths.empty())
                widths.push_back(float(Width(clipped)));
            std::sort(widths.begin(), widths.end());
            lineHeights[i] = std::max(1.f, widths[widths.size() / 2]);
            if (halos[i].kind != TextHaloKind::None && halos[i].coreWidthEstimate > 0.f) {
                const float rawW = lineHeights[i];
                lineHeights[i] = std::clamp(halos[i].coreWidthEstimate + 2.f, rawW * .68f, rawW * .94f);
            }
        } else if (tiltedObb) {
            lineHeights[i] = std::max(8.f, s.obb.height);
        }
        // AI boxes often touch the captured edge, so partial glyph rows still describe the line rhythm.
        // Accept every detected row set with a plausible line height instead of requiring a fully
        // enclosed paragraph.
        const bool detectedRows = !pixels.lines.empty() && pixels.lineHeight >= 8;
        if (!s.sourcePixels && !tiltedObb && (measuredParagraph || detectedRows)) {
            // A model rectangle carries no row geometry, so the measured rows describe the passage.
            output[i].detectedLines = pixels.lines;
            lineHeights[i] = pixels.lineHeight;
        } else if (!columns[i] && !tiltedObb && s.sourcePixels && detectedRows &&
                   pixels.lines.size() == s.sourceLines.size() &&
                   pixels.lineHeight >= lineHeights[i] * (s.sourceLines.size() == 1 ? .48f : .65f) &&
                   pixels.lineHeight <= lineHeights[i] * .95f && !AnalyzeText(s.original).cjk) {
            // The detector tightens its rows to the ink, yet shaded artwork can still hide part of a
            // glyph row. A measurement inside a plausible ink share refines the band; one far outside
            // it means the pixel pass lost the row and the detector band stands.
            lineHeights[i] = pixels.lineHeight;
        }
        if (halos[i].kind != TextHaloKind::None) {
            COLORREF coreC = halos[i].coreColor;
            COLORREF haloC = halos[i].haloColor;
            const int coreL = (GetRValue(coreC) * 30 + GetGValue(coreC) * 59 + GetBValue(coreC) * 11) / 100;
            const int haloL = (GetRValue(haloC) * 30 + GetGValue(haloC) * 59 + GetBValue(haloC) * 11) / 100;
            if (halos[i].kind == TextHaloKind::DarkCoreLightHalo) {
                if (coreL < 55)
                    coreC = RGB(12, 12, 12);
                if (haloL >= 215)
                    haloC = RGB(255, 255, 255);
            } else {
                const int coreChroma = std::max({GetRValue(coreC), GetGValue(coreC), GetBValue(coreC)}) -
                                       std::min({GetRValue(coreC), GetGValue(coreC), GetBValue(coreC)});
                if (coreL > 200 && coreChroma <= 32)
                    coreC = RGB(252, 252, 252);
                if (haloL <= 45)
                    haloC = RGB(12, 12, 12);
            }
            textColors[i] = coreC;
            if (settings.matchTextColor) {
                output[i].sourceColor = coreC;
                output[i].sourceOutlineColor = haloC;
            }
        } else {
            if (settings.matchTextColor)
                output[i].sourceColor = pixels.color;
            textColors[i] = pixels.color;
        }
        output[i].bold = false;
        coreHeights[i] = pixels.xHeight;
        surfaceColors[i] = pixels.background;
        output[i].sourceRect = clipped;
        protectedRegions.push_back(clipped);
    }
    // Harmonize detected glyph colours across peer segments on the same surface so identical
    // paragraphs, list titles and captions never drift to different shades of grey or lose their colour.
    {
        auto colorDist = [](COLORREF a, COLORREF b) {
            return std::abs(int(GetRValue(a)) - int(GetRValue(b))) +
                   std::abs(int(GetGValue(a)) - int(GetGValue(b))) +
                   std::abs(int(GetBValue(a)) - int(GetBValue(b)));
        };
        auto lum = [](COLORREF c) {
            return int(.299 * GetRValue(c) + .587 * GetGValue(c) + .114 * GetBValue(c) + .5);
        };
        auto chroma = [](COLORREF c) {
            const int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
            return std::max({r, g, b}) - std::min({r, g, b});
        };
        std::vector<COLORREF> resolvedBg(output.size(), RGB(255, 255, 255));
        for (size_t i = 0; i < output.size(); ++i) {
            if (output[i].suppressed || !Valid(output[i].sourceRect))
                continue;
            resolvedBg[i] = surfaceColors[i].value_or(AnalyzeBackground(image, output[i].sourceRect).color);
        }
        for (size_t i = 0; i < output.size(); ++i) {
            if (output[i].suppressed || !Valid(output[i].sourceRect) || textColors[i].has_value())
                continue;
            if (segments[i].translated.empty() && segments[i].original.empty())
                continue;
            int bestDist = INT_MAX;
            std::optional<COLORREF> inherited;
            for (size_t j = 0; j < output.size(); ++j) {
                if (i == j || output[j].suppressed || !Valid(output[j].sourceRect) || !textColors[j].has_value())
                    continue;
                if (colorDist(resolvedBg[i], resolvedBg[j]) > 36)
                    continue;
                const float hi = std::max(1.f, lineHeights[i]), hj = std::max(1.f, lineHeights[j]);
                if (std::max(hi, hj) > std::min(hi, hj) * 1.45f)
                    continue;
                const int dx = std::abs(int(output[i].sourceRect.left - output[j].sourceRect.left));
                const int dy = std::abs(int(output[i].sourceRect.top - output[j].sourceRect.top));
                const int d = dx * 2 + dy;
                if (d < bestDist) {
                    bestDist = d;
                    inherited = textColors[j];
                }
            }
            textColors[i] = inherited.value_or(lum(resolvedBg[i]) >= 140 ? RGB(32, 32, 32) : RGB(242, 242, 242));
            if (settings.matchTextColor)
                output[i].sourceColor = textColors[i];
        }
        std::vector<std::optional<COLORREF>> harmonized = textColors;
        for (size_t i = 0; i < output.size(); ++i) {
            if (output[i].suppressed || !Valid(output[i].sourceRect) || !textColors[i].has_value() ||
                halos[i].kind != TextHaloKind::None)
                continue;
            if (segments[i].translated.empty() && segments[i].original.empty())
                continue;
            const COLORREF ci = *textColors[i];
            const int bgLumI = lum(resolvedBg[i]);
            const int lumI = lum(ci);
            const bool neutralI = chroma(ci) <= 28;
            const bool darkOnLightI = lumI < bgLumI;
            std::vector<int> rs, gs, bs;
            for (size_t j = 0; j < output.size(); ++j) {
                if (output[j].suppressed || !Valid(output[j].sourceRect) || !textColors[j].has_value())
                    continue;
                if (segments[j].translated.empty() && segments[j].original.empty())
                    continue;
                if (colorDist(resolvedBg[i], resolvedBg[j]) > 36)
                    continue;
                const float hi = std::max(1.f, lineHeights[i]), hj = std::max(1.f, lineHeights[j]);
                const bool sameTier = std::max(hi, hj) <= std::min(hi, hj) * 1.28f;
                const bool sameColumnParagraphs =
                    output[i].detectedLines.size() >= 2 && output[j].detectedLines.size() >= 2 &&
                    std::abs(int(output[i].sourceRect.left - output[j].sourceRect.left)) <= 28;
                if (!sameTier && !sameColumnParagraphs)
                    continue;
                const COLORREF cj = *textColors[j];
                const int lumJ = lum(cj);
                const bool neutralJ = chroma(cj) <= 28;
                const bool darkOnLightJ = lumJ < lum(resolvedBg[j]);
                bool compatible = false;
                if (neutralI && neutralJ && darkOnLightI == darkOnLightJ) {
                    const int maxLumDiff = sameColumnParagraphs ? 68 : 38;
                    compatible = std::abs(lumI - lumJ) <= maxLumDiff;
                } else if (!neutralI && !neutralJ) {
                    compatible = colorDist(ci, cj) <= 64;
                }
                if (compatible) {
                    rs.push_back(GetRValue(cj));
                    gs.push_back(GetGValue(cj));
                    bs.push_back(GetBValue(cj));
                }
            }
            if (rs.size() >= 2) {
                std::sort(rs.begin(), rs.end());
                std::sort(gs.begin(), gs.end());
                std::sort(bs.begin(), bs.end());
                // On light surfaces, anti-aliasing only biases dark strokes upward toward white; the
                // lower-third quantile recovers the true dark ink shared by the peer group.
                const size_t pick = (neutralI && darkOnLightI && bgLumI >= 180) ? rs.size() / 3 : rs.size() / 2;
                harmonized[i] = RGB(rs[pick], gs[pick], bs[pick]);
            }
        }
        for (size_t i = 0; i < output.size(); ++i) {
            if (harmonized[i].has_value() && halos[i].kind == TextHaloKind::None) {
                textColors[i] = harmonized[i];
                if (settings.matchTextColor)
                    output[i].sourceColor = harmonized[i];
            }
        }
        // Absorbed furigana strips (cover-only entries from uncoveredLines) sitting beside a haloed
        // vertical region inherit its halo profile so their white outlines erase completely.
        for (size_t i = 0; i < output.size(); ++i) {
            if (output[i].suppressed || !Valid(output[i].sourceRect) || halos[i].kind != TextHaloKind::None)
                continue;
            if (!segments[i].original.empty() || !segments[i].translated.empty())
                continue;
            const RECT ri = output[i].sourceRect;
            for (size_t j = 0; j < output.size(); ++j) {
                if (i == j || output[j].suppressed || !Valid(output[j].sourceRect) ||
                    !columns[j] || halos[j].kind == TextHaloKind::None)
                    continue;
                const RECT rj = output[j].sourceRect;
                const LONG hGap = std::max(ri.left - rj.right, rj.left - ri.right);
                const LONG vOv = std::min(ri.bottom, rj.bottom) - std::max(ri.top, rj.top);
                if (hGap <= 20 && vOv > 0) {
                    halos[i] = halos[j];
                    break;
                }
            }
        }
    }
    struct SegmentPrep {
        bool active{};
        bool column{};
        bool reflowedFromVertical{};
        bool rotatedSideways{};
        bool hasCore{};
        bool isProse{};
        bool isShortLabel{};
        bool wrapText{};
        size_t allowedRows{};
        float detectedHeight{};
        float preferred{};
        float width{};
        float height{};
        float pitchRatio{1.15f};
        std::wstring text;
        std::vector<RECT> strips;
        std::vector<LONG> stripTops;
        std::vector<LONG> stripBottoms;
        std::vector<std::wstring> glyphs;
    };
    std::vector<SegmentPrep> preps(output.size());
    std::unordered_map<uint64_t, std::vector<size_t>> precomputedIndex;
    if (precomputed && precomputed->width == image.width && precomputed->height == image.height) {
        precomputedIndex.reserve(precomputed->entries.size());
        for (size_t pi = 0; pi < precomputed->entries.size(); ++pi)
            precomputedIndex[CoverRectHash(precomputed->entries[pi].padded)].push_back(pi);
    }
    std::vector<CoverWorkItem> pendingCovers;
    std::vector<RECT> expandedVerticalBoxes;
    LONG contentLeft = image.width, contentRight = 0;
    for (size_t k = 0; k < output.size(); ++k) {
        if ((output[k].suppressed && !output[k].keepOriginal) || !Valid(output[k].sourceRect) || columns[k])
            continue;
        if (output[k].obb.valid() && std::abs(output[k].obb.angleDeg) > 4.f)
            continue;
        contentLeft = std::min(contentLeft, output[k].sourceRect.left);
        contentRight = std::max(contentRight, output[k].sourceRect.right);
    }
    const bool hasContentFrame =
        contentRight > contentLeft && (contentRight - contentLeft) >= std::max(120, image.width / 2);
    std::vector<bool> regionHasRowNeighbor(output.size(), false);
    for (size_t a = 0; a < output.size(); ++a) {
        if ((output[a].suppressed && !output[a].keepOriginal) || !Valid(output[a].sourceRect))
            continue;
        for (size_t b = a + 1; b < output.size(); ++b) {
            if ((output[b].suppressed && !output[b].keepOriginal) || !Valid(output[b].sourceRect))
                continue;
            if (output[b].sourceRect.top < output[a].sourceRect.bottom + 4 &&
                output[b].sourceRect.bottom > output[a].sourceRect.top - 4) {
                regionHasRowNeighbor[a] = true;
                regionHasRowNeighbor[b] = true;
            }
        }
    }
    auto hasHorizontalRuleBetween = [&](RECT a, RECT b) -> bool {
        const LONG topY = std::min(a.bottom, b.bottom);
        const LONG botY = std::max(a.top, b.top);
        const LONG x0 = std::max<LONG>(0, std::max(a.left, b.left));
        const LONG x1 = std::min<LONG>(image.width, std::min(a.right, b.right));
        if (botY - topY < 3 || x1 - x0 < 40)
            return false;
        const int span = int(x1 - x0);
        for (LONG y = std::max<LONG>(1, topY + 1); y < std::min<LONG>(image.height, botY); ++y) {
            int edges = 0;
            for (LONG x = x0; x < x1; ++x) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                const auto* pu = &image.bgra[(size_t(y - 1) * image.width + x) * 4];
                if (std::abs(int(p[2]) - int(pu[2])) + std::abs(int(p[1]) - int(pu[1])) +
                        std::abs(int(p[0]) - int(pu[0])) >=
                    28)
                    ++edges;
            }
            if (edges * 10 >= span * 7)
                return true;
        }
        return false;
    };
    auto isFlushEdgeMultiLine = [&](size_t idx, bool checkRight) -> bool {
        if (output[idx].detectedLines.size() < 2 || !Valid(output[idx].sourceRect))
            return false;
        const RECT box = output[idx].sourceRect;
        const float boxW = float(Width(box));
        if (boxW <= 0.f)
            return false;
        for (const auto& ln : output[idx].detectedLines) {
            if (float(Width(ln)) > boxW * .86f)
                continue;
            const LONG lGap = ln.left - box.left;
            const LONG rGap = box.right - ln.right;
            if (!checkRight && lGap <= 6 && rGap >= 16)
                return true;
            if (checkRight && rGap <= 6 && lGap >= 16)
                return true;
        }
        return false;
    };
    for (size_t i = 0; i < output.size(); ++i) {
        auto& item = output[i];
        const auto& segment = segments[i];
        const RECT source = item.sourceRect;
        if (!Valid(source) || segment.untranslated || item.suppressed) {
            item.suppressed = true;
            continue;
        }
        // A cover-only row exists to remove remaining source text, so a neighbouring translated row
        // keeps its guard against erasing it a second time while the cover proceeds.
        const bool coverOnly = segment.translated.empty() && segment.original.empty();
        if (!coverOnly) {
            // Ambiguous source geometry must not erase a neighboring passage. Full reading retains its text.
            // A fragment that sits inside a complete passage yields to it instead of disabling both: one
            // stray strip must not cost the balloon its translation.
            const long long own = static_cast<long long>(Width(source)) * Height(source);
            for (size_t j = 0; j < output.size(); ++j) {
                if (!segment.sourcePixels || i == j)
                    continue;
                if (!Conflicts(source, output[j].sourceRect))
                    continue;
                const long long other = static_cast<long long>(Width(output[j].sourceRect)) *
                                        Height(output[j].sourceRect);
                // A smaller fragment that already stepped aside does not disable the passage that
                // displaced it; equal passages still both stand down, because neither owns the pixels.
                // Likewise, a much larger keepOriginal decorative headline does not suppress a small
                // translated subtitle tucked inside its bounding box.
                if (output[j].suppressed && other < own)
                    continue;
                if (output[j].keepOriginal && !item.keepOriginal && other >= own * 3)
                    continue;
                if (other >= own)
                    item.suppressed = true;
            }
        }
        auto bg = AnalyzeBackground(image, source);
        const float detectedHeight = lineHeights[i];
        const bool hasSurface = surfaceColors[i].has_value();
        // The replacement has to read as native content: fill the source surface with the sampled artwork
        // colour and keep the original glyph colour for the translation.
        item.background = hasSurface ? surfaceColors[i].value_or(bg.color) : bg.color;
        const bool tiltedObb = item.obb.valid() && std::abs(item.obb.angleDeg) > 4.f;
        const int pad = columns[i] ? 0 : (tiltedObb ? 1 : std::max(1, int(std::ceil(2.0 * scale))));
        const int margin = columns[i] ? 0
                                      : (tiltedObb ? 1
                                                   : (detectedHeight > 0
                                                          ? pad + std::clamp(int(std::ceil(detectedHeight * .18f)), 2, 7)
                                                          : pad));
        int symExpand = pad;
        auto hasProsePunctuation = [](std::wstring_view sv) -> bool {
            constexpr std::wstring_view kProsePunct =
                L"。，、；：？！“”‘’「」『』【】（）()[].,;:?!\"؟؛،।॥";
            auto isDigit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
            for (size_t idx = 0; idx < sv.size(); ++idx) {
                const wchar_t ch = sv[idx];
                if (kProsePunct.find(ch) == std::wstring_view::npos)
                    continue;
                // Numeric decimal or thousands separators (e.g. "14.2 ms", "+6.2%", "Build 3.4", "98,4%")
                // are part of scalar tokens rather than sentence prose punctuation.
                if ((ch == L'.' || ch == L',') && idx > 0 && idx + 1 < sv.size() &&
                    isDigit(sv[idx - 1]) && isDigit(sv[idx + 1]))
                    continue;
                return true;
            }
            return false;
        };
        bool hasSameRowNeighbor = false;
        bool buttonCentered = false;
        bool isHorizontalGradient = false;
        if (Width(source) >= 64 && Height(source) >= 8) {
            const int probeW = std::clamp(Width(source) / 5, 12, 48);
            const COLORREF lBg = AnalyzeBackground(image, {source.left, source.top, source.left + probeW, source.bottom}).color;
            const COLORREF rBg = AnalyzeBackground(image, {source.right - probeW, source.top, source.right, source.bottom}).color;
            const int gDiff = std::abs(int(GetRValue(lBg)) - int(GetRValue(rBg))) +
                              std::abs(int(GetGValue(lBg)) - int(GetGValue(rBg))) +
                              std::abs(int(GetBValue(lBg)) - int(GetBValue(rBg)));
            isHorizontalGradient = gDiff >= 20;
        }
        auto hasSharpVerticalStep = [&](int sx, int dir, LONG y0, LONG y1) -> bool {
            const int nx = sx + dir;
            if (sx < 0 || sx >= image.width || nx < 0 || nx >= image.width || y1 - y0 < 8)
                return false;
            int hits = 0, total = 0;
            const int step = std::max(1, int((y1 - y0) / 24));
            for (LONG y = y0; y < y1; y += step) {
                const auto* p = &image.bgra[(size_t(y) * image.width + sx) * 4];
                const auto* q = &image.bgra[(size_t(y) * image.width + nx) * 4];
                const int d = std::abs(int(p[2]) - int(q[2])) + std::abs(int(p[1]) - int(q[1])) +
                              std::abs(int(p[0]) - int(q[0]));
                if (d >= 26)
                    ++hits;
                ++total;
            }
            return total > 0 && hits * 10 >= total * 6;
        };
        if (!columns[i] && !coverOnly) {
            const std::wstring wTrans = Wide(segment.translated);
            const std::wstring wOrig = Wide(segment.original);
            const bool hasProsePunct = hasProsePunctuation(wTrans) || hasProsePunctuation(wOrig);
            const bool isShortLabel = !hasProsePunct && !wTrans.empty() && wTrans.size() <= 14 &&
                                      wOrig.size() <= 32;
            const bool hasNumericCore = std::any_of(wOrig.begin(), wOrig.end(), [](wchar_t c) {
                return c >= L'0' && c <= L'9';
            });
            const bool flushLeftI = isFlushEdgeMultiLine(i, false);
            const bool flushRightI = isFlushEdgeMultiLine(i, true);
            bool hasLeftAlignedPeer = false;
            bool hasRightAlignedPeer = false;
            bool centerAlignedHeadingPair = false;
            hasSameRowNeighbor = regionHasRowNeighbor[i];
            for (size_t j = 0; j < output.size(); ++j) {
                if (i == j || (output[j].suppressed && !output[j].keepOriginal) || !Valid(output[j].sourceRect))
                    continue;
                const RECT other = output[j].sourceRect;
                const int vGap = other.top >= source.bottom
                                     ? int(other.top - source.bottom)
                                     : (source.top >= other.bottom ? int(source.top - other.bottom) : 0);
                bool sameSurface = true;
                if (surfaceColors[i].has_value() && surfaceColors[j].has_value()) {
                    const COLORREF ca = *surfaceColors[i], cb = *surfaceColors[j];
                    const int cDiff = std::abs(int(GetRValue(ca)) - int(GetRValue(cb))) +
                                      std::abs(int(GetGValue(ca)) - int(GetGValue(cb))) +
                                      std::abs(int(GetBValue(ca)) - int(GetBValue(cb)));
                    sameSurface = cDiff <= 45;
                }
                const int maxPairW = std::max(Width(source), Width(other));
                const int pairCenterDiff =
                    std::abs(int((source.left + source.right) - (other.left + other.right))) / 2;
                const bool mutuallyCenteredPeer =
                    pairCenterDiff <= std::max(6, int(maxPairW * .022f));
                // Do not treat a mutually centered peer or an off-column table/multi-column element
                // as evidence of left/right alignment for a full-row heading. Likewise, a flush-left
                // multi-line paragraph has a ragged wrap boundary on the right (not a right-alignment
                // anchor), and symmetrically a flush-right multi-line paragraph has a ragged left edge.
                const bool unrelatedColumnBelow = !hasSameRowNeighbor && regionHasRowNeighbor[j];
                const bool flushLeftJ = isFlushEdgeMultiLine(j, false);
                const bool flushRightJ = isFlushEdgeMultiLine(j, true);
                if (sameSurface && !mutuallyCenteredPeer && !unrelatedColumnBelow &&
                    vGap <= std::max(160, int(detectedHeight * 7.f))) {
                    const int edgeTol = std::min(12, std::max(6, int(detectedHeight * .45f)));
                    if (!(flushRightJ && !flushLeftJ) &&
                        std::abs(int(source.left - other.left)) <= edgeTol)
                        hasLeftAlignedPeer = true;
                    if (!(flushLeftJ && !flushRightJ) &&
                        std::abs(int(source.right - other.right)) <= edgeTol)
                        hasRightAlignedPeer = true;
                }
                const bool startsLowercaseAscii = !wOrig.empty() && wOrig[0] >= L'a' && wOrig[0] <= L'z';
                const bool headingHeightJump =
                    (coreHeights[i] > 0.f && coreHeights[j] > 0.f)
                        ? (coreHeights[i] >= coreHeights[j] * 1.30f)
                        : (lineHeights[j] > 0.f && detectedHeight >= lineHeights[j] * 1.45f);
                // Prominent numeric KPI metric inside a card (smaller card header above or smaller
                // baseline caption directly beside it) keeps bold weight matching adjacent keepOriginal KPIs.
                if (!output[j].suppressed && item.detectedLines.size() == 1 && !hasProsePunct && hasNumericCore &&
                    wOrig.size() <= 16 && detectedHeight >= 15.f && lineHeights[j] > 0.f &&
                    detectedHeight >= lineHeights[j] * 1.40f) {
                    const bool smallHeaderAbove =
                        other.bottom <= source.top + 2 && vGap <= std::max(32, int(detectedHeight * 1.8f)) &&
                        other.right > source.left && other.left < source.right;
                    const bool smallCaptionBeside =
                        other.left >= source.right - 2 && other.left - source.right <= 24 &&
                        other.top >= source.top && other.bottom <= source.bottom + 8;
                    if (smallHeaderAbove || smallCaptionBeside)
                        item.bold = true;
                }
                if (other.right <= source.left || other.left >= source.right)
                    continue;
                if (!output[j].suppressed && item.detectedLines.size() <= 2 && !hasProsePunct && !startsLowercaseAscii &&
                    wOrig.size() <= 100 &&
                    (detectedHeight >= 20.f ||
                     (detectedHeight >= 15.f &&
                      (output[j].detectedLines.size() >= 2 || Width(other) >= Width(source) * 1.4f))) &&
                    other.top >= source.bottom - 2 && vGap <= std::max(44, int(detectedHeight * 2.0f)) &&
                    headingHeightJump) {
                    item.bold = true;
                }
                // Stacked centered display titles, subtitles, author blocks, and mastheads share a
                // vertical center axis on the same surface with symmetric margins on both left and right.
                // Never pair multi-column table/card headers or elements separated by a border/surface step.
                const float pairH = std::max(detectedHeight, lineHeights[j]);
                if (!hasSameRowNeighbor && !regionHasRowNeighbor[j] && sameSurface &&
                    !flushLeftI && !flushRightI && item.detectedLines.size() <= 2 &&
                    output[j].detectedLines.size() <= 2 &&
                    !isFlushEdgeMultiLine(j, false) && !isFlushEdgeMultiLine(j, true) &&
                    vGap <= std::max(48, int(pairH * 2.6f)) &&
                    !hasHorizontalRuleBetween(source, other)) {
                    const int leftShift = std::abs(int(source.left - other.left));
                    const int rightShift = std::abs(int(source.right - other.right));
                    const int widthDiff = std::abs(int(Width(source) - Width(other)));
                    if (pairCenterDiff <= std::max(5, int(maxPairW * .018f)) &&
                        widthDiff >= std::max(20, int(detectedHeight * 1.2f)) &&
                        leftShift >= 10 && rightShift >= 10 &&
                        std::abs(leftShift - rightShift) <= std::max(6, int(detectedHeight * .30f))) {
                        centerAlignedHeadingPair = true;
                    }
                }
            }
            // Multi-line centered titles, notices, and pull quotes center every line along one axis
            // with symmetric left and right insets on shorter wrapped lines (independent of length).
            bool multiLineCentered = false;
            if (item.detectedLines.size() >= 2 && !flushLeftI && !flushRightI) {
                const float boxCenter = .5f * float(source.left + source.right);
                const float boxW = float(Width(source));
                int narrowCentered = 0;
                bool allCentered = boxW > 0.f;
                for (const auto& line : item.detectedLines) {
                    const float lineCenter = .5f * float(line.left + line.right);
                    if (std::abs(lineCenter - boxCenter) > std::max(5.f, boxW * .045f)) {
                        allCentered = false;
                        break;
                    }
                    if (float(Width(line)) <= boxW * .90f) {
                        const float leftGap = float(line.left - source.left);
                        const float rightGap = float(source.right - line.right);
                        if (leftGap >= std::max(10.f, detectedHeight * .75f) &&
                            rightGap >= std::max(10.f, detectedHeight * .75f) &&
                            std::abs(leftGap - rightGap) <= std::max(6.f, detectedHeight * .30f))
                            ++narrowCentered;
                        else {
                            allCentered = false;
                            break;
                        }
                    }
                }
                multiLineCentered = allCentered && narrowCentered >= 1;
            }
            if (isShortLabel && item.detectedLines.size() <= 1 && wTrans.size() <= 10) {
                const int y0 = std::clamp(int(source.top + Height(source) / 4), 0, image.height - 1);
                const int y1 = std::clamp(int(source.bottom - Height(source) / 4), y0 + 1, image.height);
                const int maxScan = std::max(24, int(Width(source) * 2));
                auto columnDiff = [&](int sx) -> int {
                    if (sx < 0 || sx >= image.width)
                        return -1;
                    for (size_t j = 0; j < output.size(); ++j) {
                        if (j == i || output[j].suppressed || !Valid(output[j].sourceRect))
                            continue;
                        const RECT o = output[j].sourceRect;
                        if (sx >= o.left && sx < o.right && o.bottom > source.top && o.top < source.bottom)
                            return -1;
                    }
                    int diffSum = 0, samples = 0;
                    const int stepY = std::max(1, (y1 - y0) / 6);
                    for (int sy = y0; sy < y1; sy += stepY) {
                        const auto* p = &image.bgra[(size_t(sy) * image.width + sx) * 4];
                        diffSum += std::abs(int(p[2]) - GetRValue(item.background)) +
                                   std::abs(int(p[1]) - GetGValue(item.background)) +
                                   std::abs(int(p[0]) - GetBValue(item.background));
                        ++samples;
                    }
                    return samples > 0 ? (diffSum / samples) : -1;
                };
                auto isTruePillEdge = [&](int edgeX, int dir) -> bool {
                    if (edgeX < 1 || edgeX >= image.width - 1)
                        return false;
                    const int d0 = columnDiff(edgeX);
                    const int d1 = columnDiff(std::clamp(edgeX + dir, 0, image.width - 1));
                    if (std::max(d0, d1) < 30)
                        return false;
                    // Distinguish an enclosing pill border / exterior surface from an internal icon:
                    // an icon sits on the same pill backdrop above and below the glyph band, whereas a
                    // pill edge either changes backdrop outside or continues into the pill's top/bottom rim.
                    const int outX = std::clamp(edgeX + dir * 3, 0, image.width - 1);
                    const int outD = columnDiff(outX);
                    if (outD >= 26)
                        return true;
                    const int aboveY = std::max(0, int(source.top) - 2);
                    const int belowY = std::min(image.height - 1, int(source.bottom) + 1);
                    const auto* pa = &image.bgra[(size_t(aboveY) * image.width + edgeX) * 4];
                    const auto* pb = &image.bgra[(size_t(belowY) * image.width + edgeX) * 4];
                    const int da = std::abs(int(pa[2]) - GetRValue(item.background)) +
                                   std::abs(int(pa[1]) - GetGValue(item.background)) +
                                   std::abs(int(pa[0]) - GetBValue(item.background));
                    const int db = std::abs(int(pb[2]) - GetRValue(item.background)) +
                                   std::abs(int(pb[1]) - GetGValue(item.background)) +
                                   std::abs(int(pb[0]) - GetBValue(item.background));
                    return da >= 24 && db >= 24;
                };
                int leftClear = 0;
                while (leftClear < maxScan) {
                    const int d = columnDiff(int(source.left) - 2 - leftClear);
                    if (d < 0 || d > 22)
                        break;
                    ++leftClear;
                }
                const int leftEdgeX = int(source.left) - 2 - leftClear;
                const bool leftHitBorder = leftClear < maxScan && isTruePillEdge(leftEdgeX, -1);
                int rightClear = 0;
                while (rightClear < maxScan) {
                    const int d = columnDiff(int(source.right) + 1 + rightClear);
                    if (d < 0 || d > 22)
                        break;
                    ++rightClear;
                }
                const int rightEdgeX = int(source.right) + 1 + rightClear;
                const bool rightHitBorder = rightClear < maxScan && isTruePillEdge(rightEdgeX, 1);
                if (leftHitBorder && rightHitBorder && leftClear >= 4 && rightClear >= 4 &&
                    std::abs(leftClear - rightClear) <= std::max(4, int(.18f * float(leftClear + rightClear)))) {
                    buttonCentered = true;
                    symExpand = std::max(pad, std::min({leftClear - 2, rightClear - 2, int(kOverhangAllowance * .5f)}));
                }
            }
            // Standalone single-line centered large titles (e.g. cover titles, section dividers, or
            // single-line headings centered inside a gradient banner or page content frame) without
            // same-row neighbors or left/right-aligned peers.
            bool standaloneCenteredTitle = false;
            if (!buttonCentered && !multiLineCentered && item.detectedLines.size() == 1 &&
                !hasSameRowNeighbor && !hasLeftAlignedPeer && !hasRightAlignedPeer &&
                detectedHeight >= 10.f) {
                const LONG yScan0 = std::clamp<LONG>(source.top + Height(source) / 5, 0, image.height - 1);
                const LONG yScan1 = std::clamp<LONG>(source.bottom - Height(source) / 5, yScan0 + 1, image.height);
                int leftClear = 0;
                bool leftHitEdge = false;
                for (int sx = int(source.left) - 2; sx >= 1; --sx) {
                    if (hasSharpVerticalStep(sx, -1, yScan0, yScan1)) {
                        leftHitEdge = true;
                        break;
                    }
                    ++leftClear;
                }
                int rightClear = 0;
                bool rightHitEdge = false;
                for (int sx = int(source.right) + 1; sx < image.width - 1; ++sx) {
                    if (hasSharpVerticalStep(sx, 1, yScan0, yScan1)) {
                        rightHitEdge = true;
                        break;
                    }
                    ++rightClear;
                }
                const int minContainerClear = std::max(24, int(detectedHeight * 1.1f));
                if (leftHitEdge && rightHitEdge && leftClear >= minContainerClear &&
                    rightClear >= minContainerClear &&
                    std::abs(leftClear - rightClear) <= std::max(10, int(.14f * float(leftClear + rightClear)))) {
                    standaloneCenteredTitle = true;
                }
                if (!standaloneCenteredTitle) {
                    const float srcCenter = .5f * float(source.left + source.right);
                    const LONG minFrameInset = std::max<LONG>(28, LONG(detectedHeight * 1.3f));
                    auto centeredInFrame = [&](LONG fL, LONG fR) {
                        if (fR - fL <= Width(source) + minFrameInset * 2)
                            return false;
                        const LONG inL = source.left - fL;
                        const LONG inR = fR - source.right;
                        const float fCenter = .5f * float(fL + fR);
                        return inL >= minFrameInset && inR >= minFrameInset &&
                               std::abs(srcCenter - fCenter) <= std::max(8.f, float(fR - fL) * .025f);
                    };
                    if (hasContentFrame ? centeredInFrame(contentLeft, contentRight)
                                        : centeredInFrame(0L, LONG(image.width))) {
                        standaloneCenteredTitle = true;
                    }
                }
            }
            item.centerAligned =
                buttonCentered || multiLineCentered ||
                (!hasLeftAlignedPeer && !hasRightAlignedPeer && centerAlignedHeadingPair) ||
                standaloneCenteredTitle;
            // For centered display titles whose translation may exceed the source width (e.g. concise
            // CJK centered headlines translated into English), expand symmetrically into verified clear
            // horizontal room without crossing container edges or neighboring text regions.
            if (item.centerAligned && !buttonCentered && !hasSameRowNeighbor && detectedHeight >= 13.f) {
                const LONG yScan0 = std::clamp<LONG>(source.top + Height(source) / 5, 0, image.height - 1);
                const LONG yScan1 = std::clamp<LONG>(source.bottom - Height(source) / 5, yScan0 + 1, image.height);
                const LONG leftBound = hasContentFrame ? std::min(source.left, std::max(16L, contentLeft)) : 16L;
                const LONG rightBound =
                    hasContentFrame ? std::max(source.right, std::min<LONG>(image.width - 16, contentRight))
                                    : LONG(image.width - 16);
                int availL = 0;
                for (int sx = int(source.left) - 2; sx > int(leftBound); --sx) {
                    if (hasSharpVerticalStep(sx, -1, yScan0, yScan1))
                        break;
                    ++availL;
                }
                int availR = 0;
                for (int sx = int(source.right) + 1; sx < int(rightBound); ++sx) {
                    if (hasSharpVerticalStep(sx, 1, yScan0, yScan1))
                        break;
                    ++availR;
                }
                const int symRoom = std::max(0, std::min(availL, availR) - 8);
                if (symRoom > symExpand)
                    symExpand = symRoom;
            }
        }
        RECT area{std::max(0L, source.left - symExpand), std::max(0L, source.top - margin),
                  std::min<LONG>(image.width, source.right + symExpand),
                  std::min<LONG>(image.height, source.bottom + margin)};
        // Share only the whitespace between source regions. The region's origin never migrates to another
        // paragraph.
        for (auto other : protectedRegions) {
            if (!Valid(other) || EqualRect(&other, &source))
                continue;
            if (Conflicts(source, other)) {
                // Same precedence as above: a complete passage keeps its translation, and only the
                // smaller fragment steps aside.
                const long long own = static_cast<long long>(Width(source)) * Height(source);
                const long long rival =
                    static_cast<long long>(Width(other)) * Height(other);
                bool rivalIsGiantKeepOrig = false;
                if (rival >= own * 3) {
                    for (size_t k = 0; k < output.size(); ++k) {
                        if (output[k].keepOriginal && EqualRect(&output[k].sourceRect, &other)) {
                            rivalIsGiantKeepOrig = true;
                            break;
                        }
                    }
                }
                if (segment.sourcePixels && rival >= own && !rivalIsGiantKeepOrig)
                    item.suppressed = true;
                continue;
            }
            if (segment.sourcePixels) {
                const LONG ovX = std::min(source.right, other.right) - std::max(source.left, other.left);
                const LONG ovY = std::min(source.bottom, other.bottom) - std::max(source.top, other.top);
                if (other.left < area.right && other.right > area.left) {
                    if (other.bottom <= source.top + 4 && other.top < source.top)
                        area.top = std::max(area.top, std::min(source.bottom - 1, (source.top + other.bottom + 1) / 2));
                    else if (ovX > 0 && ovY > 4 && ovY <= ovX && other.top < source.top &&
                             other.bottom < source.bottom)
                        area.top = std::max(area.top, source.top);
                    if (other.top >= source.bottom - 4 && other.bottom > source.bottom)
                        area.bottom = std::min(area.bottom, std::max(source.top + 1, (source.bottom + other.top) / 2));
                    else if (ovX > 0 && ovY > 4 && ovY <= ovX && other.bottom > source.bottom &&
                             other.top > source.top)
                        area.bottom = std::min(area.bottom, source.bottom);
                }
                if (other.top < area.bottom && other.bottom > area.top) {
                    if (other.right <= source.left + 8 && other.left < source.left)
                        area.left = std::max(area.left, std::min(source.right - 1, (source.left + other.right + 1) / 2));
                    else if (ovY > 0 && ovX > 8 && ovX < ovY && other.left < source.left &&
                             other.right < source.right)
                        area.left = std::max(area.left, source.left);
                    if (other.left >= source.right - 8 && other.right > source.right)
                        area.right = std::min(area.right, std::max(source.left + 1, (source.right + other.left) / 2));
                    else if (ovY > 0 && ovX > 8 && ovX < ovY && other.right > source.right &&
                             other.left > source.left)
                        area.right = std::min(area.right, source.right);
                }
            }
        }
        // Do not let padding expand across table borders or cell dividers, and bound right-hand
        // overhang against adjacent columns or borders.
        const auto isHBorderRow = [&](LONG y, LONG x0, LONG x1) -> bool {
            if (y < 0 || y >= image.height || x1 - x0 < 20)
                return false;
            const int br = GetRValue(item.background), bg = GetGValue(item.background),
                      bb = GetBValue(item.background);
            int hits = 0, total = 0;
            const int step = std::max(1, int((x1 - x0) / 80));
            for (LONG x = x0; x < x1; x += step) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 48)
                    ++hits;
                ++total;
            }
            return total > 0 && hits * 10 >= total * 7;
        };
        const auto isVBorderCol = [&](LONG x, LONG y0, LONG y1) -> bool {
            if (x < 0 || x >= image.width || y1 - y0 < 10)
                return false;
            const int br = GetRValue(item.background), bg = GetGValue(item.background),
                      bb = GetBValue(item.background);
            int hits = 0, total = 0;
            const int step = std::max(1, int((y1 - y0) / 40));
            for (LONG y = y0; y < y1; y += step) {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                if (std::abs(int(p[2]) - br) + std::abs(int(p[1]) - bg) + std::abs(int(p[0]) - bb) >= 48)
                    ++hits;
                ++total;
            }
            return total > 0 && hits * 10 >= total * 7;
        };
        const auto isContinuousVTableRule = [&](LONG x) -> bool {
            if (x < 0 || x >= image.width)
                return false;
            const LONG y0 = std::max<LONG>(0, source.top);
            const LONG y1 = std::min<LONG>(image.height, source.bottom);
            if (y1 - y0 < 6)
                return false;
            const int bgR = GetRValue(item.background), bgG = GetGValue(item.background),
                      bgB = GetBValue(item.background);
            auto isHit = [&](LONG y) -> bool {
                const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                return std::abs(int(p[2]) - bgR) + std::abs(int(p[1]) - bgG) + std::abs(int(p[0]) - bgB) >= 48;
            };
            int inHits = 0, inTotal = 0;
            const int step = std::max(1, int((y1 - y0) / 40));
            for (LONG y = y0; y < y1; y += step) {
                if (isHit(y))
                    ++inHits;
                ++inTotal;
            }
            if (inTotal <= 0 || inHits * 4 < inTotal * 3)
                return false;
            const LONG extTop = std::max<LONG>(0, y0 - 4);
            int aboveHits = 0;
            for (LONG y = extTop; y < y0; ++y)
                if (isHit(y))
                    ++aboveHits;
            const LONG extBot = std::min<LONG>(image.height, y1 + 4);
            int belowHits = 0;
            for (LONG y = y1; y < extBot; ++y)
                if (isHit(y))
                    ++belowHits;
            return aboveHits >= 3 || belowHits >= 3;
        };
        if (!coverOnly) {
            for (LONG y = source.top - 1; y >= area.top; --y)
                if (isHBorderRow(y, source.left, source.right)) {
                    area.top = std::min(source.top, y + 1);
                    break;
                }
            for (LONG y = source.bottom; y < area.bottom; ++y)
                if (isHBorderRow(y, source.left, source.right)) {
                    area.bottom = std::max(source.bottom, y);
                    break;
                }
            for (LONG x = source.left - 1; x >= area.left; --x) {
                const bool hit = isHorizontalGradient
                                     ? hasSharpVerticalStep(int(x), -1, source.top, source.bottom)
                                     : isVBorderCol(x, source.top, source.bottom);
                if (hit) {
                    area.left = std::min(source.left, x + 1);
                    break;
                }
            }
            for (LONG x = source.right; x < area.right; ++x) {
                const bool hit = isHorizontalGradient
                                     ? hasSharpVerticalStep(int(x), 1, source.top, source.bottom)
                                     : isVBorderCol(x, source.top, source.bottom);
                if (hit) {
                    area.right = std::max(source.right, x);
                    break;
                }
            }
        }
        if (item.centerAligned) {
            const LONG leftMargin = source.left - area.left;
            const LONG rightMargin = area.right - source.right;
            const LONG symMargin = std::max(0L, std::min(leftMargin, rightMargin));
            area.left = source.left - symMargin;
            area.right = source.right + symMargin;
        }
        float maxOverhang = kOverhangAllowance;
        const bool translatedRtl = !coverOnly && HasRtlScript(Wide(segment.translated));
        if (!coverOnly && segment.sourcePixels) {
            if (translatedRtl && !item.centerAligned) {
                for (const auto& other : protectedRegions) {
                    if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                        continue;
                    if (other.top < area.bottom && other.bottom > area.top &&
                        other.right <= source.left + 8 && other.left < source.left)
                        maxOverhang = std::min(maxOverhang, float(std::max(0L, area.left - other.right)));
                }
                const LONG scanStart = std::max<LONG>(0, area.left - LONG(kOverhangAllowance));
                const LONG scanFrom =
                    std::max<LONG>(area.left - 1, std::min<LONG>(source.right - 4, source.left + 4));
                for (LONG x = scanFrom; x >= scanStart; --x) {
                    if (x >= area.left) {
                        if (isContinuousVTableRule(x)) {
                            maxOverhang = 0.f;
                            break;
                        }
                    } else if (isVBorderCol(x, source.top, source.bottom)) {
                        maxOverhang = std::min(maxOverhang, float(std::max(0L, area.left - (x + 1))));
                        break;
                    }
                }
            } else {
                for (const auto& other : protectedRegions) {
                    if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                        continue;
                    if (other.top < area.bottom && other.bottom > area.top &&
                        other.left >= source.right - 8 && other.right > source.right)
                        maxOverhang = std::min(maxOverhang, float(std::max(0L, other.left - area.right)));
                }
                const LONG scanEnd = std::min<LONG>(image.width, area.right + LONG(kOverhangAllowance));
                const LONG scanFrom =
                    std::min<LONG>(area.right, std::max<LONG>(source.left + 4, source.right - 4));
                for (LONG x = scanFrom; x < scanEnd; ++x) {
                    if (x < area.right) {
                        if (isContinuousVTableRule(x)) {
                            maxOverhang = 0.f;
                            break;
                        }
                    } else if (isVBorderCol(x, source.top, source.bottom)) {
                        maxOverhang = std::min(maxOverhang, float(std::max(0L, x - area.right)));
                        break;
                    }
                }
            }
        }
        if (tiltedObb && !columns[i]) {
            maxOverhang = std::min(maxOverhang, 12.f);
            if (item.detectedLines.size() <= 1)
                item.centerAligned = true;
        }
        if (item.centerAligned) {
            maxOverhang = std::min(
                maxOverhang,
                2.f * float(std::max(0L, std::min<LONG>(area.left, LONG(image.width) - area.right))));
        } else if (translatedRtl) {
            maxOverhang = std::min(maxOverhang, float(std::max(0L, area.left)));
        } else {
            maxOverhang = std::min(maxOverhang, float(std::max(0L, LONG(image.width) - area.right)));
        }
        item.maxOverhang = maxOverhang;
        item.rect = area;
        item.padding = tiltedObb ? 0.f
                                 : float(std::max(0, std::min(pad, (std::min(Width(area), Height(area)) - 1) / 2)));
        {
            // Repair the whole translated box at pixel level: every pixel keeps the captured artwork, and
            // only the glyph strokes are replaced with the local backdrop. Nothing is pasted on top, so the
            // replacement reads as native scenery and no border, veil or blurred band ever appears.
            const int grow = std::max(columns[i] ? 2 : 4,
                                      int(std::ceil((detectedHeight > 0 ? detectedHeight : 12.f) * .12f)));
            const auto addCoverBlock = [&](RECT rawBox, int boxGrow) {
                const RECT padded = ComputePaddedCoverRect(rawBox, boxGrow, source, segment.sourcePixels.has_value(),
                                                           image, protectedRegions);
                if (!Valid(padded))
                    return;
                COLORREF localSurface =
                    (!columns[i] && item.detectedLines.size() >= 2)
                        ? InspectTextPixels(image, rawBox).background.value_or(AnalyzeBackground(image, padded).color)
                        : item.background;
                // Guard against a dense bold row inverting its background sample onto the glyph color.
                if (textColors[i].has_value()) {
                    const COLORREF gc = *textColors[i];
                    const int dGlyph = std::abs(int(GetRValue(localSurface)) - int(GetRValue(gc))) +
                                       std::abs(int(GetGValue(localSurface)) - int(GetGValue(gc))) +
                                       std::abs(int(GetBValue(localSurface)) - int(GetBValue(gc)));
                    if (dGlyph < 55) {
                        const COLORREF extBg = AnalyzeBackground(image, padded).color;
                        const int dExt = std::abs(int(GetRValue(extBg)) - int(GetRValue(gc))) +
                                         std::abs(int(GetGValue(extBg)) - int(GetGValue(gc))) +
                                         std::abs(int(GetBValue(extBg)) - int(GetBValue(gc)));
                        localSurface = dExt >= 55 ? extBg : item.background;
                    }
                }
                EraseRow block{padded, localSurface, localSurface, localSurface, localSurface, false, padded};
                if (!precomputedIndex.empty()) {
                    if (auto it = precomputedIndex.find(CoverRectHash(padded)); it != precomputedIndex.end()) {
                        const bool hasGlyph = textColors[i].has_value();
                        const COLORREF glyph = textColors[i].value_or(RGB(0, 0, 0));
                        for (size_t pi : it->second) {
                            const auto& e = precomputed->entries[pi];
                            if (EqualRect(&e.padded, &padded) && EqualRect(&e.source, &source) &&
                                e.surfaceRef == localSurface && e.hasGlyphColor == hasGlyph &&
                                (!hasGlyph || e.glyphColor == glyph) && e.isColumn == columns[i] &&
                                e.tiltedObb == tiltedObb && e.haloKind == halos[i].kind && e.grow == grow &&
                                e.lineCount == item.detectedLines.size()) {
                                block.cover = e.cover;
                                break;
                            }
                        }
                    }
                }
                if (!block.cover.empty()) {
                    item.eraseLines.push_back(std::move(block));
                } else {
                    const size_t eraseIdx = item.eraseLines.size();
                    item.eraseLines.push_back(std::move(block));
                    pendingCovers.push_back({i, eraseIdx, padded, source, localSurface, &item.detectedLines,
                                             item.obb, tiltedObb, columns[i], halos[i], grow, detectedHeight,
                                             textColors[i], {}});
                }
            };
            if (!tiltedObb && halos[i].kind != TextHaloKind::None) {
                const int haloPad = std::clamp(int(std::ceil(halos[i].haloRadius)) + 6, 8, 16);
                RECT haloSource = source;
                if (columns[i])
                    haloSource.right = std::min<LONG>(
                        image.width, source.right + std::clamp(int(detectedHeight * .45f), 10, 16));
                addCoverBlock(haloSource, haloPad);
            } else if (!tiltedObb && !item.detectedLines.empty()) {
                const int surfLumCov =
                    (GetRValue(item.background) * 30 + GetGValue(item.background) * 59 +
                     GetBValue(item.background) * 11) /
                    100;
                const int glyphLumCov = textColors[i].has_value()
                                            ? (GetRValue(*textColors[i]) * 30 + GetGValue(*textColors[i]) * 59 +
                                               GetBValue(*textColors[i]) * 11) /
                                                  100
                                            : 0;
                const int lineGrow =
                    columns[i] ? ((surfLumCov < 95 && glyphLumCov >= 190) ? 7 : 2) : std::min(4, grow);
                for (const RECT& line : item.detectedLines) {
                    if (!Valid(line))
                        continue;
                    RECT coverTarget = line;
                    // For vertical manga columns inside a uniform speech bubble, gently reach right
                    // to absorb narrow attached furigana (ruby) without crossing any bubble wall.
                    if (columns[i] && !coverOnly && surfaceColors[i].has_value() &&
                        !halos[i].complexBackground && Width(line) >= 12) {
                        const COLORREF sbg = *surfaceColors[i];
                        const int sbr = GetRValue(sbg), sbgG = GetGValue(sbg), sbb = GetBValue(sbg);
                        const int maxRuby = std::clamp(int(Width(line) * 2 / 3), 6, 18);
                        LONG extraRight = 0;
                        for (int dx = 0; dx < maxRuby; ++dx) {
                            const LONG sx = line.right + dx;
                            if (sx >= image.width)
                                break;
                            bool hitsNeighbor = false;
                            for (const RECT& other : item.detectedLines) {
                                if (!EqualRect(&other, &line) && sx >= other.left - 1 &&
                                    sx < other.right && line.top < other.bottom && line.bottom > other.top) {
                                    hitsNeighbor = true;
                                    break;
                                }
                            }
                            if (!hitsNeighbor && segment.sourcePixels) {
                                for (const RECT& other : protectedRegions) {
                                    if (!EqualRect(&other, &source) && !Conflicts(source, other) &&
                                        sx >= other.left - 1 && sx < other.right &&
                                        line.top < other.bottom && line.bottom > other.top) {
                                        hitsNeighbor = true;
                                        break;
                                    }
                                }
                            }
                            if (hitsNeighbor)
                                break;
                            int clean = 0, total = 0;
                            for (LONG y = std::max(0L, line.top); y < std::min<LONG>(image.height, line.bottom); ++y) {
                                const auto* p = &image.bgra[(size_t(y) * image.width + sx) * 4];
                                if (std::abs(int(p[2]) - sbr) + std::abs(int(p[1]) - sbgG) +
                                        std::abs(int(p[0]) - sbb) <
                                    48)
                                    ++clean;
                                ++total;
                            }
                            if (total > 0 && clean * 100 < total * 35)
                                break;
                            extraRight = dx + 1;
                        }
                        coverTarget.right += extraRight;
                    }
                    addCoverBlock(coverTarget, lineGrow);
                }
            } else if (Valid(area)) {
                addCoverBlock(area, tiltedObb ? 2 : grow);
            }
        }
        if (coverOnly) {
            // The surface is rebuilt above; this entry carries no translation to lay out.
            output[i].bandHeight = detectedHeight;
            output[i].coreHeight = coreHeights[i];
            continue;
        }
        auto& prep = preps[i];
        prep.active = !item.suppressed;
        prep.column = columns[i];
        prep.detectedHeight = detectedHeight;
        prep.width = (!columns[i] && tiltedObb)
                         ? std::max(8.f, item.obb.width)
                         : std::max(1.f, float(Width(area)) - 2 * item.padding);
        prep.height = (!columns[i] && tiltedObb)
                          ? std::max(8.f, item.obb.height)
                          : std::max(1.f, float(Height(area)) - 2 * item.padding);
        output[i].bandHeight = detectedHeight;
        output[i].coreHeight = coreHeights[i];
        output[i].eraseHeight = (!columns[i] && tiltedObb) ? item.obb.height : float(Height(source));
        if (columns[i]) {
            const std::wstring wTrans = Wide(segment.translated);
            // Probe clean horizontal cavity around a vertical source box across 9 vertical slices so
            // curved/tapered speech bubbles and halftone/gradient floating captions can use their true
            // obstacle-free interior width without crossing bubble walls, panel borders, or neighbors.
            const LONG srcH = std::max<LONG>(1, Height(source));
            const int bgR = GetRValue(item.background), bgG = GetGValue(item.background),
                      bgB = GetBValue(item.background);
            const int bgLum = (bgR * 30 + bgG * 59 + bgB * 11) / 100;
            // Uniform solid-surface speech bubbles / dialogue cards must always use exact per-pixel
            // ink-wall detection so thin 1px curved bubble outlines are strictly impenetrable;
            // halftone / textured / gradient floating backgrounds use smoothed probing guarded by
            // hasDarkInkStrokeAt so dark borders and artwork outlines still stop expansion.
            const bool halftoneBg =
                halos[i].complexBackground || (!hasSurface && halos[i].kind != TextHaloKind::None);
            const LONG yWall0 = std::clamp<LONG>(source.top + srcH / 4, 0, image.height - 1);
            const LONG yWall1 = std::clamp<LONG>(source.bottom - srcH / 4, yWall0 + 1, image.height);

            auto meanLum3x5 = [&](int cx, LONG cy) -> int {
                int sum = 0, cnt = 0;
                for (LONG dy = -2; dy <= 2; ++dy) {
                    const LONG yy = std::clamp<LONG>(cy + dy, 0, image.height - 1);
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int xx = std::clamp(cx + dx, 0, image.width - 1);
                        const auto* p = &image.bgra[(size_t(yy) * image.width + xx) * 4];
                        sum += (int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100;
                        ++cnt;
                    }
                }
                return cnt > 0 ? sum / cnt : bgLum;
            };
            auto hasDarkInkStrokeAt = [&](int sx, LONG y0, LONG y1) -> bool {
                if (sx < 0 || sx >= image.width || y1 - y0 < 6)
                    return false;
                int darkRun = 0, maxRun = 0;
                for (LONG y = y0; y < y1; ++y) {
                    const auto* p = &image.bgra[(size_t(y) * image.width + sx) * 4];
                    const int lum = (int(p[2]) * 30 + int(p[1]) * 59 + int(p[0]) * 11) / 100;
                    if (lum < 95) {
                        ++darkRun;
                        maxRun = std::max(maxRun, darkRun);
                    } else {
                        darkRun = 0;
                    }
                }
                return maxRun >= 7;
            };
            auto hasSmoothedBorderStep = [&](int sx, int dir, LONG y0, LONG y1) -> bool {
                const int nx = sx + dir * 2;
                if (sx < 2 || sx >= image.width - 2 || nx < 2 || nx >= image.width - 2 || y1 - y0 < 8)
                    return false;
                int hits = 0, total = 0;
                const int step = std::max(1, int((y1 - y0) / 16));
                for (LONG y = y0; y < y1; y += step) {
                    if (std::abs(meanLum3x5(sx, y) - meanLum3x5(nx, y)) >= 48)
                        ++hits;
                    ++total;
                }
                return total > 0 && hits * 10 >= total * 6;
            };
            auto slicePixelClear = [&](int sx, LONG py, int dir) -> bool {
                if (sx < 8 || sx >= image.width - 8)
                    return false;
                for (const RECT& other : protectedRegions) {
                    if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                        continue;
                    if (other.top < py + 12 && other.bottom > py - 12 &&
                        sx >= other.left - 8 && sx <= other.right + 8)
                        return false;
                }
                for (const RECT& exp : expandedVerticalBoxes) {
                    if (exp.top < py + 8 && exp.bottom > py - 8 &&
                        sx >= exp.left - 2 && sx <= exp.right + 2)
                        return false;
                }
                if (halftoneBg) {
                    const LONG sy0 = std::max<LONG>(0, py - 16);
                    const LONG sy1 = std::min<LONG>(image.height, py + 16);
                    if (bgLum >= 125 && hasDarkInkStrokeAt(sx, sy0, sy1))
                        return false;
                    if (hasSmoothedBorderStep(sx, dir, sy0, sy1))
                        return false;
                    const int lum = meanLum3x5(sx, py);
                    if (bgLum >= 125) {
                        // Light / halftone backdrop: blank white paper and smooth mid-gray screentone
                        // stay open; dark foreground ink strokes and panel borders stop expansion.
                        if (lum < std::min(bgLum - 62, 122))
                            return false;
                    } else {
                        if (lum > bgLum + 68)
                            return false;
                    }
                    return true;
                }
                for (LONG dy : {-2L, 0L, 2L}) {
                    const LONG yy = std::clamp<LONG>(py + dy, 0, image.height - 1);
                    const auto* p = &image.bgra[(size_t(yy) * image.width + sx) * 4];
                    const int d = std::abs(int(p[2]) - bgR) + std::abs(int(p[1]) - bgG) +
                                  std::abs(int(p[0]) - bgB);
                    if (d >= 36)
                        return false;
                }
                return true;
            };

            constexpr int kSlices = 11;
            LONG sliceY[kSlices]{};
            int sliceLeftAvail[kSlices]{};
            int sliceRightAvail[kSlices]{};
            bool sliceLeftWall[kSlices]{};
            bool sliceRightWall[kSlices]{};
            for (int sIdx = 0; sIdx < kSlices; ++sIdx) {
                sliceY[sIdx] = std::clamp<LONG>(source.top + (srcH * (5 + sIdx * 9)) / 100, 0,
                                                image.height - 1);
                for (int sx = int(source.left) - 1; sx >= 8; --sx) {
                    if (!slicePixelClear(sx, sliceY[sIdx], -1)) {
                        sliceLeftWall[sIdx] = sx > 16;
                        break;
                    }
                    ++sliceLeftAvail[sIdx];
                }
                for (int sx = int(source.right); sx < image.width - 8; ++sx) {
                    if (!slicePixelClear(sx, sliceY[sIdx], 1)) {
                        sliceRightWall[sIdx] = sx < image.width - 17;
                        break;
                    }
                    ++sliceRightAvail[sIdx];
                }
            }
            // Full-height cavity uses slices 3..7 (32%..68% of vertical span) plus continuous-wall check.
            int leftAvail = sliceLeftAvail[3];
            int rightAvail = sliceRightAvail[3];
            bool leftHitWall = sliceLeftWall[3];
            bool rightHitWall = sliceRightWall[3];
            for (int sIdx = 4; sIdx <= 7; ++sIdx) {
                leftAvail = std::min(leftAvail, sliceLeftAvail[sIdx]);
                rightAvail = std::min(rightAvail, sliceRightAvail[sIdx]);
                leftHitWall = leftHitWall || sliceLeftWall[sIdx];
                rightHitWall = rightHitWall || sliceRightWall[sIdx];
            }
            if (!halftoneBg) {
                for (int step = 0; step < leftAvail; ++step) {
                    const int sx = int(source.left) - 1 - step;
                    if (hasSharpVerticalStep(sx, -1, yWall0, yWall1)) {
                        leftAvail = step;
                        leftHitWall = sx > 16;
                        break;
                    }
                }
                for (int step = 0; step < rightAvail; ++step) {
                    const int sx = int(source.right) + step;
                    if (hasSharpVerticalStep(sx, 1, yWall0, yWall1)) {
                        rightAvail = step;
                        rightHitWall = sx < image.width - 17;
                        break;
                    }
                }
            }
            // Detect whether this single vertical column belongs to a parallel multi-column vertical
            // page (e.g. vertical novel lines side-by-side) so its open edge does not asymmetrically
            // balloon into a different layout mode from its sibling columns.
            bool hasParallelVerticalSibling = false;
            if (item.detectedLines.size() <= 1) {
                for (size_t j = 0; j < output.size(); ++j) {
                    if (j == i || !columns[j] || !Valid(output[j].sourceRect))
                        continue;
                    const RECT& o = output[j].sourceRect;
                    const LONG vOv = std::min(source.bottom, o.bottom) - std::max(source.top, o.top);
                    const LONG minH = std::max<LONG>(1, std::min(Height(source), Height(o)));
                    const LONG hGap = std::max<LONG>(0, std::max(source.left, o.left) - std::min(source.right, o.right));
                    if (vOv * 2 >= minH && hGap <= std::max<LONG>(70, Width(source) * 3)) {
                        hasParallelVerticalSibling = true;
                        break;
                    }
                }
            }
            auto usableMargin = [](int avail) {
                if (avail <= 2)
                    return 0;
                const int inset = std::clamp(avail / 6, 2, 4);
                return std::max(0, avail - inset);
            };
            auto clampSpanUse = [&](int lRaw, int rRaw, bool lWall, bool rWall) -> std::pair<int, int> {
                int lU = usableMargin(lRaw);
                int rU = usableMargin(rRaw);
                if (halftoneBg) {
                    const int floatCap = std::clamp(int(float(Width(source)) * 1.15f), 48, 140);
                    lU = std::min(lU, floatCap);
                    rU = std::min(rU, floatCap);
                }
                if (hasParallelVerticalSibling && !(lWall && rWall)) {
                    const int symCap = std::min(lU, rU);
                    lU = symCap;
                    rU = symCap;
                } else if (!(lWall && rWall)) {
                    const int openCap = std::clamp(int(float(srcH) * 1.15f), 140, 340);
                    lU = std::min(lU, openCap);
                    rU = std::min(rU, openCap);
                }
                return {lU, rU};
            };
            const auto [leftUse, rightUse] = clampSpanUse(leftAvail, rightAvail, leftHitWall, rightHitWall);
            const LONG cavityLeft = std::max<LONG>(8, source.left - leftUse);
            const LONG cavityRight = std::min<LONG>(image.width - 8, source.right + rightUse);
            const LONG cavityWidth = std::max<LONG>(1, cavityRight - cavityLeft);
            const size_t maxWord = LongestWordChars(wTrans);
            const float minReadablePx = std::max(8.5f * scale, std::min(10.5f * scale, detectedHeight * .45f));
            const float minWordWidth = float(maxWord) * minReadablePx * .54f;
            const bool narrowConstrainedStrip =
                (float(cavityWidth) < std::max(28.f * scale, minWordWidth * .85f) &&
                 float(srcH) > float(cavityWidth) * 3.4f) ||
                (hasParallelVerticalSibling && float(srcH) >= 340.f &&
                 float(cavityWidth) < 40.f * scale);
            const bool uprightVertical = CanStackUprightVertically(
                wTrans, settings.screenTargetLanguage, narrowConstrainedStrip);
            if (!uprightVertical) {
                prep.column = false;
                if (narrowConstrainedStrip) {
                    // Structurally constrained narrow vertical strip (sidebar tag, book spine, vertical
                    // table rail, or parallel vertical novel column) translated to a non-vertical script:
                    // rotate horizontally-shaped text +90° (LTR) or -90° (RTL) so reading flows top-to-bottom
                    // without letter-stacking or mid-word shredding.
                    prep.rotatedSideways = true;
                    RECT rotArea = source;
                    if (leftHitWall && rightHitWall && cavityWidth >= Width(source)) {
                        rotArea.left = cavityLeft;
                        rotArea.right = cavityRight;
                    } else {
                        const int latPad = std::min({std::max(0, leftAvail - 6), std::max(0, rightAvail - 6), 12});
                        rotArea.left = std::max<LONG>(4, source.left - latPad);
                        rotArea.right = std::min<LONG>(image.width - 4, source.right + latPad);
                    }
                    rotArea.top = std::max<LONG>(4, source.top - 2);
                    rotArea.bottom = std::min<LONG>(image.height - 4, source.bottom + 2);
                    for (const RECT& other : protectedRegions) {
                        if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                            continue;
                        if (other.top < rotArea.bottom && other.bottom > rotArea.top) {
                            if (other.right <= source.left + 4 && other.left < source.left)
                                rotArea.left = std::max(rotArea.left, std::min(source.left, other.right + 4));
                            if (other.left >= source.right - 4 && other.right > source.right)
                                rotArea.right = std::min(rotArea.right, std::max(source.right, other.left - 4));
                        }
                    }
                    for (const RECT& exp : expandedVerticalBoxes) {
                        if (exp.top < rotArea.bottom && exp.bottom > rotArea.top) {
                            if (exp.right <= source.left + 4 && exp.left < source.left)
                                rotArea.left = std::max(rotArea.left, std::min(source.left, exp.right + 4));
                            if (exp.left >= source.right - 4 && exp.right > source.right)
                                rotArea.right = std::min(rotArea.right, std::max(source.right, exp.left - 4));
                        }
                    }
                    item.rect = rotArea;
                    item.centerAligned = !(hasParallelVerticalSibling && srcH >= 400);
                    item.maxOverhang = 0.f;
                    item.padding = 1.f;
                    item.obb.centerX = .5f * float(rotArea.left + rotArea.right);
                    item.obb.centerY = .5f * float(rotArea.top + rotArea.bottom);
                    item.obb.width = float(std::max<LONG>(8, Height(rotArea)));
                    item.obb.height = float(std::max<LONG>(8, Width(rotArea)));
                    item.obb.angleDeg = HasRtlScript(wTrans) ? -90.f : 90.f;
                    expandedVerticalBoxes.push_back(rotArea);
                    prep.width = std::max(8.f, item.obb.width - 2.f);
                    prep.height = std::max(8.f, item.obb.height - 2.f);
                    prep.allowedRows = 0;
                    prep.wrapText = prep.height >= 24.f * scale;
                    prep.pitchRatio = 1.18f;
                    prep.text = ReflowVerticalToHorizontalText(wTrans);
                    prep.isProse = true;
                    prep.isShortLabel = false;
                    prep.preferred = settings.autoFont
                                         ? std::clamp(detectedHeight * .82f, 9.f * scale, 144.f)
                                         : std::max(9.f, settings.fontSize * scale);
                    continue;
                }
                // Roomy vertical source cavity (manga speech bubble, dialogue card, banner, or vertical
                // newspaper block) translated to a horizontal script: reflow horizontally inside the
                // expanded interior cavity with unlocked row count and natural LTR/RTL direction.
                prep.reflowedFromVertical = true;
                auto clampRefArea = [&](RECT r) -> RECT {
                    for (const RECT& other : protectedRegions) {
                        if (!Valid(other) || EqualRect(&other, &source) || Conflicts(source, other))
                            continue;
                        if (other.top < r.bottom && other.bottom > r.top) {
                            if (other.right <= source.left + 4 && other.left < source.left)
                                r.left = std::max(r.left, std::min(source.left, other.right + 6));
                            if (other.left >= source.right - 4 && other.right > source.right)
                                r.right = std::min(r.right, std::max(source.right, other.left - 6));
                        }
                    }
                    for (const RECT& exp : expandedVerticalBoxes) {
                        if (exp.top < r.bottom && exp.bottom > r.top) {
                            if (exp.right <= source.left + 4 && exp.left < source.left)
                                r.left = std::max(r.left, std::min(source.left, exp.right + 6));
                            if (exp.left >= source.right - 4 && exp.right > source.right)
                                r.right = std::min(r.right, std::max(source.right, exp.left - 6));
                        }
                    }
                    if (r.right <= r.left + 4) {
                        r.left = source.left;
                        r.right = source.right;
                    }
                    return r;
                };
                RECT refArea = clampRefArea(RECT{cavityLeft, std::max<LONG>(4, source.top - 4), cavityRight,
                                                 std::min<LONG>(image.height - 4, source.bottom + 4)});
                const std::wstring refText = ReflowVerticalToHorizontalText(wTrans);
                const float refPad = float(std::max(1, int(std::ceil(2.0 * scale))));
                const float refPreferred = settings.autoFont
                                               ? std::clamp(detectedHeight * .90f, 10.f * scale, 144.f)
                                               : std::max(9.f, settings.fontSize * scale);
                const bool refCentered =
                    (leftHitWall && rightHitWall) ||
                    (item.detectedLines.size() <= 3 && Width(refArea) <= 380);
                // Inside tapered/wavy speech bubbles, check contiguous horizontal belly bands across
                // the 9 interior slices: if a wide clean belly band lets whole-word text render at a
                // meaningfully larger font size without touching bubble walls, place text in that belly.
                if (settings.autoFont && srcH >= 56 && ShouldUseWholeWordWrap(refText)) {
                    auto maxFitFont = [&](const RECT& cand) -> float {
                        const float cw = std::max(1.f, float(Width(cand)) - 2.f * refPad);
                        const float ch = std::max(1.f, float(Height(cand)) - 2.f * refPad);
                        auto fits = [&](float fs) -> bool {
                            ComPtr<IDWriteTextLayout> tl;
                            const float sp = fs * 1.22f;
                            auto m = MeasureTextLayout(factory.Get(), settings.font, refText, fs, sp, cw,
                                                       item.bold, refCentered, true, tl, true);
                            if (m.lineCount == 0)
                                return false;
                            const float vh = std::min(m.height, float(m.lineCount - 1) * sp + fs * 1.02f);
                            return vh <= ch + .5f && m.width <= cw + .5f &&
                                   !HasBrokenWordOrPunctuation(tl.Get(), refText);
                        };
                        if (fits(refPreferred))
                            return refPreferred;
                        float lo = 4.f, hi = refPreferred;
                        if (!fits(lo))
                            return 0.f;
                        for (int step = 0; step < 9; ++step) {
                            const float mid = (lo + hi) * .5f;
                            if (fits(mid))
                                lo = mid;
                            else
                                hi = mid;
                        }
                        return lo;
                    };
                    const float baseFs = maxFitFont(refArea);
                    if (baseFs < refPreferred * .92f) {
                        float bestFs = baseFs;
                        RECT bestArea = refArea;
                        for (int sA = 0; sA < kSlices; ++sA) {
                            int minL = sliceLeftAvail[sA], minR = sliceRightAvail[sA];
                            bool wL = sliceLeftWall[sA], wR = sliceRightWall[sA];
                            for (int sB = sA + 1; sB < kSlices; ++sB) {
                                minL = std::min(minL, sliceLeftAvail[sB]);
                                minR = std::min(minR, sliceRightAvail[sB]);
                                wL = wL || sliceLeftWall[sB];
                                wR = wR || sliceRightWall[sB];
                                const LONG bTop = sliceY[sA];
                                const LONG bBot = sliceY[sB];
                                if (bBot - bTop < std::max<LONG>(26, srcH / 5))
                                    continue;
                                const auto [bLu, bRu] = clampSpanUse(minL, minR, wL, wR);
                                const RECT cand = clampRefArea(RECT{
                                    std::max<LONG>(8, source.left - bLu), bTop,
                                    std::min<LONG>(image.width - 8, source.right + bRu), bBot});
                                if (Width(cand) < Width(refArea) + 4)
                                    continue;
                                const float fs = maxFitFont(cand);
                                if (fs > bestFs * 1.01f ||
                                    (fs >= bestFs * .99f && fs > baseFs * 1.07f &&
                                     Height(cand) > Height(bestArea))) {
                                    bestFs = fs;
                                    bestArea = cand;
                                }
                            }
                        }
                        if (bestFs > baseFs * 1.07f)
                            refArea = bestArea;
                    }
                }
                item.rect = refArea;
                item.maxOverhang = 0.f;
                item.padding = refPad;
                item.centerAligned =
                    (leftHitWall && rightHitWall) ||
                    (item.detectedLines.size() <= 3 && Width(refArea) <= 380);
                expandedVerticalBoxes.push_back(refArea);
                prep.width = std::max(1.f, float(Width(refArea)) - 2.f * item.padding);
                prep.height = std::max(1.f, float(Height(refArea)) - 2.f * item.padding);
                prep.allowedRows = 0;
                prep.wrapText = true;
                prep.pitchRatio = 1.22f;
                prep.text = refText;
                prep.isProse = true;
                prep.isShortLabel = false;
                prep.preferred = refPreferred;
                continue;
            }
            const auto& text = wTrans;
            auto isAsciiDigit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
            for (size_t at = 0; at < text.size();) {
                const wchar_t ch = text[at];
                if (ch == L'\r' || ch == L'\n' || ch == L' ' || ch == L'\t') {
                    ++at;
                    continue;
                }
                // Tate-chu-yoko: combine an exact 2-digit number (e.g. "42") or 2-char ASCII "!?" / "!!"
                // pair into one horizontal glyph cell inside an upright vertical CJK column.
                if (isAsciiDigit(ch) && at + 1 < text.size() && isAsciiDigit(text[at + 1]) &&
                    (at + 2 >= text.size() || !isAsciiDigit(text[at + 2])) &&
                    (at == 0 || !isAsciiDigit(text[at - 1]))) {
                    prep.glyphs.push_back(text.substr(at, 2));
                    at += 2;
                    continue;
                }
                if ((ch == L'!' || ch == L'?') && at + 1 < text.size() &&
                    (text[at + 1] == L'!' || text[at + 1] == L'?') &&
                    (at + 2 >= text.size() || (text[at + 2] != L'!' && text[at + 2] != L'?'))) {
                    prep.glyphs.push_back(text.substr(at, 2));
                    at += 2;
                    continue;
                }
                size_t length = 1;
                if (ch >= 0xD800 && ch <= 0xDBFF && at + 1 < text.size())
                    length = 2;
                while (at + length < text.size() &&
                       IsCombiningMark(static_cast<char32_t>(text[at + length])))
                    ++length;
                prep.glyphs.push_back(text.substr(at, length));
                at += length;
            }
            for (auto line : item.detectedLines)
                if (Valid(line))
                    prep.strips.push_back(line);
            if (prep.strips.empty())
                prep.strips.push_back(source);
            std::sort(prep.strips.begin(), prep.strips.end(), [](const RECT& a, const RECT& b) {
                return (a.left + a.right) > (b.left + b.right);
            });
            // Coalesce vertically stacked fragments that belong to the same X column into a single
            // vertical strip so top-to-bottom glyph placement never overlaps within one column.
            if (prep.strips.size() >= 2) {
                std::vector<RECT> coalesced;
                coalesced.reserve(prep.strips.size());
                for (const RECT& st : prep.strips) {
                    bool merged = false;
                    for (RECT& existing : coalesced) {
                        const LONG hOv = std::min(existing.right, st.right) - std::max(existing.left, st.left);
                        const LONG minW = std::max(1, std::min(Width(existing), Width(st)));
                        const LONG vGap = std::max(st.top - existing.bottom, existing.top - st.bottom);
                        const LONG maxW = std::max(Width(existing), Width(st));
                        if (hOv * 100 >= minW * 55 && vGap <= maxW * 2) {
                            RECT u{};
                            UnionRect(&u, &existing, &st);
                            existing = u;
                            merged = true;
                            break;
                        }
                    }
                    if (!merged)
                        coalesced.push_back(st);
                }
                prep.strips = std::move(coalesced);
                std::sort(prep.strips.begin(), prep.strips.end(), [](const RECT& a, const RECT& b) {
                    return (a.left + a.right) > (b.left + b.right);
                });
            }
            prep.stripTops.reserve(prep.strips.size());
            prep.stripBottoms.reserve(prep.strips.size());
            for (const auto& strip : prep.strips) {
                LONG limitTop = std::clamp(strip.top, source.top, source.bottom);
                LONG limitY = std::clamp(strip.bottom, source.top, source.bottom);
                if (surfaceColors[i].has_value() && Width(strip) >= 4) {
                    const COLORREF sbg = *surfaceColors[i];
                    const int sbr = GetRValue(sbg), sbgG = GetGValue(sbg), sbb = GetBValue(sbg);
                    const LONG x0 = strip.left + Width(strip) / 4;
                    const LONG x1 = std::max(x0 + 1, strip.right - Width(strip) / 4);
                    for (LONG y = limitTop - 1; y >= source.top; --y) {
                        int nonBg = 0, total = 0;
                        for (LONG x = x0; x < x1; ++x) {
                            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                            if (std::abs(int(p[2]) - sbr) + std::abs(int(p[1]) - sbgG) +
                                    std::abs(int(p[0]) - sbb) >=
                                64)
                                ++nonBg;
                            ++total;
                        }
                        if (total > 0 && nonBg * 100 >= total * 35)
                            break;
                        limitTop = y;
                    }
                    for (LONG y = limitY; y < source.bottom; ++y) {
                        int nonBg = 0, total = 0;
                        for (LONG x = x0; x < x1; ++x) {
                            const auto* p = &image.bgra[(size_t(y) * image.width + x) * 4];
                            if (std::abs(int(p[2]) - sbr) + std::abs(int(p[1]) - sbgG) +
                                    std::abs(int(p[0]) - sbb) >=
                                64)
                                ++nonBg;
                            ++total;
                        }
                        if (total > 0 && nonBg * 100 >= total * 35)
                            break;
                        limitY = y + 1;
                    }
                    limitY = std::max(limitY, std::min(source.bottom, strip.bottom));
                }
                prep.stripTops.push_back(limitTop);
                prep.stripBottoms.push_back(std::max(limitTop + 1, limitY));
            }
            prep.preferred = settings.autoFont ? std::max(9.f, detectedHeight * .90f)
                                               : std::max(9.f, settings.fontSize * scale);
            continue;
        }
        float sourcePitch = 0.f;
        if (item.detectedLines.size() >= 2) {
            std::vector<float> pitches;
            pitches.reserve(item.detectedLines.size() - 1);
            for (size_t k = 1; k < item.detectedLines.size(); ++k)
                pitches.push_back(float(item.detectedLines[k].top - item.detectedLines[k - 1].top));
            std::sort(pitches.begin(), pitches.end());
            // Side-by-side strips share their top edge. A zero median describes columns rather than rows,
            // so such a passage keeps the default line rhythm instead of tightening rows to nothing.
            if (pitches[pitches.size() / 2] > 1.f)
                sourcePitch = pitches[pitches.size() / 2];
        }
        prep.pitchRatio = detectedHeight > 0 && sourcePitch > 0
                              ? std::clamp(sourcePitch / detectedHeight, 1.0f, 1.8f)
                              : 1.15f;
        prep.allowedRows = item.detectedLines.empty() ? 0 : item.detectedLines.size();
        prep.wrapText = prep.allowedRows != 1;
        auto text = Wide(segment.translated);
        const bool explicitRows = RowsBreakExplicitly(item.detectedLines, Width(item.sourceRect));
        if (segment.sourceLines.size() > 1 && !explicitRows && !HasSeparateTextLines(segment.original)) {
            std::erase(text, L'\r');
            std::wstring reflowed;
            for (size_t at = 0; at < text.size(); ++at) {
                auto ch = text[at];
                if (ch == L'\r')
                    continue;
                if (ch == L'\n' && at > 0 && at + 1 < text.size() && text[at - 1] != L'\n' &&
                    text[at + 1] != L'\n' && text[at + 1] != L'\r') {
                    auto previous = reflowed.empty() ? L' ' : reflowed.back(), next = text[at + 1];
                    auto noBreakSpaceScript = [](wchar_t c) {
                        return c >= 0x2E80 || (c >= 0x0E00 && c <= 0x0EFF) || (c >= 0x1780 && c <= 0x17FF);
                    };
                    if (!noBreakSpaceScript(previous) && !noBreakSpaceScript(next) &&
                        previous != L' ' && next != L' ')
                        reflowed += L' ';
                    continue;
                }
                reflowed += ch;
            }
            text = std::move(reflowed);
        }
        prep.text = std::move(text);
        const std::wstring wOrig = Wide(segment.original);
        const bool hasProsePunct = hasProsePunctuation(prep.text) || hasProsePunctuation(wOrig);
        prep.isProse = hasProsePunct || item.detectedLines.size() >= 2 || prep.text.size() >= 14;
        prep.isShortLabel =
            !hasProsePunct && item.detectedLines.size() <= 1 && prep.text.size() <= 8;
        auto measure = [&](const std::wstring& body, float fontSize, float lineSpacing,
                           ComPtr<IDWriteTextLayout>& layout, bool wrap) {
            return MeasureTextLayout(factory.Get(), settings.font, body, fontSize, lineSpacing,
                                     prep.width, item.bold, item.centerAligned, wrap, layout);
        };
        float preferred = settings.fontSize * scale;
        if (settings.autoFont) {
            if (detectedHeight > 0) {
                const TextTraits traits = AnalyzeText(segment.original);
                const float bandSize =
                    (traits.cjk ? detectedHeight : InkBand(detectedHeight)) / GlyphBandRatio(traits);
                const float core = coreHeights[i];
                const bool validCore = core >= 4.f && core < detectedHeight * .85f;
                prep.hasCore = validCore;
                // Use the dense lowercase core alongside the outer band across both single-line and
                // multi-line Latin passages so lines without descenders and multi-line paragraphs land on
                // the same typographic scale.
                const float emSize =
                    traits.cjk ? bandSize
                               : (validCore ? (bandSize + core / GlyphCoreRatio(traits)) * .5f : bandSize);
                preferred = std::clamp(
                    traits.cjk || item.bold || !prep.isShortLabel ? emSize : emSize * .92f, 9.f, 144.f);
                const float rowCap =
                    prep.allowedRows >= 2 ? float(Height(area)) / float(prep.allowedRows) * 1.15f
                                          : float(Height(area)) * 1.0f;
                preferred = std::min(preferred, std::max(9.f, rowCap));
            } else {
                float low = 10 * scale, high = std::min(144.f, std::max(26 * scale, float(Height(source))));
                ComPtr<IDWriteTextLayout> originalLayout;
                for (int step = 0; step < 10; ++step) {
                    float mid = (low + high) / 2;
                    auto m = measure(wOrig, mid, mid * 1.25f, originalLayout, prep.wrapText);
                    if (m.height <= prep.height && m.width <= prep.width)
                        low = mid;
                    else
                        high = mid;
                }
                preferred = low;
            }
        }
        prep.preferred = preferred;
    }

    if (!pendingCovers.empty()) {
        RunCoverWorkItems(image, protectedRegions, pendingCovers);
        for (auto& job : pendingCovers) {
            if (!job.cover.empty())
                output[job.ownerIndex].eraseLines[job.eraseIndex].cover = std::move(job.cover);
        }
        for (auto& item : output) {
            if (!item.eraseLines.empty())
                std::erase_if(item.eraseLines, [](const EraseRow& row) { return row.cover.empty(); });
        }
    }

    // Post-expansion pairwise de-overlap pass over all active (non-suppressed, non-coverOnly) items
    // so expanded boxes, rotated AABBs, and reflowed vertical cavities never overlap each other.
    {
        std::vector<RECT> preDeoverlapRect(output.size());
        for (size_t i = 0; i < output.size(); ++i) {
            preDeoverlapRect[i] = output[i].rect;
            if (preps[i].active && (output[i].suppressed || !Valid(output[i].rect))) {
                output[i].suppressed = true;
                preps[i].active = false;
            }
        }
        for (int pass = 0; pass < 6; ++pass) {
            bool anyOverlap = false;
            for (size_t i = 0; i < output.size(); ++i) {
                if (!preps[i].active || output[i].suppressed || !Valid(output[i].rect))
                    continue;
                for (size_t j = i + 1; j < output.size(); ++j) {
                    if (!preps[j].active || output[j].suppressed || !Valid(output[j].rect))
                        continue;
                    const RECT ra = output[i].rect;
                    const RECT rb = output[j].rect;
                    RECT inter{};
                    if (!IntersectRect(&inter, &ra, &rb) || !Valid(inter))
                        continue;
                    anyOverlap = true;
                    const RECT sa = output[i].sourceRect;
                    const RECT sb = output[j].sourceRect;
                    const long long areaA = static_cast<long long>(Width(ra)) * Height(ra);
                    const long long areaB = static_cast<long long>(Width(rb)) * Height(rb);
                    const size_t smallIdx = areaA <= areaB ? i : j;
                    const long long smallArea = std::min(areaA, areaB);
                    const long long bigArea = std::max(areaA, areaB);
                    const long long interArea = static_cast<long long>(Width(inter)) * Height(inter);

                    // Candidate vertical split.
                    size_t topIdx = i, botIdx = j;
                    LONG splitY = (inter.top + inter.bottom + 1L) / 2L;
                    if (ra.top <= rb.top && ra.bottom >= rb.bottom) {
                        const LONG above = rb.top - ra.top;
                        const LONG below = ra.bottom - rb.bottom;
                        if (std::max(above, below) >= 4L) {
                            if (above >= below) {
                                topIdx = i;
                                botIdx = j;
                                splitY = rb.top;
                            } else {
                                topIdx = j;
                                botIdx = i;
                                splitY = rb.bottom;
                            }
                        } else {
                            topIdx = i;
                            botIdx = j;
                            splitY = (inter.top + inter.bottom + 1L) / 2L;
                        }
                    } else if (rb.top <= ra.top && rb.bottom >= ra.bottom) {
                        const LONG above = ra.top - rb.top;
                        const LONG below = rb.bottom - ra.bottom;
                        if (std::max(above, below) >= 4L) {
                            if (above >= below) {
                                topIdx = j;
                                botIdx = i;
                                splitY = ra.top;
                            } else {
                                topIdx = i;
                                botIdx = j;
                                splitY = ra.bottom;
                            }
                        } else {
                            topIdx = j;
                            botIdx = i;
                            splitY = (inter.top + inter.bottom + 1L) / 2L;
                        }
                    } else {
                        topIdx = ra.top < rb.top ? i : j;
                        botIdx = topIdx == i ? j : i;
                        const RECT& sTop = output[topIdx].sourceRect;
                        const RECT& sBot = output[botIdx].sourceRect;
                        const LONG idealY = (sTop.top < sBot.top && sTop.bottom < sBot.bottom)
                                                ? (sTop.bottom + sBot.top + 1L) / 2L
                                                : (inter.top + inter.bottom + 1L) / 2L;
                        splitY = std::clamp(idealY, inter.top, inter.bottom);
                    }
                    LONG hTop = splitY - output[topIdx].rect.top;
                    LONG hBot = output[botIdx].rect.bottom - splitY;
                    if (hTop < 6L || hBot < 6L) {
                        const LONG loY = std::min(inter.bottom, output[topIdx].rect.top + 6L);
                        const LONG hiY = std::max(inter.top, output[botIdx].rect.bottom - 6L);
                        if (loY <= hiY) {
                            splitY = std::clamp(splitY, loY, hiY);
                            hTop = splitY - output[topIdx].rect.top;
                            hBot = output[botIdx].rect.bottom - splitY;
                        } else if (hTop < 4L || hBot < 4L) {
                            const LONG loY4 = std::min(inter.bottom, output[topIdx].rect.top + 4L);
                            const LONG hiY4 = std::max(inter.top, output[botIdx].rect.bottom - 4L);
                            if (loY4 <= hiY4) {
                                splitY = std::clamp(splitY, loY4, hiY4);
                                hTop = splitY - output[topIdx].rect.top;
                                hBot = output[botIdx].rect.bottom - splitY;
                            }
                        }
                    }
                    const LONG minHV = std::min(hTop, hBot);

                    // Candidate horizontal split.
                    size_t leftIdx = i, rightIdx = j;
                    LONG splitX = (inter.left + inter.right + 1L) / 2L;
                    if (ra.left <= rb.left && ra.right >= rb.right) {
                        const LONG onLeft = rb.left - ra.left;
                        const LONG onRight = ra.right - rb.right;
                        if (std::max(onLeft, onRight) >= 4L) {
                            if (onLeft >= onRight) {
                                leftIdx = i;
                                rightIdx = j;
                                splitX = rb.left;
                            } else {
                                leftIdx = j;
                                rightIdx = i;
                                splitX = rb.right;
                            }
                        } else {
                            leftIdx = i;
                            rightIdx = j;
                            splitX = (inter.left + inter.right + 1L) / 2L;
                        }
                    } else if (rb.left <= ra.left && rb.right >= ra.right) {
                        const LONG onLeft = ra.left - rb.left;
                        const LONG onRight = rb.right - ra.right;
                        if (std::max(onLeft, onRight) >= 4L) {
                            if (onLeft >= onRight) {
                                leftIdx = j;
                                rightIdx = i;
                                splitX = ra.left;
                            } else {
                                leftIdx = i;
                                rightIdx = j;
                                splitX = ra.right;
                            }
                        } else {
                            leftIdx = j;
                            rightIdx = i;
                            splitX = (inter.left + inter.right + 1L) / 2L;
                        }
                    } else {
                        leftIdx = ra.left < rb.left ? i : j;
                        rightIdx = leftIdx == i ? j : i;
                        const RECT& sLeft = output[leftIdx].sourceRect;
                        const RECT& sRight = output[rightIdx].sourceRect;
                        const LONG idealX = (sLeft.left < sRight.left && sLeft.right < sRight.right)
                                                ? (sLeft.right + sRight.left + 1L) / 2L
                                                : (inter.left + inter.right + 1L) / 2L;
                        splitX = std::clamp(idealX, inter.left, inter.right);
                    }
                    LONG wLeft = splitX - output[leftIdx].rect.left;
                    LONG wRight = output[rightIdx].rect.right - splitX;
                    if (wLeft < 6L || wRight < 6L) {
                        const LONG loX = std::min(inter.right, output[leftIdx].rect.left + 6L);
                        const LONG hiX = std::max(inter.left, output[rightIdx].rect.right - 6L);
                        if (loX <= hiX) {
                            splitX = std::clamp(splitX, loX, hiX);
                            wLeft = splitX - output[leftIdx].rect.left;
                            wRight = output[rightIdx].rect.right - splitX;
                        } else if (wLeft < 4L || wRight < 4L) {
                            const LONG loX4 = std::min(inter.right, output[leftIdx].rect.left + 4L);
                            const LONG hiX4 = std::max(inter.left, output[rightIdx].rect.right - 4L);
                            if (loX4 <= hiX4) {
                                splitX = std::clamp(splitX, loX4, hiX4);
                                wLeft = splitX - output[leftIdx].rect.left;
                                wRight = output[rightIdx].rect.right - splitX;
                            }
                        }
                    }
                    const LONG minWH = std::min(wLeft, wRight);

                    // Suppress a nested duplicate/fragment when splitting would crush it below 4px.
                    const bool nearContained =
                        smallArea > 0 && interArea * 10 >= smallArea * 9 && bigArea >= smallArea * 3;
                    if ((minHV < 4L && minWH < 4L) || (nearContained && minHV < 6L && minWH < 6L)) {
                        output[smallIdx].suppressed = true;
                        preps[smallIdx].active = false;
                        if (smallIdx == i)
                            break;
                        continue;
                    }

                    const LONG origHTop = std::max(1L, output[topIdx].rect.bottom - output[topIdx].rect.top);
                    const LONG origHBot = std::max(1L, output[botIdx].rect.bottom - output[botIdx].rect.top);
                    const float fracLossV =
                        std::max(float(origHTop - hTop) / float(origHTop),
                                 float(origHBot - hBot) / float(origHBot));
                    const LONG origWLeft =
                        std::max(1L, output[leftIdx].rect.right - output[leftIdx].rect.left);
                    const LONG origWRight =
                        std::max(1L, output[rightIdx].rect.right - output[rightIdx].rect.left);
                    const float fracLossH =
                        std::max(float(origWLeft - wLeft) / float(origWLeft),
                                 float(origWRight - wRight) / float(origWRight));

                    const bool goodV = minHV >= 6L || (minHV >= 4L && fracLossV <= 0.20f);
                    const bool goodH = minWH >= 6L || (minWH >= 4L && fracLossH <= 0.20f);
                    bool useVertical = false;
                    if (goodV != goodH) {
                        useVertical = goodV;
                    } else if ((minHV >= 4L) != (minWH >= 4L)) {
                        useVertical = minHV >= 4L;
                    } else if (std::abs(fracLossV - fracLossH) > 0.02f) {
                        useVertical = fracLossV < fracLossH;
                    } else {
                        const LONG interW = inter.right - inter.left;
                        const LONG interH = inter.bottom - inter.top;
                        const LONG dxC = std::abs((sa.left + sa.right) - (sb.left + sb.right));
                        const LONG dyC = std::abs((sa.top + sa.bottom) - (sb.top + sb.bottom));
                        useVertical = dyC > dxC || (interH <= interW && minHV >= 6L);
                    }

                    if (useVertical) {
                        output[topIdx].rect.bottom = splitY;
                        output[botIdx].rect.top = splitY;
                    } else {
                        output[leftIdx].rect.right = splitX;
                        output[rightIdx].rect.left = splitX;
                    }
                }
            }
            if (!anyOverlap)
                break;
        }
        for (size_t i = 0; i < output.size(); ++i) {
            if (!preps[i].active || output[i].suppressed)
                continue;
            auto& item = output[i];
            auto& prep = preps[i];
            if (!Valid(item.rect)) {
                item.suppressed = true;
                prep.active = false;
                continue;
            }
            const bool rectChanged = !EqualRect(&item.rect, &preDeoverlapRect[i]);
            if (prep.column) {
                bool needsClamp = rectChanged;
                if (!needsClamp) {
                    for (size_t k = 0; k < prep.strips.size(); ++k) {
                        const RECT& st = prep.strips[k];
                        if (st.left < item.rect.left || st.right > item.rect.right ||
                            st.top < item.rect.top || st.bottom > item.rect.bottom ||
                            prep.stripTops[k] < item.rect.top || prep.stripBottoms[k] > item.rect.bottom) {
                            needsClamp = true;
                            break;
                        }
                    }
                }
                if (needsClamp) {
                    const RECT r = item.rect;
                    std::vector<RECT> clampedStrips;
                    std::vector<LONG> clampedTops;
                    std::vector<LONG> clampedBottoms;
                    clampedStrips.reserve(prep.strips.size());
                    clampedTops.reserve(prep.stripTops.size());
                    clampedBottoms.reserve(prep.stripBottoms.size());
                    for (size_t k = 0; k < prep.strips.size(); ++k) {
                        RECT st{};
                        if (!IntersectRect(&st, &prep.strips[k], &r) || !Valid(st))
                            continue;
                        const LONG sTop = std::clamp(prep.stripTops[k], r.top, r.bottom - 1L);
                        const LONG sBot = std::clamp(prep.stripBottoms[k], sTop + 1L, r.bottom);
                        clampedStrips.push_back(st);
                        clampedTops.push_back(sTop);
                        clampedBottoms.push_back(sBot);
                    }
                    if (clampedStrips.empty()) {
                        clampedStrips.push_back(r);
                        clampedTops.push_back(r.top);
                        clampedBottoms.push_back(std::max(r.top + 1L, r.bottom));
                    }
                    prep.strips = std::move(clampedStrips);
                    prep.stripTops = std::move(clampedTops);
                    prep.stripBottoms = std::move(clampedBottoms);
                    prep.width = std::max(1.f, float(Width(r)));
                    prep.height = std::max(1.f, float(Height(r)));
                }
                continue;
            }
            const bool microBox = Height(item.rect) <= 10 || Width(item.rect) <= 16;
            if (rectChanged || (microBox && item.padding > 0.f)) {
                const bool tiltedObb = item.obb.valid() && std::abs(item.obb.angleDeg) > 4.f;
                const int maxPad =
                    microBox ? 0 : std::max(0, (std::min(Width(item.rect), Height(item.rect)) - 1) / 2);
                if (prep.rotatedSideways) {
                    item.padding = std::min(item.padding, float(maxPad));
                    if (rectChanged) {
                        item.obb.centerX = .5f * float(item.rect.left + item.rect.right);
                        item.obb.centerY = .5f * float(item.rect.top + item.rect.bottom);
                        item.obb.width = float(std::max(1, Height(item.rect)));
                        item.obb.height = float(std::max(1, Width(item.rect)));
                        item.maxOverhang = 0.f;
                    }
                    prep.width = std::max(1.f, item.obb.width - 2.f * item.padding);
                    prep.height = std::max(1.f, item.obb.height - 2.f * item.padding);
                } else if (tiltedObb) {
                    item.padding = 0.f;
                    if (rectChanged) {
                        const float rw = float(std::max(1, Width(item.rect)));
                        const float rh = float(std::max(1, Height(item.rect)));
                        item.obb.centerX = .5f * float(item.rect.left + item.rect.right);
                        item.obb.centerY = .5f * float(item.rect.top + item.rect.bottom);
                        const float rad = item.obb.angleDeg * 3.14159265f / 180.f;
                        const float c = std::abs(std::cos(rad));
                        const float s = std::abs(std::sin(rad));
                        const float maxU =
                            std::min(c > 1e-4f ? rw / c : 1e9f, s > 1e-4f ? rh / s : 1e9f);
                        const float maxV =
                            std::min(s > 1e-4f ? rw / s : 1e9f, c > 1e-4f ? rh / c : 1e9f);
                        item.obb.width = std::max(1.f, std::min(item.obb.width, maxU));
                        item.obb.height = std::max(1.f, std::min(item.obb.height, maxV));
                        const float aabbW = item.obb.width * c + item.obb.height * s;
                        const float aabbH = item.obb.width * s + item.obb.height * c;
                        const float fitScale =
                            std::min({1.f, rw / std::max(1.f, aabbW), rh / std::max(1.f, aabbH)});
                        if (fitScale < 1.f) {
                            item.obb.width = std::max(1.f, item.obb.width * fitScale);
                            item.obb.height = std::max(1.f, item.obb.height * fitScale);
                        }
                        item.maxOverhang = 0.f;
                    }
                    prep.width = std::max(1.f, item.obb.width);
                    prep.height = std::max(1.f, item.obb.height);
                } else {
                    item.padding = std::min(item.padding, float(maxPad));
                    prep.width = std::max(1.f, float(Width(item.rect)) - 2.f * item.padding);
                    prep.height = std::max(1.f, float(Height(item.rect)) - 2.f * item.padding);
                    if (rectChanged && settings.autoFont && prep.detectedHeight > 0.f &&
                        !prep.reflowedFromVertical) {
                        const float rowCap =
                            prep.allowedRows >= 2
                                ? float(Height(item.rect)) / float(prep.allowedRows) * 1.15f
                                : float(Height(item.rect)) * 1.0f;
                        prep.preferred = std::min(prep.preferred, std::max(9.f, rowCap));
                    }
                }
            }
            if (item.maxOverhang > 0.f) {
                const RECT ra = item.rect;
                const bool isRtl = HasRtlScript(prep.text);
                for (size_t j = 0; j < output.size(); ++j) {
                    if (i == j || !preps[j].active || output[j].suppressed || !Valid(output[j].rect))
                        continue;
                    const RECT rb = output[j].rect;
                    if (rb.top >= ra.bottom || rb.bottom <= ra.top)
                        continue;
                    if (item.centerAligned) {
                        if (rb.right <= ra.left)
                            item.maxOverhang =
                                std::min(item.maxOverhang, 2.f * float(std::max(0L, ra.left - rb.right)));
                        if (rb.left >= ra.right)
                            item.maxOverhang =
                                std::min(item.maxOverhang, 2.f * float(std::max(0L, rb.left - ra.right)));
                    } else if (isRtl) {
                        if (rb.right <= ra.left)
                            item.maxOverhang =
                                std::min(item.maxOverhang, float(std::max(0L, ra.left - rb.right)));
                    } else {
                        if (rb.left >= ra.right)
                            item.maxOverhang =
                                std::min(item.maxOverhang, float(std::max(0L, rb.left - ra.right)));
                    }
                }
                if (item.centerAligned) {
                    item.maxOverhang = std::min(
                        item.maxOverhang,
                        2.f * float(std::max(0L, std::min<LONG>(ra.left, LONG(image.width) - ra.right))));
                } else if (isRtl) {
                    item.maxOverhang = std::min(item.maxOverhang, float(std::max(0L, ra.left)));
                } else {
                    item.maxOverhang =
                        std::min(item.maxOverhang, float(std::max(0L, LONG(image.width) - ra.right)));
                }
            }
        }
    }

    auto colorDist = [](COLORREF a, COLORREF b) {
        return std::abs(int(GetRValue(a)) - int(GetRValue(b))) +
               std::abs(int(GetGValue(a)) - int(GetGValue(b))) +
               std::abs(int(GetBValue(a)) - int(GetBValue(b)));
    };
    auto rectGap = [](RECT a, RECT b) {
        const LONG dx = std::max(0L, std::max(a.left, b.left) - std::min(a.right, b.right));
        const LONG dy = std::max(0L, std::max(a.top, b.top) - std::min(a.bottom, b.bottom));
        return std::max(dx, dy);
    };

    // Pass A: Harmonize preferred font sizes across peer segments on the same surface so body
    // paragraphs, greetings, list items and adjacent manga dialogue bubbles share one typographic tier.
    std::vector<float> harmonizedPreferred(output.size(), 0.f);
    for (size_t i = 0; i < output.size(); ++i)
        harmonizedPreferred[i] = preps[i].preferred;
    if (settings.autoFont) {
        for (size_t i = 0; i < output.size(); ++i) {
            if (!preps[i].active || preps[i].preferred <= 0.f)
                continue;
            const float pi = preps[i].preferred;
            const RECT ri = output[i].sourceRect;
            std::vector<float> group;
            std::vector<float> sameRowGroup;
            size_t sameRowPeers = 0;
            auto bgLum = [](COLORREF c) {
                return int(.299 * GetRValue(c) + .587 * GetGValue(c) + .114 * GetBValue(c) + .5);
            };
            const int lumI = bgLum(output[i].background);
            for (size_t j = 0; j < output.size(); ++j) {
                if (!preps[j].active || preps[j].preferred <= 0.f || preps[j].column != preps[i].column ||
                    preps[j].reflowedFromVertical != preps[i].reflowedFromVertical ||
                    preps[j].rotatedSideways != preps[i].rotatedSideways)
                    continue;
                const RECT rj = output[j].sourceRect;
                const float pj = preps[j].preferred;
                const int lumJ = bgLum(output[j].background);
                const LONG hDiff = std::abs(Height(ri) - Height(rj));
                const bool sameRowSingle =
                    !preps[i].column && output[i].detectedLines.size() <= 1 &&
                    output[j].detectedLines.size() <= 1 &&
                    std::abs(ri.top - rj.top) <= std::max<LONG>(4, LONG(std::min(pi, pj) * .35f)) &&
                    hDiff <= std::max<LONG>(5, LONG(std::min(Height(ri), Height(rj)) * .42f));
                const bool samePolarity = (lumI >= 165 && lumJ >= 165) || (lumI <= 95 && lumJ <= 95);
                if (colorDist(output[i].background, output[j].background) > 45 &&
                    !(sameRowSingle && samePolarity))
                    continue;
                // Keep bold section headings strictly distinct from non-bold body paragraphs, and
                // keep distinct typographic tiers (measured by dense x-height core) from collapsing.
                if (!sameRowSingle && output[i].bold != output[j].bold)
                    continue;
                if (!sameRowSingle && preps[i].hasCore && preps[j].hasCore &&
                    coreHeights[i] >= 5.f && coreHeights[j] >= 5.f &&
                    std::max(coreHeights[i], coreHeights[j]) >= std::min(coreHeights[i], coreHeights[j]) * 1.28f)
                    continue;
                const float maxRatio =
                    (preps[i].column && pi <= 34.f * scale && pj <= 34.f * scale)
                        ? 1.42f
                        : (sameRowSingle ? (hDiff <= 3 ? 1.60f : 1.46f) : 1.24f);
                if (std::max(pi, pj) > std::min(pi, pj) * maxRatio)
                    continue;
                bool related = (i == j);
                if (!related && preps[i].column) {
                    related = rectGap(ri, rj) <= std::max<LONG>(260, LONG(pi * 14.f)) ||
                              (pi <= 34.f * scale && pj <= 34.f * scale);
                } else if (!related) {
                    const LONG vGap = rj.top >= ri.bottom
                                          ? (rj.top - ri.bottom)
                                          : (ri.top >= rj.bottom ? (ri.top - rj.bottom) : 0);
                    const LONG hGap = rj.left >= ri.right
                                          ? (rj.left - ri.right)
                                          : (ri.left >= rj.right ? (ri.left - rj.right) : 0);
                    const LONG cxI = (ri.left + ri.right) / 2, cxJ = (rj.left + rj.right) / 2;
                    const bool aligned =
                        std::abs(ri.left - rj.left) <= std::max<LONG>(24, LONG(pi * 1.6f)) ||
                        std::abs(ri.right - rj.right) <= std::max<LONG>(24, LONG(pi * 1.6f)) ||
                        std::abs(cxI - cxJ) <= std::max<LONG>(20, LONG(pi * 1.3f));
                    if (sameRowSingle)
                        related = true;
                    else if (aligned && vGap <= std::max<LONG>(240, LONG(pi * 14.f)))
                        related = true;
                    else if (preps[i].isProse && preps[j].isProse &&
                             std::max(pi, pj) <= std::min(pi, pj) * 1.18f)
                        related = true;
                    else if (vGap <= std::max<LONG>(60, LONG(pi * 3.5f)) &&
                             hGap <= std::max<LONG>(160, LONG(pi * 8.f)) &&
                             std::max(pi, pj) <= std::min(pi, pj) * 1.16f)
                        related = true;
                }
                if (related) {
                    group.push_back(pj);
                    if (output[j].detectedLines.size() >= 2 || preps[j].hasCore)
                        group.push_back(pj);
                    if (sameRowSingle) {
                        sameRowGroup.push_back(pj);
                        if (i != j)
                            ++sameRowPeers;
                    }
                }
            }
            if (sameRowPeers >= 1 && sameRowGroup.size() >= 2) {
                std::sort(sameRowGroup.begin(), sameRowGroup.end());
                harmonizedPreferred[i] = sameRowGroup[(sameRowGroup.size() - 1) / 2];
            } else if (group.size() >= 2) {
                std::sort(group.begin(), group.end());
                harmonizedPreferred[i] = group[group.size() / 2];
            }
        }
    }

    const auto layoutItem = [&](size_t i, float targetPreferred, bool allowShrink) {
        auto& item = output[i];
        auto& prep = preps[i];
        const RECT source = item.sourceRect;
        if (prep.column) {
            item.columnTexts.clear();
            item.layout.Reset();
            float pitchMult = 1.12f;
            const auto room = [&](float pitch, size_t k) {
                return int(std::max(1.f, std::floor(float(prep.stripBottoms[k] - prep.stripTops[k]) / pitch)));
            };
            const auto capacityWith = [&](float sz, float mult) {
                const float pitch = std::max(1.f, sz * mult);
                size_t total = 0;
                for (size_t k = 0; k < prep.strips.size(); ++k)
                    total += size_t(room(pitch, k));
                return total;
            };
            const auto capacity = [&](float sz) { return capacityWith(sz, pitchMult); };
            float size = targetPreferred;
            if (allowShrink && !prep.glyphs.empty() && capacity(size) < prep.glyphs.size()) {
                float low = 8.f, high = size;
                for (int step = 0; step < 14; ++step) {
                    const float mid = (low + high) / 2;
                    if (capacity(mid) >= prep.glyphs.size())
                        low = mid;
                    else
                        high = mid;
                }
                size = low;
                if (capacity(size) < prep.glyphs.size()) {
                    float fLow = 6.2f, fHigh = size;
                    for (int step = 0; step < 10; ++step) {
                        const float mid = (fLow + fHigh) / 2;
                        if (capacity(mid) >= prep.glyphs.size())
                            fLow = mid;
                        else
                            fHigh = mid;
                    }
                    size = fLow;
                }
                if (capacity(size) < prep.glyphs.size()) {
                    float tLow = std::min(4.5f, size), tHigh = size;
                    for (int step = 0; step < 10; ++step) {
                        const float mid = (tLow + tHigh) / 2;
                        if (capacity(mid) >= prep.glyphs.size())
                            tLow = mid;
                        else
                            tHigh = mid;
                    }
                    size = tLow;
                }
                if (capacity(size) < prep.glyphs.size()) {
                    pitchMult = 1.04f;
                    if (capacity(size) < prep.glyphs.size()) {
                        float mLow = std::min(2.5f, size), mHigh = size;
                        for (int step = 0; step < 10; ++step) {
                            const float mid = (mLow + mHigh) / 2;
                            if (capacity(mid) >= prep.glyphs.size())
                                mLow = mid;
                            else
                                mHigh = mid;
                        }
                        size = mLow;
                    }
                }
            } else if (!allowShrink && size <= 4.5f && !prep.glyphs.empty() &&
                       capacity(size) < prep.glyphs.size()) {
                pitchMult = 1.04f;
            }
            item.fontSize = size;
            item.overflow = capacity(size) < prep.glyphs.size();
            const float pitch = std::max(1.f, size * pitchMult);
            const size_t K = prep.strips.size();
            const size_t N = prep.glyphs.size();
            std::vector<int> counts(K, 0);
            if (K > 0 && N > 0) {
                std::vector<int> caps(K, 1);
                for (size_t k = 0; k < K; ++k)
                    caps[k] = room(pitch, k);
                // Choose a centered contiguous subset of columns when fewer than K strips are needed
                // so speech bubbles remain symmetrically balanced rather than hugging one side.
                // On floating/haloed text over complex or dark artwork, spread across available columns
                // so outer erased strips do not remain exposed as blank patches.
                const int colBgLum = (GetRValue(item.background) * 30 + GetGValue(item.background) * 59 +
                                      GetBValue(item.background) * 11) /
                                     100;
                const int colFgLum = textColors[i].has_value()
                                         ? (GetRValue(*textColors[i]) * 30 + GetGValue(*textColors[i]) * 59 +
                                            GetBValue(*textColors[i]) * 11) /
                                               100
                                         : 0;
                const bool floatingSpread =
                    halos[i].kind != TextHaloKind::None || halos[i].complexBackground ||
                    (colBgLum < 95 && colFgLum >= 190);
                const size_t minCols =
                    floatingSpread ? std::min(K, std::max<size_t>(1, (N + 1) / 4)) : size_t(1);
                size_t bestStart = 0, bestEnd = K;
                for (size_t c = minCols; c <= K; ++c) {
                    const size_t start = (K - c) / 2;
                    const size_t end = start + c;
                    size_t sumCap = 0;
                    for (size_t k = start; k < end; ++k)
                        sumCap += size_t(caps[k]);
                    if (sumCap >= N) {
                        bestStart = start;
                        bestEnd = end;
                        break;
                    }
                }
                const size_t activeCols = bestEnd - bestStart;
                size_t remaining = N;
                size_t colsLeft = activeCols;
                for (size_t k = bestStart; k < bestEnd && remaining > 0; ++k, --colsLeft) {
                    const int target = int((remaining + colsLeft - 1) / colsLeft);
                    counts[k] = std::clamp(target, 1, caps[k]);
                    remaining -= std::min(remaining, size_t(counts[k]));
                }
                if (remaining > 0) {
                    for (size_t k = 0; k < K && remaining > 0; ++k) {
                        const int freeRoom = std::max(0, caps[k] - counts[k]);
                        const int add = int(std::min(remaining, size_t(freeRoom)));
                        counts[k] += add;
                        remaining -= size_t(add);
                    }
                }
                // Avoid starting any subsequent column with closing/pause punctuation and keep short
                // contiguous ASCII letter/digit tokens (e.g. "UFO", "OK", "VIP") intact within one column.
                auto isLeadingPunct = [](const std::wstring& g) {
                    constexpr std::wstring_view kNoStart = L"。，、；：？！…—）」』】）》.,;:?!";
                    return g.size() == 1 && kNoStart.find(g[0]) != std::wstring_view::npos;
                };
                auto isAsciiAlnumGlyph = [](const std::wstring& g) {
                    if (g.empty())
                        return false;
                    for (wchar_t ch : g) {
                        const bool ok = (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
                                        (ch >= L'0' && ch <= L'9');
                        if (!ok)
                            return false;
                    }
                    return true;
                };
                {
                    size_t runCursor = 0;
                    for (size_t k = 0; k + 1 < K; ++k) {
                        const size_t colStart = runCursor;
                        runCursor += size_t(counts[k]);
                        if (counts[k] <= 0 || counts[k + 1] <= 0 || runCursor == 0 || runCursor >= N)
                            continue;
                        if (!isAsciiAlnumGlyph(prep.glyphs[runCursor - 1]) ||
                            !isAsciiAlnumGlyph(prep.glyphs[runCursor]))
                            continue;
                        const size_t nextEnd = runCursor + size_t(counts[k + 1]);
                        size_t runStart = runCursor - 1;
                        while (runStart > colStart && isAsciiAlnumGlyph(prep.glyphs[runStart - 1]))
                            --runStart;
                        size_t runEnd = runCursor + 1;
                        while (runEnd < nextEnd && isAsciiAlnumGlyph(prep.glyphs[runEnd]))
                            ++runEnd;
                        const int leftPart = int(runCursor - runStart);
                        const int rightPart = int(runEnd - runCursor);
                        if (leftPart + rightPart > 6)
                            continue;
                        const bool wholeLeftInCol =
                            runStart == 0 || !isAsciiAlnumGlyph(prep.glyphs[runStart - 1]);
                        const bool wholeRightInNext =
                            runEnd >= N || !isAsciiAlnumGlyph(prep.glyphs[runEnd]);
                        const bool canPushRight =
                            wholeLeftInCol && leftPart <= 2 &&
                            (counts[k] > leftPart || k == 0 || counts[k - 1] == 0) &&
                            counts[k + 1] + leftPart <= caps[k + 1];
                        const bool pullLeavesPunct =
                            runEnd < N && isLeadingPunct(prep.glyphs[runEnd]);
                        const bool canPullLeft =
                            wholeRightInNext && rightPart <= 2 &&
                            counts[k] + rightPart <= caps[k] &&
                            (counts[k + 1] > rightPart || k + 2 >= K || counts[k + 2] == 0) &&
                            (!pullLeavesPunct || counts[k] + rightPart + 1 <= caps[k]);
                        if (!canPushRight && !canPullLeft)
                            continue;
                        bool choosePushRight = canPushRight;
                        if (canPushRight && canPullLeft) {
                            if (pullLeavesPunct) {
                                choosePushRight = true;
                            } else if (leftPart != rightPart) {
                                choosePushRight = leftPart < rightPart;
                            } else {
                                const int balPush =
                                    std::abs((counts[k] - leftPart) - (counts[k + 1] + leftPart));
                                const int balPull =
                                    std::abs((counts[k] + rightPart) - (counts[k + 1] - rightPart));
                                choosePushRight = balPush <= balPull;
                            }
                        }
                        if (choosePushRight) {
                            counts[k] -= leftPart;
                            counts[k + 1] += leftPart;
                            runCursor -= size_t(leftPart);
                        } else {
                            counts[k] += rightPart;
                            counts[k + 1] -= rightPart;
                            runCursor += size_t(rightPart);
                        }
                    }
                }
                size_t cursor = 0;
                for (size_t k = 0; k + 1 < K; ++k) {
                    cursor += size_t(counts[k]);
                    if (counts[k] > 0 && counts[k + 1] > 0 && cursor < N &&
                        isLeadingPunct(prep.glyphs[cursor])) {
                        if (counts[k] + 1 <= caps[k] && counts[k + 1] >= 1) {
                            ++counts[k];
                            --counts[k + 1];
                            ++cursor;
                        } else if (counts[k] >= 2 && counts[k + 1] + 1 <= caps[k + 1] &&
                                   !(cursor >= 2 && isAsciiAlnumGlyph(prep.glyphs[cursor - 1]) &&
                                     isAsciiAlnumGlyph(prep.glyphs[cursor - 2]))) {
                            --counts[k];
                            ++counts[k + 1];
                            --cursor;
                        }
                    }
                }
            }
            bool topAlignedBlock = false;
            LONG sharedTop = source.top;
            if (prep.strips.size() >= 2) {
                LONG minStripTop = prep.strips.front().top, maxStripTop = prep.strips.front().top;
                LONG minStripBot = prep.strips.front().bottom, maxStripBot = prep.strips.front().bottom;
                for (const auto& st : prep.strips) {
                    minStripTop = std::min(minStripTop, st.top);
                    maxStripTop = std::max(maxStripTop, st.top);
                    minStripBot = std::min(minStripBot, st.bottom);
                    maxStripBot = std::max(maxStripBot, st.bottom);
                }
                const LONG topTol = std::max<LONG>(8, LONG(prep.detectedHeight * .45f));
                const LONG botSpread = maxStripBot - minStripBot;
                if ((maxStripTop - minStripTop) <= topTol &&
                    (botSpread >= std::max<LONG>(10, LONG(prep.detectedHeight * .45f)) ||
                     halos[i].kind != TextHaloKind::None || halos[i].complexBackground)) {
                    topAlignedBlock = true;
                    sharedTop = minStripTop;
                }
            }
            size_t at = 0;
            float contentBottom = float(source.top);
            std::wstring logicalAll;
            for (size_t k = 0; k < prep.strips.size(); ++k) {
                const auto& strip = prep.strips[k];
                const int want = counts[k];
                if (want <= 0 || at >= prep.glyphs.size())
                    continue;
                std::wstring body;
                std::wstring columnLogical;
                int actualCount = 0;
                for (int c = 0; c < want && at < prep.glyphs.size(); ++c, ++at, ++actualCount) {
                    if (!body.empty())
                        body += L'\n';
                    const auto& token = prep.glyphs[at];
                    for (wchar_t tc : token)
                        body.push_back(VerticalPresentationForm(tc));
                    columnLogical += token;
                }
                if (body.empty())
                    continue;
                ComPtr<IDWriteTextFormat> columnFormat;
                CheckHR(factory->CreateTextFormat(settings.font.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                                  L"zh-CN", &columnFormat),
                        "layout");
                CheckHR(columnFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "layout");
                CheckHR(columnFormat->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, pitch, size * .8f),
                        "layout");
                CheckHR(columnFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER), "layout");
                ColumnText columnText;
                const float colH = float(actualCount) * pitch;
                const float spanTop = float(prep.stripTops[k]);
                const float spanBottom = float(prep.stripBottoms[k]);
                const float placedTop =
                    topAlignedBlock
                        ? std::clamp(float(sharedTop), spanTop, std::max(spanTop, spanBottom - colH))
                        : std::clamp(.5f * (spanTop + spanBottom - colH), spanTop,
                                     std::max(spanTop, spanBottom - colH));
                columnText.rect = RECT{strip.left, LONG(std::lround(placedTop)), strip.right,
                                       LONG(std::lround(placedTop + colH))};
                columnText.text = columnLogical;
                columnText.layoutText = body;
                logicalAll += columnLogical;
                CheckHR(factory->CreateTextLayout(body.c_str(), UINT32(body.size()), columnFormat.Get(),
                                                  float(std::max(1, Width(strip))) + 4.f, 100000.f,
                                                  &columnText.layout),
                        "layout");
                if (!item.layout)
                    item.layout = columnText.layout;
                item.lineHeight = pitch;
                contentBottom = std::max(contentBottom, placedTop + colH);
                item.columnTexts.push_back(std::move(columnText));
            }
            item.text = std::move(logicalAll);
            item.contentHeight = contentBottom - float(source.top);
            if (!item.layout)
                item.suppressed = true;
            return;
        }
        const bool preferWholeWord = ShouldUseWholeWordWrap(prep.text);
        auto pitchFor = [&](float fontSize) { return fontSize * prep.pitchRatio; };
        auto measureWith = [&](const std::wstring& body, float fontSize, float lineSpacing,
                               ComPtr<IDWriteTextLayout>& layout, bool wrap, bool wholeWord) {
            return MeasureTextLayout(factory.Get(), settings.font, body, fontSize, lineSpacing,
                                     prep.width, item.bold, item.centerAligned, wrap, layout, wholeWord);
        };
        auto measure = [&](const std::wstring& body, float fontSize, float lineSpacing,
                           ComPtr<IDWriteTextLayout>& layout, bool wrap) {
            return measureWith(body, fontSize, lineSpacing, layout, wrap, preferWholeWord);
        };
        const auto exceedsRows = [&](const DWRITE_TEXT_METRICS& m, float fontSize, size_t maxRows) {
            if (!maxRows)
                return false;
            const float pitch = pitchFor(fontSize);
            const float rows = pitch > 0 ? m.height / pitch : 1.f;
            return rows > float(maxRows) + .2f;
        };
        const auto visualBoxHeight = [&](const DWRITE_TEXT_METRICS& m, float fontSize) {
            if (m.lineCount == 0)
                return 0.f;
            const float pitch = pitchFor(fontSize);
            return std::min(m.height, float(m.lineCount - 1) * pitch + fontSize * 1.02f);
        };
        const auto holdsBoxStrict = [&](IDWriteTextLayout* layout, const DWRITE_TEXT_METRICS& m,
                                        float fontSize, bool enforceWholeWord) {
            if (visualBoxHeight(m, fontSize) > prep.height + .5f ||
                m.width > prep.width + item.maxOverhang + .5f)
                return false;
            if (enforceWholeWord && HasBrokenWordOrPunctuation(layout, prep.text))
                return false;
            return true;
        };
        const auto holdsBox = [&](const DWRITE_TEXT_METRICS& m, float fontSize,
                                  IDWriteTextLayout* layout = nullptr) {
            return holdsBoxStrict(layout, m, fontSize, preferWholeWord && layout != nullptr);
        };
        bool wrap = prep.wrapText;
        size_t maxRows = prep.allowedRows;
        item.fontSize = targetPreferred;
        auto metrics = measure(prep.text, item.fontSize, pitchFor(item.fontSize), item.layout, wrap);
        if (allowShrink && settings.autoFont &&
            (!holdsBox(metrics, item.fontSize, item.layout.Get()) ||
             exceedsRows(metrics, item.fontSize, maxRows))) {
            // If a single-line prose sentence has plenty of free vertical space inside its own area and
            // would otherwise shrink heavily just to stay on one line, allow wrapping to keep body size uniform.
            if (!wrap && prep.isProse && !prep.isShortLabel && prep.height >= targetPreferred * 2.15f) {
                ComPtr<IDWriteTextLayout> wrappedTrial;
                auto wm = measure(prep.text, targetPreferred, pitchFor(targetPreferred), wrappedTrial, true);
                if (holdsBox(wm, targetPreferred, wrappedTrial.Get()) && wm.lineCount <= 2) {
                    wrap = true;
                    maxRows = 2;
                    metrics = wm;
                    item.layout = std::move(wrappedTrial);
                }
            }
            if (!holdsBox(metrics, item.fontSize, item.layout.Get()) ||
                exceedsRows(metrics, item.fontSize, maxRows)) {
                float low = std::min(targetPreferred, std::max(12 * scale, targetPreferred * .6f)),
                      high = targetPreferred;
                for (int step = 0; step < 12; ++step) {
                    float mid = (low + high) / 2;
                    ComPtr<IDWriteTextLayout> trial;
                    auto m = measure(prep.text, mid, pitchFor(mid), trial, wrap);
                    if (holdsBox(m, mid, trial.Get()) && !exceedsRows(m, mid, maxRows))
                        low = mid;
                    else
                        high = mid;
                }
                item.fontSize = low;
                metrics = measure(prep.text, low, pitchFor(low), item.layout, wrap);

                // Secondary graceful shrink for tight labels/cards/captions that still overflow at the
                // primary 12pt / 60% floor: try fitting via 2-line wrap (if vertical room allows) or
                // shrinking down to max(7.5pt, 40% of preferred) so translations never clip.
                if (!holdsBox(metrics, item.fontSize, item.layout.Get()) ||
                    exceedsRows(metrics, item.fontSize, maxRows)) {
                    const float floorSize = std::min(low, std::max(7.5f * scale, targetPreferred * .40f));
                    float bestSize = floorSize;
                    bool bestWrap = wrap;
                    ComPtr<IDWriteTextLayout> bestLayout;
                    DWRITE_TEXT_METRICS bestMetrics{};
                    bool foundFit = false;

                    // Candidate A: shrink with current wrapping mode down to floorSize.
                    {
                        float sLow = floorSize, sHigh = low;
                        ComPtr<IDWriteTextLayout> checkLayout;
                        auto cm = measure(prep.text, sLow, pitchFor(sLow), checkLayout, wrap);
                        const bool floorFits =
                            holdsBox(cm, sLow, checkLayout.Get()) && !exceedsRows(cm, sLow, maxRows);
                        if (floorFits) {
                            for (int step = 0; step < 10; ++step) {
                                const float mid = (sLow + sHigh) / 2;
                                ComPtr<IDWriteTextLayout> trial;
                                auto m = measure(prep.text, mid, pitchFor(mid), trial, wrap);
                                if (holdsBox(m, mid, trial.Get()) && !exceedsRows(m, mid, maxRows))
                                    sLow = mid;
                                else
                                    sHigh = mid;
                            }
                            bestSize = sLow;
                            bestWrap = wrap;
                            bestMetrics = measure(prep.text, sLow, pitchFor(sLow), bestLayout, wrap);
                            foundFit = true;
                        } else {
                            bestSize = sLow;
                            bestWrap = wrap;
                            bestMetrics = cm;
                            bestLayout = std::move(checkLayout);
                        }
                    }

                    // Candidate B: for tall compact badges/headings (e.g. ICC -> 国际刑事法院), allow
                    // 2-line wrapping when the box has enough height for two readable lines.
                    if (!wrap && prep.height >= 2.f * std::max(8.5f * scale, targetPreferred * .45f)) {
                        const float wFloor = std::min(targetPreferred, std::max(8.5f * scale, targetPreferred * .45f));
                        ComPtr<IDWriteTextLayout> checkWrap;
                        auto wm = measure(prep.text, wFloor, pitchFor(wFloor), checkWrap, true);
                        if (holdsBox(wm, wFloor, checkWrap.Get()) && wm.lineCount <= 2) {
                            float wLow = wFloor, wHigh = targetPreferred;
                            for (int step = 0; step < 10; ++step) {
                                const float mid = (wLow + wHigh) / 2;
                                ComPtr<IDWriteTextLayout> trial;
                                auto m = measure(prep.text, mid, pitchFor(mid), trial, true);
                                if (holdsBox(m, mid, trial.Get()) && m.lineCount <= 2)
                                    wLow = mid;
                                else
                                    wHigh = mid;
                            }
                            if (!foundFit || wLow > bestSize * 1.08f) {
                                bestSize = wLow;
                                bestWrap = true;
                                bestMetrics = measure(prep.text, wLow, pitchFor(wLow), bestLayout, true);
                                foundFit = true;
                            }
                        }
                    }

                    // Tertiary fit-guarantee pass: fires ONLY when primary + secondary tiers still
                    // overflow the box (so all non-overflowing layouts remain untouched).
                    if (!foundFit &&
                        (!bestLayout || !holdsBox(bestMetrics, bestSize, bestLayout.Get()))) {
                        const float absFloor = std::min(
                            floorSize, std::max(3.5f, std::min(4.5f * scale, prep.height * .85f)));
                        float tBestSize = bestSize;
                        bool tBestWrap = bestWrap;
                        ComPtr<IDWriteTextLayout> tBestLayout = bestLayout;
                        DWRITE_TEXT_METRICS tBestMetrics = bestMetrics;
                        bool tFound = false;

                        // Step 1: Try multi-line wrapping on single-line headers/cells when height
                        // fits 2+ readable lines before shrinking aggressively on one line.
                        if (!wrap && prep.height >= 9.f * scale) {
                            const float minWrapFloor =
                                prep.height >= 12.f * scale ? 5.5f * scale : 3.5f * scale;
                            const float wFloor = std::min(
                                targetPreferred,
                                std::max(minWrapFloor, std::min(7.5f * scale, prep.height * .42f)));
                            ComPtr<IDWriteTextLayout> checkWrap;
                            auto wm = measure(prep.text, wFloor, pitchFor(wFloor), checkWrap, true);
                            if (holdsBox(wm, wFloor, checkWrap.Get())) {
                                float wLow = wFloor, wHigh = targetPreferred;
                                for (int step = 0; step < 12; ++step) {
                                    const float mid = (wLow + wHigh) / 2;
                                    ComPtr<IDWriteTextLayout> trial;
                                    auto m = measure(prep.text, mid, pitchFor(mid), trial, true);
                                    if (holdsBox(m, mid, trial.Get()))
                                        wLow = mid;
                                    else
                                        wHigh = mid;
                                }
                                tBestSize = wLow;
                                tBestWrap = true;
                                tBestMetrics = measure(prep.text, wLow, pitchFor(wLow), tBestLayout, true);
                                tFound = true;
                            }
                        }

                        // Step 2: Fit-guarantee binary search with current wrapping down to absFloor
                        // without the targetPreferred * 0.40 upward lock.
                        {
                            ComPtr<IDWriteTextLayout> checkAbs;
                            auto am = measure(prep.text, absFloor, pitchFor(absFloor), checkAbs, wrap);
                            if (holdsBox(am, absFloor, checkAbs.Get())) {
                                float aLow = absFloor, aHigh = targetPreferred;
                                for (int step = 0; step < 12; ++step) {
                                    const float mid = (aLow + aHigh) / 2;
                                    ComPtr<IDWriteTextLayout> trial;
                                    auto m = measure(prep.text, mid, pitchFor(mid), trial, wrap);
                                    if (holdsBox(m, mid, trial.Get()))
                                        aLow = mid;
                                    else
                                        aHigh = mid;
                                }
                                if (!tFound || aLow >= tBestSize / 1.08f) {
                                    tBestSize = aLow;
                                    tBestWrap = wrap;
                                    tBestMetrics =
                                        measure(prep.text, aLow, pitchFor(aLow), tBestLayout, wrap);
                                    tFound = true;
                                }
                            } else if (!tFound) {
                                tBestSize = absFloor;
                                tBestWrap = wrap;
                                tBestMetrics = am;
                                tBestLayout = std::move(checkAbs);
                            }
                        }

                        // Step 3: Wrapped binary search down to absFloor if still overflowing and
                        // box height fits 2 lines at absFloor.
                        if (!tFound && !wrap && prep.height >= 2.f * absFloor * 1.05f) {
                            ComPtr<IDWriteTextLayout> checkWrapAbs;
                            auto wm = measure(prep.text, absFloor, pitchFor(absFloor), checkWrapAbs, true);
                            if (holdsBox(wm, absFloor, checkWrapAbs.Get())) {
                                float wLow = absFloor, wHigh = targetPreferred;
                                for (int step = 0; step < 12; ++step) {
                                    const float mid = (wLow + wHigh) / 2;
                                    ComPtr<IDWriteTextLayout> trial;
                                    auto m = measure(prep.text, mid, pitchFor(mid), trial, true);
                                    if (holdsBox(m, mid, trial.Get()))
                                        wLow = mid;
                                    else
                                        wHigh = mid;
                                }
                                tBestSize = wLow;
                                tBestWrap = true;
                                tBestMetrics = measure(prep.text, wLow, pitchFor(wLow), tBestLayout, true);
                                tFound = true;
                            }
                        }

                        // Step 4: Final micro-box fallback down to 2.2px. First try whole-word wrap
                        // down to microFloor; allow emergency mid-word break ONLY when whole-word
                        // wrapping genuinely cannot fit a single token even at microFloor.
                        if (!tFound) {
                            const float microFloor = std::min(absFloor, 2.2f);
                            auto tryMicro = [&](bool enforceWholeWord) {
                                {
                                    ComPtr<IDWriteTextLayout> checkMicro;
                                    auto mm = measureWith(prep.text, microFloor, pitchFor(microFloor),
                                                          checkMicro, wrap, enforceWholeWord);
                                    if (holdsBoxStrict(checkMicro.Get(), mm, microFloor, enforceWholeWord)) {
                                        float mLow = microFloor, mHigh = absFloor;
                                        for (int step = 0; step < 12; ++step) {
                                            const float mid = (mLow + mHigh) / 2;
                                            ComPtr<IDWriteTextLayout> trial;
                                            auto m = measureWith(prep.text, mid, pitchFor(mid), trial, wrap,
                                                                 enforceWholeWord);
                                            if (holdsBoxStrict(trial.Get(), m, mid, enforceWholeWord))
                                                mLow = mid;
                                            else
                                                mHigh = mid;
                                        }
                                        tBestSize = mLow;
                                        tBestWrap = wrap;
                                        tBestMetrics = measureWith(prep.text, mLow, pitchFor(mLow),
                                                                   tBestLayout, wrap, enforceWholeWord);
                                        tFound = true;
                                    } else if (!enforceWholeWord && !tFound) {
                                        tBestSize = microFloor;
                                        tBestWrap = wrap;
                                        tBestMetrics = mm;
                                        tBestLayout = std::move(checkMicro);
                                    }
                                }
                                if (!wrap && prep.height >= 2.f * microFloor * 1.05f) {
                                    ComPtr<IDWriteTextLayout> checkWrapMicro;
                                    auto wm = measureWith(prep.text, microFloor, pitchFor(microFloor),
                                                          checkWrapMicro, true, enforceWholeWord);
                                    if (holdsBoxStrict(checkWrapMicro.Get(), wm, microFloor,
                                                       enforceWholeWord)) {
                                        float wLow = microFloor, wHigh = absFloor;
                                        for (int step = 0; step < 12; ++step) {
                                            const float mid = (wLow + wHigh) / 2;
                                            ComPtr<IDWriteTextLayout> trial;
                                            auto m = measureWith(prep.text, mid, pitchFor(mid), trial, true,
                                                                 enforceWholeWord);
                                            if (holdsBoxStrict(trial.Get(), m, mid, enforceWholeWord))
                                                wLow = mid;
                                            else
                                                wHigh = mid;
                                        }
                                        if (!tFound || wLow > tBestSize * 1.08f) {
                                            tBestSize = wLow;
                                            tBestWrap = true;
                                            tBestMetrics = measureWith(prep.text, wLow, pitchFor(wLow),
                                                                       tBestLayout, true, enforceWholeWord);
                                            tFound = true;
                                        }
                                    }
                                }
                            };
                            if (preferWholeWord)
                                tryMicro(true);
                            if (!tFound)
                                tryMicro(false);
                        }

                        bestSize = tBestSize;
                        bestWrap = tBestWrap;
                        bestMetrics = tBestMetrics;
                        bestLayout = std::move(tBestLayout);
                    }

                    if (bestLayout) {
                        item.fontSize = bestSize;
                        wrap = bestWrap;
                        metrics = bestMetrics;
                        item.layout = std::move(bestLayout);
                    }
                }
            }
            prep.wrapText = wrap;
        }
        UINT32 lines{};
        item.layout->GetLineMetrics(nullptr, 0, &lines);
        std::vector<DWRITE_LINE_METRICS> lineMetrics(lines);
        if (lines) {
            CheckHR(item.layout->GetLineMetrics(lineMetrics.data(), lines, &lines), "layout");
            item.lineHeight = lineMetrics.front().height;
        }
        item.text = prep.text;
        item.contentHeight = metrics.height;
        item.overflow = visualBoxHeight(metrics, item.fontSize) > prep.height + 1.f ||
                        metrics.width > prep.width + item.maxOverhang + .5f;
    };

    for (size_t i = 0; i < output.size(); ++i) {
        if (!preps[i].active)
            continue;
        layoutItem(i, harmonizedPreferred[i], settings.autoFont);
    }

    // Pass B: When one passage in a tight dialogue/article cluster shrinks slightly to fit its box,
    // bring closely coupled peer passages down to the same face so adjacent bubbles and paragraphs read
    // as one coherent block.
    if (settings.autoFont) {
        std::vector<float> finalSizes(output.size(), 0.f);
        for (size_t i = 0; i < output.size(); ++i)
            finalSizes[i] = output[i].fontSize;
        for (size_t i = 0; i < output.size(); ++i) {
            if (!preps[i].active || output[i].fontSize <= 0.f)
                continue;
            const float hpI = harmonizedPreferred[i];
            float minPeer = output[i].fontSize;
            for (size_t j = 0; j < output.size(); ++j) {
                if (i == j || !preps[j].active || preps[j].column != preps[i].column ||
                    preps[j].reflowedFromVertical != preps[i].reflowedFromVertical ||
                    preps[j].rotatedSideways != preps[i].rotatedSideways)
                    continue;
                if (colorDist(output[i].background, output[j].background) > 45)
                    continue;
                const float hpJ = harmonizedPreferred[j];
                const float maxRatio =
                    (preps[i].column && hpI <= 34.f * scale && hpJ <= 34.f * scale) ? 1.32f : 1.15f;
                if (std::max(hpI, hpJ) > std::min(hpI, hpJ) * maxRatio)
                    continue;
                if (!preps[i].column &&
                    (output[j].fontSize >= hpJ - .5f || output[j].overflow ||
                     output[j].fontSize < hpJ * .72f))
                    continue;
                const RECT ri = output[i].sourceRect, rj = output[j].sourceRect;
                bool coupled = false;
                if (preps[i].column) {
                    coupled = rectGap(ri, rj) <= std::max<LONG>(140, LONG(hpI * 7.f));
                } else {
                    const bool roomyPeer = preps[j].width >= hpJ * 4.5f || output[j].detectedLines.size() >= 2;
                    if (!roomyPeer)
                        continue;
                    const LONG vGap = rj.top >= ri.bottom
                                          ? (rj.top - ri.bottom)
                                          : (ri.top >= rj.bottom ? (ri.top - rj.bottom) : 0);
                    const LONG cxI = (ri.left + ri.right) / 2, cxJ = (rj.left + rj.right) / 2;
                    const bool aligned =
                        std::abs(ri.left - rj.left) <= std::max<LONG>(28, LONG(hpI * 1.8f)) ||
                        std::abs(cxI - cxJ) <= std::max<LONG>(24, LONG(hpI * 1.5f));
                    if (preps[i].isProse && preps[j].isProse && aligned &&
                        vGap <= std::max<LONG>(100, LONG(hpI * 5.f)))
                        coupled = true;
                    else if (rectGap(ri, rj) <= std::max<LONG>(48, LONG(hpI * 2.5f)))
                        coupled = true;
                }
                if (coupled && output[j].fontSize >= std::max(12 * scale, hpI * .65f))
                    minPeer = std::min(minPeer, output[j].fontSize);
            }
            if (output[i].fontSize > minPeer * 1.06f)
                finalSizes[i] = minPeer;
        }
        for (size_t i = 0; i < output.size(); ++i) {
            if (preps[i].active && finalSizes[i] < output[i].fontSize - .25f)
                layoutItem(i, finalSizes[i], false);
        }
    }
    if (settings.matchTextColor) {
        for (size_t i = 0; i < output.size(); ++i) {
            auto& item = output[i];
            if (!preps[i].active || item.suppressed || item.fontSize <= 0.f)
                continue;
            if (halos[i].kind != TextHaloKind::None && item.sourceOutlineColor.has_value()) {
                item.sourceOutlineWidth =
                    std::clamp(std::max(item.fontSize * .13f, halos[i].haloRadius * .62f), 2.2f, 4.6f);
            } else if (columns[i] && halos[i].complexBackground && textColors[i].has_value()) {
                const COLORREF tc = *textColors[i];
                const int tcLum = (GetRValue(tc) * 30 + GetGValue(tc) * 59 + GetBValue(tc) * 11) / 100;
                const int bgLum = (GetRValue(item.background) * 30 + GetGValue(item.background) * 59 +
                                   GetBValue(item.background) * 11) /
                                  100;
                if (tcLum >= 195 && bgLum < 95) {
                    item.sourceOutlineColor = RGB(12, 12, 12);
                    item.sourceOutlineWidth = std::clamp(item.fontSize * .10f, 1.8f, 3.0f);
                } else if (tcLum < 80 && bgLum >= 180) {
                    item.sourceOutlineColor = RGB(255, 255, 255);
                    item.sourceOutlineWidth = std::clamp(item.fontSize * .10f, 1.8f, 3.0f);
                }
            }
        }
    }
    return output;
}
COLORREF ReadableTextColor(COLORREF preferred, COLORREF background, bool preservePolarity) {
    auto luminance = [](COLORREF c) {
        auto linear = [](int v) {
            double s = v / 255.;
            return s <= .04045 ? s / 12.92 : std::pow((s + .055) / 1.055, 2.4);
        };
        return .2126 * linear(GetRValue(c)) + .7152 * linear(GetGValue(c)) + .0722 * linear(GetBValue(c));
    };
    auto contrast = [&](COLORREF foreground) {
        double a = luminance(foreground), b = luminance(background);
        return (std::max(a, b) + .05) / (std::min(a, b) + .05);
    };
    // The captured colour describes the passage best, so it survives whenever it separates from the
    // rebuilt surface. Large-text contrast is enough here; a stricter ratio would turn coloured
    // links and tinted captions into plain black.
    constexpr double minimumContrast = 3.0;
    if (contrast(preferred) >= minimumContrast)
        return preferred;
    const double prefLum = luminance(preferred);
    const double bgLum = luminance(background);
    const double blackContrast = contrast(RGB(0, 0, 0));
    const double whiteContrast = contrast(RGB(255, 255, 255));
    const int prefBgDiff = std::abs(int(GetRValue(preferred)) - int(GetRValue(background))) +
                           std::abs(int(GetGValue(preferred)) - int(GetGValue(background))) +
                           std::abs(int(GetBValue(preferred)) - int(GetBValue(background)));
    // When foreground sampling collapsed onto the background color itself (e.g. faint or
    // inverted sampling), discard the broken polarity and resolve to crisp high-contrast ink
    // rather than stopping at washed-out mid-gray (~3.0 contrast).
    if (preservePolarity && prefBgDiff < 40) {
        const int highTarget = blackContrast >= whiteContrast ? 0 : 255;
        constexpr double crispContrast = 7.5;
        for (int step = 1; step <= 16; ++step) {
            const float t = float(step) / 16.f;
            auto mix = [&](int channel) {
                return int(std::clamp(int(float(channel) + (float(highTarget) - float(channel)) * t + .5f),
                                      0, 255));
            };
            const COLORREF candidate =
                RGB(mix(GetRValue(preferred)), mix(GetGValue(preferred)), mix(GetBValue(preferred)));
            if (contrast(candidate) >= crispContrast)
                return candidate;
        }
        return highTarget == 0 ? RGB(0, 0, 0) : RGB(255, 255, 255);
    }
    // Preserve authentic white/bright UI & slide text over medium saturated surfaces (e.g. iMessage
    // blue, Material cyan, presentation blue gradients, colored cards) instead of flipping white
    // letters to dark charcoal; DrawPositioned adds a subtle shaded rim when needed. Require a
    // genuinely colored backdrop (not neutral gray) and near-white preferred ink (not pale tan paper).
    const int bgChroma =
        std::max({int(GetRValue(background)), int(GetGValue(background)), int(GetBValue(background))}) -
        std::min({int(GetRValue(background)), int(GetGValue(background)), int(GetBValue(background))});
    const int prefChroma =
        std::max({int(GetRValue(preferred)), int(GetGValue(preferred)), int(GetBValue(preferred))}) -
        std::min({int(GetRValue(preferred)), int(GetGValue(preferred)), int(GetBValue(preferred))});
    if (preservePolarity && prefLum >= 0.55 && prefLum > bgLum + 0.12 &&
        bgChroma >= 30 && (prefChroma <= 28 || (prefChroma <= 45 && bgLum <= 0.40)) &&
        bgLum <= 0.47 && whiteContrast >= 2.02) {
        return RGB(255, 255, 255);
    }
    int target = blackContrast >= whiteContrast ? 0 : 255;
    if (preservePolarity) {
        const bool lighterPref = prefLum >= bgLum;
        const double sameEndContrast = lighterPref ? whiteContrast : blackContrast;
        if (sameEndContrast >= minimumContrast)
            target = lighterPref ? 255 : 0;
    }
    // Keep the measured hue and move only its lightness until the pair separates, so a blue link
    // stays blue and a warm caption keeps its warmth.
    for (int step = 1; step <= 16; ++step) {
        const float t = float(step) / 16.f;
        auto mix = [&](int channel) {
            return int(std::clamp(int(float(channel) + (float(target) - float(channel)) * t + .5f), 0, 255));
        };
        const COLORREF candidate =
            RGB(mix(GetRValue(preferred)), mix(GetGValue(preferred)), mix(GetBValue(preferred)));
        if (contrast(candidate) >= minimumContrast)
            return candidate;
    }
    return target == 0 ? RGB(0, 0, 0) : RGB(255, 255, 255);
}
D2D1_RECT_F PositionedLocalBox(const PositionedText& item) {
    D2D1_RECT_F localBox =
        D2D1::RectF(float(item.rect.left), float(item.rect.top), float(item.rect.right), float(item.rect.bottom));
    const bool rotated = item.obb.valid() && std::abs(item.obb.angleDeg) > 4.f;
    if (rotated && item.columnTexts.empty()) {
        const D2D1_POINT_2F center = D2D1::Point2F(item.obb.centerX, item.obb.centerY);
        localBox = D2D1::RectF(center.x - item.obb.width * .5f, center.y - item.obb.height * .5f,
                               center.x + item.obb.width * .5f, center.y + item.obb.height * .5f);
    }
    return localBox;
}
D2D1_RECT_F PositionedClipRect(const PositionedText& item) {
    const D2D1_RECT_F localBox = PositionedLocalBox(item);
    const float pad = item.padding;
    const bool rtl = HasRtlScript(item.text);
    const float clipLeft =
        item.centerAligned ? localBox.left + pad - item.maxOverhang * .5f
                           : (rtl ? localBox.left + pad - item.maxOverhang : localBox.left + pad);
    const float clipRight =
        item.centerAligned ? localBox.right - pad + item.maxOverhang * .5f
                           : (rtl ? localBox.right - pad : localBox.right - pad + item.maxOverhang);
    return D2D1::RectF(clipLeft, localBox.top - 4.f, clipRight, localBox.bottom + 4.f);
}
D2D1_POINT_2F PositionedDrawOrigin(const PositionedText& item) {
    const D2D1_RECT_F localBox = PositionedLocalBox(item);
    const float pad = item.padding;
    const float innerTop = localBox.top + pad;
    const float innerBottom = localBox.bottom - pad;
    float drawY = innerTop - item.scroll;
    const bool rotated = item.obb.valid() && std::abs(item.obb.angleDeg) > 4.f;
    if (item.layout && item.scroll == 0.f && !item.overflow) {
        DWRITE_TEXT_METRICS m{};
        item.layout->GetMetrics(&m);
        const unsigned lineCount = std::max(1u, m.lineCount);
        const bool hasPitch = item.fontSize > 0.f && item.lineHeight > 0.f;
        const float inkTop = hasPitch ? .04f * item.fontSize : 0.f;
        const float inkBottom =
            hasPitch ? std::min(item.contentHeight,
                                float(lineCount - 1) * item.lineHeight + item.fontSize * 1.02f)
                     : item.contentHeight;
        const float visualCenter = .5f * (inkTop + inkBottom);
        float targetCenter = (innerTop + innerBottom) * .5f;
        if (!rotated && !item.detectedLines.empty()) {
            LONG minTop = item.detectedLines.front().top;
            LONG maxBottom = item.detectedLines.front().bottom;
            for (const auto& line : item.detectedLines) {
                if (!Valid(line))
                    continue;
                minTop = std::min(minTop, line.top);
                maxBottom = std::max(maxBottom, line.bottom);
            }
            if (maxBottom > minTop)
                targetCenter = (float(minTop) + float(maxBottom)) * .5f;
        } else if (!rotated && Valid(item.sourceRect)) {
            targetCenter = (float(item.sourceRect.top) + float(item.sourceRect.bottom)) * .5f;
        }
        const float minDrawY = innerTop - inkTop;
        const float maxDrawY = std::max(minDrawY, innerBottom - inkBottom);
        if (!rotated && !item.centerAligned && item.detectedLines.size() >= 2 &&
            lineCount < item.detectedLines.size()) {
            LONG minTop = item.detectedLines.front().top;
            for (const auto& line : item.detectedLines)
                if (Valid(line))
                    minTop = std::min(minTop, line.top);
            drawY = std::clamp(float(minTop) - inkTop, minDrawY, maxDrawY);
        } else {
            drawY = std::clamp(targetCenter - visualCenter, minDrawY, maxDrawY);
        }
    }
    return D2D1::Point2F(localBox.left + pad, drawY);
}
void DrawPositioned(ID2D1RenderTarget* target, const std::vector<PositionedText>& items, const Image* image,
                    COLORREF textColor, const Settings& settings, UINT dpi, bool diagnostics,
                    const std::function<void(ID2D1RenderTarget*)>& drawBehindText) {
    auto color = [](COLORREF c) {
        return D2D1::ColorF(GetRValue(c) / 255.f, GetGValue(c) / 255.f, GetBValue(c) / 255.f);
    };
    auto rect = [](RECT r) {
        return D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom));
    };
    ComPtr<ID2D1SolidColorBrush> brush;
    CheckHR(target->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush), "layout");
    ComPtr<ID2D1SolidColorBrush> rimBrush;
    CheckHR(target->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &rimBrush), "layout");
    ComPtr<ID2D1Factory> factory;
    target->GetFactory(factory.GetAddressOf());
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    // A downscaled copy of the capture acts as a soft backdrop under every rebuilt row: stretched back up
    // it keeps the surrounding artwork colours continuous, so the veil blends with the scene instead of
    // stamping a flat block onto it.
    ComPtr<ID2D1Bitmap> blurBitmap;
    UINT blurWidth = 0, blurHeight = 0;
    if (image && image->width >= 16 && image->height >= 16) {
        constexpr int factor = 8;
        blurWidth = UINT(std::max(1, image->width / factor));
        blurHeight = UINT(std::max(1, image->height / factor));
        std::vector<unsigned char> downscaled(size_t(blurWidth) * blurHeight * 4);
        for (UINT y = 0; y < blurHeight; ++y)
            for (UINT x = 0; x < blurWidth; ++x) {
                long long sums[3]{};
                int count = 0;
                for (int dy = 0; dy < factor; ++dy)
                    for (int dx = 0; dx < factor; ++dx) {
                        const int sx = std::min<int>(image->width - 1, int(x) * factor + dx);
                        const int sy = std::min<int>(image->height - 1, int(y) * factor + dy);
                        const auto* p = &image->bgra[(size_t(sy) * image->width + sx) * 4];
                        sums[0] += p[2];
                        sums[1] += p[1];
                        sums[2] += p[0];
                        ++count;
                    }
                auto* dst = &downscaled[(size_t(y) * blurWidth + x) * 4];
                dst[0] = static_cast<unsigned char>(sums[2] / count);
                dst[1] = static_cast<unsigned char>(sums[1] / count);
                dst[2] = static_cast<unsigned char>(sums[0] / count);
                dst[3] = 255;
            }
        target->CreateBitmap(
            D2D1::SizeU(blurWidth, blurHeight), downscaled.data(), blurWidth * 4,
            D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
            blurBitmap.GetAddressOf());
    }
    const auto blurredBackdrop = [&](const D2D1_RECT_F& box) {
        if (!blurBitmap)
            return;
        const float maxX = float(blurWidth), maxY = float(blurHeight);
        const D2D1_RECT_F source =
            D2D1::RectF(std::clamp(box.left / 8.f, 0.f, maxX), std::clamp(box.top / 8.f, 0.f, maxY),
                        std::clamp(box.right / 8.f, 0.f, maxX), std::clamp(box.bottom / 8.f, 0.f, maxY));
        target->DrawBitmap(blurBitmap.Get(), box, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, source);
    };
    // The blur spreads past the rebuilt row by a margin, so the transition from rebuilt surface to the
    // untouched capture runs through a purely blurred band instead of meeting a crisp edge.
    constexpr float blurSpread = 10.f;
    const auto blurredSpread = [&](const D2D1_RECT_F& box) {
        blurredBackdrop(D2D1::RectF(box.left - blurSpread, box.top - blurSpread, box.right + blurSpread,
                                    box.bottom + blurSpread));
    };
    // A soft rounded veil replaces every rebuilt region: eight stacked rounded rectangles from a wide,
    // mostly transparent outer layer to an opaque centre. The rim fades into the artwork with round
    // corners, so the covered area never shows a rectangular edge.
    const auto softVeil = [&](const D2D1_RECT_F& box, COLORREF start, COLORREF end) {
        const float width = box.right - box.left, height = box.bottom - box.top;
        const float feather = std::min({16.f, height * .45f, width * .2f});
        const float radius = std::min({12.f, height * .4f, width * .15f});
        constexpr int layers = 8;
        const D2D1_COLOR_F startColor = color(start);
        const D2D1_COLOR_F endColor = color(end);
        for (int layer = 0; layer < layers; ++layer) {
            const float inset = feather * float(layer) / float(layers - 1);
            const float alpha = .10f + .74f * float(layer + 1) / float(layers);
            const D2D1_ROUNDED_RECT rounded{
                D2D1::RectF(box.left + inset, box.top + inset, box.right - inset, box.bottom - inset), radius,
                radius};
            ComPtr<ID2D1RoundedRectangleGeometry> geometry;
            if (FAILED(factory->CreateRoundedRectangleGeometry(rounded, geometry.GetAddressOf())))
                continue;
            const D2D1_GRADIENT_STOP stops[2] = {
                {0.f, D2D1::ColorF(startColor.r, startColor.g, startColor.b, alpha)},
                {1.f, D2D1::ColorF(endColor.r, endColor.g, endColor.b, alpha)}};
            ComPtr<ID2D1GradientStopCollection> collection;
            if (FAILED(target->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP,
                                                            collection.GetAddressOf())))
                continue;
            ComPtr<ID2D1LinearGradientBrush> gradient;
            const auto properties = D2D1::LinearGradientBrushProperties(
                D2D1::Point2F(box.left, box.top), D2D1::Point2F(box.right, box.top));
            if (FAILED(target->CreateLinearGradientBrush(properties, collection.Get(),
                                                          gradient.GetAddressOf())))
                continue;
            target->FillGeometry(geometry.Get(), gradient.Get());
        }
    };
    // Rebuilt surface: the row carries its own BGRA pixels, rebuilt from the artwork around it. The rim
    // fades out so the substitute meets the untouched pixels, while the core stays opaque and removes the
    // source glyphs completely.
    const auto rebuiltSurface = [&](const EraseRow& row) -> bool {
        const int width = int(row.rect.right - row.rect.left);
        const int height = int(row.rect.bottom - row.rect.top);
        if (width <= 0 || height <= 0 || row.cover.size() < size_t(width) * size_t(height) * 4)
            return false;
        ComPtr<ID2D1Bitmap> bitmap;
        if (FAILED(target->CreateBitmap(
                D2D1::SizeU(UINT(width), UINT(height)), row.cover.data(), UINT(width) * 4,
                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                         D2D1_ALPHA_MODE_PREMULTIPLIED)),
                bitmap.GetAddressOf())))
            return false;
        target->DrawBitmap(bitmap.Get(), rect(row.rect), 1.f);
        return true;
    };
    // Pass one: erase every source glyph row and rebuild the artwork underneath from the sampled column
    // colours. Line gaps, artwork and separators stay untouched.
    for (const auto& item : items) {
        if (item.suppressed)
            continue;
        if (item.eraseLines.empty()) {
            const auto box = rect(item.sourceRect);
            blurredBackdrop(box);
            softVeil(box, item.background, item.background);
            continue;
        }
        for (const auto& row : item.eraseLines) {
            if (rebuiltSurface(row))
                continue;
            const auto box = rect(row.rect);
            blurredBackdrop(rect(row.spread));
            softVeil(box, row.start, row.end);
        }
    }
    if (drawBehindText)
        drawBehindText(target);
    // Pass two: draw every translation above all surfaces so a later patch never covers earlier text.
    for (const auto& item : items) {
        if (item.suppressed || (!item.layout && item.columnTexts.empty()))
            continue;
        const D2D1_RECT_F localBox = PositionedLocalBox(item);
        // Keep the original glyph colour, which was readable on this very artwork; the contrast is only
        // corrected when the rebuilt surface under the row would swallow it.
        COLORREF measured = item.background;
        if (!item.eraseLines.empty()) {
            long long sums[3]{};
            long long count = 0;
            for (const auto& row : item.eraseLines) {
                for (auto sample : {row.start, row.end}) {
                    sums[0] += GetRValue(sample);
                    sums[1] += GetGValue(sample);
                    sums[2] += GetBValue(sample);
                    ++count;
                }
            }
            measured = RGB(int(sums[0] / count), int(sums[1] / count), int(sums[2] / count));
        }
        const bool hasSourceHalo = item.sourceOutlineColor.has_value() && item.sourceOutlineWidth > 0.f;
        const COLORREF textFill =
            hasSourceHalo
                ? ReadableTextColor(item.sourceColor.value_or(textColor), *item.sourceOutlineColor, true)
                : ReadableTextColor(item.sourceColor.value_or(textColor), measured, item.sourceColor.has_value());
        brush->SetColor(color(textFill));
        // The inverse mode derives the rim from the rendered face colour, exactly as the reading
        // panel does, so the outline keeps its contrast on a dark cover as well as a light one.
        // When matchTextColor places dark or coloured ink on a light rebuilt surface while the
        // outline remains at the default black (paired with default white text), align the rim with
        // the surface so grey captions and coloured links do not acquire a dark crust.
        // On saturated mid-tone UI surfaces (e.g. blue/green chat bubbles or buttons) carrying light
        // text, a softened darker tint of the surface keeps strokes crisp without a black crust.
        const float surfLum =
            .299f * GetRValue(measured) + .587f * GetGValue(measured) + .114f * GetBValue(measured);
        const int surfChroma =
            std::max({int(GetRValue(measured)), int(GetGValue(measured)), int(GetBValue(measured))}) -
            std::min({int(GetRValue(measured)), int(GetGValue(measured)), int(GetBValue(measured))});
        const float fillLum =
            .299f * GetRValue(textFill) + .587f * GetGValue(textFill) + .114f * GetBValue(textFill);
        const bool vibrantLightTextSurface =
            surfLum >= 95.f && surfLum <= 195.f && (surfChroma >= 45 || surfLum >= 135.f) && fillLum >= 210.f;
        const COLORREF shadedSurface =
            RGB(int(GetRValue(measured) * .45f), int(GetGValue(measured) * .45f),
                int(GetBValue(measured) * .45f));
        COLORREF rimColor = hasSourceHalo ? *item.sourceOutlineColor : settings.outlineColor;
        if (!hasSourceHalo) {
            if (settings.outlineColorMode == 1) {
                if (surfLum >= 140.f && fillLum < surfLum)
                    rimColor = measured;
                else if (vibrantLightTextSurface)
                    rimColor = shadedSurface;
                else
                    rimColor = RGB(255 - GetRValue(textFill), 255 - GetGValue(textFill),
                                   255 - GetBValue(textFill));
            } else if (settings.matchTextColor && item.sourceColor.has_value() &&
                       settings.outlineColor == RGB(0, 0, 0) && surfLum >= 140.f && fillLum < surfLum) {
                rimColor = measured;
            } else if (settings.matchTextColor && item.sourceColor.has_value() &&
                       settings.outlineColor == RGB(0, 0, 0) && vibrantLightTextSurface) {
                rimColor = shadedSurface;
            }
        }
        rimBrush->SetColor(color(rimColor));
        // The clip keeps the replacement on its surface while honouring the overhang the fit search
        // allows: a label may run past its source box, and drawing must not cut the letters the layout
        // already accepted.
        const bool rotated = item.obb.valid() && std::abs(item.obb.angleDeg) > 4.f;
        D2D1_MATRIX_3X2_F prevTransform{};
        if (rotated) {
            target->GetTransform(&prevTransform);
            const D2D1_POINT_2F center = D2D1::Point2F(item.obb.centerX, item.obb.centerY);
            target->SetTransform(D2D1::Matrix3x2F::Rotation(item.obb.angleDeg, center) * prevTransform);
        }
        const float scale = dpi / 96.f;
        const float effectiveStroke =
            hasSourceHalo ? std::max(settings.outlineWidth * scale, item.sourceOutlineWidth * scale)
                          : (vibrantLightTextSurface && surfLum >= 130.f
                                 ? std::max(settings.outlineWidth * scale, 1.25f * scale)
                                 : (settings.outlineWidth * scale));
        D2D1_RECT_F clip = PositionedClipRect(item);
        if (hasSourceHalo) {
            const float clipExpand = std::ceil(effectiveStroke) + 2.f;
            clip.left -= clipExpand;
            clip.top -= clipExpand;
            clip.right += clipExpand;
            clip.bottom += clipExpand;
        }
        target->PushAxisAlignedClip(clip,
                                    rotated ? D2D1_ANTIALIAS_MODE_PER_PRIMITIVE : D2D1_ANTIALIAS_MODE_ALIASED);
        // The rim renderer strokes the glyph outline before filling it. This path used to call
        // DrawTextLayout, whose fill-only painting left the configured outline unused.
        const int rimStyle = hasSourceHalo ? 0 : settings.outlineStyle;
        auto renderer = [&](RimPass pass = RimPass::Combined) {
            return CreateRimRenderer(target, factory.Get(), brush.Get(), rimBrush.Get(),
                                     effectiveStroke, rimStyle, scale, pass);
        };
        const bool twoPassHalo = hasSourceHalo && effectiveStroke >= 1.5f;
        if (!item.columnTexts.empty()) {
            // One strip per column: each layout owns the source strip it replaces, so a spoken line
            // reads down the balloon exactly where the original columns stood.
            if (twoPassHalo) {
                for (RimPass pass : {RimPass::StrokeOnly, RimPass::FillOnly}) {
                    for (const auto& column : item.columnTexts) {
                        if (!column.layout)
                            continue;
                        const auto strip = rect(column.rect);
                        auto rim = renderer(pass);
                        CheckHR(column.layout->Draw(nullptr, rim.Get(), strip.left, strip.top - item.scroll),
                                "layout");
                    }
                }
            } else {
                for (const auto& column : item.columnTexts) {
                    if (!column.layout)
                        continue;
                    const auto strip = rect(column.rect);
                    auto rim = renderer();
                    CheckHR(column.layout->Draw(nullptr, rim.Get(), strip.left, strip.top - item.scroll),
                            "layout");
                }
            }
        } else {
            const D2D1_POINT_2F origin = PositionedDrawOrigin(item);
            if (twoPassHalo) {
                for (RimPass pass : {RimPass::StrokeOnly, RimPass::FillOnly}) {
                    auto rim = renderer(pass);
                    CheckHR(item.layout->Draw(nullptr, rim.Get(), origin.x, origin.y), "layout");
                }
            } else {
                auto rim = renderer();
                CheckHR(item.layout->Draw(nullptr, rim.Get(), origin.x, origin.y), "layout");
            }
        }
        target->PopAxisAlignedClip();
        if (item.overflow) {
            brush->SetColor(color(RGB(76, 141, 246)));
            target->FillRectangle(D2D1::RectF(std::max(localBox.left, localBox.right - 18),
                                              std::max(localBox.top, localBox.bottom - 2), localBox.right,
                                              localBox.bottom),
                                  brush.Get());
        }
        if (rotated)
            target->SetTransform(prevTransform);
    }
    if (diagnostics)
        for (const auto& item : items) {
            brush->SetColor(color(RGB(25, 170, 80)));
            for (auto line : item.detectedLines)
                target->DrawRectangle(rect(line), brush.Get(), 1);
            brush->SetColor(color(RGB(230, 140, 0)));
            target->DrawRectangle(rect(item.sourceRect), brush.Get(), 1);
            brush->SetColor(color(item.suppressed ? RGB(220, 20, 40) : RGB(35, 90, 240)));
            target->DrawRectangle(rect(item.rect), brush.Get(), 1);
            if (!item.eraseLines.empty()) {
                brush->SetColor(color(RGB(160, 40, 190)));
                for (const auto& row : item.eraseLines)
                    target->DrawRectangle(rect(row.rect), brush.Get(), 1);
            }
        }
}
} // namespace sat
